/**
 * @file arb.c
 * @brief 资源仲裁：多个任务抢同一个输出时，谁赢、谁让。
 *
 * 为什么需要它：设备上能被任务改写的输出只有三个（两路继电器 + 背光），
 * 任务却有十五条。两条任务同时要动同一路继电器时，如果「谁后扫描到谁执行」，
 * 结果就取决于任务在表里的位置 —— 删一条、重启一次，行为可能就变了。
 * 用户看到的是「有时候开有时候关」，完全没法预期。
 *
 * 所以改成**两段式**（跟 PLC 的扫描周期一个思路）：
 *   1. 收集：这一秒里所有到期的任务，各自带一个「我要动哪个资源、动成什么值」
 *      的意图（arb_intent_t）。收集阶段只动内存，不碰硬件。
 *   2. 仲裁：同一个资源上的多个意图，按固定规则挑出一个赢家，其余让开。
 *   3. 执行：只执行赢家。
 *
 * 仲裁规则（依次应用）：
 *   - **强序**：按 (需求组号, 任务编号) 比 —— **最后说的那个赢**。
 *     组号单调递增，说得越晚组号越大。结果与任务在表里的位置无关，
 *     重启后也一样，也跟扫描快慢无关。
 *   - **幂等**：目标值跟资源当前值一样 → 不用动（不重复动作，也不写 flash）。
 *   - **熔断**：一段时间里同一资源反复翻转 → 冻结它，别再打摆。
 *
 * 输家怎么退场（arb_drop_on_conflict）：**一次性任务删，循环任务留**。
 * 一次性任务被顶掉就永远执行不了了（没有「下一次」）；循环任务只是这一轮
 * 让给后说的，下一轮到点/条件再满足时照常参与 —— 删了就等于用户改一次
 * 主意就丢掉一条老需求。
 *
 * 这个文件是**纯逻辑**：不碰硬件、不碰 FreeRTOS、不碰 NVS，
 * 所以能在主机上做单元测试（见 test/）。
 */
#include "taskmgr.h"

#include <stdio.h>
#include <string.h>

#include "arb.h"

/* ---------------------------------------------------------------- 资源账本 */

/**
 * @brief 一个输出资源的状态。
 *
 * 只存在 RAM 里，**不落盘、不进 task_t** ——
 * task_commit 每执行一次任务就写一次 NVS，仲裁状态跟着落盘等于每秒烧一次 flash。
 */
typedef struct {
    uint8_t last_value;   /**< 上次写入的值（用来数翻转） */
    uint8_t has_value;    /**< 是否已经知道初值 */
    uint8_t flips;        /**< 翻转窗口内翻了几次 */
    uint8_t frozen;       /**< 1 = 已熔断冻结 */
    int64_t flip_since;   /**< 翻转窗口的起点 */
    int64_t frozen_at;    /**< 冻结的时刻 */
    uint32_t owner_group; /**< 最后一次写它的是哪个需求组（0 = 没人） */
    int64_t last_write_at;/**< 上次写入的时刻 */
} arb_res_state_t;

static arb_res_state_t s_res[ARB_RES_COUNT];

/* ---------------------------------------------------------------- 意图表 */

/** 这一轮收集到的意图。 */
static arb_intent_t s_intents[ARB_INTENT_MAX];
static int s_intent_count;

/* ---------------------------------------------------------------- 工具 */

/** 资源的名字（给用户看的）。 */
const char *arb_res_name(uint8_t res)
{
    switch (res) {
    case ARB_RES_RELAY_1:
        return "继电器 1";
    case ARB_RES_RELAY_2:
        return "继电器 2";
    case ARB_RES_BACKLIGHT:
        return "背光";
    default:
        return "未知资源";
    }
}

