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
#define CONFIG_TASK_MAX 32
#endif

/** 任务条数上限。满了就拒绝新建 —— 不会默默挤掉老的。 */
#define TASK_MAX CONFIG_TASK_MAX

/** 标题上限（UTF-8 字节）。中文一个字 3 字节，48 字节够放 16 个汉字。 */
#define TASK_TITLE_MAX 48

/** 「原始那句话」上限：用户当时怎么说、模型怎么理解，记下来备查。 */
#define TASK_SOURCE_MAX 64

/** 流程任务最多几步。 */
#define TASK_STEP_MAX 4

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
    int32_t relay_ch; /**< TASK_ACT_RELAY：1 或 2 */
    bool relay_on;    /**< TASK_ACT_RELAY：true 通电 */
    int32_t duty;     /**< TASK_ACT_BACKLIGHT：0~100 */
} task_action_t;

/** 流程任务的一步。 */
typedef struct {
    task_action_t act;
    int32_t wait_sec; /**< 执行这一步之前先等多少秒 */
} task_step_t;

/** 一条任务。 */
typedef struct {
    uint32_t id;
    uint8_t type;          /**< task_type_t */
    uint8_t state;         /**< task_state_t */
    uint8_t step_count;    /**< 流程任务的总步数 */
    uint8_t cur_step;      /**< 流程任务当前走到第几步 */
    uint8_t cond_above;    /**< 1 = 高于阈值触发，0 = 低于触发 */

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
    char title[TASK_TITLE_MAX];
    char source[TASK_SOURCE_MAX];

    int32_t delay_minutes;  /**< 首次延迟（分钟）；0 = 不用 */
    int32_t repeat_minutes; /**< 重复间隔（分钟）；0 = 只做一次 */
    int32_t daily_hour;     /**< 每天几点（0~23）；-1 = 不用 */
    int32_t daily_min;      /**< 每天几分（0~59）；-1 = 不用 */

    float cond_temp;        /**< 条件阈值（摄氏度） */
    int32_t cond_hold_minutes; /**< 条件要连续满足多少分钟 */
    uint8_t cond_above;     /**< 1 = 高于阈值触发，0 = 低于触发 */

    task_action_t act;      /**< 定时/条件任务的动作 */
    uint8_t step_count;     /**< 流程任务的步数 */
    task_step_t steps[TASK_STEP_MAX];
} task_req_t;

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

/** 暂停 / 恢复一条任务。 */
esp_err_t task_set_paused(uint32_t id, bool paused);

/** 当前任务条数（含已完成与暂停的）。 */
int task_count(void);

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
