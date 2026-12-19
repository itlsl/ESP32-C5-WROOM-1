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
#include <time.h>

#include "agent.h"
#include "app.h"
#include "arb.h"
#include "bsp.h"
#include "cJSON.h"
#include "esp_app_format.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "factory_reset.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sdkconfig.h"
#include "sensor.h"
#include "taskmgr.h"
#include "web_auth.h"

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
extern const char chat_js_start[] asm("_binary_chat_js_start");
extern const char chat_js_end[] asm("_binary_chat_js_end");
extern const char chat_css_start[] asm("_binary_chat_css_start");
extern const char chat_css_end[] asm("_binary_chat_css_end");
extern const char login_html_start[] asm("_binary_login_html_start");
extern const char login_html_end[] asm("_binary_login_html_end");

/* ---------------------------------------------------------------- 工具 */

/* 提前声明：status_get 在它定义之前就要用 */
static size_t json_escape_into(const char *s, size_t s_len, char *out, size_t cap);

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

/* ---------------------------------------------------------------- 登录门禁 */

/**
 * 这个路径是不是免登录。
 *
 * 免登录的只有四类：
 *   - 登录相关的自己（/login、/logout、/api/auth）—— 否则未登录访问首页会自己跳自己
 *   - 配网页（/provision*、/netscan.js、/api/scan、/wifi）—— 设备没连外网时
 *     用户就是来配网的，这时候拦他登录没有意义（初始口令是公开的）
 *   - 控制台的静态资源（/app.css 等）—— 只是样式脚本，不含任何设备信息
 *   - 恢复出厂的确认通道（/api/factory-reset）—— 忘了口令的人正停在登录页，
 *     这个提示框必须出现在那一页上。安全性靠「只有物理长按 BOOT 才能触发」，
 *     不靠登录。
 *
 * 其余（控制台首页、继电器、任务、聊天、模型 Key、WiFi 密码回显）都要登录。
 */
