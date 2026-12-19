# llm

文本模型客户端：HTTPS 请求 + SSE 流式解析。**只管协议，不管问什么。**

位于决策层 —— 它不认识任何硬件，也不知道对话在聊什么。
工具的**判定与执行不在这一层**（在 [agent](../agent/README.md)）。

端点可改，所以同一个固件能对接 MiniMax / DeepSeek / GLM / Kimi / 豆包 / 千问
等 OpenAI 兼容的服务。

## 职责

- 校验服务端证书后发 HTTPS 请求到 **OpenAI 兼容接口** `POST <端点>/chat/completions`。
  固件默认端点是 MiniMax 国内站的 `https://api.minimax.cn/v1/chat/completions`。
  ⚠️ **不要用 `/v1/text/chatcompletion_v2`** —— 那是 MiniMax 的原生接口，
  **不认 OpenAI 风格的 `tools` 字段**，带工具调用时直接被服务端拒
  （错误码 2013「模型名或参数不合法」）。NVS 里存着老端点的话会自动升级。
- 组请求体（**手拼字符串**，在 `llm_body.c`）：`model` + `messages` + `stream:true` +
  `max_completion_tokens`。
  **不传 temperature**：官方文档说 M3 / M3.1-Flash 固定用 1，传了也不生效。
  ⚠️ **不要改回用 cJSON 建树再打印** —— 那样堆一碎就必然失败（见「关键约定」）。
- **带工具的对话**（`llm_chat_stream_tools`）：请求里多一个 `tools` 数组，
  模型可以请求调用工具（OpenAI 兼容的 `tool_calls` 格式）。
  这里只负责把模型的请求原样交给上层，再把执行结果组装成 assistant + tool 消息回填。
- 解析 SSE（在 `llm_sse.c`）：每行 `data: {json}`，取 `choices[0].delta.content`
  逐段回调出去，见到 `data: [DONE]` 收尾。
  **工具调用**（`choices[0].delta.tool_calls`）单独解析并累积，等流结束时
  用 `llm_tool_cb_t` 回调交出去。
- 错误翻译：MiniMax 的错误体（`{"error":{"message":"insufficient balance (1008)"}}`
  或 `{"base_resp":{"status_msg":"…"}}`）会被挑出人话，页面直接显示。
- **连接复用**（`conn_take()` / `conn_drop()` / `drain_response()`）：
  跨提问、跨轮次留着同一条 HTTPS 连接接着用，**省掉每次请求的 TLS 握手**。
- API Key 存 NVS（命名空间 `agent_llm`，键 `api_key`），**不进仓库、不进 sdkconfig**。
- **端点与模型名也能在网页上改**（存 NVS，缺省回落到 Kconfig）。
- **记着模型现在能不能用**（`llm_health_get`）：最近一次调用/测试的结果，
  网页上那个圆灯读的就是它。成功就绿，失败就红并记下原因。
  「不保存先试一下」用的是还没存进去的新配置，**不会**把已保存配置的状态带红。

## 信任锚

按**端点的主机名**选锚（`load_ca_for_endpoint`）—— 用户在网页上可以自己填端点，
只有域名对得上才换锚，认不出来的就用 MiniMax 那张（多半验不过）。

| 厂家 | 端点主机名 | 信任锚文件 | 中间 CA | 到期 |
|---|---|---|---|---|
| MiniMax | `api.minimax.cn` / `api.minimax.io` | `certs/minimax_ca.pem` | DNSPod DV TLS RSA CA 2025 | 2035-01-07 |
| DeepSeek | `api.deepseek.com` | `certs/deepseek_ca.pem` | TrustAsia DV TLS RSA CA 2025 | 2035-01-07 |
| 智谱 GLM | `open.bigmodel.cn` | `certs/wotrus_dv_ca.pem` | WoTrus RSA DV SSL CA 2 | 2035-08-19 |
| Kimi | `api.moonshot.cn` | `certs/digicert_rapidssl_ca.pem` | RapidSSL TLS RSA CA G1 | **2027-11-02** |
| 豆包（火山方舟） | `ark.*.volces.com` | `certs/digicert_rapidssl_ca.pem` | 同上（Kimi 与豆包是同一张） | 同上 |
| 千问 | `dashscope.aliyuncs.com` | `certs/globalsign_gcc_r46_ca.pem` | GlobalSign GCC R46 OV TLS CA 2025 | 2029-06-23 |

