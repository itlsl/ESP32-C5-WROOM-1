/**
 * @file task_sched.c
 * @brief 任务调度器：每秒扫一遍任务表，**仲裁之后**才动硬件。
 *
 * 为什么要分两段（收集 → 仲裁 → 执行）：
 *
 * 以前是「边扫边执行」——扫到一条到点的任务就立刻动它。两条任务同时要动
 * 同一路继电器时，谁后被扫到谁赢，而「谁后被扫到」取决于任务在表里的位置。
 * 删一条、重启一次，行为可能就变了。用户看到的是「有时候开有时候关」。
 *
 * 现在改成：
 *   1. **收集**（持锁）：这一秒里所有到期的任务，各带一个「我要动哪个资源、
 *      动成什么值」的意图（arb_intent_t）。收集阶段**不改任务的状态** ——
 *      改了还不知道谁赢，是输是赢就糊了。
 *   2. **仲裁**（不持锁，纯逻辑）：同一个资源上的多个意图，按固定规则挑赢家。
 *      规则在 arb.c 里，纯逻辑，主机上能跑单元测试。
 *   3. **执行**（不持锁）：只执行赢家。真正动硬件、往会话里发通知都在这里。
 *   4. **落状态**（持锁）：**赢家**才推进任务状态（run_count / cond_fired /
 *      cur_step / 下次到期时刻）；输家按类型分别处理（见 apply_lost）。
 *   5. **落盘 + 发通知**（不持锁）。
 *
 * 输家怎么办（这是本文件最要紧的一段）：
 *   - 定时任务：一次性 → 标成「失败」留在任务栏里（用户看得见它没成）；
 *     周期的 → 重排下一次。**不会过一会儿又反过来执行把赢家的动作 undone 掉**。
 *   - 条件任务：状态不推进，条件还成立就下一秒再试（条件一旦成立，
 *     总得有个动作落地）。
 *   - 流程任务：停在当前步不动，跟「这一步的条件没满足」一样等。
 *
 * 顺带解决了两件事：
 *   - 任务表加锁后不会撕裂（web 改任务时调度线程正在遍历的那种）。
 *   - 一秒只读一次温度（以前每条条件任务各读一次，读到的值可能不一样）。
 *
 * 通知为什么不在收集阶段发：通知回调会去拿会话线程的锁，而会话线程建提示词
 * 时又会拿任务表的锁 —— 两把锁反着拿会死锁。所以收集阶段只把要发的通知
 * 记下来，出了锁再发。
 */
#include "taskmgr.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "arb.h"
#include "bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "relay.h"
#include "sensor.h"

#include "task_internal.h"

static const char *TAG = "task_sched";

/** 扫描周期（毫秒）。 */
#define TICK_PERIOD_MS 1000

/**
 * @brief 调度任务栈。
 *
 * **别再调回 2048。** 调度线程现在会写 NVS（任务状态改了要落盘），
 * 而 NVS 提交会进 flash 驱动，那条路径本身就要 2KB 左右的栈。
 * 2026-12-07 实测：2048 字节的栈在写 NVS 时溢出
 * （`Guru Meditation Error: Stack protection fault`，差 28 字节），
 * 设备每 30 秒崩一次重启 —— 表现为「WiFi 老掉线、屏幕一直闪」。
 *
 * 4096 跟 UI 任务一样（UI 也要写背光的 NVS），实测余量 2KB。
 */
#define SCHED_STACK 4096

/** 调度任务优先级：比会话任务（5）低 —— 调度再忙也饿不死模型。 */
#define SCHED_PRIO 3

/**
 * @brief 同一个资源上的冲突提示，最多多久报一次。
 *
 * 两条任务抢同一路继电器时，这一轮会一直抢下去（每秒一轮）——
 * 不限速的话日志和会话里全是同一条消息。
 */
#define CONFLICT_NOTICE_SEC 60

/* ---------------------------------------------------------------- 待发通知 */

/** 要发的通知是哪一种。 */
typedef enum {
    NOTE_MISSED = 0, /**< 错过了执行时间 */
    NOTE_DONE,        /**< 一次性任务做完了 */
    NOTE_NOT_DONE     /**< 一次性任务这一轮没执行（被别的任务抢了） */
} note_kind_t;

