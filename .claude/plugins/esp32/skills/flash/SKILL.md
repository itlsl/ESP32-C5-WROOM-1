---
name: flash
description: 把编译好的 ESP32-C5 固件烧录到板子上（idf.py flash），包含 USB 串口前置检查、烧录失败诊断（端口找不到、端口被占、下载模式错误）与烧录结果汇报。**只要是烧录固件到开发板，就必须调用本技能，不要自己手敲 idf.py flash / esptool.py / 手动进下载模式。** 本板走芯片自带的 USB Serial/JTAG 直连烧录，不需要 USB-UART 桥接芯片。Use when the ESP32-C5 firmware needs to be written to the board — 触发词：烧录、烧录固件、烧到板子、烧进开发板、flash、下载程序、烧进去、写板子、烧写、程序没跑起来、烧录失败、烧不进去、找不到端口、串口被占、boot模式、把程序下进去。
---

# 烧录 ESP32-C5 程序

## ⛔ 强制入口：烧录必须走本技能

**开发者说「烧录 / 烧进去 / 写板子 / flash / 把程序下进去」时，第一步就调用本技能。**

**禁止**自己手敲 `idf.py flash` / `esptool.py` / 手动按 BOOT-EN 进下载模式去「试一下能不能烧进去」。
原因：

- **串口独占**：monitor 会话还开着就烧录，必然失败。手敲 `idf.py flash` 的人看不到这一步，
  报错是 `could not open /dev/ttyACM0`，很容易误判成「板子坏了」。
- BUSID 是动态的（插拔/换口就变），手敲的人容易照着上次的路径或设备名去找。
- 烧录失败有固定的诊断表（端口找不到 / 端口被占 / BOOT 模式错误 / 下载模式没进），
  手敲一次失败就重试是项目铁律明令禁止的（**不要连续重试超过一次**）。
- **烧录成功判据是 `Hash of data verified.`**，手敲烧录的人常常只看「百分比 100%」就宣布成功。

## 适用场景

把 `/esp32:build` 产出的固件写进 ESP32-C5 板子。

## ESP32-C5 的烧录链路（与 UART 桥接板不同）

本板**只有芯片自带的 USB Serial/JTAG 一个 USB 口**，没有 CH340/CH343 之类的桥接芯片：

```
ESP32-C5 板 ── USB 线 ── Windows ──usbipd── WSL /dev/ttyACM0 ←── idf.py flash
                    │
        USB Serial/JTAG 外设（C5 内置）
```

要点：

| 项 | ESP32-C5 的行为 |
|---|---|
| 设备节点 | `/dev/ttyACM0`（CDC ACM），不是 `/dev/ttyUSB0` |
| 下载模式 | **USB Serial/JTAG 外设自己实现 ROM 下载协议**，esptool 能直接把它切进下载模式 |
| BOOT 键 | **一般不需要按**。若反复连不上，再走下面的「手动进下载模式」 |
| 复位行为 | 芯片复位时 USB 会**断开重连**，esptool 会等重新枚举，属正常现象 |
| bootloader 阶段 | USB Serial/JTAG 在 bootloader 阶段始终开启，所以「程序跑着也烧得进去」 |

> 依据：IDF `esp_driver_usb_serial_jtag/Kconfig` 明确写着
> "it will still be enabled during the bootloader stage, so you can continue to use it to flash the chip in download mode"。

## 铁律

1. **串口是独占资源**——烧录前必须确认没有任何进程持有串口
2. **monitor 会话必须先关**——`esp32-c5-monitor` 会话存在时烧录必然失败
3. **BUSID 绝不写死**，一律动态查
4. **不要擅自用 `--force` / `bind --force` 抢占端口**
5. 烧录失败**不要自动重试超过一次**，先诊断

## 编译环境自检

```bash
[ -n "$IDF_PATH" ] || . ~/esp/esp-idf/export.sh >/dev/null 2>&1
```

## 前置检查（必须全部通过才能烧录）

### 1. 读取项目配置

