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
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp";

/* 背光 PWM：GPIO2 → R13(1K) → Q1 基极，R14(10K) 下拉到地，Q1 集电极接背光 LEDK。
   GPIO2 输出高电平时 Q1 导通、LEDK 接地、背光有电流；所以背光是高电平点亮。
   用 LEDC 出 PWM 做亮度调节（C5 上 LEDC 走 GPIO matrix，任意 GPIO 都能挂）。
   限流电阻 R15 现在是 5.1Ω，满占空比约 60mA（屏的 IF 规格 60~75mA）。 */
#define BL_LEDC_MODE  LEDC_LOW_SPEED_MODE
#define BL_LEDC_CH    LEDC_CHANNEL_0
#define BL_LEDC_TIMER LEDC_TIMER_0
#define BL_PWM_FREQ_HZ 25000 /* 25kHz：太高会有电感啸叫，太低会看到频闪 */
#define BL_PWM_RES     10
#define BL_PWM_MAX     ((1U << BL_PWM_RES) - 1)

/* 背光亮度存在 NVS 里，重启后恢复上次设定。
   命名空间单独开一个，不跟 net 的 WiFi 凭据混在一起。 */
#define NVS_NS_BLINIGHT "agent_bl"
#define NVS_KEY_DUTY "duty"

static uint8_t s_bl_duty = BSP_BACKLIGHT_DEFAULT_DUTY;

/**
 * @brief 背光落盘的节流。
 *
 * 原来每调一次亮度就写一次 NVS。任务可以每秒改一次亮度 ——
 * 那就是每秒擦一次 flash，几周就把这一小块写坏了。
 *
 * 现在两条规矩：值没变不写；变了也最多 5 秒写一次。
 * 代价是「改完亮度 5 秒内立刻断电」会丢掉这次改动 —— 可以接受。
 */
#define BL_SAVE_MIN_INTERVAL_SEC 5

/** 上次落盘的亮度（0xFF = 还没落过盘）。 */
static uint8_t s_bl_saved_duty = 0xFF;

/** 上次落盘的时刻（epoch 秒）。 */
static int64_t s_bl_last_save_at;

static i2c_master_bus_handle_t s_i2c_bus;
static bool s_led_on;

/** 读回上次保存的背光占空比；没有记录就用默认值。 */
static void bl_load(void)
{
    ESP_LOGI(TAG, "背光亮度：开始读取上次设定");
    ESP_ERROR_CHECK(nvs_flash_init());

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_BLINIGHT, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "背光亮度：命名空间打不开(%s)，用默认 %u%%", esp_err_to_name(err), s_bl_duty);
        return;
    }
    uint8_t v = 0;
    err = nvs_get_u8(h, NVS_KEY_DUTY, &v);
    if (err == ESP_OK && v <= BSP_BACKLIGHT_DUTY_MAX) {
        s_bl_duty = v;
        ESP_LOGI(TAG, "恢复背光占空比 %u%%", v);
    } else {
        ESP_LOGI(TAG, "背光亮度：读取失败(%s)，用默认 %u%%", esp_err_to_name(err), s_bl_duty);
    }
    nvs_close(h);
    /* 读回来的就是「已经落过盘的值」—— 别再写一遍 */
    s_bl_saved_duty = s_bl_duty;
}

/** 保存背光占空比。存失败只影响「重启后保持」，不打断当前操作。 */
static void bl_save(uint8_t duty)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_BLINIGHT, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "背光亮度：写入前打开命名空间失败(%s)", esp_err_to_name(err));
        return;
    }
    err = nvs_set_u8(h, NVS_KEY_DUTY, duty);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    ESP_LOGI(TAG, "背光亮度：写入 %u%% -> %s", duty, esp_err_to_name(err));
    nvs_close(h);
}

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

    /* BOOT 键：GPIO28，板上有 R16 10K 上拉，按下接地。
       只做输入，不再承担背光调节 —— 亮度改由本地 Web 页的滑块控制，
       这个键留给后面的功能用。 */
    gpio_config_t key_cfg = {
        .pin_bit_mask = 1ULL << BSP_PIN_KEY_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key_cfg));

    /* 恢复上次保存的背光亮度（没有记录就是默认值 60%） */
    bl_load();
    bsp_backlight_set_duty(s_bl_duty);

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
       点亮时沿用**当前设定**的占空比，不要用默认值把用户在 Web 上调好的亮度盖掉。 */
    bsp_backlight_set_duty(on ? s_bl_duty : 0);
}

esp_err_t bsp_backlight_set_duty(uint8_t duty_percent)
{
    /* 最后一道防线：占空比不得超过 BSP_BACKLIGHT_DUTY_MAX */
    if (duty_percent > BSP_BACKLIGHT_DUTY_MAX) {
        duty_percent = BSP_BACKLIGHT_DUTY_MAX;
    }

    uint32_t duty = (uint32_t)duty_percent * BL_PWM_MAX / 100;
    ESP_RETURN_ON_ERROR(ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CH, duty), TAG, "设置背光占空比失败");
    ESP_RETURN_ON_ERROR(ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CH), TAG, "更新背光占空比失败");

    s_led_on = (duty_percent > 0);
    s_bl_duty = duty_percent;

    /* 落盘节流：值没变不写；变了也最多 5 秒写一次（见 s_bl_saved_duty 那段注释） */
    int64_t now = esp_timer_get_time() / 1000000;
    if (duty_percent != s_bl_saved_duty &&
        (now - s_bl_last_save_at) >= BL_SAVE_MIN_INTERVAL_SEC) {
        bl_save(duty_percent);
        s_bl_saved_duty = duty_percent;
        s_bl_last_save_at = now;
    }

    ESP_LOGI(TAG, "背光占空比 %u%%", duty_percent);
    return ESP_OK;
}

uint8_t bsp_backlight_get_duty(void)
{
    return s_bl_duty;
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
