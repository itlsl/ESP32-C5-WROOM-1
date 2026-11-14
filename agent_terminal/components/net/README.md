# net

网络层：WiFi 连接管理 + 与智能体后端的传输抽象。

## 职责

- WiFi STA 初始化与重连
- 定义传输层接口（连接 / 发送 / 下行回调），先做 WebSocket 方向，后期可换 MQTT 而不动上层
- 状态机：WiFi 未连上时不允许发数据

## 对外接口

```c
esp_err_t net_init(void);
esp_err_t net_start(void);
esp_err_t net_stop(void);
net_state_t net_state(void);
void      net_set_rx_callback(net_rx_cb_t cb);
esp_err_t net_send(const uint8_t *data, size_t len);
```

## 依赖

`esp_wifi` `esp_netif` `esp_event`。不依赖任何硬件层组件。

## 配置项

`menuconfig → Agent Terminal`：`AGENT_WIFI_AUTO_CONNECT`、`AGENT_WIFI_SSID`、
`AGENT_WIFI_PASSWORD`、`AGENT_WS_URL`。

## 待办

- WebSocket 客户端（可用 `esp/esp_websocket_client` 托管组件）
- 协议层：上行音频帧、下行工具调用指令、鉴权、心跳
- OTA：4MB Flash 够用，但要重新排分区表

## 踩过的坑

- Kconfig 的 string 选项留空时展开成 `CONFIG_X ""`，**不能**在 `#if` 里和 `""` 比较
  （编译期报 `token '""' is not valid in preprocessor expressions`），
  所以用独立的 bool 选项 `AGENT_WIFI_AUTO_CONNECT` 来开关。
