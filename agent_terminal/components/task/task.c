/**
 * @file task.c
 * @brief 任务表、请求判定、增删改查。纯逻辑，不碰硬件也不碰 FreeRTOS，
 *        可以在主机上做单元测试（见 test/）。
 */
#include "taskmgr.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "arb.h"
#include "esp_log.h"
#include "task_internal.h"

static const char *TAG = "task";

/* ---------------------------------------------------------------- 状态 */

/** 任务表。静态数组 —— 大小是算过的：32 条 × 约 230 字节 ≈ 7.3KB。 */
static task_t s_tasks[TASK_MAX];

/** 表里的条数。 */
static int s_count;

/** 下一个任务编号。单调递增，不复用（复用会让「任务 id」在日志里对不上）。 */
static uint32_t s_next_id = 1;

/**
 * 下一个需求组号。单调递增，不复用。
 *
 * 组号 = 一个用户需求。需求里说了几个分支（「低于 25 度开、高于则关」），
 * 底层建几条任务共用一个组号，任务栏按组显示成一条。
 */
static uint32_t s_next_group = 1;

/**
 * @brief 下一个位置号。单调递增，**越大越靠前**。
 *
 * 位置号是需求在任务栏里的「座次」，跟队列下标不是一回事：
 * 下标会随增删漂移，位置号不会 —— 它跟着需求走，改任务时继承过去，
 * 所以「改了第 2 条，它还是第 2 条」。
 *
 * 老记录没有位置号（读出来是 0），所以这里从 1 开始往后排，
 * 老的全在 0，新的一律排在它们前面。
 */
static uint32_t s_next_pos = 1;

/**
 * 任务栏队列 —— 最多 TASK_GROUP_MAX 张卡片。
 *
 * **队列就是任务栏本身**：新需求从队尾进来，删掉中间一张后面的往前挪，
 * 满了就拒绝新建。卡片只存「结构」（挂哪几条规则、标题、来源、位置号），
 * 类型和状态现算（规则暂停了，卡片就显示暂停）。
 */
static task_card_t s_queue[TASK_GROUP_MAX];

/** 队列里现在有几张卡片。 */
static int s_queue_count;

/** 墙钟时间源。没注册就等于「设备还不知道现在几点」。 */
static task_now_cb_t s_now_cb;

/** 执行完毕的通知出口。 */
static task_notify_cb_t s_notify_cb;
static void *s_notify_ctx;

/**
 * @brief 待落盘的任务：改过的要存，删掉的要删。
 *
 * NVS 写一次要几毫秒到几十毫秒（可能要擦页），**不能拿着任务表的锁写** ——
 * 那会让网页和会话线程一起卡住。所以改动的任务编号先记在这儿，
 * 出了锁再统一写（task_flush_pending）。
 *
 * 清单本身由任务表的锁保护：记的时候一定持着锁。
 */
static uint32_t s_pend_save[TASK_MAX];
static int s_pend_save_count;
static uint32_t s_pend_remove[TASK_MAX];
static int s_pend_remove_count;

/**
 * @brief 往待落盘清单里加一条（同一个 id 只留一份）。
 *
 * 去重是有必要的：调度线程一轮里可能对同一条任务标记好几次
 * （改了状态、又标记删除），不去重就会重复写 NVS —— 一次 nvs_commit
 * 可能是几毫秒到几十毫秒，重复写既慢又磨 flash。
 */
static bool pend_add(uint32_t *list, int *count, int max, uint32_t id)
{
    for (int i = 0; i < *count; i++) {
        if (list[i] == id) {
            return true; /* 已经有了 */
        }
    }
    if (*count >= max) {
        return false;
    }
    list[(*count)++] = id;
    return true;
}

/** 记一条「这条任务改了，要落盘」（调用方持有锁）。 */
void task_mark_save(uint32_t id)
{
    if (!pend_add(s_pend_save, &s_pend_save_count,
                  (int)(sizeof(s_pend_save) / sizeof(s_pend_save[0])), id)) {
        /* 清单满了 —— 这条改动就丢在内存里了，重启后没了。
           绝不能一声不响：用户改了任务发现重启后又变回去，会以为设备有鬼。 */
        ESP_LOGE(TAG, "待落盘清单满了，任务 %u 的改动这次没写进 NVS", (unsigned)id);
    }
}

/** 记一条「这条任务没了，NVS 里也要删」（调用方持有锁）。 */
void task_mark_remove(uint32_t id)
{
    if (!pend_add(s_pend_remove, &s_pend_remove_count,
                  (int)(sizeof(s_pend_remove) / sizeof(s_pend_remove[0])), id)) {
        ESP_LOGE(TAG, "待落盘清单满了，任务 %u 的删除没写进 NVS", (unsigned)id);
    }
}

/**
 * @brief 把攒着的改动写进 NVS。
 *
 * **必须在没拿任务表锁的时候调** —— NVS 写要几毫秒到几十毫秒。
 */
void task_flush_pending(void)
{
    uint32_t saves[TASK_MAX];
    uint32_t removes[TASK_MAX];
    int ns;
    int nr;

    task_lock();
    ns = s_pend_save_count;
    nr = s_pend_remove_count;
    memcpy(saves, s_pend_save, (size_t)ns * sizeof(uint32_t));
    memcpy(removes, s_pend_remove, (size_t)nr * sizeof(uint32_t));
    s_pend_save_count = 0;
    s_pend_remove_count = 0;
    task_unlock();

    /* 先存后删：一条任务这一轮既被改又被删，存完再删才是最终状态 */
    for (int i = 0; i < ns; i++) {
        task_t snap;
        if (task_snapshot(saves[i], &snap)) {
            task_store_save(&snap);
        }
    }
    for (int i = 0; i < nr; i++) {
        task_store_remove(removes[i]);
    }
}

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

/* ---------------------------------------------------------------- 队列 */

/**
 * @brief 队列里找组号，返回它的位置；找不到返回 -1。
 */
static int queue_find(uint32_t group_id)
{
    for (int i = 0; i < s_queue_count; i++) {
        if (s_queue[i].group_id == group_id) {
            return i;
        }
    }
    return -1;
}

/**
 * @brief 把队列里第 index 张卡片抽掉，后面的往前挪一格。
 *
 * 往前挪 = 任务栏的编号重排（删掉第 2 条，第 3 条就变成第 2 条）。
 */
static void queue_remove_at(int index)
{
    if (index < 0 || index >= s_queue_count) {
        return;
    }
    memmove(&s_queue[index], &s_queue[index + 1],
            (size_t)(s_queue_count - index - 1) * sizeof(task_card_t));
    s_queue_count--;
    memset(&s_queue[s_queue_count], 0, sizeof(task_card_t));
}

/**
 * @brief 把一张卡片插到队列里的第 index 个位置，后面的整体往后挪一格。
 *
 * 新建任务走 push（插队头）；**替换**任务走这里 ——
 * 把重建出来的新卡片插回旧卡片原来的位置，位置就一点没变。
 */
static void queue_insert_at(int index, const task_card_t *card)
{
    if (index < 0) {
        index = 0;
    }
    if (index > s_queue_count) {
        index = s_queue_count;
    }
    memmove(&s_queue[index + 1], &s_queue[index],
            (size_t)(s_queue_count - index) * sizeof(task_card_t));
    s_queue[index] = *card;
    s_queue_count++;
}

/**
 * @brief 某个组底下现在还有几条规则（规则表里数）。
 *
 * 卡片和规则是两张表：卡片记「这个需求挂哪几条规则」，规则表记规则本身。
 * 规则被单独删掉时（一次性任务做完），靠这个判断卡片是不是空了。
 */
static int group_rule_count(uint32_t gid)
{
    int n = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].group_id == gid) {
            n++;
        }
    }
    return n;
}

/* ---------------------------------------------------------------- 队列接口 */

int task_queue_count(void)
{
    return s_queue_count;
}