/**
 * @brief 一条待发通知。
 *
 * 只存标题，不存整句话 —— 整句话是现成拼的，存下来要 160 多字节；
 * 标题 48 字节就够，重建时再拼。
 */
typedef struct {
    uint8_t kind;     /**< note_kind_t */
    char title[TASK_TITLE_MAX];
} note_t;

/** 一轮最多攒几条通知（超了就丢最旧的，并打日志）。 */
#define NOTE_MAX 6

/** 通知正文的最长字节数。 */
#define NOTE_TEXT_MAX 176

static note_t s_notes[NOTE_MAX];
static int s_note_head;
static int s_note_count;

/** 攒一条通知。 */
static void note_push(uint8_t kind, const char *title)
{
    if (s_note_count >= NOTE_MAX) {
        /* 满了：丢掉最旧的一条，别把后来的也挤掉 */
        s_note_head = (s_note_head + 1) % NOTE_MAX;
        s_note_count--;
        ESP_LOGW(TAG, "待发通知攒满了，丢掉最旧的一条");
    }
    note_t *n = &s_notes[(s_note_head + s_note_count) % NOTE_MAX];
    n->kind = kind;
    snprintf(n->title, sizeof(n->title), "%s", title ? title : "");
    s_note_count++;
}

/** 把攒着的通知发出去（必须在没拿任务表锁的时候调）。 */
static void note_flush(void)
{
    for (int i = 0; i < s_note_count; i++) {
        const note_t *n = &s_notes[(s_note_head + i) % NOTE_MAX];
        char line[NOTE_TEXT_MAX];
        if (n->kind == NOTE_MISSED) {
            snprintf(line, sizeof(line),
                     "⚠️ 任务「%s」错过了执行时间，没有执行", n->title);
        } else if (n->kind == NOTE_DONE) {
            snprintf(line, sizeof(line),
                     "✅ 任务「%s」已完成，已从任务栏移除", n->title);
        } else {
            snprintf(line, sizeof(line),
                     "⚠️ 任务「%s」这一轮没执行（被别的任务抢了），仍留在任务栏里", n->title);
        }
        ESP_LOGI(TAG, "%s", line);
        task_notify(line);
    }
    s_note_head = 0;
    s_note_count = 0;
}

/* ---------------------------------------------------------------- 本轮待办 */

/** 一条任务的这一轮结果。 */
typedef enum {
    PEND_NONE = 0, /**< 还没定 */
    PEND_WON,      /**< 抢到了，硬件动作执行了 */
    PEND_LOST      /**< 没抢到，硬件动作没执行 */
} pend_outcome_t;

/**
 * @brief 本轮一个任务的「待办」：它想做什么、赢了输了分别怎么推进状态。
 *
 * 收集阶段只登记，不动任务表的状态 —— 赢了还是输了那时候还不知道。
 */
typedef struct {
    uint32_t task_id;   /**< 谁的待办 */
    uint8_t type;       /**< task_type_t */
    uint8_t outcome;    /**< pend_outcome_t */
    int64_t next_due_at;/**< 定时任务：下一次到期时刻（已算好） */
    uint8_t next_state; /**< 定时任务：跑完之后的新状态 */
    uint8_t once;       /**< 1 = 一次性任务 */
} pending_t;

static pending_t s_pending[TASK_MAX];
static int s_pending_count;

/** 登记一条待办。 */
static void pend_add(const pending_t *p)
{
    if (s_pending_count >= TASK_MAX) {
        return;
    }
    s_pending[s_pending_count++] = *p;
}

/* ---------------------------------------------------------------- 收集阶段 */

/**
 * @brief 把一个动作拆成「要动哪些资源」的意图，推进意图表。
 *
 * 「开关全部继电器」拆成两条（继电器 1、继电器 2 各一条）——
 * 仲裁是按资源做的，两路分开判，才不会出现「整体赢了一路、输了另一路」的糊涂账。
 *
 * @return >=0 = 推进了几条意图（0 = 动作本身不合法，别重试）；
 *         -1 = 意图表满了，这一轮先不执行，下一秒再试
 */
