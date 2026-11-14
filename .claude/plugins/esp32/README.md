# esp32 — ESP32-C5 开发技能集

ESP32-C5 开发闭环：`build` 编译 → `flash` 烧录 → `monitor` 看日志，
外加 WSL 环境下的 USB 接入与释放。

## 技能

| 技能 | 用途 | 对应命令 |
|---|---|---|
| `/esp32:build` | 编译固件，解读编译错误与分区表剩余空间 | `idf.py build` |
| `/esp32:flash` | 烧录到板子，含前置检查与失败诊断 | `idf.py flash` |
| `/esp32:monitor` | 看运行日志并与之交互（tmux 持久会话） | `idf.py monitor` |
| `/esp32:uart` | 把 ESP32-C5 的 USB 挂载进 WSL（usbipd 透传） | `usbipd bind/attach` |
| `/esp32:release-uart` | 释放 USB 通道，把 COM 口归还 Windows | `usbipd detach` |

## 「连接串口」的标准动作

**任何提到 ESP32-C5 串口的需求，一律先调 `/esp32:uart`，不要自己手敲 `usbipd` / `lsusb` 命令。**
BUSID 三态（`Not shared` → `Shared` → `Attached`）、`Persisted:` 段是历史记录、
attach 是否要提权 —— 这些判断已经固化在 `/esp32:uart` 里了，手搓必漏。

「连接串口」是**两步**，缺一不可：

1. `/esp32:uart` —— 挂载出 `/dev/ttyACM*`
2. `/esp32:monitor` —— 起 tmux 会话，抓启动 banner，确认板子活着

**挂载 ≠ 连上。** 没有 monitor 会话就没有任何日志，开发者要的东西拿不到。
汇报时必须写清 monitor 会话在不在、日志里看到了什么。

## 技能对应表（什么需求调哪个技能）

**这五条是硬规则，不要绕过 skill 直接敲底层命令。**

| 开发者说 | 必须调用 | 禁止自己手敲 |
|----------|----------|--------------|
| 编译 / 构建 / build ESP32 代码 | `/esp32:build` | `idf.py build`、`export.sh`、`cmake`、`ninja` |
| 烧录固件到开发板 | `/esp32:flash` | `idf.py flash`、`esptool.py`、手动按 BOOT-EN |
| 查看 ESP32 开发板日志 | `/esp32:monitor` | `cat /dev/ttyACM0`、前台 `idf.py monitor` |
| 连接 / 挂载 ESP32 串口 | `/esp32:uart` | `usbipd list/bind/attach`、`lsusb` |
| 释放 / 归还 ESP32 串口通道 | `/esp32:release-uart` | `usbipd detach`、`tmux kill-session` |
| **查板子硬件信息**（外存多大 / PSRAM 多大 / 内存还剩多少 / flash 容量 / 芯片型号） | `/esp32:monitor` | `esptool.py flash_id`、查 JEDEC ID 表猜 |

### 硬件信息为什么也走 monitor

flash 实际容量、PSRAM 容量、DRAM 段大小、芯片版本，**bootloader 每次启动都会自己打印**：

```
boot: chip revision: v0.2
boot.esp32c5: SPI Flash Size : 4MB        ← 固件头声明值（配置）
spi_flash: Detected size(4096k)            ← 芯片实际容量（真值）
heap_init: At ... len ... : DRAM / IRAM    ← 内存段
```

走 `/esp32:monitor` 复位抓 banner 即可拿到权威值。
手敲 `esptool.py flash_id` 有两个问题：抢串口、且容易靠 JEDEC ID 表猜错。
**flash 容量必须以 banner 的 `Detected size` 为准。**

## 环境约定

- **ESP-IDF**：v6.1，`IDF_PATH=/home/itlsl/esp/esp-idf`
- **板子**：ESP32-C5-WROOM-1-N4（4MB flash，无 PSRAM），目标芯片 `esp32c5`（RISC-V 单核）
- **USB**：芯片自带 USB Serial/JTAG，**无外接 USB-UART 桥接芯片**
- **串口**：ESP32-C5 插在 Windows 上，靠 `usbipd-win` 透传进 WSL，产出 `/dev/ttyACM0`
- **项目根 / 端口 / 芯片型号**：记录在项目根的 `CLAUDE.local.md`，技能一律从那里读

## ESP32-C5 与 UART 桥接板的关键差异

| | WROOM-32E（UART 桥接） | **ESP32-C5（原生 USB）** |
|---|---|---|
| USB 芯片 | CH340 / CH343 等 | **芯片内置 USB Serial/JTAG** |
| VID:PID | `1a86:7523` 等 | `303a:1001` |
| 设备节点 | `/dev/ttyUSB0` | **`/dev/ttyACM0`**（CDC ACM） |
| 烧录通路 | UART 下载模式，DTR/RTS 自动复位 | **USB ROM 下载协议直连**，一般不用按 BOOT |
| 日志控制台 | UART0（GPIO43/44） | **USB Serial/JTAG**（`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`） |
| 架构 | Xtensa 双核 | **RISC-V 单核** |

## USB 串口独占（最容易踩的坑）

ESP32 的串口同一时刻只能被一个进程持有：

```
Windows 串口工具 ←── COM 口 ──→ WSL /dev/ttyACM0 ←── idf.py monitor / idf.py flash
```

- `monitor` 开着 → `flash` 必失败
- WSL 挂着 → Windows 侧打不开 COM 口（正常现象，不是故障）
- 芯片复位时 USB 会**断开重连**，这属正常现象，不是故障

所以流程是：`/esp32:uart` 挂载 → `/esp32:flash` 烧录 → `/esp32:monitor` 看日志 →
要再烧就 `/esp32:release-uart` 或先关 monitor 会话。

## 与 board-verify（RK3562）的差异

| | board-verify | esp32 |
|---|---|---|
| 串口上跑的是 | Linux shell | 裸机应用，无 shell |
| 会话工具 | picocom | `idf.py monitor` |
| 就绪判据 | shell 提示符 | 复位后出现启动 banner |
| 交互 | 发命令 + 哨兵等回显 | 只有日志流 |

**ESP32 没有 shell**，因此 RK3562 那套「哨兵模式发命令等回显」不适用，
对应的机制是「复位 → 等 `ESP-ROM:esp32c5-` / `boot: ESP32-C5` banner」。
