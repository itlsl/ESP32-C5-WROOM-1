# net

网络层：WiFi **APSTA**（配网热点 + 外部热点连接）+ NVS 凭据管理 + captive DNS。

## 职责

- 开机同时开两路 WiFi：
  - **AP**：SSID `agent_terminal`，固定 IP `10.10.10.10`，手机连上就能打开配网页；
  - **STA**：用 NVS 里的凭据连接外部热点（首次用 Kconfig 默认值 `SELSL`）。
- 断线退避重连：5 → 10 → 30 → 60 秒封顶。
- 配网凭据「先试后存」：拿到 IP 才写 NVS；20 秒没连上回滚旧凭据。
- captive DNS：所有域名查询都解析成热点 IP，配合 web 的 302 做强制门户。
- 给 `ui` 提供联网状态与 STA IP，给 `web` 提供状态、IP、配网提交接口。

## 对外接口

```c
esp_err_t net_init(void);       /* NVS + lwIP + WiFi APSTA + AP 固定 IP + captive DNS */
esp_err_t net_start(void);      /* 用当前凭据连外部 WiFi */
esp_err_t net_stop(void);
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

## 关键实现约定

- **AP 的固定 IP 必须在 `esp_wifi_start()` 之前设置**，顺序是
  `dhcps_stop → set_ip_info → set_dns_info → dhcps_start`，否则 DHCP 会按默认
  `192.168.4.1` 下发，手机访问不到 `10.10.10.10`。
- **DHCP 下发的 DNS 指向热点自己**，再由 `captive_dns.c`（UDP 53）把所有 A 查询
  回答成热点 IP；HTTP 未注册路径 302 回首页，手机就会自动弹配网页。
- **配网不能在 HTTP 处理函数里立刻断开 STA**：响应还没发出去，TCP 就跟着断了。
  现在提交后延时 500ms 再切换凭据（`switch_timer`）。
- **凭据先试后存**：`IP_EVENT_STA_GOT_IP` 里才 `creds_save()`；失败由
  `rollback_timer`（20 秒）读回 NVS 旧凭据。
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

## 待办

- WebSocket 客户端（可用 `esp/esp_websocket_client` 托管组件）
- OTA：4MB Flash 够用，但要重新排分区表
