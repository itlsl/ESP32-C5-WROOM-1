/**
 * @file arb.h
 * @brief 资源仲裁（arb.c）：多个任务抢同一个输出时的裁决规则。
 *
 * 设备上能被任务改写的输出只有三个：两路继电器 + 背光。任务却有十五条。
 * 两条任务同时要动同一路继电器时，如果不定规则，结果就取决于任务在表里的
 * 位置 —— 用户看到的是「有时候开有时候关」，没法预期。
 *
 * 这一层是纯逻辑：不碰硬件、不碰 FreeRTOS、不碰 NVS，
 * 所以能在主机上做单元测试（见 test/）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "taskmgr.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 能被任务改写的输出资源。
 *
 * 「提醒」不算资源 —— 它不碰硬件，没有冲突可言。
 */
typedef enum {
    ARB_RES_RELAY_1 = 0, /**< 继电器 1 */
    ARB_RES_RELAY_2,     /**< 继电器 2 */
    ARB_RES_BACKLIGHT,   /**< 屏幕背光 */
    ARB_RES_COUNT
} arb_res_id_t;

/** 「不占资源」的标记（提醒类动作）。 */
#define ARB_RES_NONE 0xFF

/**
 * @brief 意图表最多能收几条。
 *
 * 一条「开关全部继电器」的任务会占两条（继电器1、继电器2 各一条），
 * 所以上限是「任务条数 × 2 再加几」的余量。
 *
 * **必须按任务数算，不能写死** —— 写死会出现「意图表满了，后面的任务
 * 永远排不上队」：收集是固定顺序扫的，每轮都是前面那批先占满格子，
 * 「下一秒再试」是假的。而按任务数算就**永远不会满**（最坏情况正好装下）。
 */
#define ARB_INTENT_MAX (2 * CONFIG_TASK_MAX + 2)

/**
 * @brief 翻转熔断：多少秒内翻了几次就冻结。
 *
 * 继电器触点有寿命，来回打摆既烧触点又没意义
 * （多半是两条任务在互相顶）。冻结后不再接受写入，冷却完自动放开。
 */
#ifndef CONFIG_ARB_FLIP_WINDOW_SEC
#define CONFIG_ARB_FLIP_WINDOW_SEC 60
#endif
#define ARB_FLIP_WINDOW_SEC CONFIG_ARB_FLIP_WINDOW_SEC

#ifndef CONFIG_ARB_FLIP_MAX
#define CONFIG_ARB_FLIP_MAX 6
#endif
#define ARB_FLIP_MAX CONFIG_ARB_FLIP_MAX

/** 熔断后多久自动解除（秒）。 */
#ifndef CONFIG_ARB_FREEZE_SEC
#define CONFIG_ARB_FREEZE_SEC 300
#endif
#define ARB_FREEZE_SEC CONFIG_ARB_FREEZE_SEC

/** 一次「我要改某个资源」的意图。 */
typedef struct {
    uint32_t task_id;  /**< 谁提的 */
    uint32_t group_id; /**< 哪个需求提的（组号大的 = 后说的 = 它赢） */
    int64_t due_at;    /**< 触发时刻（只用于日志核对，**不参与**胜负判定） */
    uint8_t res;       /**< arb_res_id_t；ARB_RES_NONE = 不占资源 */
    uint8_t value;     /**< 目标值：继电器 0/1，背光 0~100 */
} arb_intent_t;

/** 仲裁的结果：一个资源最后由谁写。 */
typedef struct {
    uint8_t apply;  /**< 1 = 真的要动 */
    uint8_t res;    /**< arb_res_id_t */
    uint8_t value;  /**< 目标值 */
    uint8_t skip;   /**< arb_skip_t：没动的原因 */
    uint32_t task_id;
    uint32_t group_id;
    int64_t due_at;
} arb_decision_t;

/** 没动的原因。 */
typedef enum {
    ARB_SKIP_NONE = 0, /**< 没跳过 */
    ARB_SKIP_SAME,     /**< 值跟现在一样，不用动 */
    ARB_SKIP_FROZEN    /**< 熔断冻结中 */
} arb_skip_t;

/**
 * @brief 一条任务这一轮的结果。
 *
 * 「输」有两种，性质完全不同：
 *   - LOST   真打架：两条任务要的值不一样（一开一关）→ 输的那条要退场。
 *   - SAME   不打架：两条任务要的值一样（都开）→ 说的其实是一件事，
 *              谁先谁后无所谓，都算它做成了。
 */
typedef enum {
    ARB_RESULT_WON = 0, /**< 抢到了 */
    ARB_RESULT_SAME,    /**< 跟赢家要同一个值 —— 算它做成了 */
    ARB_RESULT_LOST,    /**< 真打架输了 */
    ARB_RESULT_BLOCKED  /**< 资源被熔断冻结，谁都没动 —— 下一轮再来 */
} arb_result_t;

/** 资源的名字（给用户看的）。 */
const char *arb_res_name(uint8_t res);

/** 清空意图表（每轮收集开始前调）。 */
void arb_reset(void);

/**
 * @brief 收一条意图。
 * @return 0 = 收下了；-1 = 意图表满了
 */
int arb_push(const arb_intent_t *in);

/** 这一轮收了几条意图。 */
int arb_count(void);

/**
 * @brief 意图表还剩几个空位。
 *
 * 推之前先看一眼 —— 一条「开关全部继电器」的任务要占两个位置，
 * 只剩一个的时候推第一条、第二条失败，就会出现「半条动作」。
 */
