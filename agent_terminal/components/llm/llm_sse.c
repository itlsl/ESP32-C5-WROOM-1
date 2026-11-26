/**
 * @file llm_sse.c
 * @brief SSE 增量解析实现。
 *
 * 只有 cJSON 一个依赖，纯逻辑 —— 主机上可以直接编译这段做单元测试
 * （见 test/ 目录）。
 */
#include "llm_sse.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

void llm_sse_init(llm_sse_t *p, llm_delta_cb_t cb, void *ctx)
{
    memset(p, 0, sizeof(*p));
    p->cb = cb;
    p->ctx = ctx;
}

/** 处理一行完整的 SSE 数据行。 */
static void handle_line(llm_sse_t *p, const char *line)
{
    if (line[0] == '\0') {
        return;
    }

    const char *payload = line;
    if (strncmp(line, "data:", 5) == 0) {
        payload = line + 5;
        while (*payload == ' ') {
            payload++;
        }
        if (*payload == '\0') {
            return;
        }
        if (strcmp(payload, "[DONE]") == 0) {
            p->done = true;
            return;
        }
    } else if (line[0] == ':' || strncmp(line, "event:", 6) == 0 ||
               strncmp(line, "id:", 3) == 0 || strncmp(line, "retry:", 6) == 0) {
        /* SSE 的其它字段行，忽略 */
        return;
    }
    /* 注意：不是 "data:" 开头不代表可以忽略 ——
       参数非法时服务端直接吐裸 JSON（没有 data: 前缀），
       那种情况必须照样把错误抓出来，否则页面只会显示「空回复」。 */

    cJSON *json = cJSON_Parse(payload);
    if (json == NULL) {
        return;
    }

    /* 错误也走同一个信封 */
    cJSON *base = cJSON_GetObjectItem(json, "base_resp");
    if (base != NULL) {
        cJSON *code = cJSON_GetObjectItem(base, "status_code");
        if (cJSON_IsNumber(code)) {
            p->status_code = (long)code->valuedouble;
        }
        cJSON *msg = cJSON_GetObjectItem(base, "status_msg");
        if (cJSON_IsString(msg) && msg->valuestring != NULL && msg->valuestring[0] != '\0') {
            /* status_code = 0 且文案是 success 之类，表示这一块是正常的 */
            bool benign = (p->status_code == 0) &&
                          (strcmp(msg->valuestring, "success") == 0 ||
                           strcmp(msg->valuestring, "ok") == 0);
            if (!benign && p->err[0] == '\0') {
                snprintf(p->err, sizeof(p->err), "%s", msg->valuestring);
            }
        }
    }
    cJSON *err_obj = cJSON_GetObjectItem(json, "error");
    if (err_obj != NULL) {
        cJSON *msg = cJSON_GetObjectItem(err_obj, "message");
        if (cJSON_IsString(msg) && msg->valuestring != NULL && p->err[0] == '\0') {
            snprintf(p->err, sizeof(p->err), "%s", msg->valuestring);
        }
    }

    /* choices 是**数组**（[{"index":0,"delta":{...}}]），不是对象 ——
       用 cJSON_GetObjectItem 取数组里的 key 是取不到的。 */
    cJSON *choices = cJSON_GetObjectItem(json, "choices");
    cJSON *choice = NULL;
    if (choices != NULL) {
        if (cJSON_IsArray(choices)) {
            choice = cJSON_GetArrayItem(choices, 0);
        } else if (cJSON_IsObject(choices)) {
            choice = choices;
        }
    }
    if (choice != NULL) {
        /* 增量正文在 delta.content；
           原生 v2 接口流式的**最后一块**带的是完整消息（message.content）——
           那是全文，不能追加（会把已收到的正文再拼一遍），
           只在全程没收到过增量时用它兜底。 */
        cJSON *delta = cJSON_GetObjectItem(choice, "delta");
        cJSON *content = delta != NULL ? cJSON_GetObjectItem(delta, "content") : NULL;
        if (cJSON_IsString(content) && content->valuestring != NULL &&
            content->valuestring[0] != '\0') {
            p->got_delta = true;
        } else if (p->got_delta) {
            content = NULL;
        } else {
            cJSON *msg = cJSON_GetObjectItem(choice, "message");
            content = msg != NULL ? cJSON_GetObjectItem(msg, "content") : NULL;
        }
        if (cJSON_IsString(content) && content->valuestring != NULL &&
            content->valuestring[0] != '\0') {
            if (p->cb != NULL) {
                p->cb(content->valuestring, strlen(content->valuestring), p->ctx);
            }
        }
    }
    cJSON_Delete(json);
}

void llm_sse_feed(llm_sse_t *p, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == '\n') {
            p->line[p->line_len] = '\0';
            handle_line(p, p->line);
            p->line_len = 0;
            continue;
        }
        if (c == '\r') {
            continue;
        }
        /* 行太长就丢掉后面的部分，避免缓冲越界 */
        if (p->line_len + 1 < sizeof(p->line)) {
            p->line[p->line_len++] = c;
        }
    }
}

long llm_sse_error_code(const char *body)
{
    cJSON *json = cJSON_Parse(body);
    if (json == NULL) {
        return 0;
    }
    long code = 0;
    cJSON *base = cJSON_GetObjectItem(json, "base_resp");
    if (base != NULL) {
        cJSON *c = cJSON_GetObjectItem(base, "status_code");
        if (cJSON_IsNumber(c)) {
            code = (long)c->valuedouble;
        }
    }
    if (code == 0) {
        cJSON *err = cJSON_GetObjectItem(json, "error");
        if (err != NULL) {
            cJSON *c = cJSON_GetObjectItem(err, "code");
            if (cJSON_IsNumber(c)) {
                code = (long)c->valuedouble;
            }
        }
    }
    cJSON_Delete(json);
    return code;
}

void llm_sse_finish(llm_sse_t *p)
{
    if (p == NULL || p->line_len == 0) {
        return;
    }
    /* 缓冲里还有半行：服务端没给结尾换行（错误体常见），
       不处理的话这一行就丢了。 */
    p->line[p->line_len] = '\0';
    handle_line(p, p->line);
    p->line_len = 0;
}

void llm_sse_extract_error(const char *body, char *out, size_t out_len)
{
    cJSON *json = cJSON_Parse(body);
    if (json == NULL) {
        snprintf(out, out_len, "%s", body);
        return;
    }

    const char *msg = NULL;
    cJSON *err = cJSON_GetObjectItem(json, "error");
    if (err != NULL) {
        cJSON *m = cJSON_GetObjectItem(err, "message");
        if (cJSON_IsString(m)) {
            msg = m->valuestring;
        }
    }
    if (msg == NULL) {
        cJSON *base = cJSON_GetObjectItem(json, "base_resp");
        if (base != NULL) {
            cJSON *m = cJSON_GetObjectItem(base, "status_msg");
            if (cJSON_IsString(m)) {
                msg = m->valuestring;
            }
        }
    }
    snprintf(out, out_len, "%s", msg != NULL ? msg : body);
    cJSON_Delete(json);
}