static bool path_is_public(const char *uri)
{
    static const char *const public_paths[] = {
        "/login",
        "/logout",
        "/api/auth",
        "/api/factory-reset",
        /* 配网页 */
        "/provision",
        "/provision.css",
        "/provision.js",
        "/netscan.js",
        "/api/scan",
        "/wifi",
        /* 控制台的静态资源 */
        "/app.css",
        "/app.js",
        "/chat.css",
        "/chat.js",
    };

    for (size_t i = 0; i < sizeof(public_paths) / sizeof(public_paths[0]); i++) {
        if (strcmp(uri, public_paths[i]) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * 门禁：未登录就拦下来。
 *
 * 页面跳登录页，接口回 401（前端据此跳登录页）。
 *
 * @return true 表示已登录，可以继续处理
 */
static bool require_login(httpd_req_t *req)
{
    if (path_is_public(req->uri)) {
        return true;
    }
    if (web_auth_check(req)) {
        return true;
    }

    if (strncmp(req->uri, "/api/", 5) == 0) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"unauthorized\",\"msg\":\"请先登录\"}");
    } else {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login");
        httpd_resp_send(req, NULL, 0);
    }
    return false;
}

/**
 * 给需要登录的 handler 套一层门禁。
 *
 * 门禁在 handler 之前跑：未登录就直接回 302 / 401，不进业务逻辑。
 */
#define AUTHED(fn)                                    \
    static esp_err_t fn##_authed(httpd_req_t *req)    \
    {                                                 \
        if (!require_login(req)) {                    \
            return ESP_OK;                            \
        }                                             \
        return fn(req);                               \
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
    /* 已连外网：首页是控制台，要登录 */
    if (!require_login(req)) {
        return ESP_OK;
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
    /* 设备没连外网时，配网页要靠这个接口看有没有连上 —— 那会儿还没登录，放行。
       连上外网之后状态属于控制台的内容，要登录。 */
    if (net_sta_connected() && !require_login(req)) {
        return ESP_OK;
    }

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

    /* 模型健康状态：会话页那个圆灯读它。
       跟着 /api/status 走（页面本来就 2 秒轮询一次），不用另开请求。 */
    bool llm_ok = false;
    char llm_reason[96] = "";
    llm_health_get(&llm_ok, llm_reason, sizeof(llm_reason));
    char llm_reason_json[192];
    json_escape_into(llm_reason, strlen(llm_reason), llm_reason_json, sizeof(llm_reason_json));

    /* 设备自己的时间（UTC+8，和任务到期时间用的是同一个时钟）。
       任务页橙框右上角显示它 —— 还没对过时留空，别显示个 1970 年。
       带年月日：任务栏上要能看出「哪一天几点」，不然「明天9点」这类
       任务没法跟「今天9点」区分开。 */
    char clock[32] = "";
    int64_t now = net_time_now();
    if (now > 0) {
        time_t t = (time_t)(now + TASK_TZ_OFFSET_SEC);
        struct tm tmv;
        if (gmtime_r(&t, &tmv) != NULL) {
            strftime(clock, sizeof(clock), "%Y-%m-%d %H:%M:%S", &tmv);
        }
    }

    char json[640];
    snprintf(json, sizeof(json),
             "{\"sta\":%s,\"ip\":\"%s\",\"ssid\":\"%s\",\"rssi\":%d,\"temp\":%s,"
             "\"relay1\":%d,\"relay2\":%d,\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\","
             "\"ap_on\":%s,\"state\":\"%s\",\"bl\":%u,\"bl_max\":%u,"
             "\"llm_ok\":%s,\"llm_reason\":\"%s\",\"time\":\"%s\"}",
             sta ? "true" : "false", ip, ssid, rssi, temp, relay_get(RELAY_1) ? 1 : 0,
             relay_get(RELAY_2) ? 1 : 0, CONFIG_AGENT_AP_SSID, CONFIG_AGENT_AP_IP,
             net_ap_enabled() ? "true" : "false", app_state_name(app_state()),
             bsp_backlight_get_duty(), BSP_BACKLIGHT_DUTY_MAX,
             llm_ok ? "true" : "false", llm_reason_json, clock);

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

/**
 * 把字符串按 JSON 字符串规则转义后写进 out（不含两端的引号）。
 *
 * 除了引号和反斜杠，控制字符也要转 —— 模型回答里可能有换行，
 * 直接塞进 JSON 会把响应撑坏。UTF-8 多字节序列原样保留。
 *
 * @return 写入的字节数（不含结尾的 NUL）
 */
/**
 * @brief 把 s 的前 s_len 个字节转义成 JSON 字符串内容，写进 out。
 *
 * ⚠️ **s_len 不能省**：以前按 '\0' 结尾判断，调用方分块发送时每块都把
 * 「从这一块起到文本结尾」全转义一遍 —— 第二块起整段重复，
 * 回答一长（超过 85 字符）浏览器上就出现同一句话两遍。
 */
static size_t json_escape_into(const char *s, size_t s_len, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < s_len; i++) {
        const unsigned char *p = (const unsigned char *)&s[i];
        const char *rep;
        size_t rep_len;
        char tmp[8];

        switch (*p) {
        case '"':
            rep = "\\\"";
            rep_len = 2;
            break;
        case '\\':
            rep = "\\\\";
            rep_len = 2;
            break;
        case '\n':
            rep = "\\n";
            rep_len = 2;
            break;
        case '\r':
            rep = "\\r";
            rep_len = 2;
            break;
        case '\t':
            rep = "\\t";
            rep_len = 2;
            break;
        default:
            if (*p < 0x20) {
                snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
                rep = tmp;
                rep_len = 6;
            } else {
                tmp[0] = (char)*p;
                rep = tmp;
                rep_len = 1;
            }
            break;
        }

        if (o + rep_len + 1 >= cap) {
            break;
        }
        memcpy(out + o, rep, rep_len);
        o += rep_len;
    }
    out[o] = '\0';
    return o;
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
                            "duty 超出范围（0~100）");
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
    uint8_t res;
    if (id == 1) {
        relay_set(RELAY_1, on);
        res = ARB_RES_RELAY_1;
    } else if (id == 2) {
        relay_set(RELAY_2, on);
        res = ARB_RES_RELAY_2;
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "id 只能是 1 或 2");
        return ESP_FAIL;
    }

    /* 手动操作优先：把任务栏里会把它改回去的需求整条暂停，
     * 否则用户刚点完，下一秒就被任务抢回去。恢复由用户自己去任务栏点。 */
    char note[320];
    int paused = 0;
    task_pause_opposed(res, on ? 1 : 0, &paused, note, sizeof(note));

    char json[448];
    snprintf(json, sizeof(json), "{\"ok\":true,\"paused\":%d,\"note\":\"%s\"}",
             paused, note);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/* ---------------------------------------------------------------- 任务 */

/** 把 epoch 秒格式化成「2026-11-27 22:00」（本地时区）。 */
static void format_due(int64_t epoch, char *out, size_t len)
{
    out[0] = '\0';
    if (epoch <= 0) {
        return;
    }
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (localtime_r(&t, &tmv) == NULL) {
        return;
    }
    strftime(out, len, "%Y-%m-%d %H:%M", &tmv);
}

/**
 * @brief 叶子任务的时间戳 —— **精确到秒**。
 *
 * 跟 `format_due()` 的区别：那个只到分钟（给任务列表的行用），
 * 叶子的时间区间要精确到秒 ——「2026-12-10 15:32:00~15:32:01」差一秒就分不清。
 */
static void format_leaf_time(int64_t epoch, char *out, size_t len)
{
    out[0] = '\0';
    if (epoch <= 0) {
        return;
    }
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (localtime_r(&t, &tmv) == NULL) {
        return;
    }
    strftime(out, len, "%Y-%m-%d %H:%M:%S", &tmv);
}

/**
 * 任务列表 —— **按需求组**输出。
 *
 * 一个用户需求 = 一张卡片。组里的几条规则（分支）作为卡片里的行。
 *
 * 一次只搬一条任务：httpd 的任务栈只有 6144 字节，
 * 一次搬完所有任务会直接爆栈。所以逐条取。
 */
static esp_err_t tasks_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "组装失败");
        return ESP_FAIL;
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "tasks");
    int groups = task_group_count();
    cJSON_AddNumberToObject(root, "count", groups);
    cJSON_AddNumberToObject(root, "rule_count", task_count());
    cJSON_AddBoolToObject(root, "time_valid", net_time_valid());

    for (int g = 0; g < groups; g++) {
        task_group_t grp;
        if (task_group_at(g, &grp) != ESP_OK) {
            continue;
        }
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", grp.group_id);
        /* seq = 任务栏里的序号（第几号），给人看的；id 是内部组号 */
        cJSON_AddNumberToObject(item, "seq", g + 1);
        cJSON_AddStringToObject(item, "title", grp.title);

        /* 类型徽章：组里出现过哪几种类型 */
        cJSON *types = cJSON_AddArrayToObject(item, "types");
        for (int ty = 0; ty < TASK_TYPE_COUNT; ty++) {
            if (grp.type_mask & (1u << ty)) {
                cJSON_AddItemToArray(types, cJSON_CreateString(task_type_name((uint8_t)ty)));
            }
        }

        /* 组状态：只要有一条还没完就是「待执行」，全暂停才是「已暂停」 */
        const char *state = "待执行";
        if (grp.state_mask & (1u << TASK_ST_RUNNING)) {
            state = "运行中";
        } else if ((grp.state_mask & (1u << TASK_ST_PENDING)) == 0) {
            state = (grp.state_mask & (1u << TASK_ST_PAUSED)) ? "已暂停" : "已完成";
        }
        cJSON_AddStringToObject(item, "state", state);

        /* 组里的每条规则一行 */
        cJSON *rules = cJSON_AddArrayToObject(item, "rules");
        /* 一次性还是循环：组里只要有一条循环规则，整条需求就算循环 */
        bool all_once = true;
        for (int r = 0; r < grp.task_count; r++) {
            task_t t;
            if (task_get(grp.task_ids[r], &t) != ESP_OK) {
                continue;
            }
            if (!task_is_once(&t)) {
                all_once = false;
            }
            cJSON *rule = cJSON_CreateObject();
            cJSON_AddNumberToObject(rule, "id", t.id);
            cJSON_AddStringToObject(rule, "type", task_type_name(t.type));
            cJSON_AddStringToObject(rule, "state", task_state_name(t.state));
            /* 流程的动作在 steps 里，顶层 action 是空的 —— 别报成「开关继电器」 */
            bool is_flow = (t.type == TASK_TYPE_FLOW);
            cJSON_AddStringToObject(rule, "act", is_flow ? "流程" : task_act_name(t.action.act));
            cJSON_AddStringToObject(rule, "act_kind", is_flow ? "flow" : task_act_kind(t.action.act));
            cJSON_AddNumberToObject(rule, "ch", t.action.relay_ch);
            cJSON_AddBoolToObject(rule, "on", t.action.relay_on);
            cJSON_AddNumberToObject(rule, "duty", t.action.duty);
            cJSON_AddNumberToObject(rule, "temp", t.cond_temp);
            cJSON_AddBoolToObject(rule, "above", t.cond_above != 0);
            cJSON_AddNumberToObject(rule, "hold_min", t.cond_hold_sec / 60);
            cJSON_AddNumberToObject(rule, "period_min", t.period_sec / 60);
            cJSON_AddNumberToObject(rule, "steps", t.step_count);
            char due[24] = "";
            if (t.type == TASK_TYPE_TIMER || t.type == TASK_TYPE_FLOW) {
                format_due(t.due_at, due, sizeof(due));
            }
            cJSON_AddStringToObject(rule, "due", due);

            /* 一句话规则：给人看的 */
            char one[176]; /* 流程的步骤摘要比较长，别截断了 */
            task_describe_one(&t, one, sizeof(one));
            cJSON_AddStringToObject(rule, "desc", one);

            /* 「什么时候做」和「做什么」分开给，前端好排成「时刻 + 动作」 */
            char when_text[64];
            char act_text[176];
            task_describe_when(&t, when_text, sizeof(when_text));
            task_describe_action(&t, act_text, sizeof(act_text));
            cJSON_AddStringToObject(rule, "when_text", when_text);
            cJSON_AddStringToObject(rule, "act_text", act_text);

            /* 叶子：这条规则拆到最小时的执行单元。
               （哪个硬件、要什么值、什么时候生效、什么条件） */
            task_leaf_t leaves[TASK_LEAF_MAX];
            int n_leaves = task_leaves(&t, leaves, TASK_LEAF_MAX);
            cJSON *leaf_arr = cJSON_AddArrayToObject(rule, "leaves");
            for (int li = 0; li < n_leaves; li++) {
                cJSON *leaf = cJSON_CreateObject();
                cJSON_AddStringToObject(leaf, "res", arb_res_name(leaves[li].res));
                cJSON_AddNumberToObject(leaf, "value", leaves[li].value);
                cJSON_AddBoolToObject(leaf, "timed", leaves[li].timed != 0);
                cJSON_AddNumberToObject(leaf, "step", leaves[li].step_index);
                if (leaves[li].timed) {
                    char t0[24] = "";
                    char t1[24] = "";
                    format_leaf_time(leaves[li].t0, t0, sizeof(t0));
                    format_leaf_time(leaves[li].t1, t1, sizeof(t1));
                    cJSON_AddStringToObject(leaf, "t0", t0);
                    cJSON_AddStringToObject(leaf, "t1", t1);
                }
                if (leaves[li].has_cond) {
                    char cond[48];
                    snprintf(cond, sizeof(cond), "温度%s%.1f℃",
                             leaves[li].cond_above ? "高于" : "低于",
                             (double)leaves[li].cond_temp);
                    cJSON_AddStringToObject(leaf, "cond", cond);
                }
                cJSON_AddItemToArray(leaf_arr, leaf);
            }

            cJSON_AddItemToArray(rules, rule);
        }
        /* 这条需求是一次性的（做完卡片就消失）还是循环的（一直留着） */
        cJSON_AddBoolToObject(item, "once", all_once && grp.task_count > 0);
        cJSON_AddItemToArray(arr, item);
    }

    /* 互相打架的需求对：黄色框里显示「1×2」这样。
     * 序号用任务栏里的序号（跟卡片上显示的数字一致），不是内部组号。 */
    int pair_a[TASK_GROUP_MAX];
    int pair_b[TASK_GROUP_MAX];
    int n_pairs = task_conflict_pairs(pair_a, pair_b, TASK_GROUP_MAX);
    cJSON *conflicts = cJSON_AddArrayToObject(root, "conflicts");
    for (int i = 0; i < n_pairs; i++) {
        cJSON *pair = cJSON_CreateObject();
        cJSON_AddNumberToObject(pair, "a", pair_a[i]);
        cJSON_AddNumberToObject(pair, "b", pair_b[i]);
        cJSON_AddItemToArray(conflicts, pair);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "组装失败");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, json);
    free(json);
    return ret;
}

