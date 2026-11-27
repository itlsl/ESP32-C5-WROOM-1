# task

任务：定时 / 条件 / 流程三类。设备替用户「记着」以后要的事。

## 职责

任务和「工具调用」的分界：**任务承诺的是「以后」，工具调用是「现在」。**
「开一下灯」不是任务（当场做完），「半小时后关灯」才是。

- **定时**：到点做一次，或者每隔一段时间做一次（`每天几点` 也算定时）。
- **条件**：某个状态持续满足一段时间才做（温度超过 30 度就开风扇）。
- **流程**：一串动作按顺序做（开 1 号 → 等 5 分钟 → 关掉 → 背光 30%）。

三条硬规矩：

1. **创建只有一个入口**：用户在会话里跟智能体说，由模型调工具建任务
   （见 [agent](../agent/README.md)）。网页上看得到、删得掉，但网页不提供「新建」。
2. **执行走设备端的调度任务**，跟模型当场调工具一样要过白名单判定 ——
   定时执行不是绕过安全检查的后门（见下面「安全边界」）。
3. **任务上限 32 条**（`CONFIG_TASK_MAX`）。满了会**拒绝新建**，不会默默挤掉老的；
   只有「已完成」的一次性任务会给新任务让位。

### 安全边界

模型能提议什么由 [agent](../agent/README.md) 的白名单管，参数合不合法由本组件的
`task_check()` 管。两道都要过：

| 参数 | 越界怎么处理 | 为什么 |
|------|--------------|--------|
| 继电器通道（1/2） | **拒绝** | 钳到 1 等于「想说 3 号、开了 1 号」，比直接拒绝更糟 |
| 背光亮度（0~100） | **钳制**到边界 | 亮度超范围没有安全含义 |
| 温度阈值（-40~100℃） | **拒绝** | 阈值错了动作就全错 |
| 延迟（≤43200 分钟） | **拒绝** | 算不出到期时刻就别硬建 |
| 重复间隔（≥5 分钟） | **拒绝** | 防止模型把设备当搅拌机 |

**没有墙钟就建不了定时任务**：算不出到期时刻就别建。条件任务不需要墙钟。

## 对外接口

```c
esp_err_t task_init(void);                       /* 读 NVS 恢复 + 起调度任务 */
esp_err_t task_check(task_req_t *req, char *reason, size_t reason_len);
esp_err_t task_add(task_req_t *req, uint32_t *out_id);
esp_err_t task_delete(uint32_t id);
esp_err_t task_set_paused(uint32_t id, bool paused);
int      task_count(void);
esp_err_t task_get(uint32_t id, task_t *out);
esp_err_t task_get_at(int index, task_t *out);   /* 一次只搬一条 */
int      task_list(task_t *out, int max);
int      task_describe(char *out, size_t len);   /* 给模型看的文字清单 */
const char *task_type_name(uint8_t type);
const char *task_state_name(uint8_t state);
const char *task_act_name(uint8_t act);
const char *task_act_kind(uint8_t act);          /* relay / backlight / remind */
void task_set_notify_cb(task_notify_cb_t cb, void *ctx);
void task_set_now_cb(task_now_cb_t cb);          /* 注入墙钟（net 层校时后） */
```

**本组件不认识网络，也不认识 SNTP** —— 墙钟由上层注入（`task_set_now_cb`），
时间源没有时返回负数，这时定时与流程任务建不了。

### 目录

| 文件 | 内容 |
|---|---|
| `include/taskmgr.h` | 对外头文件（类型 + 接口） |
| `task.c` | 纯逻辑：参数判定、任务表增删查改。**不碰 flash、不碰硬件** |
| `task_store.c` | NVS 持久化：命名空间 `agent_task`，键 `t<id>`，值是一段紧凑 JSON |
| `task_sched.c` | 调度任务：1 秒一 tick，到点执行 |
| `task_internal.h` | 组件内部接口（存储层与调度层共用） |
| `test/` | 主机端单元测试（10 组） |

**逻辑与副作用是分开的**：`task.c` 里没有一句 `malloc`/`flash`/`relay_set`，
所以判定逻辑能在主机上跑单元测试（`test/run_host_test.sh`）。

## 配置项

| 项 | 默认值 | 说明 |
|---|---|---|
| `CONFIG_TASK_MAX` | 32 | 任务条数上限（1~64）。每条约 230 字节静态内存，32 条约 7.4KB |

## 依赖

`bsp`（背光）、`relay`（继电器）、`sensor`（温度，条件任务用）、
`freertos`（调度任务）、`nvs_flash`（持久化）、`cjson`（存储层序列化）。

**时间方向的依赖是反向的**：本组件不依赖 `net`，是 `main` 把 `net_time_now()`
注入进来的（`task_set_now_cb`）。

## 踩过的坑

- **头文件叫 `taskmgr.h` 不叫 `task.h`** —— `task.h` 会和 FreeRTOS 的
  `freertos/task.h` 撞车。
- **`task_check()` 的参数不是 `const`** —— 背光亮度的钳制结果要**就地写回**，
  这样调用方存下来的就是钳过的值，不会出现「判定时钳了、存的是原值」。
- **标题/来源的长度按字节算，中文一个字 3 字节**。原来 24 字节只放得下 8 个汉字，
  「30分钟后打开1号继电器」会被截成「30分钟后打开1号」—— 现在放宽到 48/64 字节。
  截断本身是 UTF-8 安全的（不会把一个汉字切成两半），但**上限太小一样是 bug**。
- **NVS 里的旧记录不会被新代码自动改写**：字段含义变了就得写迁移。
  （改过标题长度后，NVS 里那条老任务还是短标题 —— 需要时删掉重建。）
- **一次只搬一条任务**：`task_t` 有 230 字节，32 条就是 7.4KB，
  而 httpd 的任务栈只有 6KB —— 一次搬完直接爆栈。所以有 `task_get_at()`。
- **`reclaim()` 只给「已完成的一次性任务」让位**：正在跑的和暂停的不动。
