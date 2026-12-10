/**
 * @file taskmgr.h
 * @brief 任务：定时 / 条件 / 流程三类。
 *
 * 任务和「工具调用」的分界：**任务承诺的是「以后」，工具调用是「现在」。**
 * 「开一下灯」不是任务（当场做完），「半小时后关灯」才是。
 *
 * 创建只有一个入口：用户在会话里跟智能体说，由模型调工具建任务
 * （见 components/agent）。执行走设备端的调度任务，跟模型当场调工具
 * 一样要过白名单判定 —— 定时执行不是绕过安全检查的后门。
 *
 * 三类任务：
 *   - 定时：到点做一次，或者每隔一段时间做一次；
 *   - 条件：某个状态持续满足一段时间才做（温度超过 30 度就开风扇）；
 *   - 流程：一串动作按顺序做（开 1 号 → 等 5 分钟 → 关掉 → 背光 30%）。
 *
 * 名字用 taskmgr 而不是 task：头文件叫 task.h 会和 FreeRTOS 的
 * freertos/task.h 撞车。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ESP-IDF 会自动注入 sdkconfig.h；主机单元测试里没有这个头文件，
   用 __has_include 挡一下，缺省值与固件默认值一致。 */
#if defined(__has_include) && __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

#ifndef CONFIG_TASK_MAX
#define CONFIG_TASK_MAX 15
#endif

/**
 * @brief 底层规则条数上限。
 *
 * 一条用户需求可能由好几条规则组成（「低于 25 度开、高于则关」是两条），
 * 规则条数上限 = 组数上限 × 每组规则数上限。
 */
#define TASK_MAX CONFIG_TASK_MAX

/**
 * @brief 需求组数量上限 —— 任务栏里最多装几条「需求」。
 *
 * 底层的一条需求可能由好几条规则组成，但它们在任务栏里占**一个**位置。
 * 所以这里限的是组数。
 */
#ifndef CONFIG_TASK_GROUP_MAX
#define CONFIG_TASK_GROUP_MAX 5
#endif

#define TASK_GROUP_MAX CONFIG_TASK_GROUP_MAX

/**
 * @brief 一个需求组里最多几条规则。
 *
 * 「低于 25 度开继电器，高于则关」是 2 条。三条够用了 ——
 * 再多就不是一句话能说清的需求了。
 */
#ifndef CONFIG_TASK_RULES_PER_GROUP_MAX
#define CONFIG_TASK_RULES_PER_GROUP_MAX 3
#endif

#define TASK_RULES_PER_GROUP_MAX CONFIG_TASK_RULES_PER_GROUP_MAX

/**
 * @brief 「全部继电器」的通道编号。
 *
 * 用户说「把继电器关了」没说是哪一路时，默认就是两路都动。
 */
#define RELAY_CH_ALL 0

/** 标题上限（UTF-8 字节）。中文一个字 3 字节，48 字节够放 16 个汉字。 */
#define TASK_TITLE_MAX 48

/** 「原始那句话」上限：用户当时怎么说、模型怎么理解，记下来备查。 */
#define TASK_SOURCE_MAX 64

/** 流程任务最多几步。 */
#define TASK_STEP_MAX 6

/** 流程里一步的等待上限（秒）。超过一小时的等待不合理 —— 流程会一直占着位置。 */
#define TASK_STEP_WAIT_MAX 3600

/** 设备所在时区（秒）。本项目面向国内用户，固定 UTC+8。 */
#define TASK_TZ_OFFSET_SEC (8 * 3600)

/** 任务类型。 */
typedef enum {
    TASK_TYPE_TIMER = 0, /**< 定时：到点做 */
    TASK_TYPE_COND,      /**< 条件：状态满足才做 */
    TASK_TYPE_FLOW,      /**< 流程：一串动作按顺序做 */
    TASK_TYPE_COUNT
} task_type_t;

/** 任务状态。 */
typedef enum {
    TASK_ST_PENDING = 0, /**< 待执行 */
    TASK_ST_RUNNING,     /**< 运行中（流程任务正在走步骤） */
    TASK_ST_DONE,        /**< 已完成（一次性任务做完了） */
    TASK_ST_FAILED,      /**< 失败 */
    TASK_ST_PAUSED,      /**< 已暂停 */
    TASK_ST_COUNT
} task_state_t;