esp_err_t task_queue_at(int index, task_card_t *out)
{
    if (out == NULL || index < 0 || index >= s_queue_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_queue[index];
    return ESP_OK;
}

esp_err_t task_queue_push(const task_card_t *card)
{
    if (card == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue_count >= TASK_GROUP_MAX) {
        return ESP_ERR_NO_MEM; /* 队列满了 —— 拒绝新建，不挤掉老的 */
    }
    /* **新任务排在最前面**（第 1 号）—— 像聊天里新消息置顶。
       队列里已有的卡片整体往后挪一格。 */
    memmove(&s_queue[1], &s_queue[0], (size_t)s_queue_count * sizeof(task_card_t));
    s_queue[0] = *card;
    s_queue_count++;
    return ESP_OK;
}

esp_err_t task_queue_remove(int index)
{
    if (index < 0 || index >= s_queue_count) {
        return ESP_ERR_INVALID_ARG;
    }
    queue_remove_at(index);
    return ESP_OK;
}

uint32_t task_queue_group_id(int index)
{
    if (index < 0 || index >= s_queue_count) {
        return 0;
    }
    return s_queue[index].group_id;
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

/* 调度器也要算「明天几点」—— 流程每天重跑时用 */
int64_t task_next_daily(int64_t now, int hour, int min)
{
    return next_daily(now, hour, min);
}

/**
 * @brief 「只此一次」的时刻：今天几点几分 / 明天几点几分 / 后天几点几分。
 *
 * ⚠️ **「今晚9点」和「明晚9点」时刻一样、日子不同** —— 只看几点分不出来。
 * `day_offset` 就是模型说明「是哪一天」用的：
 *   - 0 → **下一个**该时刻（今天还没到就是今天，已经过了就是明天）；
 *   - 1 → 明天该时刻（不管今天过没过）；
 *   - N → 今天+N 天该时刻。
 *
 * 少了 day_offset 会怎样：晚上8点建「明天9点」，「下一个9点」= 今天9点 ——
 * 任务当天晚上就执行了（2026-12-03 实测踩过）。
 */
static int64_t once_at(int64_t now, int hour, int min, int32_t day_offset)
{
    int64_t local = now + TASK_TZ_OFFSET_SEC;
    int64_t day_start = (local / 86400) * 86400;
    int64_t target = day_start + (int64_t)hour * 3600 + (int64_t)min * 60;
    if (day_offset > 0) {
        target += (int64_t)day_offset * 86400;
    } else if (target <= local) {
        target += 86400; /* 今天这个点已经过了，等明天 */
    }
    return target - TASK_TZ_OFFSET_SEC;
}

/* ---------------------------------------------------------------- 判定 */

/**
 * @brief 判定一个动作合不合法。
 *
 * 继电器通道：0（全部）是合法的 —— 用户说「把继电器关了」没指明哪一路，
 * 默认两路都动。1/2 是单路。其它值一律拒绝，不钳制 —— 钳到 1 等于
 * 「模型想说 3 号，结果开了 1 号」。亮度越界钳制（亮度超范围没有安全含义）。
 */
static bool check_action(task_action_t *a, char *reason, size_t len)
{
    switch ((task_act_t)a->act) {
    case TASK_ACT_RELAY:
        if (a->relay_ch < RELAY_CH_ALL || a->relay_ch > 2) {
            say(reason, len, "继电器通道只能是 0（全部）、1 或 2");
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
        /* 改任务时用户没提时间 → keep_due_at 带上原来的到期时刻 */
        bool has_keep = req->keep_due_at > 0;
        if (has_delay && has_daily) {
            say(reason, reason_len, "「多久以后」和「每天几点」只能给一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (has_keep && (has_delay || has_daily)) {
            say(reason, reason_len, "沿用原来的时间和给个新的时间只能选一个");
            return ESP_ERR_INVALID_ARG;
        }
        /* 推迟几天：「只此一次」的任务才用得上（明天/后天）。
           其它情况带着它就当没看见 —— 别为个没用的参数把用户的请求毙了。 */
        if (req->day_offset < 0 || req->day_offset > 365) {
            say(reason, reason_len, "推迟的天数最多 365 天");
            return ESP_ERR_INVALID_ARG;
        }
        if (!has_delay && !has_daily && !has_keep) {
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
            req->daily_hour >= 0 || req->keep_due_at > 0) {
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
        bool has_delay = req->delay_minutes > 0;
        bool has_daily = req->daily_hour >= 0 && req->daily_min >= 0;
        bool has_keep = req->keep_due_at > 0;
        if (has_delay && has_daily) {
            say(reason, reason_len, "「多久以后」和「每天几点」只能给一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (has_keep && (has_delay || has_daily)) {
            say(reason, reason_len, "沿用原来的时间和给个新的时间只能选一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (req->delay_minutes > 43200) {
            say(reason, reason_len, "延迟最多 30 天（43200 分钟）");
            return ESP_ERR_INVALID_ARG;
        }
        for (int i = 0; i < req->step_count; i++) {
            if (!check_action(&req->steps[i].act, reason, reason_len)) {
                return ESP_ERR_INVALID_ARG;
            }
            if (req->steps[i].wait_sec < 0 || req->steps[i].wait_sec > TASK_STEP_WAIT_MAX) {
                say(reason, reason_len, "第 %d 步的等待时间不合法（0~%d 秒）", i + 1,
                    TASK_STEP_WAIT_MAX);
                return ESP_ERR_INVALID_ARG;
            }
            if (req->steps[i].has_cond &&
                (req->steps[i].cond_temp < -40.0f || req->steps[i].cond_temp > 100.0f)) {
                say(reason, reason_len, "第 %d 步的温度阈值不合法", i + 1);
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
    task_lock();
    int n = s_count;
    task_unlock();
    return n;
}

bool task_has_conflict(void)
{
    task_lock();
    bool conflict = false;
    for (int i = 0; i < s_count && !conflict; i++) {
        /* 已暂停的任务不算 —— 用户都手动让它让位了，眼睛不用再红 */
        if (s_tasks[i].state == TASK_ST_PAUSED) {
            continue;
        }
        for (int j = i + 1; j < s_count; j++) {
            if (s_tasks[j].state == TASK_ST_PAUSED) {
                continue;
            }
            if (arb_tasks_oppose(&s_tasks[i], &s_tasks[j])) {
                conflict = true;
                break;
            }
        }
    }
    task_unlock();
    return conflict;
}

/**
 * @brief 这条需求是不是整条都暂停了（暂停了就别再报它的冲突）。
 *
 * 调用方持有锁。
 */
static bool group_paused(int idx)
{
    for (int i = 0; i < s_queue[idx].task_count; i++) {
        uint32_t rid = s_queue[idx].task_ids[i];
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id == rid) {
                if (s_tasks[j].state != TASK_ST_PAUSED) {
                    return false;
                }
                break;
            }
        }
    }
    return true;
}

/**
 * @brief 两条需求之间有没有互相打架的任务。
 *
 * 组里只要有一条规则跟对方打架，这两条需求就算冲突。
 * 调用方持有锁。
 */
static bool groups_oppose(int ia, int ib, uint8_t *out_res)
{
    for (int i = 0; i < s_queue[ia].task_count; i++) {
        uint32_t ra = s_queue[ia].task_ids[i];
        for (int j = 0; j < s_queue[ib].task_count; j++) {
            uint32_t rb = s_queue[ib].task_ids[j];
            for (int x = 0; x < s_count; x++) {
                if (s_tasks[x].id != ra) {
                    continue;
                }
                for (int y = 0; y < s_count; y++) {
                    if (s_tasks[y].id != rb) {
                        continue;
                    }
                    if (arb_tasks_oppose_res(&s_tasks[x], &s_tasks[y], out_res)) {
                        return true;
                    }
                    break;
                }
                break;
            }
        }
    }
    return false;
}

int task_conflict_pairs(int *out_a, int *out_b, int max_pairs)
{
    if (out_a == NULL || out_b == NULL || max_pairs <= 0) {
        return 0;
    }
    int n = 0;

    task_lock();
    /* 需求为单位：同一条需求底下的几条规则是「一个需求」，不跟自己对打。
       所以按需求组两两比 —— 组里只要有一条规则跟对方打架，这组就算有冲突。 */
    for (int i = 0; i < s_queue_count && n < max_pairs; i++) {
        for (int j = i + 1; j < s_queue_count && n < max_pairs; j++) {
            if (group_paused(i) || group_paused(j)) {
                continue; /* 已暂停的不算（用户手动让位了） */
            }
            if (groups_oppose(i, j, NULL)) {
                out_a[n] = i + 1; /* 任务栏序号（1 起，给人看的） */
                out_b[n] = j + 1;
                n++;
            }
        }
    }
    task_unlock();
    return n;
}

int task_conflict_report(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    int n = 0;
    size_t o = 0;

    task_lock();
    for (int i = 0; i < s_queue_count; i++) {
        for (int j = i + 1; j < s_queue_count; j++) {
            if (group_paused(i) || group_paused(j)) {
                continue; /* 已暂停的不算（用户手动让位了） */
            }
            uint8_t res = 0;
            if (!groups_oppose(i, j, &res)) {
                continue;
            }
            int w = snprintf(out + o, len - o,
                             "注意：「%s」和「%s」都要动%s，冲突了。\n",
                             s_queue[i].title, s_queue[j].title, arb_res_name(res));
            if (w < 0 || o + (size_t)w + 1 >= len) {
                break; /* 写满了 */
            }
            o += (size_t)w;
            n++;
        }
    }
    task_unlock();

    if (n > 0) {
        snprintf(out + o, len - o, "删掉或暂停其中一个就行。");
    }
    return n;
}

esp_err_t task_get_at(int index, task_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    task_lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (index >= 0 && index < s_count) {
        *out = s_tasks[index];
        err = ESP_OK;
    }
    task_unlock();
    return err;
}

esp_err_t task_get(uint32_t id, task_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    task_lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            *out = s_tasks[i];
            err = ESP_OK;
            break;
        }
    }
    task_unlock();
    return err;
}

int task_list(task_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    task_lock();
    int n = (s_count < max) ? s_count : max;
    memcpy(out, s_tasks, (size_t)n * sizeof(task_t));
    task_unlock();
    return n;
}

/** 一个动作的文字描述。 */
static void describe_action(const task_action_t *a, char *buf, size_t len)
{
    switch ((task_act_t)a->act) {
    case TASK_ACT_RELAY:
        if (a->relay_ch == RELAY_CH_ALL) {
            snprintf(buf, len, "%s所有继电器", a->relay_on ? "打开" : "关闭");
        } else {
            snprintf(buf, len, "%s继电器 %d", a->relay_on ? "打开" : "关闭",
                     (int)a->relay_ch);
        }
        break;
    case TASK_ACT_BACKLIGHT:
        snprintf(buf, len, "背光调到 %d%%", (int)a->duty);
        break;
    case TASK_ACT_REMIND:
        snprintf(buf, len, "提醒你");
        break;
    default:
        snprintf(buf, len, "未知动作");
        break;
    }
}

/**
 * @brief 流程任务的一句话摘要。
 *
 * 「共3步：继电器1通电 → 继电器1断开（先等300秒） → 温度高于30℃时继电器2通电」
 *
 * 流程的动作都在 steps 里，顶层 action 是空的 —— 不走 describe_action 那条路。
 */
static void describe_flow(const task_t *t, char *buf, size_t len)
{
    size_t o = 0;
    int n = snprintf(buf, len, "共%d步：", t->step_count);
    if (n < 0) {
        return;
    }
    o = (size_t)n;

    for (int i = 0; i < t->step_count && o < len; i++) {
        const task_step_t *s = &t->steps[i];
        char act[40];
        char cond[40] = "";
        char wait[40] = "";

        describe_action(&s->act, act, sizeof(act));
        if (s->has_cond) {
            snprintf(cond, sizeof(cond), "%s%.0f℃时", s->cond_above ? "高于" : "低于",
                     (double)s->cond_temp);
        }
        if (s->wait_sec > 0) {
            /* 秒换算成分钟更好读（300 秒 → 5 分钟） */
            int m = s->wait_sec / 60;
            int sec = s->wait_sec % 60;
            if (m > 0 && sec == 0) {
                snprintf(wait, sizeof(wait), "（先等 %d 分钟）", m);
            } else if (m > 0) {
                snprintf(wait, sizeof(wait), "（先等 %d 分 %d 秒）", m, sec);
            } else {
                snprintf(wait, sizeof(wait), "（先等 %d 秒）", sec);
            }
        }
        n = snprintf(buf + o, len - o, "%s%s%s%s", (i > 0) ? " → " : "", cond, act, wait);
        if (n < 0 || o + (size_t)n >= len) {
            break;
        }
        o += (size_t)n;
    }
}

/** 「什么时候做」的文字描述。 */
static void describe_when(const task_t *t, char *buf, size_t len)
{
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        if (t->period_sec >= 86400) {
            snprintf(buf, len, "每天");
        } else if (t->period_sec > 0) {
            snprintf(buf, len, "每 %d 分钟", (int)(t->period_sec / 60));
        } else {
            snprintf(buf, len, "只做一次");
        }
        break;
    case TASK_TYPE_COND:
        /* %g：24.0 显示成 24，24.5 显示成 24.5 —— 不带多余的小数位 */
        if (t->cond_hold_sec > 0) {
            snprintf(buf, len, "温度%s %g℃ 持续 %d 分钟时", t->cond_above ? "高于" : "低于",
                     (double)t->cond_temp, (int)(t->cond_hold_sec / 60));
        } else {
            snprintf(buf, len, "温度%s %g℃ 时", t->cond_above ? "高于" : "低于",
                     (double)t->cond_temp);
        }
        break;
    case TASK_TYPE_FLOW:
        snprintf(buf, len, "共%d步", (int)t->step_count);
        break;
    default:
        buf[0] = '\0';
        break;
    }
}

void task_describe_one(const task_t *t, char *out, size_t len)
{
    if (out == NULL || len == 0 || t == NULL) {
        return;
    }
    if (t->type == TASK_TYPE_FLOW) {
        describe_flow(t, out, len);
        return;
    }
    char act[40];
    char when[48];
    describe_action(&t->action, act, sizeof(act));
    describe_when(t, when, sizeof(when));
    snprintf(out, len, "%s → %s", when, act);
}

void task_describe_action(const task_t *t, char *out, size_t len)
{
    if (out == NULL || len == 0 || t == NULL) {
        return;
    }
    if (t->type == TASK_TYPE_FLOW) {
        describe_flow(t, out, len);
        return;
    }
    describe_action(&t->action, out, len);
}

void task_describe_when(const task_t *t, char *out, size_t len)
{
    if (out == NULL || len == 0 || t == NULL) {
        return;
    }
    describe_when(t, out, len);
}

/* ---------------------------------------------------------------- 叶子 */

/**
 * @brief 把一个动作填成叶子。
 *
 * @param t0/t1  定时叶子的生效时段；条件叶子传 0
 * @param timed  1 = 定时叶子，0 = 条件叶子
 */
static void leaf_fill(task_leaf_t *l, const task_action_t *a, int64_t t0, int64_t t1,
                      uint8_t timed, uint8_t has_cond, uint8_t cond_above,
                      float cond_temp, uint8_t step_index)
{
    memset(l, 0, sizeof(*l));
    l->timed = timed;
    l->has_cond = has_cond;
    l->cond_above = cond_above;
    l->cond_temp = cond_temp;
    l->step_index = step_index;
    l->t0 = t0;
    l->t1 = t1;

    switch (a->act) {
    case TASK_ACT_RELAY:
        l->value = a->relay_on ? 1 : 0;
        if (a->relay_ch == RELAY_CH_ALL) {
            l->res = ARB_RES_RELAY_1;
        } else {
            l->res = (a->relay_ch == 1) ? ARB_RES_RELAY_1 : ARB_RES_RELAY_2;
        }
        break;
    case TASK_ACT_BACKLIGHT:
        l->res = ARB_RES_BACKLIGHT;
        l->value = (a->duty < 0) ? 0 : ((a->duty > 100) ? 100 : (uint8_t)a->duty);
        break;
    default:
        break;
    }
}

/**
 * @brief 流程任务的触发时刻。
 *
 * 流程的时间线是累加的：步骤 k 的执行时刻 = 触发时刻 + Σ(wait_sec[0..k])。
 *
 * 还没跑的时候 `due_at` 就是触发时刻；正在跑的时候 `due_at` 是**下一步**的
 * 执行时刻，要倒推回触发时刻。
 */
static int64_t flow_trigger_at(const task_t *t)
{
    if (t->state == TASK_ST_RUNNING) {
        int64_t trigger = t->due_at;
        int upto = t->cur_step;
        if (upto >= t->step_count) {
            upto = t->step_count - 1;
        }
        for (int i = 0; i <= upto && i < TASK_STEP_MAX; i++) {
            trigger -= t->steps[i].wait_sec;
        }
        return trigger;
    }
    return t->due_at; /* PENDING：due_at 就是触发时刻 */
}

/**
 * @brief 把一个动作展开成叶子（一个硬件一片）。
 *
 * @param a          动作
 * @param t0/t1      定时叶子的生效时段
 * @param timed      1 = 定时叶子，0 = 条件叶子
 * @param has_cond   这一步带条件吗
 * @param cond_above 1 = 高于阈值
 * @param cond_temp  条件阈值
 * @param step_index 流程第几步
 * @param out        输出数组
 * @param max        还能装几片
 * @return 写进去几片
 */
static int leaf_expand_action(const task_action_t *a, int64_t t0, int64_t t1, uint8_t timed,
                              uint8_t has_cond, uint8_t cond_above, float cond_temp,
                              uint8_t step_index, task_leaf_t *out, int max)
{
    if (a->act == TASK_ACT_RELAY) {
        if (a->relay_ch == RELAY_CH_ALL) {
            if (max > 0) {
                leaf_fill(&out[0], a, t0, t1, timed, has_cond, cond_above, cond_temp, step_index);
                out[0].res = ARB_RES_RELAY_1;
            }
            if (max > 1) {
                leaf_fill(&out[1], a, t0, t1, timed, has_cond, cond_above, cond_temp, step_index);
                out[1].res = ARB_RES_RELAY_2;
            }
            return (max > 1) ? 2 : 1;
        }
        if (max > 0) {
            leaf_fill(&out[0], a, t0, t1, timed, has_cond, cond_above, cond_temp, step_index);
        }
        return 1;
    }
    if (a->act == TASK_ACT_BACKLIGHT) {
        if (max > 0) {
            leaf_fill(&out[0], a, t0, t1, timed, has_cond, cond_above, cond_temp, step_index);
        }
        return 1;
    }
    return 0; /* 提醒：不碰硬件，没有叶子 */
}

int task_leaves(const task_t *t, task_leaf_t *out, int max)
{
    if (t == NULL || out == NULL || max <= 0) {
        return 0;
    }
    int n = 0;

    if (t->type != TASK_TYPE_FLOW) {
        if (t->type == TASK_TYPE_COND) {
            /* 条件任务：条件成立期间一直生效，没有确切的起止时刻 */
            n = leaf_expand_action(&t->action, 0, 0, 0, 1, t->cond_above, t->cond_temp, 0,
                                   out, max);
        } else {
            /* 定时任务：到点写入一次，那一秒的窗口 */
            n = leaf_expand_action(&t->action, t->due_at, t->due_at + 1, 1, 0, 0, 0.0f, 0,
                                   out, max);
        }
        return n;
    }

    /* 流程任务：每步一片。步不带条件 = 定时叶子，带条件 = 条件叶子。 */
    int64_t trigger = flow_trigger_at(t);
    int64_t acc = trigger;
    for (int i = 0; i < t->step_count && i < TASK_STEP_MAX && n < max; i++) {
        const task_step_t *s = &t->steps[i];
        acc += s->wait_sec; /* 这一步的执行时刻 */

        if (s->has_cond) {
            n += leaf_expand_action(&s->act, 0, 0, 0, 1, s->cond_above, s->cond_temp,
                                    (uint8_t)i, out + n, max - n);
        } else {
            n += leaf_expand_action(&s->act, acc, acc + 1, 1, 0, 0, 0.0f, (uint8_t)i, out + n,
                                    max - n);
        }
    }
    return n;
}

bool task_is_once(const task_t *t)
{
    if (t == NULL) {
        return false;
    }
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        /* 有重复间隔（或每天几点）的定时是循环的，其余是只做一次 */
        return t->period_sec <= 0;
    case TASK_TYPE_FLOW:
        return true; /* 一串动作走完就完了 */
    case TASK_TYPE_COND:
        return false; /* 一直盯着条件，等下一次触发 */
    default:
        return false;
    }
}

/* ---------------------------------------------------------------- 人话版 */

/**
 * @brief 「什么时候做」—— 给人看的说法。
 *
 * 跟 `describe_when()` 的区别：一次性定时任务说「30分钟后」而不是
 * 干巴巴的「只做一次」 —— 用户看到的是「还有多久」。
 */
static void describe_when_user(const task_t *t, char *buf, size_t len)
{
    if (t->type == TASK_TYPE_TIMER && t->period_sec <= 0) {
        int64_t now = task_now();
        if (now >= 0 && t->due_at > now) {
            int64_t mins = (t->due_at - now + 59) / 60;
            if (mins < 1) {
                mins = 1;
            }
            snprintf(buf, len, "%d分钟后", (int)mins);
            return;
        }
    }
    describe_when(t, buf, len);
}

/**
 * @brief 流程的每一步，一行一步（给人看的）。
 *
 * `describe_flow()` 把所有步骤串成一行（「继电器1通电 → 继电器1断开 → …」），
 * 用户扫一眼看不出第几步做什么。这里一行一步，网页上渲染出来就是编号列表。
 */
static void describe_flow_steps(const task_t *t, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return;
    }
    out[0] = '\0';
    size_t o = 0;

    for (int i = 0; i < t->step_count && o < len; i++) {
        const task_step_t *s = &t->steps[i];
        char act[40];
        char cond[48] = "";
        char wait[40] = "";

        describe_action(&s->act, act, sizeof(act));
        if (s->has_cond) {
            snprintf(cond, sizeof(cond), "温度%s%.0f℃时，",
                     s->cond_above ? "高于" : "低于", (double)s->cond_temp);
        }
        if (s->wait_sec > 0) {
            /* 秒换成分钟更好读（300 秒 → 5 分钟） */
            int m = s->wait_sec / 60;
            int sec = s->wait_sec % 60;
            if (m > 0 && sec == 0) {
                snprintf(wait, sizeof(wait), "（先等 %d 分钟）", m);
            } else if (m > 0) {
                snprintf(wait, sizeof(wait), "（先等 %d 分 %d 秒）", m, sec);
            } else {
                snprintf(wait, sizeof(wait), "（先等 %d 秒）", sec);
            }
        }

        /* 缩进 3 空格：markdown 里这是上面那个列表项的续行，
           渲染出来不会变成另一个列表 */
        int n = snprintf(out + o, len - o, "   %d. %s%s%s", i + 1, cond, act, wait);
        if (n < 0 || o + (size_t)n + 2 > len) {
            break;
        }
        o += (size_t)n;
        out[o++] = '\n';
        out[o] = '\0';
    }
}

/**
 * @brief 一条需求说成人话（给人看的）。
 *
 * 格式（网页和会话里直接能用，markdown 列表渲染得整整齐齐）：
 * ```
 * 「今晚11点关闭继电器」（定时 · 待执行）
 *    每天一次 → 到点把两路继电器全部断开
 * ```
 * 流程任务会列出每一步。
 *
 * @param index 需求在队列里的位置（0 起）
 * @param out   输出
 * @param len   缓冲长度
 */
/**
 * @brief 一张卡片的各个部分 —— 拼给人看的文字时用。
 *
 * 拆成部件而不是拼成一整串再拆回来：
 * 「」这种引号是**多字节**的，`strchr` 按单字节找不到，拆回来必然乱码。
 */
typedef struct {
    char title[TASK_TITLE_MAX];  /**< 需求名 */
    char types[32];              /**< 类型（组里混着几种就都写：「定时+条件」） */
    const char *state;           /**< 状态（现算，规则暂停了就是「已暂停」） */
    char body[320];              /**< 下面做什么（每条规则一行 / 流程一步步） */
    char line[320];              /**< 紧凑单行：「什么时候 · 做什么」 */
    bool is_flow;                /**< 是不是流程任务（流程要一步一步列） */
} card_parts_t;

/**
 * @brief 把一张卡片拆成部件。
 */
static void card_parts(int index, card_parts_t *out)
{
    memset(out, 0, sizeof(*out));
    if (index < 0 || index >= s_queue_count) {
        return;
    }
    const task_card_t *card = &s_queue[index];

    /* 类型和状态现算 —— 卡片里不存，免得两处对不上 */
    uint8_t type_mask = 0;
    uint8_t state_mask = 0;
    for (int i = 0; i < card->task_count; i++) {
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id != card->task_ids[i]) {
                continue;
            }
            type_mask |= (uint8_t)(1u << s_tasks[j].type);
            state_mask |= (uint8_t)(1u << s_tasks[j].state);
            break;
        }
    }
    for (int ty = 0; ty < TASK_TYPE_COUNT; ty++) {
        if (!(type_mask & (1u << ty))) {
            continue;
        }
        if (out->types[0] != '\0') {
            strncat(out->types, "+", sizeof(out->types) - strlen(out->types) - 1);
        }
        strncat(out->types, task_type_name((uint8_t)ty),
                sizeof(out->types) - strlen(out->types) - 1);
    }
    out->state = "待执行";
    if (state_mask & (1u << TASK_ST_RUNNING)) {
        out->state = "运行中";
    } else if ((state_mask & (1u << TASK_ST_PENDING)) == 0) {
        out->state = (state_mask & (1u << TASK_ST_PAUSED)) ? "已暂停" : "已完成";
    }

    copy_text(out->title, sizeof(out->title), card->title);

    /* 下面做什么：每条规则一行；流程任务按步骤一行一行 */
    size_t o = 0;
    /* 紧凑单行：所有规则用「 · 」串起来 */
    size_t lo = 0;
    for (int i = 0; i < card->task_count && o < sizeof(out->body); i++) {
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id != card->task_ids[i]) {
                continue;
            }
            const task_t *t = &s_tasks[j];
            int n;
            if (t->type == TASK_TYPE_FLOW) {
                out->is_flow = true;
                char steps[256];
                describe_flow_steps(t, steps, sizeof(steps));
                n = snprintf(out->body + o, sizeof(out->body) - o, "共 %d 步：\n%s",
                             (int)t->step_count, steps);
                /* 单行版：步骤用 → 串起来（describe_flow 已经带了「共N步：」） */
                char flat[256];
                describe_flow(t, flat, sizeof(flat));
                n = snprintf(out->line + lo, sizeof(out->line) - lo, "%s", flat);
            } else {
                char act[40];
                char when[48];
                describe_action(&t->action, act, sizeof(act));
                describe_when_user(t, when, sizeof(when));
                n = snprintf(out->body + o, sizeof(out->body) - o, "   %s → %s", when, act);
                /* 单行版拼成一句人话：「1分钟后关闭所有继电器」。
                   同一张卡片有多条规则时用「；」隔开 —— 不隔开会粘成一团。 */
                n = snprintf(out->line + lo, sizeof(out->line) - lo, "%s%s%s",
                             lo > 0 ? "；" : "", when, act);
            }
            if (n < 0 || o + (size_t)n + 2 > sizeof(out->body)) {
                return;
            }
            o += (size_t)n;
            if (lo + (size_t)n + 2 > sizeof(out->line)) {
                break;
            }
            lo += (size_t)n;
            break;
        }
    }
}

