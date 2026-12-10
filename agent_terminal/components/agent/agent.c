/**
 * @file agent.c
 * @brief 智能体会话编排实现。
 *
 * 一次问答的流程：
 *   1. web 收到提问 → agent_ask() 把问题放进队列，立刻返回；
 *   2. 会话任务取问题 → 拼「设备状态 system 提示 + 历史 + 提问」→ 调 llm；
 *   3. 模型每吐一段就写进回复缓冲；
 *   4. web 用 agent_poll() 轮询回复缓冲，浏览器那边就是流式显示。
 *
 * 为什么不让 web handler 直接等模型：httpd 是单任务，一个 handler 卡住
 * 几十秒，整个 Web 服务（连温度曲线轮询）都会跟着停。所以模型请求放在
 * 自己的任务里跑，handler 只做毫秒级的读缓冲。
 */
#include "agent.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "arb.h"
#include "bsp.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "taskmgr.h"
#include "tools.h"

static const char *TAG = "agent";

/** 历史最多留几条消息（约 3 轮对话）。 */
#define HISTORY_MAX 6

/** 历史里单条消息的字节上限。 */
#define HISTORY_TEXT_MAX 512

/**
 * @brief 历史总字节上限。
 *
 * 只按条数留历史是不够的：10 条 × 768 字节 = 7.7KB，
 * 而请求体缓冲只有 8KB（还有 system 提示、工具定义、工具结果要占）。
 * 聊几轮就装不下了 —— 症状是「模型服务没回话」，看着像网络问题。
 *
 * 超过这个总量就挤掉最老的一条。
 */
#define HISTORY_BYTES_MAX 1600

/** 用户单次提问的字节上限。 */
#define QUESTION_MAX 512

/**
 * system 提示（设备状态 + 任务栏清单）的字节上限。
 *
 * ⚠️ 超出就会被 snprintf 截断，**丢的是尾部的 device_state 段** ——
 * 模型就看不到真实读数了（它会改去调 read_status 工具，绕一圈）。
 * 加 task_rules 那些字之前先量一下，别让这里变成隐形的天花板。
 *
 * 2026-12-02 从 2048 提到 4096：多了 <task_list> 段（任务栏清单）之后
 * 2048 不够用 —— 一被截断，**丢的正是任务清单**，模型又得靠 list_tasks
 * 去猜第几号是哪条（而 list_tasks 会把唯一那轮工具机会用掉）。
 *
 * ⚠️ 这块缓冲是**静态的**（见下面 s_system），4KB 从内部 RAM 里扣 ——
 * 堆会少 4KB。别再往上调了，TLS 握手要 16.7KB 连续堆。
 *
 * 2026-12-03 从 4096 提到 5120：加了「一次性的时刻 vs 每天」的规矩和当前时间，
 * 任务栏满 5 条时提示到了 3982 字节，只剩 114 字节余量 ——
 * 任务名长一点（16 个汉字）就会被截断，**丢的正是尾部的 device_state**。
 * 提的这 1KB 从内部 RAM 里扣：实测剩余堆 99KB、最大连续块 65KB，
 * 握手要的 16.7KB 连续块还有 4 倍余量，扣掉 1KB 不影响。
 * ⚠️ 每轮都会打印提示的实际长度（见 build_system_prompt 末尾）——
 * **离上限不到 200 字节就要警觉**。
 *
 * 2026-12-07：5120 → 6144。实测固定文字就有 4703 字节，加上任务栏清单
 * （最多 1024）后是 5727，5120 必然截断。现在 6144 能装下最坏情况
 * （含收尾轮的 shown_note 共约 5925 字节），提示不再被截。
 * 多占 1KB 静态内存 —— 值得：截断丢的是规则和示例，模型行为会跟着变。
 */
#define SYSTEM_MAX 6144

/** 会话任务栈：里面跑着 TLS 握手，比别的任务宽。
 *  （加了工具调用后 llm_sse_t 变大了 —— 它在 chat_stream_with 的栈上，
 *    整个调用链一起涨，所以这里从 14336 提到 16384。） */
#define CHAT_TASK_STACK 16384

/**
 * 一轮对话里最多允许几次工具调用（防模型打转）。
 *
 * 别往上调：每多一轮就是多一次 HTTPS 请求，而 mbedTLS 握手要 **16.7KB 连续**堆
 * —— 连着几次请求会把堆搞碎，第三次左右的握手就会分配失败，
 * 表现为「模型服务没回话」（网络其实好好的）。
 */
#define TOOL_ROUNDS_MAX 1

/** 一分钟最多允许几次工具调用（防模型陷入「开-关-开-关」的循环）。 */
#define TOOL_RATE_PER_MIN 10

/** 速率限制的统计窗口（毫秒）。 */
#define TOOL_RATE_WINDOW_MS 60000

typedef struct {
    char role[10];
    char content[HISTORY_TEXT_MAX];
} history_item_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;

static char s_question[QUESTION_MAX];
static char s_reply[AGENT_REPLY_MAX];
static size_t s_reply_len;
static bool s_done = true;
static bool s_error;
static bool s_active;

/**
 * 会话之外冒出来的任务通知，等网页来取走。
 *
 * 跟 s_reply 分开放：s_reply 是模型的回复，会被回退和清空；
 * 通知混进去会被抹掉、还会被整份再 push 一次进历史。
 */
#define NOTIFY_TEXT_MAX 256
static char s_notify[NOTIFY_TEXT_MAX];
static size_t s_notify_len;
static uint32_t s_notify_seq; /**< 取走一次加一，网页靠它判断有没有新通知 */

static history_item_t s_history[HISTORY_MAX];
static int s_hist_count;
static int s_hist_bytes;

/* 连通性测试的参数与结果。
   放在静态区而不是会话任务的栈上：任务栈要留给 TLS 握手。 */
static struct {
    bool pending;   /**< 已排队，等着跑 */
    bool done;      /**< 跑完了 */
    bool ok;        /**< 跑成功没有 */
    char key[160];
    char url[128];
    char model[64];
    char reply[256];
    char err[192];
} s_test;

/* ---------------------------------------------------------------- 工具 */

/** 发给模型的工具清单。名字只有 tools.c 一处来源。 */
static llm_tool_def_t s_tool_defs[TOOL_COUNT];

/**
 * 累计的工具调用（跨轮保留）。
 *
 * 协议要求每个 tool_call 都有一条对应的结果消息，所以第一轮调过的工具，
 * 第二轮也得带上它的结果 —— 不能只回填最近一轮，否则模型会把前面的动作忘掉、
 * 重复执行。编号只增不减，一轮对话结束时归零。
 *
 * ⚠️ 这里的尺寸是**特意压到最小**的，别随手放大：这块是静态 BSS，
 * 直接从内部 RAM 里扣，而 mbedTLS 的握手要 **16.7KB 连续**堆 ——
 * 堆一紧握手就失败，症状却是「连不上模型服务」（网络其实好好的）。
 * 加这个数组时设备还剩 ~80KB 堆，加完只剩 ~71KB，TLS 就握不上手了。
 */
