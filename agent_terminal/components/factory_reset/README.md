# factory_reset

长按 BOOT 键恢复出厂 / 恢复初始口令。

这是**唯一一条免登录的兜底通道** —— 忘记管理口令的人正停在登录页，
要他先登录就自相矛盾了。它的安全性不靠登录，靠「只有物理长按 8 秒才能触发」。

## 职责

- 盯着 BOOT 键，检测「开机后长按 8 秒」
- 触发后置一个 pending 标志（60 秒内有效），供网页端查询与确认
- 执行恢复出厂：清掉用户改过的设置，并安排一次「等 BOOT 松开后」的重启

不管口令本身 —— `agent_auth` 命名空间归 `web_auth` 管，
由调用方（web 层）先调 `web_auth_reset_to_default()`。

## 对外接口

```c
esp_err_t factory_reset_init(void);        /* 启动监测任务，httpd 之前调 */
bool     factory_reset_pending(void);      /* 是否处于等待确认状态 */
void     factory_reset_clear_pending(void);/* 用户点了「取消」 */
esp_err_t factory_reset_apply(void);       /* 执行恢复出厂（不检查 pending，策略归调用方） */
```

`factory_reset_apply()` **不检查 pending**：要不要先长按 BOOT 是调用方的策略 ——
未登录的登录页要求物理在场，已登录的控制台不需要（登录本身就是身份证明）。

网页端接口（`web` 组件提供，免登录）：

| 路由 | 说明 |
|---|---|
| `GET /api/factory-reset` | `{"pending":true/false}` |
| `POST /api/factory-reset` | 表单字段 `action` = `cancel` / `password` / `factory` |

## 恢复出厂清了什么

| 命名空间 | 内容 | 谁清 |
|---|---|---|
| `agent_auth` | 管理口令 | `web_auth_reset_to_default()`（由 web 层先做） |
| `agent_wifi` | WiFi 凭据 | `net_clear_credentials()` |
| `agent_task` | 任务栏 | 本组件（整体擦除） |
| `agent_llm` | 模型 Key / 端点 / 模型名 | 本组件（整体擦除） |
| `agent_relay` | 继电器状态 | 本组件（整体擦除） |
| `agent_bl` | 背光亮度 | 本组件（整体擦除） |

设备身份类的数据没有 —— 本项目目前没有「恢复出厂后必须保留」的项。

## 依赖

- `bsp` —— 读 BOOT 键（`bsp_key_boot_pressed()`，GPIO28）
- `net` —— 清 WiFi 凭据（`net_clear_credentials()`）
- `freertos` / `nvs_flash`

`web` 依赖本组件（要查 pending、要触发 apply），本组件**不依赖** `web` ——
方向是单向的，不会成环。

## 关键约定

> 改这块代码、或排查「长按没反应」时必须知道的。

**检测必须在系统启动之后** —— 「上电时按住 BOOT」是下载模式，芯片复位时采样到
GPIO28 为低就不跑应用，程序根本没机会执行。所以是「开机后按住 8 秒」。

**GPIO28 是 strapping 引脚**，拉低 = 芯片进下载模式。所以复位（`esp_restart()` 也是复位）
**必须等 BOOT 松开** —— 按着 BOOT 重启，设备就再也起不来了。
代码里是「先等松开，再等 1 秒确认它一直松着」两段等待；中间又被按下就把复位取消掉重新等。

**长按判定用累计计时，不是「连续按住」** —— 连续判定下，8 秒里任何一瞬间松开
（手抖、接触不良松一丝）都会让计时归零重来，实际用起来就是「按半天没反应」。
现在累计按住满 8 秒就触发，中间松开不到 1 秒不作数。
按下/松开各有一条日志（`BOOT 键按下` / `BOOT 键松开`）——
按键到底有没有被读到，日志里一眼能分清「物理不灵」和「逻辑太苛刻」。

**一次长按只给一次机会** —— 用掉「恢复初始口令」之后 pending 就作废了，
同一次长按不能再接着点「恢复出厂设置」—— 否则一次误触长按能把用户设置全清了。

**免登录接口的安全性不靠登录** —— 靠的是「只有物理长按 8 秒才能置位 pending」
+「60 秒后失效」。已登录的控制台走另一个接口
（`POST /api/factory-reset/apply`，要登录），不检查 pending。

## 注意事项

- **BOOT 键在这块板上是 GPIO28，不是 GPIO0** —— GPIO0 是 SPI 的 SCK。
  （`bsp.h` 里原先把这行注释写成了 GPIO0，已改。）
- **清 WiFi 凭据不能只擦 NVS 那一份** —— 驱动默认会把自己那份 STA 配置也存进 flash
  并在开机时自动重连。本项目已经用 `esp_wifi_set_storage(WIFI_STORAGE_RAM)`
  把它改成只存内存，所以这里不用额外处理，**但改回去的话记得补上**。
