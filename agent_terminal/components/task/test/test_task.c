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

#include "arb.h"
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

/** 清空任务表（规则和卡片一起清）。 */
static void clear_all(void)
{
    /* 用 task_clear_all() 而不是逐条 task_delete()：
       手工塞进队列的卡片没有对应规则，逐条删规则清不掉它们。 */
    task_clear_all(NULL, NULL);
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
    r.act.relay_ch = -1;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "继电器通道 -1 必须拒绝");

    r = base_timer();
    r.act.relay_ch = RELAY_CH_ALL;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "通道 0（全部）应该放行：%s", reason);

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

/* ---------------------------------------------------------------- 冲突处理 */

/** 抓最后一条通知（冲突提示就是走通知发出去的）。 */
static char s_last_notify[512];

static void capture_notify(const char *text, void *ctx)
{
    (void)ctx;
    snprintf(s_last_notify, sizeof(s_last_notify), "%s", text ? text : "");
}

/** 一个条件任务请求。 */
static task_req_t base_cond(float temp, bool above, bool on)
{
    task_req_t r;
    memset(&r, 0, sizeof(r));
    r.type = TASK_TYPE_COND;
    snprintf(r.title, sizeof(r.title), "温度条件");
    snprintf(r.source, sizeof(r.source), "温度到了就动继电器");
    r.daily_hour = -1;
    r.daily_min = -1;
    r.cond_temp = temp;
    r.cond_above = above ? 1 : 0;
    r.act.act = TASK_ACT_RELAY;
    r.act.relay_ch = 1;
    r.act.relay_on = on;
    return r;
}

/**
 * @brief 条件任务冲突：后说的赢，旧的**留着**。
 *
 * 「低于 28 度开继电器」+「高于 25 度关继电器」—— 阈值区间有重叠，
 * 是真冲突。但条件任务是循环的（一直盯着温度），旧的不该被删：
 * 后说的那条随时可能被改、被暂停、被删，旧的得还在原地等着。
 */
static void test_conflict_cond(void)
{
    printf("冲突：条件任务让位，旧任务留着\n");
    clear_all();
    task_set_notify_cb(capture_notify, NULL);

    task_req_t a = base_cond(28.0f, false, true); /* 低于 28 开 */
    uint32_t id_a = 0;
    CHECK(task_add(&a, &id_a) == ESP_OK, "第一条该建得起来");
    CHECK(task_count() == 1, "该有 1 条，实际 %d", task_count());

    task_req_t b = base_cond(25.0f, true, false); /* 高于 25 关（后说的） */
    uint32_t id_b = 0;
    CHECK(task_add(&b, &id_b) == ESP_OK, "第二条该建得起来");

    CHECK(task_count() == 2, "两条都该留着，实际 %d", task_count());
    task_t t;
    CHECK(task_get(id_a, &t) == ESP_OK, "旧的条件任务该留着（条件再满足时照常参与）");
    CHECK(task_get(id_b, &t) == ESP_OK, "后说的那条该留着");

    /* 提示要说清楚：谁说了算、旧的怎么办 */
    CHECK(strstr(s_last_notify, "冲突了") != NULL, "提示该说明冲突了：%s", s_last_notify);
    CHECK(strstr(s_last_notify, "让给它") != NULL, "提示该说明旧的让位而不是被删：%s",
          s_last_notify);
}

/**
 * @brief 一次性定时任务冲突：旧的**删掉**（它永远执行不了）。
 */
static void test_conflict_once_timer(void)
{
    printf("冲突：一次性定时任务被删\n");
    clear_all();

    task_req_t a = base_timer(); /* 30 分钟后关继电器1（一次性） */
    a.act.relay_on = false;
    uint32_t id_a = 0;
    CHECK(task_add(&a, &id_a) == ESP_OK, "第一条该建得起来");

    task_req_t b = base_timer(); /* 同一时刻，开继电器1（后说的） */
    b.act.relay_on = true;
    uint32_t id_b = 0;
    CHECK(task_add(&b, &id_b) == ESP_OK, "第二条该建得起来");

    CHECK(task_count() == 1, "冲突后该只剩 1 条，实际 %d", task_count());
    task_t t;
    CHECK(task_get(id_a, &t) != ESP_OK, "旧的一次性任务该被删掉");
    CHECK(task_get(id_b, &t) == ESP_OK, "后说的那条该留着");
}

/**
 * @brief 循环定时任务冲突：旧的**留着**（到点时不执行，让给后说的）。
 */
static void test_conflict_repeat_timer(void)
{
    printf("冲突：循环定时任务留着不执行\n");
    clear_all();

    task_req_t a = base_timer(); /* 每 60 分钟关一次 */
    a.repeat_minutes = 60;
    a.act.relay_on = false;
    uint32_t id_a = 0;
    CHECK(task_add(&a, &id_a) == ESP_OK, "第一条该建得起来");

    task_req_t b = base_timer(); /* 同一时刻，每 60 分钟开一次（后说的） */
    b.repeat_minutes = 60;
    b.act.relay_on = true;
    uint32_t id_b = 0;
    CHECK(task_add(&b, &id_b) == ESP_OK, "第二条该建得起来");

    CHECK(task_count() == 2, "循环任务冲突不该删人，实际 %d 条", task_count());
    task_t t;
    CHECK(task_get(id_a, &t) == ESP_OK, "旧的循环任务该留着");
    CHECK(task_get(id_b, &t) == ESP_OK, "后说的那条该留着");
    CHECK(strstr(s_last_notify, "让给它") != NULL,
          "提示该说明旧的让位了：%s", s_last_notify);
}

/**
 * @brief 两条任务要的是同一个值 → 不算冲突，一条都不该删。
 */
static void test_no_conflict_same_value(void)
{
    printf("冲突：同一个值不算打架\n");
    clear_all();

    task_req_t a = base_timer();
    a.act.relay_on = true;
    uint32_t id_a = 0;
    CHECK(task_add(&a, &id_a) == ESP_OK, "第一条该建得起来");

    task_req_t b = base_timer();
    b.act.relay_on = true; /* 同样是打开继电器1 */
    uint32_t id_b = 0;
    CHECK(task_add(&b, &id_b) == ESP_OK, "第二条该建得起来");

    CHECK(task_count() == 2, "同一个值不该删任何一条，实际 %d 条", task_count());
    task_t t;
    CHECK(task_get(id_a, &t) == ESP_OK, "第一条该还在");
    CHECK(task_get(id_b, &t) == ESP_OK, "第二条该还在");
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

    /* 等待时间上限：一小时 */
    r.repeat_minutes = 0;
    r.steps[1].wait_sec = TASK_STEP_WAIT_MAX;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "等一小时应该放行：%s", reason);
    r.steps[1].wait_sec = TASK_STEP_WAIT_MAX + 1;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "等超过一小时应该拒");
    r.steps[1].wait_sec = 300;

    /* 条件步：阈值要对 */
    r.steps[1].has_cond = 1;
    r.steps[1].cond_above = 1;
    r.steps[1].cond_temp = 30.0f;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "带条件的步骤应该放行：%s", reason);
    r.steps[1].cond_temp = 150.0f;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "阈值 150 度应该拒");
    r.steps[1].cond_temp = 30.0f;
    r.steps[1].has_cond = 0;

    /* 每天几点开始的流程：合法，但不能同时给延迟 */
    r.daily_hour = 22;
    r.daily_min = 0;
    CHECK(task_check(&r, reason, sizeof(reason)) == ESP_OK, "每天几点的流程应该放行：%s", reason);
    r.delay_minutes = 5;
    CHECK(task_check(&r, reason, sizeof(reason)) != ESP_OK, "同时给延迟和每天几点应该拒");
}

