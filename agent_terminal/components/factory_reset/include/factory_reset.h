/*
 * factory_reset —— 长按 BOOT 键恢复出厂 / 恢复初始口令
 *
 * 背景：管理口令只以 SHA-256 哈希存在 NVS 里，忘了就再也进不去网页，
 * 而设备上除了 BOOT 键没有别的物理开关。这个组件提供那条兜底通道：
 * 开机后长按 BOOT 键，网页会弹出确认框，用户可以只恢复初始口令，
 * 也可以完整恢复出厂设置。
 *
 * 三个坑，都在代码里踩过才知道，改动时别踩回去：
 *
 *   1. 检测必须放在系统启动之后。「上电时按住 BOOT」是下载模式，
 *      芯片复位时采样到 GPIO28 为低就不跑应用，程序根本没机会执行。
 *      所以是「开机后按住 8 秒」，不是「上电时按住」。
 *
 *   2. 确认之后不能立刻重启。GPIO28 是 strapping 引脚，复位瞬间为低会进
 *      下载模式，esp_restart() 也是一次复位 —— 按着 BOOT 重启，设备就再也
 *      起不来了。必须等 BOOT 松开再复位。
 *
 *   3. 口令不在这里处理。agent_auth 命名空间归 web_auth 管，
 *      由调用方先调 web_auth_reset_to_default()，免得重启前还用着旧口令。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 长按 BOOT 键多久算「请求恢复出厂」（毫秒）。
 *
 * 累计计时，不是「连续按住」：中间松开不到 1 秒不作数（手抖、
 * 接触不良松一丝都不影响）。连续按住 8 秒也照样能触发。
 */
#define FACTORY_RESET_HOLD_MS     8000

/** 触发之后网页端还能确认多久（毫秒）。过期就要重新长按一次。 */
#define FACTORY_RESET_CONFIRM_MS  60000

/**
 * 初始化：启动 BOOT 键监测任务。
 *
 * 必须在 httpd 起来之前调用 —— 长按一旦触发，网页端就要能立刻查到这个状态。
 *
 * @return ESP_OK 表示成功
 */
esp_err_t factory_reset_init(void);

/**
 * 「长按 BOOT」当前是否处于等待确认的状态。
 *
 * 为真表示：有人刚在设备旁边长按过 BOOT 键，网页可以弹出确认框。
 * 超过 FACTORY_RESET_CONFIRM_MS 自动失效。
 */
bool factory_reset_pending(void);

/** 放弃本次触发（用户在网页上点了「取消」）。 */
void factory_reset_clear_pending(void);

/**
 * 执行完整的恢复出厂设置。
 *
 * 清掉用户在网页上改过的设置（WiFi 凭据、任务栏、模型 Key、继电器状态、
 * 背光亮度），并安排一次重启 —— 重启后各组件的 init() 会自己回到出厂默认值。
 *
 * 口令不在这里处理：agent_auth 归 web_auth 管，由调用方先调
 * web_auth_reset_to_default() 立即生效，免得重启前还用着旧口令。
 *
 * **本函数不检查 pending**：要不要先长按 BOOT 是调用方的策略 ——
 * 未登录的登录页要求物理在场，已登录的控制台不需要。
 *
 * 重启会等 BOOT 键松开之后才发生 —— GPIO28 是 strapping 引脚，
 * 复位瞬间为低会进下载模式，程序就再也起不来了。
 *
 * @return ESP_OK 表示已执行
 */
esp_err_t factory_reset_apply(void);

#ifdef __cplusplus
}
#endif