static int push_action_intents(uint32_t task_id, uint32_t group_id, int64_t due_at,
                               const task_action_t *act, const char *title)
{
    arb_intent_t in;
    int pushed = 0;

    /* 先看空位够不够 —— 一条「开关全部继电器」要占两个位置。
     * 只推了一半更糟：继电器1 动了、继电器2 没动，任务还重试。
     * （意图表按任务数定容，理论上永远装得下，这只是兜底。） */
    int need = 1;
    if (act->act == TASK_ACT_RELAY && act->relay_ch == RELAY_CH_ALL) {
        need = 2;
    }
    if (arb_free_slots() < need) {
        ESP_LOGE(TAG, "意图表满了，任务「%s」这一轮不执行（下一秒再试）", title);
        return -1;
    }

    switch (act->act) {
    case TASK_ACT_RELAY: {
        if (act->relay_ch < RELAY_CH_ALL || act->relay_ch > 2) {
            /* 建任务时 task_check() 就拦过这种通道，能走到这儿说明表里的数据坏了。
               当成「这次什么都没做」—— 别每秒重试一次刷屏。 */
            ESP_LOGE(TAG, "任务「%s」的继电器通道不对（%d），不执行", title,
                     (int)act->relay_ch);
            return 0;
        }
        uint8_t value = act->relay_on ? 1 : 0;
        for (int r = ARB_RES_RELAY_1; r <= ARB_RES_RELAY_2; r++) {
            if (act->relay_ch != RELAY_CH_ALL && act->relay_ch != (r + 1)) {
                continue;
            }
            in = (arb_intent_t){
                .task_id = task_id,
                .group_id = group_id,
                .due_at = due_at,
                .res = (uint8_t)r,
                .value = value,
            };
            if (arb_push(&in) != 0) {
                ESP_LOGE(TAG, "意图表满了，任务「%s」这一轮不执行（下一秒再试）", title);
                return -1;
            }
            pushed++;
        }
        break;
    }
    case TASK_ACT_BACKLIGHT: {
        int duty = act->duty;
        if (duty < 0) {
            duty = 0;
        } else if (duty > 100) {
            duty = 100;
        }
        in = (arb_intent_t){
            .task_id = task_id,
            .group_id = group_id,
            .due_at = due_at,
            .res = ARB_RES_BACKLIGHT,
            .value = (uint8_t)duty,
        };
        if (arb_push(&in) != 0) {
            ESP_LOGE(TAG, "意图表满了，任务「%s」这一轮不执行（下一秒再试）", title);
            return -1;
        }
        pushed++;
        break;
    }
    case TASK_ACT_REMIND:
        /* 提醒不占硬件资源，永远不会被谁抢走 */
        in = (arb_intent_t){
            .task_id = task_id,
            .group_id = group_id,
            .due_at = due_at,
            .res = ARB_RES_NONE,
            .value = 0,
        };
        if (arb_push(&in) != 0) {
            ESP_LOGE(TAG, "意图表满了，任务「%s」这一轮不执行（下一秒再试）", title);
            return -1;
        }
        pushed++;
        break;
    default:
        return 0;
    }
    return pushed;
}

/** 预算检查：执行次数用完了就不再执行。 */
static bool budget_left(const task_t *t)
{
    return t->max_runs == 0 || t->run_count < t->max_runs;
}

/** 最小间隔检查：离上次执行还没到规定间隔就不动。 */
static bool gap_ok(const task_t *t, int64_t now)
{
    if (t->min_gap_sec <= 0 || t->last_run_at == 0) {
        return true;
    }
    return (now - t->last_run_at) >= t->min_gap_sec;
}

/** 把 epoch 秒格式成本地时区的「年-月-日 时:分:秒」（日志里要看得见）。 */
static void fmt_local(int64_t ts, char *out, size_t len)
{
    time_t t = (time_t)(ts + TASK_TZ_OFFSET_SEC);
    struct tm tmv;
    if (gmtime_r(&t, &tmv) != NULL) {
        strftime(out, len, "%Y-%m-%d %H:%M:%S", &tmv);
    } else {
        /* 这句中文有 8 个字（UTF-8 每字 3 字节），比调用方的 24 字节缓冲还长，
           用 snprintf 会被截成半个汉字。长度自己算，截断点落在字符边界上。 */
        static const char msg[] = "（时间算不出来）";
        size_t n = sizeof(msg) - 1;
        if (n >= len) {
            n = len - 1;
        }
        memcpy(out, msg, n);
        out[n] = '\0';
    }
}

/**
 * @brief 错过了执行时刻：跳过这一次，并告诉用户。
 *
 * 宁可不做，也不要在一个错误的时间动硬件。
 */
