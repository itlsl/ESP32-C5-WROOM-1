# llm

文本模型客户端：HTTPS 请求 + SSE 流式解析。**只管协议，不管问什么。**
（端点可改，所以同一个固件能对接 MiniMax / DeepSeek / GLM / Kimi / 豆包 / 千问
等 OpenAI 兼容的服务。）

## 职责

- 校验服务端证书后发 HTTPS 请求到 **OpenAI 兼容接口**
  `POST <端点>/chat/completions`。
  固件默认端点是 MiniMax 国内站的 `https://api.minimax.cn/v1/chat/completions`。
  **不要用 `/v1/text/chatcompletion_v2`** —— 那是 MiniMax 的原生接口，
  **不认 OpenAI 风格的 `tools` 字段**，带工具调用时直接被服务端拒
  （错误码 2013「模型名或参数不合法」）。NVS 里存着老端点的话会自动升级。
  信任锚是**钉死**的中间 CA（叶证书的直接签发者），
  不用 IDF 证书包 —— 原因见下面的踩坑记录。
  **每个端点一张 CA**，按端点选、只装一张 —— 多钉一张就多一份 PSA 公钥常驻堆里。
  支持的厂家与对应锚见下面的「信任锚」表。
- 组请求体（**手拼字符串**，在 `llm_body.c`）：`model` + `messages` + `stream:true` +
  `max_completion_tokens`。
  **不传 temperature**：官方文档说 M3 / M3.1-Flash 固定用 1，传了也不生效。
  ⚠️ **不要改回用 cJSON 建树再打印** —— 那样堆一碎就必然失败，见下面的踩坑记录。
- **带工具的对话**（`llm_chat_stream_tools`）：请求里多一个 `tools` 数组，
  模型可以请求调用工具（OpenAI 兼容的 `tool_calls` 格式）。
  工具的**判定与执行不在这一层** —— 这里只负责把模型的请求原样交给上层，
  再把执行结果组装成 assistant + tool 消息回填。
- 解析 SSE（在 `llm_sse.c`）：每行 `data: {json}`，取 `choices[0].delta.content`
  逐段回调出去，见到 `data: [DONE]` 收尾。
  **工具调用**（`choices[0].delta.tool_calls`）单独解析并累积，等流结束时
  用 `llm_tool_cb_t` 回调交出去。
- 错误翻译：MiniMax 的错误体（`{"error":{"message":"insufficient balance (1008)"}}`
  或 `{"base_resp":{"status_msg":"…"}}`）会被挑出人话，页面直接显示。
- **连接复用**（`conn_take()` / `conn_drop()` / `drain_response()`）：
  跨提问、跨轮次留着同一条 HTTPS 连接接着用，**省掉每次请求的 TLS 握手**
  （实测握手 1.1~1.6 秒，复用后 10~35 毫秒）。详见下面的「连接复用」一节。
- API Key 存 NVS（命名空间 `agent_llm`，键 `api_key`），**不进仓库、不进 sdkconfig**。
- **端点与模型名也能在网页上改**（存 NVS，缺省回落到 Kconfig）——
  换账号体系（国内站 / 国际站）或换模型不用重新烧固件。
- **记着模型现在能不能用**（`llm_health_get`）：最近一次调用/测试的结果，
  网页上那个圆灯读的就是它。成功就绿，失败就红并记下原因。
  「不保存先试一下」用的是还没存进去的新配置，**不会**把已保存配置的状态带红。

## 信任锚

按**端点的主机名**选锚（`load_ca_for_endpoint`）—— 用户在网页上可以自己填端点，
只有域名对得上才换锚，认不出来的就用 MiniMax 那张（多半验不过）。

