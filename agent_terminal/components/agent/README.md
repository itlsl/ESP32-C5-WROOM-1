# agent

智能体会话编排：把「设备状态 + 历史 + 用户提问」交给模型，再把回答取回来。

## 职责

- **设备状态快照**：每次提问都现场读一遍温度、继电器、背光、网络、堆、运行时长，
  拼成 system 提示喂给模型 —— 模型因此能回答「现在多少度」「继电器开了吗」。
- **会话历史**：内存里留最近 10 条消息（约 3 轮），单条上限 768 字节。
  重启即失（持久化还没做）。
- **提问与取回**：`agent_ask()` 非阻塞地把问题交给会话任务；`agent_poll()` 取当前
  回答的增量文本。
- **连通性测试**：`agent_test_start()` 借同一个会话任务跑一次极简请求
  （「设置 → 模型配置」里的「测试」按钮用），`agent_test_result()` 取结论。
- **工具调用**（`tools.c`）：模型可以请求开关继电器、调背光、读状态。
  **模型只提议，执行与否由设备端裁决** —— 见下面「安全边界」。

## 工具与安全边界

模型输出里带 `tool_calls`（OpenAI 兼容格式）。**模型说什么不算数**，
`tools.c` 说了算：

| 工具 | 参数 | 越界怎么处理 |
|------|------|--------------|
| `set_relay` | `channel`（1 或 2）、`on`（true/false） | **拒绝**（钳到 1 等于「想说 3 号、开了 1 号」） |
| `set_backlight` | `duty`（0~100） | **钳制**到边界（亮度超范围没有安全含义） |
| `read_status` | 无 | — |
| `create_task` | `kind`（timer/condition/flow）、`title`、`act`（relay/backlight/remind）、通道/亮度/延迟等 | 交给 [task](../task/README.md) 的 `task_check()` 判：继电器通道越界**拒绝**，亮度越界**钳制** |
| `list_tasks` | 无 | — |
| `delete_task` | `id` | — |

判定不过 → 拒绝 + 把拒绝原因回填给模型，让它改口或告诉用户。

### 任务类工具

任务**只能由模型在会话里提议**（网页上没有「新建任务」按钮），由
[task](../task/README.md) 落地执行。三个工具：

| 工具 | 干什么 |
|------|--------|
| `create_task` | 建一条任务。`kind=timer` 给 `delay_min`（多少分钟后）或 `daily`（每天几点）；`kind=condition` 给 `temp`+`above`+`hold_min`；`kind=flow` 给 `steps` 数组（每步带 `act` 和 `wait`） |
| `list_tasks` | 列出设备当前记着的所有任务（用户问「我有哪些定时任务」时用） |
| `delete_task` | 删掉一条任务（用户要求删除时用） |

**「定时执行」不是安全后门**：模型定的参数在**建任务时**就被判一遍，
到点执行时设备端再判一遍（`run_action()` 里会复核继电器通道和亮度范围）。

其余几道防线：

- **白名单**：工具名查表，不在表里直接拒，连参数都不看。
- **参数查表转换**：不用 `atoi`（`atoi("abc")` 静默变 0，那等于误开 1 路继电器）。
- **速率限制**：一分钟最多 10 次工具调用（防模型陷入「开-关-开-关」的循环 ——
  对加热器这类负载等于快速循环加热）。
- **注入防护**：SSID 这类外部填的字符串会进 system 提示，先用
  `tool_sanitize_text()` 洗掉控制字符和尖括号（`tools.c` 里有单元测试）。
- **最后一轮不带工具**：模型拿到「工具执行成功」的结果后，往往会把同一个工具
  再调一遍（实测会一直调下去，服务端 60 秒后掐断连接）。所以收尾那一轮
  只给模型文字工具，它只能给结论、不能再动手。

## 对外接口

```c
esp_err_t agent_init(void);                  /* 建会话任务与缓冲 */
esp_err_t agent_ask(const char *text);       /* 非阻塞；上一次没答完或没配 Key 会失败 */
void agent_poll(agent_reply_t *out);         /* 取进度：text / done / error / active */
esp_err_t agent_test_start(const char *key, const char *url, const char *model);
esp_err_t agent_test_result(char *reply, size_t reply_len, char *err, size_t err_len);
void agent_history_clear(void);
bool agent_ready(void);                      /* Key 配好了没 */
```