static void miss_due(task_t *t, int64_t now)
{
    char target[24];
    fmt_local(t->due_at, target, sizeof(target));
    char now_buf[24];
    fmt_local(now, now_buf, sizeof(now_buf));

    char line[176];
    snprintf(line, sizeof(line), "⚠️ 任务「%s」错过了执行时间（%s，现在 %s），没有执行",
             t->title, target, now_buf);
    ESP_LOGW(TAG, "%s", line);

    if (task_is_once(t)) {
        /* 一次性的：标记失败、留在任务栏里 —— 用户看得见它没成，
           而不是「任务消失了，什么都没发生」 */
        t->state = TASK_ST_FAILED;
    } else if (t->period_sec > 0) {
        /* 循环的：重新排下一次（错过这一次，不影响以后的） */
        t->due_at = task_next_due(t, now);
    } else {
        t->state = TASK_ST_DONE;
    }
    task_mark_save(t->id);
    note_push(NOTE_MISSED, t->title);
}

/** 定时任务：到点做一次，或每隔一段时间做一次。 */
static void collect_timer(task_t *t, int64_t now)
{
    if (t->state != TASK_ST_PENDING) {
        return;
    }
    int64_t diff = 0;
    if (!task_due_matched(t, now, &diff)) {
        if (now >= 0 && t->due_at <= now) {
            /* 过了点但没对上 —— 错过了，不补做 */
            miss_due(t, now);
        }
        return; /* 还没校时，或者还没到点 */
    }
    if (!budget_left(t) || !gap_ok(t, now)) {
        return;
    }

    /* 核对结果打出来：用户能在日志里确认「确实是那个年月日时分秒执行的」 */
    {
        char target[24];
        char now_buf[24];
        fmt_local(t->due_at, target, sizeof(target));
        fmt_local(now, now_buf, sizeof(now_buf));
        ESP_LOGI(TAG, "任务「%s」到点核对：目标 %s，现在 %s（迟 %lld 秒）→ 提交仲裁",
                 t->title, target, now_buf, (long long)diff);
    }

    if (push_action_intents(t->id, t->group_id, t->due_at, &t->action, t->title) < 0) {
        return; /* 意图表满了 —— 状态不动，下一秒再试 */
    }

    pending_t p;
    memset(&p, 0, sizeof(p));
    p.task_id = t->id;
    p.type = TASK_TYPE_TIMER;
    p.once = task_is_once(t) ? 1 : 0;
    if (!p.once && t->period_sec > 0) {
        p.next_due_at = task_next_due(t, now);
    } else {
        p.next_state = TASK_ST_DONE;
    }
    pend_add(&p);
}

/**
 * @brief 条件任务：**边沿触发** —— 条件从不满足变成满足时做一次。
 *
 * 为什么不是「条件一直满足就一直做」：
 * 「低于 25 度开继电器、高于则关」是两条规则。边沿触发时，
 * 温度掉到 25 以下 → 开一次；温度回升到 25 以上 → 关一次。
 * 两条合起来就是个恒温器。要是条件满足期间反复做，
 * 「低于 25 度」那条会在温度一直低的时候每秒开一次。
 *
 * cond_fired 记着「这一轮已经做过」，条件断了才清零重新武装。
 *
 * @param temp     本轮读到的温度（整轮只读一次，所有条件任务共用同一个值）
 * @param temp_ok  温度读到了没有（传感器没插 / 读数不稳）
 */
static void collect_cond(task_t *t, int64_t now, float temp, bool temp_ok)
{
    if (t->state != TASK_ST_PENDING) {
        return;
    }
    if (!temp_ok) {
        return; /* 传感器没插或读数还不稳 —— 等下一轮 */
    }

    bool hit = (t->cond_above != 0) ? (temp > t->cond_temp) : (temp < t->cond_temp);
    if (!hit) {
        t->cond_since = 0; /* 条件断了，重新计时 */
        t->cond_fired = 0; /* 重新武装 —— 下次满足时又能做一次 */
        return;
    }
    if (t->cond_fired) {
        return; /* 这一轮已经做过了，等条件断掉 */
    }
    if (t->cond_since == 0) {
        t->cond_since = now;
        if (t->cond_hold_sec > 0) {
            return; /* 还要再满足一阵子 */
        }
    }
    if (now - t->cond_since < t->cond_hold_sec) {
        return;
    }
    if (!budget_left(t) || !gap_ok(t, now)) {
        return;
    }

    /* 触发时刻用「现在」而不是任务里的 due_at（条件任务本来就没有到期时刻）。
       这样同一轮里「定时任务」和「条件任务」碰上时，条件任务算更新的那个 ——
       条件现在还成立，它比一个早该执行的定时任务更贴近眼下的状态。 */
    if (push_action_intents(t->id, t->group_id, now, &t->action, t->title) < 0) {
        return; /* 意图表满了 —— 状态不动，下一秒再试 */
    }

    pending_t p;
    memset(&p, 0, sizeof(p));
    p.task_id = t->id;
    p.type = TASK_TYPE_COND;
    pend_add(&p);
}