/** 任务要执行的动作。 */
typedef enum {
    TASK_ACT_RELAY = 0, /**< 开关某一路继电器 */
    TASK_ACT_BACKLIGHT, /**< 调屏幕背光 */
    TASK_ACT_REMIND,    /**< 只发一条提醒，不碰硬件 */
    TASK_ACT_COUNT
} task_act_t;

/** 动作参数（按 act 解释）。 */
typedef struct {
    task_act_t act;  /**< 动作类型 */
    int32_t relay_ch; /**< TASK_ACT_RELAY：1 或 2；RELAY_CH_ALL(0) = 全部 */
    bool relay_on;    /**< TASK_ACT_RELAY：true 通电 */
    int32_t duty;     /**< TASK_ACT_BACKLIGHT：0~100 */
} task_action_t;

/** 流程任务的一步。 */
typedef struct {
    task_action_t act;
    int32_t wait_sec;  /**< 执行这一步之前先等多少秒 */
    uint8_t has_cond;  /**< 这一步带条件吗（不带就无条件直接做） */
    uint8_t cond_above; /**< 1 = 高于阈值才做，0 = 低于阈值才做 */
    float cond_temp;   /**< 条件阈值（摄氏度） */
} task_step_t;

/** 一条任务。 */
typedef struct {
    uint32_t id;
    uint32_t group_id;     /**< 需求组：同一句话拆出的多条任务归为一组显示 */
    /**
     * @brief 需求在任务栏里的位置（**越大越靠前**）。同组所有规则共用一个值。
     *
     * 为什么要有它：任务栏的顺序以前是**隐式**的 —— 队列不落盘，
     * 重启后靠「规则编号从大到小、新的插队头」重建。所以「删了旧的、塞个新的」
     * 这条路走不通：重启后新的会跑到最前面，位置就变了。
     * 有了它，替换任务时新需求**继承旧需求的位置号**，位置就稳住了。
     *
     * 老记录没有这个字段（读出来是 0）—— 排序时按「位置号相同则规则编号大的在前」
     * 兜底，正好复现老行为。
     */
    uint32_t pos;
    uint8_t type;          /**< task_type_t */
    uint8_t state;         /**< task_state_t */
    uint8_t step_count;    /**< 流程任务的总步数 */
    uint8_t cur_step;      /**< 流程任务当前走到第几步 */
    uint8_t cond_above;    /**< 1 = 高于阈值触发，0 = 低于触发 */
    uint8_t cond_fired;    /**< 条件已触发过（边沿触发：条件持续满足不重复执行） */
    uint8_t daily_hour;    /**< 每天几点开始（流程任务用；0~23，0xFF = 不用） */
    uint8_t daily_min;     /**< 每天几分开始（流程任务用；0~59，0xFF = 不用） */
    /**
     * @brief 「只此一次」的任务推迟了几天（0 = 下一个该时刻，1 = 明天，2 = 后天）。
     *
     * 为什么非有它不可：「今晚9点」和「明晚9点」**时刻一样、日子不同**。
     * 只靠 `daily_hour/min` 分不出来 —— 「下一个9点」在晚上8点建，就是今天9点，
     * 用户说的却是明天9点，于是任务当天晚上就执行了（实测踩过）。
     * 存下来才能在改任务时原样带回去。
     */
    uint8_t day_offset;

    task_action_t action;  /**< 定时/条件任务要做的动作 */
    float cond_temp;       /**< 条件阈值（摄氏度） */
    int32_t cond_hold_sec; /**< 条件要连续满足多少秒才算数 */
    int32_t period_sec;    /**< 周期任务的间隔；0 = 只做一次 */
    int32_t max_runs;      /**< 执行次数上限；0 = 不限 */
    int32_t min_gap_sec;   /**< 两次执行最小间隔；0 = 不限 */

    int64_t due_at;        /**< 下次到期时刻（epoch 秒） */
    int64_t created_at;
    int64_t last_run_at;
    int64_t cond_since;    /**< 条件从什么时候开始满足（0 = 没在满足） */
    uint32_t run_count;

    char title[TASK_TITLE_MAX];
    char source[TASK_SOURCE_MAX];
    task_step_t steps[TASK_STEP_MAX];
} task_t;

/**
 * @brief 建任务的请求：agent 把模型的参数解析成这个结构，再交给 task_check() 判定。
 *
 * 解析（模型说了什么 → 哪个字段）与判定（数值合不合法）是两回事：
 * 解析在 agent 层，判定在这里。
 */