| 厂家 | 端点主机名 | 信任锚文件 | 中间 CA |
|---|---|---|---|
| MiniMax | `api.minimax.cn` / `api.minimax.io` | `certs/minimax_ca.pem` | DNSPod DV TLS RSA CA 2025 |
| DeepSeek | `api.deepseek.com` | `certs/deepseek_ca.pem` | TrustAsia DV TLS RSA CA 2025 |
| 智谱 GLM | `open.bigmodel.cn` | `certs/wotrus_dv_ca.pem` | WoTrus RSA DV SSL CA 2 |
| Kimi | `api.moonshot.cn` | `certs/digicert_rapidssl_ca.pem` | RapidSSL TLS RSA CA G1 |
| 豆包（火山方舟） | `ark.*.volces.com` | `certs/digicert_rapidssl_ca.pem` | 同上（Kimi 与豆包是同一张） |
| 千问 | `dashscope.aliyuncs.com` | `certs/globalsign_gcc_r46_ca.pem` | GlobalSign GCC R46 OV TLS CA 2025 |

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

## 文件

| 文件 | 内容 |
|---|---|
| `llm.c` | HTTPS 传输、Key 与端点的存取、按端点挑信任锚、工具 schema 的合法性检查 |
| `llm_body.c` / `llm_body.h` | **纯逻辑**的请求体组装（手拼 JSON，零依赖，可在主机上编译做单元测试） |
| `llm_sse.c` / `llm_sse.h` | **纯逻辑**的 SSE 解析（只有 cJSON 一个依赖，可在主机上编译做单元测试）。行缓冲 `LLM_SSE_LINE_MAX` = **2048 字节**，**单行超长会被静默丢弃**（不报错、不置标志）—— 表现为「模型说要建任务但没建」，看不出是缓冲不够 |
| `certs/minimax_ca.pem` | MiniMax 的信任锚：`DNSPod DV TLS RSA CA 2025`（叶证书的直接签发者，2035-01-07 到期） |
| `certs/deepseek_ca.pem` | DeepSeek 的信任锚：`TrustAsia DV TLS RSA CA 2025`（同上） |
| `certs/wotrus_dv_ca.pem` | 智谱 GLM 的信任锚：`WoTrus RSA DV SSL CA 2`（2035-08-19 到期） |
| `certs/digicert_rapidssl_ca.pem` | Kimi 与豆包的信任锚：`RapidSSL TLS RSA CA G1`（2027-11-02 到期） |
| `certs/globalsign_gcc_r46_ca.pem` | 千问的信任锚：`GlobalSign GCC R46 OV TLS CA 2025`（2029-06-23 到期） |
| `certs/fetch_certs.sh` | 一把抓齐上面这些中间 CA（见下） |
| `test/` | 主机端单元测试（见下） |

> `certs/*.pem` 命中根目录 `.gitignore` 的 `*.pem` 规则（任何形态的证书/私钥都不该进仓库），
> 但 **`minimax_ca.pem` / `deepseek_ca.pem` 这两张是已入库的**（`*.pem` 规则对已跟踪文件无效）。
> 新增的锚默认被排除，**要 `git add -f` 才能入库** —— 否则别人 clone 下来编译不过
> （CMake 找不到 EMBED_FILES）。中间 CA 是公开证书，不是私钥。
>
> 抓法：`bash components/llm/certs/fetch_certs.sh` —— 从各服务端的证书链里取
> **第二张**（叶证书的直接签发者）存下来，脚本末尾会打印各张的到期时间。
>
> ⚠️ **中间 CA 会轮换**：DNSPod / TrustAsia 这类每年换一张。只钉一张的话，
> 到期后全线连不上（症状是「网络好好的但连不上模型服务」），
> 届时的修法就是重跑一次这个脚本、重新编译烧录。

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

/* 带工具的流式对话：请求里带上 tools 的 schema，模型可以请求调用工具。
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
   key/url/model 传 NULL = 用设备里存的；传了就临时用，不落盘。
   成功时 reply 写模型的回复，失败时 err_msg 写人话原因。 */
esp_err_t llm_test(const char *key, const char *url, const char *model,
                   char *reply, size_t reply_len, char *err_msg, size_t err_len);

/* 模型健康状态：网页上那个圆灯读的就是它。
   ok=true = 配置齐全且最近一次调用/测试没出错；
   ok=false = 确定用不了（没配 Key，或最近一次失败），reason 是人话原因。
   只存在内存里，重启后按「配没配 Key」重新判定。 */