/**
 * @brief 流程走完了：一次性就撤，每天重复就排到明天同一时刻。
 *
 * 不动 run_count / last_run_at —— 那是「真的执行了」才有意义的，
 * 由 apply_won() 统一加。
 *
 * @param won 这一步是不是真的执行了
 */
static void flow_finished(task_t *t, int64_t now, bool won)
{
    if (t->daily_hour != 0xFF) {
        /* 「每天几点」：整个流程明天同一时刻再跑一遍 */
        t->state = TASK_ST_PENDING;
        t->cur_step = 0;
        t->due_at = task_next_daily(now, t->daily_hour, t->daily_min);
        task_mark_save(t->id);
        return;
    }
    if (task_is_once(t)) {
        if (!won) {
            /* 一次性流程的最后一步没抢到：留在任务栏里标成失败 */
            t->state = TASK_ST_FAILED;
            task_mark_save(t->id);
        }
        /* 赢了的：阶段 4 把它撤掉 */
        return;
    }
    t->state = TASK_ST_DONE;
    task_mark_save(t->id);
}

/**
 * @brief 流程任务：一串动作按顺序走，每步之前按步长的设定等一等。
 *
 * 每一步都可以带条件（温度阈值）。**条件不满足就停在那一步等着** ——
 * 流程的顺序不能乱跳，后面的步骤等前面的条件满足再说。
 */
static void collect_flow(task_t *t, int64_t now, float temp, bool temp_ok)
{
    if (now < 0) {
        return;
    }
    if (t->state == TASK_ST_PENDING) {
        if (t->due_at > now) {
            return;
        }
        t->state = TASK_ST_RUNNING;
        t->cur_step = 0;
        t->due_at = now + t->steps[0].wait_sec;
        task_mark_save(t->id);
        return;
    }
    if (t->state != TASK_ST_RUNNING) {
        return;
    }
    if (t->due_at > now) {
        return;
    }
    if (t->cur_step >= t->step_count) {
        flow_finished(t, now, false);
        return;
    }

    /* 这一步带条件吗？不满足就停在这儿等着，下一秒再看 */
    const task_step_t *step = &t->steps[t->cur_step];
    if (step->has_cond) {
        if (!temp_ok) {
            return; /* 传感器读不到，等下一轮 */
        }
        bool hit = (step->cond_above != 0) ? (temp > step->cond_temp)
                                         : (temp < step->cond_temp);
        if (!hit) {
            return; /* 条件不满足：流程卡在这一步 */
        }
    }

    if (push_action_intents(t->id, t->group_id, t->due_at, &step->act, t->title) < 0) {
        return; /* 意图表满了 —— 状态不动，下一秒再试 */
    }

    pending_t p;
    memset(&p, 0, sizeof(p));
    p.task_id = t->id;
    p.type = TASK_TYPE_FLOW;
    p.once = task_is_once(t) ? 1 : 0;
    pend_add(&p);
}

/* ---------------------------------------------------------------- 落状态 */

/**
 * @brief 赢家：硬件动作执行了，正常推进任务状态。
 *
 * @param t 任务（调用方持有锁）
 * @param p 这一轮的待办
 */