typedef struct {
    uint8_t type;           /**< task_type_t */
    uint32_t group_id;      /**< 需求组：0 = 不分组（自己一个组） */
    char title[TASK_TITLE_MAX];
    char source[TASK_SOURCE_MAX];

    int32_t delay_minutes;  /**< 首次延迟（分钟）；0 = 不用 */
    int32_t repeat_minutes; /**< 重复间隔（分钟）；0 = 只做一次 */
    int32_t daily_hour;     /**< 每天几点（0~23）；-1 = 不用 */
    int32_t daily_min;      /**< 每天几分（0~59）；-1 = 不用 */
    /**
     * @brief 「只此一次」—— 配合 daily 用：下一个 X 点执行**一次**，不重复。
     *
     * 为什么要有它：「今晚10点关灯」是**一次**，「每天10点关灯」是**天天**。
     * 协议里原来只有 `daily`（每天几点），没有「某一天的几点、只此一次」
     * 这个说法 —— 模型想表达「今晚」就只能给 `daily`，于是任务变成了
     * 每天执行（用户只想今天关一次，结果天天关）。
     *
     * 语义 = 「**下一个** X 点」：现在 20:05 → 今天 22:00；
     * 现在 23:00（今天已经过了）→ 明天 22:00。
     */
    uint8_t once;           /**< 1 = 只做这一次（只在配了 daily 时有意义） */
    /**
     * @brief 「只此一次」推迟几天：0 = 下一个该时刻，1 = 明天，2 = 后天。
     *
     * 「今晚9点」和「明晚9点」时刻一样、日子不同 —— 只靠 daily 分不出来，
     * 得由模型说明是哪一天（见 task_t.day_offset）。
     */
    int32_t day_offset;     /**< 0~365；只在 once 时有意义 */

    float cond_temp;        /**< 条件阈值（摄氏度） */
    int32_t cond_hold_minutes; /**< 条件要连续满足多少分钟 */
    uint8_t cond_above;     /**< 1 = 高于阈值触发，0 = 低于触发 */

    task_action_t act;      /**< 定时/条件任务的动作 */
    uint8_t step_count;     /**< 流程任务的步数 */
    task_step_t steps[TASK_STEP_MAX];

    /**
     * @brief >0 = 沿用原来的到期时刻（改任务时用；新建任务时恒为 0）。
     *
     * 「30分钟后关灯」这种延迟型定时任务，**到期时刻没法反推成分钟数**
     * （建完之后时间已经过去一半了）。所以改任务时如果用户没提时间，
     * 就把这个字段设成旧任务的到期时刻 —— 原样保留，一个字都不动。
     */
    int64_t keep_due_at;
} task_req_t;

/**
 * @brief 「改一条任务」的输入：**只写要改的字段，没写的沿用原来的**。
 *
 * 为什么不是「给一份完整的新定义」：用户在会话里说「把第 2 条改成 8 点」，
 * 模型手上只有任务栏清单里的那一条 —— 完整定义要它把动作、通道再抄一遍，
 * 抄漏一个字段这次修改就白费（而且**一次对话只有一轮工具机会**，没机会补）。
 * 增量改法让模型只说变化的部分，剩下的由设备从旧任务里继承。
 *
 * 每个字段后面的 `has_` 标志就是「模型给没给」—— 0/1 是合法取值，
 * 不能拿值本身当「给没给」的判断。
 */
typedef struct {
    uint8_t has_kind;    /**< 改任务类型 */
    uint8_t type;        /**< task_type_t */
    uint8_t has_title;   /**< 改任务名 */
    char title[TASK_TITLE_MAX];
    uint8_t has_source;  /**< 改「用户当初的原话」 */
    char source[TASK_SOURCE_MAX];
    uint8_t has_delay;   /**< 改「多久以后做」（分钟） */
    int32_t delay_minutes;
    uint8_t has_repeat;  /**< 改「每隔多久做一次」（分钟） */
    int32_t repeat_minutes;
    uint8_t has_daily;   /**< 改「每天几点做」 */
    int32_t daily_hour;
    int32_t daily_min;
    uint8_t has_once;    /**< 改「只此一次」（true = 只下一次，false = 每天都做） */
    uint8_t once;
    uint8_t has_days;    /**< 改「推迟几天」（1 = 明天，2 = 后天） */
    int32_t day_offset;
    uint8_t has_temp;    /**< 改条件阈值（摄氏度） */
    float cond_temp;
    uint8_t has_above;   /**< 改条件方向（1=高于才做，0=低于才做） */
    uint8_t cond_above;
    uint8_t has_hold;    /**< 改「条件要持续几分钟」 */
    int32_t cond_hold_minutes;
    uint8_t has_act;     /**< 改动作（继电器/背光/提醒） */
    task_action_t act;
    uint8_t has_steps;   /**< 改流程的步骤（整组替换） */
    uint8_t step_count;
    task_step_t steps[TASK_STEP_MAX];
} task_modify_t;