/** 一个动作会动到哪些资源。 */
static bool action_touches(const task_action_t *a, uint8_t res)
{
    switch (a->act) {
    case TASK_ACT_RELAY:
        if (res == ARB_RES_RELAY_1) {
            return a->relay_ch == RELAY_CH_ALL || a->relay_ch == 1;
        }
        if (res == ARB_RES_RELAY_2) {
            return a->relay_ch == RELAY_CH_ALL || a->relay_ch == 2;
        }
        return false;
    case TASK_ACT_BACKLIGHT:
        return res == ARB_RES_BACKLIGHT;
    default:
        return false; /* 提醒不碰硬件，没有资源冲突 */
    }
}

/** 一个任务会动到哪些资源（流程任务看每一步）。 */
bool arb_task_touches(const task_t *t, uint8_t res)
{
    if (t == NULL) {
        return false;
    }
    if (t->type == TASK_TYPE_FLOW) {
        for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
            if (action_touches(&t->steps[i].act, res)) {
                return true;
            }
        }
        return false;
    }
    return action_touches(&t->action, res);
}

/**
 * @brief 一个动作在某个资源上要的值。
 *
 * @param out 输出：继电器 0/1、背光 0~100
 * @return true = 这个动作要动这个资源，值说得准；false = 不动它 / 说不准
 */
static bool action_value(const task_action_t *a, uint8_t res, uint8_t *out)
{
    switch (a->act) {
    case TASK_ACT_RELAY:
        if (res == ARB_RES_RELAY_1) {
            if (a->relay_ch != RELAY_CH_ALL && a->relay_ch != 1) {
                return false;
            }
            *out = a->relay_on ? 1 : 0;
            return true;
        }
        if (res == ARB_RES_RELAY_2) {
            if (a->relay_ch != RELAY_CH_ALL && a->relay_ch != 2) {
                return false;
            }
            *out = a->relay_on ? 1 : 0;
            return true;
        }
        return false;
    case TASK_ACT_BACKLIGHT:
        if (res != ARB_RES_BACKLIGHT) {
            return false;
        }
        int duty = a->duty;
        if (duty < 0) {
            duty = 0;
        } else if (duty > 100) {
            duty = 100;
        }
        *out = (uint8_t)duty;
        return true;
    default:
        return false;
    }
}

/**
 * @brief 一条任务在某个资源上要的值。
 *
 * @return true = 说得准；false = 说不准（流程任务每一步可能不一样）
 */
static bool task_value_on(const task_t *t, uint8_t res, uint8_t *out)
{
    if (t == NULL) {
        return false;
    }
    if (t->type != TASK_TYPE_FLOW) {
        return action_value(&t->action, res, out);
    }
    bool found = false;
    for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
        uint8_t v;
        if (!action_value(&t->steps[i].act, res, &v)) {
            continue;
        }
        if (!found) {
            *out = v;
            found = true;
        } else if (v != *out) {
            return false; /* 步与步要的值不一样 → 说不准 */
        }
    }
    return found;
}

/* ---------------------------------------------------------------- 收集 */

/** 清空意图表。每轮收集开始前调一次。 */
void arb_reset(void)
{
    s_intent_count = 0;
}

/**
 * @brief 收一条意图。
 *
 * @return 0 = 收下了；-1 = 意图表满了（这一条被丢掉，调用方要打日志）
 */
int arb_push(const arb_intent_t *in)
{
    if (in == NULL) {
        return -1;
    }
    if (s_intent_count >= ARB_INTENT_MAX) {
        return -1;
    }
    s_intents[s_intent_count++] = *in;
    return 0;
}

/** 这一轮收了几条意图。 */
int arb_count(void)
{
    return s_intent_count;
}

/** 意图表还剩几个空位。 */
int arb_free_slots(void)
{
    return ARB_INTENT_MAX - s_intent_count;
}

/** 取第 i 条意图（i 从 0 起）。 */
const arb_intent_t *arb_intent_at(int i)
{
    if (i < 0 || i >= s_intent_count) {
        return NULL;
    }
    return &s_intents[i];
}

/* ---------------------------------------------------------------- 仲裁 */

