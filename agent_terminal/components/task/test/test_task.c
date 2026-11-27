/**
 * @file test_task.c
 * @brief 任务判定层的主机端单元测试。
 *
 * 重点是「**该拒的一定要拒**」：任务一旦建错，模型会在几分钟后真的动继电器，
 * 硬件在环验一次的代价太大。
 *
 * 编译运行见同目录的 run_host_test.sh。
 */
#include <stdio.h>
#include <string.h>

#include "task_internal.h"
#include "taskmgr.h"

static int g_failures;

#define CHECK(cond, fmt, ...)                            \
    do {                                                 \
        if (!(cond)) {                                   \
            printf("  ✗ " fmt "\n", ##__VA_ARGS__);     \
            g_failures++;                                \
        }                                                \
    } while (0)

/** 假墙钟：固定在一个已知时刻（2026-01-01 08:00:00 UTC）。 */
#define FAKE_NOW 1767254400LL

static int64_t fake_now(void)
{
    return FAKE_NOW;
}

/** 一个什么都能用的定时任务请求。 */
static task_req_t base_timer(void)
{
    task_req_t r;
    memset(&r, 0, sizeof(r));
    r.type = TASK_TYPE_TIMER;
    snprintf(r.title, sizeof(r.title), "半小时后关灯");
    snprintf(r.source, sizeof(r.source), "半小时后把灯关掉");
    r.delay_minutes = 30;
    r.daily_hour = -1;
    r.daily_min = -1;
    r.act.act = TASK_ACT_RELAY;
    r.act.relay_ch = 1;
    r.act.relay_on = false;
    return r;
}

/* ---------------------------------------------------------------- 定时任务 */

static void test_timer_accept(void)
{
    printf("定时任务：合法参数被接受\n");
    char reason[72];

    task_req_t r = base_timer();
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "相对延时应该放行：%s", reason);

    r = base_timer();
    r.delay_minutes = 0;
    r.daily_hour = 22;
    r.daily_min = 0;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "每天几点应该放行：%s", reason);
}

static void test_timer_reject(void)
{
    printf("定时任务：不合法参数被拒绝\n");
    char reason[72];

    task_req_t r = base_timer();
    r.daily_hour = 22;
    r.daily_min = 30;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "延时和每天几点同时给应该拒");

    r = base_timer();
    r.delay_minutes = 0;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "什么都不给应该拒");

    r = base_timer();
    r.delay_minutes = 43201;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "延迟超过 30 天应该拒");

    r = base_timer();
    r.repeat_minutes = 2;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "重复间隔小于 5 分钟应该拒");

    r = base_timer();
    r.delay_minutes = 0;
    r.daily_hour = 22;
    r.daily_min = 0;
    r.repeat_minutes = 60;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "每天几点又给重复间隔应该拒");

    r = base_timer();
    r.daily_hour = 24;
    r.delay_minutes = 0;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "小时数 24 应该拒");
}

/* ---------------------------------------------------------------- 动作参数 */

static void test_action_params(void)
{
    printf("动作参数：通道拒绝、亮度钳制\n");
    char reason[72];

    task_req_t r = base_timer();
    r.act.relay_ch = 3;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "继电器通道 3 必须拒绝，不能钳到 1");

    r = base_timer();
    r.act.relay_ch = 0;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "继电器通道 0 必须拒绝");

    r = base_timer();
    r.act.relay_ch = 2;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "通道 2 应该放行：%s", reason);

    r = base_timer();
    r.act.act = TASK_ACT_BACKLIGHT;
    r.act.relay_ch = 0;
    r.act.duty = 150;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "亮度超范围应该钳制而不是拒绝：%s", reason);
    CHECK(r.act.duty == 100, "亮度应该被钳到 100，实际 %d", r.act.duty);

    r.act.duty = -5;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "负亮度应该钳制：%s", reason);
    CHECK(r.act.duty == 0, "亮度应该被钳到 0，实际 %d", r.act.duty);
}

/* ---------------------------------------------------------------- 条件任务 */

static void test_cond(void)
{
    printf("条件任务\n");
    char reason[72];

    task_req_t r;
    memset(&r, 0, sizeof(r));
    r.type = TASK_TYPE_COND;
    snprintf(r.title, sizeof(r.title), "太热就开风扇");
    r.daily_hour = -1;
    r.daily_min = -1;
    r.cond_temp = 30.0f;
    r.cond_above = 1;
    r.cond_hold_minutes = 2;
    r.act.act = TASK_ACT_RELAY;
    r.act.relay_ch = 2;
    r.act.relay_on = true;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "合法条件任务应该放行：%s", reason);

    r.cond_temp = 150.0f;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "温度阈值 150 应该拒");

    r.cond_temp = 30.0f;
    r.delay_minutes = 10;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "条件任务给了时间应该拒");
}

/* ---------------------------------------------------------------- 流程任务 */

static void test_flow(void)
{
    printf("流程任务\n");
    char reason[72];

    task_req_t r;
    memset(&r, 0, sizeof(r));
    r.type = TASK_TYPE_FLOW;
    snprintf(r.title, sizeof(r.title), "开灯五分钟再关");
    r.daily_hour = -1;
    r.daily_min = -1;
    r.step_count = 2;
    r.steps[0].act.act = TASK_ACT_RELAY;
    r.steps[0].act.relay_ch = 1;
    r.steps[0].act.relay_on = true;
    r.steps[0].wait_sec = 0;
    r.steps[1].act.act = TASK_ACT_RELAY;
    r.steps[1].act.relay_ch = 1;
    r.steps[1].act.relay_on = false;
    r.steps[1].wait_sec = 300;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "合法流程应该放行：%s", reason);

    r.step_count = 0;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "零步应该拒");

    r.step_count = TASK_STEP_MAX + 1;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "步数超上限应该拒");

    r.step_count = 2;
    r.steps[1].act.relay_ch = 5;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "步骤里的非法通道应该拒");

    r.steps[1].act.relay_ch = 1;
    r.repeat_minutes = 60;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "流程任务不支持重复");
}

