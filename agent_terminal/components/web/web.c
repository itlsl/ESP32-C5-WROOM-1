/**
 * @file web.c
 * @brief 本地 Web：控制台页面、状态查询、继电器控制、配网。
 *
 * 一个 httpd 实例监听 :80，AP（10.10.10.10）和 STA 的局域网 IP 都能访问。
 * 页面是编译进 flash 的静态文件（index.html / app.css / app.js），
 * 数据靠 JS 轮询 /api/status，不依赖文件系统。
 */
#include "web.h"

#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "bsp.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "net.h"
#include "relay.h"
#include "sdkconfig.h"
#include "sensor.h"

static const char *TAG = "web";

static httpd_handle_t s_server;

/* ---------------------------------------------------------------- 静态资源 */

/* EMBED_FILES 生成的符号：_<文件名>_start / _end（文件名不含目录、不含扩展名分隔）。 */
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char app_css_start[] asm("_binary_app_css_start");
extern const char app_css_end[] asm("_binary_app_css_end");
extern const char app_js_start[] asm("_binary_app_js_start");
extern const char app_js_end[] asm("_binary_app_js_end");
extern const char provision_html_start[] asm("_binary_provision_html_start");
extern const char provision_html_end[] asm("_binary_provision_html_end");
extern const char provision_css_start[] asm("_binary_provision_css_start");
extern const char provision_css_end[] asm("_binary_provision_css_end");
extern const char provision_js_start[] asm("_binary_provision_js_start");
extern const char provision_js_end[] asm("_binary_provision_js_end");
extern const char netscan_js_start[] asm("_binary_netscan_js_start");
extern const char netscan_js_end[] asm("_binary_netscan_js_end");

/* ---------------------------------------------------------------- 工具 */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/** 从 x-www-form-urlencoded 里取一个字段（含 %XX 与 + 解码）。 */
static bool form_get(const char *body, const char *key, char *out, size_t out_len)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (*p != '\0') {
        if ((p == body || p[-1] == '&') && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t i = 0;
            while (*p != '\0' && *p != '&') {
                char c = *p++;
                if (c == '+') {
                    c = ' ';
                } else if (c == '%' && hex_val(p[0]) >= 0 && hex_val(p[1]) >= 0) {
                    c = (char)((hex_val(p[0]) << 4) | hex_val(p[1]));
                    p += 2;
                }
                if (i + 1 < out_len) {
                    out[i++] = c;
                }
            }
            out[i] = '\0';
            return true;
        }
        p++;
    }
    return false;
}

/** 把请求体读进缓冲；超长或读失败返回 -1。 */
static int read_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len == 0 || req->content_len >= cap) {
        return -1;
    }
    int got = 0;
    while (got < (int)req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - (size_t)got);
        if (n <= 0) {
            return -1;
        }
        got += n;
    }
    buf[got] = '\0';
    return got;
}

/* ---------------------------------------------------------------- 路由 */

/** 发静态资源：禁止缓存，改了样式刷新即可见。 */
static esp_err_t send_asset(httpd_req_t *req, const char *data, size_t len, const char *ctype)
{
    httpd_resp_set_type(req, ctype);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, data, len);
}

/** 还没连上外网时只给配网页：用户连上热点就是来配网的。 */
static esp_err_t root_get(httpd_req_t *req)
{
    if (!net_sta_connected()) {
        return send_asset(req, provision_html_start, provision_html_end - provision_html_start,
                          "text/html; charset=utf-8");
    }
    return send_asset(req, index_html_start, index_html_end - index_html_start,
                      "text/html; charset=utf-8");
}

/** 配网页（热点地址 /provision 直达）。 */
static esp_err_t provision_get(httpd_req_t *req)
{
    return send_asset(req, provision_html_start, provision_html_end - provision_html_start,
                      "text/html; charset=utf-8");
}

static esp_err_t provision_css_get(httpd_req_t *req)
{
    return send_asset(req, provision_css_start, provision_css_end - provision_css_start,
                      "text/css; charset=utf-8");
}

static esp_err_t provision_js_get(httpd_req_t *req)
{
    return send_asset(req, provision_js_start, provision_js_end - provision_js_start,
                      "application/javascript; charset=utf-8");
}

/** 扫描控件脚本：控制台与配网页共用。 */
static esp_err_t netscan_js_get(httpd_req_t *req)
{
    return send_asset(req, netscan_js_start, netscan_js_end - netscan_js_start,
                      "application/javascript; charset=utf-8");
}

