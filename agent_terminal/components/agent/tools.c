/**
 * @file tools.c
 * @brief 工具白名单与参数判定实现。
 *
 * 这里是模型与物理世界之间唯一的闸门：模型只能「提议」，这里决定「准不准」。
 * 所以这里的代码要**默认怀疑**：
 *   - 名字不在白名单 → 拒；
 *   - 参数不是对象 → 拒；
 *   - 参数值不认识 → 拒；
 *   - 数值越界 → 按参数的安全含义决定「拒」还是「钳」。
 */
#include "tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

/* ---------------------------------------------------------------- 工具表 */

/**
 * 工具表：新增工具只改这一处。
 *
 * description 是给模型看的 —— 写清楚「这个工具能干什么、参数怎么填」，
 * 模型照着填的准确率最高。parameters 是 JSON Schema，required 里的参数
 * 缺一个就该被拒。
 *
 * ⚠️ 这里的中文一个字 3 字节，别写太长：工具定义是要塞进请求体的
 * （6 个工具合计 2.3KB），请求体越大会话越慢（而且要占堆）。
 *
 * ⚠️ **别把长篇规矩写进 description。** 工具定义每次请求都带，
 * 而「一句话拆几个分支」这类规矩写进 system 提示更合适 ——
 * system 提示虽然也每次带，但它不在每个工具下面重复 N 遍。
 */