/** 任务执行完的通知（往会话里冒一条，让用户和模型都知道任务生效了）。 */
typedef void (*task_notify_cb_t)(const char *text, void *ctx);

/**
 * @brief 墙钟时间源：返回当前 epoch 秒。
 *
 * task 自己不认得网络，也不认得 SNTP —— 上层把时间源注入进来。
 * 返回负数表示「还不知道现在几点」（还没联网校过时），这时定时与流程任务
 * 建不了 —— 算不出到期时刻就别硬建。
 */
typedef int64_t (*task_now_cb_t)(void);

/** 初始化：读 NVS 恢复任务表，起调度任务。 */
esp_err_t task_init(void);

/**
 * @brief 判定一份建任务请求合不合法。
 *
 * 判不过就拒，不猜、不钳 —— 「模型想说 3 号继电器，结果建成 1 号」这种偏差
 * 比直接拒绝更糟。唯一例外是背光亮度：超出范围会就地钳到边界
 * （亮度超范围没有安全含义）。
 *
 * @param req         请求（**会被就地修正**：亮度的钳制结果写回这里）
 * @param reason      拒绝原因（放不下就不写）
 * @param reason_len  reason 缓冲长度
 */
esp_err_t task_check(task_req_t *req, char *reason, size_t reason_len);

/**
 * @brief 新建一条任务。内部会再判一次，判不过就失败。
 *
 * @param req    请求（**会被就地修正**：亮度的钳制结果写回这里）
 * @param out_id 新任务的编号（可传 NULL）
 */
esp_err_t task_add(task_req_t *req, uint32_t *out_id);

/** 删除一条任务。 */
esp_err_t task_delete(uint32_t id);

/**
 * @brief 申请一个新的需求组号。
 *
 * **一个用户需求 = 一个组。** 需求里说了几个分支（「低于 25 度开、高于则关」），
 * 底层就建几条任务，但它们共用一个组号 —— 任务栏按组显示成一条。
 *
 * 组号单调递增，不复用。重启后从表里最大的组号往后排，旧的组不会被打散。
 */
uint32_t task_group_alloc(void);

/**
 * @brief 删除一个需求组里的全部任务。
 *
 * 任务栏上的「删除」作用于整条需求 —— 用户看到的是一条，不该只删掉半截。
 *
 * @param group_id 组号
 */
esp_err_t task_delete_group(uint32_t group_id);

/**
 * @brief 改一个需求：**只改模型给了的字段，其余沿用原来的**，位置不变。
 *
 * 做法是「按新内容重建一条需求，把旧的那条替换掉」——
 * 重建出来的是全新的规则（新编号、新状态），旧的整条撤掉，
 * 但**在任务栏里的位置不动**（新需求继承旧需求的位置号）。
 *
 * 判不过就啥也不动：旧任务原样留在原位，用户看到的还是原来那条。
 *
 * @param group_id   要改的需求组（**组号**，不是序号 —— 序号是给人看的）
 * @param mod        要改哪些字段（没写的沿用旧的）
 * @param reason     拒绝原因（放不下就不写）
 * @param reason_len reason 缓冲长度
 */
esp_err_t task_modify_group(uint32_t group_id, const task_modify_t *mod,
                             char *reason, size_t reason_len);

/**
 * @brief 一个叶子任务 —— 一条任务拆到最小时的执行单元。
 *
 * **叶子 = (哪个硬件, 要什么值, 什么时候生效, 什么条件)**
 *
 * 这是「任务」这个抽象的底层：任务栏里的一条需求，拆到底就是几片叶子。
 * 冲突判定也发生在叶子上 —— 同一硬件、值不同、时间有交集、条件都成立。
 *
 * 三类任务都是同一个口径：
 *   - **定时任务** = 1 片定时叶子（没有条件，某个时刻写入一次）
 *   - **条件任务** = 1 片条件叶子（条件成立期间持续生效）
 *   - **流程任务** = 每步 1 片叶子（步不带条件 = 定时叶子，带条件 = 条件叶子）
 *
 * 一个动作可能占**多个硬件**（「全部继电器通电」占两路），那就拆成多片 ——
 * 每片叶子只管一个硬件，这是冲突判定能按资源来的前提。
 */