/**
 * @brief 两个意图谁赢。
 *
 * 依次比：**需求组号 → 任务编号**。
 *
 * 组号单调递增，所以「后说的需求」组号更大 → 它赢。
 * 同一个需求里的两条规则（比如「低于25开」「高于28关」）组号相同，
 * 落到任务编号上 —— 编号也是单调递增的，后建的赢。
 *
 * **不看触发时刻**：触发时刻是「什么时候轮到它」，不是「谁说的」。
 * 条件任务触发时刻 = 当场那一秒，定时任务触发时刻 = 排好的那一刻，
 * 两者相差几秒完全看扫描的节奏 —— 拿它当主键，会出现「老任务赢、
 * 用户刚建的新任务被删掉」这种反直觉的结果。规则得是**说出来的先后**，
 * 跟扫描快慢无关。
 */
static bool intent_beats(const arb_intent_t *a, const arb_intent_t *b)
{
    if (a->group_id != b->group_id) {
        return a->group_id > b->group_id;
    }
    return a->task_id > b->task_id;
}

/**
 * @brief 这条任务这一轮抢到了没有？
 *
 * 抢到的定义：它要的**至少一个**资源归它了。
 * 「提醒」没有资源，永远算抢到。
 *
 * 输家的状态怎么走，由调用方决定（见 task_sched.c 的 apply_lost）——
 * 定时任务算「这一轮没成」，条件任务和流程任务继续等。
 *
 * @param task_id 任务编号
 * @param dec     arb_resolve() 的决策表
 */
