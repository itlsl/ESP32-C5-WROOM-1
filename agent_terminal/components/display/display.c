/**
 * @file display.c
 * @brief 显示屏实现。面板驱动待屏幕到货后接入，当前只做接口与背光。
 */
#include "display.h"

#include "bsp.h"
#include "bsp_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "display";

esp_err_t display_init(void)
{
    ESP_LOGI(TAG, "显示屏初始化（面板驱动未接入，仅准备控制脚）");

    /* 复位脚 */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << BSP_PIN_LCD_RST,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&rst_cfg));
    gpio_set_level(BSP_PIN_LCD_RST, 1);

    display_backlight_set(false);
    return ESP_OK;
}

esp_err_t display_backlight_set(bool on)
{
    bsp_display_backlight_set(on);
    ESP_LOGI(TAG, "背光 -> %s", on ? "开" : "关");
    return ESP_OK;
}

esp_err_t display_draw(const uint16_t *pixels, size_t pixel_count)
{
    (void)pixels;
    (void)pixel_count;
    ESP_LOGW(TAG, "面板驱动尚未接入，display_draw 未实现");
    return ESP_ERR_NOT_SUPPORTED;
}