/**
 * @brief 一条需求说成人话（给用户看）。
 *
 * ```
 * 「今晚11点关闭继电器」（定时 · 待执行）
 *    每天一次 → 到点把两路继电器全部断开
 * ```
 * 流程任务会一步一步列出来。
 *
 * @param index 需求在队列里的位置（0 起）
 * @param out   输出
 * @param len   缓冲长度
 */
void task_describe_user_one(int index, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return;
    }
    out[0] = '\0';
    task_lock();
    card_parts_t p;
    card_parts(index, &p);
    if (p.title[0] != '\0') {
        if (p.is_flow) {
            /* 流程任务：一步一步列出来 */
            snprintf(out, len, "「%s」（%s · %s）%s", p.title, p.types, p.state, p.body);
        } else {
            snprintf(out, len, "「%s」（%s · %s）· %s", p.title, p.types, p.state, p.line);
        }
    }
    task_unlock();
}

/**
 * @brief 整个任务栏说成人话（给用户看的清单）。
 *
 * ```
 * 1. **今晚11点关闭继电器**（定时 · 待执行）
 *    每天一次 → 到点把两路继电器全部断开
 * 2. **喝水提醒**（定时 · 待执行）
 *    30分钟后 → 只提醒你
 * ```
 *
 * @param out 输出
 * @param len 缓冲长度
 * @return 任务条数
 */