static const tool_def_t s_tools[TOOL_COUNT] = {
    [TOOL_SET_RELAY] = {
        .name = "set_relay",
        .description =
            "把继电器通电或断电。通道参数名**必须**是 channel（编号 1 或 2），"
            "不要写成 ch / relay / num；用户没说哪一路就整个省略，等于两路都动。"
            "on 是 true 表示通电、false 表示断电。用户要求就立即调用。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"channel\":{\"type\":\"integer\",\"enum\":[0,1,2]},"
            "\"on\":{\"type\":\"boolean\"}},"
            "\"required\":[\"on\"]}",
    },
    [TOOL_SET_BACKLIGHT] = {
        .name = "set_backlight",
        .description = "调屏幕背光亮度。duty 是 0~100 的百分比。用户要求就立即调用。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"duty\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100}},"
            "\"required\":[\"duty\"]}",
    },
    [TOOL_READ_STATUS] = {
        .name = "read_status",
        .description = "读一次设备当前状态（温度、继电器、背光）。不需要参数。",
        .parameters = "{\"type\":\"object\",\"properties\":{}}",
    },
    [TOOL_CREATE_TASK] = {
        .name = "create_task",
        .description =
            "建一条任务，让设备在将来某个时刻做某件事。kind=timer 定时 / condition 条件触发。"
            "title 是任务名。act=relay 开关继电器 / backlight 调背光 / remind 只提醒。"
            "timer 给 delay_min（多少分钟后）或 daily（几点如 22:00）；"
            "condition 给 temp 加 above 加 hold_min。"
            "ch 省略就是两路继电器都动。"
            "★ daily 配 once=true = **只那一次**（今晚10点、明天早上8点）："
            "下一个该时刻执行一次就完事，做完自动从任务栏消失。"
            "daily 不带 once = **每天都做**（每天10点）。"
            "只给 delay_min 的也是只做一次。"
            "★ **「明天」「后天」要加 days**：daily 只能表示几点，分不出哪一天 —— "
            "「明晚9点」和「今晚9点」时刻一样但日子不同。"
            "明天给 days=1，后天 days=2；今晚（下一个该时刻）不给 days。"
            "用户说的是一次性的具体时刻（今晚、明天、这次）就务必带 once=true，"
            "别让它变成天天都做。"
            "给了 repeat_min 的重复任务和 condition 一直留着。"
            "一串有先后的动作用 create_flow。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"kind\":{\"type\":\"string\",\"enum\":[\"timer\",\"condition\"]},"
            "\"title\":{\"type\":\"string\"},"
            "\"source\":{\"type\":\"string\"},"
            "\"act\":{\"type\":\"string\",\"enum\":[\"relay\",\"backlight\",\"remind\"]},"
            "\"ch\":{\"type\":\"integer\",\"enum\":[0,1,2]},"
            "\"on\":{\"type\":\"boolean\"},"
            "\"duty\":{\"type\":\"integer\"},"
            "\"delay_min\":{\"type\":\"integer\"},"
            "\"repeat_min\":{\"type\":\"integer\"},"
            "\"daily\":{\"type\":\"string\"},"
            "\"once\":{\"type\":\"boolean\"},"
            "\"days\":{\"type\":\"integer\"},"
            "\"temp\":{\"type\":\"number\"},"
            "\"above\":{\"type\":\"boolean\"},"
            "\"hold_min\":{\"type\":\"integer\"}},"
            "\"required\":[\"kind\",\"title\",\"act\"]}",
    },
    [TOOL_CREATE_FLOW] = {
        .name = "create_flow",
        .description =
            "建一个流程任务：一串有先后的动作，做完一步接下一步。"
            "steps 是步骤数组，每步一个动作：act=relay 开关继电器 / backlight 调背光 / remind 只提醒；"
            "ch 省略就是两路继电器都动；wait 是这一步执行前先等多少秒（0~3600）。"
            "要给条件就填 temp（摄氏度）和 above（true=高于才做，false=低于才做）；"
            "不填就是无条件直接做，条件不满足就停在那一步等着。"
            "例：{\"title\":\"夜间通风\",\"steps\":["
            "{\"act\":\"relay\",\"ch\":1,\"on\":true},"
            "{\"act\":\"relay\",\"ch\":1,\"on\":false,\"wait\":300},"
            "{\"act\":\"relay\",\"ch\":2,\"on\":true,\"temp\":30,\"above\":true}]}"
            "每天几点开始用 daily（如 22:00），几分钟后开始用 delay_min，不给就马上开始。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\"},"
            "\"source\":{\"type\":\"string\"},"
            "\"delay_min\":{\"type\":\"integer\"},"
            "\"daily\":{\"type\":\"string\"},"
            "\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
            "\"act\":{\"type\":\"string\",\"enum\":[\"relay\",\"backlight\",\"remind\"]},"
            "\"ch\":{\"type\":\"integer\",\"enum\":[0,1,2]},"
            "\"on\":{\"type\":\"boolean\"},"
            "\"duty\":{\"type\":\"integer\"},"
            "\"wait\":{\"type\":\"integer\"},"
            "\"temp\":{\"type\":\"number\"},"
            "\"above\":{\"type\":\"boolean\"}},\"required\":[\"act\"]}}},"
            "\"required\":[\"title\",\"steps\"]}",
    },
    [TOOL_MODIFY_TASK] = {
        .name = "modify_task",
        .description =
            "改任务栏里已经存在的一条任务。id 是任务栏清单里的序号（第几号）。"
            "**只给要改的部分**：没给的字段保持原样 —— "
            "用户说「把第 2 条改成 8 点」就只给 daily 就行，别把整条任务重抄一遍。"
            "参数跟 create_task 一样：kind=定时/条件/流程（timer/condition/flow）、"
            "title 任务名、act=relay 开关继电器 / backlight 调背光 / remind 只提醒、"
            "ch 继电器编号（1 或 2，省略就是两路都动）、on 通断、duty 亮度 0~100、"
            "delay_min 多少分钟后、repeat_min 每隔多少分钟、daily 每天几点（如 22:00）、"
            "once 只此一次（true = 只下一次，false = 每天都做）、"
            "days 推迟几天（1 = 明天，2 = 后天；「明天几点」必须给），"
            "temp 温度阈值、above 高于才做（true）/低于才做（false）、"
            "hold_min 条件要持续几分钟、steps 流程步骤（流程任务用）。"
            "清单里没有这个号时设备会报错给你 —— 照实转述给用户，"
            "**别自己换一个存在的号去改**。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"id\":{\"type\":\"integer\"},"
            "\"kind\":{\"type\":\"string\",\"enum\":[\"timer\",\"condition\",\"flow\"]},"
            "\"title\":{\"type\":\"string\"},"
            "\"source\":{\"type\":\"string\"},"
            "\"act\":{\"type\":\"string\",\"enum\":[\"relay\",\"backlight\",\"remind\"]},"
            "\"ch\":{\"type\":\"integer\",\"enum\":[0,1,2]},"
            "\"on\":{\"type\":\"boolean\"},"
            "\"duty\":{\"type\":\"integer\"},"
            "\"delay_min\":{\"type\":\"integer\"},"
            "\"repeat_min\":{\"type\":\"integer\"},"
            "\"daily\":{\"type\":\"string\"},"
            "\"once\":{\"type\":\"boolean\"},"
            "\"days\":{\"type\":\"integer\"},"
            "\"temp\":{\"type\":\"number\"},"
            "\"above\":{\"type\":\"boolean\"},"
            "\"hold_min\":{\"type\":\"integer\"},"
            "\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
            "\"act\":{\"type\":\"string\",\"enum\":[\"relay\",\"backlight\",\"remind\"]},"
            "\"ch\":{\"type\":\"integer\",\"enum\":[0,1,2]},"
            "\"on\":{\"type\":\"boolean\"},"
            "\"duty\":{\"type\":\"integer\"},"
            "\"wait\":{\"type\":\"integer\"},"
            "\"temp\":{\"type\":\"number\"},"
            "\"above\":{\"type\":\"boolean\"}},\"required\":[\"act\"]}}},"
            "\"required\":[\"id\"]}",
    },
    [TOOL_DELETE_TASK] = {
        .name = "delete_task",
        .description =
            "删掉一条任务（整个需求，含它下面的所有分支）。"
            "id 用任务栏清单里的序号（第几号）。用户要求删除某一条时调用。"
            "清单里没有这个号时设备会报错给你 —— 照实转述给用户，"
            "**别自己换一个存在的号去删**。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"}},"
            "\"required\":[\"id\"]}",
    },
    [TOOL_CLEAR_TASKS] = {
        .name = "clear_tasks",
        .description =
            "清空整个任务栏，把所有任务全部删掉。"
            "用户说「把任务都删了」「全部清空」「任务栏清一下」时调用这个 —— "
            "不要一条条调 delete_task：一次对话最多只能发 4 个工具调用，"
            "而且删掉前面几条后后面的编号会往前挪，逐条删会删漏。",
        .parameters = "{\"type\":\"object\",\"properties\":{}}",
    },
    [TOOL_SET_TASK_PAUSED] = {
        .name = "set_task_paused",
        .description =
            "暂停或恢复任务栏里的一条任务（整条需求，含它下面的所有分支）。"
            "id 是任务栏清单里的序号（第几号）。"
            "paused=true 暂停，false 恢复。"
            "用户说「暂停第 2 条」「把第 2 条恢复」「先别执行那条」时调用。"
            "正在执行中的流程任务暂停不了（它正站在某一步中间），设备会报错 —— "
            "照实转述给用户，**别重试、也别换个号**。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"id\":{\"type\":\"integer\"},"
            "\"paused\":{\"type\":\"boolean\"}},"
            "\"required\":[\"id\",\"paused\"]}",
    },
};

