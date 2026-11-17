# web

本地 Web：配网页面 + 状态查看 + 继电器控制（HTTP :80）。

## 职责

- 托管一个 httpd 实例，AP（10.10.10.10）和 STA 的局域网 IP 访问同一套页面
- 配网：表单提交 SSID/密码 → `net_submit_credentials()`（先试后存，失败回滚）
- 状态：`/api/status` 返回 JSON，页面用 JS 每 2 秒轮询
- 控制：`/api/relay` 操作两路继电器
- 强制门户：未注册路径一律 302 回首页，手机网关探测时自动弹配网页

## 对外接口

```c
esp_err_t web_start(void);   /* 必须在 net_init() 之后调用 */
```

## 路由

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 状态 + 配网 + 继电器页面（内嵌 HTML） |
| GET | `/api/status` | JSON：联网状态、IP、SSID、RSSI、温度、两路继电器、热点 SSID/IP |
| POST | `/wifi` | 表单 `ssid` + `password`，提交新凭据 |
| POST | `/api/relay` | 表单 `id`（1/2）+ `on`（1/0） |
| GET/HEAD | `/*` | 302 到 `http://<Host>/`（强制门户） |

## 依赖

- `esp_http_server`：HTTP 服务
- `net`：联网状态、IP、凭据提交
- `relay`：两路继电器读写
- `sensor`：温度（当前型号未定，页面上显示 `--`）

## 设计约定

- **HTML 内嵌在 `web.c` 里**，不挂文件系统 —— 4MB flash 上 spiffs 分区留给以后，
  页面只有几 KB，没必要为它引入 VFS。
- **页面不注入配置值**：热点 SSID/IP 通过 `/api/status` 下发，HTML 保持纯静态，
  避免 `snprintf` 模板里的 `%` 转义问题。
- `uri_match_fn = httpd_uri_match_wildcard`，精确路由先注册，`/*` 最后注册。
- `max_open_sockets = 4` + `lru_purge_enable = true`，给 captive DNS 的 socket 留余量。

## 配置项

热点相关配置在 `components/net/Kconfig.projbuild`：
`AGENT_AP_SSID` / `AGENT_AP_PASSWORD` / `AGENT_AP_IP`。

## 已知限制

- 没有登录鉴权，局域网内任何人都能开关继电器；后续需要时再加口令。
- 温度接口未接入，页面显示 `--`（UI 侧仍显示模拟值）。
- 没有 SSID 扫描，配网靠手动输入 WiFi 名称。