int arb_free_slots(void);

/** 取第 i 条意图（i 从 0 起）。 */
const arb_intent_t *arb_intent_at(int i);

/**
 * @brief 仲裁：每个资源挑出一个赢家。
 *
 * @param now 现在（epoch 秒）
 * @param cur 各资源当前的值（调用方用 relay_get / bsp_backlight_get_duty 填）
 * @param out 决策表（ARB_RES_COUNT 项）
 * @return 有几个资源真的要动
 */
int arb_resolve(int64_t now, const uint8_t *cur, arb_decision_t *out);

/**
 * @brief 这条任务这一轮抢到了没有？
 *
 * 抢到的定义：它要的**至少一个**资源归它了；「提醒」没有资源，永远算抢到。
 *
 * @param task_id 任务编号
 * @param dec     arb_resolve() 的决策表
 */
bool arb_task_won(uint32_t task_id, const arb_decision_t *dec);

/**
 * @brief 这条任务这一轮的结果（抢到 / 不打架 / 真输了 / 被熔断挡住）。
 *
 * @param task_id     任务编号
 * @param dec         arb_resolve() 的决策表
 * @param out_res     可传 NULL；输出它输在哪个资源上
 * @param out_winner  可传 NULL；输出赢家是谁
 */
arb_result_t arb_task_result(uint32_t task_id, const arb_decision_t *dec,
                              uint8_t *out_res, uint32_t *out_winner);

/**
 * @brief 冲突输了之后，这条任务要不要删掉。
 *
 * 规矩只有一条：**一次性任务删，循环任务留。**
 *   - 一次性任务（到点只做一次的定时、只走一遍的流程）→ **删**。
 *     它没有「下一次」，被顶掉就永远执行不了，留着是僵尸。
 *   - 循环任务（周期定时、每天定时、条件任务、循环流程）→ **留**。
 *     这一轮让给后说的，下一轮照常参与 —— 删了就等于用户改一次主意
 *     就丢掉一条老需求。
 */
bool arb_drop_on_conflict(const task_t *t);

/**
 * @brief 记一次真实写入（更新翻转计数与熔断状态）。
 *
 * @return true = 刚刚触发了熔断（调用方要通知用户）
 */
bool arb_record_write(uint8_t res, uint8_t value, int64_t now);

/** 记下「这次是哪个需求组写的」。 */
void arb_note_owner(uint8_t res, uint32_t group_id, int64_t now);

/** 某个资源是不是被熔断了。 */
bool arb_frozen(uint8_t res);

/** 把所有资源解冻（改任务、删任务时调 —— 打架的根源可能已经没了）。 */
void arb_unfreeze_all(void);

/** 一个任务会动到哪些资源（流程任务看每一步）。 */
bool arb_task_touches(const task_t *t, uint8_t res);

/**
 * @brief 这条任务会不会把某个资源改成跟 value 不一样的值。
 *
 * 给「用户手动操作」用：手动把继电器 1 设成通电之后，要找出哪些任务会把它
 * 改回去 —— 那些任务得暂停。「也要通电」的不算（值一样，不冲突）。
 * 流程任务看每一步：任何一步要的值不同就算。
 */
bool arb_task_opposes(const task_t *t, uint8_t res, uint8_t value);

/** 两条任务会不会抢同一个输出。 */
bool arb_tasks_conflict(const task_t *a, const task_t *b);

/**
 * @brief 两条任务会不会「互相打架」—— 动同一硬件、要相反的值。
 *
 * 比 `arb_tasks_conflict()` 宽：那个还要比时间（条件×定时判不出来就放弃），
 * 这个**只问「会不会抢」**。给 UI 用：两条任务都在动同一路继电器、还要相反的
 * 值，眼睛就该变红提醒用户。
 *
 * 同一条需求底下的几条规则不算（恒温器的两个分支，本来就靠阈值分开）。
 */
bool arb_tasks_oppose(const task_t *a, const task_t *b);

/**
 * @brief 跟 arb_tasks_oppose() 一样，但顺手告诉你在**哪个资源**上打架。
 *
 * 会话提醒要说清「哪两个任务、抢的是继电器几」，光知道「打架」不够。
 *
 * @param out_res 输出：冲突的资源（`arb_res_id_t`）；不冲突时不动。可传 NULL
 */
bool arb_tasks_oppose_res(const task_t *a, const task_t *b, uint8_t *out_res);

/**
 * @brief 找出会跟新任务抢同一个输出的既有任务。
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
                           char *out, size_t out_len, int *out_res);

/**
 * @brief 找出跟新任务冲突、而且是**更早说的**那几条（= 会被新任务顶掉的）。
 *
 * 「更早说的」= 需求组号更小（组号单调递增，后说的组号大）。
 * 同一条需求里的几条规则不算（它们是一句话拆出来的，本来就不该互相打架）。
 *
 * @param new_task 新任务（通常是刚建好还没被别人动过的那条）
 * @param table    既有任务表（调用方持有锁）
 * @param count    表里的条数
 * @param out_ids  输出：被顶掉的任务编号（最多 max_ids 个）
 * @param max_ids  out_ids 能装几个
 * @return 找出来几条
 */
int arb_find_older_conflicts(const task_t *new_task, const task_t *table, int count,
                             uint32_t *out_ids, int max_ids);

#ifdef __cplusplus
}
#endif