static void test_flow_summary(void)
{
    printf("流程摘要：把每一步说成人话\n");
    char buf[128];

    task_t t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_TYPE_FLOW;
    t.step_count = 3;

    t.steps[0].act.act = TASK_ACT_RELAY;
    t.steps[0].act.relay_ch = 1;
    t.steps[0].act.relay_on = true;

    t.steps[1].act.act = TASK_ACT_RELAY;
    t.steps[1].act.relay_ch = 1;
    t.steps[1].act.relay_on = false;
    t.steps[1].wait_sec = 300;

    t.steps[2].act.act = TASK_ACT_RELAY;
    t.steps[2].act.relay_ch = 2;
    t.steps[2].act.relay_on = true;
    t.steps[2].has_cond = 1;
    t.steps[2].cond_above = 1;
    t.steps[2].cond_temp = 30.0f;

    task_describe_one(&t, buf, sizeof(buf));
    CHECK(strstr(buf, "共3步") != NULL, "应该说有几步：%s", buf);
    CHECK(strstr(buf, "继电器1通电") != NULL, "第一步该说清做什么：%s", buf);
    CHECK(strstr(buf, "5 分钟") != NULL, "等待时间该写出来（换算成分钟）：%s", buf);
    CHECK(strstr(buf, "高于30") != NULL, "条件该写出来：%s", buf);
    CHECK(strstr(buf, "未知动作") == NULL, "流程不该出现「未知动作」：%s", buf);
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
    clear_all();

    /* 装满：5 个需求 × 每组 3 条 = 15 条底层规则 */
    for (int g = 0; g < TASK_GROUP_MAX; g++) {
        uint32_t gid = task_group_alloc();
        for (int r = 0; r < TASK_RULES_PER_GROUP_MAX; r++) {
            task_req_t req = base_timer();
            req.group_id = gid;
            snprintf(req.title, sizeof(req.title), "需求 %d 规则 %d", g, r);
            CHECK(task_add(&req, NULL) == ESP_OK, "第 %d 组的第 %d 条应该能建", g, r);
        }
    }
    CHECK(task_count() == TASK_MAX, "应该有 %d 条，实际 %d", TASK_MAX, task_count());
    CHECK(task_group_count() == TASK_GROUP_MAX, "应该有 %d 个需求，实际 %d", TASK_GROUP_MAX,
          task_group_count());

    /* 满了 → 拒绝，不能默默挤掉老的 */
    task_req_t r = base_timer();
    CHECK(task_add(&r, NULL) == ESP_ERR_NO_MEM, "满了应该拒绝新建");
    CHECK(task_count() == TASK_MAX, "不该悄悄挤掉老的，实际 %d", task_count());
}