int task_describe_user(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t o = 0;

    task_lock();
    for (int i = 0; i < s_queue_count; i++) {
        card_parts_t p;
        card_parts(i, &p);
        if (p.title[0] == '\0') {
            continue;
        }
        /* 一句人话：序号 + 什么时候做什么
           （状态不是「待执行」时才补在后面 —— 平时不占地方，异常才显眼）
           不带标题：标题是用户随口起的，when+act 才是真正要做的事。 */
        int n;
        if (strcmp(p.state, "待执行") == 0) {
            n = snprintf(out + o, len - o, "%d. %s\n", i + 1, p.line);
        } else {
            n = snprintf(out + o, len - o, "%d. %s（%s）\n", i + 1, p.line, p.state);
        }
        if (n < 0 || o + (size_t)n + 2 > len) {
            break;
        }
        o += (size_t)n;
        out[o] = '\0';
    }
    int count = s_queue_count;
    task_unlock();
    return count;
}


/**
 * @brief 把任务表写成一串文字（给模型看）。
 *
 * **按需求组写**：一个用户需求一行，组里的几条规则跟在后面。
 * 模型看到的是「一个需求有几个分支」，不是「表里有几条独立的任务」——
 * 否则它会以为用户要了五件事。
 *
 * 每行的开头是**位置序号**（任务栏里的第几号），模型 `delete_task` 时用的就是这个号。
 */
int task_describe(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t o = 0;
    task_lock();

    /* 按队列顺序输出 —— 队列第几张卡片就是任务栏的第几号 */
    for (int g = 0; g < s_queue_count; g++) {
        const task_card_t *card = &s_queue[g];

        /* 卡片底下挂的第一条规则拿来做「门面」（类型、状态） */
        const task_t *first = NULL;
        for (int i = 0; i < s_count; i++) {
            if (s_tasks[i].group_id == card->group_id) {
                first = &s_tasks[i];
                break;
            }
        }
        if (first == NULL) {
            continue;
        }

        char line[224];
        /* 编号给的是**位置序号**（1 起）—— 模型和用户看的都是任务栏里的第几张卡 */
        int k = snprintf(line, sizeof(line), "%d. %s｜%s｜%s", g + 1,
                         task_type_name(first->type), card->title,
                         task_state_name(first->state));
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

        /* 卡片底下的每一条规则一行，模型才知道这个需求由什么构成 */
        for (int i = 0; i < s_count; i++) {
            const task_t *t = &s_tasks[i];
            if (t->group_id != card->group_id) {
                continue;
            }
            char one[176]; /* 流程的步骤摘要比较长，别截断了 */
            task_describe_one(t, one, sizeof(one));
            k = snprintf(line, sizeof(line), "  - %s", one);
            if (k < 0 || o + (size_t)k + 2 > len) {
                break;
            }
            memcpy(out + o, line, (size_t)k);
            o += (size_t)k;
            out[o++] = '\n';
            out[o] = '\0';
        }
    }
    int count = s_queue_count;
    task_unlock();
    return count;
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
        task_mark_remove(dead);
        return;
    }
}

/**
 * @brief 腾出一个**需求位**：整条需求都已完成的话，整条删掉。
 *
 * 任务栏满了要挡新需求进来，但已经办完的老需求可以走 —— 用户自己都
 * 看不上它了，留着只是占位置。
 */
static void reclaim_group(void)
{
    /* 找一张「整条需求都办完了」的卡片，把它连规则一起撤掉，腾出队列格子 */
    for (int i = 0; i < s_queue_count; i++) {
        uint32_t gid = s_queue[i].group_id;
        bool all_done = true;
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].group_id == gid && s_tasks[j].state != TASK_ST_DONE) {
                all_done = false;
                break;
            }
        }
        if (!all_done) {
            continue;
        }
        task_delete_group(gid);
        return;
    }
}

/** 请求 → 任务条目。 */
static void fill_task(task_t *t, const task_req_t *req, int64_t now)
{
    memset(t, 0, sizeof(*t));
    t->id = s_next_id++;
    t->group_id = req->group_id;
    t->type = req->type;
    t->state = TASK_ST_PENDING;
    t->created_at = now;
    /* 0xFF = 「不用每天几点」—— 0 是合法的「每天 0 点」，不能拿 0 当默认值 */
    t->daily_hour = 0xFF;
    t->daily_min = 0xFF;
    copy_text(t->title, sizeof(t->title), req->title);
    copy_text(t->source, sizeof(t->source), req->source);

    switch ((task_type_t)req->type) {
    case TASK_TYPE_TIMER:
        t->action = req->act;
        if (req->daily_hour >= 0 && req->daily_min >= 0) {
            /* 「每天几点」：把是几点记下来 ——
               改任务时要靠它反推「原来是每天几点」（否则只剩一个到期时刻） */
            t->daily_hour = (uint8_t)req->daily_hour;
            t->daily_min = (uint8_t)req->daily_min;
            if (req->once) {
                /* 「只此一次」：下一个（或明天的）那个点做一次就完。
                   day_offset 说明是哪一天 —— 少了它「明天9点」会变成「今天9点」。 */
                t->day_offset = (uint8_t)(req->day_offset > 255 ? 255 : req->day_offset);
                t->due_at = once_at(now, req->daily_hour, req->daily_min, req->day_offset);
                t->period_sec = 0; /* 周期 0 = 一次性（task_is_once 看的就是它） */
            } else {
                t->due_at = next_daily(now, req->daily_hour, req->daily_min);
                t->period_sec = 86400;
            }
        } else if (req->keep_due_at > 0) {
            /* 改任务时用户没提时间 —— 原样保留原来的到期时刻，一个字都不动 */
            t->due_at = req->keep_due_at;
            t->period_sec = (req->repeat_minutes > 0) ? req->repeat_minutes * 60 : 0;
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
        if (req->daily_hour >= 0 && req->daily_min >= 0) {
            /* 「每天几点」：整个流程每天重跑一遍 */
            t->daily_hour = (uint8_t)req->daily_hour;
            t->daily_min = (uint8_t)req->daily_min;
            t->due_at = next_daily(now, req->daily_hour, req->daily_min);
            t->period_sec = 86400;
        } else if (req->keep_due_at > 0) {
            /* 改任务时用户没提时间 —— 原样保留原来的到期时刻 */
            t->due_at = req->keep_due_at;
            t->period_sec = 0;
        } else {
            t->due_at = now + (int64_t)req->delay_minutes * 60;
            t->period_sec = 0;
        }
        break;
    default:
        break;
    }
}

/**
 * @brief 建一条规则（**只建规则，不碰卡片**）。
 *
 * 卡片由调用方管 —— 新建任务时卡片插队头，替换任务时卡片插回原来的位置。
 * 拆成两半是因为这两件事要分开控制。
 *
 * 拆开的另一个好处：**能先建新的、成功了再撤旧的**。
 * 替换任务时如果新规则建不出来（表满了之类），旧需求原样留在原位，
 * 用户不会遇到「改个任务把原来那条弄丢了」。
 *
 * @param req      请求（会被就地修正：亮度的钳制结果写回这里）
 * @param group_id 归到哪个需求组
 * @param pos      位置号（同组所有规则共用一个）
 * @param out_id   新规则的编号（可传 NULL）
 */
static esp_err_t add_rule(task_req_t *req, uint32_t group_id, uint32_t pos, uint32_t *out_id)
{
    int64_t now = now_sec();
    if (now < 0) {
        /* 没有墙钟就没法算「什么时候到期」。条件任务不需要时间，可以建。 */
        if (req->type != TASK_TYPE_COND) {
            return ESP_ERR_INVALID_STATE;
        }
        now = 0;
    }

    if (group_rule_count(group_id) >= TASK_RULES_PER_GROUP_MAX) {
        return ESP_ERR_NO_MEM; /* 一条需求最多 3 条规则 */
    }
    if (s_count >= TASK_MAX) {
        reclaim();
        if (s_count >= TASK_MAX) {
            return ESP_ERR_NO_MEM; /* 表满且没有可回收的已完成任务 */
        }
    }

    task_t *slot = &s_tasks[s_count];
    fill_task(slot, req, now);
    slot->group_id = group_id;
    slot->pos = pos;
    s_count++;

    task_mark_save(slot->id);
    if (out_id != NULL) {
        *out_id = slot->id;
    }
    return ESP_OK;
}

/**
 * @brief 按编号找一条任务（**调用方持有锁**）。
 */
static task_t *task_find_locked(uint32_t id)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            return &s_tasks[i];
        }
    }
    return NULL;
}

