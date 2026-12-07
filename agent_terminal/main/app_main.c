/**
 * @file app_main.c
 * @brief agent_terminal 入口：按依赖顺序初始化各组件，然后交给应用层状态机。
 */
#include <stdio.h>

#include "agent.h"
#include "app.h"
#include "bsp.h"
#include "bsp_pins.h"
#include "display.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "factory_reset.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "taskmgr.h"
#include "ui.h"
#include "web.h"

static const char *TAG = "app_main";

void app_main(void)
{
    ESP_LOGI(TAG, "==== agent_terminal 启动 ====");
    ESP_LOGI(TAG, "复位原因 %d（9=棕断）", (int)esp_reset_reason());

    /* 新固件起来了：告诉 bootloader「我活了」，别回滚。
     *
     * 这行必须是 app_main 的第一件事 —— 放在后面的话，
     * app_main 之前就崩掉的话 bootloader 会认定新固件不行，
     * 下次复位自动切回旧分区。放在最前面，回滚的兜底窗口就很小。
     *
     * 已经在跑的分区（不是刚 OTA 进来的）状态本来就是 VALID，
     * 这句会返回 ESP_ERR_NOT_FOUND，属正常情况，不用当错误。 */
    esp_ota_mark_app_valid_cancel_rollback();

    /* 板级：LED、按键、共享 I2C 总线 */
    ESP_ERROR_CHECK(bsp_init());

    /* 长按 BOOT 键恢复出厂 / 恢复初始口令。
     * 必须放在 bsp_init() 之后（BOOT 键的 GPIO 是那里配的），
     * 也要放在 web_start() 之前 —— 长按一旦触发，网页端要能立刻查到这个状态。 */
    ESP_ERROR_CHECK(factory_reset_init());

    /* 显示屏 */
    if (display_init() == ESP_OK) {
        ESP_LOGI(TAG, "显示屏初始化完成");
    } else {
        ESP_LOGE(TAG, "显示屏初始化失败，继续启动以便观察日志");
    }

    /* 外设 */
    ESP_ERROR_CHECK(sensor_init());
    ESP_ERROR_CHECK(relay_init());

    /* 网络：APSTA（配网热点 + 手机热点）+ 本地 Web。
     *
     * 供电注意：WiFi 射频校准（phy_init）的瞬时电流尖峰会压塌 3.3V 轨导致棕断复位，
     * 已通过 sdkconfig 的 CONFIG_ESP_PHY_RF_CAL_NONE 跳过运行时校准来规避
     * （eFuse 里有出厂 RF 数据）。若要改回 PARTIAL/FULL，必须先补足供电余量。 */
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_ERROR_CHECK(net_init());
    ESP_ERROR_CHECK(net_start());

    /* 任务模块：定时/条件/流程三类任务 + 调度器。
     * 放在 net_init 之后 —— 任务表存在 NVS 里，NVS 要先初始化好。
     * 时间源由 net 提供：联网校时，或上电时从 RTC 快照接回上次的时间
     * （都没成时 net_time_now() 返回 -1，那时定时任务建不了，条件任务不受影响）。 */
    ESP_ERROR_CHECK(task_init());
    task_set_now_cb(net_time_now);

    /* 智能体：模型客户端 + 会话编排。
     * 放在 net_init 之后 —— API Key 存在 NVS 里，NVS 要先初始化好。
     * 没有配 Key 也能启动，只是聊天那边会提示先配置。 */
    ESP_ERROR_CHECK(llm_init());
    ESP_ERROR_CHECK(agent_init());

    /* 屏幕交给 UI 任务：仪表盘页 12 秒（每秒刷新）与小智页 3 秒轮播。
     * 必须放在 net_init / llm_init 之后 —— 第一帧就要读时间（net）和模型名（llm，
     * 存在 NVS 里），放前面会让开机的头一秒显示占位符。 */
    ESP_ERROR_CHECK(ui_start());

    ESP_ERROR_CHECK(web_start());

    /* 背光：R15 已换成 5.1Ω，满占空比约 60mA（屏的 IF 规格内），
     * 之前「0Ω 短接 → 200~300mA 压塌 3.3V 轨」的顾虑已解除。 */
    ESP_ERROR_CHECK(display_backlight_set(true));

    /* 应用状态机 */
    ESP_ERROR_CHECK(app_init());

    bsp_led_set(true);

    ESP_LOGI(TAG, "==== 初始化完成 ====");
}