bool arb_task_won(uint32_t task_id, const arb_decision_t *dec)
{
    for (int i = 0; i < s_intent_count; i++) {
        const arb_intent_t *in = &s_intents[i];
        if (in->task_id != task_id) {
            continue;
        }
        /* 提醒不占资源，永远算赢 */
        if (in->res == ARB_RES_NONE) {
            return true;
        }
        /* 注意：看的是「赢家是谁」，不是「有没有真的动」——
           赢家和当前值一样时会被幂等跳过（没什么要改的），
           但它确实赢了，状态该照常推进，不能当成输家。 */
        if (in->res < ARB_RES_COUNT && dec[in->res].task_id == task_id) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 仲裁：每个资源挑出一个赢家。
 *
 * @param now 现在（epoch 秒）
 * @param cur 各资源当前的值（继电器 0/1、背光 0~100；调用方填）
 * @param out 决策表（ARB_RES_COUNT 项）
 * @return 有几个资源真的要动
 */
int arb_resolve(int64_t now, const uint8_t *cur, arb_decision_t *out)
{
    int n = 0;

    for (int r = 0; r < ARB_RES_COUNT; r++) {
        out[r].apply = 0;
        out[r].skip = ARB_SKIP_NONE;
        out[r].res = (uint8_t)r;
        out[r].value = 0;
        out[r].task_id = 0;
        out[r].group_id = 0;

        arb_res_state_t *s = &s_res[r];

        /* 刚知道这个资源当前是多少（第一次用它） */
        if (!s->has_value) {
            s->has_value = 1;
            s->last_value = (cur != NULL) ? cur[r] : 0;
        }

        /* 熔断了？到冷却时间就放开 */
        if (s->frozen) {
            if (now - s->frozen_at >= ARB_FREEZE_SEC) {
                s->frozen = 0;
                s->flips = 0;
                s->flip_since = now;
            } else {
                out[r].skip = ARB_SKIP_FROZEN;
                continue;
            }
        }

        /* 找这个资源上的赢家 */
        const arb_intent_t *best = NULL;
        for (int i = 0; i < s_intent_count; i++) {
            if (s_intents[i].res != (uint8_t)r) {
                continue;
            }
            if (best == NULL || intent_beats(&s_intents[i], best)) {
                best = &s_intents[i];
            }
        }
        if (best == NULL) {
            continue; /* 这一轮没人要动这个资源 */
        }

        out[r].task_id = best->task_id;
        out[r].group_id = best->group_id;
        out[r].due_at = best->due_at;
        out[r].value = best->value;

        /* 幂等：值没变就别动（也不写 flash） */
        if (cur != NULL && cur[r] == best->value) {
            out[r].skip = ARB_SKIP_SAME;
            continue;
        }

        out[r].apply = 1;
        n++;
    }
    return n;
}

/**
 * @brief 记一次真实写入（更新翻转计数与熔断状态）。
 *
 * 只统计**真的翻了**的情况：写了个不一样的值才算一次翻转。
 * 连续写同一个值不算 —— 那样只是重复下发，不会打摆。
 *
 * @return true = 刚刚触发了熔断（调用方要通知用户）
 */
bool arb_record_write(uint8_t res, uint8_t value, int64_t now)
{
    if (res >= ARB_RES_COUNT) {
        return false;
    }
    arb_res_state_t *s = &s_res[res];

    if (!s->has_value) {
        s->has_value = 1;
        s->last_value = value;
        return false;
    }
    if (value == s->last_value) {
        return false; /* 没变，不算翻转 */
    }

    if (now - s->flip_since > ARB_FLIP_WINDOW_SEC) {
        s->flip_since = now;
        s->flips = 0;
    }
    s->flips++;
    s->last_value = value;
    s->owner_group = 0; /* 归属由调用方在 arb_note_owner 里补 */
    s->last_write_at = now;

    if (s->flips >= ARB_FLIP_MAX && !s->frozen) {
        s->frozen = 1;
        s->frozen_at = now;
        return true;
    }
    return false;
}

/** 记下「这次是哪个需求组写的」。 */
void arb_note_owner(uint8_t res, uint32_t group_id, int64_t now)
{
    if (res >= ARB_RES_COUNT) {
        return;
    }
    s_res[res].owner_group = group_id;
    s_res[res].last_write_at = now;
}

/** 某个资源是不是被熔断了。 */
bool arb_frozen(uint8_t res)
{
    if (res >= ARB_RES_COUNT) {
        return false;
    }
    return s_res[res].frozen != 0;
}

/** 把所有资源解冻（改任务、删任务时调 —— 冲突的根源可能已经没了）。 */
void arb_unfreeze_all(void)
{
    for (int r = 0; r < ARB_RES_COUNT; r++) {
        s_res[r].frozen = 0;
        s_res[r].flips = 0;
        s_res[r].flip_since = 0;
        /* 连「当前值是多少」也忘掉 —— 下次仲裁时按实际读数重新认 */
        s_res[r].has_value = 0;
    }
}

/* ---------------------------------------------------------------- 配置期冲突 */

/**
 * @brief 任务最早会在哪一分钟触发。
 *
 * @return 0~1439 = 一天里的第几分钟；-1 = 全天候（每隔一段时间就触发一次，
 *         什么时候都可能跟人撞）
 */
static int task_fire_minute(const task_t *t)
{
    if (t->daily_hour != 0xFF) {
        return t->daily_hour * 60 + t->daily_min;
    }
    if (t->type == TASK_TYPE_TIMER && t->period_sec > 0) {
        return -1; /* 「每隔 N 分钟」—— 全天候 */
    }
    if (t->due_at > 0) {
        return (int)(((t->due_at + TASK_TZ_OFFSET_SEC) / 60) % 1440);
    }
    return -1;
}

/**
 * @brief 一次性任务的到期时刻（没有就返回 0）。
 *
 * 「今天 09:00 一次」和「明天 09:00 一次」**时刻一样、日子不同** ——
 * 只比「第几分钟」会漏判，所以一次性任务要比完整的到期时刻。
 */
static int64_t task_oneshot_due(const task_t *t)
{
    if (t->daily_hour != 0xFF) {
        return 0; /* 「每天几点」是循环的，不是某一天 */
    }
    if (t->type != TASK_TYPE_TIMER && t->type != TASK_TYPE_FLOW) {
        return 0;
    }
    if (t->period_sec > 0) {
        return 0; /* 周期任务 —— 全天候 */
    }
    return (t->due_at > 0) ? t->due_at : 0;
}

/**
 * @brief 两条条件任务的阈值区间有没有重叠。
 *
 * 「高于 28 才做」和「低于 25 才做」—— 中间 25~28 度谁都不做，不冲突，
 * 这正是恒温器的两条规则，不该被当成打架。
 * 「高于 28」和「高于 26」—— 26.5 度时两条都成立，会打架。
 */
static bool cond_overlap(const task_t *a, const task_t *b)
{
    if (a->cond_above && b->cond_above) {
        return true; /* 都「高于」→ 总有同时成立的时候 */
    }
    if (!a->cond_above && !b->cond_above) {
        return true; /* 都「低于」→ 同上 */
    }
    if (a->cond_above) {
        /* a: 高于 Ta，b: 低于 Tb → 存在同时成立的值 iff Ta < Tb */
        return a->cond_temp < b->cond_temp;
    }
    return b->cond_temp < a->cond_temp;
}

/**
 * @brief 两条任务会不会抢同一个输出。
 *
 * 判「冲突」要同时满足三件事：
 *   1. 动的是同一个输出；
 *   2. **要的值不一样**（都「打开继电器1」不叫打架 —— 那是一件事）；
 *   3. **有可能同时发生**。
 *
 * 第 3 条分两类看：
 *   - 都是「固定时刻」类（定时、流程）：比时刻会不会对上。
 *   - 都是「随时」类（条件）：比阈值区间会不会重叠。
 *   - 一类一个：**会不会撞上说不准**（条件任务只在温度越线的那一秒触发，
 *     定时任务只在 18:00:00 触发，两者撞上的概率极低）——
 *     这种不在配置期下结论，等运行时真撞上了再按仲裁结果处理。
 *
 * @return true = 会抢
 */
bool arb_tasks_conflict(const task_t *a, const task_t *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    if (a->group_id == b->group_id) {
        return false; /* 同一条需求的几个分支，不算互相打架 */
    }

    bool a_cond = (a->type == TASK_TYPE_COND);
    bool b_cond = (b->type == TASK_TYPE_COND);

    if (a_cond != b_cond) {
        return false; /* 一固定一时机 —— 说不准会不会撞，运行时再判 */
    }

    if (a_cond) {
        if (!cond_overlap(a, b)) {
            return false;
        }
    } else {
        /* 两个都是「只此一次」：比完整的到期时刻 ——
           「今天09:00一次」和「明天09:00一次」时刻一样但不是同一天，不算撞。 */
        int64_t da = task_oneshot_due(a);
        int64_t db = task_oneshot_due(b);
        if (da > 0 && db > 0) {
            int64_t diff = (da > db) ? (da - db) : (db - da);
            if (diff > 60) {
                return false; /* 差超过一分钟，撞不上 */
            }
        } else {
            int ma = task_fire_minute(a);
            int mb = task_fire_minute(b);
            if (ma >= 0 && mb >= 0 && ma != mb) {
                return false; /* 不同的分钟，撞不上 */
            }
            /* 有一个是全天候周期任务 → 撞 */
        }
    }

    for (int r = 0; r < ARB_RES_COUNT; r++) {
        if (!arb_task_touches(a, (uint8_t)r) || !arb_task_touches(b, (uint8_t)r)) {
            continue;
        }
        uint8_t va;
        uint8_t vb;
        if (!task_value_on(a, (uint8_t)r, &va) || !task_value_on(b, (uint8_t)r, &vb)) {
            return true; /* 说不准要的是哪个值 → 保守当成冲突 */
        }
        if (va != vb) {
            return true; /* 一开一关 = 真打架 */
        }
    }
    return false;
}

/**
 * @brief 找出会跟新任务抢同一个输出的既有任务。
 *
 * 在**建任务的当下**查 —— 用户刚说了一句就告诉他「这条跟那条打架」，
 * 比等几分钟真的打起来再解释强得多。
 *
 * @param new_task 新任务
 * @param table    既有任务表（调用方持有锁）
 * @param count    表里的条数
 * @param out      输出：冲突任务的标题（可传 NULL）
 * @param out_len  输出缓冲长度
 * @param out_res  输出：冲突的是哪个资源（可传 NULL）
 * @return 冲突任务的编号；没有冲突返回 0
 */
uint32_t arb_find_conflict(const task_t *new_task, const task_t *table, int count,
                           char *out, size_t out_len, int *out_res)
{
    if (new_task == NULL || table == NULL) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (!arb_tasks_conflict(new_task, &table[i])) {
            continue;
        }
        /* 找出具体撞的是哪个资源，好告诉用户 */
        int res = -1;
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            if (arb_task_touches(new_task, (uint8_t)r) &&
                arb_task_touches(&table[i], (uint8_t)r)) {
                res = r;
                break;
            }
        }
        if (out != NULL && out_len > 0) {
            snprintf(out, out_len, "%s", table[i].title);
        }
        if (out_res != NULL) {
            *out_res = res;
        }
        return table[i].id;
    }
    return 0;
}