/** 一次最多处理几条冲突。 */
#define CONFLICT_MAX 3

/** 删掉一条任务（只动内存，NVS 的删除延后到出了锁再做）。定义在下面。 */
static esp_err_t task_delete_locked(uint32_t id);

/**
 * @brief 处理跟新任务冲突的旧任务：一次性任务当场退场，循环任务留着，并拼一句人话。
 *
 * 规矩只有一条（arb_drop_on_conflict，跟运行期输家用的是同一个判据）：
 *   - 输的一方是**一次性任务**（到点只做一次的定时、只走一遍的流程）→ 删。
 *     它没有「下一次」，留着是永远执行不了的僵尸。
 *   - 输的一方是**循环任务**（周期定时、每天定时、条件任务、循环流程）→ 留。
 *     这一轮让给后说的，下一轮照常参与 —— 删了就等于用户改一次主意
 *     就丢掉一条老需求。
 *
 * @param fresh    新任务（刚建好的那条，在表里）
 * @param out_text 输出：给用户看的一句话（没冲突就是空串）
 * @param out_len  缓冲长度
 */
static void resolve_conflicts_locked(const task_t *fresh, char *out_text, size_t out_len)
{
    if (fresh == NULL || out_text == NULL || out_len == 0) {
        return;
    }
    out_text[0] = '\0';

    uint32_t ids[CONFLICT_MAX];
    int n = arb_find_older_conflicts(fresh, s_tasks, s_count, ids, CONFLICT_MAX);
    if (n <= 0) {
        return;
    }

    /* ① 先把要退场那条的信息全记下来 —— 删完就找不到了。
     *    （删一条会让后面的任务整体前移，fresh 这个指针随即失效，
     *      所以后面不能再碰 fresh。） */
    char loser_title[TASK_TITLE_MAX];
    char winner_title[TASK_TITLE_MAX];
    bool drop[CONFLICT_MAX];
    uint8_t res = 0;

    loser_title[0] = '\0';
    copy_text(winner_title, sizeof(winner_title), fresh->title);

    for (int i = 0; i < n; i++) {
        const task_t *t = task_find_locked(ids[i]);
        if (t == NULL) {
            drop[i] = false;
            continue;
        }
        drop[i] = arb_drop_on_conflict(t);
        if (loser_title[0] == '\0') {
            copy_text(loser_title, sizeof(loser_title), t->title);
            for (int r = 0; r < ARB_RES_COUNT; r++) {
                if (arb_task_touches(fresh, (uint8_t)r) &&
                    arb_task_touches(t, (uint8_t)r)) {
                    res = (uint8_t)r;
                    break;
                }
            }
        }
    }

    if (loser_title[0] == '\0') {
        return; /* 找出来的都被并发删掉了 */
    }
    bool first_drop = drop[0];

    /* ② 该退场的退场 */
    int dropped = 0;
    for (int i = 0; i < n; i++) {
        if (drop[i]) {
            task_delete_locked(ids[i]);
            dropped++;
        }
    }

    task_conflict_text(loser_title, winner_title, res, first_drop, out_text, out_len);

    /* 一次撞了好几条 —— 补一句，免得用户以为只处理了一条 */
    if (dropped > 1) {
        size_t len = strlen(out_text);
        if (len + 40 < out_len) {
            snprintf(out_text + len, out_len - len, "（另外 %d 条也一起让位了）",
                     dropped - 1);
        }
    }
}

/**
 * @brief 建任务（**调用方持有锁**）。
 *
 * @param conflict  输出：跟别的任务撞上了就填一句人话（没撞就是空）
 * @param conflict_len conflict 缓冲长度
 */
static esp_err_t task_add_locked(task_req_t *req, uint32_t *out_id,
                                 char *conflict, size_t conflict_len)
{
    /* 组号没给就自己开一个 —— 单独建的一条任务自成一组 */
    if (req->group_id == 0) {
        req->group_id = task_group_alloc();
    }

    /* 这条需求在队列里的位置。没有 = 新需求，要占一个队列格子 */
    int idx = queue_find(req->group_id);
    uint32_t pos;
    if (idx < 0) {
        /* 队列满了先看看有没有办完的老需求能走 */
        if (s_queue_count >= TASK_GROUP_MAX) {
            reclaim_group();
            if (s_queue_count >= TASK_GROUP_MAX) {
                return ESP_ERR_NO_MEM;
            }
        }
        /* 新需求排最前面 —— 位置号取最大的那个 */
        pos = s_next_pos++;
        task_card_t card;
        memset(&card, 0, sizeof(card));
        card.group_id = req->group_id;
        card.pos = pos;
        copy_text(card.title, sizeof(card.title), req->title);
        copy_text(card.source, sizeof(card.source), req->source);
        esp_err_t err = task_queue_push(&card);
        if (err != ESP_OK) {
            return err;
        }
        idx = 0; /* 新任务插在队头 —— 就是它 */
    } else {
        if (s_queue[idx].task_count >= TASK_RULES_PER_GROUP_MAX) {
            return ESP_ERR_NO_MEM; /* 一条需求最多 3 条规则 */
        }
        pos = s_queue[idx].pos; /* 同一组里的第 2、3 条规则沿用同一个位置号 */
    }

    uint32_t rule_id = 0;
    esp_err_t err = add_rule(req, req->group_id, pos, &rule_id);
    if (err != ESP_OK) {
        /* 规则没建成 —— 刚给新需求占的队列格子还回去 */
        if (s_queue[idx].task_count == 0) {
            queue_remove_at(idx);
        }
        return err;
    }

    /* 把新规则挂到卡片上 */
    s_queue[idx].task_ids[s_queue[idx].task_count++] = rule_id;
    if (out_id != NULL) {
        *out_id = rule_id;
    }

    /* 冲突处理：刚建的任务跟表里已有的任务抢同一个输出时，
     * **后说的赢**，旧的那条按规矩退场（一次性定时 / 条件任务删掉，
     * 循环定时 / 流程任务留着等下一轮），并且当场告诉用户怎么处理的。
     *
     * 用仲裁器（arb.c）算，跟运行时的判定是同一套规则。 */
    if (conflict != NULL && conflict_len > 0 && s_count > 0) {
        resolve_conflicts_locked(&s_tasks[s_count - 1], conflict, conflict_len);
    }
    return ESP_OK;
}

esp_err_t task_add(task_req_t *req, uint32_t *out_id)
{
    char reason[72];
    esp_err_t err = task_check(req, reason, sizeof(reason));
    if (err != ESP_OK) {
        return err;
    }

    char conflict[384] = {0};

    task_lock();
    err = task_add_locked(req, out_id, conflict, sizeof(conflict));
    task_unlock();
    task_flush_pending(); /* NVS 写在锁外 */

    /* 任务变了 —— 之前那个「互相顶」可能已经不存在了，把熔断解开 */
    arb_unfreeze_all();

    /* 冲突提示**出了锁再发**：通知回调会去拿会话线程的锁，
       而会话线程建提示词时又会拿任务表的锁 —— 两把锁反着拿会死锁。 */
    if (conflict[0] != '\0') {
        task_notify(conflict);
    }
    return err;
}

/**
 * @brief 删掉一条任务（**只动内存，不碰 NVS**）。调用方必须持有锁。
 */
static esp_err_t task_delete_locked(uint32_t id)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id != id) {
            continue;
        }
        uint32_t gid = s_tasks[i].group_id;
        memmove(&s_tasks[i], &s_tasks[i + 1],
                (size_t)(s_count - i - 1) * sizeof(task_t));
        s_count--;
        task_mark_remove(id);
        /* 这条需求底下没规则了 → 卡片也撤掉（任务栏少一张卡） */
        if (group_rule_count(gid) == 0) {
            int idx = queue_find(gid);
            if (idx >= 0) {
                queue_remove_at(idx);
            }
        }
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t task_delete(uint32_t id)
{
    task_lock();
    esp_err_t err = task_delete_locked(id);
    task_unlock();
    task_flush_pending(); /* NVS 写在锁外：写一次要几毫秒到几十毫秒 */

    /* 任务没了 —— 之前那个「互相顶」可能已经不存在了，把熔断解开 */
    arb_unfreeze_all();
    return err;
}

esp_err_t task_delete_deferred(uint32_t id)
{
    task_lock();
    esp_err_t err = task_delete_locked(id);
    task_unlock();
    return err;
}

esp_err_t task_set_paused(uint32_t id, bool paused)
{
    task_lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id != id) {
            continue;
        }
        /* 流程任务跑到一半不能暂停 —— 它正站在某一步的中间 */
        if (s_tasks[i].state == TASK_ST_RUNNING) {
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        s_tasks[i].state = paused ? TASK_ST_PAUSED : TASK_ST_PENDING;
        /* 恢复时重新武装条件任务 —— 不然暂停期间一直满足的条件，
           恢复后就再也不会触发了 */
        if (!paused) {
            s_tasks[i].cond_since = 0;
            s_tasks[i].cond_fired = 0;
        }
        err = ESP_OK;
        break;
    }
    task_unlock();
    if (err == ESP_OK) {
        task_commit(id); /* 落盘在锁外 */
    }
    return err;
}

/* ---------------------------------------------------------------- 需求组 */

uint32_t task_group_alloc(void)
{
    return s_next_group++;
}

/**
 * @brief 队列里一共几张卡片（= 任务栏里有几条需求）。
 */
