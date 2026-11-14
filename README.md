# ESP32-C5-WROOM-1

ESP32 嵌入式固件开发仓库。仓库内可并存多个**相互独立**的 ESP-IDF 项目，每个项目自带 CMake 工程结构、`sdkconfig`、分区表和 `build/`，互不共享构建产物。

- 技术栈：ESP-IDF v6.1、C / FreeRTOS / CMake
- 模组：**ESP32-C5-WROOM-1-N4**（4MB Flash，**无 PSRAM**）
- 芯片：ESP32-C5（**RISC-V 单核**，目标 `esp32c5`）
- USB：**芯片自带 USB Serial/JTAG**，无外接 USB-UART 桥接芯片，设备节点 `/dev/ttyACM0`

## 项目清单

| 项目 | 路径 | 说明 |
|------|------|------|
| hello_c5 | [`hello_c5/`](hello_c5/) | 环境验证工程：USB Serial/JTAG 日志 + PSRAM/Flash 容量探测。详见 [子项目 README](hello_c5/README.md) |

新增项目：用 `idf idf.py create-project <name>` 在仓库根初始化，再 `idf idf.py -C <name> set-target esp32c5`，然后在上表登记一行。

## 环境与命令

ESP-IDF 装在 `~/esp/esp-idf`（**不入 git**），v6.1 已包含 `esp32c5` target。

```bash
# 交互式终端：先激活环境
idf
idf idf.py <命令>

# Claude Code 的非交互 shell / tmux：先 source 导出脚本
. ~/esp/esp-idf/export.sh >/dev/null 2>&1
idf.py -C <项目路径> build
```

常用命令（`-C` 指定项目根，不依赖当前工作目录）：

```bash
idf.py -C <项目> build      # 编译
idf.py -C <项目> flash      # 编译并烧录
idf.py -C <项目> monitor    # 看日志（独占串口，前台阻塞）
idf.py -C <项目> fullclean  # 清干净重编（改了 sdkconfig 后建议执行）
```

串口挂载（板子插在 Windows 上，WSL 默认看不到 USB）、烧录诊断等硬件操作细节，见项目级插件 `.claude/plugins/esp32/` 里的技能：`esp32:uart` / `esp32:build` / `esp32:flash` / `esp32:monitor` / `esp32:release-uart`。

## USB 链路（本板与常见的 UART 桥接板不同）

```
ESP32-C5 板 ──USB线── Windows ──usbipd── WSL /dev/ttyACM0 ←── idf.py flash / monitor
                  │
        芯片内置 USB Serial/JTAG（C5 自带，VID:PID 303a:1001）
```

- 设备节点是 **`/dev/ttyACM0`**（CDC ACM），不是 `/dev/ttyUSB0`
- 烧录走 **USB ROM 下载协议直连**，一般**不用按 BOOT 键**
- 日志控制台走 USB Serial/JTAG（`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`），
  板上没有 UART 口，所以日志只能从这里出

## 仓库约定

- `CLAUDE.md` 是本仓库给 Claude Code 的行为准则与项目说明，**会话中不编辑它**；本机相关的信息（串口路径、活动项目）写进不入 git 的 `CLAUDE.local.md`。
- 团队共享知识放 `memory/`（git 跟踪）：`memory/decisions.md` 记架构决策及理由，`memory/gotchas.md` 记踩坑与已知问题。
- 每个子项目各有一份 `sdkconfig` 与分区表，是**团队共享的项目配置**，提交进 git，不跨项目混用。
- 提交保持小而聚焦，一个提交只关注一件事；**绝不直接推送到 master**，先开功能分支，确认后再合并。
- **绝不提交 .env、凭据或密钥**，也绝不读取、输出或记录 API key、私钥、token、助记词。
- 提交前必须编译通过；硬件在环测试（pytest-embedded）非必跑项。