static void test_reclaim(void)
{
    printf("任务表：已完成的任务可以让位\n");
    clear_all();

    /* 装满 */
    for (int g = 0; g < TASK_GROUP_MAX; g++) {
        uint32_t gid = task_group_alloc();
        for (int r = 0; r < TASK_RULES_PER_GROUP_MAX; r++) {
            task_req_t req = base_timer();
            req.group_id = gid;
            snprintf(req.title, sizeof(req.title), "需求 %d 规则 %d", g, r);
            task_add(&req, NULL);
        }
    }
    CHECK(task_count() == TASK_MAX, "应该满");

    /* 把最早那条标成已完成 —— 公开接口没有「标记完成」，
       这里直接改表（task_internal.h 是组件内部头，测试能拿到表本体） */
    int max = 0;
    task_t *table = task_table(&max);
    table[0].state = TASK_ST_DONE;

    /* 但需求条数也满了 —— 已完成的只是腾出**底层**位置，
       腾不出需求位置（任务栏还是 5 条） */
    task_req_t r = base_timer();
    CHECK(task_add(&r, NULL) == ESP_ERR_NO_MEM, "需求满了还是应该拒绝");
    clear_all();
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

/* ---------------------------------------------------------------- 需求组 */

static void test_group(void)
{
    printf("需求组：一个需求 = 一个组，组里几条规则\n");
    clear_all();

    /* 「低于25度开继电器，高于则关」→ 两条规则，一个组 */
    uint32_t gid = task_group_alloc();

    task_req_t low;
    memset(&low, 0, sizeof(low));
    low.type = TASK_TYPE_COND;
    low.group_id = gid;
    snprintf(low.title, sizeof(low.title), "温度自动控制");
    low.daily_hour = -1;
    low.daily_min = -1;
    low.cond_temp = 25.0f;
    low.cond_above = 0;
    low.act.act = TASK_ACT_RELAY;
    low.act.relay_ch = RELAY_CH_ALL;
    low.act.relay_on = true;
    CHECK(task_add(&low, NULL) == ESP_OK, "低温那条规则应该能建");

    task_req_t high;
    memset(&high, 0, sizeof(high));
    high.type = TASK_TYPE_COND;
    high.group_id = gid;
    snprintf(high.title, sizeof(high.title), "温度自动控制");
    high.daily_hour = -1;
    high.daily_min = -1;
    high.cond_temp = 25.0f;
    high.cond_above = 1;
    high.act.act = TASK_ACT_RELAY;
    high.act.relay_ch = RELAY_CH_ALL;
    high.act.relay_on = false;
    CHECK(task_add(&high, NULL) == ESP_OK, "高温那条规则应该能建");

    CHECK(task_count() == 2, "底层应该有两条规则，实际 %d", task_count());
    CHECK(task_group_count() == 1, "应该只有一个需求组，实际 %d", task_group_count());

    task_group_t grp;
    CHECK(task_group_at(0, &grp) == ESP_OK, "应该能取到组");
    CHECK(grp.group_id == gid, "组号不对");
    CHECK(grp.task_count == 2, "组里应该两条规则，实际 %d", grp.task_count);
    CHECK(strcmp(grp.title, "温度自动控制") == 0, "组标题不对：%s", grp.title);
    CHECK((grp.type_mask & (1u << TASK_TYPE_COND)) != 0, "类型掩码应该含条件");

    /* 组里的规则要按创建顺序排（先建的在前） */
    CHECK(grp.task_ids[0] < grp.task_ids[1], "规则顺序应该按创建顺序，实际 %u 在 %u 前",
          (unsigned)grp.task_ids[0], (unsigned)grp.task_ids[1]);

    /* 删组 = 删整条需求 */
    CHECK(task_delete_group(gid) == ESP_OK, "删组应该成功");
    CHECK(task_count() == 0, "删完应该空了，实际 %d", task_count());
    CHECK(task_group_count() == 0, "组数应该归零");
}

static void test_group_limits(void)
{
    printf("需求组：需求条数有上限，满了拒绝新建\n");
    clear_all();

    /* 装满 TASK_GROUP_MAX 个需求 */
    uint32_t gids[TASK_GROUP_MAX];
    for (int i = 0; i < TASK_GROUP_MAX; i++) {
        gids[i] = task_group_alloc();
        task_req_t r = base_timer();
        r.group_id = gids[i];
        CHECK(task_add(&r, NULL) == ESP_OK, "第 %d 个需求应该能建", i);
    }
    CHECK(task_group_count() == TASK_GROUP_MAX, "应该有 %d 个需求，实际 %d",
          TASK_GROUP_MAX, task_group_count());

    /* 再来一个新需求 → 拒 */
    uint32_t gid = task_group_alloc();
    task_req_t r = base_timer();
    r.group_id = gid;
    CHECK(task_add(&r, NULL) == ESP_ERR_NO_MEM, "需求满了应该拒绝新建");

    /* 但往已有需求里加规则不受这个限制 —— 只要没超每组规则数上限 */
    task_req_t more = base_timer();
    more.group_id = gids[0];
    snprintf(more.title, sizeof(more.title), "半小时后关灯（补充）");
    CHECK(task_add(&more, NULL) == ESP_OK, "往已有需求里加规则应该放行");
    CHECK(task_group_count() == TASK_GROUP_MAX, "需求数不该变，实际 %d", task_group_count());

    /* 每组规则数有上限：gids[0] 已经 2 条了，再加第 3 条还行，第 4 条就该拒 */
    task_req_t third = base_timer();
    third.group_id = gids[0];
    snprintf(third.title, sizeof(third.title), "第 3 条规则");
    CHECK(task_add(&third, NULL) == ESP_OK, "第 3 条规则应该能建");

    task_req_t fourth = base_timer();
    fourth.group_id = gids[0];
    snprintf(fourth.title, sizeof(fourth.title), "第 4 条规则");
    CHECK(task_add(&fourth, NULL) == ESP_ERR_NO_MEM, "第 4 条规则应该被拒");

    clear_all();
}

static void test_group_pause(void)
{
    printf("需求组：暂停整条需求\n");
    clear_all();

    uint32_t gid = task_group_alloc();
    task_req_t r = base_timer();
    r.group_id = gid;
    uint32_t id = 0;
    CHECK(task_add(&r, &id) == ESP_OK, "应该能建");

    CHECK(task_set_group_paused(gid, true) == ESP_OK, "暂停组应该成功");
    task_t got;
    CHECK(task_get(id, &got) == ESP_OK, "应该还能取到");
    CHECK(got.state == TASK_ST_PAUSED, "状态应该是已暂停，实际 %d", got.state);

    CHECK(task_set_group_paused(gid, false) == ESP_OK, "恢复组应该成功");
    CHECK(task_get(id, &got) == ESP_OK, "应该还能取到");
    CHECK(got.state == TASK_ST_PENDING, "状态应该是待执行，实际 %d", got.state);

    /* 恢复时条件任务要重新武装 —— 不然暂停期间一直满足的条件，
       恢复后再也不会触发 */
    CHECK(got.cond_fired == 0, "恢复后应该重新武装，实际 cond_fired=%d", got.cond_fired);
    CHECK(got.cond_since == 0, "恢复后计时应该清零，实际 cond_since=%lld",
          (long long)got.cond_since);

    clear_all();
}

static void test_group_pause_with_running(void)
{
    printf("需求组：正在跑的流程不能暂停，也不该被「恢复」成从头再来\n");
    clear_all();

    uint32_t gid = task_group_alloc();
    task_req_t r = base_timer();
    r.group_id = gid;
    uint32_t id1 = 0;
    CHECK(task_add(&r, &id1) == ESP_OK, "应该能建");

    /* 同一条需求里再加一条规则 */
    task_req_t r2 = base_timer();
    r2.group_id = gid;
    snprintf(r2.title, sizeof(r2.title), "第二条规则");
    uint32_t id2 = 0;
    CHECK(task_add(&r2, &id2) == ESP_OK, "第二条规则应该能建");

    /* 把第二条标成「正在执行中」—— 流程跑到某一步中间就是这个状态 */
    int max = 0;
    task_t *table = task_table(&max);
    for (int i = 0; i < max; i++) {
        if (table[i].id == id2) {
            table[i].state = TASK_ST_RUNNING;
            break;
        }
    }

    /* 暂停：整组不动。**不能改一半** —— 改了一半还返回失败，
       用户看到的是「既没暂停也没恢复」的半吊子状态 */
    CHECK(task_set_group_paused(gid, true) == ESP_ERR_INVALID_STATE,
          "有正在跑的规则时整组暂停应该失败");
    task_t got;
    CHECK(task_get(id1, &got) == ESP_OK, "应该还能取到");
    CHECK(got.state == TASK_ST_PENDING, "别的规则不该被改成暂停，实际 %d", got.state);
    CHECK(task_get(id2, &got) == ESP_OK, "应该还能取到");
    CHECK(got.state == TASK_ST_RUNNING, "正在跑的状态不该变，实际 %d", got.state);

    /* 恢复：正在跑的流程**不能**被改成 PENDING ——
       调度器会把 PENDING 当成「刚到点」，从第 0 步重跑一遍，
       那是重启，不是恢复 */
    CHECK(task_set_group_paused(gid, false) == ESP_ERR_INVALID_STATE,
          "没暂停的东西不该恢复成功");
    CHECK(task_get(id2, &got) == ESP_OK, "应该还能取到");
    CHECK(got.state == TASK_ST_RUNNING, "正在跑的状态还是原样，实际 %d", got.state);

    clear_all();
}

static void test_group_overflow(void)
{
    printf("需求组：老数据迁移时超出上限的老需求要丢掉\n");
    clear_all();

    /* 模拟老数据：group_id 全是 0（迁移时每条自成一组），
       条数比任务栏能装的多。直接写表 —— task_add 自己就会拦超限的 */
    int max = 0;
    task_t *table = task_table(&max);
    for (int i = 0; i < TASK_GROUP_MAX + 2; i++) {
        memset(&table[i], 0, sizeof(task_t));
        table[i].id = (uint32_t)(i + 1);
        table[i].group_id = 0;
        table[i].type = TASK_TYPE_TIMER;
        table[i].state = TASK_ST_PENDING;
        table[i].created_at = 1000 + i;
        snprintf(table[i].title, sizeof(table[i].title), "老需求 %d", i);
    }

    /* 重新走一遍加载流程（相当于重启） */
    task_loaded(TASK_GROUP_MAX + 2);
    CHECK(task_group_count() == TASK_GROUP_MAX, "迁移后应该只剩 %d 个需求，实际 %d",
          TASK_GROUP_MAX, task_group_count());
    CHECK(task_count() == TASK_GROUP_MAX, "多余的规则应该一起丢掉，实际 %d", task_count());

    /* 留的是最新的那几条 */
    task_t kept;
    CHECK(task_get_at(0, &kept) == ESP_OK, "应该还有任务");
    CHECK(kept.created_at >= 1000 + 2, "应该保留较新的需求，实际 %lld",
          (long long)kept.created_at);

    clear_all();
}

static void test_sort_by_id(void)
{
    printf("加载后：任务要按编号排（NVS 遍历顺序不可靠）\n");
    clear_all();

    /* 模拟 NVS 乱序返回：编号 3、1、2 */
    int max = 0;
    task_t *table = task_table(&max);
    uint32_t ids[3] = {3, 1, 2};
    for (int i = 0; i < 3; i++) {
        memset(&table[i], 0, sizeof(task_t));
        table[i].id = ids[i];
        table[i].group_id = task_group_alloc();
        table[i].type = TASK_TYPE_TIMER;
        table[i].state = TASK_ST_PENDING;
        snprintf(table[i].title, sizeof(table[i].title), "任务 %u", ids[i]);
    }

    task_loaded(3);

    task_t a, b, c;
    CHECK(task_get(1, &a) == ESP_OK, "应该有任务 1");
    CHECK(task_get(2, &b) == ESP_OK, "应该有任务 2");
    CHECK(task_get(3, &c) == ESP_OK, "应该有任务 3");
    CHECK(task_get_at(0, &a) == ESP_OK, "应该能取第 0 条");
    CHECK(a.id == 1, "第 0 条应该是编号 1，实际 %u", (unsigned)a.id);
    CHECK(task_get_at(1, &b) == ESP_OK, "应该能取第 1 条");
    CHECK(b.id == 2, "第 1 条应该是编号 2，实际 %u", (unsigned)b.id);
    CHECK(task_get_at(2, &c) == ESP_OK, "应该能取第 2 条");
    CHECK(c.id == 3, "第 2 条应该是编号 3，实际 %u", (unsigned)c.id);

    clear_all();
}

static void test_describe_one(void)
{
    printf("人话描述：一句话说清一条规则\n");
    char buf[96];

    task_t t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_TYPE_COND;
    t.cond_temp = 25.0f;
    t.cond_above = 0;
    t.action.act = TASK_ACT_RELAY;
    t.action.relay_ch = RELAY_CH_ALL;
    t.action.relay_on = true;
    task_describe_one(&t, buf, sizeof(buf));
    CHECK(strstr(buf, "低于") != NULL, "应该说低于：%s", buf);
    CHECK(strstr(buf, "25") != NULL, "应该说阈值：%s", buf);
    CHECK(strstr(buf, "全部") != NULL, "全部通道该写出来：%s", buf);
}

static void test_is_once(void)
{
    printf("一次性 / 循环：做完即走 vs 一直留着\n");
    task_t t;

    memset(&t, 0, sizeof(t));
    t.type = TASK_TYPE_TIMER;
    t.period_sec = 0;
    CHECK(task_is_once(&t), "单次定时是一次性的");

    t.period_sec = 1800;
    CHECK(!task_is_once(&t), "重复定时是循环的");

    t.period_sec = 86400;
    CHECK(!task_is_once(&t), "每天几点是循环的");

    t.type = TASK_TYPE_FLOW;
    CHECK(task_is_once(&t), "流程是一次性的");

    t.type = TASK_TYPE_COND;
    CHECK(!task_is_once(&t), "条件任务是循环的");

    CHECK(!task_is_once(NULL), "空指针不该崩");
}

static void test_done_purged_on_load(void)
{
    printf("加载时清掉「已完成」的僵尸记录\n");
    clear_all();

    int max = 0;
    task_t *table = task_table(&max);
    uint32_t ids[2] = {1, 2};
    for (int i = 0; i < 2; i++) {
        memset(&table[i], 0, sizeof(task_t));
        table[i].id = ids[i];
        table[i].group_id = task_group_alloc();
        table[i].type = TASK_TYPE_TIMER;
        table[i].state = (i == 0) ? TASK_ST_DONE : TASK_ST_PENDING;
        snprintf(table[i].title, sizeof(table[i].title), "任务 %u", ids[i]);
    }

    task_loaded(2);

    task_t t;
    CHECK(task_get(1, &t) != ESP_OK, "已完成的任务不该留在表里");
    CHECK(task_get(2, &t) == ESP_OK, "待执行的任务该留着");
    CHECK(task_count() == 1, "表里应该只剩 1 条，实际 %d", task_count());

    clear_all();
}

static void test_group_seq(void)
{
    printf("任务栏序号：位置和内部组号之间换算\n");
    clear_all();

    uint32_t g1 = task_group_alloc();
    uint32_t g2 = task_group_alloc();
    uint32_t g3 = task_group_alloc();

    task_req_t req = base_timer();
    req.group_id = g1;
    CHECK(task_add(&req, NULL) == ESP_OK, "第一条应该能建");
    req.group_id = g2;
    CHECK(task_add(&req, NULL) == ESP_OK, "第二条应该能建");
    req.group_id = g3;
    CHECK(task_add(&req, NULL) == ESP_OK, "第三条应该能建");

    /* **新任务排在最前面** —— 最后建的那条是第 1 号 */
    CHECK(task_group_seq_of(g3) == 1, "最后建的那个是第 1 号，实际 %d",
          task_group_seq_of(g3));
    CHECK(task_group_seq_of(g2) == 2, "中间建的那个是第 2 号");
    CHECK(task_group_seq_of(g1) == 3, "最先建的那个排最后，是第 3 号");
    CHECK(task_group_seq_of(9999) == 0, "不存在的组没有序号");

    uint32_t gid = 0;
    CHECK(task_group_id_at(2, &gid) == ESP_OK, "应该能按序号取到组");
    CHECK(gid == g2, "第 2 号对应中间建的那个");
    CHECK(task_group_id_at(9, &gid) == ESP_ERR_NOT_FOUND, "越界的序号该找不到");
    CHECK(task_group_id_at(0, &gid) == ESP_ERR_INVALID_ARG, "序号从 1 开始");

    /* 删掉中间一个，后面的序号往前挪（位置序号） */
    CHECK(task_delete_group(g2) == ESP_OK, "删掉第 2 号");
    CHECK(task_group_seq_of(g3) == 1, "第 1 号不该动");
    CHECK(task_group_seq_of(g1) == 2, "删掉中间一个后，后面的补到第 2 号，实际 %d",
          task_group_seq_of(g1));

    clear_all();
}

/**
 * 清空任务栏：所有需求、所有规则一起倒掉。
 *
 * 这是「把任务都删了」那条命令的底座 —— 挨个删会碰上序号漂移，
 * 所以必须一步到位。
 */
static void test_clear_all(void)
{
    printf("清空任务栏：一次把需求和规则全删掉\n");
    clear_all();

    /* 两个需求：一个 1 条规则，一个 2 条规则 */
    uint32_t g1 = task_group_alloc();
    task_req_t a = base_timer();
    a.group_id = g1;
    snprintf(a.title, sizeof(a.title), "喝水提醒");
    CHECK(task_add(&a, NULL) == ESP_OK, "第一个需求应该能建");

    uint32_t g2 = task_group_alloc();
    task_req_t b = base_timer();
    b.group_id = g2;
    snprintf(b.title, sizeof(b.title), "温度自动控制");
    CHECK(task_add(&b, NULL) == ESP_OK, "第二个需求应该能建");

    task_req_t c = base_timer();
    c.group_id = g2;
    snprintf(c.title, sizeof(c.title), "温度自动控制");
    CHECK(task_add(&c, NULL) == ESP_OK, "第二个需求的第二条规则应该能建");

    CHECK(task_count() == 3, "底层应该有三条规则，实际 %d", task_count());
    CHECK(task_group_count() == 2, "应该有两个需求，实际 %d", task_group_count());

    int groups = -1;
    int rules = -1;
    task_clear_all(&groups, &rules);
    CHECK(groups == 2, "应该报删掉两条需求，实际 %d", groups);
    CHECK(rules == 3, "应该报删掉三条规则，实际 %d", rules);
    CHECK(task_count() == 0, "规则应该清空，实际 %d", task_count());
    CHECK(task_group_count() == 0, "需求应该清空，实际 %d", task_group_count());

    /* 空的时候再清一次也不该出事 */
    task_clear_all(&groups, &rules);
    CHECK(groups == 0 && rules == 0, "再清一次应该是 0 条");

    /* 清完还能继续建（组号不复用，但不影响新建） */
    task_req_t d = base_timer();
    CHECK(task_add(&d, NULL) == ESP_OK, "清空后应该还能建新任务");
    CHECK(task_group_count() == 1, "应该有一个新需求");
    clear_all();
}

/**
 * 任务栏队列：卡片、规则、序号三者的关系。
 *
 * 这是队列重构的核心约定：
 *   - 队列里一张卡 = 任务栏上一条需求，卡片挂着它下面的规则；
 *   - 序号 = 队列里的位置（删掉中间一张，后面的补上来）；
 *   - 卡片底下的规则删光了，卡片自己消失。
 */
static void test_queue(void)
{
    printf("任务栏队列：卡片、规则、序号三者的关系\n");
    clear_all();

    /* 建三个需求，各一条规则 */
    uint32_t g[3];
    const char *names[3] = {"喝水", "休息", "运动"};
    for (int i = 0; i < 3; i++) {
        g[i] = task_group_alloc();
        task_req_t r = base_timer();
        r.group_id = g[i];
        snprintf(r.title, sizeof(r.title), "%s提醒", names[i]);
        CHECK(task_add(&r, NULL) == ESP_OK, "第 %d 个需求应该能建", i + 1);
    }

    /* 队列里三张卡，**新任务排在最前面** → 顺序是倒的 */
    CHECK(task_queue_count() == 3, "队列里应该有三张卡，实际 %d", task_queue_count());
    for (int i = 0; i < 3; i++) {
        task_card_t card;
        CHECK(task_queue_at(i, &card) == ESP_OK, "应该能取到第 %d 张卡", i + 1);
        /* 第 i 张卡对应第 (2-i) 个建的需求：最后建的排最前 */
        CHECK(card.group_id == g[2 - i], "第 %d 张卡的组号不对", i + 1);
        CHECK(card.task_count == 1, "第 %d 张卡应该挂着一条规则", i + 1);
        char want[32];
        snprintf(want, sizeof(want), "%s提醒", names[2 - i]);
        CHECK(strcmp(card.title, want) == 0, "第 %d 张卡标题不对：%s", i + 1, card.title);
    }
    CHECK(task_group_seq_of(g[2]) == 1, "最后建的那个是第 1 号");

    /* 删掉中间那个 → 后面往前挪，序号重排 */
    CHECK(task_delete_group(g[1]) == ESP_OK, "删中间那个应该成功");
    CHECK(task_queue_count() == 2, "应该剩两张卡，实际 %d", task_queue_count());
    CHECK(task_group_seq_of(g[2]) == 1, "第 1 号不该动");
    CHECK(task_group_seq_of(g[0]) == 2, "后面那个应该补到第 2 号，实际 %d",
          task_group_seq_of(g[0]));
    CHECK(task_count() == 2, "底层应该剩两条规则，实际 %d", task_count());

    /* 卡片底下的规则删光了 → 卡片自己消失 */
    task_card_t card;
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该还能取到第 1 张卡");
    uint32_t rid = card.task_ids[0];
    CHECK(task_delete(rid) == ESP_OK, "删规则应该成功");
    CHECK(task_queue_count() == 1, "规则删光后卡片应该跟着消失，实际 %d",
          task_queue_count());
    /* 另一个需求的规则还在（只剩它那一条） */
    CHECK(task_count() == 1, "底层应该剩一条规则，实际 %d", task_count());

    /* 队列满了：直接塞卡片要被拒 */
    clear_all();
    task_card_t c;
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < TASK_GROUP_MAX; i++) {
        c.group_id = (uint32_t)(100 + i);
        CHECK(task_queue_push(&c) == ESP_OK, "第 %d 张卡应该能进队列", i + 1);
    }
    c.group_id = 999;
    CHECK(task_queue_push(&c) == ESP_ERR_NO_MEM, "队列满了应该拒绝新卡片");
    CHECK(task_queue_count() == TASK_GROUP_MAX, "队列长度不该变，实际 %d",
          task_queue_count());

    clear_all();
}

