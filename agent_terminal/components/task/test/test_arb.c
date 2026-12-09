/**
 * @file test_arb.c
 * @brief 资源仲裁层的主机端单元测试。
 *
 * 重点是「**结果要确定**」：两条任务抢同一路继电器时，谁赢不能取决于
 * 它们在任务表里的位置。以前是边扫边执行，扫到的顺序变了，行为就变了 ——
 * 用户看到的是「有时候开有时候关」，完全没法预期。
 *
 * 编译运行见同目录的 run_host_test.sh。
 */
#include <stdio.h>
#include <string.h>

#include "arb.h"
#include "taskmgr.h"

static int g_failures;

#define CHECK(cond, fmt, ...)                            \
    do {                                                 \
        if (!(cond)) {                                   \
            printf("  ✗ " fmt "\n", ##__VA_ARGS__);     \
            g_failures++;                                \
        }                                                \
    } while (0)

/** 一个什么都能用的意图。 */
static arb_intent_t intent(uint32_t task_id, uint32_t group_id, int64_t at,
                            uint8_t res, uint8_t value)
{
    arb_intent_t in;
    memset(&in, 0, sizeof(in));
    in.task_id = task_id;
    in.group_id = group_id;
    in.due_at = at;
    in.res = res;
    in.value = value;
    return in;
}

/** 推一条意图的简写。 */
#define PUSH(task_id, group_id, at, res, val)                        \
    do {                                                             \
        arb_intent_t _in = intent((task_id), (group_id), (at), (res), (val)); \
        arb_push(&_in);                                              \
    } while (0)

/** 各资源的当前值（继电器断开、背光 60%）。 */
static void cur_default(uint8_t *cur)
{
    cur[ARB_RES_RELAY_1] = 0;
    cur[ARB_RES_RELAY_2] = 0;
    cur[ARB_RES_BACKLIGHT] = 60;
}

/* ---------------------------------------------------------------- 强序 */

/**
 * @brief 同一时刻两条任务抢一路继电器：**后说的赢**（组号大的赢）。
 *
 * 组号单调递增，所以「后说的需求」组号更大 —— 改主意就是后说。
 */
static void test_same_moment_later_group_wins(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    arb_reset();
    /* 两条任务都要「打开继电器1」—— 赢家照样只有一个 */
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    PUSH(2, 2, 1000, ARB_RES_RELAY_1, 1);

    arb_resolve(1000, cur, dec);
    CHECK(dec[ARB_RES_RELAY_1].apply, "该有一个赢家");
    CHECK(dec[ARB_RES_RELAY_1].task_id == 2, "同一时刻后说的（组号大的）该赢，实际赢的是 %u",
          dec[ARB_RES_RELAY_1].task_id);
}

/**
 * @brief 触发时刻**不参与**排序 —— 谁说的晚谁赢。
 *
 * 触发时刻是「什么时候轮到它」，不是「谁说的」。条件任务的触发时刻是当场
 * 那一秒，定时任务是排好的那一刻，两者差几秒全看扫描节奏 ——
 * 拿它当主键会出现「老任务赢、用户刚建的新任务被删掉」这种反直觉结果。
 */
static void test_moment_does_not_decide(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1); /* 先说的 */
    PUSH(2, 2, 1005, ARB_RES_RELAY_1, 0); /* 后说的，触发时刻也更晚 */

    arb_resolve(1006, cur, dec);
    CHECK(dec[ARB_RES_RELAY_1].task_id == 2, "后说的该赢");

    /* 反过来：触发时刻更晚的那个是**先说的** —— 依然该是后说的赢 */
    arb_reset();
    PUSH(3, 9, 1000, ARB_RES_RELAY_1, 1); /* 后说的（组号 9） */
    PUSH(4, 2, 1005, ARB_RES_RELAY_1, 0); /* 先说的（组号 2），但触发时刻更晚 */

    arb_resolve(1006, cur, dec);
    CHECK(dec[ARB_RES_RELAY_1].task_id == 3, "触发时刻不能左右胜负");
}

/* ---------------------------------------------------------------- 互不干扰 */

/** 两条任务动不同的资源：都该执行，谁也不抢谁。 */
static void test_different_resources(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    PUSH(2, 2, 1000, ARB_RES_RELAY_2, 1);

    int n = arb_resolve(1000, cur, dec);
    CHECK(n == 2, "两个资源都该动，实际动了 %d 个", n);
    CHECK(dec[ARB_RES_RELAY_1].task_id == 1, "继电器1 该归任务1");
    CHECK(dec[ARB_RES_RELAY_2].task_id == 2, "继电器2 该归任务2");
}