typedef struct {
    uint8_t res;        /**< 硬件（`arb_res_id_t`：继电器1 / 继电器2 / 背光） */
    uint8_t value;      /**< 要的值：继电器 0/1、背光 0~100 */
    /**
     * @brief 1 = 定时叶子（`t0`~`t1` 是确切时段）；0 = 条件叶子（条件成立期间）。
     */
    uint8_t timed;
    uint8_t has_cond;   /**< 这一片带条件吗 */
    uint8_t cond_above; /**< 1 = 高于阈值才生效，0 = 低于阈值才生效 */
    uint8_t step_index; /**< 流程任务的第几步（0 起）；非流程任务 = 0 */
    int64_t t0;         /**< 定时叶子的生效起点（epoch 秒） */
    int64_t t1;         /**< 定时叶子的生效终点（epoch 秒） */
    float cond_temp;    /**< 条件阈值（摄氏度） */
} task_leaf_t;

/**
 * @brief 一条任务展开出来的叶子数量上限。
 *
 * 流程任务 6 步，每步最多占 2 路继电器（「全部继电器」）→ 12 片。
 */
#define TASK_LEAF_MAX 16

/**
 * @brief 把一条任务展开成叶子。
 *
 * 叶子是**算出来的**，不是存的 —— 不用改存储结构，展开一次只花几微秒。
 *
 * @param t    任务
 * @param out  输出数组
 * @param max  数组能装几片
 * @return 实际展开出几片
 */
int task_leaves(const task_t *t, task_leaf_t *out, int max);

/**
 * @brief 暂停 / 恢复一个需求组里的全部任务。
 *
 * @param group_id 组号
 * @param paused   true = 暂停
 */
esp_err_t task_set_group_paused(uint32_t group_id, bool paused);

/**
 * @brief 用户手动改了某个资源：把会把它改回去的**需求整条**暂停。
 *
 * 手动把继电器 1 设成通电之后，任务栏里那些「要关继电器 1」的任务下一秒
 * 就会抢回去 —— 暂停它们，用户的手动操作才留得住。
 *
 * 暂停的单位是**需求**（任务栏里的一张卡片），不是单条规则：
 * 一条需求底下的几条规则是一句话拆出来的，暂停半条用户看不懂。
 *
 * 不动的：不要这个资源的、要的值跟手动一样的、已经暂停过的。
 * 暂停不了的：正在执行的流程（它正站在某一步中间，继电器已经动了）。
 *
 * @param res        资源（`arb_res_id_t`）
 * @param value      手动设的值（继电器 0/1，背光 0~100）
 * @param out_paused 输出：暂停了几条需求（可传 NULL）
 * @param out_text   输出：给用户看的一句话（可传 NULL）
 * @param out_len    out_text 缓冲长度
 */
esp_err_t task_pause_opposed(uint8_t res, uint8_t value,
                             int *out_paused, char *out_text, size_t out_len);

/**
 * @brief 只读判断：现在把某个资源设成 value，会不会被条件任务立刻改回去。
 *
 * 跟 task_pause_opposed() 的区别：**不动任何东西**，只回答「会不会被拉回」。
 * 会话里用户说「关闭继电器」时用它决定报「已关闭」还是「关闭失败」。
 *
 * 只看**条件任务**：它在条件成立期间每一轮都参与仲裁，手动改完下一秒就被拉回。
 * 定时任务只在到期那一秒参与，流程任务按步骤走 —— 都不会「立刻」抢回去。
 *
 * @param res       资源（`arb_res_id_t`）
 * @param value     想设的值（继电器 0/1，背光 0~100）
 * @param temp      当前温度（条件任务靠它判断条件是否成立）
 * @param temp_ok   温度读到了没有；没读到就返回 false（判断不了）
 * @param out_title 输出：挡住它的那条需求名（可传 NULL）
 * @param out_len   out_title 缓冲长度
 * @return true = 会被条件任务拉回；false = 不会
 */
bool task_override_owner(uint8_t res, uint8_t value, float temp, bool temp_ok,
                         char *out_title, size_t out_len);

