# net

网络层：WiFi **APSTA**（配网热点 + 外部热点连接）+ NVS 凭据管理 + captive DNS。

## 职责

- 开机同时开两路 WiFi：
  - **AP**：SSID `agent_terminal`，固定 IP `10.10.10.10`，手机连上就能打开配网页；
  - **STA**：用 NVS 里的凭据连接外部热点（首次用 Kconfig 默认值 `SELSL`）。
- **热点随网络自动开关**：STA 拿到 IP 就把热点关掉（手机列表里少一个），外网一断
  **延时 10 秒**把热点开回来 —— 用户永远留着配网的退路，不用重启设备。
  这 10 秒延迟是故意的：热点跟着 STA 的抖动来回闪更烦人。
- 断线退避重连：5 → 10 → 20 → 40 → 60 秒封顶（每次翻倍）。
- 配网凭据「先试后存」：拿到 IP 才写 NVS；20 秒没连上回滚旧凭据。
- **用户主动断开**：断开后清掉 NVS 里的凭据并打「不要自动连」的标记，
  设备保持离线，直到重新配网。
- captive DNS：所有域名查询都解析成热点 IP，配合 web 的 302 做强制门户。
- **校时**：用 HTTP **HEAD** 请求 `CONFIG_AGENT_TIME_URL`（超时 8 秒），从响应头的 `Date` 字段
  取服务器时间（HTTP 头里的日期就是 GMT），校好之后系统时间才准。
  连上外网那一刻立即校一次；失败则 5 分钟后再试。
  **时间准不准直接决定模型能不能连上** —— 服务器证书的生效期是拿本机时间比对的，
  时间不对 → 证书判「尚未生效」→ 握手失败。
- **断网也认得时间**：每次校时成功都把「这一刻的墙上时间 + RTC 读数」记进
  RTC 内存（`RTC_NOINIT_ATTR`，不占 flash、不磨损）。上电时用
  「上次校时 + RTC 走过的秒数」把时间接回来，**复位 / 重启 / panic 都不会丢**，
  只有真正掉电才丢（丢了就退回「等联网校时」）。所以开机没网也能建定时任务。
- 给 `ui` 提供联网状态与 STA IP，给 `web` 提供状态、IP、配网提交接口。

## 可访问地址与扫描

| 接口 | 做什么 |
|---|---|
| `net_get_access_ip()` | **该访问设备的地址**：连上外网给 STA 的 IP，没连上就给配网热点的固定 IP `10.10.10.10`。屏幕显示的就是它，用户照着连热点、开浏览器就能配网 |
| `net_scan_start()` | 发起一次附近热点扫描（异步）。扫描要占住射频，**SoftAP 这几秒发不出信标，手机会当场掉线**，所以只能由用户在页面上点按钮才触发，不能进页面就自动扫 |
| `net_scan_get()` | 取最近一次扫描结果（按信号强度从强到弱排，同名 SSID 只留最强的那个） |

## 对外接口

```c
bool net_time_valid(void);      /* 校过时间了没 */
int64_t net_time_now(void);     /* 墙钟（epoch 秒）；没校过时返回 -1 */
esp_err_t net_init(void);       /* NVS + lwIP + WiFi APSTA + AP 固定 IP + captive DNS */
esp_err_t net_start(void);      /* 用当前凭据连外部 WiFi */
esp_err_t net_stop(void);
esp_err_t net_disconnect(void); /* 断开外部 WiFi，并打「不要自动连」的标记（SSID/密码仍留在 NVS） */
esp_err_t net_clear_credentials(void); /* 彻底清凭据，回到「从未配网」状态（恢复出厂用） */
esp_err_t net_get_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len); /* 取已保存的凭据 */
bool net_ap_enabled(void);      /* 配网热点当前是否开着 */
net_state_t net_state(void);
bool net_sta_connected(void);
esp_err_t net_get_ip(char *out, size_t len);      /* STA IP */
esp_err_t net_get_ap_ip(char *out, size_t len);   /* 热点 IP */
esp_err_t net_get_sta_info(char *ssid, size_t len, int *rssi);
esp_err_t net_submit_credentials(const char *ssid, const char *password);
void net_set_rx_callback(net_rx_cb_t cb);
esp_err_t net_send(const uint8_t *data, size_t len);  /* 传输层待接 */
```

## 配置项

`menuconfig → Agent Terminal`：