/* ---------------------------------------------------------------- 幂等 */

/** 目标值跟现在一样：不用动（不重复动作，也不白写一次 flash）。 */
static void test_idempotent(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    arb_reset();
    /* 继电器1 现在就是「通电」，任务又要它通电 —— 不用动 */
    cur[ARB_RES_RELAY_1] = 1;
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);

    arb_resolve(1000, cur, dec);
    CHECK(!dec[ARB_RES_RELAY_1].apply, "值没变就不该动");
    CHECK(dec[ARB_RES_RELAY_1].skip == ARB_SKIP_SAME, "跳过原因该是「值没变」");
}

/* ---------------------------------------------------------------- 熔断 */

/**
 * @brief 反复翻转：60 秒内翻满 6 次就冻结，别再打摆。
 *
 * 继电器触点有寿命，两条任务互相顶的时候来回打摆，既烧触点也没意义。
 */
static void test_flip_breaker(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];

    arb_unfreeze_all();
    cur_default(cur);

    /* 先仲裁一次，让仲裁器认下「现在的值」（继电器1 现在是断开的）——
       否则它不知道上一次是什么，翻转数会算错。 */
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    arb_resolve(1000, cur, dec);

    /* 翻 5 次：还没到阈值，不该冻结 */
    for (int i = 0; i < 5; i++) {
        uint8_t v = (uint8_t)((i + 1) % 2); /* 1,0,1,0,1 —— 每次都跟上次不同 */
        CHECK(!arb_record_write(ARB_RES_RELAY_1, v, 1000 + i), "第 %d 次翻转不该冻结", i + 1);
    }
    CHECK(!arb_frozen(ARB_RES_RELAY_1), "5 次翻转还不该冻结");

    /* 第 6 次：到阈值，冻结 */
    CHECK(arb_record_write(ARB_RES_RELAY_1, 0, 1005), "第 6 次翻转该触发冻结");
    CHECK(arb_frozen(ARB_RES_RELAY_1), "该冻结了");

    /* 冻结期间：不再接受写入 */
    arb_reset();
    PUSH(1, 1, 1010, ARB_RES_RELAY_1, 0);
    arb_resolve(1010, cur, dec);
    CHECK(!dec[ARB_RES_RELAY_1].apply, "冻结期间不该再写");
    CHECK(dec[ARB_RES_RELAY_1].skip == ARB_SKIP_FROZEN, "跳过原因该是「熔断」");
}

/** 冻结够久自动解除。 */
static void test_freeze_expires(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    cur_default(cur);
    /* 先让仲裁器认下当前值（继电器1 断开） */
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    arb_resolve(1000, cur, dec);
    for (int i = 0; i < ARB_FLIP_MAX; i++) {
        arb_record_write(ARB_RES_RELAY_1, (uint8_t)((i + 1) % 2), 1000 + i);
    }
    CHECK(arb_frozen(ARB_RES_RELAY_1), "先确认冻上了");

    arb_reset();
    PUSH(1, 1, 1000 + ARB_FLIP_WINDOW_SEC + ARB_FREEZE_SEC + 1,
                     ARB_RES_RELAY_1, 1);
    arb_resolve(1000 + ARB_FLIP_WINDOW_SEC + ARB_FREEZE_SEC + 1, cur, dec);
    CHECK(!arb_frozen(ARB_RES_RELAY_1), "冷却够了该自动解冻");
    CHECK(dec[ARB_RES_RELAY_1].apply, "解冻后该能写了");
}

/** 超过窗口的旧翻转不算数（窗口一过就重新数）。 */
static void test_flip_window_resets(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    /* 先让仲裁器认下当前值 */
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_2, 1);
    arb_resolve(1000, cur, dec);

    for (int i = 0; i < ARB_FLIP_MAX - 1; i++) {
        arb_record_write(ARB_RES_RELAY_2, (uint8_t)((i + 1) % 2), 1000 + i);
    }
    /* 窗口外的一次翻转：先把计数清零，再算这一次 */
    CHECK(!arb_record_write(ARB_RES_RELAY_2, 1, 1000 + ARB_FLIP_WINDOW_SEC + 10),
          "窗口外的翻转不该触发冻结");
    CHECK(!arb_frozen(ARB_RES_RELAY_2), "不该冻结");
}