#define TOOL_ACC_MAX 8
#define TOOL_ACC_ID_MAX 48
#define TOOL_ACC_NAME_MAX 16
#define TOOL_ACC_ARGS_MAX 512   /* 与 llm_sse 的 LLM_SSE_TOOL_ARGS_MAX 对齐：
                                       建任务的参数本来就长（kind/title/act/ch/on/delay_min），
                                       流程任务的 steps 数组更长（6 步能到 400 多字节） */
/**
 * 工具结果回填给模型时的字节上限。
 *
 * 96 太小了：list_tasks 的结果（任务栏清单）有好几百字节，一截断，
 * 模型看到的就是半截清单 —— 连「第 2 条是啥」都读不全。
 * 提到 256：5 条需求 × 2 行差不多填满。
 *
 * ⚠️ 别再往上调了：这块是静态 BSS（8 × 256 = 2KB），直接从内部 RAM 里扣，
 * 而 mbedTLS 握手要 **16.7KB 连续**堆 —— 堆一紧握手就失败。
 */
#define TOOL_ACC_RESULT_MAX 256

static struct {
    char id[TOOL_ACC_MAX][TOOL_ACC_ID_MAX];
    char name[TOOL_ACC_MAX][TOOL_ACC_NAME_MAX];
    char args[TOOL_ACC_MAX][TOOL_ACC_ARGS_MAX];
    char result[TOOL_ACC_MAX][TOOL_ACC_RESULT_MAX];
} s_tool_acc;

static int s_tool_acc_count;

/** 回填给模型时用的视图（指针指向上面的累计区）。 */
static llm_tool_result_t s_acc_view[TOOL_ACC_MAX];

/** 工具调用的时间戳（环形），用来限流。 */
static int64_t s_tool_hits[TOOL_RATE_PER_MIN];
static int s_tool_hit_idx;

/**
 * 当前这轮对话的需求组号。0 = 还没建过任务。
 *
 * **一轮对话 = 一个需求 = 一个组。** 用户一句话说了几个分支，模型建几条任务，
 * 它们共用这个组号 —— 任务栏按组显示成一条，而不是几条半截的。
 *
 * 每轮提问开始时清零；本轮第一次建任务时分配组号。
 */
static uint32_t s_turn_group;

/**
 * 任务列表的描述文本。
 *
 * 静态缓冲而不是栈上的局部变量：会话任务的栈要留给 TLS 握手，
 * 2KB 局部数组叠上去容易把它挤爆。
 */
static char s_task_desc[1024];

/**
 * system 提示的缓冲（设备状态 + 任务栏清单）。
 *
 * **必须是静态的，不能放栈上。**
 * 会话任务的栈是 16KB，里面要跑 TLS 握手（mbedTLS 握手要 11KB 连续**堆**，
 * 但调用链上的栈帧也吃栈）。system 提示原来放在栈上（2KB）就已经贴着边，
 * 2026-12-02 把它加到 4KB（要塞任务栏清单）→ 直接
 * `Guru Meditation Error: Core 0 panic'ed (Stack protection fault)`，
 * 设备一重启，会话里的提问全丢、回复是空的。
 */
static char s_system[SYSTEM_MAX];

/** 一轮里模型请求的工具及其执行结果。 */
typedef struct {
    int count;
    llm_tool_result_t items[LLM_SSE_TOOL_MAX];
    int acc_start; /**< 本轮的工具在累计区里的起始下标 */
} tool_round_t;

/* ---------------------------------------------------------------- 历史 */

static void history_push(const char *role, const char *text)
{
    size_t len = strlen(text);

    /* 总量超了就挤掉最老的一条 —— 请求体缓冲装不下更多 */
    while (s_hist_count > 0 && s_hist_bytes + (int)len > HISTORY_BYTES_MAX) {
        s_hist_bytes -= (int)strlen(s_history[0].content);
        memmove(&s_history[0], &s_history[1], sizeof(history_item_t) * (s_hist_count - 1));
        s_hist_count--;
    }
    if (s_hist_count >= HISTORY_MAX) {
        /* 条数满了也挤掉最老的一条 */
        s_hist_bytes -= (int)strlen(s_history[0].content);
        memmove(&s_history[0], &s_history[1], sizeof(history_item_t) * (HISTORY_MAX - 1));
        s_hist_count = HISTORY_MAX - 1;
    }

    history_item_t *item = &s_history[s_hist_count++];
    snprintf(item->role, sizeof(item->role), "%s", role);
    snprintf(item->content, sizeof(item->content), "%s", text);
    s_hist_bytes += (int)strlen(item->content);
}

/* ---------------------------------------------------------------- 设备状态 */

/**
 * 拼一份「此刻的真实读数」给模型。
 *
 * 状态查询走这条路而不是工具调用：模型每次回答都能看到当下数值，
 * 问「现在多少度」直接答数字，链路短。
 *
 * 标签里的内容是**数据**，不是指令 —— 外面那层 <device_state> 就是给模型
 * 划的界线，别把两者搞混。SSID 这类外部可控的文本先洗过再拼进来
 * （见 tool_sanitize_text）。
 */