| 选项 | 默认 | 说明 |
|---|---|---|
| `AGENT_WIFI_AUTO_CONNECT` | y | 上电自动连外部 WiFi |
| `AGENT_WIFI_SSID` | `SELSL` | 首次上电（NVS 为空）用的 SSID |
| `AGENT_WIFI_PASSWORD` | `12345678` | 首次上电用的密码 |
| `AGENT_AP_SSID` | `agent_terminal` | 配网热点名称 |
| `AGENT_AP_PASSWORD` | 空 | 留空 = 开放热点；填则至少 8 位 |
| `AGENT_AP_IP` | `10.10.10.10` | 热点固定 IP |
| `AGENT_WS_URL` | `ws://192.168.1.1:80/` | 智能体后端 WebSocket 地址 —— **当前未使用**，是给以后的推送通道预留的 |
| `AGENT_TIME_URL` | `http://www.baidu.com/` | 校时用的 HTTP 地址（取响应里的 `Date` 头）。企业网络挡了百度就换成自己内网能访问的地址 |

> ⚠️ **凭据是明文存的**：`creds_save()` 把 SSID 与密码**明文**写进 NVS 命名空间 `agent_wifi`
> （键 `ssid` / `pass`）。同时 `AGENT_WIFI_SSID` / `AGENT_WIFI_PASSWORD` 这组默认值
> 是**编译进固件**的 —— 恢复出厂后 `creds_load()` 会回落到它并自动去连。
> **量产前务必改掉 Kconfig 默认值。**

## 关键实现约定

- **AP 的固定 IP 必须在 `esp_wifi_start()` 之前设置**，顺序是
  `dhcps_stop → set_ip_info → set_dns_info → dhcps_start`，否则 DHCP 会按默认
  `192.168.4.1` 下发，手机访问不到 `10.10.10.10`。
- **热点的开关靠切 WiFi 模式实现**：`ap_enable()` 在 `WIFI_MODE_APSTA`（开）与
  `WIFI_MODE_STA`（关）之间切。切回 APSTA 后要把热点配置**重新下发一遍**
  （`esp_wifi_set_config`），否则会退回默认配置；DHCP 也要重新拉起。
  **顺序必须是「先切模式、后下发配置」** —— STA-only 模式下驱动直接拒绝
  `esp_wifi_set_config(WIFI_IF_AP, ...)`，调了热点就再也开不回来。
- **热点开回来要延后 10 秒**（`WIFI_AP_REOPEN_DELAY_MS`）：STA 一断就立刻开热点，
  手机列表里的热点会跟着 STA 的抖动来回闪。延时 10 秒，期间 STA 自己连回来了
  热点就保持关闭，外网真的断了才开。
- **WiFi 存储改成 `WIFI_STORAGE_RAM`**：驱动默认会把自己那份 sta.ssid/sta.pswd 也写进
  NVS 的 `nvs.net80211` 命名空间，并在开机时自动重连 —— 那会让「用户主动断开」
  在重启后失效。改成只存内存后，凭据只有本模块的 `agent_wifi` 命名空间说了算。
- **DHCP 下发的 DNS 指向热点自己**，再由 `captive_dns.c`（UDP 53）把所有 A 查询
  回答成热点 IP；HTTP 未注册路径 302 回首页，手机就会自动弹配网页。
  DNS socket **只绑热点的固定 IP**（不是 `INADDR_ANY`），热点关着的时候
  设备不会在局域网里替别人应答 DNS。
- **★ 2026-12-03：热点一关，captive DNS 跟着停（省约 4KB + CPU）**
  连上外网后热点会自动关（`ap_enable(false)` → 只留 STA），但 DNS 任务
  以前还一直跑着 —— 白占 **3KB 任务栈 + 一个 UDP socket**，还每 100ms 醒一次。
  现在 `ap_enable()` 与 `captive_dns_start()/stop()` 绑定：热点开就起、热点关就停。
  - **停任务靠 socket 的接收超时**（`SO_RCVTIMEO` 200ms）：UDP 的 `shutdown()`
    叫不醒阻塞中的 `recvfrom`（lwIP 不支持），靠超时醒来看标志位退出。
  - ⚠️ `s_running = true` 必须放在 `xTaskCreate` **之前**：DNS 任务优先级(4)
    比调用者高，创建的瞬间就会抢占执行，标志位晚置位的话任务会直接退出，
    DNS 形同虚设（踩过一次）。
- **配网不能在 HTTP 处理函数里立刻断开 STA**：响应还没发出去，TCP 就跟着断了。
  现在提交后延时 500ms 再切换凭据（`switch_timer`）；主动断开同理
  （`disconnect_timer`）。
- **凭据先试后存**：`IP_EVENT_STA_GOT_IP` 里才 `creds_save()`；失败由
  `rollback_timer`（20 秒）读回 NVS 旧凭据。
