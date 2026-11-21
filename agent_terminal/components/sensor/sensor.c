/**
 * @file sensor.c
 * @brief 温度采集：NTC 热敏电阻接在板边 CN1（IO4 + GND）。
 *
 * 分压拓扑（板载 R18 = 10kΩ 上拉，C31 = 100nF 滤波）：
 *   3V3 ── Rp(10k) ── IO4 ── NTC ── GND
 *   ADC 端电压 V = VCC * R_ntc / (Rp + R_ntc)
 * 换算与判据照搬 ../ESP32-WROOM-32E/multi_zone_thermo 的 temp_sensors 组件。
 *
 * 读数会抖（19℃ 跳到 17℃ 再跳回来），软件分三层压：
 *   ① 样本间隔 20ms —— 单次采样可能正好撞上 WiFi 发射的电流尖峰，
 *      那一下 3.3V 轨会跌，ADC 的参考跟着跌，读数凭空低一两度；
 *      把 8 个样本摊到 160ms 里，撞上的和没撞上的互相抵消。
 *   ② 8 个样本取中位数 —— 比平均值更抗单点尖峰。
 *   ③ 一阶低通（EMA）—— 时间常数约 7 秒，稳态抖动压到 ±0.2℃ 以内。
 *
 * 采样放在独立任务里按固定周期跑，对外只给最近一次的滤波结果：
 * 这样读数与调用频率无关（Web 每 2 秒问一次、屏幕每 3 秒问一次，
 * 共用一个滤波器会互相偷采样），调用方也不用等采样。
 */
#include "sensor.h"

#include <math.h>

#include "bsp_pins.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/adc_channel.h"

static const char *TAG = "sensor";

/* CN1.2 = IO4，在 C5 上就是 ADC1 的第 3 通道（见 IDF 的 soc/esp32c5 adc_channel.h）。
   换引脚时这条断言会挡住「引脚改了、通道没改」的错。 */
_Static_assert(ADC1_CHANNEL_3_GPIO_NUM == BSP_PIN_TEMP_ADC, "CN1 的 IO4 必须是 ADC1 通道 3");

/* NTC B395010K（R25 = 10kΩ，B = 3950K） */
#define NTC_R25_OHMS 10000.0f
#define NTC_BETA 3950.0f
#define NTC_T0_K 298.15f

/* 板载上拉 R18 = 10kΩ，接在 IO4 与 3V3 之间 */
#define PULLUP_OHMS 10000.0f
#define VCC_MV 3300.0f

/* 无校准时的兜底量程换算：12dB 量程理论上限约 3.1V */
#define RAW_FULL_SCALE 4095
#define MV_FULL_SCALE 3100

/* NTC 开路时的等效阻值上限：-10℃ 时真实 NTC 约 58kΩ，超过 100kΩ 一定是没插 */
#define R_NTC_OPEN_OHMS 100000.0f

/* 合理温度区间（℃）：超出视为读数错误（接线没插好、上拉不符等） */
#define TEMP_MIN_VALID_C (-10.0f)
#define TEMP_MAX_VALID_C (100.0f)

/* 采样节奏 */
#define SAMPLE_PERIOD_MS 1000 /* 采样周期 */
#define SAMPLE_COUNT 8        /* 每周期取几个样本 */
#define SAMPLE_GAP_MS 20      /* 样本之间的间隔，用来摊开 WiFi 发射尖峰 */

/* 一阶低通系数：y += (x - y) * ALPHA。时间常数 ≈ 采样周期 / ALPHA ≈ 7 秒 */
#define FILTER_ALPHA 0.15f

/* 连续几次采到无效读数才判为掉线 —— 偶发一次坏值不该让页面闪「--」 */
#define INVALID_STREAK 3

static adc_oneshot_unit_handle_t s_unit;
static adc_cali_handle_t s_cali;

/* 滤波状态与对外缓存 */
static float s_filtered;
static bool s_filtered_valid;
static volatile float s_latest;
static volatile bool s_latest_valid;
static int s_invalid_streak;
static int s_invalid_log_count;

/**
 * 由 ADC 端电压换算 NTC 温度（℃）。
 *
 * 判据跟参考项目一致，分压接错时最容易在这里翻车：
 * NTC 没插时下支路开路，引脚被上拉拉到电源轨附近（实测约 3.16V），
 * 反解出的等效阻值高达 234kΩ，贝塞尔公式算出来是 -32℃ ——
 * 一个看起来完全合法、实际是假的低温值。
 * 所以用电压判据 + 阻值判据两道挡住开路，越界温度一律当无效。
 */