**五张锚覆盖六家厂商**（Kimi 与豆包共用一张）。**每个端点只钉一张、按需装**——
多钉一张就多一份 PSA 公钥常驻堆里（见「关键约定」）。

**中间 CA 的公钥长度决定验签的堆开销**：

| 锚 | 公钥长度 | 验签路径 |
|---|---|---|
| DNSPod（MiniMax）、TrustAsia（DeepSeek） | **4096 位** | 落回**软件**模幂 → 要一整块 ~11KB 连续堆 |
| WoTrus（GLM） | 3072 位 | C5 的 RSA 加速器刚好吃下，不用软件模幂 |
| RapidSSL（Kimi / 豆包）、GlobalSign（千问） | 2048 位 | 同上 |

所以换到 GLM / Kimi / 豆包 / 千问之后，握手对连续堆的要求**比 MiniMax / DeepSeek 松**。
但这几家的锚不占那 11KB，不等于可以多钉几张 —— **每换一次厂家就多一份常驻堆**（旧的那份释放不掉）。

### 抓取与轮换

```bash
bash components/llm/certs/fetch_certs.sh
```

从各服务端的证书链里取**第二张**（叶证书的直接签发者）存下来，脚本末尾打印各张的到期时间。

⚠️ **中间 CA 会轮换**：DNSPod / TrustAsia 这类每年换一张。只钉一张的话，
到期后全线连不上（症状是「网络好好的但连不上模型服务」），
届时的修法就是重跑一次这个脚本、重新编译烧录。

> `certs/*.pem` 命中根目录 `.gitignore` 的 `*.pem` 规则（任何形态的证书/私钥都不该进仓库），
> 但 **`minimax_ca.pem` / `deepseek_ca.pem` 这两张是已入库的**（`*.pem` 规则对已跟踪文件无效）。
> 新增的锚默认被排除，**要 `git add -f` 才能入库** —— 否则别人 clone 下来编译不过
> （CMake 找不到 EMBED_FILES）。中间 CA 是公开证书，不是私钥。

## 连接复用（省掉每次的 TLS 握手）

一次问答要发 HTTPS 请求给模型端点。每次都重新握手，实测 **1.1~1.6 秒**，
而整轮问答才 2~3 秒 —— **握手占掉一半**。所以这里留着一条常驻连接，
下一次请求直接接着用（实测握手降到 **10~35 毫秒**）。

| 项 | 值 |
|---|---|
| 复用的条件 | 端点没变 + 空闲 < 60 秒 + 上次响应体读干净了 + 服务端说了 keep-alive |
| 不复用的情况 | 换了端点、空闲超 60 秒、响应体没读干净、服务端回了 `Connection: close`、这一轮出错 |
| 复用的连接断了 | 丢掉重连，**重试一次**（只在还没开始读流时重试 —— 读流后重试会把已吐出去的字重复一遍） |
| 内存代价 | 常驻一条 TLS 会话（约 20KB 堆）。实测剩余堆 97~100KB、最大连续块 72KB，**不影响握手要的 16.7KB 连续块** |

三个必须记住的点：

1. **响应体要读干净（`drain_response()`）**。SSE 是 chunked 的，读到 `data: [DONE]`
   时结尾的 `0\r\n\r\n` 往往还在路上。不读掉它，下次复用这条连接时这几个字节
   会被当成下一个响应的头 → 表现为「模型突然回了一段乱码」。
   收尾最多等 300 毫秒（`DRAIN_TIMEOUT_MS`）：等太久还不如直接重连。
2. **不用加锁**。只有会话任务会碰这条连接 —— agent.c 里问答和连通性测试
   都跑在同一个 FreeRTOS 任务（`chat_task`）上。**以后要是把 LLM 调用
   挪到别的任务里，这条连接就得加锁。**
3. **收尾读残留时把 socket 超时改小**（300 毫秒），读完还原 ——
   正常超时是 45 秒，不改小的话服务端不结束流就卡 45 秒。

## 对外接口