void llm_health_get(bool *ok, char *reason, size_t len);
```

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

SSE 解析覆盖：正向流增量拼接（故意切成 7 字节小块喂，逼出行被拆开的边界）、
末尾整块不重复追加、余额不足的错误信封、两种错误体的翻译、
**没有 `data:` 前缀的裸 JSON 错误体**、`base_resp` 里 `success` 不算错、
**工具调用的三种形态**（OpenAI 真增量 / MiniMax 三段式 / 非流式整块）。

请求体组装覆盖：基本结构、字符串转义（引号/反斜杠/换行/控制字符/中文）、
工具定义、工具结果回填（assistant + tool 一对）、超上限报错、
**长度公式和实际写入必须严丝合缝**（报的 length 必须等于 strlen）。

> 这个测试已经抓到三个真 bug：
> ① `choices` 在响应里是**数组**，用 `cJSON_GetObjectItem` 取数组里的 key 取不到 —— 正向回复会全空。
> ② 错误体**不一定**带 `data:` 前缀（参数非法时服务端直接吐裸 JSON），
>    只认 `data:` 开头的行会把错误丢掉，页面只显示一个空气泡。
> ③ 工具参数被拼成 `{}{}`（MiniMax 三段式 + `cJSON_Parse` 忽略尾部垃圾）。
> 错误路径不经过解析器的正向分支，格式怪癖又只有真机能碰到 ——
> **这就是为什么工具调用的原始分片要抓下来做测试用例**（`llm.c` 的 `on_tool_raw`）。

## 配置项（Kconfig.projbuild）

| 项 | 默认值 | 说明 |
|---|---|---|
| `CONFIG_AGENT_LLM_URL` | `https://api.minimax.cn/v1/chat/completions` | **OpenAI 兼容接口**。原生接口 `/v1/text/chatcompletion_v2` 不认 `tools` 字段，带工具调用会被拒（2013）；国际站换 `api.minimax.io` |
| `CONFIG_AGENT_LLM_MODEL` | `MiniMax-M3.1-Flash` | 官方枚举只有 `MiniMax-M3.1-Flash` 与 `MiniMax-M3`。`M2.7` / `M2.5` / `Text-01` 已下线（404 / 2069） |
| `CONFIG_AGENT_LLM_TIMEOUT_MS` | `45000` | 一次请求的最长时间。**不用超过 60000** —— MiniMax 的网关 60 秒会掐断挂住的请求，等更久也没结果 |
| `STREAM_MAX_MS`（代码常量） | `25000` | **流式读的总时限**，比上面的 socket 超时先触发。超时后强行收尾，已收到的正文当作完整答案返回 —— 表现为「模型话说到一半就停了」。它防的是模型陷入工具调用死循环 |

> **域名是 `api.minimax.cn`**，不是 `api.minimaxi.com` —— 后者是另一套站点，
> 官方文档（platform.minimax.cn）里用的都是前者。

## 依赖

`esp_http_client`、`mbedtls`、`cjson`、`nvs_flash`。**不依赖任何硬件组件。**

## 踩过的坑

- **★ 每次请求都重新 TLS 握手，回答慢一半（2026-12-03 实测）。**
  实测「打开继电器1」整轮 3.0~3.6 秒，其中 **1.1~1.6 秒是握手**
  （`llm: 连接+TLS握手` 那一行打点），模型那边只占 0.9~1.3 秒。
  改法：留着连接下次接着用（见上面「连接复用」）。改完实测同一条指令
  **2.3~2.5 秒**，握手降到 10~35 毫秒。
  ⚠️ 复用的前提是**响应体读干净** —— chunked 的结尾不读掉，
  下次复用时会被当成下一个响应的头，表现为「模型回了一段乱码」。
  ⚠️ 还有一种坑：服务端空闲 60 秒会关连接，这时第一次 `open()` 会失败 ——
  代码里做了「丢掉重连重试一次」，只重试一次是因为读流后重试会重复吐字。

