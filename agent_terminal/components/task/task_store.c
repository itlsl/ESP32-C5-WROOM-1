/**
 * @file task_store.c
 * @brief 任务表持久化：NVS 一条任务一个 entry。
 *
 * 为什么不放一个大 JSON：NVS 单条 entry 的值上限约 4000 字节（不能跨页），
 * 32 条任务塞不进一条。key 用 "t<id>"，删任务就是删那个 key。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "task_internal.h"

static const char *TAG = "task_store";

/** NVS 命名空间。 */
#define NVS_NS "agent_task"

/** 一条任务序列化后的最大字节数。 */
#define TASK_JSON_MAX 512

/* ---------------------------------------------------------------- 序列化 */

/** 把一条任务写成 JSON 串。 */
static char *task_to_json(const task_t *t)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "ty", t->type);
    cJSON_AddNumberToObject(root, "st", t->state);
    cJSON_AddStringToObject(root, "ti", t->title);
    cJSON_AddStringToObject(root, "so", t->source);
    cJSON_AddNumberToObject(root, "da", (double)t->due_at);
    cJSON_AddNumberToObject(root, "pe", t->period_sec);
    cJSON_AddNumberToObject(root, "at", t->action.act);
    cJSON_AddNumberToObject(root, "ch", t->action.relay_ch);
    cJSON_AddNumberToObject(root, "on", t->action.relay_on ? 1 : 0);
    cJSON_AddNumberToObject(root, "du", t->action.duty);
    cJSON_AddNumberToObject(root, "ct", t->cond_temp);
    cJSON_AddNumberToObject(root, "hs", t->cond_hold_sec);
    cJSON_AddNumberToObject(root, "ca", t->cond_above);
    cJSON_AddNumberToObject(root, "rc", t->run_count);
    cJSON_AddNumberToObject(root, "mr", t->max_runs);
    cJSON_AddNumberToObject(root, "mg", t->min_gap_sec);
    cJSON_AddNumberToObject(root, "cr", (double)t->created_at);
    cJSON_AddNumberToObject(root, "lr", (double)t->last_run_at);
    cJSON_AddNumberToObject(root, "sc", t->step_count);
    cJSON_AddNumberToObject(root, "cs", t->cur_step);
    cJSON_AddNumberToObject(root, "gi", t->group_id);
    cJSON_AddNumberToObject(root, "po", t->pos);
    cJSON_AddNumberToObject(root, "cf", t->cond_fired);
    cJSON_AddNumberToObject(root, "dh", t->daily_hour);
    cJSON_AddNumberToObject(root, "dm", t->daily_min);
    cJSON_AddNumberToObject(root, "dy", t->day_offset);

    if (t->step_count > 0) {
        cJSON *arr = cJSON_AddArrayToObject(root, "sp");
        for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
            cJSON *s = cJSON_CreateObject();
            cJSON_AddNumberToObject(s, "a", t->steps[i].act.act);
            cJSON_AddNumberToObject(s, "c", t->steps[i].act.relay_ch);
            cJSON_AddNumberToObject(s, "o", t->steps[i].act.relay_on ? 1 : 0);
            cJSON_AddNumberToObject(s, "d", t->steps[i].act.duty);
            cJSON_AddNumberToObject(s, "w", t->steps[i].wait_sec);
            cJSON_AddNumberToObject(s, "hc", t->steps[i].has_cond);
            cJSON_AddNumberToObject(s, "ca", t->steps[i].cond_above);
            cJSON_AddNumberToObject(s, "ct", t->steps[i].cond_temp);
            cJSON_AddItemToArray(arr, s);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json != NULL && strlen(json) >= TASK_JSON_MAX) {
        /* 超长说明哪里写坏了 —— 宁可不存，也不能存进去一个半截的 JSON */
        ESP_LOGE(TAG, "任务 %u 的 JSON 超长（%u 字节），不存",
                 (unsigned)t->id, (unsigned)strlen(json));
        free(json);
        return NULL;
    }
    return json;
}

/* ---------------------------------------------------------------- 反序列化 */

