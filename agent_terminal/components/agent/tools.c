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
 * ⚠️ 这里的中文一个字 3 字节，别写太长：工具定义是要塞进请求体的，
 * 请求体越大会话越慢（而且要占堆）。
 */
static const tool_def_t s_tools[TOOL_COUNT] = {
    [TOOL_SET_RELAY] = {
        .name = "set_relay",
        .description =
            "把某一路继电器通电或断电。channel 是编号（1 或 2），"
            "on 是 true 表示通电、false 表示断电。用户要求就立即调用。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"channel\":{\"type\":\"integer\",\"enum\":[1,2]},"
            "\"on\":{\"type\":\"boolean\"}},"
            "\"required\":[\"channel\",\"on\"]}",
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
 * 解析继电器编号：只认 1 和 2。
 *
 * 越界一律拒绝，**不钳制** —— 钳到 1 等于「模型想说 3 号，结果开了 1 号」。
 */
static bool parse_channel(cJSON *v, int *out)
{
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d != 1.0 && d != 2.0) {
            return false;
        }
        *out = (int)d;
        return true;
    }
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        if (strcmp(v->valuestring, "1") == 0) {
            *out = 1;
            return true;
        }
        if (strcmp(v->valuestring, "2") == 0) {
            *out = 2;
            return true;
        }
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
        int channel = 0;
        if (!parse_channel(cJSON_GetObjectItem(args, "channel"), &channel)) {
            snprintf(out->reason, sizeof(out->reason), "channel 只能是 1 或 2");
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
    default:
        snprintf(out->reason, sizeof(out->reason), "不支持的工具");
        break;
    }

    cJSON_Delete(args);
}
