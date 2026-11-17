/**
 * @file bsp.c
 * @brief 板级支持层实现。
 */
#include "bsp.h"

#include <string.h>

#include "bsp_pins.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp";

/* 背光 PWM：GPIO2 → R13(1K) → Q1 基极，R14(10K) 下拉到地，Q1 集电极接背光 LEDK。
   GPIO2 输出高电平时 Q1 导通、LEDK 接地、背光有电流；所以背光是高电平点亮。
   用 LEDC 出 PWM 做亮度调节（C5 上 LEDC 走 GPIO matrix，任意 GPIO 都能挂）。 */
#define BL_LEDC_MODE  LEDC_LOW_SPEED_MODE
#define BL_LEDC_CH    LEDC_CHANNEL_0
#define BL_LEDC_TIMER LEDC_TIMER_0
#define BL_PWM_FREQ_HZ 25000 /* 25kHz：太高会有电感啸叫，太低会看到频闪 */
#define BL_PWM_RES     10
#define BL_PWM_MAX     ((1U << BL_PWM_RES) - 1)

/* BOOT 键短按循环的背光档位。R15 短接成 0Ω 时靠占空比限流，
   现场按着调比反复烧录方便。 */
static const uint8_t s_bl_duty_steps[] = {5, 10, 15, 20, 30, 50, 100};
#define BL_DUTY_STEP_COUNT (sizeof(s_bl_duty_steps) / sizeof(s_bl_duty_steps[0]))

static uint8_t s_bl_duty = BSP_BACKLIGHT_DEFAULT_DUTY;

static void bsp_key_task(void *arg);

static i2c_master_bus_handle_t s_i2c_bus;
static bool s_led_on;

esp_err_t bsp_init(void)
{
    ESP_LOGI(TAG, "板级初始化");

    /* 背光：GPIO2 用 LEDC 输出 PWM，占空比即亮度。初始全灭。 */
    ledc_timer_config_t bl_timer = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = BL_PWM_RES,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = BL_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&bl_timer));

    ledc_channel_config_t bl_ch = {
        .gpio_num = BSP_PIN_LED,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CH,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&bl_ch));
    s_led_on = false;

    /* BOOT 键：GPIO28，板上有 R16 10K 上拉，按下接地 */
    gpio_config_t key_cfg = {
        .pin_bit_mask = 1ULL << BSP_PIN_KEY_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key_cfg));

    /* 按键任务：BOOT 短按循环背光档位，方便现场调亮度 */
    xTaskCreate(bsp_key_task, "bsp_key", 2048, NULL, 4, NULL);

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
    /* 高电平点亮：GPIO2 高 → Q1 导通 → LEDK 接地 → 背光有电流。
       点亮用默认占空比而不是 100% —— R15 短接成 0Ω 后必须靠 PWM 限流。 */
    bsp_backlight_set_duty(on ? BSP_BACKLIGHT_DEFAULT_DUTY : 0);
}

esp_err_t bsp_backlight_set_duty(uint8_t duty_percent)
{
    if (duty_percent > 100) {
        duty_percent = 100;
    }

    uint32_t duty = (uint32_t)duty_percent * BL_PWM_MAX / 100;
    ESP_RETURN_ON_ERROR(ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CH, duty), TAG, "设置背光占空比失败");
    ESP_RETURN_ON_ERROR(ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CH), TAG, "更新背光占空比失败");

    s_led_on = (duty_percent > 0);
    s_bl_duty = duty_percent;
    ESP_LOGI(TAG, "背光占空比 %u%%", duty_percent);
    return ESP_OK;
}

/**
 * @brief 按键扫描任务：BOOT 短按一次，背光档位在预设表里循环。
 *
 * 去抖：连续两次采样（100ms）都是按下状态才算一次有效按下。
 */
static void bsp_key_task(void *arg)
{
    (void)arg;
    bool last_pressed = false;
    int stable_count = 0;

    while (true) {
        bool pressed = (gpio_get_level(BSP_PIN_KEY_BOOT) == 0);

        if (pressed == last_pressed) {
            stable_count++;
        } else {
            stable_count = 0;
            last_pressed = pressed;
        }

        /* 稳定按下 100ms 且刚才是抬起状态 → 一次有效短按 */
        if (pressed && stable_count == 1) {
            size_t idx = 0;
            for (size_t i = 0; i < BL_DUTY_STEP_COUNT; i++) {
                if (s_bl_duty_steps[i] == s_bl_duty) {
                    idx = i;
                    break;
                }
            }
            idx = (idx + 1) % BL_DUTY_STEP_COUNT;
            ESP_LOGI(TAG, "BOOT 键：背光档位 -> %u%%", s_bl_duty_steps[idx]);
            bsp_backlight_set_duty(s_bl_duty_steps[idx]);
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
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