const tool_def_t *tool_def(tool_id_t id)
{
    if ((int)id < 0 || id >= TOOL_COUNT) {
        return NULL;
    }
    return &s_tools[id];
}

/* ---------------------------------------------------------------- 文本清洗 */

void tool_sanitize_text(const char *in, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return;
    }
    size_t o = 0;
    for (size_t i = 0; in != NULL && in[i] != '\0' && o + 1 < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7f) {
            continue; /* 控制字符（含换行） */
        }
        if (c == '<' || c == '>') {
            continue; /* 不给它闭合标签的机会 */
        }
        out[o++] = (char)c;
    }
    out[o] = '\0';
}

/* ---------------------------------------------------------------- 参数解析 */

/**
 * @brief 解析继电器编号：0（全部）、1、2 都认。
 *
 * 越界一律拒绝，**不钳制** —— 钳到 1 等于「模型想说 3 号，结果开了 1 号」。
 *
 * @param v       参数（可以是 NULL —— 没给就是「全部」）
 * @param out     输出通道号
 * @param present 输出：参数给没给
 */
static bool parse_channel(cJSON *v, int *out, bool *present)
{
    if (present != NULL) {
        *present = false;
    }
    if (v == NULL) {
        /* 用户没说是哪一路 —— 默认两路都动 */
        *out = RELAY_CH_ALL;
        return true;
    }
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d != 0.0 && d != 1.0 && d != 2.0) {
            return false;
        }
        *out = (int)d;
        if (present != NULL) {
            *present = true;
        }
        return true;
    }
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        if (strcmp(v->valuestring, "0") == 0 || strcmp(v->valuestring, "all") == 0) {
            *out = RELAY_CH_ALL;
        } else if (strcmp(v->valuestring, "1") == 0) {
            *out = 1;
        } else if (strcmp(v->valuestring, "2") == 0) {
            *out = 2;
        } else {
            return false;
        }
        if (present != NULL) {
            *present = true;
        }
        return true;
    }
    return false;
}

/** 解析通断：true/false、"true"/"false"/"on"/"off"/1/0。 */
static bool parse_on(cJSON *v, bool *out)
{
    if (cJSON_IsBool(v)) {
        *out = cJSON_IsTrue(v);
        return true;
    }
    if (cJSON_IsNumber(v)) {
        if (v->valuedouble == 0.0) {
            *out = false;
            return true;
        }
        if (v->valuedouble == 1.0) {
            *out = true;
            return true;
        }
        return false;
    }
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        const char *s = v->valuestring;
        if (strcmp(s, "true") == 0 || strcmp(s, "on") == 0 || strcmp(s, "1") == 0) {
            *out = true;
            return true;
        }
        if (strcmp(s, "false") == 0 || strcmp(s, "off") == 0 || strcmp(s, "0") == 0) {
            *out = false;
            return true;
        }
    }
    return false;
}