```c
esp_err_t llm_init(void);              /* 只做本地准备，不联网 */
bool llm_has_key(void);
esp_err_t llm_set_key(const char *key); /* 存进 NVS */
esp_err_t llm_get_key(char *out, size_t len);
esp_err_t llm_clear_key(void);

/* 端点与模型：NVS 里存了就用存的，没存用 Kconfig 默认值。
   存的值是空的或者带控制字符（旧版本留下的脏数据）也当没存。 */
esp_err_t llm_set_endpoint(const char *url, const char *model);
esp_err_t llm_get_endpoint(char *url, size_t url_len, char *model, size_t model_len);

/* 阻塞式流式对话：收到一段回调一段，直到模型答完或出错。
   err_msg 写出人话原因（中文），成功时清空。 */
esp_err_t llm_chat_stream(const llm_message_t *messages, size_t count,
                          llm_delta_cb_t on_delta, void *ctx,
                          char *err_msg, size_t err_len);

/* 带工具的流式对话。
 *   tools   —— 工具定义（名字 + 说明 + 参数 JSON Schema）
 *   results —— 上一轮工具的执行结果，会被组装成 assistant + tool 消息追加在末尾
 *   on_tool —— 模型请求调用工具时的回调（流结束时逐个触发）
 *
 * on_tool 拿到的 llm_tool_t.args 是**模型的原始输出，不可信** —— 调用方必须
 * 自己校验（名字查白名单、参数查表转换、范围钳制），不能直接拿去驱动硬件。 */
esp_err_t llm_chat_stream_tools(const llm_message_t *messages, size_t count,
                                 const llm_tool_def_t *tools, size_t tool_count,
                                 const llm_tool_result_t *results, size_t result_count,
                                 llm_delta_cb_t on_delta, void *ctx,
                                 llm_tool_cb_t on_tool, void *tool_ctx,
                                 char *err_msg, size_t err_len);

/* 连通性测试：发一条极简请求（"只回复两个字：正常"，32 token 上限，10 秒超时）。
   key/url/model 传 NULL = 用设备里存的；传了就临时用，不落盘。 */
esp_err_t llm_test(const char *key, const char *url, const char *model,
                   char *reply, size_t reply_len, char *err_msg, size_t err_len);

/* 模型健康状态：网页上那个圆灯读的就是它。 */
void llm_health_get(bool *ok, char *reason, size_t len);
```

## 文件

| 文件 | 内容 |
|---|---|
| `llm.c` | HTTPS 传输、Key 与端点的存取、按端点挑信任锚、工具 schema 的合法性检查 |
| `llm_body.c` / `llm_body.h` | **纯逻辑**的请求体组装（手拼 JSON，零依赖，可在主机上编译做单元测试） |
| `llm_sse.c` / `llm_sse.h` | **纯逻辑**的 SSE 解析（只有 cJSON 一个依赖，可在主机上编译做单元测试） |
| `certs/*.pem` | 5 张中间 CA（见「信任锚」） |
| `certs/fetch_certs.sh` | 一把抓齐这些中间 CA |
| `test/` | 主机端单元测试 |

## 主机端单元测试

两段最容易出错、又最难在设备上查的逻辑被拆成了**纯 C**（不依赖 ESP-IDF），
在主机上用**同一份代码**验证：

```bash
components/llm/test/run_host_test.sh
```

- `llm_sse.c`：SSE 解析（行切分、字段路径、末尾整块不能重复追加）。
  设备上没有 MiniMax 余额时没法真跑一遍正向流。
- `llm_body.c`：请求体组装（手拼 JSON）。手拼最容易错在「少一个逗号」
  「引号没转义」「长度算错」，在设备上分别表现为「模型服务没回话」和
  「请求体组装失败」，极难查。

覆盖：正向流增量拼接（故意切成 7 字节小块喂，逼出行被拆开的边界）、
末尾整块不重复追加、余额不足的错误信封、两种错误体的翻译、
**没有 `data:` 前缀的裸 JSON 错误体**、`base_resp` 里 `success` 不算错、
**工具调用的三种形态**（OpenAI 真增量 / MiniMax 三段式 / 非流式整块）；
请求体的字符串转义、工具定义、工具结果回填、超上限报错、
**长度公式和实际写入必须严丝合缝**。