/**
 * @brief 清空整个任务栏：所有需求、所有规则全部删掉。
 *
 * 用户说「把任务都删了」「全部清空」时走这里 ——
 * 挨个删既慢又会碰上序号漂移（删掉前面几条，后面几号的编号就指错人了）。
 *
 * @param out_groups 输出：删掉了几条需求（可传 NULL）
 * @param out_rules  输出：删掉了几条规则（可传 NULL）
 */
void task_clear_all(int *out_groups, int *out_rules);

/**
 * @brief 把一条任务描述成一句人话。
 *
 * 「温度低于 25℃ → 继电器全部通电」。网页的任务卡片和给模型看的清单都用它，
 * 免得两处各写一套措辞、慢慢对不上。
 *
 * @param t   任务
 * @param out 输出缓冲
 * @param len 缓冲长度
 */
void task_describe_one(const task_t *t, char *out, size_t len);

/**
 * @brief 只描述任务「要做什么」，不带「什么时候做」。
 *
 * 「继电器1断开」；流程任务给的是步骤串（「共3步：…」）。
 * 网页任务栏用它把「具体时刻」和「动作」分开排版。
 *
 * @param t   任务
 * @param out 输出缓冲
 * @param len 缓冲长度
 */
void task_describe_action(const task_t *t, char *out, size_t len);

/**
 * @brief 只描述任务「什么时候做」，不带动作。
 *
 * 「每天一次」/「每30分钟一次」/「温度高于30.0℃时」。条件任务没有触发时刻，
 * 网页任务栏就靠它把条件说清楚。
 *
 * @param t   任务
 * @param out 输出缓冲
 * @param len 缓冲长度
 */
void task_describe_when(const task_t *t, char *out, size_t len);

/**
 * @brief 整个任务栏说成人话 —— 给**用户**看的那份清单。
 *
 * 和 `task_describe()` 的区别：那份是给模型看的（机器味），
 * 这份是给人看的（markdown 列表，网页上渲染出来整整齐齐）：
 * ```
 * 1. **今晚11点关闭继电器**（定时 · 待执行）
 *    每天一次 → 到点把两路继电器全部断开
 * ```
 *
 * @param out 输出
 * @param len 缓冲长度
 * @return 任务条数
 */
int task_describe_user(char *out, size_t len);

/**
 * @brief 一条需求说成人话（给用户看）。
 *
 * 流程任务会一步一步列出来：
 * ```
 * 「夜间通风」（流程 · 待执行）共 3 步：
 *    1. 继电器 1 通电
 *    2. 继电器 1 断开（先等 5 分钟）
 * ```
 *
 * @param index 需求在队列里的位置（0 起）
 * @param out   输出
 * @param len   缓冲长度
 */
void task_describe_user_one(int index, char *out, size_t len);

/**
 * @brief 这条任务是不是「做完即走」的一次性任务。
 *
 * 一次性任务执行完就从任务表里删掉（卡片随之消失，不占任务栏位置）；
 * 循环任务做完还在那儿，接着等下一轮。
 *
 * 判据看的是任务的**行为**，不是模型说什么：
 *   - 定时且没有重复间隔 → 一次性（「30分钟后关灯」）；
 *   - 定时且有重复间隔或每天几点 → 循环（「每30分钟开一次」「每天22点」）；
 *   - 流程 → 一次性（一串动作走完就完了）；
 *   - 条件 → 循环（一直盯着条件，等下一次触发）。
 */
bool task_is_once(const task_t *t);

/**
 * @brief 一个需求组的快照 —— 网页渲染一张卡片要的东西。
 *
 * 一个用户需求 = 一个组。需求里说了几个分支（「低于 25 度开、高于则关」），
 * 底层就是几条任务，但它们在任务栏里占**一张卡片**。
 */
typedef struct {
    uint32_t group_id;                    /**< 组号 */
    uint32_t task_ids[TASK_RULES_PER_GROUP_MAX]; /**< 组内各条任务的编号 */
    uint8_t task_count;                   /**< 组内任务条数 */
    uint8_t type_mask;                    /**< 组内出现过的任务类型（位掩码，按 task_type_t 位） */
    uint8_t state_mask;                   /**< 组内出现过的任务状态（位掩码，按 task_state_t 位） */
    char title[TASK_TITLE_MAX];           /**< 组标题：取组内第一条任务的标题 */
    char source[TASK_SOURCE_MAX];         /**< 组来源：取组内第一条任务的原始那句话 */
} task_group_t;