- **★ 请求体不要用 cJSON 建树再打印（2026-12-03 实测踩死过一次）。**
  原来的写法是 `cJSON_CreateObject()` 建树 → `cJSON_PrintUnformatted()` 打印成串。
  这写法要吃**两份**内存：树是几百个小分配（把堆切碎），打印缓冲还是
  **翻倍**式增长的（256 → 512 → … → 8192 → **16384**）。
  设备上总堆只有 50KB 出头、最大连续块 19KB，而请求体恰好压在 8KB 附近
  （system 提示约 4KB + 工具定义 2.3KB + 历史 1.6KB）——
  对话稍长就越过 8KB，打印缓冲要翻到 **16KB 连续块**，建树已经把堆切碎，
  申请不到 → cJSON 返回 NULL → 页面报「**请求体组装失败**」。
  **而且一旦越过 8KB 就永久失败**（历史不清空，请求体一直那么大），
  连「您好」这种小请求都发不出去，每次都在 10ms 内挂掉、一次网络都没发。
  改法：`llm_body.c` **手拼字符串** —— 先算精确长度、一次 malloc、一次成型。
  峰值内存 = 请求体本身（约 9KB），不建树、不翻倍。
  改完实测：最大连续块从 19KB 涨到 23.5KB，8346 / 8553 字节的请求都正常。
  **教训：设备上「能跑」不等于「有余量」，堆一碎，先炸的是看起来最无辜的那一步。**
  这也是为什么请求体单独拆成一个纯 C 文件 + 主机端单元测试 ——
  这种「差一点就挂」的边界，只有能被单独验的代码才改得放心。

- **★ 工具 schema 的合法性校验要缓存，别每轮请求都重验（2026-12-03）。**
  请求体是手拼的，但 schema 仍然是手写的 JSON，坏一张整个请求就被服务端拒
  （错误信息只说「index N 处语法错」，看不出是哪张）。所以要验 ——
  但**每轮请求都 `cJSON_Parse` 一遍 7 张 schema，等于每 250ms 在堆上建 7 棵
  cJSON 树再拆掉**：树是小分配，专把堆切碎。工具定义是编译期常量，
  验过一次就缓存（`tools_schemas_valid()` 里按数组地址+条数记住上次验过的）。
- **★ 信任锚缓冲别按注释里的旧数字开。** 现在是 `s_ca_pem[2304]`
  —— 实际最大的一张 PEM（wotrus）只有 **2191 字节**（老注释写的 2527 是错的）。
  这块是静态内存，省下的都是给堆的连续性。

- **请求体要自己 write 出去。** `esp_http_client_open(client, body_len)` 只发请求头
  （顺带把 `Content-Length` 填对），`fetch_headers()` 只读响应头 —— 它**不会**替我们
  发请求体。顺序必须是 open → write → fetch_headers → read。
  用 `esp_http_client_set_post_field()` 反而会被 `open()` 里的 `post_len = write_len` 覆盖掉。
- **`esp_http_client_write` 的返回值要判。** 少写几个字节模型那边就收不到完整 JSON，
  表现为莫名其妙的 400。
- **include 路径是 `cJSON.h`，不是 `cjson/cJSON.h`。** `espressif/cjson` 组件的
  `INCLUDE_DIRS` 是 `cJSON` 这一层。
- **IDF v6.1 没有内建 json 组件**，要用 `espressif/cjson`（托管组件，已写进
  `main/idf_component.yml`）。
- **证书包（esp_crt_bundle）在 MiniMax 这条链上验不过。**
  api.minimax.cn 的服务端链是**交叉签名**的：链上的 `DigiCert Global Root G2` 那张是被
  `DigiCert Global Root CA` 交叉签的，而 IDF 证书包里那份 G2 是自签副本 ——
  公钥相同、签名者不同。IDF 的证书包走 PSA 验签，对不上，握手直接失败：
  `Certificate matched but signature verification failed` /
  `PSA signature verification failed`。
  改法：把**叶证书的直接签发者**（`DNSPod DV TLS RSA CA 2025`，有效期到 2035-01-07）
  钉成信任锚（`certs/minimax_ca.pem` + `config.cert_pem`），只验 leaf 的
  sha256WithRSA 签名，绕开交叉签名那一级。
  **只钉这一张就够**：mbedTLS 验到信任锚就收尾，不会再往根上追 ——
  链上那张交叉签名的 G2 根本用不上，钉它只是白占一份 PSA 公钥和静态内存。
  代价：MiniMax 换这张中间 CA 就得更新本文件（换域名 = 换一条链 = 重钉）。