/** 从请求体里取任务编号。 */
static bool task_id_from_body(httpd_req_t *req, uint32_t *out_id)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return false;
    }
    char id_s[16];
    if (!form_get(body, "id", id_s, sizeof(id_s))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 id");
        return false;
    }
    uint32_t id = (uint32_t)strtoul(id_s, NULL, 10);
    if (id == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "id 不合法");
        return false;
    }
    *out_id = id;
    return true;
}

/**
 * 删掉一条需求。
 *
 * 删的是**整个组** —— 用户在任务栏里看到的是一条需求，
 * 点删除就该整条消失，不能只删掉其中一半。
 */
static esp_err_t task_delete_post(httpd_req_t *req)
{
    uint32_t id = 0;
    if (!task_id_from_body(req, &id)) {
        return ESP_FAIL;
    }
    if (task_delete_group(id) != ESP_OK) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"没有这条任务\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/** 暂停 / 恢复一条需求（整组）。 */
static esp_err_t task_pause_post(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }
    char id_s[16];
    char paused_s[8];
    if (!form_get(body, "id", id_s, sizeof(id_s))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 id");
        return ESP_FAIL;
    }
    form_get(body, "paused", paused_s, sizeof(paused_s));
    uint32_t id = (uint32_t)strtoul(id_s, NULL, 10);
    if (id == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "id 不合法");
        return ESP_FAIL;
    }
    bool paused = (paused_s[0] == '1');
    if (task_set_group_paused(id, paused) != ESP_OK) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"这条任务没法暂停\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------------------------------------------------------------- 智能体 */