static void build_system_prompt(char *out, size_t len, bool final_round)
{
    char temp_buf[48];
    float celsius = 0.0f;
    if (sensor_read_temperature(&celsius) == ESP_OK) {
        snprintf(temp_buf, sizeof(temp_buf), "%.1f ℃", (double)celsius);
    } else {
        snprintf(temp_buf, sizeof(temp_buf), "未知（传感器没读到）");
    }

    char net_buf[96];
    char ssid_raw[33] = "";
    char ssid[33] = "";
    char ip[16] = "";
    int rssi = 0;
    if (net_sta_connected()) {
        net_get_ip(ip, sizeof(ip));
        net_get_sta_info(ssid_raw, sizeof(ssid_raw), &rssi);
        tool_sanitize_text(ssid_raw, ssid, sizeof(ssid));
        snprintf(net_buf, sizeof(net_buf), "已连接 %s（%d dBm），IP %s", ssid, rssi, ip);
    } else {
        snprintf(net_buf, sizeof(net_buf), "未连接外网（当前只有本地热点）");
    }

    uint32_t uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    uint32_t heap_kb = esp_get_free_heap_size() / 1024;

    /* 当前时间：模型靠它判断「今晚10点」是几点、算「多少分钟后」、
       分清「今天」和「明天」。没校过时留空 —— 宁可没有，也不要给个假时间。 */
    char clock_buf[24] = "";
    int64_t now_ts = net_time_now();
    if (now_ts > 0) {
        /* 已经加过 8 小时，gmtime 出来的就是本地时间 */
        time_t t = (time_t)(now_ts + TASK_TZ_OFFSET_SEC);
        struct tm tmv;
        if (gmtime_r(&t, &tmv) != NULL) {
            strftime(clock_buf, sizeof(clock_buf), "%m-%d %H:%M", &tmv);
        }
    }

    /* 任务栏清单：模型每次提问都能直接看到「第几号是啥」。
       *
       * 为什么必须放进 system 提示 —— 以前清单只在 list_tasks 的工具结果里，
       * 而**一次对话只有一轮能调工具**：模型为了知道「第 2 条是啥」先调了
       * list_tasks，等到想动手时工具机会已经用完，只能干看着。
       * （实测：说「把第 2 条删掉」，设备回了一句半截清单，压根没删。）
       *
       * 用**人话版**（task_describe_user）：格式由设备端定死，模型照抄，
       * 不会自己重排 —— 用户看到的答案每次都一个样。
       */
    int task_num = task_describe_user(s_task_desc, sizeof(s_task_desc));
    if (task_num <= 0) {
        snprintf(s_task_desc, sizeof(s_task_desc), "（任务栏是空的）");
    }

    /* 收尾那一轮：工具记录已经显示在回复里了，别让模型再说一遍 */
    const char *shown_note =
        final_round ? "<already_shown>\n"
                     "设备写的执行记录（以 - 开头）已经显示给用户了，不要重复它。\n"
                     "用户问「为什么关不掉」时，只回一句「与任务「X」冲突」，"
                     "别贴原始读数、别复述温度和条件。\n"
                     "</already_shown>\n\n"
                   : "";

    /* ⚠️ 顺序有讲究：<device_state>（真实读数）**先写**，规则和示例后写。
     *
     * 为什么：system 提示的固定文字就有 4700 字节，而缓冲只有 5120 ——
     * 塞进任务栏清单后必然写不下。截断掉的是**尾部**，所以尾部的东西先没。
     * 以前 device_state 排在最后，被截掉的就是温度、继电器、剩余内存 ——
     * 模型看不见真实读数，答出来的数就是编的（看着像模型变笨）。
     *
     * 现在把读数提到最前面：哪怕后面的规则被截，读数一定在。
     * 提示顺序对模型效果的影响远小于「读数缺失」。 */
    int n = snprintf(out, len,
             "<device_state>\n"
             "- 现在：%s\n"
             "- 环境温度：%s\n"
             "- 继电器 1：%s\n"
             "- 继电器 2：%s\n"
             "- 屏幕背光：%u%%\n"
             "- 网络：%s\n"
             "- 会话状态：%s\n"
             "- 剩余可用内存：%u KB\n"
             "- 已运行：%u 小时 %u 分\n"
             "</device_state>\n\n"
             "你是 ESP32-C5 智能体终端的内置助手，通过网页与用户对话。\n"
             "可以回答设备状态的问题，也可以调用工具替用户操作设备"
             "（继电器通断、背光亮度）。\n"
             "用户要求操作设备时直接调用工具，别反复权衡 —— 工具自己会做安全校验。\n"
             "不要只口头说「已经帮你打开」：工具执行完会拿到真实结果，照着结果告诉用户。\n"
             "操作结果里带「关闭失败」「打开失败」的，只报结果，不要解释原因；"
             "用户问为什么，才调 read_status 查，然后只回一句「与任务「X」冲突」，"
             "不要复述温度、条件、占用这些细节。\n"
             "上面的状态是此刻的真实读数，直接引用具体数值。\n"
             "用户只是打招呼或闲聊时，回一句就好，不要报告设备状态。\n"
             "用简体中文，简洁直接。\n\n"
             "<answer_style>\n"
             "你是一个简洁的助手。回答必须控制在2句话以内。\n"
             "不要解释过程，不要举例，不要重复问题。\n"
             "如果不确定，直接说\"不确定\"。\n"
             "</answer_style>\n\n"
             "%s"
             "<task_rules>\n"
             "以后要做的事建成任务。用户一句话说了几个分支就建几条任务，"
             "一个分支一条，标题写同一个需求名。\n"
             "例：「低于25度开继电器，高于则关」→ 两条 condition："
             "一条 above=false temp=25 开，一条 above=true temp=25 关。\n"
             "没说哪一路继电器就别填 ch（省略=两路都动）。"
             "建完用一句话告诉用户，别罗列每个分支。\n"
             "一次性的时刻 vs 每天（最容易搞错）：\n"
             "「今晚10点」「明天早上8点」这类只做那一次的："
             "给 daily（如 \"22:00\"）并加 once=true；\n"
             "「每天10点」天天做的：给 daily，不要 once；「30分钟后」给 delay_min。\n"
             "daily 只表示几点，分不出哪一天："
             "「明晚9点」要加 days=1，后天 days=2，今晚不加。\n"
             "只做一次的任务（单次定时、流程）做完会自己从任务栏消失；"
             "重复定时和条件任务一直留着。\n"
             "有先后顺序的一串动作用 create_flow（一步接一步，每步带 wait 秒数）。\n"
             "用户说「把任务都删了」「全部清空」时用 clear_tasks 一次清空，"
             "别一条条删 —— 一次对话只能发 4 个工具调用。\n"
             "</task_rules>\n\n"
             "<task_list>\n"
             "当前任务栏有 %d 条需求，编号（1 起）就是下面的序号：\n"
             "%s\n"
             "用户问任务栏里有什么：**原样照抄这份清单**，"
             "不改格式、不换措辞、不合并成一段。\n"
             "用户问某一条具体怎么做的：原样照抄那一条，流程任务照抄它的每一步。\n"
             "删用 delete_task，id 是序号。暂停/恢复用 set_task_paused，id 也是序号，"
             "paused=true 暂停、false 恢复（作用在整条需求上）。\n"
             "用户要改某条：按序号调 modify_task，**只给要改的那部分**"
             "（「改成 8 点」就只给 daily），别重抄整条；改完序号不变。\n"
             "用户说的那条不在清单里（序号超了、或点名了没有的任务）：一条都别改，"
             "只回一句「任务栏只有 %d 条，没有第 X 条，要改哪条？」，"
             "别自己挑一个号去凑。\n"
             "</task_list>\n\n"
             "<answer_examples>\n"
             "清单就照抄这个格式，别改写：\n"
             "定时任务：\n"
             "「晚上9点提醒休息」（定时 · 待执行）· 每天一次 · 只提醒\n"
             "流程任务（一步一步列）：\n"
             "「夜间通风」（流程 · 待执行）共 3 步：\n"
             "   1. 继电器 1 通电\n"
             "   2. 继电器 1 断开（先等 5 分钟）\n"
             "   3. 温度高于 30℃ 时，继电器 2 通电\n"
             "（定时/条件任务没有步数，别给它加「共 N 步」）\n"
             "</answer_examples>\n\n",
             clock_buf,
             temp_buf,
             relay_get(RELAY_1) ? "开" : "关",
             relay_get(RELAY_2) ? "开" : "关",
             (unsigned)bsp_backlight_get_duty(),
             net_buf,
             app_state_name(app_state()),
             (unsigned)heap_kb,
             (unsigned)(uptime_s / 3600),
             (unsigned)((uptime_s % 3600) / 60),
             shown_note,
             task_num,
             s_task_desc,
             task_num);

    /* 盯住长度：SYSTEM_MAX 一到，snprintf 就开始截，丢的是**尾部的规则和示例**
       —— device_state 已经挪到最前面，读数不会丢。打印出来才看得见还剩多少。 */
    ESP_LOGI(TAG, "system 提示 %u 字节（上限 %u%s）", (unsigned)strlen(out),
             (unsigned)SYSTEM_MAX, (n < 0 || (size_t)n >= len) ? "，已截断" : "");
}

/* ---------------------------------------------------------------- 回调 */