> 这个测试已经抓到三个真 bug：
> ① `choices` 在响应里是**数组**，用 `cJSON_GetObjectItem` 取不到 —— 正向回复会全空；
> ② 错误体**不一定**带 `data:` 前缀，只认 `data:` 开头的行会把错误丢掉；
> ③ 工具参数被拼成 `{}{}`（MiniMax 三段式 + `cJSON_Parse` 忽略尾部垃圾）。
>
> 错误路径不经过解析器的正向分支，格式怪癖又只有真机能碰到 ——
> **这就是为什么工具调用的原始分片要抓下来做测试用例**（`llm.c` 的 `on_tool_raw`）。

## 配置项

| 项 | 默认值 | 说明 |
|---|---|---|
| `CONFIG_AGENT_LLM_URL` | `https://api.minimax.cn/v1/chat/completions` | **OpenAI 兼容接口**。原生接口 `/v1/text/chatcompletion_v2` 不认 `tools` 字段，带工具调用会被拒（2013）；国际站换 `api.minimax.io` |
| `CONFIG_AGENT_LLM_MODEL` | `MiniMax-M3.1-Flash` | 官方枚举只有 `MiniMax-M3.1-Flash` 与 `MiniMax-M3`。`M2.7` / `M2.5` / `Text-01` 已下线（404 / 2069） |
| `CONFIG_AGENT_LLM_TIMEOUT_MS` | `45000` | 一次请求的最长时间。**不用超过 60000** —— MiniMax 的网关 60 秒会掐断挂住的请求 |
| `STREAM_MAX_MS`（代码常量） | `25000` | **流式读的总时限**，比上面的 socket 超时先触发。超时后强行收尾，已收到的正文当作完整答案返回 —— 表现为「模型话说到一半就停了」。它防的是模型陷入工具调用死循环 |

> **域名是 `api.minimax.cn`**，不是 `api.minimaxi.com` —— 后者是另一套站点，
> 官方文档（platform.minimax.cn）里用的都是前者。

## 依赖

`esp_http_client`、`mbedtls`、`cjson`、`nvs_flash`。**不依赖任何硬件组件。**

## 关键约定

> 改这块代码时必须知道的。这一层的问题几乎都表现为同一个症状 ——「连不上模型服务」。

### ★「连不上模型服务」怎么查

**这个症状有三个完全不同的根因**，报错码不同，别混：

| 报错 | 根因 |
|---|---|
| `mbedtls_x509_crt_parse_der() returned -141 (-0x008d)` | **堆不够**。-141 = `PSA_ERROR_STORAGE_FAILURE` —— PSA 密钥库动态扩容失败 |
| `x509_verify_cert() returned -9984 (-0x2700)` | **连续块不够**做 RSA-4096 验签。破案关键是 mbedTLS 的校验标志位 `MBEDTLS_X509_BADCERT_NOT_TRUSTED (0x08)` —— 不是「不信任」，是「验签这一步自己失败了」 |
| `mbedtls_ssl_setup returned -0x008D` | 分配失败（`BAD_INPUT_DATA` 这个码是骗人的） |

**排查手法**：

1. 串口日志里 `net: WiFi 连上后：堆 x 字节，最大连续块 y 字节` 那行的 **y** 才是关键 ——
   TLS 要的是**连续**的一大块，总量够但切碎了照样失败。
2. 再看串口里有没有 `-141`。
3. **把堆一格格压小、每压一格验签一次**，找出「多少连续块才够」，再回头看是谁把这块内存切碎的。

**已知的三个吃堆大户**：

- **PSA 密钥库**：mbedTLS 每次握手都把证书公钥导入 PSA，而它是**动态扩容、不释放**的。
  信任锚多一张就多一份常驻堆 → **每个端点只钉一张**。
- **RSA-4096 的软件模幂**：MiniMax / DeepSeek 的中间 CA 是 4096 位，
  而 C5 的 RSA 加速器上限只有 3072 位 → 落回软件模幂，要**一整块连续内存**。
  实测下限 10.5KB～11.3KB：连续块 11264 能过，10240 就报 -141。
- **TLS 收缓冲**：服务端的证书链是**一条** TLS 记录发过来的，实测 4329 字节。
  `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN` 压到 4096 就装不下，握手直接报
  **`MBEDTLS_ERR_SSL_INVALID_RECORD (-0x7200)`**。现在用 **6144**（够放又有 1.8KB 余量），16384 太吃堆。
  ⚠️ 服务器换证书后链要是变长超过 6KB，又会报 -0x7200，届时调回 8192/16384（代价是堆）。