/** 聊天脚本与样式。 */
static esp_err_t chat_js_get(httpd_req_t *req)
{
    return send_asset(req, chat_js_start, chat_js_end - chat_js_start,
                      "application/javascript; charset=utf-8");
}

static esp_err_t chat_css_get(httpd_req_t *req)
{
    return send_asset(req, chat_css_start, chat_css_end - chat_css_start,
                      "text/css; charset=utf-8");
}

/**
 * 提交一次提问。
 *
 * handler 只把问题交给会话任务就返回，不等模型 —— 等模型的是 agent 里的
 * 会话任务，浏览器靠 /api/chat/poll 拿增量。
 */
static esp_err_t chat_post(httpd_req_t *req)
{
    char body[1024];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }

    char text[512];
    if (!form_get(body, "text", text, sizeof(text)) || text[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 text");
        return ESP_FAIL;
    }

    esp_err_t err = agent_ask(text);
    if (err != ESP_OK) {
        const char *why = (err == ESP_ERR_INVALID_STATE && llm_has_key())
                              ? "上一条还在回答，稍等一下"
                              : "还没配置 API Key，去「设置」里填一个";
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "409 Conflict");
        char json[128];
        int n = snprintf(json, sizeof(json), "{\"ok\":false,\"error\":\"%s\"}", why);
        return httpd_resp_send(req, json, (size_t)n);
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/**
 * 取当前回答进度。
 *
 * 模型的话里可能有引号和换行，转义后再拼进 JSON。
 *
 * 2026-12-03 重写：原来这里一次性 malloc(strlen(text)*6 + 128)，
 * **最长 24KB**，而且浏览器每 250ms 轮询一次 —— 全项目最大的分配、
 * 最大的碎片来源。而且 24KB 大于堆的最大连续块（23.5KB），
 * **回复一长就必然申请失败**，页面直接 500。
 * 现在改成**分块转义、分块发送**：只用一块 512 字节的小缓冲，
 * 内存占用恒定，长短回复都一样。
 */
#define POLL_CHUNK 512

/** 轮询用的回复快照（静态区）。
 *  agent_reply_t 里有 4KB 文本，放 httpd 那 6KB 的栈上几乎占满。 */
static agent_reply_t s_poll_rep;

/** 轮询时一并取走的任务通知（会话之外冒出来的）。 */
static char s_poll_notify[256];

/** 保护 s_poll_rep：httpd 允许多个连接并发，两个轮询同时来会互相踩。 */
static SemaphoreHandle_t s_poll_lock;

static esp_err_t chat_poll_get(httpd_req_t *req)
{
    /* 取快照：拷贝在 agent 的锁里做，这里再拿 web 自己的锁防止两个轮询互相踩 */
    xSemaphoreTake(s_poll_lock, portMAX_DELAY);
    agent_poll(&s_poll_rep);
    xSemaphoreGive(s_poll_lock);

    httpd_resp_set_type(req, "application/json");
    if (httpd_resp_sendstr_chunk(req, "{\"text\":\"") != ESP_OK) {
        return ESP_FAIL;
    }

    /* 分块转义发送：切块必须落在 UTF-8 字符边界上，
       否则多字节汉字被劈开，浏览器的 JSON 解析会失败。 */
    const char *p = s_poll_rep.text;
    size_t len = strlen(p);
    size_t off = 0;
    char chunk[POLL_CHUNK];
    while (off < len) {
        /* 每块最多 POLL_CHUNK/6 个字符：转义最坏每字符 6 字节（控制字符变 \u00xx） */
        size_t n = len - off;
        if (n > POLL_CHUNK / 6) {
            n = POLL_CHUNK / 6;
        }
        /* 回退到字符边界：p[off+n] 是 UTF-8 续字节（10xxxxxx）说明字符还没结束 */
        while (n > 0 && ((unsigned char)p[off + n] & 0xC0) == 0x80) {
            n--;
        }
        json_escape_into(p + off, n, chunk, sizeof(chunk));
        if (httpd_resp_sendstr_chunk(req, chunk) != ESP_OK) {
            return ESP_FAIL;
        }
        off += n;
    }

    char tail[96];
    /* 任务通知跟回复分开放：通知不会被回复缓冲的回退/清空抹掉，
       浏览器也不用自己 slice 文本去猜哪段是新的。 */
    uint32_t notify_seq = 0;
    agent_notify_poll(s_poll_notify, sizeof(s_poll_notify), &notify_seq);
    if (s_poll_notify[0] != '\0') {
        char nbuf[512];
        json_escape_into(s_poll_notify, strlen(s_poll_notify), nbuf, sizeof(nbuf));
        if (httpd_resp_sendstr_chunk(req, "\",\"notify\":\"") != ESP_OK ||
            httpd_resp_sendstr_chunk(req, nbuf) != ESP_OK) {
            return ESP_FAIL;
        }
    }

    snprintf(tail, sizeof(tail), "\",\"done\":%s,\"error\":%s,\"active\":%s}",
             s_poll_rep.done ? "true" : "false", s_poll_rep.error ? "true" : "false",
             s_poll_rep.active ? "true" : "false");
    if (httpd_resp_sendstr_chunk(req, tail) != ESP_OK) {
        return ESP_FAIL;
    }
    /* 传 NULL 结束分块传输 */
    return httpd_resp_sendstr_chunk(req, NULL);
}

/**
 * 任务冲突提醒：网页**每次打开/刷新**时调一次。
 *
 * 有冲突就往通知缓冲里塞一条（网页下一次 poll 就画成气泡）；没有就什么都不做。
 * ⚠️ 故意不并进 /api/chat/poll —— 那个每 250 毫秒轮一次，
 * 塞进去就变成没完没了地刷屏。
 */
static esp_err_t chat_conflicts_get(httpd_req_t *req)
{
    int n = agent_notify_conflicts();
    char json[48];
    snprintf(json, sizeof(json), "{\"conflicts\":%d}", n);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/** 模型 Key 的状态：只报「配没配」和末尾几位，不回显明文。 */
static esp_err_t llm_key_get(httpd_req_t *req)
{
    bool has = llm_has_key();
    char suffix[8] = "";
    if (has) {
        char key[160];
        if (llm_get_key(key, sizeof(key)) == ESP_OK) {
            size_t len = strlen(key);
            size_t n = (len >= 4) ? 4 : len;
            memcpy(suffix, key + (len - n), n);
            suffix[n] = '\0';
        }
    }

    char url[128] = "";
    char model[64] = "";
    llm_get_endpoint(url, sizeof(url), model, sizeof(model));

    httpd_resp_set_type(req, "application/json");
    char json[320];
    int n = snprintf(json, sizeof(json),
                     "{\"configured\":%s,\"suffix\":\"%s\",\"endpoint\":\"%s\",\"model\":\"%s\"}",
                     has ? "true" : "false", suffix, url, model);
    return httpd_resp_send(req, json, (size_t)n);
}

/**
 * @brief 测试模型通不通（不保存任何东西）—— 发起测试。
 *
 * 表单里带了 key / endpoint / model 就临时用（可以在保存前先试），
 * 不带就用设备里存的。
 * 请求本身**不在 httpd handler 里发** —— handler 的栈只有 6KB，
 * 在里面做 TLS 握手会爆栈（Stack protection fault → 设备重启）。
 * 测试跑在 agent 的会话任务里，这里只是发起，页面再轮询结果。
 */
static esp_err_t llm_test_post(httpd_req_t *req)
{
    char body[768] = "";
    /* 空请求体是合法的：不带参数就是「测设备里存的那套」 */
    if (req->content_len > 0 && read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }

    char key[256] = "";
    char endpoint[128] = "";
    char model[64] = "";
    form_get(body, "key", key, sizeof(key));
    form_get(body, "endpoint", endpoint, sizeof(endpoint));
    form_get(body, "model", model, sizeof(model));

    esp_err_t err = agent_test_start(key[0] != '\0' ? key : NULL,
                                     endpoint[0] != '\0' ? endpoint : NULL,
                                     model[0] != '\0' ? model : NULL);
    if (err != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req,
                                  "{\"ok\":false,\"error\":\"有问答或测试正在进行，稍后再试\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"started\":true}");
}

/** 取测试结果：done=false 表示还在跑。 */
static esp_err_t llm_test_get(httpd_req_t *req)
{
    char reply[256] = "";
    char err[192] = "";
    esp_err_t ret = agent_test_result(reply, sizeof(reply), err, sizeof(err));

    char reply_json[320];
    char err_json[320];
    json_escape_into(reply, strlen(reply), reply_json, sizeof(reply_json));
    json_escape_into(err, strlen(err), err_json, sizeof(err_json));

    char out[768];
    int n;
    if (ret == ESP_ERR_NOT_FOUND) {
        n = snprintf(out, sizeof(out), "{\"done\":false}");
    } else if (ret == ESP_OK) {
        n = snprintf(out, sizeof(out), "{\"done\":true,\"ok\":true,\"reply\":\"%s\"}", reply_json);
    } else {
        n = snprintf(out, sizeof(out), "{\"done\":true,\"ok\":false,\"error\":\"%s\"}", err_json);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, (size_t)n);
}

/** 保存模型 Key（以及可选的端点 / 模型名）到 NVS。 */
static esp_err_t llm_key_post(httpd_req_t *req)
{
    char body[768];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_FAIL;
    }

    char key[256];
    if (!form_get(body, "key", key, sizeof(key)) || key[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 key");
        return ESP_FAIL;
    }

    esp_err_t err = llm_set_key(key);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_FAIL;
    }

    /* 端点与模型是可选的，且**各自独立**：
       以前用 || 连写，只要表单带了 endpoint，model 就根本没被解析，
       传进去的是未初始化的栈内存 —— 结果模型名被存成了空串。 */
    char endpoint[128] = "";
    char model[64] = "";
    bool has_endpoint = form_get(body, "endpoint", endpoint, sizeof(endpoint));
    bool has_model = form_get(body, "model", model, sizeof(model));
    if (has_endpoint || has_model) {
        /* 字段没出现 = 不动它；出现了但是空串 = 回到默认值 */
        err = llm_set_endpoint(has_endpoint ? endpoint : NULL,
                               has_model ? model : NULL);
        if (err != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
            return ESP_FAIL;
        }
    }

    /* 存完当场测一次：用户要的是「能不能用」的结论，不是「已保存」。
       测试是异步的，这里只发起，页面轮询 /api/llm/test 取结果。 */
    bool started = (agent_test_start(NULL, NULL, NULL) == ESP_OK);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, started ? "{\"ok\":true,\"test_started\":true}"
                                            : "{\"ok\":true,\"test_started\":false}");
}

