# task

任务：定时 / 条件 / 流程三类。设备替用户「记着」以后要的事。

## 职责

任务和「工具调用」的分界：**任务承诺的是「以后」，工具调用是「现在」。**
「开一下灯」不是任务（当场做完），「半小时后关灯」才是。

- **定时**：到点做一次，或者每隔一段时间做一次（`每天几点` 也算定时）。
- **条件**：温度越过阈值时做（温度低于 25 度就开继电器）。
- **流程**：一串动作按顺序做（开 1 号 → 等 5 分钟 → 关掉 → 背光 30%）。

三条硬规矩：

1. **创建只有一个入口**：用户在会话里跟智能体说，由模型调工具建任务
   （见 [agent](../agent/README.md)）。网页上看得到、删得掉，但网页不提供「新建」。
2. **执行走设备端的调度任务**，跟模型当场调工具一样要过白名单判定 ——
   定时执行不是绕过安全检查的后门（见下面「安全边界」）。
3. **任务栏最多 5 条需求**（`CONFIG_TASK_GROUP_MAX`）。满了会**拒绝新建**，
   不会默默挤掉老的；只有**整条都已完成**的老需求会给新需求让位。

### 需求组：一个用户需求 = 一张卡片

**任务栏里显示的是「用户的一个需求」，不是底层拆出来的每条规则。**

用户说「低于 25 度打开继电器，温度大于则关闭」，这是一句话、一个需求，
但它包含两个分支：低温要开、高温要关。底层建成**两条**条件规则，
它们共用一个**组号**（`task_t.group_id`），在任务栏里显示成**一张卡片**，
卡片里两行分别写「低于 25℃ → 继电器全部通电」「高于 25℃ → 继电器全部断开」。

组由 **agent 层**分配：一轮对话 = 一个组。本轮第一次建任务时开组，
本轮建的所有任务都归它。

```c
uint32_t task_group_alloc(void);          /* 开一个新组 */
esp_err_t task_delete_group(uint32_t gid); /* 删整条需求 */
esp_err_t task_set_group_paused(uint32_t gid, bool paused);
int      task_group_count(void);
esp_err_t task_group_at(int index, task_group_t *out);
```

**组标题取组内第一条任务的标题** —— 模型给同一句话建的几条任务起同一个名字，
卡片上就显示那个名字。

### 一次性任务做完就消失

任务分两类：**一次性**（做完即走）和**循环**（一直留着）。

| 类型 | 归属 | 做完之后 |
|------|------|----------|
| 定时（只给 `delay_min`） | 一次性 | 从任务表删除，卡片消失，位置腾出来 |
| 流程 | 一次性 | 同上 |
| 定时（给了 `repeat_min` 或 `daily`） | 循环 | 常驻，接着等下一轮 |
| 条件 | 循环 | 常驻，一直盯着条件等下一次触发 |

判据在 `task_is_once()`：看的是任务的**行为**（有没有重复间隔），不是模型说什么。
所以**不用给模型加新参数** —— 现有参数已经能区分：
`repeat_min` / `daily` 是循环，缺省的 `delay_min` 和 `flow` 是一次性。

一次性任务执行完（`task_sched.c` 的 `finish_once()`）：

1. 从任务表删掉（连带 NVS 里的记录一起删）
2. 往会话里通知一句「已完成，已从任务栏移除」
3. 需求组里的规则全删光 → 卡片随之消失（组本来就是从表里派生的）

**位置是这么腾出来的**：任务栏满了的时候，本来会拒绝新建。现在一次性任务
做完就自己走了，位置自然空出来。

启动加载时会清掉「已完成」的僵尸记录 —— 老版本固件留下的那些。

### 对外的编号：任务栏里的位置序号

**用户和模型看到的编号都是 1~5 的位置序号** —— 任务栏从上往下第几张卡片。

内部另有一个自增的**组号**（流水号，删了不复用），只当存储标识用，不对外露。
两套编号之间隔着转换层：

```c
int      task_group_seq_of(uint32_t group_id);   /* 组号 → 序号（1起），找不到返回 0 */
esp_err_t task_group_id_at(int seq, uint32_t *out_gid);  /* 序号 → 组号 */
```

**位置序号会顺移**：删掉中间一个，后面的号往前挪。这是有意选的 ——
用户看到的编号和任务栏里的位置永远对得上。代价是模型 `list_tasks` 之后、
真正 `delete_task` 之前，如果用户动了任务栏，它手里的序号可能已经过期。

> 早先踩过的坑：建任务时回复的是**规则 id**，删除时用的是**组号**，
> 两套编号混着说 —— 模型照着自己刚给的号去删会「找不到」。现在统一成位置序号。

### 条件任务是边沿触发

条件从「不满足」变成「满足」时做一次，条件断了才重新武装（`cond_fired` 标志）。

为什么不是「条件一直满足就一直做」：「低于 25 度开」和「高于 25 度关」
是两条规则。边沿触发时，温度掉到 25 以下 → 开一次；温度回升到 25 以上 → 关一次，
两条合起来就是个恒温器。要是条件满足期间反复做，「低于 25 度」那条会在温度
一直低的时候每秒开一次。

