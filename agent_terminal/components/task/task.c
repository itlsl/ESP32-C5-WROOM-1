/**
 * @file task.c
 * @brief 任务表、请求判定、增删改查。纯逻辑，不碰硬件也不碰 FreeRTOS，
 *        可以在主机上做单元测试（见 test/）。
 */
#include "taskmgr.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "task_internal.h"

/* ---------------------------------------------------------------- 状态 */

/** 任务表。静态数组 —— 大小是算过的：32 条 × 约 230 字节 ≈ 7.3KB。 */
static task_t s_tasks[TASK_MAX];

/** 表里的条数。 */
static int s_count;

/** 下一个任务编号。单调递增，不复用（复用会让「任务 id」在日志里对不上）。 */
static uint32_t s_next_id = 1;

/** 墙钟时间源。没注册就等于「设备还不知道现在几点」。 */
static task_now_cb_t s_now_cb;

/** 执行完毕的通知出口。 */
static task_notify_cb_t s_notify_cb;
static void *s_notify_ctx;

/* ---------------------------------------------------------------- 小工具 */

/** 填一条拒绝原因。 */
static void say(char *buf, size_t len, const char *fmt, ...)
{
    if (buf == NULL || len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, len, fmt, ap);
    va_end(ap);
}

/** 复制一段文本，超长就截断（不把一个汉字切成两半）。 */
static void copy_text(char *dst, size_t dst_len, const char *src)
{
    if (dst == NULL || dst_len == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_len) {
        n = dst_len - 1;
        /* 回退到字符边界：先跳过续字节，再丢掉那个被截断的起始字节 */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
        if (n > 0 && ((unsigned char)src[n] & 0x80) != 0) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/** 现在几点（epoch 秒）。没有墙钟时返回 -1。 */
static int64_t now_sec(void)
{
    if (s_now_cb == NULL) {
        return -1;
    }
    return s_now_cb();
}

int64_t task_now(void)
{
    return now_sec();
}

/**
 * @brief 「每天 HH:MM」换算成下一个到期的时刻。
 *
 * @param now  当前 epoch 秒
 * @return 下一个 HH:MM 的 epoch 秒（本地时区算完再换回 UTC）
 */
static int64_t next_daily(int64_t now, int hour, int min)
{
    int64_t local = now + TASK_TZ_OFFSET_SEC;
    int64_t day_start = (local / 86400) * 86400;
    int64_t target = day_start + (int64_t)hour * 3600 + (int64_t)min * 60;
    if (target <= local) {
        target += 86400; /* 今天这个点已经过了，等明天 */
    }
    return target - TASK_TZ_OFFSET_SEC;
}

/* ---------------------------------------------------------------- 判定 */

/**
 * @brief 判定一个动作合不合法。
 *
 * 越界的继电器通道一律拒绝，不钳制 —— 钳到 1 等于「模型想说 3 号，
 * 结果开了 1 号」。亮度越界钳制（亮度超范围没有安全含义）。
 */
static bool check_action(task_action_t *a, char *reason, size_t len)
{
    switch ((task_act_t)a->act) {
    case TASK_ACT_RELAY:
        if (a->relay_ch != 1 && a->relay_ch != 2) {
            say(reason, len, "继电器通道只能是 1 或 2");
            return false;
        }
        return true;
    case TASK_ACT_BACKLIGHT:
        if (a->duty < 0 || a->duty > 100) {
            a->duty = (a->duty < 0) ? 0 : 100; /* 亮度钳到边界 */
        }
        return true;
    case TASK_ACT_REMIND:
        return true;
    default:
        say(reason, len, "不认识的动作");
        return false;
    }
    return false; /* 编译器看不到 enum 全覆盖，补一个兜底 */
}

esp_err_t task_check(task_req_t *req, char *reason, size_t reason_len)
{
    if (req == NULL) {
        say(reason, reason_len, "请求是空的");
        return ESP_ERR_INVALID_ARG;
    }
    if (req->type >= TASK_TYPE_COUNT) {
        say(reason, reason_len, "不认识的任务类型");
        return ESP_ERR_INVALID_ARG;
    }
    if (req->title[0] == '\0') {
        say(reason, reason_len, "任务得有个标题");
        return ESP_ERR_INVALID_ARG;
    }

    /* ---- 动作（钳制就地生效，所以 req 是非常量） ---- */
    if (req->type != TASK_TYPE_FLOW) {
        if (!check_action(&req->act, reason, reason_len)) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    switch ((task_type_t)req->type) {
    case TASK_TYPE_TIMER: {
        bool has_delay = req->delay_minutes > 0;
        bool has_daily = req->daily_hour >= 0 && req->daily_min >= 0;
        if (has_delay && has_daily) {
            say(reason, reason_len, "「多久以后」和「每天几点」只能给一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (!has_delay && !has_daily) {
            say(reason, reason_len, "定时任务得说清楚什么时候做");
            return ESP_ERR_INVALID_ARG;
        }
        if (has_delay) {
            if (req->delay_minutes > 43200) {
                say(reason, reason_len, "延迟最多 30 天（43200 分钟）");
                return ESP_ERR_INVALID_ARG;
            }
            if (req->repeat_minutes > 0 && req->repeat_minutes < 5) {
                say(reason, reason_len, "重复间隔至少 5 分钟");
                return ESP_ERR_INVALID_ARG;
            }
            if (req->repeat_minutes > 43200) {
                say(reason, reason_len, "重复间隔最多 30 天");
                return ESP_ERR_INVALID_ARG;
            }
        }
        if (has_daily) {
            if (req->daily_hour > 23 || req->daily_min > 59) {
                say(reason, reason_len, "每天的时间不合法");
                return ESP_ERR_INVALID_ARG;
            }
            if (req->repeat_minutes > 0) {
                say(reason, reason_len, "「每天几点」本身就是重复，不用再给重复间隔");
                return ESP_ERR_INVALID_ARG;
            }
        }
        break;
    }
    case TASK_TYPE_COND: {
        if (req->cond_temp < -40.0f || req->cond_temp > 100.0f) {
            say(reason, reason_len, "温度阈值超出合理范围（-40~100℃）");
            return ESP_ERR_INVALID_ARG;
        }
        if (req->cond_hold_minutes < 0 || req->cond_hold_minutes > 1440) {
            say(reason, reason_len, "条件持续时间最多 24 小时");
            return ESP_ERR_INVALID_ARG;
        }
        if (req->delay_minutes > 0 || req->repeat_minutes > 0 ||
            req->daily_hour >= 0) {
            say(reason, reason_len, "条件任务不用给时间，它自己会等条件满足");
            return ESP_ERR_INVALID_ARG;
        }
        break;
    }
    case TASK_TYPE_FLOW: {
        if (req->step_count == 0 || req->step_count > TASK_STEP_MAX) {
            say(reason, reason_len, "流程任务要有 1~%d 步", TASK_STEP_MAX);
            return ESP_ERR_INVALID_ARG;
        }
        if (req->repeat_minutes > 0) {
            say(reason, reason_len, "流程任务不支持重复");
            return ESP_ERR_INVALID_ARG;
        }
        for (int i = 0; i < req->step_count; i++) {
            if (!check_action(&req->steps[i].act, reason, reason_len)) {
                return ESP_ERR_INVALID_ARG;
            }
            if (req->steps[i].wait_sec < 0 || req->steps[i].wait_sec > 86400) {
                say(reason, reason_len, "第 %d 步的等待时间不合法", i + 1);
                return ESP_ERR_INVALID_ARG;
            }
        }
        break;
    }
    default:
        say(reason, reason_len, "不认识的任务类型");
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

/* ---------------------------------------------------------------- 增删改查 */

task_t *task_slot(int index)
{
    if (index < 0 || index >= s_count) {
        return NULL;
    }
    return &s_tasks[index];
}

int task_slot_count(void)
{
    return s_count;
}

int task_count(void)
{
    return s_count;
}

esp_err_t task_get_at(int index, task_t *out)
{
    if (out == NULL || index < 0 || index >= s_count) {
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_tasks[index];
    return ESP_OK;
}

esp_err_t task_get(uint32_t id, task_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            *out = s_tasks[i];
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

int task_list(task_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    int n = (s_count < max) ? s_count : max;
    memcpy(out, s_tasks, (size_t)n * sizeof(task_t));
    return n;
}

/** 一个动作的文字描述。 */
static void describe_action(const task_action_t *a, char *buf, size_t len)
{
    switch ((task_act_t)a->act) {
    case TASK_ACT_RELAY:
        snprintf(buf, len, "继电器%d%s", (int)a->relay_ch,
                 a->relay_on ? "通电" : "断开");
        break;
    case TASK_ACT_BACKLIGHT:
        snprintf(buf, len, "背光%d%%", (int)a->duty);
        break;
    case TASK_ACT_REMIND:
        snprintf(buf, len, "只提醒");
        break;
    default:
        snprintf(buf, len, "未知动作");
        break;
    }
}

/** 「什么时候做」的文字描述。 */
static void describe_when(const task_t *t, char *buf, size_t len)
{
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        if (t->period_sec >= 86400) {
            snprintf(buf, len, "每天一次");
        } else if (t->period_sec > 0) {
            snprintf(buf, len, "每%d分钟一次", (int)(t->period_sec / 60));
        } else {
            snprintf(buf, len, "只做一次");
        }
        break;
    case TASK_TYPE_COND:
        snprintf(buf, len, "温度%s%.1f℃持续%d分钟时", t->cond_above ? "高于" : "低于",
                 (double)t->cond_temp, (int)(t->cond_hold_sec / 60));
        break;
    case TASK_TYPE_FLOW:
        snprintf(buf, len, "共%d步", (int)t->step_count);
        break;
    default:
        buf[0] = '\0';
        break;
    }
}

int task_describe(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t o = 0;
    for (int i = 0; i < s_count; i++) {
        const task_t *t = &s_tasks[i];
        char act[40];
        if (t->type == TASK_TYPE_FLOW) {
            snprintf(act, sizeof(act), "%d步动作", (int)t->step_count);
        } else {
            describe_action(&t->action, act, sizeof(act));
        }
        char when[48];
        describe_when(t, when, sizeof(when));

        char line[192];
        int k = snprintf(line, sizeof(line), "%u. %s｜%s｜%s｜%s｜%s", (unsigned)t->id,
                         task_type_name(t->type), t->title, task_state_name(t->state), act,
                         when);
        if (k < 0) {
            continue;
        }
        if (o + (size_t)k + 2 > len) {
            break;
        }
        memcpy(out + o, line, (size_t)k);
        o += (size_t)k;
        out[o++] = '\n';
        out[o] = '\0';
    }
    return s_count;
}

/**
 * @brief 腾位置：已完成的旧任务优先让位。
 *
 * 表满了不能让用户建不了新任务 —— 把最老的已完成任务清掉腾位置。
 * 正在跑、暂停的、待执行的一律不动。
 */
static void reclaim(void)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].state != TASK_ST_DONE) {
            continue;
        }
        uint32_t dead = s_tasks[i].id;
        memmove(&s_tasks[i], &s_tasks[i + 1],
                (size_t)(s_count - i - 1) * sizeof(task_t));
        s_count--;
        task_store_remove(dead);
        return;
    }
}

/** 请求 → 任务条目。 */
static void fill_task(task_t *t, const task_req_t *req, int64_t now)
{
    memset(t, 0, sizeof(*t));
    t->id = s_next_id++;
    t->type = req->type;
    t->state = TASK_ST_PENDING;
    t->created_at = now;
    copy_text(t->title, sizeof(t->title), req->title);
    copy_text(t->source, sizeof(t->source), req->source);

    switch ((task_type_t)req->type) {
    case TASK_TYPE_TIMER:
        t->action = req->act;
        if (req->daily_hour >= 0 && req->daily_min >= 0) {
            t->due_at = next_daily(now, req->daily_hour, req->daily_min);
            t->period_sec = 86400;
        } else {
            t->due_at = now + (int64_t)req->delay_minutes * 60;
            t->period_sec = (req->repeat_minutes > 0) ? req->repeat_minutes * 60 : 0;
        }
        break;
    case TASK_TYPE_COND:
        t->action = req->act;
        t->cond_temp = req->cond_temp;
        t->cond_above = req->cond_above ? 1 : 0;
        t->cond_hold_sec = req->cond_hold_minutes * 60;
        break;
    case TASK_TYPE_FLOW:
        t->step_count = req->step_count;
        t->cur_step = 0;
        for (int i = 0; i < req->step_count; i++) {
            t->steps[i] = req->steps[i];
        }
        t->due_at = now + (int64_t)req->delay_minutes * 60;
        break;
    default:
        break;
    }
}

esp_err_t task_add(task_req_t *req, uint32_t *out_id)
{
    char reason[72];
    esp_err_t err = task_check(req, reason, sizeof(reason));
    if (err != ESP_OK) {
        return err;
    }

    int64_t now = now_sec();
    if (now < 0) {
        /* 没有墙钟就没法算「什么时候到期」。条件任务不需要时间，可以建。 */
        if (req->type != TASK_TYPE_COND) {
            return ESP_ERR_INVALID_STATE;
        }
        now = 0;
    }

    if (s_count >= TASK_MAX) {
        reclaim();
        if (s_count >= TASK_MAX) {
            return ESP_ERR_NO_MEM; /* 表满且没有可回收的已完成任务 */
        }
    }

    task_t *slot = &s_tasks[s_count];
    fill_task(slot, req, now);
    s_count++;

    task_store_save(slot);
    if (out_id != NULL) {
        *out_id = slot->id;
    }
    return ESP_OK;
}

esp_err_t task_delete(uint32_t id)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id != id) {
            continue;
        }
        memmove(&s_tasks[i], &s_tasks[i + 1],
                (size_t)(s_count - i - 1) * sizeof(task_t));
        s_count--;
        task_store_remove(id);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t task_set_paused(uint32_t id, bool paused)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id != id) {
            continue;
        }
        /* 流程任务跑到一半不能暂停 —— 它正站在某一步的中间 */
        if (s_tasks[i].state == TASK_ST_RUNNING) {
            return ESP_ERR_INVALID_STATE;
        }
        s_tasks[i].state = paused ? TASK_ST_PAUSED : TASK_ST_PENDING;
        task_commit(id);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

void task_commit(uint32_t id)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            task_store_save(&s_tasks[i]);
            return;
        }
    }
}