/**
 * 解析背光亮度：0~100。
 *
 * 越界**钳制** —— 亮度超范围没有安全含义，钳一下比拒绝更合用。
 */
static bool parse_duty(cJSON *v, int *out)
{
    double d;
    if (cJSON_IsNumber(v)) {
        d = v->valuedouble;
    } else if (cJSON_IsString(v) && v->valuestring != NULL) {
        char *end = NULL;
        d = strtod(v->valuestring, &end);
        if (end == v->valuestring || (end != NULL && *end != '\0')) {
            return false;
        }
    } else {
        return false;
    }
    if (d != d) {
        /* NaN：比较全是 false，不特判的话会变成一个乱码整数 */
        return false;
    }
    if (d < 0.0) {
        d = 0.0;
    } else if (d > 100.0) {
        d = 100.0;
    }
    *out = (int)(d + 0.5);
    return true;
}

/* ---------------------------------------------------------------- 任务参数 */

/** 解析任务类型：timer / condition / flow。 */
static bool parse_kind(cJSON *v, uint8_t *out, char *reason, size_t len)
{
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        const char *s = v->valuestring;
        if (strcmp(s, "timer") == 0) {
            *out = TASK_TYPE_TIMER;
            return true;
        }
        if (strcmp(s, "condition") == 0) {
            *out = TASK_TYPE_COND;
            return true;
        }
        if (strcmp(s, "flow") == 0) {
            *out = TASK_TYPE_FLOW;
            return true;
        }
    }
    snprintf(reason, len, "kind 只能是 timer / condition / flow");
    return false;
}

/** 解析动作类型：relay / backlight / remind。 */
static bool parse_act_kind(cJSON *v, task_act_t *out, char *reason, size_t len)
{
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        const char *s = v->valuestring;
        if (strcmp(s, "relay") == 0) {
            *out = TASK_ACT_RELAY;
            return true;
        }
        if (strcmp(s, "backlight") == 0) {
            *out = TASK_ACT_BACKLIGHT;
            return true;
        }
        if (strcmp(s, "remind") == 0) {
            *out = TASK_ACT_REMIND;
            return true;
        }
    }
    snprintf(reason, len, "act 只能是 relay / backlight / remind");
    return false;
}

/**
 * @brief 解析一个动作（顶层的或流程里的一步）。
 *
 * 参数照样走「通道只认 0/1/2、亮度钳到 0~100」那套 —— 任务里的动作
 * 和模型当场调工具是同一套安全边界。
 *
 * 通道可以不给：用户说「打开继电器」没说是哪一路，就是两路都动。
 */
static bool parse_action(cJSON *obj, task_action_t *act, char *reason, size_t len)
{
    if (!parse_act_kind(cJSON_GetObjectItem(obj, "act"), &act->act, reason, len)) {
        return false;
    }
    switch (act->act) {
    case TASK_ACT_RELAY: {
        int channel = RELAY_CH_ALL;
        if (!parse_channel(cJSON_GetObjectItem(obj, "ch"), &channel, NULL)) {
            snprintf(reason, len, "ch 只能是 0（全部）、1 或 2");
            return false;
        }
        bool on = false;
        if (!parse_on(cJSON_GetObjectItem(obj, "on"), &on)) {
            snprintf(reason, len, "on 只能是 true 或 false");
            return false;
        }
        act->relay_ch = channel;
        act->relay_on = on;
        break;
    }
    case TASK_ACT_BACKLIGHT: {
        int duty = 0;
        if (!parse_duty(cJSON_GetObjectItem(obj, "duty"), &duty)) {
            snprintf(reason, len, "duty 应该是 0~100 的数字");
            return false;
        }
        act->duty = duty;
        break;
    }
    case TASK_ACT_REMIND:
        break;
    default:
        snprintf(reason, len, "不认识的动作");
        return false;
    }
    return true;
}

/** 解析「每天几点」：字符串 "22:00"。 */
static bool parse_daily(cJSON *v, int32_t *hour, int32_t *min, char *reason, size_t len)
{
    if (!cJSON_IsString(v) || v->valuestring == NULL) {
        snprintf(reason, len, "daily 要写成 \"22:00\" 这样的时间");
        return false;
    }
    int h = 0;
    int m = 0;
    if (sscanf(v->valuestring, "%d:%d", &h, &m) != 2) {
        snprintf(reason, len, "daily 要写成 \"22:00\" 这样的时间");
        return false;
    }
    if (h < 0 || h > 23 || m < 0 || m > 59) {
        snprintf(reason, len, "daily 的时间不合法");
        return false;
    }
    *hour = h;
    *min = m;
    return true;
}