/**
 * @brief 找出跟新任务冲突、而且是**更早说的**那几条（= 会被新任务顶掉的）。
 *
 * 「更早说的」= 需求组号更小。组号单调递增，所以新任务（刚建的）组号最大，
 * 它就是这一轮说了算的那个，被顶掉的都是它之前说的。
 */
int arb_find_older_conflicts(const task_t *new_task, const task_t *table, int count,
                             uint32_t *out_ids, int max_ids)
{
    if (new_task == NULL || table == NULL || out_ids == NULL || max_ids <= 0) {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < count && n < max_ids; i++) {
        if (table[i].group_id >= new_task->group_id) {
            continue; /* 同一组，或者比新任务还晚说 —— 都不该被顶掉 */
        }
        if (!arb_tasks_conflict(new_task, &table[i])) {
            continue;
        }
        out_ids[n++] = table[i].id;
    }
    return n;
}

/**
 * @brief 冲突输了之后，这条任务要不要删掉。
 *
 * 规矩只有一条：**一次性任务删，循环任务留。**
 *
 *   - 一次性任务（到点只做一次的定时、只走一遍的流程）→ 删。
 *     它没有「下一次」了，这一轮被顶掉就永远执行不了，留着是僵尸。
 *   - 循环任务（周期定时、每天定时、条件任务、循环流程）→ 留。
 *     这一轮让给后说的，下一轮到点/条件再满足时照常参与。
 *
 * 循环任务留着不是心软 —— 冲突是「两个任务要的值不一样」，后说的赢；
 * 但后说的那条也可能被删、被改、被暂停，旧的那条得还在原地等着。
 * 删了就等于用户改一次主意就丢掉一条老需求。
 */