/** 清除模型 Key。 */
static esp_err_t llm_key_clear_post(httpd_req_t *req)
{
    esp_err_t err = llm_clear_key();
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------------------------------------------------------------- 登录 */

/** GET /login —— 登录页。 */
static esp_err_t login_page_get(httpd_req_t *req)
{
    return send_asset(req, login_html_start, login_html_end - login_html_start,
                      "text/html; charset=utf-8");
}

/**
 * POST /login —— 校验用户名与口令。
 *
 * 成功时 web_auth_login() 已经把会话 Cookie 写进了响应头。
 */
static esp_err_t login_post(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
    }

    char user[32] = "";
    char pass[64] = "";
    form_get(body, "u", user, sizeof(user));
    form_get(body, "p", pass, sizeof(pass));

    bool ok = web_auth_login(req, user, pass);

    char json[96];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false",
             ok ? "" : "用户名或密码不对");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/** GET /logout —— 退出登录，跳回登录页。 */
static esp_err_t logout_get(httpd_req_t *req)
{
    web_auth_logout(req);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/login");
    return httpd_resp_send(req, NULL, 0);
}

/**
 * GET /api/auth —— 鉴权状态查询。
 *
 * 登录前也要能问，所以这个路径不在门禁里。只回两个布尔值，不含任何密钥。
 */
