# hello_c5

ESP32-C5 环境验证工程。职责只有一件事：**确认工具链、烧录链路、日志通道、Flash 容量都符合预期**。

- 芯片：ESP32-C5（RISC-V 单核）
- 模组：ESP32-C5-WROOM-1-N4（4MB Flash，无 PSRAM）
- 入口：`main/hello_c5.c`

## 能干什么

1. 烧录一次，确认 **USB 直连烧录**链路通（`Hash of data verified.`）
2. `idf.py monitor` 抓启动 banner，确认 **USB Serial/JTAG 日志**通道通
3. 打印运行时读到的 **Flash 实际容量 / 空闲堆**，与 `sdkconfig` 和 `partitions.csv` 对账
4. 每 5 秒打一条心跳，确认程序持续在跑

## 硬件接线

本板**只有原生 USB 一个口**，没有 UART 桥接：

```
板子 USB 口 ──USB 线── Windows ──usbipd── WSL /dev/ttyACM0
```

- 烧录和日志**共用这一个口**，不能同时占用：monitor 开着时烧录必失败
- 板子上没有 UART 排针，日志只能走 USB Serial/JTAG

## 目录结构

```
hello_c5/
├── CMakeLists.txt        顶层工程声明
├── partitions.csv        分区表：nvs + phy_init + app ~1.9MB + storage ~2.1MB
├── sdkconfig.defaults    团队共享的配置基线（flash 容量 / 控制台 / PSRAM / 分区表）
├── sdkconfig             实际生效的配置（由 sdkconfig.defaults + menuconfig 生成，入库）
└── main/
    ├── CMakeLists.txt    组件注册
    ├── README.md         入口层说明
    └── hello_c5.c        程序入口
```

## 编译烧录

```bash
idf idf.py -C hello_c5 build     # 编译
idf idf.py -C hello_c5 flash     # 编译并烧录
idf idf.py -C hello_c5 monitor   # 看日志（独占串口，前台阻塞）
```

Claude Code 的非交互 shell 里先激活环境：

```bash
. ~/esp/esp-idf/export.sh >/dev/null 2>&1
idf.py -C hello_c5 build
```

## 配置项

| 配置 | 值 | 为什么 |
|---|---|---|
| `CONFIG_IDF_TARGET` | `esp32c5` | 目标芯片 |
| `CONFIG_ESPTOOLPY_FLASHSIZE` | `4MB` | 实测 `Detected size(4096k)`，配置必须与实际一致 |
| `CONFIG_ESPTOOLPY_FLASHMODE` | `DIO` @ 80MHz | ESP-IDF 对 C5 的默认值 |
| `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` | `y` | 板上无 UART 口，日志只能走 USB |
| `CONFIG_SPIRAM` | `n` | 本板 eFuse `PSRAM_CAP=0`，无 PSRAM 芯片；开着会 abort |
| `CONFIG_PARTITION_TABLE_CUSTOM` | `y` | 用本目录的 `partitions.csv` |

改配置后必须 `fullclean` 重编：

```bash
idf idf.py -C hello_c5 fullclean && idf idf.py -C hello_c5 build
```

## 已知限制

- **`sdkconfig` 入库**：它是团队共享的项目配置，提交进 git；跨项目不混用
- **首次编译慢**：要编 RISC-V 工具链与全部组件，几分钟起步
- **monitor 与 flash 互斥**：两者抢同一个 `/dev/ttyACM0`
- **Flash 容量以 banner 为准**：若看到 `Detected size(...) smaller/larger than the size in the binary image header`，说明 `CONFIG_ESPTOOLPY_FLASHSIZE` 与实际容量不符，App 会在 `init_flash` 直接 assert