static esp_err_t ntc_mv_to_temp(float mv, float *out_celsius)
{
    /* 电压太低是短路，接近电源轨是开路（NTC 没插） */
    if (mv <= 1.0f || mv >= VCC_MV * 0.95f) {
        return ESP_ERR_NOT_FOUND;
    }

    /* 反解分压：R_ntc = Rp / (VCC/V - 1)。是「除」不是「乘」 */
    float r_ntc = PULLUP_OHMS / (VCC_MV / mv - 1.0f);
    /* 供电电压偏低时电压判据可能漏过，靠阻值兜住 */
    if (r_ntc <= 0.0f || r_ntc > R_NTC_OPEN_OHMS) {
        return ESP_ERR_NOT_FOUND;
    }

    /* 贝塞尔方程 */
    float t_k = 1.0f / (1.0f / NTC_T0_K + logf(r_ntc / NTC_R25_OHMS) / NTC_BETA);
    float t_c = t_k - 273.15f;

    if (t_c < TEMP_MIN_VALID_C || t_c > TEMP_MAX_VALID_C) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_celsius = t_c;
    return ESP_OK;
}

/** 读一次 ADC 并换算成温度（℃）。 */
static esp_err_t read_one_sample(float *out_celsius)
{
    int mv = 0;
    esp_err_t err;
    if (s_cali) {
        err = adc_oneshot_get_calibrated_result(s_unit, s_cali, ADC_CHANNEL_3, &mv);
    } else {
        int raw = 0;
        err = adc_oneshot_read(s_unit, ADC_CHANNEL_3, &raw);
        mv = raw * MV_FULL_SCALE / RAW_FULL_SCALE;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IO4 采样失败: %s", esp_err_to_name(err));
        return err;
    }
    return ntc_mv_to_temp((float)mv, out_celsius);
}

/**
 * 取 SAMPLE_COUNT 个样本的中位数换算成温度（℃）。
 *
 * 用中位数而不是平均值：单个样本被 WiFi 尖峰打飞时，
 * 平均值会被拖走一大截，中位数只丢掉那一个点。
 */
static esp_err_t read_median_temperature(float *out_celsius)
{
    float samples[SAMPLE_COUNT];
    int got = 0;

    for (int i = 0; i < SAMPLE_COUNT; i++) {
        float v;
        if (read_one_sample(&v) == ESP_OK) {
            samples[got++] = v;
        }
        if (i + 1 < SAMPLE_COUNT) {
            vTaskDelay(pdMS_TO_TICKS(SAMPLE_GAP_MS));
        }
    }
    if (got == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    /* 插入排序取中位数（样本只有几个，够用） */
    for (int i = 1; i < got; i++) {
        float key = samples[i];
        int j = i - 1;
        while (j >= 0 && samples[j] > key) {
            samples[j + 1] = samples[j];
            j--;
        }
        samples[j + 1] = key;
    }
    *out_celsius = samples[got / 2];
    return ESP_OK;
}

/** 采样任务：固定周期采样 → 中位数 → 低通滤波 → 写缓存。 */
static void sensor_task(void *arg)
{
    for (;;) {
        int64_t start = esp_timer_get_time();

        float sample;
        if (read_median_temperature(&sample) == ESP_OK) {
            s_invalid_streak = 0;
            if (!s_filtered_valid) {
                s_filtered = sample;
                s_filtered_valid = true;
            } else {
                s_filtered += (sample - s_filtered) * FILTER_ALPHA;
            }
            s_latest = s_filtered;
            s_latest_valid = true;
        } else {
            if (++s_invalid_streak >= INVALID_STREAK) {
                s_latest_valid = false;
            }
            if (++s_invalid_log_count % (INVALID_STREAK * 30) == 1) {
                ESP_LOGW(TAG, "温度读数无效，检查 CN1 上的 NTC 是否接好");
            }
        }

        /* 扣掉采样耗时，保证周期就是 SAMPLE_PERIOD_MS */
        int64_t spent_ms = (esp_timer_get_time() - start) / 1000;
        int wait_ms = SAMPLE_PERIOD_MS - (int)spent_ms;
        if (wait_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
        }
    }
}

esp_err_t sensor_init(void)
{
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC1 单元创建失败: %s", esp_err_to_name(err));
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_oneshot_config_channel(s_unit, ADC_CHANNEL_3, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IO4(ADC1_CH3) 通道配置失败: %s", esp_err_to_name(err));
        return err;
    }

    /* eFuse 校准不可用时不报错，改用未校准的粗略换算继续工作。
       C5 只支持曲线拟合（IDF 6.1 已移除 line fitting 方案）。 */
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = ADC_CHANNEL_3,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC 校准创建失败(%s)，改用未校准换算", esp_err_to_name(err));
        s_cali = NULL;
    }

    if (xTaskCreate(sensor_task, "sensor", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "采样任务创建失败");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "温度采集就绪：NTC 接 CN1(IO4)，1 秒一采，中位数 + 低通滤波");
    return ESP_OK;
}

esp_err_t sensor_read_temperature(float *out_celsius)
{
    if (out_celsius == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_latest_valid) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_celsius = s_latest;
    return ESP_OK;
}
