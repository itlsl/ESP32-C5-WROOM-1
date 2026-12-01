/**
 * @file task_sched.c
 * @brief 任务调度器：每秒扫一遍任务表，到点就执行。
 *
 * 执行动作前**再判一次参数**（纵深防御）：建模时判过一遍，这里再判一遍 ——
 * 万一任务表里的数据被改坏了，不能变成「模型想说 3 号、结果开了 1 号」。
 */
#include "taskmgr.h"

#include <stdio.h>
#include <string.h>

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

/** 调度任务栈。它只扫表、读温度、调继电器 —— 2KB 够。 */
#define SCHED_STACK 2048

/** 调度任务优先级：比会话任务（5）低 —— 调度再忙也饿不死模型。 */
#define SCHED_PRIO 3

/* ---------------------------------------------------------------- 执行 */

/**
 * @brief 执行一个动作，并往会话里通知一声。
 *
 * 参数在这里再判一次：通道必须是 0（全部）、1 或 2，亮度必须还在 0~100。
 */
static void run_action(const task_action_t *act, const char *title)
{
    char line[112];

    switch ((task_act_t)act->act) {
    case TASK_ACT_RELAY: {
        if (act->relay_ch < RELAY_CH_ALL || act->relay_ch > 2) {
            ESP_LOGE(TAG, "任务「%s」的继电器通道不对（%d），不执行", title,
                     (int)act->relay_ch);
            return;
        }
        if (act->relay_ch == RELAY_CH_ALL) {
            relay_set_all(act->relay_on);
            snprintf(line, sizeof(line), "⚡ 任务「%s」：继电器全部 %s", title,
                     act->relay_on ? "已吸合（通电）" : "已断开");
        } else {
            relay_set((relay_id_t)(act->relay_ch - 1), act->relay_on);
            snprintf(line, sizeof(line), "⚡ 任务「%s」：继电器 %d %s", title,
                     (int)act->relay_ch, act->relay_on ? "已吸合（通电）" : "已断开");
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
        bsp_backlight_set_duty((uint8_t)duty);
        snprintf(line, sizeof(line), "⚡ 任务「%s」：背光已调到 %d%%", title, duty);
        break;
    }
    case TASK_ACT_REMIND:
        snprintf(line, sizeof(line), "⚡ 任务「%s」：该做了", title);
        break;
    default:
        return;
    }

    ESP_LOGI(TAG, "%s", line);
    task_notify(line);
}

/* ---------------------------------------------------------------- 三类任务 */

/**
 * @brief 一次性任务做完了：从表里删掉，顺带把位置腾出来。
 *
 * 删在通知之前 —— 通知里说「已从任务栏移除」时，它确实已经不在表里了。
 */
static void finish_once(const task_t *t)
{
    char title[TASK_TITLE_MAX];
    char line[128];

    snprintf(title, sizeof(title), "%s", t->title);
    task_delete(t->id);

    snprintf(line, sizeof(line), "✅ 任务「%s」已完成，已从任务栏移除", title);
    ESP_LOGI(TAG, "%s", line);
    task_notify(line);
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

/** 定时任务：到点做一次，或每隔一段时间做一次。 */
static void tick_timer(task_t *t, int64_t now)
{
    if (t->state != TASK_ST_PENDING) {
        return;
    }
    if (now < 0 || t->due_at > now) {
        return; /* 还没校时，或者还没到点 */
    }
    if (!budget_left(t) || !gap_ok(t, now)) {
        return;
    }

    run_action(&t->action, t->title);
    t->run_count++;
    t->last_run_at = now;

    if (task_is_once(t)) {
        /* 一次性任务：做完就删，卡片随之消失，不占任务栏位置 */
        finish_once(t);
        return;
    }
    if (t->period_sec > 0) {
        /* 从现在重新排下一次：设备卡住很久之后恢复，也只补一次，不会堆积 */
        t->due_at = now + t->period_sec;
    } else {
        t->state = TASK_ST_DONE;
    }
    task_commit(t->id);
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
 */
static void tick_cond(task_t *t, int64_t now)
{
    if (t->state != TASK_ST_PENDING) {
        return;
    }
    float temp = 0.0f;
    if (sensor_read_temperature(&temp) != ESP_OK) {
        return; /* 传感器没插或读数还不稳 */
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

    run_action(&t->action, t->title);
    t->run_count++;
    t->last_run_at = now;
    t->cond_since = 0;
    t->cond_fired = 1;

    if (!budget_left(t)) {
        t->state = TASK_ST_DONE;
    }
    task_commit(t->id);
}

/**
 * @brief 流程走完了：一次性就删，每天重复就排到明天同一时刻。
 */
static void flow_finished(task_t *t, int64_t now)
{
    t->run_count++;
    t->last_run_at = now;

    if (t->daily_hour != 0xFF) {
        /* 「每天几点」：整个流程明天同一时刻再跑一遍 */
        t->state = TASK_ST_PENDING;
        t->cur_step = 0;
        t->due_at = task_next_daily(now, t->daily_hour, t->daily_min);
        task_commit(t->id);
        return;
    }
    if (task_is_once(t)) {
        /* 流程是一次性的：走完就删 */
        finish_once(t);
        return;
    }
    t->state = TASK_ST_DONE;
    task_commit(t->id);
}

/**
 * @brief 流程任务：一串动作按顺序走，每步之前按步长的设定等一等。
 *
 * 每一步都可以带条件（温度阈值）。**条件不满足就停在那一步等着** ——
 * 流程的顺序不能乱跳，后面的步骤等前面的条件满足再说。
 */
static void tick_flow(task_t *t, int64_t now)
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
        task_commit(t->id);
        return;
    }
    if (t->state != TASK_ST_RUNNING) {
        return;
    }
    if (t->due_at > now) {
        return;
    }
    if (t->cur_step >= t->step_count) {
        flow_finished(t, now);
        return;
    }

    /* 这一步带条件吗？不满足就停在这儿等着，下一秒再看 */
    const task_step_t *step = &t->steps[t->cur_step];
    if (step->has_cond) {
        float temp = 0.0f;
        if (sensor_read_temperature(&temp) != ESP_OK) {
            return; /* 传感器读不到，等下一轮 */
        }
        bool hit = (step->cond_above != 0) ? (temp > step->cond_temp)
                                         : (temp < step->cond_temp);
        if (!hit) {
            return; /* 条件不满足：流程卡在这一步 */
        }
    }

    run_action(&step->act, t->title);
    t->cur_step++;
    if (t->cur_step >= t->step_count) {
        flow_finished(t, now);
        return;
    }
    t->due_at = now + t->steps[t->cur_step].wait_sec;
    task_commit(t->id);
}

/* ---------------------------------------------------------------- 调度任务 */

static void tick_task(void *arg)
{
    (void)arg;
    while (true) {
        int64_t now = task_now();
        /* 从后往前扫：一次性任务做完会被删掉（后面的元素往前挪一位），
           从后往前删才不会漏掉紧挨着的那一条。 */
        for (int i = task_slot_count() - 1; i >= 0; i--) {
            task_t *t = task_slot(i);
            if (t == NULL) {
                continue;
            }
            switch ((task_type_t)t->type) {
            case TASK_TYPE_TIMER:
                tick_timer(t, now);
                break;
            case TASK_TYPE_COND:
                tick_cond(t, now);
                break;
            case TASK_TYPE_FLOW:
                tick_flow(t, now);
                break;
            default:
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(TICK_PERIOD_MS));
    }
}

esp_err_t task_init(void)
{
    ESP_LOGI(TAG, "任务模块初始化");

    int max = 0;
    task_t *table = task_table(&max);
    int count = 0;
    esp_err_t err = task_store_load(table, max, &count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读任务表失败：%s", esp_err_to_name(err));
        return err;
    }
    task_loaded(count);

    BaseType_t ret = xTaskCreate(tick_task, "task_tick", SCHED_STACK, NULL, SCHED_PRIO, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "创建调度任务失败");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "调度任务已起，恢复 %d 条任务", count);
    return ESP_OK;
}