- **域名别写错：`api.minimax.cn`，不是 `api.minimaxi.com`。**
  官方文档（platform.minimax.cn/docs/api-reference/text-post）用的都是前者。
  两个域名都接受同一个 Key，但证书链完全不同 —— 换域名必须重钉信任锚。
- **★ 五张信任锚覆盖六家厂商，密钥长度不一样，验签的堆开销差很多（2026-12 加厂家时实测）。**
  （Kimi 与豆包共用同一张 RapidSSL 锚，所以是六家厂商、五张锚。）
  中间 CA 的公钥越短，验签越省堆：

  | 锚 | 公钥长度 | 验签路径 |
  |---|---|---|
  | DNSPod（MiniMax）、TrustAsia（DeepSeek） | **4096 位** | 落回**软件**模幂 → 要一整块 ~11KB 连续堆（见下面那条） |
  | WoTrus（GLM） | 3072 位 | C5 的 RSA 加速器刚好吃下，不用软件模幂 |
  | RapidSSL（Kimi / 豆包）、GlobalSign（千问） | 2048 位 | 同上 |

  所以换到 GLM / Kimi / 豆包 / 千问 之后，握手对连续堆的要求**比 MiniMax / DeepSeek 松**。
  但反过来说：这几家的锚不占那 11KB，不等于可以多钉几张 —— PSA 公钥是**常驻**的，
  **每换一次厂家就多一份常驻堆**（旧的那份释放不掉），换得多了照样把堆吃紧。
  症状和下面那条一样：「网络好好的但连不上模型服务」。
- **`choices` 是数组，不是对象。** 响应里是 `"choices":[{...}]`，
  用 `cJSON_GetObjectItem(choices, "delta")` 取不到东西（数组没有 key）——
  表现是**每一次回复都是空的**，而且错误路径完全不经过这里，只在真机上测不出来。
  要用 `cJSON_GetArrayItem(choices, 0)`。主机端单元测试就是为了钉死这个。
- **`cert_pem` 要自己补 NUL 结尾。** `esp_http_client` 用 `strlen()` 取长度，
  而 `EMBED_FILES` 嵌进来的数据不带结尾 NUL —— 直接传指针会解析失败。
- **★ 堆不够 → TLS 握手报「连不上模型服务」（2026-11-27 查了一整天）。**
  mbedTLS 把证书里的公钥导入 **PSA 密钥库**，而这个密钥库是
  `MBEDTLS_PSA_KEY_STORE_DYNAMIC` —— **随堆动态扩容，堆不够就报错**。
  症状：页面显示「连不上模型服务（检查设备能不能上外网）」，但其实网络没问题；
  串口日志里是
  `mbedtls_x509_crt_parse_der() returned -141 (-0x008d)`
  （-141 = `PSA_ERROR_STORAGE_FAILURE`），握手直接死在**解析服务端证书链**那一步。
  **触发条件是堆被吃光**：这台板子上音频诊断任务常驻吃掉 40KB
  （1 秒录音缓冲 32KB + 两个任务栈 8KB），堆只剩 ~34KB 时，
  每次握手要导入的公钥（服务端链 3 张 + 信任锚 N 张 + ECDHE）就放不下了。
  停掉那两个诊断任务后堆回到 ~80KB，问题消失（12 次连续问答全通过）。
  排查手法：`ESP_LOGI` 打 `esp_get_free_heap_size()`，
  再看串口里有没有 `-141`；**信任锚多一张就多一份 PSA 公钥，越紧张越容易翻车**。
