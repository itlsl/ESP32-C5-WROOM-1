# app

会话状态机：把语音链路、屏幕、传感器、继电器、网络编排成一次完整对话。

**当前是骨架** —— 状态机任务已建，但没有触发源（见「当前状态」）。

## 职责

- 维护会话状态并驱动状态迁移
- 后续承载：唤醒词检测 → 录音上传 → 等待回复 → 执行工具（开关继电器、读传感器）→ 播报

## 对外接口

```c
esp_err_t   app_init(void);
app_state_t app_state(void);
void        app_state_set(app_state_t state);   /* 迁移入口，等唤醒词接上 */
const char *app_state_name(app_state_t state);  /* "待机"/"聆听"/… */
```

状态：`IDLE` → `LISTENING` → `THINKING` → `EXECUTING` → `SPEAKING` → `IDLE`。

## 当前状态

骨架：状态机任务已建，但没有触发源 —— BOOT 键已经让给 `factory_reset`
（开机后长按 8 秒 = 请求恢复出厂），没法再拿它手动切状态。
迁移入口留成 `app_state_set()`，等唤醒词检测接上。

任务本身是**空转保活**（每 200ms 一次 `vTaskDelay`）—— 栈从 3072 降到 2048，
因为函数里已经没有大局部变量了，堆本来就紧（TLS 握手要 16.7KB 连续块），别白占 1KB。

## 依赖

`freertos`（任务）。后续会依赖 `audio` `net` `relay` `sensor` `display`。

## 注意事项

- `app_main` 里不能阻塞等状态，所有耗时动作放到任务里。