int task_group_count(void)
{
    task_lock();
    int n = s_queue_count;
    task_unlock();
    return n;
}

int task_group_seq_of(uint32_t group_id)
{
    task_lock();
    int idx = queue_find(group_id);
    task_unlock();
    return (idx < 0) ? 0 : idx + 1;
}

esp_err_t task_group_id_at(int seq, uint32_t *out_gid)
{
    if (out_gid == NULL || seq < 1) {
        return ESP_ERR_INVALID_ARG;
    }
    task_lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (seq <= s_queue_count) {
        *out_gid = s_queue[seq - 1].group_id;
        err = ESP_OK;
    }
    task_unlock();
    return err;
}

esp_err_t task_group_at(int index, task_group_t *out)
{
    if (out == NULL || index < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    task_lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (index < s_queue_count) {
        const task_card_t *card = &s_queue[index];

        memset(out, 0, sizeof(*out));
        out->group_id = card->group_id;
        out->task_count = card->task_count;
        memcpy(out->task_ids, card->task_ids, sizeof(out->task_ids));
        memcpy(out->title, card->title, sizeof(out->title));
        memcpy(out->source, card->source, sizeof(out->source));

        /* 类型和状态**现算**：规则被暂停了，卡片就该显示「已暂停」，
           卡片里不存这两样，免得两处对不上。 */
        for (int i = 0; i < card->task_count; i++) {
            for (int j = 0; j < s_count; j++) {
                if (s_tasks[j].id != card->task_ids[i]) {
                    continue;
                }
                out->type_mask |= (uint8_t)(1u << s_tasks[j].type);
                out->state_mask |= (uint8_t)(1u << s_tasks[j].state);
                break;
            }
        }
        err = ESP_OK;
    }
    task_unlock();
    return err;
}

esp_err_t task_delete_group(uint32_t group_id)
{
    uint32_t ids[TASK_RULES_PER_GROUP_MAX];
    int n = 0;

    task_lock();
    int idx = queue_find(group_id);
    if (idx < 0) {
        task_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    /* 先把卡片摘下来，再删它挂着的规则 —— 反过来的话，
       task_delete_locked() 里「组空了就把卡片抽掉」会跟这里重复动作。 */
    n = s_queue[idx].task_count;
    memcpy(ids, s_queue[idx].task_ids, sizeof(ids));
    queue_remove_at(idx);

    for (int i = 0; i < n; i++) {
        task_delete_locked(ids[i]);
    }
    task_unlock();

    /* NVS 写在锁外 */
    task_flush_pending();
    return ESP_OK;
}

/**
 * @brief 把一条旧任务翻译成「建任务的请求」，当改任务的底子。
 *
 * 反推有两处翻译不了，只能 special case：
 *   - 「30分钟后」这种延迟型定时任务，到期时刻没法反推成分钟数
 *     （建完之后时间已经过去一半了）→ 用 keep_due_at 原样带过去；
 *   - 「每天几点」能精确反推（小时/分钟存在规则里）。
 */
static void old_task_to_req(const task_t *old, task_req_t *req)
{
    memset(req, 0, sizeof(*req));
    req->type = old->type;
    copy_text(req->title, sizeof(req->title), old->title);
    copy_text(req->source, sizeof(req->source), old->source);
    req->act = old->action;
    req->cond_temp = old->cond_temp;
    req->cond_above = old->cond_above;
    req->cond_hold_minutes = old->cond_hold_sec / 60;
    req->step_count = old->step_count;
    memcpy(req->steps, old->steps, sizeof(req->steps));

    /* 「每天几点」用 -1 表示「不用」—— 0 是合法的「每天 0 点」，不能拿 0 当默认值 */
    req->daily_hour = -1;
    req->daily_min = -1;
    if (old->daily_hour != 0xFF) {
        req->daily_hour = old->daily_hour;
        req->daily_min = old->daily_min;
        /* ⚠️ 「只此一次」的任务周期是 0 —— 反推时必须把它带回来，
           不然改一下别的字段，它就从「只今晚」变成「每天」了。 */
        req->once = (old->period_sec <= 0) ? 1 : 0;
        /* ⚠️ 推迟几天也得带回来 —— 不然「明天9点」改个标题就变成「今天9点」了 */
        req->day_offset = old->day_offset;
    } else {
        req->keep_due_at = old->due_at;
    }
    /* 重复间隔：period_sec = 间隔 × 60；每天一次是 86400，不算重复间隔 */
    if (old->period_sec > 0 && old->period_sec != 86400) {
        req->repeat_minutes = old->period_sec / 60;
    }
}

static esp_err_t task_modify_group_locked(uint32_t group_id, const task_modify_t *mod,
                                           char *reason, size_t reason_len,
                                           char *conflict, size_t conflict_len)
{

    /* 老需求在队列里的位置 —— 改完之后新需求要放回这儿 */
    int idx = queue_find(group_id);
    if (idx < 0) {
        say(reason, reason_len, "任务栏里没有这一条");
        return ESP_ERR_NOT_FOUND;
    }
    if (s_queue[idx].task_count == 0) {
        say(reason, reason_len, "这一条底下没有规则，改不了");
        return ESP_ERR_INVALID_STATE;
    }

    /* 组里的第一条规则撑着这条需求的定义（标题、时间、动作都在它身上） */
    uint32_t first_id = s_queue[idx].task_ids[0];
    const task_t *old = NULL;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == first_id) {
            old = &s_tasks[i];
            break;
        }
    }
    if (old == NULL) {
        say(reason, reason_len, "这一条的需求找不到了");
        return ESP_ERR_NOT_FOUND;
    }
    /* 正在跑的流程任务不给改 —— 它正站在某一步的中间 */
    if (old->state == TASK_ST_RUNNING) {
        say(reason, reason_len, "任务正在执行中，等它跑完再改");
        return ESP_ERR_INVALID_STATE;
    }

    /* 老内容当底子，模型给的盖上去 */
    task_req_t req;
    old_task_to_req(old, &req);

    if (mod->has_kind) {
        req.type = mod->type;
    }
    if (mod->has_title) {
        copy_text(req.title, sizeof(req.title), mod->title);
    }
    if (mod->has_source) {
        copy_text(req.source, sizeof(req.source), mod->source);
    }
    if (mod->has_delay) {
        req.delay_minutes = mod->delay_minutes;
        req.daily_hour = -1; /* 「每天几点」和「多久以后」只能留一个 */
        req.daily_min = -1;
        req.keep_due_at = 0;
    }
    if (mod->has_daily) {
        req.daily_hour = mod->daily_hour;
        req.daily_min = mod->daily_min;
        req.delay_minutes = 0;
        req.keep_due_at = 0;
    }
    if (mod->has_once) {
        req.once = mod->once;
    }
    if (mod->has_days) {
        req.day_offset = mod->day_offset;
    }
    if (mod->has_repeat) {
        req.repeat_minutes = mod->repeat_minutes;
    }
    if (mod->has_temp) {
        req.cond_temp = mod->cond_temp;
    }
    if (mod->has_above) {
        req.cond_above = mod->cond_above;
    }
    if (mod->has_hold) {
        req.cond_hold_minutes = mod->cond_hold_minutes;
    }
    if (mod->has_act) {
        req.act = mod->act;
    }
    if (mod->has_steps) {
        req.step_count = mod->step_count;
        memcpy(req.steps, mod->steps, sizeof(req.steps));
    }

    /* 类型变了，时间那几项得跟着清 —— 条件任务没有到期时刻这回事 */
    if (req.type == TASK_TYPE_COND) {
        req.delay_minutes = 0;
        req.repeat_minutes = 0;
        req.daily_hour = -1;
        req.daily_min = -1;
        req.keep_due_at = 0;
    }

    /* 判定：判不过就啥也不动 —— 旧需求原样留在原位 */
    char why[72];
    if (task_check(&req, why, sizeof(why)) != ESP_OK) {
        say(reason, reason_len, "%s", why);
        return ESP_ERR_INVALID_ARG;
    }

    /* 位置号继承旧的 —— 这就是「改了还是第几条」的关键 */
    uint32_t pos = s_queue[idx].pos;

    /* ① 先把新规则建出来。建不出来就到此为止，旧需求一根汗毛都没动 */
    uint32_t new_gid = task_group_alloc();
    req.group_id = new_gid;
    uint32_t new_rule = 0;
    esp_err_t err = add_rule(&req, new_gid, pos, &new_rule);
    if (err != ESP_OK) {
        /* 不用 esp_err_to_name —— 这一层要能在主机上编译（单元测试） */
        say(reason, reason_len, "新任务建不出来（表满了？），这条还是原来那条");
        return err;
    }

    /* ② 撤掉旧需求（卡片 + 它挂着的规则） */
    uint32_t old_ids[TASK_RULES_PER_GROUP_MAX];
    int n = s_queue[idx].task_count;
    memcpy(old_ids, s_queue[idx].task_ids, sizeof(old_ids));
    queue_remove_at(idx);
    for (int i = 0; i < n; i++) {
        task_delete_locked(old_ids[i]);
    }

    /* ③ 新卡片插回原来的位置 —— 任务栏里第几条没变 */
    task_card_t card;
    memset(&card, 0, sizeof(card));
    card.group_id = new_gid;
    card.pos = pos;
    copy_text(card.title, sizeof(card.title), req.title);
    copy_text(card.source, sizeof(card.source), req.source);
    card.task_ids[card.task_count++] = new_rule;
    queue_insert_at(idx, &card);

    /* 冲突处理：改完的新任务跟别的任务抢同一个输出时，**后说的赢**，
     * 旧的那条按规矩退场，并当场告诉用户怎么处理的。
     * （跟建任务时同一套规则 —— 改过的任务算「新说的」） */
    if (conflict != NULL && conflict_len > 0 && s_count > 0) {
        resolve_conflicts_locked(&s_tasks[s_count - 1], conflict, conflict_len);
    }
    return ESP_OK;
}

esp_err_t task_modify_group(uint32_t group_id, const task_modify_t *mod,
                             char *reason, size_t reason_len)
{
    if (mod == NULL) {
        say(reason, reason_len, "改任务的参数是空的");
        return ESP_ERR_INVALID_ARG;
    }

    char conflict[384] = {0};

    task_lock();
    esp_err_t err = task_modify_group_locked(group_id, mod, reason, reason_len,
                                              conflict, sizeof(conflict));
    task_unlock();
    task_flush_pending(); /* NVS 写在锁外 */

    /* 任务变了 —— 之前那个「互相顶」可能已经不存在了，把熔断解开 */
    arb_unfreeze_all();

    /* 冲突提示**出了锁再发**：通知回调会去拿会话线程的锁，
       而会话线程建提示词时又会拿任务表的锁 —— 两把锁反着拿会死锁。 */
    if (conflict[0] != '\0') {
        task_notify(conflict);
    }
    return err;
}