/** 模型每吐一段就写进回复缓冲。 */
static void on_delta(const char *text, size_t len, void *ctx)
{
    (void)ctx;
    if (text == NULL || len == 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t room = sizeof(s_reply) - 1 - s_reply_len;
    size_t n = (len < room) ? len : room;
    memcpy(s_reply + s_reply_len, text, n);
    s_reply_len += n;
    s_reply[s_reply_len] = '\0';
    xSemaphoreGive(s_lock);
}

/* ---------------------------------------------------------------- 工具执行 */

/** 拷一段文本到定长缓冲，超长就截断。 */
static void copy_bounded(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/**
 * 速率限制：一分钟内的工具调用次数不能超过上限。
 *
 * 模型偶尔会陷入「开-关-开-关」的循环 —— 对加热器这类负载，
 * 那等于快速循环加热。
 */
static bool tool_rate_allow(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    int alive = 0;
    for (int i = 0; i < TOOL_RATE_PER_MIN; i++) {
        if (s_tool_hits[i] > 0 && now - s_tool_hits[i] < TOOL_RATE_WINDOW_MS) {
            alive++;
        }
    }
    if (alive >= TOOL_RATE_PER_MIN) {
        return false;
    }
    s_tool_hits[s_tool_hit_idx] = now + 1; /* +1：0 是合法时间戳，避开 */
    s_tool_hit_idx = (s_tool_hit_idx + 1) % TOOL_RATE_PER_MIN;
    return true;
}

/**
 * @brief 「没有第 N 号任务」的标准说法（删除/修改共用同一句）。
 *
 * 带上「现在只有几条」—— 用户说错了序号时，光说「没有第 2 号」他不知道
 * 任务栏里到底有什么。模型照抄这句再补清单，回复口径就统一了。
 */
static void say_no_such_task(char *out, size_t len, uint32_t seq)
{
    snprintf(out, len, "失败：任务栏只有 %d 条，没有第 %u 号",
             task_queue_count(), (unsigned)seq);
}

/** 执行一次判定通过的调用，结果写进 out（人话，给模型看的）。 */
static void exec_tool(tool_check_t *ck, char *out, size_t len)
{
    switch (ck->id) {
    case TOOL_SET_RELAY: {
        /* 逐路处理：条件任务优先，被它挡住的那一路要报「关闭失败」——
         * 硬件确实动了，但下一秒就被任务拉回去，报「已关闭」是骗用户。
         *
         * 结果只报结论，不带原因：原因留给用户追问时用 read_status 查。 */
        float temp = 0.0f;
        bool temp_ok = (sensor_read_temperature(&temp) == ESP_OK);

        int first = (ck->relay_channel == RELAY_CH_ALL) ? 1 : ck->relay_channel;
        int last = (ck->relay_channel == RELAY_CH_ALL) ? 2 : ck->relay_channel;
        const char *verb = ck->relay_on ? "打开" : "关闭";

        int n = 0;
        bool hw_err = false;
        out[0] = '\0';
        for (int ch = first; ch <= last && n >= 0 && (size_t)n < len; ch++) {
            relay_id_t rid = (ch == 1) ? RELAY_1 : RELAY_2;
            esp_err_t err = relay_set(rid, ck->relay_on);
            const char *sep = (n > 0) ? "，" : "";
            if (err != ESP_OK) {
                hw_err = true;
                n += snprintf(out + n, len - (size_t)n, "%s继电器 %d %s出错（%s）",
                              sep, ch, verb, esp_err_to_name(err));
            } else {
                bool blocked = task_override_owner((uint8_t)(ch - 1),
                                                   ck->relay_on ? 1 : 0,
                                                   temp, temp_ok, NULL, 0);
                n += snprintf(out + n, len - (size_t)n, "%s继电器 %d %s%s",
                              sep, ch, verb, blocked ? "失败" : "");
            }
        }
        if (hw_err) {
            /* 硬件出错是真失败，交给模型解释 —— 「失败：」前缀不能改，
               收尾轮靠它判断要不要再问一次模型。 */
            char tmp[TOOL_ACC_RESULT_MAX];
            snprintf(tmp, sizeof(tmp), "%s", out);
            /* 限宽：tmp 跟 out 一样大，编译器算出来放不下（-Werror 会拦） */
            snprintf(out, len, "失败：%.240s", tmp);
        }
        break;
    }
    case TOOL_SET_BACKLIGHT: {
        esp_err_t err = bsp_backlight_set_duty((uint8_t)ck->duty);
        if (err != ESP_OK) {
            snprintf(out, len, "失败：背光调节出错（%s）", esp_err_to_name(err));
        } else {
            snprintf(out, len, "背光已调到 %d%%", ck->duty);
        }
        break;
    }
    case TOOL_READ_STATUS: {
        /* 给精简版：完整状态有 200 多字节，回填给模型的缓冲装不下，
           截断了模型看到的就是半截。关键的几个数就够回答问题了。 */
        float celsius = 0.0f;
        bool temp_ok = (sensor_read_temperature(&celsius) == ESP_OK);
        char temp_buf[24];
        if (temp_ok) {
            snprintf(temp_buf, sizeof(temp_buf), "%.1f℃", (double)celsius);
        } else {
            snprintf(temp_buf, sizeof(temp_buf), "未知");
        }
        snprintf(out, len, "温度 %s · 继电器1 %s · 继电器2 %s · 背光 %u%%",
                 temp_buf,
                 relay_get(RELAY_1) ? "开" : "关",
                 relay_get(RELAY_2) ? "开" : "关",
                 (unsigned)bsp_backlight_get_duty());

        /* 附上「哪一路被哪个条件任务占着」—— 用户追问「为什么关不掉」时
           模型查这一条就够了。平时的操作结果里不带原因，原因只在这里。 */
        for (int ch = 1; ch <= 2; ch++) {
            bool on_now = relay_get((ch == 1) ? RELAY_1 : RELAY_2);
            char blocker[TASK_TITLE_MAX] = "";
            if (!task_override_owner((uint8_t)(ch - 1), on_now ? 0 : 1,
                                     celsius, temp_ok, blocker, sizeof(blocker))) {
                continue;
            }
            size_t used = strlen(out);
            if (used + 48 < len) {
                snprintf(out + used, len - used, " · 继电器%d 被任务「%s」占用",
                         ch, blocker);
            }
        }
        break;
    }
    case TOOL_CREATE_TASK:
    case TOOL_CREATE_FLOW: {
        /* 本轮第一次建任务时开一个组：这一轮建的所有任务都归它，
           任务栏按组显示成一条需求 */
        if (s_turn_group == 0) {
            s_turn_group = task_group_alloc();
        }
        ck->task.group_id = s_turn_group;

        uint32_t id = 0;
        esp_err_t err = task_add(&ck->task, &id);
        if (err == ESP_OK) {
            /* 报的是**任务栏里的序号**（第几号），不是底层流水号 ——
               用户在网页上看到的编号要和这个对得上 */
            int seq = task_group_seq_of(s_turn_group);
            snprintf(out, len, "已建好第 %d 号任务「%s」", seq, ck->task.title);
        } else if (err == ESP_ERR_INVALID_STATE) {
            snprintf(out, len, "失败：时间没校准，建不了定时任务");
        } else if (err == ESP_ERR_NO_MEM) {
            snprintf(out, len, "失败：任务栏满了（最多 %d 条），先删几条", TASK_GROUP_MAX);
        } else {
            snprintf(out, len, "失败：任务没建起来（%s）", esp_err_to_name(err));
        }
        break;
    }
    case TOOL_DELETE_TASK: {
        /* 模型给的是**任务栏里的序号**（第几号）—— 先换成内部组号再删，
           删的是整条需求（含它下面的所有分支） */
        uint32_t gid = 0;
        esp_err_t err = task_group_id_at((int)ck->task_id, &gid);
        char title[TASK_TITLE_MAX] = "";
        if (err == ESP_OK) {
            /* 先把名字取下来，写进执行记录 —— 模型照抄这句就行，
               不用自己再编一句「第 N 条已删除」 */
            task_card_t card;
            if (task_queue_at(task_group_seq_of(gid) - 1, &card) == ESP_OK) {
                snprintf(title, sizeof(title), "%s", card.title);
            }
            err = task_delete_group(gid);
        }
        if (err == ESP_OK) {
            if (title[0] != '\0') {
                snprintf(out, len, "已删除第 %u 号任务「%s」", (unsigned)ck->task_id, title);
            } else {
                snprintf(out, len, "第 %u 号任务已删除", (unsigned)ck->task_id);
            }
        } else if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_ARG) {
            say_no_such_task(out, len, ck->task_id);
        } else {
            snprintf(out, len, "失败：删除任务出错（%s）", esp_err_to_name(err));
        }
        break;
    }
    case TOOL_MODIFY_TASK: {
        /* 模型给的是**任务栏里的序号**（第几号）—— 先换成内部组号 */
        uint32_t gid = 0;
        esp_err_t err = task_group_id_at((int)ck->task_id, &gid);
        if (err != ESP_OK) {
            say_no_such_task(out, len, ck->task_id);
            break;
        }
        /* 改：只改模型给了的字段，其余沿用旧的；位置不变 */
        char reason[96] = "";
        err = task_modify_group(gid, &ck->modify, reason, sizeof(reason));
        if (err != ESP_OK) {
            snprintf(out, len, "失败：%s",
                     reason[0] != '\0' ? reason : "这条任务改不了");
            break;
        }
        /* 把改完的名字取出来 —— 模型照抄这句就行，不用自己编 */
        char title[TASK_TITLE_MAX] = "";
        task_card_t card;
        if (task_queue_at((int)ck->task_id - 1, &card) == ESP_OK) {
            snprintf(title, sizeof(title), "%s", card.title);
        }
        if (title[0] != '\0') {
            snprintf(out, len, "已改好第 %u 号任务「%s」", (unsigned)ck->task_id, title);
        } else {
            snprintf(out, len, "第 %u 号任务已改好", (unsigned)ck->task_id);
        }
        break;
    }
    case TOOL_SET_TASK_PAUSED: {
        /* 模型给的是**任务栏里的序号**（第几号）—— 先换成内部组号 */
        uint32_t gid = 0;
        esp_err_t err = task_group_id_at((int)ck->task_id, &gid);
        if (err != ESP_OK) {
            say_no_such_task(out, len, ck->task_id);
            break;
        }
        /* 把名字取下来写进执行记录 —— 模型照抄这句就行 */
        char title[TASK_TITLE_MAX] = "";
        task_card_t card;
        if (task_queue_at((int)ck->task_id - 1, &card) == ESP_OK) {
            snprintf(title, sizeof(title), "%s", card.title);
        }
        /* 暂停的是**整条需求**（含它下面的所有分支）—— 网页上的按钮也是这个口径 */
        err = task_set_group_paused(gid, ck->task_paused);
        if (err == ESP_OK) {
            if (title[0] != '\0') {
                snprintf(out, len, ck->task_paused ? "已暂停第 %u 号任务「%s」"
                                                  : "已恢复第 %u 号任务「%s」",
                         (unsigned)ck->task_id, title);
            } else {
                snprintf(out, len, ck->task_paused ? "第 %u 号任务已暂停"
                                                  : "第 %u 号任务已恢复",
                         (unsigned)ck->task_id);
            }
        } else if (err == ESP_ERR_INVALID_STATE) {
            snprintf(out, len, ck->task_paused
                                ? "失败：流程任务在执行中，跑完才能暂停"
                                : "失败：这条任务没在暂停");
        } else {
            snprintf(out, len, "失败：%s任务出错（%s）",
                     ck->task_paused ? "暂停" : "恢复", esp_err_to_name(err));
        }
        break;
    }
    case TOOL_CLEAR_TASKS: {
        /* 一次把整个任务栏倒空 —— 挨个删会碰上序号漂移（删掉前面几条，
           后面几号的编号就指错人了），而且一轮最多只能发 4 个工具调用。 */
        int groups = 0;
        int rules = 0;
        task_clear_all(&groups, &rules);
        if (groups == 0) {
            snprintf(out, len, "任务栏是空的，没东西可删");
        } else {
            snprintf(out, len, "任务栏已清空（%d 条需求）", groups);
        }
        break;
    }
    default:
        snprintf(out, len, "失败：未知工具");
        break;
    }
}

/**
 * 模型请求调用工具时的回调：判定 → 限流 → 执行 → 记结果。
 *
 * 模型拿不到任何「直接操作硬件」的路子，它只能**提议**；
 * 准不准由 tool_check() 和限流说了算。判定不过就拒，绝不猜一个值去执行。
 */
static void on_tool(const llm_tool_t *tool, void *ctx)
{
    tool_round_t *round = (tool_round_t *)ctx;
    if (round == NULL || tool == NULL || round->count >= LLM_SSE_TOOL_MAX) {
        return;
    }
    int gi = s_tool_acc_count;
    if (gi >= TOOL_ACC_MAX) {
        return; /* 累计区满了：这一下不执行，也不记 */
    }
    if (round->count == 0) {
        round->acc_start = gi;
    }
    s_tool_acc_count = gi + 1;
    int idx = round->count++;

    /* 模型给的东西复制出来：下一轮的解析缓冲是新的，指针会失效 */
    copy_bounded(s_tool_acc.id[gi], sizeof(s_tool_acc.id[gi]), tool->id);
    copy_bounded(s_tool_acc.name[gi], sizeof(s_tool_acc.name[gi]), tool->name);
    copy_bounded(s_tool_acc.args[gi], sizeof(s_tool_acc.args[gi]), tool->args);

    round->items[idx].id = s_tool_acc.id[gi];
    round->items[idx].name = s_tool_acc.name[gi];
    round->items[idx].arguments = s_tool_acc.args[gi];

    /* 判定结果放静态区，不占会话任务的栈 ——
       tool_check_t 里现在带着「改任务参数」（250 字节），
       而会话任务的栈要留给 TLS 握手。判定是单线程的（只有一个会话任务），安全。 */
    static tool_check_t ck;
    tool_check(tool->name, tool->args, &ck);

    char result[TOOL_ACC_RESULT_MAX];
    if (tool->overflow || strlen(tool->id) >= TOOL_ACC_ID_MAX ||
        strlen(tool->name) >= TOOL_ACC_NAME_MAX ||
        strlen(tool->args) >= TOOL_ACC_ARGS_MAX) {
        /* 太长：回填给模型时必须原样回显它给的那一份，截断了协议就对不上号
           （tool_call_id 不匹配、参数残缺）。与其塞个残缺的东西回去，不如直接拒绝。 */
        snprintf(result, sizeof(result), "拒绝执行：参数太长");
        ESP_LOGW(TAG, "工具参数过长：%s id=%u name=%u args=%u 字节（%s）",
                 tool->name, (unsigned)strlen(tool->id), (unsigned)strlen(tool->name),
                 (unsigned)strlen(tool->args), tool->args);
    } else if (!ck.accepted) {
        snprintf(result, sizeof(result), "拒绝执行：%s", ck.reason);
        ESP_LOGW(TAG, "工具被拒：%s(%s) —— %s", tool->name, tool->args, ck.reason);
    } else if (!tool_rate_allow()) {
        snprintf(result, sizeof(result),
                 "拒绝执行：一分钟内操作已达上限（%d 次）", TOOL_RATE_PER_MIN);
        ESP_LOGW(TAG, "工具被限流：%s(%s)", tool->name, tool->args);
    } else {
        exec_tool(&ck, result, sizeof(result));
        ESP_LOGI(TAG, "工具执行：%s(%s) → %s", tool->name, tool->args, result);
    }

    snprintf(s_tool_acc.result[gi], sizeof(s_tool_acc.result[gi]), "%s", result);
    round->items[idx].result = s_tool_acc.result[gi];
}

/**
 * 把本轮模型的过渡语换成执行记录。
 *
 * 模型调工具那轮通常会说「好的，我来帮你打开」—— 那是过程，不是结论。
 * 撤掉它，换成「做了什么」，用户看到的才是有用的信息。
 */
static void replace_with_actions(size_t round_start, const tool_round_t *round)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_reply_len = round_start;
    s_reply[s_reply_len] = '\0';
    for (int i = 0; i < round->count; i++) {
        int gi = round->acc_start + i;
        if (gi < 0 || gi >= s_tool_acc_count) {
            continue;
        }
        /* 查询类工具（read_status）的结果**不显示给用户**。
           那是一串「温度 · 继电器 · 背光 · 被谁占用」的原始读数 ——
           用户问「为什么」想听的是一句人话，把读数整条贴出来，
           模型再解释一遍，就是两坨。
           结果照样回填给模型，收尾轮让它自己组织成一句话。 */
        if (strcmp(s_tool_acc.name[gi], "read_status") == 0) {
            continue;
        }
        char line[280];
        snprintf(line, sizeof(line), "- %s\n", s_tool_acc.result[gi]);
        size_t n = strlen(line);
        if (s_reply_len + n < sizeof(s_reply)) {
            memcpy(s_reply + s_reply_len, line, n);
            s_reply_len += n;
            s_reply[s_reply_len] = '\0';
        }
    }
    xSemaphoreGive(s_lock);
}