### 安全边界

模型能提议什么由 [agent](../agent/README.md) 的白名单管，参数合不合法由本组件的
`task_check()` 管。两道都要过：

| 参数 | 越界怎么处理 | 为什么 |
|------|--------------|--------|
| 继电器通道（0/1/2） | **拒绝** | 钳到 1 等于「想说 3 号、开了 1 号」，比直接拒绝更糟 |
| 背光亮度（0~100） | **钳制**到边界 | 亮度超范围没有安全含义 |
| 温度阈值（-40~100℃） | **拒绝** | 阈值错了动作就全错 |
| 延迟（≤43200 分钟） | **拒绝** | 算不出到期时刻就别硬建 |
| 重复间隔（≥5 分钟） | **拒绝** | 防止模型把设备当搅拌机 |

**继电器通道 0 = 全部两路**。用户说「把继电器关了」没说是哪一路时，
默认两路都动（`RELAY_CH_ALL`）。给了 1 或 2 就是单路，给了 3 照样拒绝。

**没有墙钟就建不了定时任务**：算不出到期时刻就别建。条件任务不需要墙钟。

## 对外接口

```c
esp_err_t task_init(void);                       /* 读 NVS 恢复 + 起调度任务 */
esp_err_t task_check(task_req_t *req, char *reason, size_t reason_len);
esp_err_t task_add(task_req_t *req, uint32_t *out_id);
esp_err_t task_delete(uint32_t id);
esp_err_t task_set_paused(uint32_t id, bool paused);
uint32_t task_group_alloc(void);
esp_err_t task_delete_group(uint32_t group_id);
esp_err_t task_set_group_paused(uint32_t group_id, bool paused);
int      task_group_count(void);
int      task_group_seq_of(uint32_t group_id);
esp_err_t task_group_id_at(int seq, uint32_t *out_gid);
esp_err_t task_group_at(int index, task_group_t *out);
int      task_count(void);
esp_err_t task_get(uint32_t id, task_t *out);
esp_err_t task_get_at(int index, task_t *out);   /* 一次只搬一条 */
int      task_list(task_t *out, int max);
int      task_describe(char *out, size_t len);   /* 给模型看的文字清单（按组） */
void     task_describe_one(const task_t *t, char *out, size_t len);
bool     task_is_once(const task_t *t);   /* 一次性（做完即走）还是循环 */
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
| `task.c` | 纯逻辑：参数判定、任务表增删查改、需求组。**不碰 flash、不碰硬件** |
| `task_store.c` | NVS 持久化：命名空间 `agent_task`，键 `t<id>`，值是一段紧凑 JSON |
| `task_sched.c` | 调度任务：1 秒一 tick，到点执行 |
| `task_internal.h` | 组件内部接口（存储层与调度层共用） |
| `test/` | 主机端单元测试（16 组） |

**逻辑与副作用是分开的**：`task.c` 里没有一句 `malloc`/`flash`/`relay_set`，
所以判定逻辑能在主机上跑单元测试（`test/run_host_test.sh`）。

## 配置项

| 项 | 默认值 | 说明 |
|---|---|---|
| `CONFIG_TASK_GROUP_MAX` | 5 | **任务栏需求条数上限**（1~32）—— 用户直接看到的那个数 |
| `CONFIG_TASK_RULES_PER_GROUP_MAX` | 3 | 每条需求最多几条规则（1~8） |
| `CONFIG_TASK_MAX` | 15 | 底层规则条数上限（1~64）= 组数 × 每组规则数。每条约 250 字节，15 条约 3.8KB |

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
  组号字段是后加的，老记录读出来是 0 —— `task_loaded()` 会给它们各自补一个新组号，
  免得所有老任务挤进同一个组变成一条大需求。
- **NVS 的 entry 遍历顺序 ≠ 写入顺序**：NVS 用变长 entry，删掉的 key 留下空洞、
  新 entry 复用空洞，于是「t6」可能排在「t7」前面。**加载后必须按 id 排序**
  （`sort_by_id()`）—— 否则重启后同一条需求的两个分支会上下颠倒，看着像抽风。
- **一次只搬一条任务**：`task_t` 有 250 字节，15 条就是 3.8KB，
  而 httpd 的任务栈只有 6KB —— 一次搬完直接爆栈。所以有 `task_get_at()`。
- **两个上限要分开看**：`reclaim()` 腾的是**底层位置**（删掉已完成的一条规则），
  `reclaim_group()` 腾的是**需求位置**（整条都已完成就整条删掉）。
  底层腾出位置不代表任务栏能多装一条需求。
- **`task_describe()` 现在按组输出**：模型看到的是「一个需求有几个分支」，
  而不是「表里有几条独立任务」—— 否则它会以为用户要了五件事。
- **调度器要从后往前扫任务表**：一次性任务执行完会当场被删掉（后面的元素
  往前挪一位）。从前往后扫的话，紧挨着的那一条会被漏掉这一轮。