static esp_err_t css_get(httpd_req_t *req)
{
    return send_asset(req, app_css_start, app_css_end - app_css_start,
                      "text/css; charset=utf-8");
}

static esp_err_t js_get(httpd_req_t *req)
{
    return send_asset(req, app_js_start, app_js_end - app_js_start,
                      "application/javascript; charset=utf-8");
}

static esp_err_t status_get(httpd_req_t *req)
{
    char ip[16] = "";
    char ssid[33] = "";
    int rssi = 0;
    bool sta = net_sta_connected();
    if (sta) {
        net_get_ip(ip, sizeof(ip));
        net_get_sta_info(ssid, sizeof(ssid), &rssi);
        for (char *p = ssid; *p != '\0'; p++) {
            if (*p == '"' || *p == '\\') {
                *p = '_';
            }
        }
    }

    char temp[16];
    float celsius;
    if (sensor_read_temperature(&celsius) == ESP_OK) {
        snprintf(temp, sizeof(temp), "%.1f", (double)celsius);
    } else {
        snprintf(temp, sizeof(temp), "null");
    }

    char json[400];
    snprintf(json, sizeof(json),
             "{\"sta\":%s,\"ip\":\"%s\",\"ssid\":\"%s\",\"rssi\":%d,\"temp\":%s,"
             "\"relay1\":%d,\"relay2\":%d,\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\","
             "\"ap_on\":%s,\"state\":\"%s\",\"bl\":%u,\"bl_max\":%u}",
             sta ? "true" : "false", ip, ssid, rssi, temp, relay_get(RELAY_1) ? 1 : 0,
             relay_get(RELAY_2) ? 1 : 0, CONFIG_AGENT_AP_SSID, CONFIG_AGENT_AP_IP,
             net_ap_enabled() ? "true" : "false", app_state_name(app_state()),
             bsp_backlight_get_duty(), BSP_BACKLIGHT_DUTY_MAX);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

/** 附近热点列表：{scanning:bool, aps:[{ssid,rssi,locked}]}。 */
static esp_err_t scan_get(httpd_req_t *req)
{
    /* ?start=1 表示「发起一次扫描」；不带参数只取结果。
       扫描要占住射频，所以由前端在用户点了之后才带这个参数。 */
    char query[32] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    if (strstr(query, "start=1") != NULL) {
        net_scan_start();
    }

    bool scanning = false;
    net_ap_t aps[NET_SCAN_MAX];
    int n = net_scan_get(aps, NET_SCAN_MAX, &scanning);

    char json[1024];
    int o = snprintf(json, sizeof(json), "{\"scanning\":%s,\"aps\":[",
                     scanning ? "true" : "false");
    for (int i = 0; i < n && o > 0 && o < (int)sizeof(json) - 128; i++) {
        /* SSID 里的引号与反斜杠要转义，否则 JSON 会坏 */
        char esc[80];
        int e = 0;
        for (const char *p = aps[i].ssid; *p != '\0' && e < (int)sizeof(esc) - 2; p++) {
            if (*p == '"' || *p == '\\') {
                esc[e++] = '\\';
            }
            esc[e++] = *p;
        }
        esc[e] = '\0';
        o += snprintf(json + o, sizeof(json) - o, "%s{\"ssid\":\"%s\",\"rssi\":%d,\"locked\":%s}",
                      i ? "," : "", esc, aps[i].rssi, aps[i].locked ? "true" : "false");
    }
    snprintf(json + o, sizeof(json) - o, "]}");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

/** 把字符串追加进 JSON 缓冲，引号与反斜杠要转义；超出容量就停。 */
static void json_append_str(char *buf, size_t cap, size_t *o, const char *s)
{
    for (const char *p = s; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\') {
            if (*o + 2 >= cap) {
                return;
            }
            buf[(*o)++] = '\\';
        } else if (*o + 1 >= cap) {
            return;
        }
        buf[(*o)++] = *p;
    }
}

/** 已保存的 WiFi 凭据：让页面能回填之前填过的密码（点「显示」就能看见）。 */
static esp_err_t creds_get(httpd_req_t *req)
{
    char ssid[33] = "";
    char pass[65] = "";

    if (net_get_credentials(ssid, sizeof(ssid), pass, sizeof(pass)) != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ssid\":\"\",\"password\":\"\"}");
    }

    /* SSID 与密码最长 32 + 64 字节，转义后最多翻倍 */
    char json[256];
    size_t o = 0;
    memcpy(json, "{\"ssid\":\"", 9);
    o = 9;
    json_append_str(json, sizeof(json), &o, ssid);
    memcpy(json + o, "\",\"password\":\"", 14);
    o += 14;
    json_append_str(json, sizeof(json), &o, pass);
    memcpy(json + o, "\"}", 2);
    o += 2;
    json[o] = '\0';

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    char body[256];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }

    char ssid[33];
    char pass[65];
    if (!form_get(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 ssid");
        return ESP_FAIL;
    }
    form_get(body, "password", pass, sizeof(pass));

    esp_err_t err = net_submit_credentials(ssid, pass);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "已提交，正在连接…");
}