task_t *task_table(int *max)
{
    if (max != NULL) {
        *max = TASK_MAX;
    }
    return s_tasks;
}

void task_loaded(int count)
{
    if (count < 0) {
        count = 0;
    }
    if (count > TASK_MAX) {
        count = TASK_MAX;
    }
    s_count = count;
    uint32_t max_id = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id > max_id) {
            max_id = s_tasks[i].id;
        }
    }
    if (max_id >= s_next_id) {
        s_next_id = max_id + 1;
    }
}

/* ---------------------------------------------------------------- 名字 */

const char *task_type_name(uint8_t type)
{
    switch ((task_type_t)type) {
    case TASK_TYPE_TIMER:
        return "定时";
    case TASK_TYPE_COND:
        return "条件";
    case TASK_TYPE_FLOW:
        return "流程";
    default:
        return "未知";
    }
}

const char *task_state_name(uint8_t state)
{
    switch ((task_state_t)state) {
    case TASK_ST_PENDING:
        return "待执行";
    case TASK_ST_RUNNING:
        return "运行中";
    case TASK_ST_DONE:
        return "已完成";
    case TASK_ST_FAILED:
        return "失败";
    case TASK_ST_PAUSED:
        return "已暂停";
    default:
        return "未知";
    }
}

const char *task_act_name(uint8_t act)
{
    switch ((task_act_t)act) {
    case TASK_ACT_RELAY:
        return "开关继电器";
    case TASK_ACT_BACKLIGHT:
        return "调背光";
    case TASK_ACT_REMIND:
        return "提醒";
    default:
        return "未知";
    }
}

const char *task_act_kind(uint8_t act)
{
    switch ((task_act_t)act) {
    case TASK_ACT_RELAY:
        return "relay";
    case TASK_ACT_BACKLIGHT:
        return "backlight";
    case TASK_ACT_REMIND:
        return "remind";
    default:
        return "unknown";
    }
}

/* ---------------------------------------------------------------- 注入 */

void task_set_now_cb(task_now_cb_t cb)
{
    s_now_cb = cb;
}

void task_set_notify_cb(task_notify_cb_t cb, void *ctx)
{
    s_notify_cb = cb;
    s_notify_ctx = ctx;
}

void task_notify(const char *text)
{
    if (s_notify_cb != NULL && text != NULL && text[0] != '\0') {
        s_notify_cb(text, s_notify_ctx);
    }
}
