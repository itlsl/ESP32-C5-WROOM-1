/**
 * @file task_internal.h
 * @brief task 组件内部接口：表与判定（task.c）、调度执行（task_sched.c）、
 *        持久化（task_store.c）三者之间用。对外接口在 taskmgr.h。
 */
#pragma once

#include "taskmgr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 持久化 */

/**
 * @brief 从 NVS 把任务表读回来。读不到就是空表（不是错误）。
 *
 * 直接写进任务表本体（task_table 给的那个数组），不另开临时数组 ——
 * 临时数组也是 7KB 静态 BSS，白占内部 RAM。
 */
esp_err_t task_store_load(task_t *out, int max, int *out_count);

/** 写一条任务到 NVS。 */
esp_err_t task_store_save(const task_t *t);

/** 从 NVS 删掉一条任务。 */
esp_err_t task_store_remove(uint32_t id);

/* ---------------------------------------------------------------- 调度器用 */

/**
 * @brief 任务表本体。
 *
 * @param max 输出：最多能装几条
 * @return 表的首地址
 */
task_t *task_table(int *max);

/** 加载完成后记账：条数与下一个编号。 */
void task_loaded(int count);

/** 取表里第 index 条任务；没有就返回 NULL。 */
task_t *task_slot(int index);

/** 表里的条数。 */
int task_slot_count(void);

/** 任务被改过了，落盘。 */
void task_commit(uint32_t id);

/** 现在几点（epoch 秒）；没有墙钟时返回 -1。 */
int64_t task_now(void);

/** 下一次「几点几分」的 epoch 秒（本地时区，UTC+8）。 */
int64_t task_next_daily(int64_t now, int hour, int min);

/**
 * @brief 任务执行完了，通知一声（往会话里冒一条）。
 *
 * 通知回调由上层注册 —— task 不认识 agent，agent 也不认识 task 的实现细节。
 */
void task_notify(const char *text);

#ifdef __cplusplus
}
#endif