- **★ 「连不上模型服务」的另一个根因：服务端中间 CA 是 RSA-4096，验签要一整块 ~11KB 连续堆
  （2026-11-28 查出来的，和上一条症状完全一样但根因不同）。**
  症状：页面显示「连不上模型服务（检查设备能不能上外网）」，串口里是
  `x509_verify_cert() returned -9984 (-0x2700)`（证书验不过）——
  **但网络和证书本身都没问题**，同样的链在主机上离线验是通过的。
  破案的关键是 mbedTLS 的校验标志位：`MBEDTLS_X509_BADCERT_NOT_TRUSTED (0x08)`
  —— 不是「不信任」，是「验签这一步自己失败了」。
  往下挖：MiniMax 的中间 CA `DNSPod DV TLS RSA CA 2025` 是 **RSA-4096**，
  而 ESP32-C5 的 RSA 加速器上限只有 3072 位 → 4096 位只能落回**软件**模幂，
  这一步要申请**一整块连续内存**。实测下限在 10.5KB～11.3KB 之间：
  连续块 11264 能过，10240 就报 `-141`（PSA 内存不足）。
  而握手时 TLS 收缓冲（6144）+ 发缓冲（2048）先把连续块切掉一大块，
  剩下的不够验签 → 握手失败 → 证书「验不过」。
  **修法是拿静态内存换堆的连续空间**：
  请求体缓冲 16KB 静态 → 改成堆上按需分配（省 16KB）、
  屏幕分带缓冲 20 行 → 10 行（省 7.2KB）、信任锚缓冲 8KB → 2KB、
  对话历史单条 768B → 512B。改完请求时刻的「最大连续块」从 11KB 涨到 25KB+，
  问答恢复正常（多轮连续通过，工具调用也正常）。
  **排查手法**：把堆一格格压小、每压一格验签一次，找出「多少连续块才够」，
  再回头看是谁把这块内存切碎的。
- **PEM 里可以放多张信任锚**（mbedTLS 的 `mbedtls_x509_crt_parse` 支持），
  但注意长度要带结尾的 NUL —— mbedTLS 判断「这是 PEM」的条件是
  **缓冲区最后一个字节是 `'\0'`**（`x509_crt.c` 里 `buf[buflen-1] == '\0'`），
  `esp_transport` 传过来的是 `strlen+1`，自己调用时要自己补。
  忘了补就会被当成 DER 解析，报 `MBEDTLS_ERR_X509_INVALID_FORMAT (-0x2180)`。
- **换 OpenAI 兼容的服务时，端点要带完整路径**：DeepSeek 是
  `https://api.deepseek.com/v1/chat/completions`，只填 `https://api.deepseek.com`
  会 404（`Not Found`）。
- **★ TLS 收缓冲不能太小。** 服务端的证书链是**一条** TLS 记录发过来的 ——
  实测那条 Certificate 消息是 **4329 字节**（叶证书 + 中间 CA + 交叉签名的根）。
  `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN` 压到 4096 就装不下，握手直接报
  **`MBEDTLS_ERR_SSL_INVALID_RECORD (-0x7200)`**（IDF 的 mbedtls Kconfig 里
  明确写着「调小就会出现这个错误」）。现在用 **6144**（够放 4329 字节的链，
  又有 1.8KB 余量），16384 太吃堆。
  ⚠️ 余量有限：服务器换证书后链要是变长超过 6KB，又会报 -0x7200，
  届时的修法是把这个值调回 8192/16384（代价是堆）。
- **★ 堆要留给 TLS。** `mbedtls_ssl_setup()` 要**一整块连续内存**
  （收缓冲 6144 + 发缓冲 2048 + 握手结构 ≈ 9KB）+ PSA 密钥库里的公钥。
  堆被切碎时这个 calloc 会失败，表现为 `mbedtls_ssl_setup returned -0x008D`
  （BAD_INPUT_DATA，其实是分配失败，别被错误码骗了）。
  **加新功能前先看堆余量**：串口日志里 `net: WiFi 连上后：堆 x 字节，最大连续块 y 字节`
  那行的 **y** 才是关键 —— TLS 要的是连续的一大块，总量够但切碎了照样失败。
- **★ 请求体别占着堆进握手。** 握手发生在发 body 之前，body 留在堆上会把
  「最大连续块」切碎。现在 body 拼好就挪进静态缓冲（`s_body_buf`），
  堆上不留副本。
- **★ 工具参数缓冲别太小。** `LLM_SSE_TOOL_ARGS_MAX` 原来只有 **192 字节** ——
  建个定时任务刚好够，但**流程任务的 `steps` 数组装不下**（6 步能到 400 多字节），
  一超就被截断 → `overflow` → 报「拒绝执行：参数太长」。
  现在 **512 字节**。症状很有迷惑性：模型明明调用对了工具，却说参数有问题。