`agent_reply_t.text` 上限 `AGENT_REPLY_MAX`（4096 字节），超了会被截断。

页面上会看到工具执行记录（`⚡ 继电器 1 已吸合（通电）`）—— 那是设备端写的，
不是模型编的。任务到点执行时也会往会话里冒一条（`⚡ 任务「30分钟后关灯」：…`），
那是设备端的调度任务写的，同样不是模型编的。

## 依赖

`llm`（协议）、`sensor`、`relay`、`net`、`bsp`、`app`（只读会话状态）、`cjson`
（工具参数解析）。

## 踩过的坑

- **不能在 httpd handler 里等模型。** ESP-IDF 的 httpd 是**单任务**的，一个 handler
  卡住几十秒，整个 Web 服务（包括实时页的温度曲线轮询）都会跟着停。
  所以模型请求跑在自己的任务里，handler 只做毫秒级的读缓冲，网页靠 250ms 轮询
  `/api/chat/poll` 拿增量。
- **在 httpd handler 里发 HTTPS 会爆栈重启。** httpd 任务的栈只有 6144 字节
  （`web.c` 的 `config.stack_size`），TLS 握手放不下 →
  `Guru Meditation Error: Core 0 panic'ed (Stack protection fault)` → 设备重启，
  浏览器那边看到的是「请求没返回任何内容」。
  **凡是模型请求都得走会话任务**，哪怕只是一次「测试」。
- **测试的参数与结果放静态区。** 会话任务的栈要留给 TLS 握手，
  测试用的 key/端点/模型与结果都是文件级静态变量，锁里读写。
- **会话任务栈要给够。** 里面跑着 TLS 握手，栈是 16384 字节
  （加工具调用后 `llm_sse_t` 变大了，整个调用链一起涨）。普通任务 4KB 会爆。
- **`uint32_t` 在 RV32 上是 `unsigned long`**，用 `%u` 打印会报
  `-Werror=format=`。要么强转 `(unsigned)`，要么用 `PRIu32`。
- **历史里存的是指针**（指向 `s_history` 里的缓冲），所以 `agent_history_clear()`
  在回答进行中不生效 —— 正在构造的请求还指着那些缓冲。
- **★ 静态数组直接从内部 RAM 里扣，会把堆压到 TLS 握手的临界点。**
  工具结果的累计区一开始写成 8.4KB，设备剩余堆从 ~80KB 掉到 ~71KB，
  mbedTLS 的 `mbedtls_ssl_setup()` 要 **16.7KB 连续**堆，握不上手，
  页面表现为「连不上模型服务（检查设备能不能上外网）」—— 网络其实好好的。
  现在累计区压到 1.6KB（`TOOL_ACC_*` 那几个常量），**别随手放大**。
- **★ 模型请求偶发挂死。** MiniMax 服务端偶尔把请求挂住，客户端只能等到
  它的网关 60 秒掐断。现在客户端超时 45 秒 + 自动重试一次（工具都是幂等的，
  重试不会造成反复动作）。
- **★ 一次会话是两次 HTTPS 请求**（模型调工具一次，收尾再一次），
  也就是两次握手、两批 PSA 公钥导入 —— 堆压力是原来的两倍。
  工具调用轮数上限 `TOOL_ROUNDS_MAX = 1`，别往上调。

## 已知限制

- 历史只在内存，重启丢失。
- **工具执行没有人工确认环节**：模型请求的动作直接执行（用户明确要求）。
  继电器一旦吸合就没有自动断开（`TOOL_ROUNDS_MAX` 之外没有任何兜底）——
  负载是加热器这类的话，物理保险丝和急停开关才是真正的兜底。
- 网页接口本身没有鉴权（`/api/relay`、`/api/backlight` 都能直接调）——
  局域网里、或者配网热点开着的时候，**旁人不经过模型就能直接开继电器**，
  这条路比模型动手更危险。
