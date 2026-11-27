/**
 * @file agent.c
 * @brief 智能体会话编排实现。
 *
 * 一次问答的流程：
 *   1. web 收到提问 → agent_ask() 把问题放进队列，立刻返回；
 *   2. 会话任务取问题 → 拼「设备状态 system 提示 + 历史 + 提问」→ 调 llm；
 *   3. 模型每吐一段就写进回复缓冲；
 *   4. web 用 agent_poll() 轮询回复缓冲，浏览器那边就是流式显示。
 *
 * 为什么不让 web handler 直接等模型：httpd 是单任务，一个 handler 卡住
 * 几十秒，整个 Web 服务（连温度曲线轮询）都会跟着停。所以模型请求放在
 * 自己的任务里跑，handler 只做毫秒级的读缓冲。
 */
#include "agent.h"

#include <stdio.h>
#include <string.h>

#include "app.h"
#include "bsp.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"

static const char *TAG = "agent";

/** 历史最多留几条消息（约 3 轮对话）。 */
#define HISTORY_MAX 10

/** 历史里单条消息的字节上限。 */
#define HISTORY_TEXT_MAX 768

/** 用户单次提问的字节上限。 */
#define QUESTION_MAX 512

/** system 提示（设备状态）的字节上限。 */
#define SYSTEM_MAX 1024

/** 会话任务栈：里面跑着 TLS 握手，比别的任务宽。 */
#define CHAT_TASK_STACK 14336

typedef struct {
    char role[10];
    char content[HISTORY_TEXT_MAX];
} history_item_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;

static char s_question[QUESTION_MAX];
static char s_reply[AGENT_REPLY_MAX];
static size_t s_reply_len;
static bool s_done = true;
static bool s_error;
static bool s_active;

static history_item_t s_history[HISTORY_MAX];
static int s_hist_count;

/* 连通性测试的参数与结果。
   放在静态区而不是会话任务的栈上：任务栈要留给 TLS 握手。 */
static struct {
    bool pending;   /**< 已排队，等着跑 */
    bool done;      /**< 跑完了 */
    bool ok;        /**< 跑成功没有 */
    char key[160];
    char url[128];
    char model[64];
    char reply[256];
    char err[192];
} s_test;

/* ---------------------------------------------------------------- 历史 */

static void history_push(const char *role, const char *text)
{
    if (s_hist_count >= HISTORY_MAX) {
        /* 满了就挤掉最老的一条 */
        memmove(&s_history[0], &s_history[1], sizeof(history_item_t) * (HISTORY_MAX - 1));
        s_hist_count = HISTORY_MAX - 1;
    }
    history_item_t *item = &s_history[s_hist_count++];
    snprintf(item->role, sizeof(item->role), "%s", role);
    snprintf(item->content, sizeof(item->content), "%s", text);
}

/* ---------------------------------------------------------------- 设备状态 */

/**
 * 拼一份「此刻的真实读数」给模型。
 *
 * 状态查询走这条路而不是工具调用：模型每次回答都能看到当下数值，
 * 问「现在多少度」直接答数字，链路短、不给模型动手的能力。
 */
static void build_system_prompt(char *out, size_t len)
{
    char temp_buf[48];
    float celsius = 0.0f;
    if (sensor_read_temperature(&celsius) == ESP_OK) {
        snprintf(temp_buf, sizeof(temp_buf), "%.1f ℃", (double)celsius);
    } else {
        snprintf(temp_buf, sizeof(temp_buf), "未知（传感器没读到）");
    }

    char net_buf[96];
    char ssid[33] = "";
    char ip[16] = "";
    int rssi = 0;
    if (net_sta_connected()) {
        net_get_ip(ip, sizeof(ip));
        net_get_sta_info(ssid, sizeof(ssid), &rssi);
        snprintf(net_buf, sizeof(net_buf), "已连接 %s（%d dBm），IP %s", ssid, rssi, ip);
    } else {
        snprintf(net_buf, sizeof(net_buf), "未连接外网（当前只有本地热点）");
    }

    uint32_t uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    uint32_t heap_kb = esp_get_free_heap_size() / 1024;

    snprintf(out, len,
             "你是 ESP32-C5 智能体终端的内置助手，正在通过网页与用户对话。\n"
             "你可以回答用户关于这台设备当前状态的问题 —— 下面这份状态是此刻的真实读数，"
             "直接引用具体数值，别含糊。\n"
             "当前版本只能查询状态，不能替用户开关继电器或改亮度；用户要求动手时，"
             "请直说这一步暂时要他在控制台手动操作。\n"
             "用简体中文回答，简洁直接，不啰嗦。\n\n"
             "当前设备状态：\n"
             "- 环境温度：%s\n"
             "- 继电器 1：%s\n"
             "- 继电器 2：%s\n"
             "- 屏幕背光：%u%%\n"
             "- 网络：%s\n"
             "- 会话状态：%s\n"
             "- 剩余可用内存：%u KB\n"
             "- 已运行：%u 小时 %u 分\n",
             temp_buf,
             relay_get(RELAY_1) ? "开" : "关",
             relay_get(RELAY_2) ? "开" : "关",
             (unsigned)bsp_backlight_get_duty(),
             net_buf,
             app_state_name(app_state()),
             (unsigned)heap_kb,
             (unsigned)(uptime_s / 3600),
             (unsigned)((uptime_s % 3600) / 60));
}

/* ---------------------------------------------------------------- 回调 */