### ★ 请求体要手拼，不能用 cJSON 建树

原来的写法是 `cJSON_CreateObject()` 建树 → `cJSON_PrintUnformatted()` 打印成串。
这写法要吃**两份**内存：树是几百个小分配（把堆切碎），打印缓冲还是
**翻倍**式增长的（256 → 512 → … → 8192 → **16384**）。

设备上总堆只有 50KB 出头、最大连续块 19KB，而请求体恰好压在 8KB 附近
（system 提示约 4KB + 工具定义 2.3KB + 历史 1.6KB）—— 对话稍长就越过 8KB，
打印缓冲要翻到 **16KB 连续块**，建树已经把堆切碎，申请不到 → cJSON 返回 NULL
→ 页面报「**请求体组装失败**」。**而且一旦越过 8KB 就永久失败**（历史不清空），
连「您好」这种小请求都发不出去。

改法：`llm_body.c` **手拼字符串** —— 先算精确长度、一次 malloc、一次成型。
峰值内存 = 请求体本身（约 9KB），不建树、不翻倍。

> **教训：设备上「能跑」不等于「有余量」，堆一碎，先炸的是看起来最无辜的那一步。**
> 这也是为什么请求体单独拆成一个纯 C 文件 + 主机端单元测试。

**请求体上限** `LLM_BODY_MAX` = 16384（`llm_body.h`）。装不下时的症状是
「请求体太大：会话太长了，清空历史或新建会话再试」。

### ★ 协议解析的几个怪癖

**`choices` 是数组，不是对象** —— 响应里是 `"choices":[{...}]`，
用 `cJSON_GetObjectItem(choices, "delta")` 取不到东西（数组没有 key）——
表现是**每一次回复都是空的**。要用 `cJSON_GetArrayItem(choices, 0)`。

**错误体不一定带 `data:` 前缀** —— 参数非法时服务端直接吐裸 JSON，
只解析 `data:` 开头的行会把错误整个丢掉 → 页面上一句话都没有、也不报错。

**HTTP 200 不代表成功** —— 余额不足、参数非法都是 200 + 信封里带 `base_resp`，
必须看 `base_resp.status_code`（0 = 正常）。`status_msg` 为 `"success"` 时不算错。

**响应不一定以换行结尾** —— 鉴权失败时服务端直接吐一段裸 JSON，**没有结尾换行**，
只按 `\n` 切行的解析器会把最后那一行丢掉 → 表现是「模型服务没有返回任何内容」。
所以读完之后必须调 `llm_sse_finish()` 把缓冲里剩下的半行处理掉。

**工具参数的分片有两种形态，两种都要认** —— MiniMax 原生端点是**三段式**
（同一个工具调用来三条），OpenAI 兼容端点发的是**真增量**。
判据：
1. 拼起来（`已攒 + 新片`）是合法 JSON → 增量，接着往后接；
2. 拼不起来 → 看**新片自己**是不是合法 JSON：合法 **且以 `{` 开头** → 新的一份完整内容，覆盖前面的；
   否则 → 没拼完的增量片段，接着往后接。

⚠️ 第 2 条的「以 `{` 开头」不能省：增量分片正好是 `1`、`true`、`"x"` 这种的时候
**也是合法 JSON**，会被误当成完整的一份，把前面攒的全覆盖掉
（真踩过：标题「1分钟后关灯」里的 `1` 正好被切成独立一片，参数只剩 `1}`）。
⚠️ 判定要用 `cJSON_ParseWithOpts(merged, NULL, 1)`（要求消费完整个串）——
普通 `cJSON_Parse` 会忽略尾部垃圾，`{}{}` 也能解析成功，判断就失效了。

**SSE 行缓冲 2048 字节**，**单行超长会被静默丢弃**（不报错、不置标志）——
表现为「模型说要建任务但没建」，看不出是缓冲不够。

### ★ 工具相关的三个尺寸