/* ---------------------------------------------------------------- 冲突检测 */

/** 造一条定时任务。 */
static task_t mk_timer(uint32_t id, uint32_t gid, uint8_t hour, uint8_t min,
                       int32_t relay_ch, bool on)
{
    task_t t;
    memset(&t, 0, sizeof(t));
    t.id = id;
    t.group_id = gid;
    t.type = TASK_TYPE_TIMER;
    t.state = TASK_ST_PENDING;
    t.daily_hour = hour;
    t.daily_min = min;
    t.action.act = TASK_ACT_RELAY;
    t.action.relay_ch = relay_ch;
    t.action.relay_on = on;
    snprintf(t.title, sizeof(t.title), "任务%u", id);
    return t;
}

/** 造一条条件任务。 */
static task_t mk_cond(uint32_t id, uint32_t gid, float temp, bool above,
                      int32_t relay_ch, bool on)
{
    task_t t;
    memset(&t, 0, sizeof(t));
    t.id = id;
    t.group_id = gid;
    t.type = TASK_TYPE_COND;
    t.state = TASK_ST_PENDING;
    t.cond_temp = temp;
    t.cond_above = above ? 1 : 0;
    t.action.act = TASK_ACT_RELAY;
    t.action.relay_ch = relay_ch;
    t.action.relay_on = on;
    snprintf(t.title, sizeof(t.title), "任务%u", id);
    return t;
}

static void test_conflict_detection(void)
{
    /* 同一路继电器、同一时刻 → 冲突 */
    task_t a = mk_timer(1, 1, 18, 0, 1, true);
    task_t b = mk_timer(2, 2, 18, 0, 1, false);
    CHECK(arb_tasks_conflict(&a, &b), "同一时刻动同一路继电器该算冲突");

    /* 不同时刻 → 不冲突 */
    task_t c = mk_timer(3, 3, 19, 0, 1, true);
    CHECK(!arb_tasks_conflict(&a, &c), "不同时刻不该算冲突");

    /* 不同继电器 → 不冲突 */
    task_t d = mk_timer(4, 4, 18, 0, 2, true);
    CHECK(!arb_tasks_conflict(&a, &d), "不同的继电器不该算冲突");

    /* 恒温器的两条规则：阈值区间不重叠 → 不冲突 */
    task_t low = mk_cond(5, 5, 25.0f, false, 1, true);  /* 低于 25 开 */
    task_t high = mk_cond(6, 6, 28.0f, true, 1, false); /* 高于 28 关 */
    CHECK(!arb_tasks_conflict(&low, &high), "恒温器的两条规则不该算冲突");

    /* 阈值区间重叠（低于 28 与高于 26 在 26~28 之间同时成立）→ 冲突 */
    task_t wide_low = mk_cond(7, 7, 28.0f, false, 1, true); /* 低于 28 开 */
    task_t mid = mk_cond(8, 8, 26.0f, true, 1, false);       /* 高于 26 关 */
    CHECK(arb_tasks_conflict(&wide_low, &mid), "阈值重叠该算冲突");
    CHECK(!arb_tasks_conflict(&low, &mid), "区间不重叠不该算冲突");

    /* 同一条需求里的几个分支 → 不算互相打架 */
    task_t s1 = mk_cond(8, 9, 25.0f, false, 1, true);
    task_t s2 = mk_cond(9, 9, 28.0f, true, 1, false);
    CHECK(!arb_tasks_conflict(&s1, &s2), "同一需求内部不该算冲突");

    /* 定时 + 条件：会不会撞上说不准 → 配置期不报冲突，等运行时真撞上再判 */
    CHECK(!arb_tasks_conflict(&a, &low), "定时和条件配置期不该报冲突");

    /* 两条都要「打开继电器1」→ 说的其实是一件事，不叫打架 */
    task_t same_a = mk_timer(20, 20, 18, 0, 1, true);
    task_t same_b = mk_timer(21, 21, 18, 0, 1, true);
    CHECK(!arb_tasks_conflict(&same_a, &same_b), "要同一个值不该算冲突");
}