/**
 * @brief 任务栏队列里的一张卡片（一条用户需求）。
 *
 * **任务栏就是一个队列** —— 最多装 `TASK_GROUP_MAX` 张卡片：
 *   - 新需求从**队尾**进来；
 *   - 删掉中间一张，后面的**往前挪一格**（编号自然重排）；
 *   - 队列满了就**拒绝新建**（不会悄悄挤掉老的）。
 *
 * 卡片自己只存「结构」：组号、底下挂哪几条规则、标题、来源。
 * 类型和状态不存 —— 那是规则自己的属性，现算现取（规则暂停了卡片就显示暂停）。
 */
typedef struct {
    uint32_t group_id;                    /**< 组号（存储标识，单调递增不复用） */
    uint32_t task_ids[TASK_RULES_PER_GROUP_MAX]; /**< 卡���底下挂的规则编号 */
    uint32_t pos;                         /**< 位置号（越大越靠前）；替换任务时继承旧的 */
    uint8_t task_count;                   /**< 挂了几条规则 */
    char title[TASK_TITLE_MAX];           /**< 需求名（网页卡片上的标题） */
    char source[TASK_SOURCE_MAX];         /**< 用户当初的原话 */
} task_card_t;

/* ---------------------------------------------------------------- 队列 */

/**
 * @brief 队列里现在有几张卡片（= 任务栏里有几条需求）。
 */
int task_queue_count(void);

/**
 * @brief 取队列里的第 index 张卡片（index 从 0 起）。
 *
 * @param index 位置
 * @param out   输出
 */
esp_err_t task_queue_at(int index, task_card_t *out);

/**
 * @brief 从队尾放进一张卡片。
 *
 * 队列满了返回 `ESP_ERR_NO_MEM`（调用方据此拒绝新建需求）。
 *
 * @param card 要放的卡片（内部会拷一份，不改调用方的）
 */
esp_err_t task_queue_push(const task_card_t *card);

/**
 * @brief 把队列里第 index 张卡片抽掉，后面的往前挪一格。
 *
 * @param index 位置（从 0 起）
 */
esp_err_t task_queue_remove(int index);

/**
 * @brief 队列里第 index 张卡片的组号（序号 1 起 = index+1）。
 */
uint32_t task_queue_group_id(int index);


/**
 * @brief 取需求组列表。
 *
 * 按组在表里首次出现的顺序排列。**一次只搬一个组** —— 组里带着标题和来源，
 * 几十个组一起搬会撑爆调用方的栈。
 *
 * @param index 序号
 * @param out   输出
 */
esp_err_t task_group_at(int index, task_group_t *out);

/** 当前的需求组个数。 */
int task_group_count(void);

/**
 * @brief 需求组在任务栏里的**序号**（1 起）。
 *
 * 序号就是**位置** —— 任务栏从上往下第几张卡片。上限 5，所以序号是 1~5。
 *
 * 删掉中间一个，后面的序号会往前挪（位置序号）。这是有意为之：
 * 用户看到的编号和任务栏里的位置永远一致。
 *
 * @param group_id 组号（内部标识，不直接暴露给用户和模型）
 * @return 序号（1 起）；组不在表里返回 0
 */
int task_group_seq_of(uint32_t group_id);

/**
 * @brief 按序号取组号。
 *
 * 模型和用户说的是「第 2 个任务」这种位置序号，内部用组号 ——
 * 中间隔一层转换，两边才都对得上。
 *
 * @param seq     序号（1 起）
 * @param out_gid 输出组号
 */
esp_err_t task_group_id_at(int seq, uint32_t *out_gid);

/** 暂停 / 恢复一条任务。 */
esp_err_t task_set_paused(uint32_t id, bool paused);

/**
 * @brief 到点执行的宽限（秒）：过了点这么多秒内还算「匹配上了」。
 *
 * 调度器每秒扫一次，正常只差 1 秒；断网重连可能差几十秒。
 * 再宽就成「过线就做」了 —— 那正是 2026-12-03 之前的老毛病。
 */
#define TASK_DUE_GRACE_SEC 60

/**
 * @brief 到点核对：**年月日时分秒都对上了**才算到点。
 *
 * 除了「now >= due_at」，还要看**是不是同一天**、**迟了多久**：
 * 只看前者的话，设备关机一夜再开机会把昨天该做的任务今天补做一遍。
 *
 * @param t        任务
 * @param now      现在（epoch 秒；负数 = 还没校时）
 * @param out_diff 输出：迟了多少秒（负数 = 还没到点）；可传 NULL
 * @return true = 匹配上了，可以执行
 */
