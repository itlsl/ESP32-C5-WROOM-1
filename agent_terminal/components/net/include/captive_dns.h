/**
 * @file captive_dns.h
 * @brief 强制门户 DNS：把手机发来的所有域名查询都解析成配网热点的 IP。
 *
 * 手机连上开放热点后会做联网探测（如 connectivitycheck.gstatic.com），
 * 这里一律回 10.10.10.10，再配合 HTTP 的 302 跳转，系统就会自动弹出配网页。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动 DNS 服务（UDP 53）。重复调用返回 ESP_OK。 */
esp_err_t captive_dns_start(void);

/**
 * @brief 停止 DNS 服务（配网热点关掉时调用）。
 *
 * 热点关了，DNS 就没有存在意义了：socket 绑的是热点 IP，
 * 留着只是白占 **3KB 任务栈 + 一个 UDP socket**，而且每 100ms 醒一次。
 * 重复调用返回 ESP_OK。
 */
esp_err_t captive_dns_stop(void);

#ifdef __cplusplus
}
#endif