/* ---------------------------------------------------------------- 通用 */

static void test_common(void)
{
    printf("通用判定\n");
    char reason[72];

    task_req_t r = base_timer();
    r.title[0] = '\0';
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "空标题应该拒");

    r = base_timer();
    r.type = 99;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "未知类型应该拒");

    CHECK(task_check(NULL, reason, sizeof(reason)) != ESP_OK, "空请求应该拒");
}

/* ---------------------------------------------------------------- 表操作 */

static void test_table(void)
{
    printf("任务表：增删查改\n");

    uint32_t id = 0;
    task_req_t r = base_timer();
    CHECK(task_add(&r, &id) == ESP_OK, "应该能建任务");
    CHECK(id != 0, "任务编号不该是 0");
    CHECK(task_count() == 1, "任务数应该��� 1，实际 %d", task_count());

    task_t got;
    CHECK(task_get(id, &got) == ESP_OK, "应该能按编号取到");
    CHECK(strcmp(got.title, "半小时后关灯") == 0, "标题不对：%s", got.title);
    CHECK(got.due_at == FAKE_NOW + 30 * 60, "到期时刻不对：%lld", (long long)got.due_at);

    task_t list[TASK_MAX];
    CHECK(task_list(list, TASK_MAX) == 1, "列表里应该有一条");

    CHECK(task_set_paused(id, true) == ESP_OK, "应该能暂停");
    CHECK(task_get(id, &got) == ESP_OK, "暂停后还能取到");
    CHECK(got.state == TASK_ST_PAUSED, "状态应该是已暂停，实际 %d", got.state);
    CHECK(task_set_paused(id, false) == ESP_OK, "应该能恢复");
    CHECK(task_get(id, &got) == ESP_OK, "恢复后还能取到");
    CHECK(got.state == TASK_ST_PENDING, "状态应该是待执行，实际 %d", got.state);

    CHECK(task_delete(id) == ESP_OK, "应该能删");
    CHECK(task_count() == 0, "删完应该没任务了，实际 %d", task_count());
    CHECK(task_get(id, &got) == ESP_ERR_NOT_FOUND, "删完应该取不到");
    CHECK(task_delete(id) == ESP_ERR_NOT_FOUND, "再删一次应该报找不到");
}

static void test_table_full(void)
{
    printf("任务表：满了会拒绝\n");

    task_req_t r = base_timer();
    for (int i = 0; i < TASK_MAX; i++) {
        CHECK(task_add(&r, NULL) == ESP_OK, "第 %d 条应该能建", i);
    }
    CHECK(task_count() == TASK_MAX, "应该有 %d 条，实际 %d", TASK_MAX, task_count());

    /* 满了 → 拒绝，不能默默挤掉老的 */
    CHECK(task_add(&r, NULL) == ESP_ERR_NO_MEM, "满了应该拒绝新建");
    CHECK(task_count() == TASK_MAX, "不该悄悄挤掉老的，实际 %d", task_count());
}

static void test_reclaim(void)
{
    printf("任务表：已完成的任务可以让位\n");

    /* 清空 */
    while (task_count() > 0) {
        task_t one;
        task_list(&one, 1);
        task_delete(one.id);
    }

    task_req_t r = base_timer();
    task_add(&r, NULL);
    for (int i = 0; i < TASK_MAX - 1; i++) {
        task_add(&r, NULL);
    }
    CHECK(task_count() == TASK_MAX, "应该满");

    /* 把最早那条标成已完成 —— 公开接口没有「标记完成」，
       这里直接改表（task_internal.h 是组件内部头，测试能拿到表本体） */
    int max = 0;
    task_t *table = task_table(&max);
    table[0].state = TASK_ST_DONE;

    CHECK(task_add(&r, NULL) == ESP_OK, "有已完成的任务时应该能腾出位置");
    CHECK(task_count() == TASK_MAX, "建完还是满的，实际 %d", task_count());
}

/* ---------------------------------------------------------------- 无墙钟 */

static void test_no_wallclock(void)
{
    printf("没有墙钟时：定时任务建不了，条件任务可以\n");

    while (task_count() > 0) {
        task_t one;
        task_list(&one, 1);
        task_delete(one.id);
    }

    task_set_now_cb(NULL); /* 断掉时间源 */
    task_req_t r = base_timer();
    CHECK(task_add(&r, NULL) == ESP_ERR_INVALID_STATE, "没校时时定时任务应该建不了");

    task_req_t c;
    memset(&c, 0, sizeof(c));
    c.type = TASK_TYPE_COND;
    snprintf(c.title, sizeof(c.title), "太热就开风扇");
    c.daily_hour = -1;
    c.daily_min = -1;
    c.cond_temp = 30.0f;
    c.cond_above = 1;
    c.act.act = TASK_ACT_RELAY;
    c.act.relay_ch = 2;
    c.act.relay_on = true;
    CHECK(task_add(&c, NULL) == ESP_OK, "没校时时条件任务应该能建");

    task_set_now_cb(fake_now);
}

int main(void)
{
    task_set_now_cb(fake_now);

    test_timer_accept();
    test_timer_reject();
    test_action_params();
    test_cond();
    test_flow();
    test_common();
    test_table();
    test_table_full();
    test_reclaim();
    test_no_wallclock();

    if (g_failures == 0) {
        printf("\n全部通过\n");
        return 0;
    }
    printf("\n%d 项失败\n", g_failures);
    return 1;
}