/** 取一个整数参数（可正可负）。 */
static bool get_int(cJSON *obj, const char *key, int32_t *out);

/**
 * @brief 取一个布尔参数（模型有时写 true/false，有时写 1/0）。
 *
 * @param out 输出
 * @return true = 参数给了（out 有效）；false = 没给
 */
static bool get_bool(cJSON *obj, const char *key, bool *out)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsBool(v)) {
        *out = cJSON_IsTrue(v);
        return true;
    }
    if (cJSON_IsNumber(v)) {
        *out = (v->valuedouble != 0);
        return true;
    }
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        const char *s = v->valuestring;
        if (strcmp(s, "true") == 0 || strcmp(s, "1") == 0 || strcmp(s, "yes") == 0) {
            *out = true;
            return true;
        }
        if (strcmp(s, "false") == 0 || strcmp(s, "0") == 0 || strcmp(s, "no") == 0) {
            *out = false;
            return true;
        }
    }
    return false;
}

/**
 * @brief 解析任务名（title）和用户原话（source）。
 */
static bool parse_title_source(cJSON *args, task_req_t *req, char *reason, size_t len)
{
    cJSON *title = cJSON_GetObjectItem(args, "title");
    if (!cJSON_IsString(title) || title->valuestring == NULL || title->valuestring[0] == '\0') {
        snprintf(reason, len, "任务得有个标题");
        return false;
    }
    snprintf(req->title, sizeof(req->title), "%s", title->valuestring);

    /* 原始那句话：模型填就用它，不填就拿标题顶上 */
    cJSON *src = cJSON_GetObjectItem(args, "source");
    if (cJSON_IsString(src) && src->valuestring != NULL) {
        snprintf(req->source, sizeof(req->source), "%s", src->valuestring);
    } else {
        snprintf(req->source, sizeof(req->source), "%s", req->title);
    }
    return true;
}

/**
 * @brief 解析流程任务的 steps 数组。
 *
 * 每步 = 一个动作 + 等待（秒）+ 可选条件（温度阈值）。
 * 条件不满足不是错误 —— 流程停在那一步等着（见 task_sched.c 的 tick_flow）。
 */
static bool parse_steps(cJSON *args, task_req_t *req, char *reason, size_t len)
{
    cJSON *steps = cJSON_GetObjectItem(args, "steps");
    if (!cJSON_IsArray(steps)) {
        snprintf(reason, len, "流程任务得给 steps 数组");
        return false;
    }
    int n = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, steps) {
        if (n >= TASK_STEP_MAX) {
            break;
        }
        if (!parse_action(it, &req->steps[n].act, reason, len)) {
            return false;
        }
        int32_t wait = 0;
        get_int(it, "wait", &wait);
        req->steps[n].wait_sec = wait;

        cJSON *temp = cJSON_GetObjectItem(it, "temp");
        if (cJSON_IsNumber(temp)) {
            req->steps[n].has_cond = 1;
            req->steps[n].cond_temp = (float)temp->valuedouble;
            cJSON *above = cJSON_GetObjectItem(it, "above");
            req->steps[n].cond_above =
                (cJSON_IsBool(above) && cJSON_IsTrue(above)) ? 1 : 0;
        }
        n++;
    }
    if (n == 0) {
        snprintf(reason, len, "steps 至少要一步");
        return false;
    }
    req->step_count = (uint8_t)n;
    return true;
}

/** 取一个整数参数（可正可负）。 */
static bool get_int(cJSON *obj, const char *key, int32_t *out)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d != d) {
            return false; /* NaN */
        }
        *out = (int32_t)d;
        return true;
    }
    /* 字符串也认 —— 模型经常把 id 写成 "2"（带引号）。
       之前这里只认数字，模型一写成字符串就被判「参数不合法」，
       用户看到的就是「删不掉」。 */
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        char *end = NULL;
        /* 用 strtoll 而不是 strtol：RV32 上 long 只有 32 位，
           范围检查会变成恒假（-Werror=type-limits 直接编译失败） */
        long long ll = strtoll(v->valuestring, &end, 10);
        if (end == v->valuestring) {
            return false; /* 一个数字都没解析出来 */
        }
        if (end != NULL && *end != '\0') {
            return false; /* 后面还跟着别的东西 */
        }
        if (ll > 2147483647LL || ll < -2147483648LL) {
            return false; /* 超出 int32 范围 */
        }
        *out = (int32_t)ll;
        return true;
    }
    return false;
}