/**
 * 人话版清单：给用户看的格式。
 *
 * 这是「用户在会话里一眼扫出答案」的地基 —— 格式由设备端定死，
 * 模型照抄就不会飘。
 */
/**
 * @brief 叶子：一条任务拆到最小时的执行单元。
 *
 * 叶子 = (哪个硬件, 要什么值, 什么时候生效, 什么条件)。
 * 定时任务 1 片、条件任务 1 片、流程任务每步 1 片。
 */
static void test_leaves(void)
{
    printf("叶子任务：任务拆成叶子\n");
    task_leaf_t leaves[TASK_LEAF_MAX];

    /* 定时任务 = 1 片定时叶子（到点写入那一秒的窗口） */
    task_t timer;
    memset(&timer, 0, sizeof(timer));
    timer.type = TASK_TYPE_TIMER;
    timer.due_at = 1767254400LL;
    timer.action.act = TASK_ACT_RELAY;
    timer.action.relay_ch = 1;
    timer.action.relay_on = true;
    int n = task_leaves(&timer, leaves, TASK_LEAF_MAX);
    CHECK(n == 1, "定时任务该是 1 片叶子，实际 %d", n);
    CHECK(leaves[0].res == ARB_RES_RELAY_1, "该是继电器1，实际 %d", leaves[0].res);
    CHECK(leaves[0].value == 1, "该是要通电，实际 %d", leaves[0].value);
    CHECK(leaves[0].timed == 1, "该是定时叶子");
    CHECK(leaves[0].t0 == timer.due_at && leaves[0].t1 == timer.due_at + 1,
          "该是到点那一刻的一秒窗口：%lld~%lld", (long long)leaves[0].t0,
          (long long)leaves[0].t1);

    /* 条件任务 = 1 片条件叶子（条件成立期间一直生效，没有确切起止） */
    task_t cond;
    memset(&cond, 0, sizeof(cond));
    cond.type = TASK_TYPE_COND;
    cond.cond_above = 1;
    cond.cond_temp = 28.0f;
    cond.action.act = TASK_ACT_RELAY;
    cond.action.relay_ch = 2;
    cond.action.relay_on = false;
    n = task_leaves(&cond, leaves, TASK_LEAF_MAX);
    CHECK(n == 1, "条件任务该是 1 片叶子，实际 %d", n);
    CHECK(leaves[0].timed == 0, "该是条件叶子");
    CHECK(leaves[0].has_cond == 1, "该带条件");
    CHECK(leaves[0].cond_above == 1 && leaves[0].cond_temp == 28.0f, "条件该是高于28℃");

    /* 「全部继电器」占两路 → 拆成两片，每片一个硬件 */
    task_t all;
    memset(&all, 0, sizeof(all));
    all.type = TASK_TYPE_TIMER;
    all.due_at = 1767254400LL;
    all.action.act = TASK_ACT_RELAY;
    all.action.relay_ch = RELAY_CH_ALL;
    all.action.relay_on = true;
    n = task_leaves(&all, leaves, TASK_LEAF_MAX);
    CHECK(n == 2, "「全部继电器」该拆成 2 片，实际 %d", n);
    CHECK(leaves[0].res == ARB_RES_RELAY_1 && leaves[1].res == ARB_RES_RELAY_2,
          "该是继电器1、继电器2 各一片：%d、%d", leaves[0].res, leaves[1].res);

    /* 流程任务 = 每步 1 片；步不带条件 = 定时叶子，带条件 = 条件叶子 */
    task_t flow;
    memset(&flow, 0, sizeof(flow));
    flow.type = TASK_TYPE_FLOW;
    flow.step_count = 3;
    flow.due_at = 1767254400LL; /* 触发时刻 */
    /* 第1步：开继电器1，等 60 秒 */
    flow.steps[0].act.act = TASK_ACT_RELAY;
    flow.steps[0].act.relay_ch = 1;
    flow.steps[0].act.relay_on = true;
    flow.steps[0].wait_sec = 60;
    /* 第2步：关继电器1，等 30 秒 */
    flow.steps[1].act.act = TASK_ACT_RELAY;
    flow.steps[1].act.relay_ch = 1;
    flow.steps[1].act.relay_on = false;
    flow.steps[1].wait_sec = 30;
    /* 第3步：背光 50，带条件（高于 30℃ 才做） */
    flow.steps[2].act.act = TASK_ACT_BACKLIGHT;
    flow.steps[2].act.duty = 50;
    flow.steps[2].has_cond = 1;
    flow.steps[2].cond_above = 1;
    flow.steps[2].cond_temp = 30.0f;

    n = task_leaves(&flow, leaves, TASK_LEAF_MAX);
    CHECK(n == 3, "流程 3 步该是 3 片叶子，实际 %d", n);
    CHECK(leaves[0].timed == 1, "第1步没条件，该是定时叶子");
    CHECK(leaves[0].t0 == flow.due_at + 60, "第1步的执行时刻该是触发+60秒：%lld",
          (long long)leaves[0].t0);
    CHECK(leaves[1].timed == 1, "第2步没条件，该是定时叶子");
    CHECK(leaves[1].t0 == flow.due_at + 60 + 30, "第2步该接着第1步累加：%lld",
          (long long)leaves[1].t0);
    CHECK(leaves[1].value == 0, "第2步该是要断开");
    CHECK(leaves[2].timed == 0 && leaves[2].has_cond == 1,
          "第3步带条件，该是条件叶子");
    CHECK(leaves[2].res == ARB_RES_BACKLIGHT && leaves[2].value == 50,
          "第3步该是背光 50%%：%d、%d", leaves[2].res, leaves[2].value);
    CHECK(leaves[2].cond_above == 1 && leaves[2].cond_temp == 30.0f,
          "第3步的条件该是高于30℃");

    /* 提醒不碰硬件 → 没有叶子 */
    task_t remind;
    memset(&remind, 0, sizeof(remind));
    remind.type = TASK_TYPE_TIMER;
    remind.due_at = 1767254400LL;
    remind.action.act = TASK_ACT_REMIND;
    n = task_leaves(&remind, leaves, TASK_LEAF_MAX);
    CHECK(n == 0, "提醒不占硬件，该是 0 片叶子，实际 %d", n);
}