static void apply_won(task_t *t, const pending_t *p, int64_t now)
{
    t->run_count++;
    t->last_run_at = now;

    switch ((task_type_t)p->type) {
    case TASK_TYPE_TIMER:
        if (p->once) {
            /* 一次性任务：执行完就撤（撤的动作在阶段 4 里做 —— pending.once 已经标好了） */
            return;
        }
        if (p->next_due_at > 0) {
            /* 排下一次：「每天几点」按时刻精确排（不然从"现在"算会每天漂几秒），
               「每隔N分钟」按间隔排（相对间隔，漂移无所谓） */
            t->due_at = p->next_due_at;
        } else {
            t->state = p->next_state;
        }
        break;
    case TASK_TYPE_COND:
        t->cond_since = 0;
        t->cond_fired = 1; /* 这一轮做过了，条件断了才重新武装 */
        if (!budget_left(t)) {
            t->state = TASK_ST_DONE;
        }
        break;
    case TASK_TYPE_FLOW:
        t->cur_step++;
        if (t->cur_step >= t->step_count) {
            flow_finished(t, now, true);
            return;
        }
        t->due_at = now + t->steps[t->cur_step].wait_sec;
        break;
    default:
        break;
    }
    task_mark_save(t->id);
}

/**
 * @brief 输家：硬件动作没执行，状态怎么走？
 *
 * 这一段是本文件最要紧的地方。**输家不能当成「执行过了」** ——
 * 那样用户会收到「已完成」，实际什么都没发生。
 *
 * @param t 任务（调用方持有锁）
 * @param p 这一轮的待办
 */
static void apply_lost(task_t *t, const pending_t *p, int64_t now)
{
    switch ((task_type_t)p->type) {
    case TASK_TYPE_TIMER:
        if (p->once) {
            /* 一次性的：标成失败、留在任务栏里 —— 用户看得见它没成。
               （跟「错过了执行时间」一个待遇） */
            t->state = TASK_ST_FAILED;
        } else if (p->next_due_at > 0) {
            /* 周期的：重排下一次。这一轮不执行，下一次再说 ——
               不会过一会儿又反过来执行，把赢家的动作 undo 掉。 */
            t->due_at = p->next_due_at;
        } else {
            t->state = TASK_ST_DONE;
        }
        break;
    case TASK_TYPE_COND:
        /* 条件任务：状态不推进。条件还成立就下一秒再试 ——
           「温度高于 28 度就开风扇」总得有个动作落地。 */
        break;
    case TASK_TYPE_FLOW:
        /* 流程任务：停在当前步不动，跟「这一步的条件没满足」一样等。 */
        break;
    default:
        break;
    }
    task_mark_save(t->id);
}

/* ---------------------------------------------------------------- 执行阶段 */

/** 把一个资源的仲裁结果落到硬件上。 */
static void apply_decision(const arb_decision_t *d, int64_t now)
{
    char title[TASK_TITLE_MAX];
    char line[112];

    if (!task_title_of(d->task_id, title, sizeof(title))) {
        snprintf(title, sizeof(title), "?");
    }

    switch (d->res) {
    case ARB_RES_RELAY_1:
    case ARB_RES_RELAY_2: {
        relay_id_t id = (d->res == ARB_RES_RELAY_1) ? RELAY_1 : RELAY_2;
        bool on = (d->value != 0);
        relay_set(id, on);
        snprintf(line, sizeof(line), "⚡ 任务「%s」：继电器 %d %s", title,
                 (int)d->res + 1, on ? "已吸合（通电）" : "已断开");
        break;
    }
    case ARB_RES_BACKLIGHT: {
        bsp_backlight_set_duty(d->value);
        snprintf(line, sizeof(line), "⚡ 任务「%s」：背光已调到 %d%%", title,
                 (int)d->value);
        break;
    }
    default:
        return;
    }

    ESP_LOGI(TAG, "%s", line);
    task_notify(line);

    if (arb_record_write(d->res, d->value, now)) {
        char frozen[112];
        snprintf(frozen, sizeof(frozen),
                 "⚠️ %s 反复开关（%d 秒内翻了 %d 次），已暂停写入，%d 秒后自动恢复",
                 arb_res_name(d->res), ARB_FLIP_WINDOW_SEC, ARB_FLIP_MAX,
                 ARB_FREEZE_SEC);
        ESP_LOGE(TAG, "%s", frozen);
        task_notify(frozen);
    }
    arb_note_owner(d->res, d->group_id, now);
}

