#include <inttypes.h>
#include <stdio.h>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

static const char *TAG = "hello_c5";

/** 打印一次心跳的间隔（毫秒）。 */
#define HEARTBEAT_INTERVAL_MS 5000

/**
 * 打印板子硬件真值：芯片信息、Flash 容量、PSRAM 容量、空闲堆。
 *
 * 这些值都从运行时读，不写死，用来和配置（sdkconfig / partitions.csv）对照。
 */
static void log_hardware_info(void)
{
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);

    ESP_LOGI(TAG, "芯片 revision: %d 核", chip_info.cores);

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) == ESP_OK) {
        ESP_LOGI(TAG, "Flash 容量: %" PRIu32 " 字节 (%.1f MB)", flash_size,
                 (double)flash_size / 1024.0 / 1024.0);
    } else {
        ESP_LOGE(TAG, "读取 Flash 容量失败");
    }

#if CONFIG_SPIRAM
    if (esp_psram_is_initialized()) {
        uint32_t psram_size = (uint32_t)esp_psram_get_size();
        ESP_LOGI(TAG, "PSRAM 容量: %" PRIu32 " 字节 (%.1f MB)", psram_size,
                 (double)psram_size / 1024.0 / 1024.0);
    } else {
        ESP_LOGW(TAG, "PSRAM 未初始化");
    }
#else
    ESP_LOGW(TAG, "本板未启用 PSRAM（CONFIG_SPIRAM=n）");
#endif

    ESP_LOGI(TAG, "剩余空闲堆: %" PRIu32 " 字节", (uint32_t)esp_get_free_heap_size());
}

void app_main(void)
{
    ESP_LOGI(TAG, "hello_c5 启动 —— ESP-IDF %s", esp_get_idf_version());

    log_hardware_info();

    while (1) {
        ESP_LOGI(TAG, "心跳");
        vTaskDelay(pdMS_TO_TICKS(HEARTBEAT_INTERVAL_MS));
    }
}