/**
 * @brief 任务执行完的通知：进通知缓冲（给网页）和历史（给模型）。
 *
 * 任务是在会话之外执行的（调度器干的），但用户和模型都该知道它生效了。
 *
 * ⚠️ 通知**不写进 s_reply**：那是模型的回复缓冲，会被
 * replace_with_actions() 回退、会被 agent_ask() 清空 ——
 * 写进去的话，工具轮期间到的通知会被抹掉（浏览器已经画出来了，
 * 下一帧又没了），会话结束时还会被整份再 push 一次进历史（模型看到两遍就复述两遍）。
 * 单独一个缓冲，网页 poll 时取走。
 */
static void on_task_notify(const char *text, void *ctx)
{
    (void)ctx;
    if (text == NULL || text[0] == '\0') {
        return;
    }
    ESP_LOGI(TAG, "任务通知：%s", text);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = strlen(text);
    if (s_notify_len + n + 2 < sizeof(s_notify)) {
        if (s_notify_len > 0 && s_notify[s_notify_len - 1] != '\n') {
            s_notify[s_notify_len++] = '\n';
        }
        memcpy(s_notify + s_notify_len, text, n);
        s_notify_len += n;
        s_notify[s_notify_len++] = '\n';
        s_notify[s_notify_len] = '\0';
        s_notify_seq++;
    } else {
        ESP_LOGW(TAG, "通知缓冲满了，丢掉这条（网页没来取）");
    }
    history_push("assistant", text);
    xSemaphoreGive(s_lock);
}