/** 从 JSON 串还原一条任务。 */
static bool task_from_json(const char *json, task_t *t)
{
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return false;
    }
    memset(t, 0, sizeof(*t));
    /* 0xFF = 「不用每天几点」—— 老记录没有这个字段，别把 0 当成「每天 0 点」 */
    t->daily_hour = 0xFF;
    t->daily_min = 0xFF;

    cJSON *v;
#define GET_NUM(key, dst)                          \
    do {                                            \
        v = cJSON_GetObjectItem(root, key);        \
        if (cJSON_IsNumber(v)) {                   \
            (dst) = (int32_t)v->valuedouble;       \
        }                                           \
    } while (0)
/* 时间戳是 64 位：epoch 秒到 2038 年前都放得下 int32，但别在中间截断 */
#define GET_NUM64(key, dst)                        \
    do {                                            \
        v = cJSON_GetObjectItem(root, key);        \
        if (cJSON_IsNumber(v)) {                   \
            (dst) = (int64_t)v->valuedouble;       \
        }                                           \
    } while (0)

    GET_NUM("ty", t->type);
    GET_NUM("st", t->state);
    GET_NUM("pe", t->period_sec);
    GET_NUM("at", t->action.act);
    GET_NUM("ch", t->action.relay_ch);
    GET_NUM("du", t->action.duty);
    GET_NUM("hs", t->cond_hold_sec);
    GET_NUM("ca", t->cond_above);
    GET_NUM("rc", t->run_count);
    GET_NUM("mr", t->max_runs);
    GET_NUM("mg", t->min_gap_sec);
    GET_NUM("sc", t->step_count);
    GET_NUM("cs", t->cur_step);
    GET_NUM("gi", t->group_id);
    GET_NUM("cf", t->cond_fired);
    GET_NUM("dh", t->daily_hour);
    GET_NUM("dm", t->daily_min);
    GET_NUM64("da", t->due_at);
    GET_NUM64("cr", t->created_at);
    GET_NUM64("lr", t->last_run_at);
#undef GET_NUM
#undef GET_NUM64

    v = cJSON_GetObjectItem(root, "on");
    t->action.relay_on = cJSON_IsNumber(v) && v->valuedouble != 0;

    /* 位置号：老记录没这个字段 → 0（排序时靠「编号大的在前」兜底） */
    v = cJSON_GetObjectItem(root, "po");
    if (cJSON_IsNumber(v) && v->valuedouble > 0) {
        t->pos = (uint32_t)v->valuedouble;
    }

    /* 推迟几天：老记录没这个字段 → 0（「下一个该时刻」） */
    v = cJSON_GetObjectItem(root, "dy");
    if (cJSON_IsNumber(v) && v->valuedouble > 0) {
        t->day_offset = (uint8_t)(v->valuedouble > 255 ? 255 : v->valuedouble);
    }

    v = cJSON_GetObjectItem(root, "ct");
    if (cJSON_IsNumber(v)) {
        t->cond_temp = (float)v->valuedouble;
    }

    v = cJSON_GetObjectItem(root, "ti");
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        snprintf(t->title, sizeof(t->title), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItem(root, "so");
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        snprintf(t->source, sizeof(t->source), "%s", v->valuestring);
    }

    cJSON *arr = cJSON_GetObjectItem(root, "sp");
    if (cJSON_IsArray(arr)) {
        int n = 0;
        cJSON *s = NULL;
        cJSON_ArrayForEach(s, arr) {
            if (n >= TASK_STEP_MAX) {
                break;
            }
            cJSON *a = cJSON_GetObjectItem(s, "a");
            cJSON *c = cJSON_GetObjectItem(s, "c");
            cJSON *o = cJSON_GetObjectItem(s, "o");
            cJSON *d = cJSON_GetObjectItem(s, "d");
            cJSON *w = cJSON_GetObjectItem(s, "w");
            if (cJSON_IsNumber(a)) {
                t->steps[n].act.act = (uint8_t)a->valuedouble;
            }
            if (cJSON_IsNumber(c)) {
                t->steps[n].act.relay_ch = (int32_t)c->valuedouble;
            }
            if (cJSON_IsNumber(o)) {
                t->steps[n].act.relay_on = o->valuedouble != 0;
            }
            if (cJSON_IsNumber(d)) {
                t->steps[n].act.duty = (int32_t)d->valuedouble;
            }
            if (cJSON_IsNumber(w)) {
                t->steps[n].wait_sec = (int32_t)w->valuedouble;
            }
            n++;
        }
        if (n < t->step_count) {
            t->step_count = (uint8_t)n;
        }
    }

    cJSON_Delete(root);
    return true;
}

