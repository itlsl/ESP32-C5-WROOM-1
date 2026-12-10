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
 *   - 定时任务：一次性 → **删掉**（它永远执行不了，留着是僵尸）；
 *     周期的 → 保留，这一轮不执行，重排下一次。
 *     **不会过一会儿又反过来执行把赢家的动作 undone 掉**。
 *   - 条件任务 → **删掉**（后说的说了算，让位）。
 *   - 流程任务 → 保留，停在当前步不动，跟「这一步的条件没满足」一样等。
 *
 * 跟赢家要的是**同一个值**的两条任务不算打架（说的其实是一件事），
 * 都算它做成了 —— 不能平白删掉一条。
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
    NOTE_CONFLICT,    /**< 冲突：输的那条被删了 */
    NOTE_CONFLICT_KEEP/**< 冲突：输的那条留着（这一轮不执行） */
} note_kind_t;

/**
 * @brief 一条待发通知。
 *
 * 只存标题，不存整句话 —— 整句话是现成拼的，存下来要 380 多字节；
 * 标题 48 字节就够，重建时再拼。
 */
typedef struct {
    uint8_t kind;     /**< note_kind_t */
    uint8_t res;      /**< 撞的是哪个输出 */
    char title[TASK_TITLE_MAX];  /**< 输的那条 */
    char title2[TASK_TITLE_MAX]; /**< 赢的那条 */
} note_t;

/** 一轮最多攒几条通知（超了就丢最旧的，并打日志）。 */
#define NOTE_MAX 6

/** 通知正文的最长字节数。 */
#define NOTE_TEXT_MAX 384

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
    n->res = 0;
    n->title2[0] = '\0';
    snprintf(n->title, sizeof(n->title), "%s", title ? title : "");
    s_note_count++;
}

/**
 * @brief 攒一条「冲突了」的提示。
 *
 * @param loser  输的那条
 * @param winner 赢的那条
 * @param res    撞的是哪个输出
 * @param dropped 输的那条是不是被删了
 */
