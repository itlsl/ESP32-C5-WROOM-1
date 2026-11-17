/**
 * @file web.h
 * @brief 本地 Web：配网页面 + 状态查看 + 继电器控制（HTTP :80）。
 *
 * AP（10.10.10.10）和 STA（路由器分配的 IP）访问的是同一个 httpd 实例，
 * 所以手机配网和局域网访问用的是同一套页面。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动 HTTP 服务并注册路由。必须在 net_init() 之后调用。 */
esp_err_t web_start(void);

#ifdef __cplusplus
}
#endif
