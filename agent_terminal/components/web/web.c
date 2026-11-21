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

static esp_err_t root_get(httpd_req_t *req)
{
    return send_asset(req, index_html_start, index_html_end - index_html_start,
                      "text/html; charset=utf-8");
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
             "\"state\":\"%s\"}",
             sta ? "true" : "false", ip, ssid, rssi, temp, relay_get(RELAY_1) ? 1 : 0,
             relay_get(RELAY_2) ? 1 : 0, CONFIG_AGENT_AP_SSID, CONFIG_AGENT_AP_IP,
             app_state_name(app_state()));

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
    char host[64] = CONFIG_AGENT_AP_IP;
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));

    char location[96];
    snprintf(location, sizeof(location), "http://%s/", host);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

static const httpd_uri_t s_routes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = root_get},
    {.uri = "/app.css", .method = HTTP_GET, .handler = css_get},
    {.uri = "/app.js", .method = HTTP_GET, .handler = js_get},
    {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
    {.uri = "/wifi", .method = HTTP_POST, .handler = wifi_post},
    {.uri = "/api/relay", .method = HTTP_POST, .handler = relay_post},
    {.uri = "/*", .method = HTTP_GET, .handler = captive_redirect},
    {.uri = "/*", .method = HTTP_HEAD, .handler = captive_redirect},
};

esp_err_t web_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 12;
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