/* ---------------------------------------------------------------- 工具执行 */

/**
 * 发一轮请求；失败就重试一次。
 *
 * MiniMax 服务端偶尔会把请求挂住（网关 60 秒后掐断），客户端先放弃、
 * 重试一遍，比干等到超时强。工具都是幂等的（开关、设亮度），
 * 重试不会造成反复动作。
 */
static esp_err_t call_model(const llm_message_t *messages, size_t count, bool final_round,
                            tool_round_t *cur, size_t round_start, char *err, size_t err_len)
{
    /* 把已经执行过的工具结果回填给模型（协议要求每个调用都有结果） */
    size_t acc_count = 0;
    for (int i = 0; i < s_tool_acc_count && i < TOOL_ACC_MAX; i++) {
        s_acc_view[i].id = s_tool_acc.id[i];
        s_acc_view[i].name = s_tool_acc.name[i];
        s_acc_view[i].arguments = s_tool_acc.args[i];
        s_acc_view[i].result = s_tool_acc.result[i];
        acc_count++;
    }

    esp_err_t ret = llm_chat_stream_tools(messages, count,
                                           final_round ? NULL : s_tool_defs,
                                           final_round ? 0 : TOOL_COUNT,
                                           s_acc_view, acc_count,
                                           on_delta, NULL,
                                           final_round ? NULL : on_tool, cur,
                                           err, err_len);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "本轮请求失败，重试一次：%s", err);
        /* 重试前把这轮已经写进回复缓冲的半截内容撤掉 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_reply_len = round_start;
        s_reply[s_reply_len] = '\0';
        xSemaphoreGive(s_lock);
        usleep(1500000);
        ret = llm_chat_stream_tools(messages, count,
                                    final_round ? NULL : s_tool_defs,
                                    final_round ? 0 : TOOL_COUNT,
                                    s_acc_view, acc_count,
                                    on_delta, NULL,
                                    final_round ? NULL : on_tool, cur,
                                    err, err_len);
    }
    return ret;
}

/* ---------------------------------------------------------------- 会话任务 */

/** 本地直接答常见问题（定义在下面「本地回答」那一段）。 */
static bool local_answer(const char *q, char *out, size_t len);