/** 模型每吐一段就写进回复缓冲。 */
static void on_delta(const char *text, size_t len, void *ctx)
{
    (void)ctx;
    if (text == NULL || len == 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t room = sizeof(s_reply) - 1 - s_reply_len;
    size_t n = (len < room) ? len : room;
    memcpy(s_reply + s_reply_len, text, n);
    s_reply_len += n;
    s_reply[s_reply_len] = '\0';
    xSemaphoreGive(s_lock);
}

/* ---------------------------------------------------------------- 会话任务 */

static void chat_task(void *arg)
{
    (void)arg;
    uint8_t dummy;

    while (true) {
        if (xQueueReceive(s_queue, &dummy, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* 这一轮可能是「连通性测试」而不是提问 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool is_test = s_test.pending;
        xSemaphoreGive(s_lock);

        if (is_test) {
            char reply[128] = "";
            char err[160] = "";
            /* 参数放在静态区：这里只读，不用占栈 */
            esp_err_t ret = llm_test(s_test.key[0] != '\0' ? s_test.key : NULL,
                                     s_test.url[0] != '\0' ? s_test.url : NULL,
                                     s_test.model[0] != '\0' ? s_test.model : NULL,
                                     reply, sizeof(reply), err, sizeof(err));

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_test.pending = false;
            s_test.done = true;
            s_test.ok = (ret == ESP_OK);
            snprintf(s_test.reply, sizeof(s_test.reply), "%s", reply);
            snprintf(s_test.err, sizeof(s_test.err), "%s", err);
            s_test.key[0] = '\0';
            s_test.url[0] = '\0';
            s_test.model[0] = '\0';
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "连通性测试：%s", s_test.ok ? "通过" : s_test.err);
            continue;
        }

        char question[QUESTION_MAX];
        char system[SYSTEM_MAX];
        llm_message_t messages[HISTORY_MAX + 2];
        size_t count = 0;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(question, sizeof(question), "%s", s_question);
        build_system_prompt(system, sizeof(system));
        xSemaphoreGive(s_lock);

        messages[count].role = "system";
        messages[count].content = system;
        count++;

        /* 历史只在会话任务里改，读的时候不用再加锁 */
        for (int i = 0; i < s_hist_count; i++) {
            messages[count].role = s_history[i].role;
            messages[count].content = s_history[i].content;
            count++;
        }
        messages[count].role = "user";
        messages[count].content = question;
        count++;

        ESP_LOGI(TAG, "提问：%s", question);

        char err[192] = "";
        esp_err_t ret = llm_chat_stream(messages, count, on_delta, NULL, err, sizeof(err));

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (ret != ESP_OK) {
            s_error = true;
            snprintf(s_reply, sizeof(s_reply), "%s", err[0] != '\0' ? err : "模型调用失败");
            s_reply_len = strlen(s_reply);
            ESP_LOGE(TAG, "问答失败：%s", s_reply);
        } else {
            /* 成功的一问一答进历史，供下一轮参考 */
            history_push("user", question);
            history_push("assistant", s_reply);
        }
        s_done = true;
        s_active = false;
        xSemaphoreGive(s_lock);
    }
}

/* ---------------------------------------------------------------- 对外接口 */

esp_err_t agent_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_queue = xQueueCreate(1, sizeof(uint8_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ret = xTaskCreate(chat_task, "chat_task", CHAT_TASK_STACK, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "创建会话任务失败");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "智能体会话就绪（历史上限 %d 条，单条 %d 字节）", HISTORY_MAX,
             HISTORY_TEXT_MAX);
    return ESP_OK;
}

esp_err_t agent_ask(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!llm_has_key()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(s_question, sizeof(s_question), "%s", text);
    s_reply_len = 0;
    s_reply[0] = '\0';
    s_done = false;
    s_error = false;
    s_active = true;
    xSemaphoreGive(s_lock);

    /* 队列里放的是一个「有人提问了」的信号字节 —— 不能传 NULL，
       FreeRTOS 会断言 pvItemToQueue != NULL。问题正文在 s_question 里。 */
    uint8_t token = 1;
    if (xQueueSend(s_queue, &token, 0) != pdTRUE) {
        /* 队列满了（理论上不会），把状态退回去，别把会话卡死 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_active = false;
        s_done = true;
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void agent_poll(agent_reply_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out->text, s_reply, sizeof(out->text));
    out->done = s_done;
    out->error = s_error;
    out->active = s_active;
    xSemaphoreGive(s_lock);
}

esp_err_t agent_test_start(const char *key, const char *url, const char *model)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active || s_test.pending) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_test.pending = true;
    s_test.done = false;
    s_test.ok = false;
    s_test.reply[0] = '\0';
    s_test.err[0] = '\0';
    snprintf(s_test.key, sizeof(s_test.key), "%s", key != NULL ? key : "");
    snprintf(s_test.url, sizeof(s_test.url), "%s", url != NULL ? url : "");
    snprintf(s_test.model, sizeof(s_test.model), "%s", model != NULL ? model : "");
    xSemaphoreGive(s_lock);

    uint8_t token = 1;
    if (xQueueSend(s_queue, &token, 0) != pdTRUE) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_test.pending = false;
        s_test.done = true;
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t agent_test_result(char *reply, size_t reply_len, char *err, size_t err_len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_test.done) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (reply != NULL && reply_len > 0) {
        snprintf(reply, reply_len, "%s", s_test.reply);
    }
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", s_test.err);
    }
    bool ok = s_test.ok;
    xSemaphoreGive(s_lock);
    return ok ? ESP_OK : ESP_FAIL;
}

void agent_history_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_active) {
        s_hist_count = 0;
        ESP_LOGI(TAG, "会话历史已清空");
    }
    xSemaphoreGive(s_lock);
}

bool agent_ready(void)
{
    return llm_has_key();
}