/** 断开当前 WiFi 并清除凭据：之后设备保持离线，直到重新配网。 */
static esp_err_t wifi_disconnect_post(httpd_req_t *req)
{
    esp_err_t err = net_disconnect();
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "已断开，正在清除凭据…");
}

/** 设置屏幕背光亮度：表单 duty=0..100。 */
static esp_err_t backlight_post(httpd_req_t *req)
{
    char body[64];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }

    char duty_s[8];
    if (!form_get(body, "duty", duty_s, sizeof(duty_s))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 duty");
        return ESP_FAIL;
    }

    int duty = atoi(duty_s);
    if (duty < 0 || duty > BSP_BACKLIGHT_DUTY_MAX) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "duty 超出范围（当前上限受 R15 限流电阻限制）");
        return ESP_FAIL;
    }

    esp_err_t err = bsp_backlight_set_duty((uint8_t)duty);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t relay_post(httpd_req_t *req)
{
    char body[96];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }

    char id_s[8];
    char on_s[8];
    if (!form_get(body, "id", id_s, sizeof(id_s))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 id");
        return ESP_FAIL;
    }
    form_get(body, "on", on_s, sizeof(on_s));

    int id = atoi(id_s);
    bool on = (on_s[0] == '1');
    if (id == 1) {
        relay_set(RELAY_1, on);
    } else if (id == 2) {
        relay_set(RELAY_2, on);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "id 只能是 1 或 2");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/** 未注册路径统一 302 回首页，配上网关探测就会自动弹出配网页。 */
static esp_err_t captive_redirect(httpd_req_t *req)
{
    /* 固定用热点 IP：请求的 Host 是手机的联网探测域名（gstatic 之类），
       拿它拼 Location 会把用户送到外网去。 */
    char location[96];
    snprintf(location, sizeof(location), "http://%s/provision", CONFIG_AGENT_AP_IP);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

static const httpd_uri_t s_routes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = root_get},
    {.uri = "/app.css", .method = HTTP_GET, .handler = css_get},
    {.uri = "/app.js", .method = HTTP_GET, .handler = js_get},
    {.uri = "/provision", .method = HTTP_GET, .handler = provision_get},
    {.uri = "/provision.css", .method = HTTP_GET, .handler = provision_css_get},
    {.uri = "/provision.js", .method = HTTP_GET, .handler = provision_js_get},
    {.uri = "/netscan.js", .method = HTTP_GET, .handler = netscan_js_get},
    {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get},
    {.uri = "/api/creds", .method = HTTP_GET, .handler = creds_get},
    {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
    {.uri = "/wifi", .method = HTTP_POST, .handler = wifi_post},
    {.uri = "/wifi/disconnect", .method = HTTP_POST, .handler = wifi_disconnect_post},
    {.uri = "/api/relay", .method = HTTP_POST, .handler = relay_post},
    {.uri = "/api/backlight", .method = HTTP_POST, .handler = backlight_post},
    {.uri = "/*", .method = HTTP_GET, .handler = captive_redirect},
    {.uri = "/*", .method = HTTP_HEAD, .handler = captive_redirect},
};

esp_err_t web_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 16;
    config.stack_size = 6144;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;

    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &config), TAG, "启动 HTTP 服务失败");
    for (size_t i = 0; i < sizeof(s_routes) / sizeof(s_routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &s_routes[i]), TAG,
                            "注册路由 %s 失败", s_routes[i].uri);
    }

    ESP_LOGI(TAG, "本地 Web 已启动：http://%s/ 与 STA IP", CONFIG_AGENT_AP_IP);
    return ESP_OK;
}
