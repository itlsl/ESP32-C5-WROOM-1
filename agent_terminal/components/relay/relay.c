/**
 * @file relay.c
 * @brief 继电器控制实现。
 */
#include "relay.h"

#include "bsp_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "relay";

/* 继电器状态单独开一个 NVS 命名空间，不跟 WiFi 凭据、模型配置混在一起。
 * 值是一个位图：bit0 = 继电器 1，bit1 = 继电器 2。 */
#define RELAY_NVS_NAMESPACE "agent_relay"
#define RELAY_NVS_KEY_STATE "state"

static const gpio_num_t s_relay_pins[RELAY_COUNT] = {
    BSP_PIN_RELAY1,
    BSP_PIN_RELAY2,
};

static bool s_relay_state[RELAY_COUNT];

/**
 * @brief 每路继电器「从什么时候开始吸合的」（微秒）。
 *
 * 0 = 没吸合。吸合超时靠它判断 —— 见 relay_tick()。
 * 原来这里挂的是 esp_timer，但定时器回调里写 NVS 不安全
 * （nvs_commit 可能要擦页，会把 esp_timer 任务堵住几十毫秒），
 * 而超时**必须**落盘才能避免「重启→又吸回去→再超时」的死循环。
 * 所以改成由调度线程每秒调 relay_tick() 来判。
 */
static uint64_t s_on_since_us[RELAY_COUNT];

/**
 * @brief 每一路「吸合起始时刻」有没有效。
 *
 * 单独一个标志，不靠「时刻是不是 0」来判断 ——
 * esp_timer_get_time() 在极早期有可能正好返回 0，
 * 那样就会把「吸合了但没计时」误当成「没吸合」，超时保护直接失效。
 */
static bool s_on_since_valid[RELAY_COUNT];

/** 只动手硬件和内存状态，不落盘 —— 开机恢复上次状态时用，免得又写一遍 flash。 */
static void relay_apply(relay_id_t id, bool on)
{
    /* ULN2003 是反相驱动：输入高 → 输出拉低 → 线圈通电 → 继电器吸合 */
    gpio_set_level(s_relay_pins[id], on ? 1 : 0);
    s_relay_state[id] = on;
#if CONFIG_RELAY_MAX_ON_SEC > 0
    if (on) {
        s_on_since_us[id] = esp_timer_get_time();
        s_on_since_valid[id] = true;
    } else {
        s_on_since_us[id] = 0;
        s_on_since_valid[id] = false;
    }
#endif
    ESP_LOGI(TAG, "继电器 %d -> %s", (int)id + 1, on ? "吸合" : "断开");
}

/** 读回上次断电/复位前的状态位图。没有记录或读取失败都返回 0（全断开）。 */
static uint8_t relay_state_load(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(RELAY_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_OK) {
        uint8_t bits = 0;
        err = nvs_get_u8(h, RELAY_NVS_KEY_STATE, &bits);
        nvs_close(h);
        if (err == ESP_OK) {
            return bits;
        }
    }
    ESP_LOGI(TAG, "没有已保存的继电器状态，按全断开启动");
    return 0;
}

/** 把当前两路状态写进 NVS。存失败只告警，不打断开关动作本身。 */
static void relay_state_save(void)
{
    uint8_t bits = 0;
    for (int i = 0; i < RELAY_COUNT; i++) {
        if (s_relay_state[i]) {
            bits |= 1U << i;
        }
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(RELAY_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, RELAY_NVS_KEY_STATE, bits);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "继电器状态保存失败: %s", esp_err_to_name(err));
    }
}

esp_err_t relay_init(void)
{
    ESP_LOGI(TAG, "继电器初始化");

    uint64_t mask = 0;
    for (int i = 0; i < RELAY_COUNT; i++) {
        mask |= 1ULL << s_relay_pins[i];
    }
    gpio_config_t cfg = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));

    for (int i = 0; i < RELAY_COUNT; i++) {
        gpio_set_level(s_relay_pins[i], 0);
        s_relay_state[i] = false;
    }

#if CONFIG_RELAY_MAX_ON_SEC > 0
    ESP_LOGW(TAG, "继电器最大连续通电时长：%d 秒（到点强制断开，由调度线程判定）",
             CONFIG_RELAY_MAX_ON_SEC);
#else
    ESP_LOGI(TAG, "继电器通电时长不限（要上限改 CONFIG_RELAY_MAX_ON_SEC）");
#endif

    /* 恢复上次断电/复位前的开关状态。
     * 恢复出来的吸合同样受吸合时长上限管 —— relay_apply() 会记下起始时刻。 */
    uint8_t saved = relay_state_load();
    for (int i = 0; i < RELAY_COUNT; i++) {
        if (saved & (1U << i)) {
            relay_apply((relay_id_t)i, true);
        }
    }
    return ESP_OK;
}

esp_err_t relay_set(relay_id_t id, bool on)
{
    if (id >= RELAY_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    bool changed = (s_relay_state[id] != on);
    relay_apply(id, on);
    /* 状态没变就不写 flash —— 任务反复下发同一个动作时不白白磨损 NVS */
    if (changed) {
        relay_state_save();
    }
    return ESP_OK;
}

bool relay_get(relay_id_t id)
{
    if (id >= RELAY_COUNT) {
        return false;
    }
    return s_relay_state[id];
}

esp_err_t relay_set_all(bool on)
{
    esp_err_t err = ESP_OK;
    for (int i = 0; i < RELAY_COUNT; i++) {
        esp_err_t e = relay_set((relay_id_t)i, on);
        if (e != ESP_OK) {
            err = e;
        }
    }
    return err;
}

uint8_t relay_tick(void)
{
#if CONFIG_RELAY_MAX_ON_SEC > 0
    uint8_t timed_out = 0;
    uint64_t now = esp_timer_get_time();
    uint64_t limit_us = (uint64_t)CONFIG_RELAY_MAX_ON_SEC * 1000000ULL;

    for (int i = 0; i < RELAY_COUNT; i++) {
        if (!s_relay_state[i] || !s_on_since_valid[i]) {
            continue;
        }
        if (now - s_on_since_us[i] < limit_us) {
            continue;
        }
        ESP_LOGW(TAG, "继电器 %d 吸合超过 %d 秒，强制断开", i + 1,
                 CONFIG_RELAY_MAX_ON_SEC);
        /* 走 relay_set 而不是 relay_apply：要落盘 ——
           不落盘的话重启后继电器又吸回去，下次再吸、再超时、再重启。 */
        relay_set((relay_id_t)i, false);
        timed_out |= (uint8_t)(1U << i);
    }
    return timed_out;
#else
    return 0;
#endif
}