static void test_describe_user(void)
{
    printf("人话版清单：给用户看的格式\n");
    clear_all();

    uint32_t g1 = task_group_alloc();
    task_req_t r = base_timer();
    r.group_id = g1;
    snprintf(r.title, sizeof(r.title), "喝水提醒");
    r.delay_minutes = 30;
    CHECK(task_add(&r, NULL) == ESP_OK, "应该能建");

    char buf[512];
    int n = task_describe_user(buf, sizeof(buf));
    CHECK(n == 1, "应该有 1 条任务，实际 %d", n);
    /* 紧凑单行：序号 + 标题 · 什么时候 · 做什么 */
    CHECK(strstr(buf, "1. 喝水提醒 · ") != NULL, "清单格式不对：%s", buf);
    CHECK(strstr(buf, "30分钟后") != NULL, "应该说还有多久：%s", buf);
    CHECK(strstr(buf, "继电器") != NULL, "应该带做什么：%s", buf);
    CHECK(strstr(buf, "**") == NULL, "紧凑单行不要加粗：%s", buf);

    /* 单条详情 */
    char one[384];
    task_describe_user_one(0, one, sizeof(one));
    CHECK(strstr(one, "「喝水提醒」") != NULL, "单条标题不对：%s", one);
    CHECK(strstr(one, "继电器") != NULL, "单条应该带动作：%s", one);

    /* 流程任务要一步一步列出来 */
    uint32_t g2 = task_group_alloc();
    task_req_t f;
    memset(&f, 0, sizeof(f));
    f.type = TASK_TYPE_FLOW;
    f.group_id = g2;
    snprintf(f.title, sizeof(f.title), "夜间通风");
    f.daily_hour = -1;
    f.daily_min = -1;
    f.step_count = 2;
    f.steps[0].act.act = TASK_ACT_RELAY;
    f.steps[0].act.relay_ch = 1;
    f.steps[0].act.relay_on = true;
    f.steps[1].act.act = TASK_ACT_RELAY;
    f.steps[1].act.relay_ch = 1;
    f.steps[1].act.relay_on = false;
    f.steps[1].wait_sec = 300;
    CHECK(task_add(&f, NULL) == ESP_OK, "流程应该能建");

    /* 新任务插在队头 —— 刚建的流程任务是第 0 个 */
    task_describe_user_one(0, one, sizeof(one));
    CHECK(strstr(one, "共 2 步") != NULL, "应该说明几步：%s", one);
    CHECK(strstr(one, "1. ") != NULL, "应该列出第 1 步：%s", one);
    CHECK(strstr(one, "2. ") != NULL, "应该列出第 2 步：%s", one);
    CHECK(strstr(one, "5 分钟") != NULL, "等待时间应该换算成分钟：%s", one);

    clear_all();
}