static void note_push_conflict(const char *loser, const char *winner, uint8_t res, bool dropped)
{
    if (s_note_count >= NOTE_MAX) {
        note_push(dropped ? NOTE_CONFLICT : NOTE_CONFLICT_KEEP, loser);
        note_t *n = &s_notes[(s_note_head + s_note_count - 1) % NOTE_MAX];
        n->res = res;
        snprintf(n->title2, sizeof(n->title2), "%s", winner ? winner : "");
        return;
    }
    note_t *n = &s_notes[(s_note_head + s_note_count) % NOTE_MAX];
    n->kind = dropped ? NOTE_CONFLICT : NOTE_CONFLICT_KEEP;
    n->res = res;
    snprintf(n->title, sizeof(n->title), "%s", loser ? loser : "");
    snprintf(n->title2, sizeof(n->title2), "%s", winner ? winner : "");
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
                     "注意：任务「%s」错过了执行时间", n->title);
        } else if (n->kind == NOTE_DONE) {
            snprintf(line, sizeof(line),
                     "任务「%s」已执行完", n->title);
        } else {
            /* 冲突：话术跟配置期用同一个函数拼，用户看到的规则才一致 */
            task_conflict_text(n->title, n->title2, n->res,
                               n->kind == NOTE_CONFLICT, line, sizeof(line));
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
    /**
     * @brief 流程任务**整个走完**了。
     *
     * 流程的「一次性」不是「执行了一步」—— 是「整串动作都做完了」。
     * 中途执行某一步不算完（那流程还在进行中，卡在下一步等条件）。
     */
    uint8_t finished;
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
    snprintf(line, sizeof(line), "注意：任务「%s」错过了执行时间（原定 %s，现在 %s）",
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
    /* 条件成立期间**每一轮都参与仲裁**，不做「做过一次就歇着」：
     *   - 歇着的话它不知道硬件被别的任务改了，赢家被删 / 暂停之后
     *     它醒不过来，用户看到的是「任务还在任务栏里，就是不动」。
     *   - 而「发现硬件不符就重新武装」更糟：两条冲突的条件任务会
     *     轮流独自参与、轮流赢，继电器每秒来回翻转（实测踩过）。
     * 每轮都参与 + 赢家幂等跳过（硬件已经是这个值就不动），状态自然稳定。 */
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
    /* 流程**不用** once 标记：once 的意思是「执行完就撤」，而流程是
     * 「整串动作走完才撤」—— 中途执行某一步不算完（它还在等下一步）。
     * 一次性流程走完之后由 apply_won() 置 finished，阶段 4 再撤。
     * 「每天几点」的流程是循环的，走完明天还要再来一遍，更不能撤。 */
    p.once = 0;
    pend_add(&p);
}

/* ---------------------------------------------------------------- 落状态 */

/**
 * @brief 赢家：硬件动作执行了，正常推进任务状态。
 *
 * @param t 任务（调用方持有锁）
 * @param p 这一轮的待办
 */
static void apply_won(task_t *t, pending_t *p, int64_t now)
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
            task_mark_save(t->id);
        }
        /* 条件成立期间它每一轮都会赢一次（硬件已经是这个值，幂等跳过）。
         * 状态每轮都一样，所以**不落盘** —— 每轮都写 NVS 就是每秒烧一次
         * flash。只有真的用完了执行次数上限才落盘。 */
        return;
    case TASK_TYPE_FLOW:
        t->cur_step++;
        if (t->cur_step >= t->step_count) {
            flow_finished(t, now, true);
            /* 整串动作都做完了 —— 一次性流程这时才撤（阶段 4 看这个标志）。
               中途执行某一步不算完，流程还在等下一步。 */
            p->finished = 1;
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
 * 输家退不退场，看它是什么任务：
 *   - 一次性定时任务 → **删**。它到点也执行不了（每次都被顶掉），
 *     留在任务栏里就是个永远执行不了的僵尸。
 *   - 循环定时任务   → **留**。这一轮不执行，下轮到点再说。
 *   - 条件任务       → **删**。后说的说了算，让位。
 *   - 流程任务       → **留**。停在当前这一步等条件。
 *
 * @param t 任务（调用方持有锁）
 * @param p 这一轮的待办
 * @return true = 这条任务该删掉了
 */
static bool apply_lost(task_t *t, const pending_t *p, int64_t now)
{
    /* 流程任务输了一步 → **卡在当前步等**，不删。
     * 流程还没走完，它有「下一步」；删了就等于中途夭折。
     * （配置期删旧流程是另一回事 —— 那是还没开始的新需求让位。） */
    if (p->type == TASK_TYPE_FLOW) {
        return false;
    }

    /* 输家是一次性任务就删（它没有下一次了），循环任务留着等下一轮。
     * 判据只有这一条，配置期（resolve_conflicts_locked）走的是同一个函数，
     * 所以「建任务时删掉的」和「跑起来输掉的」永远一致。 */
    if (arb_drop_on_conflict(t)) {
        return true;
    }

    /* 留着的循环任务：定时任务把到期时刻往后排（这一轮作废，下一轮再来）——
     * 不重排的话它下一秒又会来撞，把赢家的动作 undo 掉。
     * 排不出下一次就标完成。 */
    if (p->type == TASK_TYPE_TIMER) {
        if (p->next_due_at > 0) {
            t->due_at = p->next_due_at;
        } else {
            t->state = TASK_ST_DONE;
        }
        task_mark_save(t->id);
    } else if (p->type == TASK_TYPE_COND) {
        /* 条件任务让位：什么都不用改 —— 它下一轮还会来参与（见 collect_cond），
         * 赢家被删 / 暂停之后立刻就能接手。状态没变，不落盘：
         * 条件持续满足期间它每轮都来撞一次，每轮写 NVS 就是每秒烧一次 flash。
         * 冲突提示另有 60 秒限速。 */
    }
    /* 流程任务：让位时停在当前步不动，状态没变，不用落盘。 */
    return false;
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
        snprintf(line, sizeof(line), "- 任务「%s」：继电器 %d %s", title,
                 (int)d->res + 1, on ? "已打开" : "已关闭");
        break;
    }
    case ARB_RES_BACKLIGHT: {
        bsp_backlight_set_duty(d->value);
        snprintf(line, sizeof(line), "- 任务「%s」：背光已调到 %d%%", title,
                 (int)d->value);
        break;
    }
    default:
        return;
    }

    ESP_LOGI(TAG, "%s", line);
    /* 动作本身不往会话里发通知：用户只关心「我让它做的做完了」，
       那是 finish_once() 发的「已执行完」。继电器现在什么状态，网页和屏幕上看得到。
       一次任务执行会连着冒出「动作 + 完成 + 别的任务又把继电器拉回」好几条，太吵。 */

    if (arb_record_write(d->res, d->value, now)) {
        char frozen[112];
        snprintf(frozen, sizeof(frozen),
                 "注意：%s 反复开关（%d 秒内 %d 次），已暂停写入，%d 秒后恢复",
                 arb_res_name(d->res), ARB_FLIP_WINDOW_SEC, ARB_FLIP_MAX,
                 ARB_FREEZE_SEC);
        ESP_LOGE(TAG, "%s", frozen);
        task_notify(frozen);
    }
    arb_note_owner(d->res, d->group_id, now);
}