/**
 * @brief 告诉用户：这一轮有两条任务抢同一个资源，谁赢了。
 *
 * 只提示，不拦 —— 用户想同时留两条（比如「定时开」+「温度高就关」）是常事，
 * 但他得知道**这一轮是哪一个说了算**。
 *
 * 同一个资源的冲突会每秒报一次，所以要限速。
 */
/** 调度轮数（每秒 +1）。用来给冲突提示限速。 */
static uint32_t s_round;

/** 调度任务的句柄（用来查栈水位）。 */
static TaskHandle_t s_tick_task;

static void report_conflicts(const arb_decision_t *dec)
{
    /* 限速用「轮数」而不是墙钟 —— 没校时时墙钟是 -1，限速会失效 */
    static uint32_t s_last_notice[ARB_RES_COUNT];

    for (int r = 0; r < ARB_RES_COUNT; r++) {
        if (!dec[r].apply || dec[r].task_id == 0) {
            continue;
        }
        char loser_title[TASK_TITLE_MAX];
        loser_title[0] = '\0';
        int others = 0;
        for (int i = 0; i < arb_count(); i++) {
            const arb_intent_t *in = arb_intent_at(i);
            if (in == NULL || in->res != (uint8_t)r || in->task_id == dec[r].task_id) {
                continue;
            }
            others++;
            if (loser_title[0] == '\0') {
                if (!task_title_of(in->task_id, loser_title, sizeof(loser_title))) {
                    snprintf(loser_title, sizeof(loser_title), "?");
                }
            }
        }
        if (others == 0) {
            continue;
        }
        if (s_round - s_last_notice[r] < CONFLICT_NOTICE_SEC) {
            continue; /* 刚报过，别刷屏 */
        }
        s_last_notice[r] = s_round;

        char win_title[TASK_TITLE_MAX];
        if (!task_title_of(dec[r].task_id, win_title, sizeof(win_title))) {
            snprintf(win_title, sizeof(win_title), "?");
        }
        /* 三个标题（各 48 字节）+ 中文固定文字，176 不够 —— 给足 */
        char line[320];
        snprintf(line, sizeof(line),
                 "⚠️ 任务「%s」和任务「%s」都要动%s，这一轮执行的是「%s」",
                 loser_title, win_title, arb_res_name((uint8_t)r), win_title);
        ESP_LOGW(TAG, "%s", line);
        task_notify(line);
    }
}

/* ---------------------------------------------------------------- 调度任务 */