/* ---------------------------------------------------------------- NVS 读写 */

/** entry 的 key 形如 "t123" —— 取其中的数字当任务编号。 */
static bool key_to_id(const char *key, uint32_t *out_id)
{
    if (key == NULL || key[0] != 't' || key[1] == '\0') {
        return false;
    }
    uint32_t id = 0;
    for (const char *p = key + 1; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        id = id * 10 + (uint32_t)(*p - '0');
    }
    *out_id = id;
    return true;
}

esp_err_t task_store_load(task_t *out, int max, int *out_count)
{
    if (out == NULL || out_count == NULL || max <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "NVS 初始化返回 %s", esp_err_to_name(err));
    }

    nvs_handle_t h;
    err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        /* 一个任务都没有是很正常的状态，不是错误 */
        ESP_LOGI(TAG, "NVS 里没有 %s 命名空间（一条任务都没存过）", NVS_NS);
        return ESP_OK;
    }

    /* 分区还剩多少空间 —— 空间耗尽时新任务存不进去（重启就没了） */
    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK) {
        ESP_LOGI(TAG, "NVS 空间：已用 entry %u，空闲 entry %u，命名空间 %u",
                 (unsigned)st.used_entries, (unsigned)st.free_entries,
                 (unsigned)st.namespace_count);
    }

    int count = 0;
    nvs_iterator_t it = NULL;
    if (nvs_entry_find_in_handle(h, NVS_TYPE_STR, &it) == ESP_OK && it != NULL) {
        do {
            nvs_entry_info_t info;
            if (nvs_entry_info(it, &info) != ESP_OK) {
                break;
            }
            uint32_t id = 0;
            if (!key_to_id(info.key, &id) || count >= max) {
                continue;
            }
            /* 先问长度：超了就不读，省得被截成半个 JSON */
            size_t need = 0;
            if (nvs_get_str(h, info.key, NULL, &need) != ESP_OK) {
                continue;
            }
            if (need >= TASK_JSON_MAX) {
                ESP_LOGW(TAG, "任务 %u 存的内容太大（%u 字节），跳过", (unsigned)id,
                         (unsigned)need);
                continue;
            }
            char buf[TASK_JSON_MAX];
            size_t len = sizeof(buf);
            if (nvs_get_str(h, info.key, buf, &len) != ESP_OK) {
                continue;
            }
            if (task_from_json(buf, &out[count])) {
                out[count].id = id;
                count++;
            } else {
                ESP_LOGW(TAG, "任务 %u 的内容解析不了，跳过", (unsigned)id);
            }
        } while (nvs_entry_next(&it) == ESP_OK);
    }
    nvs_release_iterator(it);
    nvs_close(h);

    *out_count = count;
    ESP_LOGI(TAG, "从 NVS 恢复 %d 条任务", count);
    return ESP_OK;
}

esp_err_t task_store_save(const task_t *t)
{
    if (t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char *json = task_to_json(t);
    if (json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 命名空间失败：%s", esp_err_to_name(err));
        free(json);
        return err;
    }
    char key[16];
    snprintf(key, sizeof(key), "t%u", (unsigned)t->id);
    err = nvs_set_str(h, key, json);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    free(json);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写任务 %u 失败：%s", (unsigned)t->id, esp_err_to_name(err));
    }
    return err;
}

esp_err_t task_store_remove(uint32_t id)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    char key[16];
    snprintf(key, sizeof(key), "t%u", (unsigned)id);
    err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK; /* 本来就没有，也算删掉了 */
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    /* 每次删都留个痕迹 —— 任务莫名消失时，这里能看出是谁动的手 */
    ESP_LOGI(TAG, "从 NVS 删掉任务 %u", (unsigned)id);
    return err;
}