/** find_conflict 能找出撞的是谁、撞的是哪个资源。 */
static void test_find_conflict(void)
{
    task_t table[3];
    task_t fresh = mk_timer(30, 30, 18, 0, 1, true);
    table[0] = mk_timer(10, 10, 7, 0, 2, true);  /* 不同继电器 */
    table[1] = mk_timer(11, 11, 18, 0, 1, false); /* 撞上了 */
    table[2] = mk_timer(12, 12, 9, 0, 1, true);

    char title[TASK_TITLE_MAX];
    int res = -1;
    uint32_t id = arb_find_conflict(&fresh, table, 3, title, sizeof(title), &res);
    CHECK(id == 11, "该找出编号 11 那条，实际是 %u", id);
    CHECK(res == ARB_RES_RELAY_1, "该认出是继电器1，实际是 %d", res);
}

/** 「开关全部继电器」要算动两个资源。 */
static void test_relay_all_touches_two(void)
{
    task_t t = mk_timer(1, 1, 18, 0, RELAY_CH_ALL, true);
    CHECK(arb_task_touches(&t, ARB_RES_RELAY_1), "全部继电器该包含继电器1");
    CHECK(arb_task_touches(&t, ARB_RES_RELAY_2), "全部继电器该包含继电器2");
    CHECK(!arb_task_touches(&t, ARB_RES_BACKLIGHT), "全部继电器不含背光");
}

/* ---------------------------------------------------------------- 输家判定 */

/**
 * @brief 抢到的任务和没抢到的任务，判定要对。
 *
 * 这一步决定了「输家的状态怎么走」（见 task_sched.c 的 apply_lost）——
 * 判错了就会出现「任务没执行却被标记成已完成」。
 */
static void test_who_won(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1); /* 赢家 */
    PUSH(2, 2, 1000, ARB_RES_RELAY_1, 1); /* 输家 */
    PUSH(3, 3, 1000, ARB_RES_NONE, 0);     /* 提醒：没有资源，永远算赢 */

    arb_resolve(1000, cur, dec);
    CHECK(arb_task_won(2, dec), "组号大的那个该赢");
    CHECK(!arb_task_won(1, dec), "组号小的那个该输");
    CHECK(arb_task_won(3, dec), "提醒没有资源，该算赢");
    CHECK(!arb_task_won(99, dec), "不存在的任务该算没赢");
}

/** 同一个任务要两个资源（开关全部继电器）：赢一个就算它赢。 */
static void test_partial_win_counts_as_won(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    arb_unfreeze_all();
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    PUSH(1, 1, 1000, ARB_RES_RELAY_2, 1); /* 同一条任务，要两个资源 */
    PUSH(2, 2, 1000, ARB_RES_RELAY_2, 0); /* 抢继电器2 */

    arb_resolve(1000, cur, dec);
    /* 继电器1 只有任务1 要 → 任务1 赢；继电器2 任务2 组号大 → 任务2 赢。
       继电器2 现在本来就是断开的，任务2 的「关」被幂等跳过了（没什么要改的），
       但它**确实赢了** —— 不能当成输家，否则它的状态就不推进了。 */
    CHECK(arb_task_won(1, dec), "任务1 抢到了继电器1，该算赢");
    CHECK(arb_task_won(2, dec), "任务2 抢到了继电器2，该算赢（哪怕被幂等跳过）");
}

/* ---------------------------------------------------------------- 输家退场 */

/**
 * @brief 这一轮的结果要分清「真输」和「不打架」。
 *
 * 一开一关是真打架，输的要退场；都要开是同一件事，不该平白删掉一条。
 */
static void test_task_result(void)
{
    uint8_t cur[ARB_RES_COUNT];
    arb_decision_t dec[ARB_RES_COUNT];
    cur_default(cur);

    /* 一开一关 → 真输 */
    arb_unfreeze_all();
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    PUSH(2, 2, 1000, ARB_RES_RELAY_1, 0);
    arb_resolve(1000, cur, dec);

    CHECK(arb_task_result(2, dec, NULL, NULL) == ARB_RESULT_WON, "后说的赢了");
    uint8_t res = 0xFF;
    uint32_t winner = 0;
    CHECK(arb_task_result(1, dec, &res, &winner) == ARB_RESULT_LOST,
          "一开一关该算真输");
    CHECK(res == ARB_RES_RELAY_1, "该输在继电器1 上，实际是 %d", res);
    CHECK(winner == 2, "赢家该是任务 2，实际是 %u", winner);

    /* 都要开 → 不打架，算它做成了 */
    arb_reset();
    PUSH(1, 1, 1000, ARB_RES_RELAY_1, 1);
    PUSH(2, 2, 1000, ARB_RES_RELAY_1, 1);
    arb_resolve(1000, cur, dec);
    CHECK(arb_task_result(1, dec, NULL, NULL) == ARB_RESULT_SAME,
          "都要开该算「不打架」，不能当成输家删掉");
    CHECK(arb_task_result(2, dec, NULL, NULL) == ARB_RESULT_WON, "赢家还是赢家");
}