static esp_err_t api_auth_get(httpd_req_t *req)
{
    char json[80];
    snprintf(json, sizeof(json), "{\"default_password\":%s,\"logged_in\":%s}",
             web_auth_password_is_default() ? "true" : "false",
             web_auth_check(req) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/**
 * POST /api/password —— 修改管理口令。
 *
 * 不要旧口令 —— 已登录本身就证明了身份。改完之后全部会话作废（含当前），
 * 要重新用新口令登录。
 */
static esp_err_t api_password_post(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
    }

    char new_pass[64] = "";
    form_get(body, "new1", new_pass, sizeof(new_pass));

    bool ok = web_auth_change_password(new_pass);

    char json[96];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false",
             ok ? "" : "新密码太短（至少 4 位）");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/**
 * GET /api/factory-reset —— 查询「长按 BOOT」是否已触发。
 *
 * 登录前也要能问（见 path_is_public），忘了口令的人正停在登录页。
 * 只回一个布尔值，不含任何设备信息。
 */
static esp_err_t api_factory_reset_get(httpd_req_t *req)
{
    char json[48];
    snprintf(json, sizeof(json), "{\"pending\":%s}",
             factory_reset_pending() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/**
 * POST /api/factory-reset —— 执行长按 BOOT 触发的操作。
 *
 * 表单字段 action：cancel / password / factory。
 *
 * 这个接口不要求登录 —— 它就是「忘了口令」的救命通道，要登录就自相矛盾了。
 * 安全性靠 factory_reset_pending()：那个标志只有物理长按 BOOT 8 秒才能置位，
 * 也就是必须有人站在设备旁边，而且 60 秒后就失效。
 *
 * @param require_pending 是否要求「已经长按过 BOOT」。
 *                        true  = 未登录的登录页用，必须物理在场
 *                        false = 已登录的控制台用，登录本身就证明了身份
 */
static esp_err_t factory_reset_post_common(httpd_req_t *req, bool require_pending)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
    }

    char action[16] = "";
    form_get(body, "action", action, sizeof(action));

    bool ok = false;
    const char *msg = "";

    if (strcmp(action, "cancel") == 0) {
        factory_reset_clear_pending();
        ok = true;
    } else if (require_pending && !factory_reset_pending()) {
        msg = "已超时，请重新长按设备上的 BOOT 键";
    } else if (strcmp(action, "password") == 0) {
        /* 只动口令：立即生效，不重启，WiFi 和其它设置都不碰 */
        ok = web_auth_reset_to_default();
        msg = ok ? "" : "恢复初始口令失败";
        /* 一次长按只给一次机会：用掉了就作废这次触发，
           否则同一次长按还能接着点「恢复出厂设置」。 */
        if (ok) {
            factory_reset_clear_pending();
        }
    } else if (strcmp(action, "factory") == 0) {
        /* 口令先恢复（web_auth 管的命名空间），其余由 factory_reset 清，
           清完等 BOOT 松开再重启。 */
        ok = web_auth_reset_to_default();
        if (ok) {
            ok = (factory_reset_apply() == ESP_OK);
        }
        msg = ok ? "" : "恢复出厂设置失败";
    } else {
        msg = "未知操作";
    }

    char json[160];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false", msg);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/** 未登录用：必须先在设备上长按 BOOT 8 秒。 */
static esp_err_t api_factory_reset_post(httpd_req_t *req)
{
    return factory_reset_post_common(req, true);
}

/** 已登录用：登录本身就是身份证明，不用再碰设备。 */
static esp_err_t api_factory_reset_apply_post(httpd_req_t *req)
{
    return factory_reset_post_common(req, false);
}

/* ---------------------------------------------------------------- 固件 OTA */

/* 固件是边收边写 flash 的，不能整块读进内存：
   当前固件 1.2MB，整块读进来会把堆吃光。 */
#define OTA_CHUNK_SIZE 4096

/* 升级成功后等这么久再重启，让浏览器把响应先收完。
   不能在 handler 里直接 esp_restart()：响应还没发出去，浏览器会以为
   上传失败，而固件其实已经切好了 —— 用户会以为升级没成，再传一次。 */
#define OTA_RESTART_DELAY_MS 1500

/** 升级成功后延时重启。 */
static void ota_restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(OTA_RESTART_DELAY_MS));
    ESP_LOGI(TAG, "新固件已就绪，重启");
    esp_restart();
}

