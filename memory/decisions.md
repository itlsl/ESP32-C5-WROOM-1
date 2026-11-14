# 架构决策

条目格式：`日期 — 决策 —— 理由`。一行一条。

- 2026-11-14 — 新增智能体终端子项目 `agent_terminal/`（自研板「ESP32-C5-小智智能研发板」）—— 开发者指定项目名，目录名即项目名
- 2026-11-14 — 音频驱动用乐鑫托管组件 `espressif/esp_codec_dev`（1.6.2）—— 官方维护、含 ES8311 的 PGA/ALC/音量曲线，比自研寄存器驱动稳
- 2026-11-14 — 智能体后端先走 WebSocket，net 层留传输抽象以便后期换 MQTT —— 开发者拍板「先做方法一」
- 2026-11-14 — 引脚表按「模组管脚号 → 数据手册表 3-1 → GPIO」推导并集中在 `components/bsp/include/bsp_pins.h` —— 网表只给模管脚号，且板载 LED 与屏背光共用 GPIO2 这类事实必须有个单一出处

- 2026-11-14 — 仓库按「一板一仓、每个子项目独立 ESP-IDF 工程」组织 —— 沿用 ESP32-WROOM-32E 的架构，芯片/内存配置互不干扰
- 2026-11-14 — 目标芯片定为 `esp32c5` —— ESP32-C5（RISC-V 单核），开发者指定
- 2026-11-14 — Flash 配置 `CONFIG_ESPTOOLPY_FLASHSIZE_4MB` —— **以 bootloader 实测 `Detected size(4096k)` 为准**，不采信型号描述（型号说的是 N16R8）
- 2026-11-14 — `CONFIG_SPIRAM=n` —— eFuse `PSRAM_CAP=0`/`PSRAM_VENDOR=0`，模组无 PSRAM 芯片；开着会在 `cpu_start` 阶段 abort
- 2026-11-14 — 分区表按 4MB 重排：nvs 24KB + phy_init 4KB + app ~1.9MB + storage ~2.1MB —— 4MB Flash 全量利用，app 段够用
- 2026-11-14 — 控制台主通道选 USB Serial/JTAG（`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`） —— 板上只有原生 USB 一个口，没有 UART 桥，日志只能从这里出
- 2026-11-14 — 技能集按 ESP32-WROOM-32E 的 `.claude/plugins/esp32/` 复制后改写 USB 通路 —— 保持两板工作流一致
- 2026-11-14 — `CLAUDE.local.md` 加入 `.gitignore` —— 文档明确写了「该文件不入 git」，与 ESP32-WROOM-32E 仓库的实际做法不一致，本仓按文档意图执行
- 2026-11-14 — 复位进 App 用 monitor 的 `Ctrl+T Ctrl+R`（USB 复位，banner 显示 `rst:0x15 (USB_UART_HPSYS)`）—— 自写 DTR/RTS 脚本极性易错，不如用现成实现
- 2026-11-14 — 工具链安装改用 `aria2c -x16 -s16` 预下载到 `~/.espressif/dist/` —— `idf_tools.py` 直连 GitHub 单连接限速且会中途断流（实测断在 170MB/376MB）；`idf_tools.py` 会复用本地文件并校验 sha256
- 2026-11-14 — 本仓插件市场名定为 **`esp32-c5`**（插件名仍为 `esp32`）—— 全局同名市场只有一个槽位，与 ESP32-WROOM-32E 的 `esp32` 撞名会导致互相覆盖 —— 命令前缀不变，仍是 `/esp32:build` 等五个技能
- 2026-11-14 — 插件启用用 `claude plugin install esp32@esp32-c5 --scope project` —— 项目级启用，作用域绑到本仓库路径 —— 与另一个板互不干扰