- **★ 请求体缓冲跟着一起加大。** 参数缓冲大了，回传历史里的工具调用也大，
  请求体上限（`LLM_BODY_MAX`，在 `llm_body.h`）从 8192 提到 **16384**。
  装不下时的症状是「请求体太大：会话太长了，清空历史或新建会话再试」。
- **模型名会悄悄过期。** `MiniMax-M2.7-highspeed` / `M2.7` / `M2.5` / `Text-01`
  都已经下线，用它们返回 404 `The model ... is no longer available. (2069)`。
  换新模型时先在 PC 上 curl 一遍确认。
- **「余额不足」是账户问题，不是配置问题 —— 但不一定非得充值。** `402 insufficient balance (1008)`：
  三个端点（OpenAI 兼容 / 原生 v2 / Anthropic 兼容）、三个可用模型全报这个 ——
  认证是通的、模型是对的，就是**按量计费账户**没钱。
  2026-11-26 复测：两把 `sk-api-` Key、五个在售模型（`M3.1-Flash` / `M3` / `M1`）全是 1008，
  `M2.1` / `M2.5` / `M2.7` / `Text-01` / `abab6.5s-chat` 早已下线（2069）。
  **解法是换 Key 类型，不是充值**（见下面那条）。
- **MiniMax 有两种 Key，账本不一样。**
  - `sk-api-…`：**按量计费**的开放平台 Key —— 余额为 0 就返回 1008，要充值。
  - `sk-cp-…`：**Coding Plan 编程套餐** Key —— 走订阅，**不看余额**，
    而且在**标准端点 `POST /v1/text/chatcompletion_v2` 上就能用**（实测），
    流式格式与按量 Key 完全一样（`data: {"choices":[{"delta":{"content":…}}]}`）。
  同一个域名 `api.minimax.cn`，同一张证书链，**固件一行都不用改**，只换 Key 即可。
  套餐 Key 也能打 Anthropic 兼容端点 `https://api.minimax.cn/anthropic/v1/messages`（Claude Code 用的就是它）。
- **错误体不一定带 `data:` 前缀。** 参数非法时服务端直接吐裸 JSON
  （`{"choices":null,...,"base_resp":{"status_code":2013,...}}`），
  只解析 `data:` 开头的行会把错误整个丢掉 —— 表现为**页面上一句话都没有、也不报错**。
  现在裸 JSON 也照样解析，并把 `status_code` 一起抓出来翻成人话。
- **HTTP 200 不代表成功。** 余额不足、参数非法都是 200 + 信封里带 `base_resp`，
  必须看 `base_resp.status_code`（0 = 正常）。`status_msg` 为 `"success"` 时不算错。
- **响应不一定以换行结尾。** 鉴权失败时服务端直接吐一段裸 JSON（`status_code:1004`），
  **没有结尾换行** —— 只按 `\n` 切行的解析器会把最后那一行丢掉，
  表现是「模型服务没有返回任何内容」而不是真正的错误原因。
  所以读完之后必须调 `llm_sse_finish()` 把缓冲里剩下的半行处理掉。
- **`||` 短路会吃掉参数。** 「读表单里的 endpoint 和 model」写成
  `if (form_get(a) || form_get(b))` 时，只要 a 存在，b 就**根本没被解析**，
  传下去的是未初始化的栈内存 —— 本项目就因此把模型名存成了 NVS 里的
  一个 0x04 控制字符，页面上表现为「模型名是空的」（终端里那个字符根本看不见，
  用 `xxd` 看 JSON 才看得见：`"model":"\x04"`）。
  两个字段必须各自独立解析；读到的配置值还要校验是不是可打印 ASCII，
  不像样就当没存、回落到默认值。