bool arb_drop_on_conflict(const task_t *t)
{
    if (t == NULL) {
        return false;
    }
    /* 循环任务一律留着 */
    if (!task_is_once(t)) {
        return false;
    }
    /* task_is_once() 把流程任务一律当成一次性的；「每天几点」的流程其实是
       循环的（明天还要走一遍），这里按 collect_flow() 的口径补齐 —— 否则
       每天跑的流程输一次就被删掉了。 */
    if (t->type == TASK_TYPE_FLOW && t->daily_hour != 0xFF) {
        return false;
    }
    return true;
}

/**
 * @brief 这条任务这一轮的结果。
 *
 * 分四种：
 *   - WON：它要的至少一个资源归它了；
 *   - SAME：某个资源输给了别人，但**要的值一样** —— 两条任务说的其实是一件事，
 *           算它做成了（否则「两条都开继电器」会平白删掉一条）；
 *   - LOST：输掉的资源上要的值**不一样** —— 真打架，输的要退场；
 *   - BLOCKED：资源被熔断冻结了，谁都没动 —— 状态不推进，下一轮再来。
 */
arb_result_t arb_task_result(uint32_t task_id, const arb_decision_t *dec,
                              uint8_t *out_res, uint32_t *out_winner)
{
    bool has_intent = false;
    bool won_res = false;
    bool lost_diff = false;
    uint8_t lost_res = 0;
    uint32_t winner = 0;

    for (int i = 0; i < s_intent_count; i++) {
        const arb_intent_t *in = &s_intents[i];
        if (in->task_id != task_id) {
            continue;
        }
        has_intent = true;
        if (in->res == ARB_RES_NONE) {
            return ARB_RESULT_WON; /* 提醒不占资源，永远算赢 */
        }
        if (in->res >= ARB_RES_COUNT || dec == NULL) {
            continue;
        }
        const arb_decision_t *d = &dec[in->res];
        if (d->task_id == task_id) {
            won_res = true;
            continue;
        }
        if (d->skip == ARB_SKIP_FROZEN) {
            return ARB_RESULT_BLOCKED; /* 熔断挡着，谁都没动 */
        }
        if (d->task_id == 0) {
            continue; /* 这个资源没人要（不该发生） */
        }
        if (d->value != in->value) {
            /* 要的值不一样 = 真打架。记下第一个这样的资源，提示里要用。 */
            if (!lost_diff) {
                lost_res = in->res;
                winner = d->task_id;
            }
            lost_diff = true;
        }
    }

    if (won_res) {
        return ARB_RESULT_WON;
    }
    if (!has_intent) {
        return ARB_RESULT_BLOCKED; /* 这一轮它什么都没要 —— 别动它的状态 */
    }
    if (lost_diff) {
        if (out_res != NULL) {
            *out_res = lost_res;
        }
        if (out_winner != NULL) {
            *out_winner = winner;
        }
        return ARB_RESULT_LOST;
    }
    return ARB_RESULT_SAME; /* 跟赢家要的是同一个值 */
}