/**
 * 改任务：只改给了的字段，其余沿用旧的，**位置不变**。
 *
 * 「位置不变」是这个功能的核心约定：用户说「把第 2 条改成 8 点」，
 * 改完它还是第 2 条 —— 别的任务不许跟着挪。
 * 而且**重启后也得是这样**（位置号要落盘）。
 */
static void test_modify(void)
{
    printf("改任务：只改给了的字段，位置不变\n");
    clear_all();

    /* 建三个需求（最后建的排最前）：运动(1) 休息(2) 喝水(3) */
    uint32_t g[3];
    const char *names[3] = {"喝水", "休息", "运动"};
    for (int i = 0; i < 3; i++) {
        g[i] = task_group_alloc();
        task_req_t r = base_timer();
        r.group_id = g[i];
        snprintf(r.title, sizeof(r.title), "%s提醒", names[i]);
        CHECK(task_add(&r, NULL) == ESP_OK, "第 %d 个需求应该能建", i + 1);
    }
    CHECK(task_group_seq_of(g[2]) == 1, "运动应该是第 1 号");
    CHECK(task_group_seq_of(g[1]) == 2, "休息应该是第 2 号");
    CHECK(task_group_seq_of(g[0]) == 3, "喝水应该是第 3 号");

    /* 记下第 2 号那条改之前的到期时刻 */
    task_card_t card;
    CHECK(task_queue_at(1, &card) == ESP_OK, "应该能取到第 2 张卡");
    task_t before;
    CHECK(task_get(card.task_ids[0], &before) == ESP_OK, "应该能取到原来的规则");
    int64_t due_before = before.due_at;

    /* 只改标题 */
    task_modify_t mod;
    memset(&mod, 0, sizeof(mod));
    snprintf(mod.title, sizeof(mod.title), "午休提醒");
    mod.has_title = 1;
    char reason[96] = "";
    CHECK(task_modify_group(g[1], &mod, reason, sizeof(reason)) == ESP_OK,
          "改第 2 号应该成功：%s", reason);

    /* 改完之后这条的**组号变了**（是重建出来的一条），但**位置没变**。
       所以下面都用「第 2 张卡的组号」来定位这条，不再用旧的 g[1]。 */
    CHECK(task_queue_at(1, &card) == ESP_OK, "应该还能取到第 2 张卡");
    uint32_t g_new = card.group_id;

    /* ★ 位置没变 */
    CHECK(task_group_seq_of(g_new) == 2, "改完还是第 2 号，实际 %d", task_group_seq_of(g_new));
    CHECK(task_queue_count() == 3, "还是三条需求，实际 %d", task_queue_count());
    CHECK(task_group_seq_of(g[2]) == 1, "第 1 号不该动，实际 %d", task_group_seq_of(g[2]));
    CHECK(task_group_seq_of(g[0]) == 3, "第 3 号不该动，实际 %d", task_group_seq_of(g[0]));

    /* 标题改了；没提的时间、动作沿用旧的 */
    CHECK(strcmp(card.title, "午休提醒") == 0, "标题应该改了，实际「%s」", card.title);
    task_t after;
    CHECK(task_get(card.task_ids[0], &after) == ESP_OK, "应该能取到改完的规则");
    CHECK(after.due_at == due_before, "没提时间，到期时刻应该原样保留（%lld vs %lld）",
          (long long)after.due_at, (long long)due_before);
    CHECK(after.action.relay_ch == 1, "没提动作，通道应该沿用，实际 %d",
          after.action.relay_ch);

    /* 改时间：给「每天几点」 */
    memset(&mod, 0, sizeof(mod));
    mod.has_daily = 1;
    mod.daily_hour = 8;
    mod.daily_min = 30;
    CHECK(task_modify_group(g_new, &mod, reason, sizeof(reason)) == ESP_OK,
          "改成每天 8:30 应该成功：%s", reason);
    CHECK(task_queue_at(1, &card) == ESP_OK, "应该还能取到第 2 张卡");
    g_new = card.group_id;
    CHECK(task_group_seq_of(g_new) == 2, "改完还是第 2 号，实际 %d", task_group_seq_of(g_new));
    CHECK(task_get(card.task_ids[0], &after) == ESP_OK, "应该能取到改完的规则");
    CHECK(after.daily_hour == 8 && after.daily_min == 30, "每天几点应该改了，实际 %u:%u",
          after.daily_hour, after.daily_min);
    CHECK(after.period_sec == 86400, "每天一次应该是 86400 秒，实际 %d", after.period_sec);

    /* 改动作：换一路继电器 */
    memset(&mod, 0, sizeof(mod));
    mod.has_act = 1;
    mod.act.act = TASK_ACT_RELAY;
    mod.act.relay_ch = 2;
    mod.act.relay_on = true;
    CHECK(task_modify_group(g_new, &mod, reason, sizeof(reason)) == ESP_OK,
          "改成开继电器 2 应该成功：%s", reason);
    CHECK(task_queue_at(1, &card) == ESP_OK, "应该还能取到第 2 张卡");
    g_new = card.group_id;
    CHECK(task_get(card.task_ids[0], &after) == ESP_OK, "应该能取到改完的规则");
    CHECK(after.action.relay_ch == 2 && after.action.relay_on, "动作应该改了，实际 %d/%d",
          after.action.relay_ch, after.action.relay_on);

    /* 改出一个不合法的时间 → 拒绝，而且旧的那条原样不动 */
    memset(&mod, 0, sizeof(mod));
    mod.has_daily = 1;
    mod.daily_hour = 30; /* 30 点不存在的 */
    mod.daily_min = 0;
    CHECK(task_modify_group(g_new, &mod, reason, sizeof(reason)) != ESP_OK,
          "30 点应该被拒");
    CHECK(task_queue_count() == 3, "被拒之后任务数不该变，实际 %d", task_queue_count());
    CHECK(task_queue_at(1, &card) == ESP_OK, "被拒之后第 2 张卡还在");
    CHECK(task_get(card.task_ids[0], &after) == ESP_OK, "被拒之后规则还在");
    CHECK(after.action.relay_ch == 2, "被拒之后内容不该变，实际 %d", after.action.relay_ch);

    /* 改一个不存在的需求 → 拒绝 */
    CHECK(task_modify_group(9999, &mod, reason, sizeof(reason)) == ESP_ERR_NOT_FOUND,
          "改不存在的需求应该被拒");

    /* ★ 重启后顺序还是对的（位置号落盘了） */
    int max = 0;
    task_t *table = task_table(&max);
    int n = task_count();
    task_t backup[TASK_MAX];
    memcpy(backup, table, (size_t)n * sizeof(task_t));
    memset(table, 0, (size_t)n * sizeof(task_t));
    memcpy(table, backup, (size_t)n * sizeof(task_t));
    task_loaded(n);

    CHECK(task_queue_count() == 3, "重启后还是三条需求，实际 %d", task_queue_count());
    const char *want[3] = {"运动提醒", "午休提醒", "喝水提醒"};
    for (int i = 0; i < 3; i++) {
        task_card_t c2;
        CHECK(task_queue_at(i, &c2) == ESP_OK, "重启后应该能取到第 %d 张卡", i + 1);
        CHECK(strcmp(c2.title, want[i]) == 0,
              "重启后第 %d 张卡应该是「%s」，实际「%s」", i + 1, want[i], c2.title);
    }

    clear_all();
}