- **★ 工具参数的分片有两种形态，两种都要认。**
  MiniMax 原生端点是**三段式**（同一个工具调用来三条）：
  ```
  [{"id":"call_x","type":"function","function":{"name":"set_relay","arguments":""},"index":0}]
  [{"function":{"arguments":"{\"channel\":1,\"on\":true}"},"index":0}]
  [{"id":"call_x","type":"function","function":{"name":"set_relay","arguments":"{\"channel\":1,\"on\":true}"},"index":0}]
  ```
  而 **OpenAI 兼容端点发的是真增量**（`arguments` 一片一片往长，每片单独看
  都不是完整 JSON）。判据：
  1. 拼起来（`已攒 + 新片`）是合法 JSON → 增量，接着往后接；
  2. 拼不起来 → 看**新片自己**是不是合法 JSON：
     - 合法 **且以 `{` 开头** → 它是新的一份完整内容，覆盖掉前面的；
     - 否则 → 它是没拼完的增量片段，接着往后接。
  ⚠️ 第 2 条的「以 `{` 开头」不能省：增量分片正好是 `1`、`true`、`"x"` 这种的时候
  **也是合法 JSON**，会被误当成完整的一份，把前面攒的全覆盖掉
  （真踩过：标题「1分钟后关灯」里的 `1` 正好被切成独立一片，参数只剩 `1}`）。
  ⚠️ 判定要用 `cJSON_ParseWithOpts(merged, NULL, 1)`（要求消费完整个串）——
  普通 `cJSON_Parse` 会忽略尾部垃圾，`{}{}` 也能解析成功，判断就失效了。
- **★ `buffer_size_tx` 只管请求头缓冲，不管请求体大小。** 曾以为「发送缓冲要装得下
  整个请求体」—— **这是误解**：IDF 的 `esp_http_client_write()` 是把数据直接交给
  socket 层循环写完的，**完全不看 `buffer_size_tx`**（那个值只用于生成请求头）。
  所以请求体多大都不会被截断，当前给 **2048** 就够。
  ⚠️ **别照着「装得下整个请求体」去加大它** —— 每大 1KB 都是堆，
  而堆一碎，握手就拿不到连续大块（见下面那条）。真要限制请求体，看 `LLM_BODY_MAX`。
- **★ 服务端偶尔把请求挂住，60 秒后被网关掐断。** 客户端只能等到超时，
  所以超时给 45 秒（不用超过 60000，等更久也没结果）+ 失败重试一次。
  重试是安全的：工具都是幂等的（开关、设亮度）。
- **★ 一次会话是两次请求，也就两次握手。** mbedTLS 每次握手都把证书公钥
  导入 **PSA 密钥库**，而它是动态扩容、不释放的 —— 信任锚多一张就多一份
  PSA 公钥常驻堆里。堆一紧，`mbedtls_ssl_setup()` 要的 16.7KB **连续**内存
  就分配不出来，握手失败（页面显示「连不上模型服务」）。
  所以**每个端点只钉一张 CA**，按端点选、只装一张（`load_ca_for_endpoint`）。

- **★ 工具 schema 是手写的 JSON，多打一个括号整个请求就废。**
  服务端只会回一句「`invalid params, "Syntax error at index 2119"`」，
  从这句话根本看不出是哪张 schema 坏了（实测 create_task 的 `steps` 那段多打了
  两个 `}`）。两道防线：
  1. `llm.c` 的 `tools_schemas_valid()` 一张一张用 cJSON 验，有一张不合法
     就把工具整体丢掉（至少还能正常聊天）；
  2. `components/agent/test/` 的主机端单元测试会逐个解析每张 schema。
- **★ 原生端点带工具调用会被拒（2013）。**
  `/v1/text/chatcompletion_v2` 是 MiniMax 的原生接口，只认它自己那套参数，
  收到 OpenAI 风格的 `tools` 字段直接回 **2013「模型名或参数不合法」** ——
  报错文案完全指错方向（会让人去查模型名）。**要用工具就必须走
  `/v1/chat/completions`**。NVS 里存着老端点时 `llm_get_endpoint()` 会自动
  升级并改写 NVS。

## 已知限制

- 只支持 OpenAI 兼容端点（国内站 / 国际站）。
- **支持工具调用**（`llm_chat_stream_tools`）；不支持多模态、不支持取消请求。
- 不做响应缓存：同一个问题问两次会真的问两次模型。
- **模型端的快慢管不了**：本地省掉了握手（1.5 秒），剩下的全在服务端 ——
  实测「等模型首个响应头」正常 0.7~1.5 秒，**最坏一次等了 17.8 秒**
  （服务端排队，不是本地的锅）。