/**
 * @brief 输家退不退场，只看它是一次性任务还是循环任务。
 *
 * 一次性任务删（没有「下一次」了）；循环任务留（下一轮照常参与）。
 */
static void test_drop_on_conflict(void)
{
    task_t once_timer = mk_timer(1, 1, 18, 0, 1, true);
    CHECK(arb_drop_on_conflict(&once_timer), "一次性定时任务该删（永远执行不了）");

    task_t daily = mk_timer(2, 2, 18, 0, 1, true);
    daily.period_sec = 86400; /* 每天几点 → 循环的 */
    CHECK(!arb_drop_on_conflict(&daily), "循环定时任务该留着（下一轮再说）");

    task_t cond = mk_cond(3, 3, 25.0f, false, 1, true);
    CHECK(!arb_drop_on_conflict(&cond), "条件任务该留着（条件再满足时照常参与）");

    /* 流程任务：走完就完了的算一次性；「每天几点」的明天还要走一遍，算循环 */
    task_t flow = { 0 };
    flow.id = 4;
    flow.group_id = 4;
    flow.type = TASK_TYPE_FLOW;
    flow.daily_hour = 0xFF; /* 不按每天几点 → 一次性 */
    CHECK(arb_drop_on_conflict(&flow), "一次性流程任务该删（走不完就永远走不完了）");

    flow.id = 5;
    flow.daily_hour = 22; /* 每天 22 点 → 循环 */
    CHECK(!arb_drop_on_conflict(&flow), "每天走的流程任务该留着（明天还要走一遍）");
}

/**
 * @brief 找出「会被新任务顶掉」的那几条：只找**更早说的**。
 */
static void test_find_older_conflicts(void)
{
    task_t table[3];
    task_t fresh = mk_timer(30, 30, 18, 0, 1, true); /* 新说的：打开继电器1 */
    table[0] = mk_timer(10, 10, 18, 0, 1, false);     /* 更早说的：关闭继电器1 → 会被顶掉 */
    table[1] = mk_timer(11, 11, 19, 0, 1, false);     /* 不同时刻 → 不冲突 */
    table[2] = mk_timer(12, 40, 18, 0, 1, false);     /* 比新任务还晚说 → 不该被顶掉 */

    uint32_t ids[4];
    int n = arb_find_older_conflicts(&fresh, table, 3, ids, 4);
    CHECK(n == 1, "该只找出一条，实际 %d 条", n);
    CHECK(n == 1 && ids[0] == 10, "该是编号 10 那条");
}

/* ---------------------------------------------------------------- 意图表容量 */

/** 意图表按任务数定容 —— 装得下所有任务，不会饿死后面的。 */
static void test_intent_table_capacity(void)
{
    arb_reset();
    /* 每个任务要两个资源（开关全部继电器）—— 最坏情况 */
    for (int i = 0; i < TASK_MAX; i++) {
        CHECK(arb_free_slots() >= 2, "第 %d 条任务之前就装不下了", i);
        PUSH((uint32_t)(i + 1), (uint32_t)(i + 1), 1000, ARB_RES_RELAY_1, 1);
        PUSH((uint32_t)(i + 1), (uint32_t)(i + 1), 1000, ARB_RES_RELAY_2, 1);
    }
    CHECK(arb_free_slots() >= 0, "最坏情况也不该溢出");
    CHECK(arb_count() == TASK_MAX * 2, "该收满 %d 条，实际 %d 条", TASK_MAX * 2,
          arb_count());
}

int main(void)
{
    test_same_moment_later_group_wins();
    test_moment_does_not_decide();
    test_different_resources();
    test_idempotent();
    test_flip_breaker();
    test_freeze_expires();
    test_flip_window_resets();
    test_conflict_detection();
    test_find_conflict();
    test_relay_all_touches_two();
    test_who_won();
    test_partial_win_counts_as_won();
    test_task_result();
    test_drop_on_conflict();
    test_find_older_conflicts();
    test_intent_table_capacity();

    if (g_failures == 0) {
        printf("\n仲裁：全部通过\n");
        return 0;
    }
    printf("\n仲裁：%d 项失败\n", g_failures);
    return 1;
}