/**
 * 「只此一次」：daily + once = 下一个该点做一次，**不是天天做**。
 *
 * 「今晚10点关灯」是**一次**，「每天10点关灯」是**天天** ——
 * 协议里本来只有 daily（每天几点），模型表达不了「今晚」，
 * 于是「今晚10点」被建成每天10点（用户只想今天关一次，结果天天关）。
 */
static void test_once(void)
{
    printf("只此一次：daily + once 是下一个该点做一次\n");
    clear_all();

    /* 每天10点 —— 循环 */
    task_req_t r = base_timer();
    r.delay_minutes = 0; /* 「多久以后」和「每天几点」只能给一个 */
    r.daily_hour = 10;
    r.daily_min = 0;
    uint32_t gid_daily = task_group_alloc();
    r.group_id = gid_daily;
    CHECK(task_add(&r, NULL) == ESP_OK, "每天10点应该能建");

    /* 今晚10点 —— 只此一次 */
    task_req_t o = base_timer();
    o.delay_minutes = 0;
    o.daily_hour = 22;
    o.daily_min = 0;
    o.once = 1;
    uint32_t gid_once = task_group_alloc();
    o.group_id = gid_once;
    CHECK(task_add(&o, NULL) == ESP_OK, "只此一次的应该能建");

    task_card_t card;
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该能取到第 1 张卡");
    CHECK(card.group_id == gid_once, "只此一次的那条应该排最前（后建的在前）");

    task_t t;
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该能取到规则");
    CHECK(t.period_sec == 0, "只此一次的周期应该是 0，实际 %d", t.period_sec);
    CHECK(task_is_once(&t), "只此一次的应该是一次性任务");
    CHECK(t.daily_hour == 22 && t.daily_min == 0, "该记下是几点，实际 %u:%u", t.daily_hour,
          t.daily_min);
    /* 到期时刻 = 下一个 22:00（不是「今天 22:00」，也不是 22:00 + 24h） */
    CHECK(t.due_at > 0, "到期时刻应该算出来了");

    /* 每天10点那条：循环 */
    CHECK(task_queue_at(1, &card) == ESP_OK, "应该能取到第 2 张卡");
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该能取到规则");
    CHECK(t.period_sec == 86400, "每天的周期应该是 86400，实际 %d", t.period_sec);
    CHECK(!task_is_once(&t), "每天的应该是循环任务");

    /* 改「只此一次」那条的标题 —— once 不能被改丢（不然就变成天天做了） */
    task_modify_t mod;
    memset(&mod, 0, sizeof(mod));
    snprintf(mod.title, sizeof(mod.title), "今晚关灯");
    mod.has_title = 1;
    char reason[96] = "";
    CHECK(task_modify_group(gid_once, &mod, reason, sizeof(reason)) == ESP_OK,
          "改标题应该成功：%s", reason);
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该还能取到第 1 张卡");
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该能取到改完的规则");
    CHECK(t.period_sec == 0, "改完 once 不能丢，周期该是 0，实际 %d", t.period_sec);
    CHECK(task_is_once(&t), "改完还是一次性任务");

    clear_all();
}