/**
 * @brief 清空整个任务栏。
 *
 * 挨个删会有「序号漂移」的坑 —— 删掉第 1 条，后面几条的编号就往前挪，
 * 手里攥着的「第 4 号」已经指错人。所以「全删」必须是一步到位的事。
 *
 * 规则从后往前删：删一条后面的往前挪一位，从后往前才不会漏掉紧挨着的那条。
 */
void task_clear_all(int *out_groups, int *out_rules)
{
    uint32_t dead[TASK_MAX];
    int n = 0;
    int groups;
    int rules;

    task_lock();
    groups = s_queue_count;
    rules = s_count;

    for (int i = s_count - 1; i >= 0; i--) {
        dead[n++] = s_tasks[i].id;
        memmove(&s_tasks[i], &s_tasks[i + 1],
                (size_t)(s_count - i - 1) * sizeof(task_t));
        s_count--;
        task_mark_remove(dead[i]);
    }
    s_queue_count = 0;
    memset(s_queue, 0, sizeof(s_queue));
    task_unlock();

    /* NVS 写在锁外 */
    task_flush_pending();

    /* 组号不复用（s_next_group 不动）—— 复用会让日志里的组号对不上 */
    if (out_groups != NULL) {
        *out_groups = groups;
    }
    if (out_rules != NULL) {
        *out_rules = rules;
    }
}

static esp_err_t task_set_group_paused_locked(uint32_t group_id, bool paused)
{
    int idx = queue_find(group_id);
    if (idx < 0) {
        return ESP_ERR_NOT_FOUND;
    }

    /* 先**全部判一遍**，再动手。
     *
     * 边判边动会留下半吊子状态：组里第一条已经改成暂停，第二条是正在跑的
     * 流程（改不了）→ 函数报错返回，可第一条已经改了 —— 用户看到的是
     * 「既没暂停也没恢复」。判在前头，要么整组动，要么整组不动。 */
    int restorable = 0;
    for (int i = 0; i < s_queue[idx].task_count; i++) {
        uint32_t rid = s_queue[idx].task_ids[i];
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id != rid) {
                continue;
            }
            /* 流程任务跑到一半不能暂停 —— 它正站在某一步的中间，
               继电器已经动了，停不下来 */
            if (s_tasks[j].state == TASK_ST_RUNNING) {
                if (paused) {
                    return ESP_ERR_INVALID_STATE;
                }
                /* 恢复时**不碰**正在跑的流程：把它改回 PENDING，调度器会
                   当成「刚到点」，从第 0 步重跑一遍 —— 那是重启，不是恢复。 */
                break;
            }
            if (s_tasks[j].state == (paused ? TASK_ST_PAUSED : TASK_ST_PENDING)) {
                break; /* 已经是目标状态，不用动 */
            }
            restorable++;
            break;
        }
    }
    if (!paused && restorable == 0) {
        /* 没在暂停的东西没什么可恢复 */
        return ESP_ERR_INVALID_STATE;
    }

    for (int i = 0; i < s_queue[idx].task_count; i++) {
        uint32_t rid = s_queue[idx].task_ids[i];
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id != rid) {
                continue;
            }
            if (s_tasks[j].state == TASK_ST_RUNNING) {
                break; /* 正在跑的流程：不碰（见上） */
            }
            if (s_tasks[j].state == (paused ? TASK_ST_PAUSED : TASK_ST_PENDING)) {
                break; /* 已经是目标状态 */
            }
            s_tasks[j].state = paused ? TASK_ST_PAUSED : TASK_ST_PENDING;
            /* 同 task_set_paused()：恢复时重新武装条件任务 */
            if (!paused) {
                s_tasks[j].cond_since = 0;
                s_tasks[j].cond_fired = 0;
            }
            task_mark_save(rid);
            break;
        }
    }
    return ESP_OK;
}

esp_err_t task_set_group_paused(uint32_t group_id, bool paused)
{
    task_lock();
    esp_err_t err = task_set_group_paused_locked(group_id, paused);
    task_unlock();
    if (err == ESP_OK) {
        task_flush_pending(); /* NVS 写在锁外 */
    }
    return err;
}

esp_err_t task_pause_opposed(uint8_t res, uint8_t value,
                             int *out_paused, char *out_text, size_t out_len)
{
    if (out_paused != NULL) {
        *out_paused = 0;
    }
    if (out_text != NULL && out_len > 0) {
        out_text[0] = '\0';
    }

    char titles[TASK_GROUP_MAX][TASK_TITLE_MAX];
    int n_titles = 0;
    char busy[TASK_TITLE_MAX]; /* 正在跑、暂停不了的流程 */
    int n_busy = 0;

    task_lock();
    for (int i = 0; i < s_queue_count; i++) {
        /* 这张卡片底下的规则里，有没有会把这个资源改成别的值的；
         * 顺便看有没有正在跑的流程（那种暂停不了）。 */
        bool opposes = false;
        bool running = false;
        bool all_paused = true;

        for (int k = 0; k < s_queue[i].task_count; k++) {
            uint32_t rid = s_queue[i].task_ids[k];
            for (int j = 0; j < s_count; j++) {
                if (s_tasks[j].id != rid) {
                    continue;
                }
                if (arb_task_opposes(&s_tasks[j], res, value)) {
                    opposes = true;
                }
                if (s_tasks[j].state == TASK_ST_RUNNING) {
                    running = true;
                }
                if (s_tasks[j].state != TASK_ST_PAUSED) {
                    all_paused = false;
                }
                break;
            }
        }

        if (!opposes) {
            continue; /* 它不改这个资源 / 要的值跟手动一致 → 不冲突，不动 */
        }
        if (all_paused) {
            continue; /* 之前已经暂停过了，不重复提示 */
        }
        if (running) {
            /* 流程正站在某一步中间，继电器已经动了，停不下来 */
            if (n_busy == 0) {
                copy_text(busy, sizeof(busy), s_queue[i].title);
            }
            n_busy++;
            continue;
        }
        if (task_set_group_paused_locked(s_queue[i].group_id, true) == ESP_OK &&
            n_titles < TASK_GROUP_MAX) {
            copy_text(titles[n_titles], sizeof(titles[n_titles]), s_queue[i].title);
            n_titles++;
        }
    }
    task_unlock();

    if (n_titles > 0) {
        task_flush_pending(); /* NVS 写在锁外 */
    }

    if (out_paused != NULL) {
        *out_paused = n_titles;
    }
    if (out_text == NULL || out_len == 0 || (n_titles == 0 && n_busy == 0)) {
        return ESP_OK;
    }

    /* 拼一句人话：「你手动把继电器 1 设为通电，已暂停 2 条会改它的任务：「A」「B」」 */
    const char *rname = arb_res_name(res);
    char buf[320];
    int n = 0;
    if (n_titles > 0) {
        n = snprintf(buf, sizeof(buf),
                     "⏸ 你手动把%s 设为%s，已暂停 %d 条会改它的任务：",
                     rname, (res == ARB_RES_BACKLIGHT) ? "这个亮度" : (value ? "通电" : "断开"),
                     n_titles);
        for (int i = 0; i < n_titles && n > 0 && (size_t)n < sizeof(buf); i++) {
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "「%s」", titles[i]);
        }
        if (n > 0 && (size_t)n < sizeof(buf)) {
            snprintf(buf + n, sizeof(buf) - (size_t)n, "。想恢复去任务栏点恢复。");
        }
    } else {
        buf[0] = '\0';
    }
    if (n_busy > 0) {
        size_t len = strlen(buf);
        if (len + 64 < sizeof(buf)) {
            snprintf(buf + len, sizeof(buf) - len,
                     "%s另有 %d 条正在执行中，暂停不了（「%s」）。",
                     len > 0 ? "" : "⏸ ", n_busy, busy);
        }
    }
    copy_text(out_text, out_len, buf);
    return ESP_OK;
}

bool task_override_owner(uint8_t res, uint8_t value, float temp, bool temp_ok,
                         char *out_title, size_t out_len)
{
    if (out_title != NULL && out_len > 0) {
        out_title[0] = '\0';
    }
    if (!temp_ok) {
        return false; /* 温度没读到，条件成立与否判断不了 */
    }

    bool found = false;
    task_lock();
    for (int i = 0; i < s_queue_count && !found; i++) {
        for (int k = 0; k < s_queue[i].task_count && !found; k++) {
            uint32_t rid = s_queue[i].task_ids[k];
            for (int j = 0; j < s_count; j++) {
                if (s_tasks[j].id != rid) {
                    continue;
                }
                const task_t *t = &s_tasks[j];
                /* 只认条件任务：定时任务只在到期那一秒参与，流程任务按步骤走 */
                if (t->type != TASK_TYPE_COND || t->state != TASK_ST_PENDING) {
                    break;
                }
                if (!arb_task_opposes(t, res, value)) {
                    break; /* 它要的值跟手动一致，不冲突 */
                }
                bool hit = (t->cond_above != 0) ? (temp > t->cond_temp)
                                                : (temp < t->cond_temp);
                if (!hit) {
                    break; /* 条件不成立，这一轮不会抢回去 */
                }
                found = true;
                if (out_title != NULL && out_len > 0) {
                    copy_text(out_title, out_len, s_queue[i].title);
                }
                break;
            }
        }
    }
    task_unlock();
    return found;
}

bool task_snapshot(uint32_t id, task_t *out)
{
    if (out == NULL) {
        return false;
    }
    bool found = false;
    task_lock();
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            *out = s_tasks[i];
            found = true;
            break;
        }
    }
    task_unlock();
    return found;
}

bool task_title_of(uint32_t id, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return false;
    }
    bool found = false;
    task_lock();
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            snprintf(out, len, "%s", s_tasks[i].title);
            found = true;
            break;
        }
    }
    task_unlock();
    return found;
}

void task_commit(uint32_t id)
{
    /* 落盘在锁外：NVS 写一次要几毫秒到几十毫秒，
       不能拿着任务表的锁写 —— 那会让网页和会话线程一起卡住。 */
    task_lock();
    task_mark_save(id);
    task_unlock();
    task_flush_pending();
}

task_t *task_table(int *max)
{
    if (max != NULL) {
        *max = TASK_MAX;
    }
    return s_tasks;
}

/**
 * @brief 丢掉超出上限的老需求（连它的规则一起）。
 *
 * 老记录没有组号，迁移时每条自成一组 —— 6 条老任务就是 6 个需求，
 * 超过任务栏能装的条数。多出来的那些用户在任务栏里看不到、也删不掉，
 * 只能扔掉最旧的。
 */
/**
 * @brief 表里一共几个需求组（按首次出现的顺序）。
 *
 * 只在「迁移老数据」时用 —— 正常运行时组就是队列，不用扫表。
 */
static int count_groups_in_table(void)
{
    int n = 0;
    for (int i = 0; i < s_count; i++) {
        bool seen = false;
        for (int j = 0; j < i; j++) {
            if (s_tasks[j].group_id == s_tasks[i].group_id) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            n++;
        }
    }
    return n;
}