/** 回一个 500 + JSON 错误，前端直接显示 msg。 */
static void ota_reply_error(httpd_req_t *req, const char *msg)
{
    char json[160];
    snprintf(json, sizeof(json), "{\"ok\":false,\"msg\":\"%s\"}", msg);
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
}

/**
 * GET /api/ota —— 当前版本、编译时间、正在跑哪个分区、下次升级写哪个分区。
 */
static esp_err_t ota_info_get(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    char json[360];
    snprintf(json, sizeof(json),
             "{\"version\":\"%s\",\"built\":\"%s %s\",\"project\":\"%s\","
             "\"running\":\"%s\",\"next\":\"%s\",\"next_size\":%u}",
             app->version, app->date, app->time, app->project_name,
             running ? running->label : "?",
             next ? next->label : "",
             next ? (unsigned)next->size : 0u);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * POST /api/ota —— 接收一个 app 固件（.bin）并写进另一个 app 分区。
 *
 * 请求体就是固件本身（application/octet-stream），边收边写 flash，
 * 不整块读进内存 —— 固件 1.2MB，整块读进来会把内存吃光。
 *
 * 流程：esp_ota_begin（擦目标分区）→ 循环 recv + esp_ota_write →
 * esp_ota_end（校验镜像）→ esp_ota_set_boot_partition → 延时重启。
 *
 * 任何一步失败都**不改启动分区**，设备继续跑现在的固件：
 * 写一半断电、传错文件、校验不过，都只是这次升级作废，不会变砖。
 */
static esp_err_t ota_upload_post(httpd_req_t *req)
{
    int total = req->content_len;
    if (total <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "空请求体");
        return ESP_OK;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        ESP_LOGE(TAG, "没有可用的升级分区（分区表里缺 ota_1？）");
        ota_reply_error(req, "没有可用的升级分区");
        return ESP_OK;
    }
    if ((size_t)total > target->size) {
        ESP_LOGE(TAG, "固件 %d 字节，超过升级分区 %u 字节", total, (unsigned)target->size);
        ota_reply_error(req, "固件比升级分区还大");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "开始 OTA：%d 字节 → 分区 %s（容量 %u 字节）",
             total, target->label, (unsigned)target->size);

    char *buf = malloc(OTA_CHUNK_SIZE);
    if (buf == NULL) {
        ota_reply_error(req, "内存不足");
        return ESP_OK;
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin 失败: %s", esp_err_to_name(err));
        free(buf);
        ota_reply_error(req, "升级分区擦除失败");
        return ESP_OK;
    }

    /* 擦 1.9MB 分区要好几秒，这期间 flash 缓存被挂起、别的任务跑不动。
       任务看门狗已放宽到 10 秒（sdkconfig.defaults 有说明），
       正常够用；万一超时被重启，启动分区还没改，
       设备会继续跑旧固件 —— 升级作废但不变砖。 */
    int received = 0;
    while (received < total) {
        int want = total - received;
        if (want > OTA_CHUNK_SIZE) {
            want = OTA_CHUNK_SIZE;
        }

        int n = httpd_req_recv(req, buf, want);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;   /* 客户端只是慢，接着等 */
            }
            ESP_LOGE(TAG, "接收中断（已收 %d/%d 字节）", received, total);
            esp_ota_abort(handle);
            free(buf);
            ota_reply_error(req, "接收中断");
            return ESP_OK;
        }

        err = esp_ota_write(handle, buf, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write 失败: %s", esp_err_to_name(err));
            esp_ota_abort(handle);
            free(buf);
            ota_reply_error(req, "写入 flash 失败");
            return ESP_OK;
        }
        received += n;
    }
    free(buf);

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end 失败: %s", esp_err_to_name(err));
        ota_reply_error(req, "固件校验失败，不是有效的 app 固件");
        return ESP_OK;
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition 失败: %s", esp_err_to_name(err));
        ota_reply_error(req, "切换启动分区失败");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "OTA 完成：已写入 %d 字节，下次启动分区 = %s", total, target->label);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    xTaskCreate(ota_restart_task, "ota_restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/* 门禁包装：这些 handler 都要先过 require_login */
AUTHED(creds_get)
AUTHED(wifi_disconnect_post)
AUTHED(backlight_post)
AUTHED(relay_post)
AUTHED(tasks_get)
AUTHED(task_delete_post)
AUTHED(task_pause_post)
AUTHED(chat_post)
AUTHED(chat_poll_get)
AUTHED(chat_conflicts_get)
AUTHED(llm_key_get)
AUTHED(llm_key_post)
AUTHED(llm_key_clear_post)
AUTHED(llm_test_post)
AUTHED(llm_test_get)
AUTHED(api_factory_reset_apply_post)
AUTHED(ota_info_get)
AUTHED(ota_upload_post)

/** 未注册路径统一 302 回首页，配上网关探测就会自动弹出配网页。 */
static esp_err_t captive_redirect(httpd_req_t *req)
{
    /* 没登录就先去登录页（已连外网时控制台是要登录的）；
       没连外网时依旧去配网页 —— 用户连上热点就是来配网的。 */
    char location[96];
    if (net_sta_connected() && !web_auth_check(req)) {
        snprintf(location, sizeof(location), "/login");
    } else {
        /* 固定用热点 IP：请求的 Host 是手机的联网探测域名（gstatic 之类），
           拿它拼 Location 会把用户送到外网去。 */
        snprintf(location, sizeof(location), "http://%s/provision", CONFIG_AGENT_AP_IP);
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

static const httpd_uri_t s_routes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = root_get},
    {.uri = "/app.css", .method = HTTP_GET, .handler = css_get},
    {.uri = "/app.js", .method = HTTP_GET, .handler = js_get},
    {.uri = "/login", .method = HTTP_GET, .handler = login_page_get},
    {.uri = "/login", .method = HTTP_POST, .handler = login_post},
    {.uri = "/logout", .method = HTTP_GET, .handler = logout_get},
    {.uri = "/provision", .method = HTTP_GET, .handler = provision_get},
    {.uri = "/provision.css", .method = HTTP_GET, .handler = provision_css_get},
    {.uri = "/provision.js", .method = HTTP_GET, .handler = provision_js_get},
    {.uri = "/netscan.js", .method = HTTP_GET, .handler = netscan_js_get},
    {.uri = "/chat.js", .method = HTTP_GET, .handler = chat_js_get},
    {.uri = "/chat.css", .method = HTTP_GET, .handler = chat_css_get},
    {.uri = "/api/auth", .method = HTTP_GET, .handler = api_auth_get},
    {.uri = "/api/factory-reset", .method = HTTP_GET, .handler = api_factory_reset_get},
    {.uri = "/api/factory-reset", .method = HTTP_POST, .handler = api_factory_reset_post},
    {.uri = "/api/factory-reset/apply", .method = HTTP_POST, .handler = api_factory_reset_apply_post_authed},
    {.uri = "/api/password", .method = HTTP_POST, .handler = api_password_post},
    {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get},
    {.uri = "/api/creds", .method = HTTP_GET, .handler = creds_get_authed},
    {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
    {.uri = "/api/chat", .method = HTTP_POST, .handler = chat_post_authed},
    {.uri = "/api/chat/poll", .method = HTTP_GET, .handler = chat_poll_get_authed},
    {.uri = "/api/chat/conflicts", .method = HTTP_GET, .handler = chat_conflicts_get_authed},
    {.uri = "/api/llm/key", .method = HTTP_GET, .handler = llm_key_get_authed},
    {.uri = "/api/llm/key", .method = HTTP_POST, .handler = llm_key_post_authed},
    {.uri = "/api/llm/key/clear", .method = HTTP_POST, .handler = llm_key_clear_post_authed},
    {.uri = "/api/llm/test", .method = HTTP_POST, .handler = llm_test_post_authed},
    {.uri = "/api/llm/test", .method = HTTP_GET, .handler = llm_test_get_authed},
    {.uri = "/wifi", .method = HTTP_POST, .handler = wifi_post},
    {.uri = "/wifi/disconnect", .method = HTTP_POST, .handler = wifi_disconnect_post_authed},
    {.uri = "/api/relay", .method = HTTP_POST, .handler = relay_post_authed},
    {.uri = "/api/backlight", .method = HTTP_POST, .handler = backlight_post_authed},
    {.uri = "/api/tasks", .method = HTTP_GET, .handler = tasks_get_authed},
    {.uri = "/api/task/delete", .method = HTTP_POST, .handler = task_delete_post_authed},
    {.uri = "/api/task/pause", .method = HTTP_POST, .handler = task_pause_post_authed},
    {.uri = "/api/ota", .method = HTTP_GET, .handler = ota_info_get_authed},
    {.uri = "/api/ota", .method = HTTP_POST, .handler = ota_upload_post_authed},
    {.uri = "/*", .method = HTTP_GET, .handler = captive_redirect},
    {.uri = "/*", .method = HTTP_HEAD, .handler = captive_redirect},
};

esp_err_t web_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    /* 口令与会话要在有请求之前就绪 */
    web_auth_init();

    /* 轮询用的锁：保护静态的回复快照（多个连接可能同时轮询） */
    if (s_poll_lock == NULL) {
        s_poll_lock = xSemaphoreCreateMutex();
        if (s_poll_lock == NULL) {
            ESP_LOGE(TAG, "创建轮询锁失败");
            return ESP_FAIL;
        }
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /* 路由条数已经 39 条（静态资源 + API + 登录 + 恢复出厂 + OTA + 强制门户），
       给到 48 留余量。少了会在注册最后一条时报 ESP_ERR_HTTPD_HANDLERS_FULL，
       web 根本起不来。 */
    config.max_uri_handlers = 48;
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
