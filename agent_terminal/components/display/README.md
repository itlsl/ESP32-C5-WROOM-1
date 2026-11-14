# display

显示屏接口。屏幕模组尚未到货，先固化接口与背光控制，面板驱动到货后接入。

## 职责

- 复位脚与背光控制（背光与板载 LED 共用 GPIO2，由 `bsp` 代劳）
- 提供刷屏接口 `display_draw()`

## 对外接口

```c
esp_err_t display_init(void);
esp_err_t display_backlight_set(bool on);
esp_err_t display_draw(const uint16_t *pixels, size_t pixel_count);
```

分辨率宏 `DISPLAY_WIDTH` / `DISPLAY_HEIGHT` 目前按 240×240 填，
到货后按实际屏（常见 1.5 寸 ST7789 是 240×240）修正。

## 依赖

`bsp`（背光）、`esp_driver_gpio`（复位脚）。

## 待办

- 面板驱动：SPI 走 GPIO3(CS)/GPIO0(SCK)/GPIO1(RST)/GPIO9,8,7,6(D0~D3)
- 屏幕到货后确认驱动芯片型号（ST7789 / ST7735 / GC9A01）再选或自研驱动

## 踩过的坑

- **SCK 用的是 GPIO0**，它是 strapping 脚，还被 BOOT 键占用；
  上电瞬间不能被拉低，且按 BOOT 键时屏幕会收到时钟毛刺。