static void tick_task(void *arg)
{
    (void)arg;
    while (true) {
        int64_t now = task_now();
        s_round++;

        /* 继电器吸合超时：到点强制断开。
         * 放在收集之前 —— 先把卡住的继电器断开，再让任务决定要不要开。 */
        uint8_t timed_out = relay_tick();
        for (int i = 0; i < RELAY_COUNT && timed_out != 0; i++) {
            if ((timed_out & (1U << i)) == 0) {
                continue;
            }
            /* 强制断开也是一次翻转 —— 算进仲裁器的翻转统计里，
               不然 arb 里的「当前值」会跟实际状态脱节。 */
            arb_record_write((uint8_t)i, 0, now);

            char line[112];
            snprintf(line, sizeof(line), "⚠️ 继电器 %d 吸合超过 %d 秒，已强制断开",
                     i + 1, CONFIG_RELAY_MAX_ON_SEC);
            ESP_LOGW(TAG, "%s", line);
            task_notify(line);
        }

        /* 温度整轮只读一次：所有条件任务共用同一个值，
           不会出现「这条任务觉得达标、那条任务觉得没达标」。 */
        float temp = 0.0f;
        bool temp_ok = (sensor_read_temperature(&temp) == ESP_OK);

        /* ---- 阶段 1：收集（持锁，只动内存，不碰硬件、不写 NVS、不发通知） ---- */
        arb_reset();
        s_pending_count = 0;

        task_lock();
        for (int i = task_slot_count() - 1; i >= 0; i--) {
            task_t *t = task_slot(i);
            if (t == NULL) {
                continue;
            }
            switch ((task_type_t)t->type) {
            case TASK_TYPE_TIMER:
                collect_timer(t, now);
                break;
            case TASK_TYPE_COND:
                collect_cond(t, now, temp, temp_ok);
                break;
            case TASK_TYPE_FLOW:
                collect_flow(t, now, temp, temp_ok);
                break;
            default:
                break;
            }
        }
        task_unlock();

        /* ---- 阶段 2：仲裁（不持锁，纯计算） ---- */
        uint8_t cur[ARB_RES_COUNT];
        cur[ARB_RES_RELAY_1] = relay_get(RELAY_1) ? 1 : 0;
        cur[ARB_RES_RELAY_2] = relay_get(RELAY_2) ? 1 : 0;
        cur[ARB_RES_BACKLIGHT] = bsp_backlight_get_duty();

        arb_decision_t dec[ARB_RES_COUNT];
        arb_resolve(now, cur, dec);

        /* ---- 阶段 3：执行（不持锁，动硬件、发通知） ---- */
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            if (dec[r].apply) {
                apply_decision(&dec[r], now);
            }
        }
        /* 提醒不占资源，不参与仲裁，一定执行 */
        for (int i = 0; i < arb_count(); i++) {
            const arb_intent_t *in = arb_intent_at(i);
            if (in == NULL || in->res != ARB_RES_NONE) {
                continue;
            }
            char title[TASK_TITLE_MAX];
            if (!task_title_of(in->task_id, title, sizeof(title))) {
                snprintf(title, sizeof(title), "?");
            }
            char line[112];
            snprintf(line, sizeof(line), "⚡ 任务「%s」：该做了", title);
            ESP_LOGI(TAG, "%s", line);
            task_notify(line);
        }
        report_conflicts(dec);

        /* ---- 阶段 4：落状态（持锁） ---- */
        task_lock();
        for (int i = 0; i < s_pending_count; i++) {
            pending_t *p = &s_pending[i];

            /* 找活表里那一条（快照只是拿来算的，改状态要改活表） */
            task_t *t = NULL;
            for (int j = 0; j < task_slot_count(); j++) {
                task_t *cand = task_slot(j);
                if (cand != NULL && cand->id == p->task_id) {
                    t = cand;
                    break;
                }
            }
            if (t == NULL) {
                continue; /* 任务已经被删了（web 那边删的） */
            }

            /* 赢没赢：它要的至少一个资源归它了就算赢 */
            bool won = arb_task_won(p->task_id, dec);
            p->outcome = won ? PEND_WON : PEND_LOST;

            if (won) {
                apply_won(t, p, now);
            } else {
                apply_lost(t, p, now);
            }

            /* 一次性任务：赢了才撤；输的留在任务栏里标成失败，并告诉用户 */
            if (p->once) {
                if (won) {
                    note_push(NOTE_DONE, t->title);
                    task_delete_deferred(p->task_id);
                } else {
                    note_push(NOTE_NOT_DONE, t->title);
                }
            }
        }
        task_unlock();
        s_pending_count = 0;

        /* ---- 阶段 5：落盘 + 发通知（都不持锁） ---- */
        task_flush_pending();
        note_flush();

        /* 栈水位：调度线程会写 NVS（flash 驱动那条路径吃栈），
           定期报一下余量 —— 栈不够的话，出事之前就能看见。 */
        if (s_round % 60 == 0) {
            UBaseType_t left = uxTaskGetStackHighWaterMark(s_tick_task);
            ESP_LOGI(TAG, "调度任务栈余量：%u 字节（共 %u）", (unsigned)left,
                     (unsigned)SCHED_STACK);
        }

        vTaskDelay(pdMS_TO_TICKS(TICK_PERIOD_MS));
    }
}


esp_err_t task_init(void)
{
    ESP_LOGI(TAG, "任务模块初始化");

    /* 锁要先建好：任务表从这一刻起会被三个线程碰 */
    task_lock_init();

    int max = 0;
    task_t *table = task_table(&max);
    int count = 0;
    esp_err_t err = task_store_load(table, max, &count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读任务表失败：%s", esp_err_to_name(err));
        return err;
    }
    task_loaded(count);
    task_flush_pending(); /* 加载时丢掉的老需求，从 NVS 里也删掉 */

    BaseType_t ret = xTaskCreate(tick_task, "task_tick", SCHED_STACK, NULL, SCHED_PRIO,
                                 &s_tick_task);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "创建调度任务失败");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "调度任务已起，恢复 %d 条任务", count);
    ESP_LOGI(TAG, "调度任务栈余量：%u 字节（共 %u）",
             (unsigned)uxTaskGetStackHighWaterMark(s_tick_task), (unsigned)SCHED_STACK);

    return ESP_OK;
}
