# relay

两路继电器控制。

## 职责

- 初始化两路继电器输出（默认全断开）
- 通断控制与状态查询

## 对外接口

```c
esp_err_t relay_init(void);
esp_err_t relay_set(relay_id_t id, bool on);  /* RELAY_1 / RELAY_2 */
bool      relay_get(relay_id_t id);
```

## 依赖

`bsp`（引脚）、`esp_driver_gpio`。

## 踩过的坑

- **ULN2003 是反相驱动**：输入高 → 输出拉低 → 线圈通电 → 继电器吸合。
  所以 `relay_set(id, true)` 是把 GPIO 拉高。
- 继电器触点侧是 12VDC，与 3V3 控制侧完全隔离，测试时别把 12V 误接到 GPIO。
- 原理图上 IO10 → K2、IO15 → K3，与「RELAY_1/2」的编号顺序相反已在 `bsp_pins.h` 里对齐。
