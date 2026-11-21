# web

本地 Web 控制台：状态查看、继电器控制、配网（HTTP :80）。手机端为主，微信式布局。

## 职责

- 托管一个 httpd 实例，AP（10.10.10.10）和 STA 的局域网 IP 访问同一套页面
- 页面由编译进 flash 的静态文件组成（`www/index.html` + `www/app.css` + `www/app.js`），
  前端自己切换视图，不依赖文件系统
- 状态：`/api/status` 返回 JSON，页面用 JS 每 2 秒轮询
- 控制：`/api/relay` 操作两路继电器
- 配网：表单提交 SSID/密码 → `net_submit_credentials()`（先试后存，失败回滚）
- 强制门户：未注册路径一律 302 回首页，手机网关探测时自动弹配网页

## 页面结构

单页应用，五个视图，前端路由（`app.js` 里的 `stack` 维护）：

| 视图 | 入口 | 内容 |
|---|---|---|
| 实时 | 底部 Tab 1 | 网络状态、实时数据（温度）、继电器开关 |
| 会话 | 底部 Tab 2 | 当前会话状态（来自 `app_state()`）、会话记录（待接入） |
| 任务 | 底部 Tab 3 | 任务列表（待接入） |
| 设置 | 顶栏右上角齿轮 | 列表项，目前只有「配置网络」 |
| 网络配置 | 设置 → 配置网络 | 当前连接信息 + WiFi 连接表单 |

布局：顶栏（标题「智能体终端控制台」+ 右侧设置按钮）+ 内容区 + 底部三键 Tab。
二级页（设置、网络配置）隐藏底部 Tab，顶栏左侧出现返回箭头。

## 对外接口

```c
esp_err_t web_start(void);   /* 必须在 net_init() 之后调用 */
```

## 路由

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 控制台页面（内嵌 HTML） |
| GET | `/app.css` | 页面样式 |
| GET | `/app.js` | 页面脚本 |
| GET | `/api/status` | JSON：联网状态、IP、SSID、RSSI、温度、两路继电器、热点 SSID/IP、会话状态 |
| POST | `/wifi` | 表单 `ssid` + `password`，提交新凭据 |
| POST | `/api/relay` | 表单 `id`（1/2）+ `on`（1/0） |
| GET/HEAD | `/*` | 302 到 `http://<Host>/`（强制门户） |

## 依赖

- `esp_http_server`：HTTP 服务
- `net`：联网状态、IP、凭据提交
- `relay`：两路继电器读写
- `sensor`：温度
- `app`：会话状态（`app_state()` / `app_state_name()`）

## 设计约定

- **页面用 `EMBED_FILES` 编译进 flash**，不挂文件系统 —— 4MB flash 上 spiffs 分区留给以后。
  源文件在 `www/` 下，是真正的 HTML/CSS/JS，可以直接用编辑器改，改完重新编译即可。
- **嵌入符号名按文件名生成**：`_binary_<文件名去扩展名>_start` / `_end`。
  IDF v6 的 `target_add_binary_data()` 只取 basename，所以 `www/index.html` 对应
  `_binary_index_html_start`（不带 `www_` 前缀）。
- **页面不注入配置值**：热点 SSID/IP 等通过 `/api/status` 下发，HTML 保持纯静态。
- `uri_match_fn = httpd_uri_match_wildcard`，精确路由先注册，`/*` 最后注册
  —— httpd 按注册顺序取第一个匹配的 handler，所以通配符必须垫底。
- `max_open_sockets = 4` + `lru_purge_enable = true`，给 captive DNS 的 socket 留余量。

## 配置项

热点相关配置在 `components/net/Kconfig.projbuild`：
`AGENT_AP_SSID` / `AGENT_AP_PASSWORD` / `AGENT_AP_IP`。

## 已知限制

- 没有登录鉴权，局域网内任何人都能开关继电器；后续需要时再加口令。
- 会话记录、任务列表还没有后端，页面上是空状态占位。
- 没有 SSID 扫描，配网靠手动输入 WiFi 名称。
- **依赖 WiFi 能起来**：本板 `esp_wifi_start()` 的射频校准有瞬时电流尖峰会触发棕断复位，
  已用 `CONFIG_ESP_PHY_RF_CAL_NONE=y` 跳过（详见 `memory/gotchas.md` 2026-11-21 那条）。