/**
 * @brief 告诉用户：这一轮有两条任务抢同一个资源，谁赢了、输的那条怎么办。
 *
 * 提示在阶段 4 攒起来（那儿才知道输的那条是被删了还是留着），
 * 阶段 5 统一发出去 —— 发通知不能拿着任务表的锁。
 *
 * 「输的那条留着」的情况会每秒撞一次，所以要限速；
 * 「输的那条被删了」只发生一次，不用限速。
 */

/** 调度轮数（每秒 +1）。用来给冲突提示限速。 */
static uint32_t s_round;

/** 每个输出上一次报冲突是第几轮（0 = 还没报过）。 */
static uint32_t s_last_notice[ARB_RES_COUNT];

/** 调度任务的句柄（用来查栈水位）。 */
static TaskHandle_t s_tick_task;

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
            snprintf(line, sizeof(line), "注意：继电器 %d 通电超 %d 秒，已强制断开",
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
            snprintf(line, sizeof(line), "- 任务「%s」：该做了", title);
            ESP_LOGI(TAG, "%s", line);
            task_notify(line);
        }

        /* ---- 阶段 4：落状态（持锁） ---- */
        task_lock();

        /* 赢家的标题先拷下来：一次性任务做完就会被撤掉，
         * 等输家那边要写「谁说了算」的时候已经查不到了。 */
        char win_title[ARB_RES_COUNT][TASK_TITLE_MAX];
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            win_title[r][0] = '\0';
            if (dec[r].task_id != 0) {
                task_title_of(dec[r].task_id, win_title[r], sizeof(win_title[r]));
            }
        }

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

            char loser_title[TASK_TITLE_MAX];
            snprintf(loser_title, sizeof(loser_title), "%s", t->title);

            /* 这一轮的结果：抢到了 / 跟赢家要同一个值 / 真输了 / 被熔断挡着 */
            uint8_t res = 0;
            uint32_t winner = 0;
            arb_result_t r = arb_task_result(p->task_id, dec, &res, &winner);
            p->outcome = (r == ARB_RESULT_LOST) ? PEND_LOST : PEND_WON;

            bool drop = false;
            if (r == ARB_RESULT_WON || r == ARB_RESULT_SAME) {
                apply_won(t, p, now);
            } else if (r == ARB_RESULT_LOST) {
                drop = apply_lost(t, p, now);
            } else {
                /* 熔断冻结中，谁都没动 —— 状态不推进，下一轮再来 */
                p->outcome = PEND_NONE;
            }

            /* 一次性任务：赢了才撤。
               流程任务走 `finished` 那条路 —— 它是「整串走完」才算完，
               执行了中间某一步不算（那流程还在进行中）。 */
            if (r == ARB_RESULT_WON && (p->once || p->finished)) {
                note_push(NOTE_DONE, t->title);
                task_delete_deferred(p->task_id);
                continue;
            }

            /* 输了：按规矩退场，并告诉用户「谁说了算、这条怎么办」 */
            if (r != ARB_RESULT_LOST) {
                continue;
            }
            char winner_title[TASK_TITLE_MAX];
            if (res < ARB_RES_COUNT && win_title[res][0] != '\0') {
                snprintf(winner_title, sizeof(winner_title), "%s", win_title[res]);
            } else if (!task_title_of(winner, winner_title, sizeof(winner_title))) {
                snprintf(winner_title, sizeof(winner_title), "?");
            }
            if (drop) {
                /* 输家是一次性任务 —— 删掉，只发生一次，不用限速 */
                note_push_conflict(loser_title, winner_title, res, true);
                task_delete_deferred(p->task_id);
            } else if (s_last_notice[res] == 0 ||
                       s_round - s_last_notice[res] >= CONFLICT_NOTICE_SEC) {
                /* 输家是循环任务 —— 留着等下一轮，每秒撞一次，限速 */
                s_last_notice[res] = s_round;
                note_push_conflict(loser_title, winner_title, res, false);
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
