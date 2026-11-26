/**
 * @file test_sse.c
 * @brief llm_sse 的主机端单元测试。
 *
 * 为什么要它：设备上没有余额时，MiniMax 的正向流式正文没法真跑一遍，
 * 而 SSE 解析恰恰是最容易出错的一环（行切分、字段路径、末尾整块不重复）。
 * 这里用**真实的 SSE 字节流**在主机上验证同一份解析代码。
 *
 * 编译运行见同目录的 run_host_test.sh。
 */
#include <stdio.h>
#include <string.h>

#include "llm_sse.h"

static int g_failures;

#define CHECK(cond, fmt, ...)                                      \
    do {                                                           \
        if (!(cond)) {                                             \
            printf("  ✗ " fmt "\n", ##__VA_ARGS__);               \
            g_failures++;                                          \
        }                                                          \
    } while (0)

/** 累积回调收到��的所有增量正文。 */
static void on_delta(const char *text, size_t len, void *ctx)
{
    char *buf = (char *)ctx;
    size_t used = strlen(buf);
    if (used + len + 1 < 4096) {
        memcpy(buf + used, text, len);
        buf[used + len] = '\0';
    }
}

/** 把一段数据切成小块喂进去，逼出「一行被拆到两个 chunk」的边界问题。 */
static void feed_in_chunks(llm_sse_t *p, const char *data, size_t len, size_t chunk)
{
    for (size_t i = 0; i < len; i += chunk) {
        size_t n = (len - i < chunk) ? (len - i) : chunk;
        llm_sse_feed(p, data + i, n);
    }
}

/** 真实形态的流式响应（MiniMax 原生 v2，文档里的结构）。 */
static const char *STREAM_OK =
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"现在设备\",\"role\":\"assistant\"}}],"
    "\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion.chunk\"}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"温度是 21.3℃\",\"role\":\"assistant\"}}],"
    "\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion.chunk\"}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"finish_reason\":\"stop\",\"message\":{\"content\":\"现在设备温度是 21.3℃\",\"role\":\"assistant\"}}],"
    "\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion\",\"usage\":{\"total_tokens\":42},"
    "\"base_resp\":{\"status_code\":0,\"status_msg\":\"\"}}\n\n"
    "data: [DONE]\n\n";

/** 余额不足时的流（HTTP 200，但信封里带错误）。 */
static const char *STREAM_BALANCE =
    "data: {\"id\":\"x\",\"choices\":null,\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion\","
    "\"usage\":null,\"base_resp\":{\"status_code\":1008,\"status_msg\":\"insufficient balance\"}}\n\n"
    "data: [DONE]\n\n";

static void test_stream_ok(void)
{
    printf("正向流：增量正文能正确拼起来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    /* 故意用 7 字节的小块喂，逼出行被拆开的边界 */
    feed_in_chunks(&p, STREAM_OK, strlen(STREAM_OK), 7);

    CHECK(p.done, "应该识别出 data: [DONE]");
    CHECK(p.err[0] == '\0', "不该有错误，实际: %s", p.err);
    /* 末尾那块是「全文」，不能追加 —— 否则正文会变成两遍 */
    CHECK(strcmp(buf, "现在设备温度是 21.3℃") == 0,
          "拼出来的正文不对，实际: 「%s」", buf);
}

static void test_stream_balance_error(void)
{
    printf("错误流：base_resp 里的错误能被抓出来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    feed_in_chunks(&p, STREAM_BALANCE, strlen(STREAM_BALANCE), 5);

    CHECK(strcmp(p.err, "insufficient balance") == 0,
          "错误信息不对，实际: 「%s」", p.err);
    CHECK(p.done, "应该识别出 data: [DONE]");
    CHECK(buf[0] == '\0', "错误流不该有正文");
}

/** 参数非法时服务端直接吐裸 JSON（没有 "data: " 前缀）—— 实测形态。 */
static const char *BARE_JSON_ERROR =
    "{\"choices\":null,\"usage\":null,\"base_resp\":{\"status_code\":2013,"
    "\"status_msg\":\"invalid params, code: 2013, msg: invalid params, unknown model ''\"}}\n";

/** 正常块里 base_resp 是成功的形态，不能当成错误。 */
static const char *STREAM_OK_WITH_BASE_RESP =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"在的\"}}],"
    "\"base_resp\":{\"status_code\":0,\"status_msg\":\"success\"}}\n\n"
    "data: [DONE]\n\n";

static void test_bare_json_error(void)
{
    printf("裸 JSON 错误体（没有 data: 前缀）也能被抓出来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    llm_sse_feed(&p, BARE_JSON_ERROR, strlen(BARE_JSON_ERROR));

    CHECK(p.status_code == 2013, "应该抓到状态码 2013，实际: %ld", p.status_code);
    CHECK(strstr(p.err, "invalid params") != NULL,
          "错误信息不对，实际: 「%s」", p.err);
    CHECK(buf[0] == '\0', "错误体不该有正文");
}

static void test_success_base_resp_not_error(void)
{
    printf("base_resp 里的 success 不算错误\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    llm_sse_feed(&p, STREAM_OK_WITH_BASE_RESP, strlen(STREAM_OK_WITH_BASE_RESP));

    CHECK(p.err[0] == '\0', "不该有错误，实际: 「%s」", p.err);
    CHECK(p.status_code == 0, "状态码应该是 0，实际: %ld", p.status_code);
    CHECK(strcmp(buf, "在的") == 0, "正文不对，实际: 「%s」", buf);
}

static void test_error_code(void)
{
    printf("错误体里的状态码能取出来\n");
    CHECK(llm_sse_error_code("{\"base_resp\":{\"status_code\":1008,\"status_msg\":\"insufficient balance\"}}") == 1008,
          "原生形态取码不对");
    CHECK(llm_sse_error_code("{\"error\":{\"message\":\"insufficient balance (1008)\"}}") == 0,
          "OpenAI 形态没有 base_resp，应返回 0");
    CHECK(llm_sse_error_code("这不是 JSON") == 0, "非 JSON 应返回 0");
}

/** 鉴权失败时服务端的真实响应：HTTP 200 + 裸 JSON，**没有结尾换行**。 */
static const char *BARE_JSON_NO_NEWLINE =
    "{\"base_resp\":{\"status_code\":1004,"
    "\"status_msg\":\"login fail: Please carry the API secret key\"}}";

static void test_no_trailing_newline(void)
{
    printf("最后一行没有换行符也不能丢\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    llm_sse_feed(&p, BARE_JSON_NO_NEWLINE, strlen(BARE_JSON_NO_NEWLINE));
    /* 还没收尾时这一行还在缓冲里 */
    CHECK(p.err[0] == '\0', "收尾前不该有错误，实际: 「%s」", p.err);

    llm_sse_finish(&p);
    CHECK(p.status_code == 1004, "应该抓到状态码 1004，实际: %ld", p.status_code);
    CHECK(strstr(p.err, "login fail") != NULL,
          "错误信息不该丢，实际: 「%s」", p.err);
}

static void test_extract_error(void)
{
    printf("错误体翻译：两种形态都能挑出人话\n");
    char out[256];

    llm_sse_extract_error(
        "{\"type\":\"error\",\"error\":{\"type\":\"insufficient_balance_error\","
        "\"message\":\"insufficient balance (1008)\",\"http_code\":\"402\"}}",
        out, sizeof(out));
    CHECK(strcmp(out, "insufficient balance (1008)") == 0,
          "OpenAI 形态翻译不对: 「%s」", out);

    llm_sse_extract_error(
        "{\"base_resp\":{\"status_code\":1008,\"status_msg\":\"insufficient balance\"}}",
        out, sizeof(out));
    CHECK(strcmp(out, "insufficient balance") == 0,
          "原生形态翻译不对: 「%s」", out);

    llm_sse_extract_error("这不是 JSON", out, sizeof(out));
    CHECK(strcmp(out, "这不是 JSON") == 0,
          "非 JSON 应原样返回，实际: 「%s」", out);
}

int main(void)
{
    printf("== llm_sse 主机端单元测试 ==\n");
    test_stream_ok();
    test_stream_balance_error();
    test_bare_json_error();
    test_no_trailing_newline();
    test_success_base_resp_not_error();
    test_error_code();
    test_extract_error();

    if (g_failures == 0) {
        printf("全部通过\n");
        return 0;
    }
    printf("失败 %d 项\n", g_failures);
    return 1;
}
