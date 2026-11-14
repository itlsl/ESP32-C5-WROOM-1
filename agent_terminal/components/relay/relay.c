/**
 * @file relay.c
 * @brief 继电器控制实现。
 */
#include "relay.h"

#include "bsp_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "relay";

static const gpio_num_t s_relay_pins[RELAY_COUNT] = {
    BSP_PIN_RELAY1,
    BSP_PIN_RELAY2,
};

static bool s_relay_state[RELAY_COUNT];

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
    return ESP_OK;
}

esp_err_t relay_set(relay_id_t id, bool on)
{
    if (id >= RELAY_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    /* ULN2003 是反相驱动：输入高 → 输出拉低 → 线圈通电 → 继电器吸合 */
    gpio_set_level(s_relay_pins[id], on ? 1 : 0);
    s_relay_state[id] = on;
    ESP_LOGI(TAG, "继电器 %d -> %s", (int)id + 1, on ? "吸合" : "断开");
    return ESP_OK;
}

bool relay_get(relay_id_t id)
{
    if (id >= RELAY_COUNT) {
        return false;
    }
    return s_relay_state[id];
}