bool task_due_matched(const task_t *t, int64_t now, int64_t *out_diff);

/**
 * @brief 排下一次到期时刻。
 *
 * 「每天几点」按时刻精确排（不然从"现在"算会每天漂几秒）；
 * 「每隔N分钟」按间隔排（相对间隔，漂移无所谓）。
 *
 * @param t   任务
 * @param now 现在（epoch 秒）
 * @return 下一次到期的 epoch 秒
 */
int64_t task_next_due(const task_t *t, int64_t now);

/** 当前任务条数（含已完成与暂停的）。 */
int task_count(void);

/**
 * @brief 任务栏里现在有没有互相打架的任务。
 *
 * 「打架」= 两条任务动同一个硬件、还要相反的值（不管时间能不能撞上 ——
 * 条件任务跟定时任务撞不撞本来就算不准）。同一条需求底下的几条规则不算。
 *
 * 给 UI 用：眼睛变红表示「这里有隐患，得人工看看」。
 * 已暂停的任务不参与 —— 用户都手动让它让位了，不用再红。
 */
bool task_has_conflict(void);

/**
 * @brief 列出互相打架的需求对，输出它们的**任务栏序号**（1 起）。
 *
 * 给网页任务栏用：黄色框里显示「1×2、3×4」这样，一眼看出哪两条任务打架。
 *
 * @param out_a     输出：每对的第一个序号（可传 NULL）
 * @param out_b     输出：每对的第二个序号（可传 NULL）
 * @param max_pairs 最多输出几对
 * @return 实际找到几对
 */
int task_conflict_pairs(int *out_a, int *out_b, int max_pairs);

/**
 * @brief 把任务栏里所有冲突说成人话（给会话提醒用）。
 *
 * ```
 * 注意：「A」和「B」都要动继电器 2，冲突了。
 * 注意：「C」和「D」都要动继电器 1，冲突了。
 * 删掉或暂停其中一个就行。
 * ```
 *
 * 全部列出来，不截断。已暂停的任务不算。
 *
 * @param out 输出：提醒文本；没有冲突时是空串
 * @param len out 缓冲长度
 * @return 冲突对数（0 = 没冲突，out 是空串）
 */
int task_conflict_report(char *out, size_t len);

/** 取一条任务。 */
esp_err_t task_get(uint32_t id, task_t *out);

/**
 * @brief 取表里第 index 条任务（按表里的顺序，从 0 开始）。
 *
 * 单独有这个接口是为了让调用方一次只搬一条：一条 task_t 有 230 字节，
 * 而 httpd 的任务栈只有 6KB —— 一次搬 32 条就是 7.4KB，直接爆栈。
 *
 * @param index 序号
 * @param out   输出
 */
esp_err_t task_get_at(int index, task_t *out);

/**
 * @brief 取任务列表。
 *
 * @param out  数组
 * @param max  数组长度
 * @return 实际写入的条数
 */
int task_list(task_t *out, int max);

/**
 * @brief 把任务列表写成一串文字（给模型看）。
 *
 * 一行一条：编号、类型、标题、状态、动作、什么时候做。
 * 不带绝对时刻 —— 绝对时刻由上层按本地时区格式化。
 *
 * @param out  输出缓冲
 * @param len  缓冲长度
 * @return 写进去的任务条数
 */
int task_describe(char *out, size_t len);

/** 任务类型的中文名。 */
const char *task_type_name(uint8_t type);

/** 任务状态的中文名。 */
const char *task_state_name(uint8_t state);

/** 任务动作的中文名。 */
const char *task_act_name(uint8_t act);

/**
 * @brief 任务动作的机器可读标识（relay / backlight / remind）。
 *
 * 网页按它判断该显示什么，不去比对中文 —— 后端把文案改了前端也不会坏。
 */
const char *task_act_kind(uint8_t act);

/** 注册「任务执行完」的通知回调（agent 层注册，用来往会话里冒一条）。 */
void task_set_notify_cb(task_notify_cb_t cb, void *ctx);

/** 注册墙钟时间源（上层注入，通常是 net 层校时后的时间）。 */
void task_set_now_cb(task_now_cb_t cb);

#ifdef __cplusplus
}
#endif