static void drop_overflow_groups(void)
{
    int n = count_groups_in_table();
    if (n <= TASK_GROUP_MAX) {
        return;
    }

    /* 反复删掉「最旧」的那一组（连它的规则），直到剩下 TASK_GROUP_MAX 个 */
    for (int k = n - TASK_GROUP_MAX; k > 0; k--) {
        uint32_t oldest_gid = 0;
        int64_t oldest = 0;
        bool found = false;
        for (int i = 0; i < s_count; i++) {
            /* 只看每组的第一条 —— 同一个组挑一条就够了 */
            bool seen = false;
            for (int j = 0; j < i; j++) {
                if (s_tasks[j].group_id == s_tasks[i].group_id) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                continue;
            }
            if (!found || s_tasks[i].created_at < oldest) {
                oldest = s_tasks[i].created_at;
                oldest_gid = s_tasks[i].group_id;
                found = true;
            }
        }
        if (!found) {
            break;
        }
        for (int j = 0; j < s_count;) {
            if (s_tasks[j].group_id == oldest_gid) {
                uint32_t dead = s_tasks[j].id;
                memmove(&s_tasks[j], &s_tasks[j + 1],
                        (size_t)(s_count - j - 1) * sizeof(task_t));
                s_count--;
                task_mark_remove(dead);
                continue;
            }
            j++;
        }
    }
}

/**
 * @brief a 该排在 b 前面吗？
 *
 * 位置号大的在前；位置号一样（老数据没位置号）时，规则编号大的在前
 * —— 编号单调递增 = 创建顺序，最新的那个在前，跟老行为一致。
 */
static bool card_before(const task_card_t *a, const task_card_t *b)
{
    if (a->pos != b->pos) {
        return a->pos > b->pos;
    }
    uint32_t a_id = (a->task_count > 0) ? a->task_ids[0] : 0;
    uint32_t b_id = (b->task_count > 0) ? b->task_ids[0] : 0;
    return a_id > b_id;
}

/** 按位置号给队列排序（最多 5 张卡片，插入排序够了）。 */
static void sort_queue_by_pos(void)
{
    for (int i = 1; i < s_queue_count; i++) {
        task_card_t tmp = s_queue[i];
        int j = i - 1;
        while (j >= 0 && card_before(&tmp, &s_queue[j])) {
            s_queue[j + 1] = s_queue[j];
            j--;
        }
        s_queue[j + 1] = tmp;
    }
}

/**
 * @brief 从规则表重建任务栏队列（老数据迁移用）。
 *
 * 老版本 NVS 里只有规则、没有队列记录 —— 开机时按 group_id 把规则归堆。
 *
 * 归完堆再按**位置号**排序：位置号大的在前 —— 这就是运行时的顺序
 * （新建排最前、替换保持原位）。
 *
 * 老记录没有位置号（全是 0），这时靠「组里最小的规则编号大的在前」兜底 ——
 * 正好是原来的行为（最新的需求在最前面）。
 */
static void rebuild_queue_from_rules(void)
{
    s_queue_count = 0;
    for (int i = 0; i < s_count; i++) {
        int idx = queue_find(s_tasks[i].group_id);
        if (idx < 0) {
            if (s_queue_count >= TASK_GROUP_MAX) {
                break; /* 装不下了 —— 超量的老需求在 drop_overflow_groups 里已经丢掉了 */
            }
            task_card_t card;
            memset(&card, 0, sizeof(card));
            card.group_id = s_tasks[i].group_id;
            card.pos = s_tasks[i].pos;
            copy_text(card.title, sizeof(card.title), s_tasks[i].title);
            copy_text(card.source, sizeof(card.source), s_tasks[i].source);
            task_queue_push(&card);
            idx = 0; /* 插到队头的就是它 */
        }
        if (s_queue[idx].task_count < TASK_RULES_PER_GROUP_MAX) {
            s_queue[idx].task_ids[s_queue[idx].task_count++] = s_tasks[i].id;
        }
    }
    sort_queue_by_pos();
}

/**
 * @brief 按任务编号升序排表。
 *
 * **NVS 的遍历顺序不是写入顺序。** NVS 用变长 entry，删掉的 key 会留下
 * 空洞，新写入的 entry 复用这些空洞 —— 于是「t6」可能排在「t7」前面。
 *
 * 不排序的话，重启后任务栏里的顺序是随机的：同一条需求的两个分支
 * 可能上下颠倒，用户看着像抽风。任务编号单调递增，正好代表创建顺序。
 */
static void sort_by_id(void)
{
    for (int i = 1; i < s_count; i++) {
        task_t tmp = s_tasks[i];
        int j = i - 1;
        while (j >= 0 && s_tasks[j].id > tmp.id) {
            s_tasks[j + 1] = s_tasks[j];
            j--;
        }
        s_tasks[j + 1] = tmp;
    }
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
    uint32_t max_group = 0;
    uint32_t max_pos = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id > max_id) {
            max_id = s_tasks[i].id;
        }
        if (s_tasks[i].group_id > max_group) {
            max_group = s_tasks[i].group_id;
        }
        if (s_tasks[i].pos > max_pos) {
            max_pos = s_tasks[i].pos;
        }
        /* 老记录没有组号（字段是后加的）—— 每条自己成一组，
           别让它们全挤进 group 0 变成一个大需求 */
        if (s_tasks[i].group_id == 0) {
            s_tasks[i].group_id = task_group_alloc();
        }
    }
    sort_by_id();
    drop_overflow_groups();
    /* 规则归堆 → 任务栏队列（老数据迁移：NVS 里只有规则，没有队列记录） */
    rebuild_queue_from_rules();

    /* 清掉「已完成」的僵尸记录 —— 一次性任务做完当场就删了，表里不该再有
       已完成的老数据（老版本固件留下的）。留着只是占任务栏的位置。 */
    for (int i = 0; i < s_count;) {
        if (s_tasks[i].state == TASK_ST_DONE) {
            task_delete(s_tasks[i].id);
            continue; /* 删除后 s_count 变了，同一位置要重新看 */
        }
        i++;
    }

    if (max_id >= s_next_id) {
        s_next_id = max_id + 1;
    }
    if (max_group >= s_next_group) {
        s_next_group = max_group + 1;
    }
    /* 位置号接着往下排 —— 撞号会让排序退化，任务栏顺序就乱了 */
    if (max_pos >= s_next_pos) {
        s_next_pos = max_pos + 1;
    }
}

/* ---------------------------------------------------------------- 到点核对 */

/**
 * @brief 到点核对：**年月日时分秒都对上了**才算到点。
 *
 * 三道核对：
 *   ① 到点了没：now >= due_at；
 *   ② 是不是同一天：现在的年月日 == due_at 的年月日（本地时区）；
 *   ③ 迟了多久：now - due_at <= TASK_DUE_GRACE_SEC。
 *
 * ②③ 为什么不能省 —— 只看 ① 的话（老代码就是这么写的）：
 *   - 设备关了机、断网了，第二天才开机 → **昨天**该关的灯今天补关一遍；
 *   - 设备时间被校准往前跳 → 一下子冲过 due_at → 任务在错误的时间执行。
 *   用户要的是「明天9点关灯」就在**明天**9点关，不是今天补一刀。
 *
 * ③ 的宽限：调度器每秒扫一次，正常只差 1 秒；断网重连可能差几十秒。
 * 一分钟之内就算「匹配上了」—— 再宽就成「过线就做」了。
 *
 * @param t        任务
 * @param now      现在（epoch 秒；负数 = 还没校时）
 * @param out_diff 输出：迟了多少秒（负数 = 还没到点）；可传 NULL
 * @return true = 匹配上了，可以执行
 */
bool task_due_matched(const task_t *t, int64_t now, int64_t *out_diff)
{
    if (out_diff != NULL) {
        *out_diff = 0;
    }
    if (t == NULL || now < 0) {
        return false; /* 还没校时 */
    }
    int64_t diff = now - t->due_at;
    if (out_diff != NULL) {
        *out_diff = diff;
    }
    if (diff < 0) {
        return false; /* 还没到点 */
    }
    if (diff > TASK_DUE_GRACE_SEC) {
        return false; /* 迟了太久 —— 不是「匹配」 */
    }
    /* 同一天吗？（本地时区） */
    int64_t local_now = now + TASK_TZ_OFFSET_SEC;
    int64_t local_due = t->due_at + TASK_TZ_OFFSET_SEC;
    return (local_now / 86400) == (local_due / 86400);
}

/**
 * @brief 排下一次到期时刻。
 *
 * 「每天几点」按时刻精确排（不然从"现在"算会每天漂几秒）；
 * 「每隔N分钟」按间隔排（相对间隔，漂移无所谓）。
 */
int64_t task_next_due(const task_t *t, int64_t now)
{
    if (t == NULL) {
        return 0;
    }
    if (t->daily_hour != 0xFF && t->period_sec > 0) {
        return task_next_daily(now, t->daily_hour, t->daily_min);
    }
    return now + t->period_sec;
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
    if (s_notify_cb == NULL || text == NULL || text[0] == '\0') {
        return;
    }
    /* ⚠️ 拿着任务表的锁发通知 = 死锁。
     *
     * 通知回调会去拿会话线程的锁，而会话线程建提示词时又会拿任务表的锁 ——
     * 两把锁反着拿，两个线程一起卡死。所以这里直接拦下来。
     * （会话线程那边是「s_lock → task_lock」，所以任务表锁绝不能反过来拿 s_lock。） */
    if (task_lock_held_by_me()) {
        ESP_LOGE(TAG, "拿着任务表的锁发通知会死锁，已拦下：%s", text);
        return;
    }
    s_notify_cb(text, s_notify_ctx);
}

/**
 * @brief 拼一条「冲突了，谁说了算，输的那条怎么办」的提示。
 *
 * 配置期（刚建任务就发现冲突）和运行期（真撞上了）说的是同一件事，
 * 就该用同一套话 —— 各说各的，用户会以为规则变了。
 *
 * @param loser   输的那条任务的标题
 * @param winner  赢的那条任务的标题
 * @param res     撞的是哪个输出（arb_res_id_t）
 * @param dropped 输的那条是不是被删掉了
 */
void task_conflict_text(const char *loser, const char *winner, uint8_t res, bool dropped,
                        char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return;
    }
    out[0] = '\0';

    /* 先拷进定长缓冲：既截断得安全，也让编译器知道每个标题最长多少字节 */
    char l[TASK_TITLE_MAX];
    char w[TASK_TITLE_MAX];
    copy_text(l, sizeof(l), loser);
    copy_text(w, sizeof(w), winner);

    char buf[384];
    const char *rname = arb_res_name(res);
    if (dropped) {
        snprintf(buf, sizeof(buf),
                 "注意：「%s」和「%s」都要动%s，冲突。「%s」说了算，「%s」已删除。",
                 l, w, rname, w, l);
    } else {
        snprintf(buf, sizeof(buf),
                 "注意：「%s」和「%s」都要动%s，冲突。「%s」说了算，「%s」到点不执行。",
                 l, w, rname, w, l);
    }
    copy_text(out, out_len, buf);
}