| 常量 | 值 | 说明 |
|---|---|---|
| `LLM_SSE_TOOL_ARGS_MAX` | **512 字节** | 原来只有 192 —— 建定时任务刚好够，但**流程任务的 `steps` 数组装不下**（6 步能到 400 多字节），一超就报「拒绝执行：参数太长」 |
| `LLM_BODY_MAX` | **16384 字节** | 请求体上限。参数缓冲大了，回传历史里的工具调用也大，请求体上限跟着提 |
| `s_ca_pem` | **2304 字节** | 实际最大的一张 PEM（wotrus）只有 2191 字节。**静态内存，省下的都是给堆的连续性** |

**工具 schema 是手写的 JSON，多打一个括号整个请求就废** ——
服务端只会回一句「`invalid params, "Syntax error at index 2119"`」，
从这句话根本看不出是哪张 schema 坏了。两道防线：
① `llm.c` 的 `tools_schemas_valid()` 一张一张用 cJSON 验，有一张不合法就把工具整体丢掉
（至少还能正常聊天）；② `components/agent/test/` 的主机端单元测试会逐个解析每张 schema。
**验过一次就缓存** —— 每轮请求都 `cJSON_Parse` 一遍 7 张 schema，
等于每 250ms 在堆上建 7 棵 cJSON 树再拆掉，专把堆切碎。

### ★ HTTP 层的三个细节

**请求体要自己 write 出去** —— `esp_http_client_open(client, body_len)` 只发请求头
（顺带把 `Content-Length` 填对），`fetch_headers()` 只读响应头 —— 它**不会**替我们发请求体。
顺序必须是 open → write → fetch_headers → read。
用 `esp_http_client_set_post_field()` 反而会被 `open()` 里的 `post_len = write_len` 覆盖掉。

**`esp_http_client_write` 的返回值要判** —— 少写几个字节模型那边就收不到完整 JSON，
表现为莫名其妙的 400。

**`buffer_size_tx` 只管请求头缓冲，不管请求体大小** —— 曾以为「发送缓冲要装得下
整个请求体」，**这是误解**：IDF 的 `esp_http_client_write()` 是把数据直接交给
socket 层循环写完的，**完全不看 `buffer_size_tx`**（那个值只用于生成请求头）。
所以请求体多大都不会被截断，当前给 **2048** 就够。
⚠️ **别照着「装得下整个请求体」去加大它** —— 每大 1KB 都是堆，而堆一碎，
握手就拿不到连续大块。真要限制请求体，看 `LLM_BODY_MAX`。

### ★ 端点与模型

**域名别写错** —— `api.minimax.cn`，不是 `api.minimaxi.com`。
两个域名都接受同一个 Key，但**证书链完全不同** —— 换域名必须重钉信任锚。

**换 OpenAI 兼容的服务时，端点要带完整路径** —— DeepSeek 是
`https://api.deepseek.com/v1/chat/completions`，只填 `https://api.deepseek.com` 会 404。

**模型名会悄悄过期** —— `MiniMax-M2.7-highspeed` / `M2.7` / `M2.5` / `Text-01`
都已经下线，用它们返回 404 `The model ... is no longer available. (2069)`。
换新模型时先在 PC 上 curl 一遍确认。

**MiniMax 有两种 Key，账本不一样**：
- `sk-api-…`：**按量计费**的开放平台 Key —— 余额为 0 就返回 1008，要充值。
- `sk-cp-…`：**Coding Plan 编程套餐** Key —— 走订阅，**不看余额**，
  而且在**标准端点 `POST /v1/text/chatcompletion_v2` 上就能用**（实测），
  流式格式与按量 Key 完全一样。

同一个域名、同一张证书链，**固件一行都不用改**，只换 Key 即可。

**「余额不足」是账户问题，不是配置问题** —— `402 insufficient balance (1008)`：
三个端点、三个可用模型全报这个 —— 认证是通的、模型是对的，就是**按量计费账户**没钱。

## 已知限制

- 只支持 OpenAI 兼容端点（国内站 / 国际站）。
- **支持工具调用**（`llm_chat_stream_tools`）；不支持多模态、不支持取消请求。
- 不做响应缓存：同一个问题问两次会真的问两次模型。
- **模型端的快慢管不了**：本地省掉了握手（1.5 秒），剩下的全在服务端 ——
  实测「等模型首个响应头」正常 0.7~1.5 秒，**最坏一次等了 17.8 秒**
  （服务端排队，不是本地的锅）。