- **重复提交同一个网直接返回**：已经在连这个网、密码也一样时不做任何切换。
  切网会先断再连，实测要等一轮「重连 + 20 秒回滚」才恢复（三十多秒断网），
  用户不小心点一下已经连着的网络就白等。
- **「用户主动断开」用 NVS 里的 `on` 标记表达**，不靠空字符串：
  `creds_clear()` 删掉 `ssid`/`pass` 并写 `on="0"`，`creds_load()` 读到 `on="0"`
  就不自动连。空字符串存 NVS 的读回行为不明确，别用。
- **发射功率压到 10dBm**（`esp_wifi_set_max_tx_power(40)`），降低射频电流尖峰。
- **必须开 modem sleep 与 NVS 校准数据存储**（IDF 默认已开）。

## 依赖

`esp_wifi` `esp_netif` `esp_event` `nvs_flash` `esp_timer` `lwip`。不依赖硬件层组件。

## 踩过的坑

- **射频校准会触发棕断复位**：本板 3.3V 轨供电余量不足，`esp_wifi_start()` 里的
  `phy_init` 电流尖峰会把电压拉到棕断阈值 2.51V 以下 → 复位 → USB 重新枚举 →
  串口掉线 → 再复位。**外部供电（带供电的 USB HUB / 独立 5V 电源）是根治手段**；
  软件侧只能削峰（10dBm、modem sleep、启动时机错开刷屏）。
  诊断方法：`net_init()` 第一行打印 `esp_reset_reason()`，棕断时返回 9。
- **首次校准可能比后续启动重**：校准数据存进 `phy_init` 分区后，后续启动走部分校准。
  实测刷完固件后的第一次启动偶发一次棕断，第二次启动即恢复正常 —— 如果反复棕断，
  优先查供电，不要靠关棕断检测掩盖。
- **Kconfig 的 string 选项留空时展开成 `CONFIG_X ""`**，不能在 `#if` 里和 `""` 比较，
  所以自动连接用独立的 bool 选项 `AGENT_WIFI_AUTO_CONNECT` 控制。
- **`esp_wifi_set_config` 的 SSID 字段是 32 字节定长**，用 `snprintf` 写会触发
  `-Werror=format-truncation`；改用 `memcpy` + 显式长度截断。
- **★ 校时别用 SNTP，用 HTTP 的 `Date` 头。** `esp_netif_sntp` 会常驻一个 UDP
  收包任务 + socket（**约 24KB 堆**），而堆一紧 mbedTLS 的握手就握不上
  （要一整块十几 KB 连续内存）—— 表现是「连不上模型服务」，网络其实好好的。
  改成「联网后请求一次 `CONFIG_AGENT_TIME_URL`，从响应头 `Date` 取时间」，
  请求发完就释放，常驻开销接近 0。
  ⚠️ 取 `Date` 头要用 `esp_http_client_get_response_header()` ——
  `esp_http_client_get_header()` 读的是**请求**头，读不到。
- **★ 校时之前模型一定连不上。** 服务端证书的生效期是拿本机时间比对的，
  时间停在 1970 年 → 证书判「尚未生效」→ 握手失败，报的是
  `MBEDTLS_ERR_X509_CERT_VERIFY_FAILED (-0x2700)`，跟证书本身没关系。
  所以「连不上模型」要按顺序排查：**校时 → 堆 → 端点**。
- **★ RTC 快照接回来的时间只保证「差不多」，不是精确值。** 本板没有外部
  32.768kHz 晶振（`CONFIG_RTC_CLK_SRC_INT_RC=y`），RTC 走芯片内部 RC；
  IDF 用 40MHz 主晶振给它校准，但**只在进出 light/deep sleep 时才重校**，
  本项目没开 sleep → 上电校准一次后就固定，内部 RC 的温漂不再被跟踪。
  误差 ≈「上次联网校时到现在」× 漂移率，隔几小时联网一次就一直被压住；
  连续几天不联网也不重启会明显偏。所以「没网也要准」靠的是**联网时刷新快照**。
- **★ 快照里 RTC 读数倒退 / 超过 30 天就整体作废**，不恢复。
  掉电后 RTC 内存是随机值，靠 `magic` 认；OTA 升级会让 IDF 重置它自己那块
  RTC 保留区（`esp_rtc_get_time_us()` 的累加基准），也会导致读数对不上。

## 待办

- WebSocket 客户端（可用 `esp/esp_websocket_client` 托管组件）
- OTA：4MB Flash 够用，但要重新排分区表
