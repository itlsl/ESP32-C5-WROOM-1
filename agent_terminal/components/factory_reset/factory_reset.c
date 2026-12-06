/*
 * factory_reset —— 长按 BOOT 键恢复出厂的实现
 *
 * 三个坑，都在代码里踩过才知道，改动时别踩回去（详见 factory_reset.h）：
 *   1. 检测放在系统启动之后 —— 「上电时按住 BOOT」是下载模式，程序根本不跑。
 *   2. 确认之后不能立刻重启 —— GPIO28 是 strapping 引脚，按着 BOOT 重启会变砖。
 *   3. 清 WiFi 凭据不能只擦自己那份 —— 驱动默认也会在 flash 里存一份 STA 配置。
 */

#include <string.h>

#include "bsp.h"
#include "esp_log.h"
#include "net.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "factory_reset.h"

#define TAG "factory_reset"

/* 采样周期，100ms 足够分辨「按住」和「点一下」 */
#define POLL_MS           100
/* 松开不到这么久算「手抖」，累计计时不清零 */
#define RELEASE_GRACE_MS  1000
/* BOOT 松开后再等这么久才复位，给引脚一点稳定时间 */
#define RESTART_DELAY_MS  1000

/**
 * 要清掉的「用户设置」。
 *
 * 命名空间与键名必须与各组件保持一致，这里集中列出来，
 * 恢复出厂到底动了什么一眼能看全。
 *
 * 每个命名空间整体擦除（nvs_erase_all）而不是逐键擦：
 * 任务栏的键是按 id 动态生成的（t1、t2……），逐键枚举迟早会漏。
 *
 * agent_wifi（WiFi 凭据）不在表里：那个命名空间归 net 管，
 * 由 net_clear_credentials() 清 —— 它的键有特殊语义
 * （「用户主动断开过」的标记要一起删掉），不跟其它命名空间一个待遇。
 *
 * agent_auth（管理口令）也不在表里：那个命名空间归 web_auth 管，
 * 由调用方先调 web_auth_reset_to_default()，免得重启前还用着旧口令。
 */
static const char *const s_erase_ns[] = {
    "agent_task",   /* 任务栏 */
    "agent_llm",    /* 模型 Key / 端点 / 模型名 */
    "agent_relay",  /* 继电器状态 */
    "agent_bl",     /* 背光亮度 */
};

/* 这几个变量跨任务读写：BOOT 监测任务写，httpd 任务读。
   都要 volatile —— 否则编译器可以把它们缓存进寄存器，跨任务的改动就看不见了。 */

/** 长按已触发，等待网页确认 */
static volatile bool     s_pending;
/** 确认有效期截止时刻（esp_timer 微秒） */
static volatile int64_t  s_pending_until_us;
/** 已安排重启，等 BOOT 松开 */
static volatile bool     s_restart_wait_release;
/** 允许重启的时刻（esp_timer 微秒） */
static volatile int64_t  s_restart_at_us;

/* ------------------------------------------------------------------ */
/* 内部工具                                                            */
/* ------------------------------------------------------------------ */

/**
 * 擦掉一个 NVS 命名空间里的所有键。
 *
 * 命名空间不存在不算错 —— 本来就是默认值的状态。
 */
static void erase_ns(const char *ns)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "打开 NVS %s 失败: %s", ns, esp_err_to_name(err));
        return;
    }

    err = nvs_erase_all(h);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "擦除 %s 失败: %s", ns, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "已擦除 %s", ns);
    }
    nvs_commit(h);
    nvs_close(h);
}

/**
 * 清 WiFi 凭据。
 *
 * 凭据归 net 组件管（agent_wifi 命名空间），这里调它的接口，
 * 不自己碰 NVS —— 免得两边对「键叫什么」的理解不一致。
 */
static void clear_wifi_credentials(void)
{
    net_clear_credentials();
}

/* ------------------------------------------------------------------ */
/* BOOT 键监测任务                                                      */
/* ------------------------------------------------------------------ */

/**
 * 一直盯着 BOOT 键。
 *
 * 累计计时：按住的总时长够了就触发，中间松开不到 RELEASE_GRACE_MS
 * 不作数（手抖、接触不良松一丝都不影响）。
 * 为什么要累计而不是「连续按住」：连续判定下，8 秒里任何一瞬间松开
 * 都会让计时归零重来，实际用起来就是「按半天没反应」。
 *
 * 同时负责执行「等 BOOT 松开再复位」这件事。
 */