```bash
[ -n "$IDF_PATH" ] || . ~/esp/esp-idf/export.sh >/dev/null 2>&1

LOCAL_MD=$(for d in "$PWD" "$(dirname "$PWD")" "$(dirname "$(dirname "$PWD")")" \
                     "$(dirname "$(dirname "$(dirname "$PWD")")")"; do
    [ -f "$d/CLAUDE.local.md" ] && { echo "$d/CLAUDE.local.md"; break; }
done)
[ -z "$LOCAL_MD" ] && LOCAL_MD="/home/itlsl/ESP32-C5-WROOM-1/CLAUDE.local.md"

ROOT=$(awk -F'`' '/^\| 项目根 \|/ {print $2; exit}' "$LOCAL_MD")
ESPPORT=$(awk -F'`' '/^\| 串口设备 \|/ {print $2; exit}' "$LOCAL_MD")
export ESPPORT
```

`ROOT` 为空 → 问开发者要项目路径并写回 `CLAUDE.local.md`，再重跑。

### 2. 串口已挂载进 WSL

```bash
ls /dev/ttyACM* 2>/dev/null
```

**没有输出 → 停下，引导开发者执行 `/esp32:uart`**，不要自己烧。

### 3. monitor 会话已关闭

```bash
tmux has-session -t esp32-c5-monitor 2>/dev/null && echo "monitor 会话还在，必须先关"
```

会话存在时，**先关掉它**（开发者明确要求保留才不关）：

```bash
tmux kill-session -t esp32-c5-monitor 2>/dev/null
```

### 4. 没有残留进程占用串口

```bash
fuser -v /dev/ttyACM* 2>&1
```

有输出 → 列出占用的进程，**让开发者确认后再决定是否结束**，不要盲目 kill。

## 烧录

```bash
idf.py -C "$ROOT" flash
```

`flash` 会**自动带上编译**（输出里会看到 `Adding "flash"'s dependency "all"`），所以不需要先单独跑 build。

端口来源：`ESPPORT` 环境变量优先（上面已从 `CLAUDE.local.md` 读出并 export），其次 `idf.py` 自动探测。

## 烧录失败诊断表

| 报错 | 原因 | 处理 |
|---|---|---|
| `No serial ports found. Connect a device, or use '-p PORT' option` | 串口没挂载进 WSL | 引导 `/esp32:uart` |
| `Could not open COM...` / `Failed to connect to ESP32: ... Permission denied` | 端口被占，或不在 dialout 组 | 关 monitor 会话；`id -nG` 查 dialout |
| `Device busy (exported)` | Windows 侧串口工具占着 COM 口 | 引导开发者关闭 MobaXterm / SSCOM / 串口助手，再重试 |
| `Failed to connect to ESP32: No serial data received.` | 板子不在下载模式，或 USB 枚举未完成 | 先手动进下载模式（见下）；也可等 2 秒让 USB 重新枚举后再试 |
| `Wrong boot mode detected (0x13)` | 芯片跑在普通启动模式 | 手动进下载模式 |
| `Invalid head of packet` | 波特率不对 / 线缆接触不良 / 干扰 | 换线、换口；确认 115200 |
| `A fatal error occurred: Failed to connect to ESP32: Timed out waiting for packet header` | USB 复位后枚举慢 | 等 USB 重新枚举后再重试一次；仍失败则手动进下载模式 |

### 手动进下载模式（兜底手段）

原生 USB 直连通常**不需要**这一步。但如果反复连不上，需要开发者手动配合：

1. 按住 **BOOT** 键（IO0）不松
2. 短按一下 **EN** 键（RST）
3. 松开 BOOT 键
4. 立刻重新执行 `idf.py -C "$ROOT" flash`

执行前必须把这一步清楚地告诉开发者，并让他准备好按键。

## 烧录成功判断

成功时输出类似：

```
Writing at 0x00010000... (100 %)
Wrote 123456 bytes
Hash of data verified.
Compressed 12345 bytes to 9876 bytes.
Flash completed in 3 seconds.
```

关键标志是 **`Hash of data verified.`** 和 **`Flash completed`**。
`Hash of data verified` 缺失说明数据校验没过，**不算成功**。

## 汇报格式（必须执行）

| 项 | 结果 |
|---|---|
| 项目根 | 路径 |
| 串口 | `/dev/ttyACM*` |
| 端口占用 | 无 / 已关闭 monitor 会话 |
| 烧录结果 | ✅成功 / ❌失败 |
| 写入 | 写了哪些地址（bootloader 0x2000 / 分区表 0x8000 / app 0x10000） |
| 校验 | `Hash of data verified` 有/无 |
| 错误 | 失败时给出原文 + 上表对应处理方式 |

成功后提醒开发者：可以执行 `/esp32:monitor` 看程序运行日志。

## 注意事项

- 烧录时**板子上的程序正在跑会干扰**，esptool 会先复位再写，这属正常
- 芯片复位时 USB 断开重连，**这是正常现象**，不是故障
- 烧录完成后程序会自动重启运行，不需要额外操作
- 串口挂载状态下 Windows 侧打不开 COM 口是**正常现象**，不是故障
- 反复烧录失败不要连续重试超过一次，先按诊断表定位