/**
 * @brief 这条任务会不会把某个资源改成跟 value 不一样的值。
 *
 * 给「用户手动操作」用：手动把继电器 1 设成通电之后，要判断任务栏里
 * 哪些任务会把它改回去 —— 那些任务得暂停，否则用户刚点完，下一秒就被
 * 任务抢回去了。
 *
 * 「也要通电」的任务不算（值一样，不冲突）；不碰这个资源的也不算。
 * 流程任务看每一步：只要有**任何一步**要的值跟 value 不同就算 ——
 * 「开灯→等1分钟→关灯」这种迟早会把用户手动设的状态改掉。
 *
 * @param t     任务
 * @param res   arb_res_id_t
 * @param value 手动设的值（继电器 0/1，背光 0~100）
 */
bool arb_task_opposes(const task_t *t, uint8_t res, uint8_t value)
{
    if (t == NULL) {
        return false;
    }
    if (t->type != TASK_TYPE_FLOW) {
        uint8_t v;
        return action_value(&t->action, res, &v) && v != value;
    }
    for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
        uint8_t v;
        if (action_value(&t->steps[i].act, res, &v) && v != value) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 两条任务会不会「互相打架」—— 动同一硬件、要相反的值。
 *
 * 比 `arb_tasks_conflict()` 宽：那个还要比时间（条件×定时判不出来就放弃），
 * 这个**只问「会不会抢」**。给 UI 用：用户看到两条任务都在动同一路继电器、
 * 还要相反的值，就该知道这里有隐患 —— 眼睛变红。
 *
 * 同一条需求底下的几条规则不算（那是「低于25度开、高于28度关」这种
 * 恒温器的两个分支，本来就靠阈值分开，不该报冲突）。
 *
 * @param a 任务 a
 * @param b 任务 b
 */
bool arb_tasks_oppose(const task_t *a, const task_t *b)
{
    return arb_tasks_oppose_res(a, b, NULL);
}

bool arb_tasks_oppose_res(const task_t *a, const task_t *b, uint8_t *out_res)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    if (a->group_id == b->group_id) {
        return false; /* 同一条需求的分支，不算打架 */
    }
    for (int r = 0; r < ARB_RES_COUNT; r++) {
        if (!arb_task_touches(a, (uint8_t)r) || !arb_task_touches(b, (uint8_t)r)) {
            continue;
        }
        uint8_t va;
        uint8_t vb;
        if (!task_value_on(a, (uint8_t)r, &va) || !task_value_on(b, (uint8_t)r, &vb) ||
            va != vb) {
            /* 说不准要的是哪个值（保守当成会打架），或者一开一关 = 会抢 */
            if (out_res != NULL) {
                *out_res = (uint8_t)r;
            }
            return true;
        }
    }
    return false;
}
