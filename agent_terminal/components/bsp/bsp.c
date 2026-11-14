/**
 * @file bsp.c
 * @brief 板级支持层实现。
 */
#include "bsp.h"

#include <string.h>

#include "bsp_pins.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"

static const char *TAG = "bsp";

static i2c_master_bus_handle_t s_i2c_bus;
static bool s_led_on;

esp_err_t bsp_init(void)
{
    ESP_LOGI(TAG, "板级初始化");

    /* LED / 背光：低电平点亮（经 Q1 反相），初始关闭 */
    gpio_config_t led_cfg = {
        .pin_bit_mask = 1ULL << BSP_PIN_LED,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&led_cfg));
    gpio_set_level(BSP_PIN_LED, 0);
    s_led_on = false;

    /* BOOT 键：GPIO0 板上带上拉，按下为低 */
    gpio_config_t key_cfg = {
        .pin_bit_mask = 1ULL << BSP_PIN_KEY_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key_cfg));

    /* 共享 I2C 总线：ES8311 与温度采集模块挂在同一条线上 */
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = BSP_PIN_I2C_SDA,
        .scl_io_num = BSP_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &s_i2c_bus));
    ESP_LOGI(TAG, "I2C 总线就绪 (SDA=%d SCL=%d)", BSP_PIN_I2C_SDA, BSP_PIN_I2C_SCL);

    return ESP_OK;
}

void bsp_led_set(bool on)
{
    gpio_set_level(BSP_PIN_LED, on ? 0 : 1);
    s_led_on = on;
}

bool bsp_led_get(void)
{
    return s_led_on;
}

void bsp_display_backlight_set(bool on)
{
    /* 与板载 LED 共用 GPIO2，行为完全一致 */
    bsp_led_set(on);
}

bool bsp_key_boot_pressed(void)
{
    return gpio_get_level(BSP_PIN_KEY_BOOT) == 0;
}

i2c_master_bus_handle_t bsp_i2c_bus(void)
{
    return s_i2c_bus;
}

esp_err_t bsp_i2c_add_device(uint8_t addr, i2c_master_dev_handle_t *out_dev)
{
    if (s_i2c_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = BSP_I2C_CLK_HZ,
    };
    return i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, out_dev);
}