/**
 * @brief 解析「改任务」的参数：**只认模型给了的字段**。
 *
 * 没给的字段一律标成「没给」（has_ = 0），由任务模块去沿用旧任务里的值。
 * 这是「增量改」的关键 —— 模型不用把整条任务重抄一遍。
 */
static bool parse_modify(cJSON *args, task_modify_t *m, char *reason, size_t len)
{
    memset(m, 0, sizeof(*m));

    /* 要改第几号 —— 必填 */
    int32_t id = 0;
    if (!get_int(args, "id", &id) || id <= 0) {
        snprintf(reason, len, "id 要是一个正整数（任务栏里的第几号）");
        return false;
    }

    cJSON *kind = cJSON_GetObjectItem(args, "kind");
    if (kind != NULL && !cJSON_IsNull(kind)) {
        if (!parse_kind(kind, &m->type, reason, len)) {
            return false;
        }
        m->has_kind = 1;
    }

    cJSON *title = cJSON_GetObjectItem(args, "title");
    if (cJSON_IsString(title) && title->valuestring != NULL && title->valuestring[0] != '\0') {
        snprintf(m->title, sizeof(m->title), "%s", title->valuestring);
        m->has_title = 1;
    }

    cJSON *src = cJSON_GetObjectItem(args, "source");
    if (cJSON_IsString(src) && src->valuestring != NULL && src->valuestring[0] != '\0') {
        snprintf(m->source, sizeof(m->source), "%s", src->valuestring);
        m->has_source = 1;
    }

    int32_t v = 0;
    if (get_int(args, "delay_min", &v)) {
        m->delay_minutes = v;
        m->has_delay = 1;
    }
    if (get_int(args, "repeat_min", &v)) {
        m->repeat_minutes = v;
        m->has_repeat = 1;
    }
    if (get_int(args, "hold_min", &v)) {
        m->cond_hold_minutes = v;
        m->has_hold = 1;
    }
    cJSON *daily = cJSON_GetObjectItem(args, "daily");
    if (daily != NULL && !cJSON_IsNull(daily)) {
        if (!parse_daily(daily, &m->daily_hour, &m->daily_min, reason, len)) {
            return false;
        }
        m->has_daily = 1;
    }
    /* 「只此一次」：true = 只下一次，false = 改成每天都做 */
    {
        bool once = false;
        if (get_bool(args, "once", &once)) {
            m->once = once ? 1 : 0;
            m->has_once = 1;
        }
        /* 推迟几天：1 = 明天，2 = 后天 */
        int32_t days = 0;
        if (get_int(args, "days", &days)) {
            m->day_offset = days;
            m->has_days = 1;
        }
    }

    cJSON *temp = cJSON_GetObjectItem(args, "temp");
    if (cJSON_IsNumber(temp)) {
        m->cond_temp = (float)temp->valuedouble;
        m->has_temp = 1;
    }
    cJSON *above = cJSON_GetObjectItem(args, "above");
    if (cJSON_IsBool(above)) {
        m->cond_above = cJSON_IsTrue(above) ? 1 : 0;
        m->has_above = 1;
    }

    /* 动作：act 给了才算要改动作（ch/on/duty 是它的子参数） */
    cJSON *act = cJSON_GetObjectItem(args, "act");
    if (act != NULL && !cJSON_IsNull(act)) {
        if (!parse_action(args, &m->act, reason, len)) {
            return false;
        }
        m->has_act = 1;
    }

    /* 流程步骤：整组替换 */
    cJSON *steps = cJSON_GetObjectItem(args, "steps");
    if (cJSON_IsArray(steps)) {
        /* parse_steps 要一个 task_req_t 当篮子 —— 借一个临时的用 */
        task_req_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        if (!parse_steps(args, &tmp, reason, len)) {
            return false;
        }
        m->step_count = tmp.step_count;
        memcpy(m->steps, tmp.steps, sizeof(m->steps));
        m->has_steps = 1;
    }

    /* 一个字段都没给 —— 那还改什么 */
    if (!m->has_kind && !m->has_title && !m->has_source && !m->has_delay &&
        !m->has_repeat && !m->has_daily && !m->has_once && !m->has_days &&
        !m->has_temp && !m->has_above && !m->has_hold && !m->has_act &&
        !m->has_steps) {
        snprintf(reason, len, "没说改什么 —— 至少给一个要改的字段");
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- 判定 */

void tool_check(const char *name, const char *args_json, tool_check_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->id = TOOL_COUNT;

    if (name == NULL || name[0] == '\0') {
        snprintf(out->reason, sizeof(out->reason), "工具名是空的");
        return;
    }

    /* 1. 名字查白名单 —— 不在表里就拒，连参数都不看 */
    tool_id_t id = TOOL_COUNT;
    for (int i = 0; i < TOOL_COUNT; i++) {
        const tool_def_t *def = tool_def((tool_id_t)i);
        if (def != NULL && strcmp(name, def->name) == 0) {
            id = (tool_id_t)i;
            break;
        }
    }
    if (id == TOOL_COUNT) {
        snprintf(out->reason, sizeof(out->reason), "不支持的工具「%.24s」", name);
        return;
    }
    out->id = id;

    /* 2. 参数必须是一个合法的 JSON 对象 */
    cJSON *args = (args_json != NULL && args_json[0] != '\0')
                      ? cJSON_Parse(args_json)
                      : NULL;
    if (args == NULL) {
        snprintf(out->reason, sizeof(out->reason), "参数不是合法的 JSON");
        return;
    }
    if (!cJSON_IsObject(args)) {
        cJSON_Delete(args);
        snprintf(out->reason, sizeof(out->reason), "参数应该是一个对象");
        return;
    }

    /* 3. 逐个工具校参数 */
    switch (id) {
    case TOOL_SET_RELAY: {
        int channel = RELAY_CH_ALL;
        cJSON *ch = cJSON_GetObjectItem(args, "channel");
        if (ch == NULL) {
            ch = cJSON_GetObjectItem(args, "ch"); /* 模型常把 channel 写成 ch，认这个别名 */
        }
        if (ch == NULL) {
            /* 两个名字都没有 —— 得分清「真的没指定哪一路」和「参数名写错了」。
             * 只有 on 一个键 = 真的没指定（两路都动，设计如此）；
             * 多出别的键 = 模型把通道写成了别的名字（实测写成 relay / num 之类）。
             * ⚠️ 这里绝不能静默当成「两路都动」：用户说「关闭继电器二」，
             * 模型参数名写错，结果把继电器 1 也关了 —— 误动作比拒绝严重得多。 */
            int extra = cJSON_GetArraySize(args);
            if (cJSON_GetObjectItem(args, "on") != NULL) {
                extra--;
            }
            if (extra > 0) {
                snprintf(out->reason, sizeof(out->reason),
                         "通道参数名是 channel（1 或 2），没见到这个字段");
                break;
            }
        }
        if (!parse_channel(ch, &channel, NULL)) {
            snprintf(out->reason, sizeof(out->reason), "channel 只能是 0（全部）、1 或 2");
            break;
        }
        if (!parse_on(cJSON_GetObjectItem(args, "on"), &out->relay_on)) {
            snprintf(out->reason, sizeof(out->reason), "on 只能是 true 或 false");
            break;
        }
        out->relay_channel = channel;
        out->accepted = true;
        break;
    }
    case TOOL_SET_BACKLIGHT: {
        int duty = 0;
        if (!parse_duty(cJSON_GetObjectItem(args, "duty"), &duty)) {
            snprintf(out->reason, sizeof(out->reason), "duty 应该是 0~100 的数字");
            break;
        }
        out->duty = duty;
        out->accepted = true;
        break;
    }
    case TOOL_READ_STATUS:
        /* 不需要参数 */
        out->accepted = true;
        break;
    case TOOL_CREATE_TASK: {
        task_req_t *req = &out->task;
        bool ok = true;
        /* memset 把这里清成了 0，而 0 是合法的「每天 0 点」——
           不显式改成 -1，「每天几点」就会被误当成「每天 0 点」。 */
        req->daily_hour = -1;
        req->daily_min = -1;

        ok = parse_kind(cJSON_GetObjectItem(args, "kind"), &req->type, out->reason,
                        sizeof(out->reason));

        if (ok) {
            ok = parse_title_source(args, req, out->reason, sizeof(out->reason));
        }

        /* 流程任务的动作在 steps 里，其它类型在顶层 */
        if (ok) {
            cJSON *steps = cJSON_GetObjectItem(args, "steps");
            if (cJSON_IsArray(steps)) {
                ok = parse_steps(args, req, out->reason, sizeof(out->reason));
            } else {
                ok = parse_action(args, &req->act, out->reason, sizeof(out->reason));
            }
        }

        if (ok) {
            int32_t v = 0;
            if (get_int(args, "delay_min", &v)) {
                req->delay_minutes = v;
            }
            if (get_int(args, "repeat_min", &v)) {
                req->repeat_minutes = v;
            }
            if (get_int(args, "hold_min", &v)) {
                req->cond_hold_minutes = v;
            }
            cJSON *daily = cJSON_GetObjectItem(args, "daily");
            if (daily != NULL && !cJSON_IsNull(daily)) {
                ok = parse_daily(daily, &req->daily_hour, &req->daily_min, out->reason,
                                 sizeof(out->reason));
            }
            /* 「只此一次」：配了 daily 才算数（daily + once = 下一个该点做一次） */
            if (ok) {
                bool once = false;
                if (get_bool(args, "once", &once)) {
                    req->once = once ? 1 : 0;
                }
                /* 推迟几天：「明天几点」得给 days=1，不然会算成今天 */
                int32_t days = 0;
                if (get_int(args, "days", &days)) {
                    req->day_offset = days;
                }
            }
            cJSON *temp = cJSON_GetObjectItem(args, "temp");
            if (cJSON_IsNumber(temp)) {
                req->cond_temp = (float)temp->valuedouble;
            }
            cJSON *above = cJSON_GetObjectItem(args, "above");
            if (cJSON_IsBool(above)) {
                req->cond_above = cJSON_IsTrue(above) ? 1 : 0;
            }
        }

        /* 交给任务模块再判一遍：时间、步数、通道、亮度都在那边有更细的规矩 */
        if (ok) {
            char reason[72];
            if (task_check(req, reason, sizeof(reason)) != ESP_OK) {
                snprintf(out->reason, sizeof(out->reason), "%s", reason);
                ok = false;
            }
        }
        if (ok) {
            out->accepted = true;
        }
        break;
    }
    case TOOL_CREATE_FLOW: {
        task_req_t *req = &out->task;
        req->type = TASK_TYPE_FLOW;
        /* memset 把这里清成了 0，而 0 是合法的「每天 0 点」——
           不显式改成 -1，「每天几点」就会被误当成「每天 0 点」。 */
        req->daily_hour = -1;
        req->daily_min = -1;

        bool ok = parse_title_source(args, req, out->reason, sizeof(out->reason));
        if (ok) {
            ok = parse_steps(args, req, out->reason, sizeof(out->reason));
        }
        if (ok) {
            int32_t v = 0;
            if (get_int(args, "delay_min", &v)) {
                req->delay_minutes = v;
            }
            cJSON *daily = cJSON_GetObjectItem(args, "daily");
            if (daily != NULL && !cJSON_IsNull(daily)) {
                ok = parse_daily(daily, &req->daily_hour, &req->daily_min, out->reason,
                                 sizeof(out->reason));
            }
        }

        /* 交给任务模块再判一遍：步数、等待时长、条件范围都在那边有规矩 */
        if (ok) {
            char reason[72];
            if (task_check(req, reason, sizeof(reason)) != ESP_OK) {
                snprintf(out->reason, sizeof(out->reason), "%s", reason);
                ok = false;
            }
        }
        if (ok) {
            out->accepted = true;
        }
        break;
    }
    case TOOL_MODIFY_TASK: {
        int32_t id = 0;
        if (!get_int(args, "id", &id) || id <= 0) {
            snprintf(out->reason, sizeof(out->reason), "id 要是一个正整数（任务栏里的第几号）");
            break;
        }
        out->task_id = (uint32_t)id;
        /* 只认模型给了的字段 —— 没给的沿用旧任务里的值（由任务模块合并） */
        if (!parse_modify(args, &out->modify, out->reason, sizeof(out->reason))) {
            break;
        }
        out->accepted = true;
        break;
    }
    case TOOL_CLEAR_TASKS:
        /* 不需要参数 */
        out->accepted = true;
        break;
    case TOOL_DELETE_TASK: {
        int32_t id = 0;
        if (!get_int(args, "id", &id) || id <= 0) {
            snprintf(out->reason, sizeof(out->reason), "id 要是一个正整数");
            break;
        }
        out->task_id = (uint32_t)id;
        out->accepted = true;
        break;
    }
    case TOOL_SET_TASK_PAUSED: {
        int32_t id = 0;
        if (!get_int(args, "id", &id) || id <= 0) {
            snprintf(out->reason, sizeof(out->reason),
                     "id 要是一个正整数（任务栏里的第几号）");
            break;
        }
        /* paused 必须给 —— 「给不给」和「给的是不是 false」是两回事：
           没给就拒，不猜用户是想暂停还是想恢复。 */
        bool paused = false;
        if (!get_bool(args, "paused", &paused)) {
            snprintf(out->reason, sizeof(out->reason),
                     "paused 只能是 true（暂停）或 false（恢复）");
            break;
        }
        out->task_id = (uint32_t)id;
        out->task_paused = paused;
        out->accepted = true;
        break;
    }
    default:
        snprintf(out->reason, sizeof(out->reason), "不支持的工具");
        break;
    }

    cJSON_Delete(args);
}
