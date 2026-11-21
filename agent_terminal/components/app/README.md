# app

会话状态机：把语音链路、屏幕、传感器、继电器、网络编排成一次完整对话。

## 职责

- 维护会话状态并驱动状态迁移
- 后续承载：唤醒词检测 → 录音上传 → 等待回复 → 执行工具（开关继电器、读传感器）→ 播报

## 对外接口

```c
esp_err_t   app_init(void);
app_state_t app_state(void);
const char *app_state_name(app_state_t state);  /* "待机"/"聆听"/… */
```

状态：`IDLE` → `LISTENING` → `THINKING` → `EXECUTING` → `SPEAKING` → `IDLE`。

## 依赖

`bsp`（按键）、`freertos`（任务）。后续会依赖 `audio` `net` `relay` `sensor` `display`。

## 当前状态

骨架：状态机任务已建，迁移由 BOOT 键手动触发，用于验证流转与日志。
接上唤醒词与音频链路后，改成事件驱动。

## 踩过的坑

- `app_main` 里不能阻塞等状态，所有耗时动作放到任务里。
