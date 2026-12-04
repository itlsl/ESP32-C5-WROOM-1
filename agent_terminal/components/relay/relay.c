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

/* 每路一个吸合超时定时器：到点强制断开。
 * 只在 CONFIG_RELAY_MAX_ON_SEC > 0 时才建 —— 默认「不限时」，不占定时器。 */
#if CONFIG_RELAY_MAX_ON_SEC > 0
static esp_timer_handle_t s_on_timer[RELAY_COUNT];
#endif

/** 吸合到上限：强制断开。 */
static void on_max_on_reached(void *arg)
{
    relay_id_t id = (relay_id_t)(uintptr_t)arg;
    ESP_LOGW(TAG, "继电器 %d 吸合超过 %d 秒，强制断开", (int)id + 1,
             CONFIG_RELAY_MAX_ON_SEC);
    relay_set(id, false);
}

/** 只动手硬件和内存状态，不落盘 —— 开机恢复上次状态时用，免得又写一遍 flash。 */
static void relay_apply(relay_id_t id, bool on)
{
    /* ULN2003 是反相驱动：输入高 → 输出拉低 → 线圈通电 → 继电器吸合 */
    gpio_set_level(s_relay_pins[id], on ? 1 : 0);
    s_relay_state[id] = on;
    ESP_LOGI(TAG, "继电器 %d -> %s", (int)id + 1, on ? "吸合" : "断开");

#if CONFIG_RELAY_MAX_ON_SEC > 0
    /* 吸合就重新计时；断开就取消 */
    esp_timer_stop(s_on_timer[id]);
    if (on) {
        esp_timer_start_once(s_on_timer[id],
                             (uint64_t)CONFIG_RELAY_MAX_ON_SEC * 1000000ULL);
    }
#endif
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
    for (int i = 0; i < RELAY_COUNT; i++) {
        esp_timer_create_args_t args = {
            .callback = on_max_on_reached,
            .arg = (void *)(uintptr_t)i,
            .name = "relay_max_on",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_on_timer[i]));
    }
    ESP_LOGW(TAG, "继电器最大连续通电时长：%d 秒（到点强制断开）",
             CONFIG_RELAY_MAX_ON_SEC);
#else
    ESP_LOGI(TAG, "继电器通电时长不限（要上限改 CONFIG_RELAY_MAX_ON_SEC）");
#endif

    /* 恢复上次断电/复位前的开关状态。定时器建好之后才能恢复，
     * 这样恢复吸合的那一路同样受吸合时长上限管。 */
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