/**
 * 「明天几点」必须落在**明天**，不能是「下一个该时刻」。
 *
 * 2026-12-03 实测踩过：用户说「明天晚上九点」，模型给 daily="21:00" + once，
 * 设备算「下一个 21:00」= **今天** 21:00（当时是 20:43）——
 * 任务当天晚上就执行了，用户只想明天。
 *
 * `day_offset` 就是补这一段的：1 = 明天，2 = 后天。
 */
static void test_day_offset(void)
{
    printf("推迟几天：「明天几点」要落在明天\n");
    clear_all();

    /* 假墙钟是当地 16:00 —— 正好是「用户说今晚9点」的场景。
       用 21 点（晚上9点），不是 9 点：9 点是上午，16 点说「9点」那是明天上午了。 */
    task_req_t r = base_timer();
    r.delay_minutes = 0;
    r.daily_hour = 21;
    r.daily_min = 0;
    r.once = 1;
    uint32_t gid_tonight = task_group_alloc();
    r.group_id = gid_tonight;
    CHECK(task_add(&r, NULL) == ESP_OK, "今晚9点应该能建");

    /* 「明天9点」= days=1 */
    task_req_t m = base_timer();
    m.delay_minutes = 0;
    m.daily_hour = 21;
    m.daily_min = 0;
    m.once = 1;
    m.day_offset = 1;
    uint32_t gid_tmr = task_group_alloc();
    m.group_id = gid_tmr;
    CHECK(task_add(&m, NULL) == ESP_OK, "明天9点应该能建");

    task_card_t card;
    task_t t;
    /* 后建的排最前 → 第 1 张是「明天9点」，第 2 张是「今晚9点」 */
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该能取到第 1 张卡");
    CHECK(card.group_id == gid_tmr, "第 1 张卡应该是明天9点那条");
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该能取到规则");
    CHECK(t.day_offset == 1, "推迟天数应该记成 1，实际 %u", t.day_offset);

    /* ★ 明天9点必须比今晚9点晚一天（假墙钟是 2026-01-01 08:00 UTC = 当地 16:00） */
    CHECK(task_queue_at(1, &card) == ESP_OK, "应该能取到第 2 张卡");
    CHECK(card.group_id == gid_tonight, "第 2 张卡应该是今晚9点那条");
    task_t tonight;
    CHECK(task_get(card.task_ids[0], &tonight) == ESP_OK, "应该能取到规则");
    CHECK(t.due_at == tonight.due_at + 86400,
          "明天9点应该比今晚9点晚整整一天（%lld vs %lld）", (long long)t.due_at,
          (long long)tonight.due_at);

    /* 改「明天9点」那条的标题 —— days 不能被改丢（否则明天变今天） */
    task_modify_t mod;
    memset(&mod, 0, sizeof(mod));
    snprintf(mod.title, sizeof(mod.title), "明早九点");
    mod.has_title = 1;
    char reason[96] = "";
    CHECK(task_modify_group(gid_tmr, &mod, reason, sizeof(reason)) == ESP_OK,
          "改标题应该成功：%s", reason);
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该还能取到第 1 张卡");
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该能取到改完的规则");
    CHECK(t.day_offset == 1, "改完 days 不能丢，实际 %u", t.day_offset);
    CHECK(t.due_at == tonight.due_at + 86400, "改完还是明天，不能变成今天");

    clear_all();
}

/**
 * 到点核对：年月日时分秒都得对上，**才执行**。
 *
 * 老逻辑只有 `now >= due_at` —— 设备关机一夜再开机，
 * 昨天该做的任务今天补做一遍；设备时间被校准往前跳，也会冲过 due_at。
 */
static void test_due_matched(void)
{
    printf("到点核对：同一天 + 宽限期内才算数\n");

    task_t t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_TYPE_TIMER;
    t.state = TASK_ST_PENDING;
    /* 目标：假墙钟当地 16:00 的 +10 分钟（当地 16:10） */
    int64_t due = FAKE_NOW + 10 * 60;
    t.due_at = due;

    int64_t diff = 0;
    /* 还没到点 */
    CHECK(!task_due_matched(&t, due - 1, &diff), "还没到点不该执行");
    /* 正好到点 */
    CHECK(task_due_matched(&t, due, &diff), "正好到点应该执行");
    CHECK(diff == 0, "差值应该是 0，实际 %lld", (long long)diff);
    /* 晚了几秒 —— 宽限期内 */
    CHECK(task_due_matched(&t, due + 5, &diff), "晚 5 秒应该还执行");
    CHECK(task_due_matched(&t, due + TASK_DUE_GRACE_SEC, &diff),
          "刚好卡在宽限期上限应该执行");
    /* 晚了太久 —— 不执行（老逻辑在这儿就执行了） */
    CHECK(!task_due_matched(&t, due + TASK_DUE_GRACE_SEC + 1, &diff),
          "超过宽限期不该执行（错过就是错过，不补做）");
    /* 隔了一天 —— 不执行（昨天的任务不该今天补做） */
    CHECK(!task_due_matched(&t, due + 86400, &diff), "隔了一天不该执行");
    /* 还没校时 */
    CHECK(!task_due_matched(&t, -1, &diff), "没校时不该执行");

    /* 排下一次：「每天几点」按时刻精确排，不从"现在"算（不然每天漂几秒） */
    task_t daily;
    memset(&daily, 0, sizeof(daily));
    daily.type = TASK_TYPE_TIMER;
    daily.daily_hour = 9;
    daily.daily_min = 0;
    daily.period_sec = 86400;
    /* 当地 16:00 建「每天9点」→ 下一次是明天 9:00 */
    int64_t next = task_next_due(&daily, FAKE_NOW);
    int64_t local_next = next + TASK_TZ_OFFSET_SEC;
    CHECK((local_next % 86400) == 9 * 3600, "下一次应该正好在 9:00:00，实际差 %lld 秒",
          (long long)(local_next % 86400));
    CHECK(local_next > FAKE_NOW + TASK_TZ_OFFSET_SEC, "下一次应该在将来");

    /* 「每隔N分钟」按间隔排 */
    task_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.type = TASK_TYPE_TIMER;
    rep.period_sec = 1800;
    rep.daily_hour = 0xFF; /* 「不用每天几点」—— 0 是合法的「每天0点」，别搞混 */
    rep.daily_min = 0xFF;
    CHECK(task_next_due(&rep, FAKE_NOW) == FAKE_NOW + 1800, "每隔30分钟应该按间隔排");
}

int main(void)
{
    task_set_now_cb(fake_now);

    test_timer_accept();
    test_timer_reject();
    test_action_params();
    test_cond();
    test_conflict_cond();
    test_conflict_once_timer();
    test_conflict_repeat_timer();
    test_no_conflict_same_value();
    test_flow();
    test_flow_summary();
    test_common();
    test_table();
    test_table_full();
    test_reclaim();
    test_no_wallclock();
    test_group();
    test_group_limits();
    test_group_pause();
    test_group_pause_with_running();
    test_group_overflow();
    test_sort_by_id();
    test_describe_one();
    test_is_once();
    test_done_purged_on_load();
    test_group_seq();
    test_clear_all();
    test_queue();
    test_modify();
    test_once();
    test_day_offset();
    test_due_matched();
    test_describe_user();
    test_leaves();

    if (g_failures == 0) {
        printf("\n全部通过\n");
        return 0;
    }
    printf("\n%d 项失败\n", g_failures);
    return 1;
}
