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

## 依赖

`llm`（协议）、`sensor`、`relay`、`net`、`bsp`、`app`（只读会话状态）。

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
- **会话任务栈要给够。** 里面跑着 TLS 握手，栈是 14336 字节。普通任务 4KB 会爆。
- **`uint32_t` 在 RV32 上是 `unsigned long`**，用 `%u` 打印会报
  `-Werror=format=`。要么强转 `(unsigned)`，要么用 `PRIu32`。
- **历史里存的是指针**（指向 `s_history` 里的缓冲），所以 `agent_history_clear()`
  在回答进行中不生效 —— 正在构造的请求还指着那些缓冲。

## 已知限制

- 历史只在内存，重启丢失。
- 第一版只做状态查询，模型没有动手能力（开关继电器、改亮度）——
  system 提示里明确告诉了它「做不到就让用户手动操作」。