static void boot_task(void *arg)
{
    int64_t press_at = 0;      /* 上一次采样的时刻，0 = 没按 */
    int64_t held_us = 0;       /* 累计按住时长 */
    int64_t release_at = 0;    /* 松开的起始时刻，0 = 没松 */
    bool    was_pressed = false;/* 上一次采样是不是按下的 */
    bool    triggered = false; /* 本轮是否已触发 */

    for (;;) {
        bool pressed = bsp_key_boot_pressed();
        int64_t now  = esp_timer_get_time();

        /* 按下/松开各打一条：按键到底有没有被读到，日志里一眼能分清
           「物理不灵」和「逻辑太苛刻」。 */
        if (pressed != was_pressed) {
            ESP_LOGI(TAG, "BOOT 键%s", pressed ? "按下" : "松开");
            was_pressed = pressed;
        }

        if (pressed) {
            if (press_at == 0) {
                press_at = now;
            } else {
                held_us += now - press_at;
            }
            press_at = now;
            release_at = 0;

            if (!triggered && held_us >= (int64_t)FACTORY_RESET_HOLD_MS * 1000) {
                triggered = true;
                s_pending = true;
                s_pending_until_us = esp_timer_get_time() +
                                    (int64_t)FACTORY_RESET_CONFIRM_MS * 1000;
                ESP_LOGW(TAG, "检测到 BOOT 键长按，累计 %lld 毫秒，等待网页端确认",
                         (long long)(held_us / 1000));
            }
        } else {
            if (press_at != 0) {
                held_us += now - press_at;
                press_at = 0;
            }
            if (held_us > 0) {
                if (release_at == 0) {
                    release_at = now;
                } else if (now - release_at >= (int64_t)RELEASE_GRACE_MS * 1000) {
                    /* 松开够久了，这一轮累计作废，重新开始数 */
                    held_us = 0;
                    release_at = 0;
                    triggered = false;
                }
            }
        }

        /* 复位必须发生在 BOOT 松开之后：GPIO28 是 strapping 引脚，
           复位瞬间为低会进下载模式，设备就再也起不来了。

           两段等待：先等松开，再等 RESTART_DELAY_MS 确认它一直松着。
           中间如果又被按下，就把复位取消掉重新等 —— 按着 BOOT 复位会变砖。 */
        if (s_restart_wait_release && !pressed) {
            s_restart_wait_release = false;
            s_restart_at_us = now + (int64_t)RESTART_DELAY_MS * 1000;
            ESP_LOGW(TAG, "BOOT 已松开，稍后重启");
        }
        if (s_restart_at_us) {
            if (pressed) {
                ESP_LOGW(TAG, "BOOT 又被按下了，暂缓重启");
                s_restart_at_us = 0;
                s_restart_wait_release = true;
            } else if (now >= s_restart_at_us) {
                ESP_LOGW(TAG, "恢复出厂完成，正在重启");
                esp_restart();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t factory_reset_init(void)
{
    if (xTaskCreate(boot_task, "boot_key", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "BOOT 监测任务创建失败");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "BOOT 键监测已启动，开机后长按 %d 秒可触发恢复出厂",
             FACTORY_RESET_HOLD_MS / 1000);
    return ESP_OK;
}

bool factory_reset_pending(void)
{
    if (!s_pending) {
        return false;
    }
    if (esp_timer_get_time() >= s_pending_until_us) {
        s_pending = false;
        ESP_LOGI(TAG, "等待确认已超时，本次触发作废");
        return false;
    }
    return true;
}

void factory_reset_clear_pending(void)
{
    s_pending = false;
}

esp_err_t factory_reset_apply(void)
{
    for (size_t i = 0; i < sizeof(s_erase_ns) / sizeof(s_erase_ns[0]); i++) {
        erase_ns(s_erase_ns[i]);
    }

    /* WiFi 凭据除了本模块的 NVS，驱动默认还会把自己那份 STA 配置也存进
       flash 并在开机时自动重连，不一起清掉的话下次启动照样连上旧网络。 */
    clear_wifi_credentials();

    s_pending = false;
    s_restart_wait_release = true;

    ESP_LOGW(TAG, "恢复出厂设置已执行，等待 BOOT 松开后重启");
    return ESP_OK;
}