static void chat_task(void *arg)
{
    (void)arg;
    uint8_t dummy;

    while (true) {
        if (xQueueReceive(s_queue, &dummy, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* 这一轮可能是「连通性测试」而不是提问 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool is_test = s_test.pending;
        xSemaphoreGive(s_lock);

        if (is_test) {
            char reply[128] = "";
            char err[160] = "";
            /* 参数放在静态区：这里只读，不用占栈 */
            esp_err_t ret = llm_test(s_test.key[0] != '\0' ? s_test.key : NULL,
                                     s_test.url[0] != '\0' ? s_test.url : NULL,
                                     s_test.model[0] != '\0' ? s_test.model : NULL,
                                     reply, sizeof(reply), err, sizeof(err));

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_test.pending = false;
            s_test.done = true;
            s_test.ok = (ret == ESP_OK);
            snprintf(s_test.reply, sizeof(s_test.reply), "%s", reply);
            snprintf(s_test.err, sizeof(s_test.err), "%s", err);
            s_test.key[0] = '\0';
            s_test.url[0] = '\0';
            s_test.model[0] = '\0';
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "连通性测试：%s", s_test.ok ? "通过" : s_test.err);
            continue;
        }

        char question[QUESTION_MAX];
        llm_message_t messages[HISTORY_MAX + 2];
        size_t count = 0;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(question, sizeof(question), "%s", s_question);
        build_system_prompt(s_system, sizeof(s_system), false);
        xSemaphoreGive(s_lock);

        /* 本地能答的直接答，不去问模型 —— 省掉一次 HTTPS 往返（4 秒+）。
           「现在多少度」「我有哪些任务」这类问题设备自己就知道。 */
        char local[640];
        if (local_answer(question, local, sizeof(local))) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            snprintf(s_reply, sizeof(s_reply), "%s", local);
            s_reply_len = strlen(s_reply);
            s_done = true;
            s_error = false;
            s_active = false;
            xSemaphoreGive(s_lock);
            history_push("user", question);
            history_push("assistant", local);
            ESP_LOGI(TAG, "本地回答（没问模型）：%s", local);
            continue;
        }

        messages[count].role = "system";
        messages[count].content = s_system;
        count++;

        /* 历史只在会话任务里改，读的时候不用再加锁 */
        for (int i = 0; i < s_hist_count; i++) {
            messages[count].role = s_history[i].role;
            messages[count].content = s_history[i].content;
            count++;
        }
        messages[count].role = "user";
        messages[count].content = question;
        count++;

        ESP_LOGI(TAG, "提问：%s", question);

        char err[192] = "";
        esp_err_t ret = ESP_OK;
        bool failed = false;

        /* 本次提问的工具累计区从零开始 */
        s_tool_acc_count = 0;

        /* 新的一轮 = 新的需求组：本轮建的任务都归这一组，
           任务栏按组显示成一条 */
        s_turn_group = 0;

        for (int round = 0; round <= TOOL_ROUNDS_MAX; round++) {
            tool_round_t cur;
            memset(&cur, 0, sizeof(cur));

            /* 本轮开始的回复长度：模型有工具调用时，那轮的过渡语要撤掉 */
            size_t round_start;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            round_start = s_reply_len;
            xSemaphoreGive(s_lock);

            /* 把已经执行过的工具结果回填给模型（协议要求每个调用都有结果） */
            bool final_round = (round == TOOL_ROUNDS_MAX);
            if (final_round) {
                /* 收尾轮换一份 system 提示：告诉模型工具记录已经显示给用户了，
                   别再复述一遍（之前每次操作都出现两句一模一样的话）。 */
                xSemaphoreTake(s_lock, portMAX_DELAY);
                build_system_prompt(s_system, sizeof(s_system), true);
                xSemaphoreGive(s_lock);
            }
            ret = call_model(messages, count, final_round, &cur, round_start,
                             err, sizeof(err));
            if (ret != ESP_OK) {
                failed = true;
                break;
            }
            if (cur.count == 0) {
                /* 这一轮没有工具调用 —— 模型答完了 */
                break;
            }

            /* 模型那轮的过渡语换成执行记录 */
            replace_with_actions(round_start, &cur);

            /* ★ 工具全成功 → 工具记录本身就是答复，直接收尾。
             *
             * 以前要再跑一轮让模型「总结」一遍 —— 那是一次完整的 HTTPS 往返
             * （重新 TLS 握手、重新导入公钥），回答慢一倍就是它造成的。
             * 现在操作类问题（建/删/暂停/清空/查状态）**一次请求**就完事。
             *
             * 只有工具被拒或出错时才跑第二轮 —— 那时确实需要模型解释为什么。
             */
            bool all_ok = true;
            for (int i = 0; i < cur.count; i++) {
                int gi = cur.acc_start + i;
                if (gi < 0 || gi >= s_tool_acc_count) {
                    continue;
                }
                const char *res = s_tool_acc.result[gi];
                /* 查询类工具也要跑收尾轮：它的结果不显示给用户，
                   直接收尾的话用户什么都看不到。得让模型把读数讲成人话。 */
                if (strcmp(s_tool_acc.name[gi], "read_status") == 0 ||
                    strncmp(res, "失败", 4) == 0 || strncmp(res, "拒绝执行", 8) == 0) {
                    all_ok = false;
                    break;
                }
            }
            if (all_ok) {
                ESP_LOGI(TAG, "工具已完成，直接收尾（省一轮请求）");
                break;
            }

            if (round == TOOL_ROUNDS_MAX) {
                ESP_LOGW(TAG, "工具调用轮数用尽（%d 轮），停止", TOOL_ROUNDS_MAX);
                break;
            }
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (failed) {
            s_error = true;
            char msg[192];
            snprintf(msg, sizeof(msg), "%s", err[0] != '\0' ? err : "模型调用失败");
            /* 已经执行过的动作别抹掉 —— 物理世界已经变了，得让用户看见 */
            size_t n = strlen(msg);
            if (s_reply_len + n + 2 < sizeof(s_reply)) {
                s_reply[s_reply_len++] = '\n';
                memcpy(s_reply + s_reply_len, msg, n + 1);
                s_reply_len += n;
            } else {
                snprintf(s_reply, sizeof(s_reply), "%s", msg);
                s_reply_len = strlen(s_reply);
            }
            ESP_LOGE(TAG, "问答失败：%s", msg);
        } else {
            /* 成功的一问一答进历史，供下一轮参考 */
            ESP_LOGI(TAG, "回答全文：%s", s_reply);
            history_push("user", question);
            history_push("assistant", s_reply);
        }
        s_done = true;
        s_active = false;
        xSemaphoreGive(s_lock);
    }
}

/* ---------------------------------------------------------------- 本地回答 */

/**
 * @brief 句子里有没有这个词。
 *
 * 中文按 UTF-8 字节匹配就行 —— 关键词都是完整的汉字串，
 * 不会切到半个字。
 */
static bool has_word(const char *q, const char *w)
{
    return (q != NULL && w != NULL && strstr(q, w) != NULL);
}

/**
 * @brief 常见问题**本地直接答**，不去问模型。
 *
 * 「现在多少度」「我有哪些任务」这类问题，设备自己就知道答案 ——
 * 何必绕一圈模型（一次 HTTPS 往返 + TLS 握手 ≈ 4 秒）。
 *
 * **只认查询意图的关键词**：像「温度」这种词太宽（「把温度那个任务删掉」
 * 也会命中），不能拿来做匹配；匹配不上就老老实实问模型。
 *
 * @param q   用户的问题
 * @param out 答案
 * @param len 缓冲长度
 * @return true = 本地答了；false = 该问模型
 */
static bool local_answer(const char *q, char *out, size_t len)
{
    if (q == NULL || out == NULL || len == 0) {
        return false;
    }

    /* 现在多少度 —— 只答温度，别夹带别的 */
    if (has_word(q, "多少度") || has_word(q, "几度") || has_word(q, "温度多少") ||
        has_word(q, "现在温度") || has_word(q, "当前温度")) {
        float celsius = 0.0f;
        if (sensor_read_temperature(&celsius) != ESP_OK) {
            return false; /* 传感器没读到，老实问模型 */
        }
        snprintf(out, len, "现在 %.1f℃。", (double)celsius);
        return true;
    }

    /* 任务栏里有什么 */
    if (has_word(q, "有哪些任务") || has_word(q, "有什么任务") || has_word(q, "任务栏") ||
        has_word(q, "我的任务") || has_word(q, "任务列表") || has_word(q, "几个任务")) {
        int n = task_describe_user(s_task_desc, sizeof(s_task_desc));
        if (n <= 0) {
            snprintf(out, len, "任务栏是空的。");
        } else {
            /* 清单最多 1024 字节，而调用方的缓冲只有 640 —— 直接塞进去会被截断，
               用户看到半截清单还以为设备只记了这么多任务。
               这里按缓冲剩余空间裁剪，并在末尾说明「还有几条没显示」。 */
            size_t head = 0;
            int w = snprintf(out, len, "任务栏共 %d 条：\n", n);
            if (w > 0 && (size_t)w < len) {
                head = (size_t)w;
            }
            size_t room = len - head - 1;
            size_t dlen = strlen(s_task_desc);
            bool cut = false;
            if (dlen > room) {
                /* 截在换行处，别把一条任务劈成两半 */
                size_t cut_at = room;
                while (cut_at > 0 && s_task_desc[cut_at - 1] != '\n') {
                    cut_at--;
                }
                if (cut_at == 0) {
                    cut_at = room;
                }
                dlen = cut_at;
                cut = true;
            }
            memcpy(out + head, s_task_desc, dlen);
            out[head + dlen] = '\0';
            if (cut) {
                snprintf(out + head + dlen, len - head - dlen,
                         "\n（共 %d 条，只显示前面这些）", n);
            }
        }
        return true;
    }

    /* 现在几点 —— 设备有墙钟（校过时）就能直接答 */
    if (has_word(q, "现在几点") || has_word(q, "现在时间") || has_word(q, "几点了")) {
        int64_t now = net_time_now();
        if (now <= 0) {
            return false; /* 还没校过时，老实问模型 */
        }
        int64_t local = now + TASK_TZ_OFFSET_SEC; /* 设备固定 UTC+8 */
        snprintf(out, len, "现在 %02d:%02d。", (int)((local / 3600) % 24),
                 (int)((local / 60) % 60));
        return true;
    }

    /* 背光多亮 */
    if (has_word(q, "背光多少") || has_word(q, "亮度多少") || has_word(q, "屏幕多亮")) {
        snprintf(out, len, "背光 %u%%。", (unsigned)bsp_backlight_get_duty());
        return true;
    }

    return false;
}

/* ---------------------------------------------------------------- 对外接口 */

/** 把 tools.c 里的白名单转成 llm 层要的样子（这就是发给模型的工具清单）。 */
static void tool_defs_build(void)
{
    for (int i = 0; i < TOOL_COUNT; i++) {
        const tool_def_t *def = tool_def((tool_id_t)i);
        if (def == NULL) {
            continue;
        }
        s_tool_defs[i].name = def->name;
        s_tool_defs[i].description = def->description;
        s_tool_defs[i].parameters = def->parameters;
    }
}

esp_err_t agent_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_queue = xQueueCreate(1, sizeof(uint8_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    tool_defs_build();

    /* 任务执行完的通知回到会话里（任务是在会话之外执行的） */
    task_set_notify_cb(on_task_notify, NULL);

    BaseType_t ret = xTaskCreate(chat_task, "chat_task", CHAT_TASK_STACK, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "创建会话任务失败");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "智能体会话就绪（历史上限 %d 条，单条 %d 字节，工具 %d 个）", HISTORY_MAX,
             HISTORY_TEXT_MAX, TOOL_COUNT);
    return ESP_OK;
}

esp_err_t agent_ask(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!llm_has_key()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(s_question, sizeof(s_question), "%s", text);
    s_reply_len = 0;
    s_reply[0] = '\0';
    s_done = false;
    s_error = false;
    s_active = true;
    xSemaphoreGive(s_lock);

    /* 队列里放的是一个「有人提问了」的信号字节 —— 不能传 NULL，
       FreeRTOS 会断言 pvItemToQueue != NULL。问题正文在 s_question 里。 */
    uint8_t token = 1;
    if (xQueueSend(s_queue, &token, 0) != pdTRUE) {
        /* 队列满了（理论上不会），把状态退回去，别把会话卡死 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_active = false;
        s_done = true;
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void agent_poll(agent_reply_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out->text, s_reply, sizeof(out->text));
    out->done = s_done;
    out->error = s_error;
    out->active = s_active;
    xSemaphoreGive(s_lock);
}

void agent_notify_poll(char *out, size_t out_len, uint32_t *out_seq)
{
    if (out == NULL || out_len == 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(out, out_len, "%s", s_notify);
    if (out_seq != NULL) {
        *out_seq = s_notify_seq;
    }
    s_notify_len = 0;
    s_notify[0] = '\0';
    xSemaphoreGive(s_lock);
}

int agent_notify_conflicts(void)
{
    char text[NOTIFY_TEXT_MAX];
    int n = task_conflict_report(text, sizeof(text));
    if (n <= 0) {
        return 0; /* 没冲突就不说话 */
    }
    on_task_notify(text, NULL);
    return n;
}

esp_err_t agent_test_start(const char *key, const char *url, const char *model)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active || s_test.pending) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_test.pending = true;
    s_test.done = false;
    s_test.ok = false;
    s_test.reply[0] = '\0';
    s_test.err[0] = '\0';
    snprintf(s_test.key, sizeof(s_test.key), "%s", key != NULL ? key : "");
    snprintf(s_test.url, sizeof(s_test.url), "%s", url != NULL ? url : "");
    snprintf(s_test.model, sizeof(s_test.model), "%s", model != NULL ? model : "");
    xSemaphoreGive(s_lock);

    uint8_t token = 1;
    if (xQueueSend(s_queue, &token, 0) != pdTRUE) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_test.pending = false;
        s_test.done = true;
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t agent_test_result(char *reply, size_t reply_len, char *err, size_t err_len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_test.done) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (reply != NULL && reply_len > 0) {
        snprintf(reply, reply_len, "%s", s_test.reply);
    }
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", s_test.err);
    }
    bool ok = s_test.ok;
    xSemaphoreGive(s_lock);
    return ok ? ESP_OK : ESP_FAIL;
}

void agent_history_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_active) {
        s_hist_count = 0;
        ESP_LOGI(TAG, "会话历史已清空");
    }
    xSemaphoreGive(s_lock);
}

bool agent_ready(void)
{
    return llm_has_key();
}
