# 踩坑与已知问题

条目格式：`日期 — 现象 —— 原因 —— 处理`。一行一条。

- 2026-11-14 — 板子实际是 **N4（4MB Flash、无 PSRAM）**，不是 N16R8 —— bootloader 探测 `Detected size(4096k)` + eFuse `PSRAM_CAP=0`/`FLASH_CAP=1` —— Flash 配置改 4MB，`CONFIG_SPIRAM=n`
- 2026-11-14 — 开着 `CONFIG_SPIRAM=y` 时 App 起不来 —— 无 PSRAM 芯片，`quad_psram: PSRAM chip is not connected` → `cpu_start: Failed to init external RAM!` → abort，**进不到 app_main** —— 无 PSRAM 的板必须 `CONFIG_SPIRAM=n`
- 2026-11-14 — Flash 容量配错时 App 死在 `init_flash` —— 配 16MB 但实际 4MB → `Detected size(4096k) smaller than the size in the binary image header(16384k). Probe failed.` → assert —— 容量必须与 `Detected size` 一致
- 2026-11-14 — **串口「读不到东西」十有八九是端口被抢** —— 同一时刻只能有一个进程持有 `/dev/ttyACM0`，后台抓取脚本和前台读取会互相偷数据（esptool 报 "multiple access on port"）—— 排查前先 `fuser -v /dev/ttyACM*` 确认没有别的读者
- 2026-11-14 — DTR/RTS 复位是**能用的** —— monitor 的 `Ctrl+T Ctrl+R` 复位后 banner 显示 `rst:0x15 (USB_UART_HPSYS)` —— 自写复位脚本的极性/时序容易写错，用 monitor 的现成实现更稳
- 2026-11-14 — ESP32-C5 在 Linux 下是 `/dev/ttyACM0` 而不是 `/dev/ttyUSB0` —— 内置 USB Serial/JTAG 枚举成 CDC ACM —— 技能里的节点查找一律用 `/dev/ttyACM*`
- 2026-11-14 — 芯片复位时 USB 会断开重连，`/dev/ttyACM0` 节点会消失 —— 复位后 USB 重新枚举 —— 复位后要重新 `usbipd attach` 才能拿到节点
- 2026-11-14 — ESP32-C5 的 bootloader 日志走 USB，App 日志也走 USB —— `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` —— ROM 阶段的日志在 UART 上看不到，只能靠 App 侧确认
- 2026-11-14 — `esp32c5` 的 PSRAM 只有四线模式可选 —— IDF v6.1 `esp_psram/esp32c5/Kconfig.spiram` 的 choice 里只有 `SPIRAM_MODE_QUAD` —— 别去找八线选项
- 2026-11-14 — IDF v6.1 里 `idf.py create` 改名 `idf.py create-project`，且没有 `--set-target` —— v6.1 CLI 变更 —— 先 create-project 再单独 `set-target`
- 2026-11-14 — IDF v6.1 里 `esp_flash` 组件被并入 `spi_flash` —— v6.x 组件重构 —— `REQUIRES esp_flash` 会报 "component could not be found"，改 `REQUIRES spi_flash`
- 2026-11-14 — 首次编译 C5 工程慢 —— 要编 RISC-V 工具链与全部组件 —— 几分钟起步，不要中途打断
- 2026-11-14 — `idf_tools.py` 从 GitHub 下工具链很慢且会中途断流 —— 直连 GitHub release 单连接限速 —— 用 `aria2c -x16 -s16` 下到 `~/.espressif/dist/<包名>`，`idf_tools.py` 会复用并校验 sha256
- 2026-11-14 — **Claude Code 插件的「市场注册」是全局的、「插件启用」才是项目级的** —— 市场注册进全局 `~/.claude/plugins/known_marketplaces.json`（**按市场名**做 key），启用记录在 `installed_plugins.json`（**按项目路径**）—— 目录型插件运行时直接读源目录，但同名市场全局只有**一个槽位**
- 2026-11-14 — 两个项目都用 `esp32` 这个市场名会互相覆盖 —— CLI 明确提示 "Marketplace 'esp32' was already added from dir:X and now points at dir:Y" —— 本仓市场改名为 **`esp32-c5`**，插件名仍是 `esp32`（命令前缀不变，仍是 `/esp32:build`）
- 2026-11-14 — 项目级 `settings.json` 里声明的 `extraKnownMarketplaces` **同名时不会新建槽位** —— 只会把全局那个同名槽位改指向新路径 —— 所以光改 settings.json 不够，还要 `claude plugin marketplace add` + `claude plugin install --scope project`
- 2026-11-14 — 目录型插件的缓存是**真实副本**不是链接 —— `~/.claude/plugins/cache/<市场名>/<插件名>/<版本>/` —— 市场路径改了之后缓存不会自动刷新，需卸载重装
- 2026-11-14 — 串口/编译/烧录/看日志一律走 `.claude/plugins/esp32/` 的技能（`/esp32:uart` `/esp32:build` `/esp32:flash` `/esp32:monitor`）—— 开发者明确要求，禁止凭记忆手敲 `idf.py` / `export.sh` / `usbipd` / `tmux` —— 技能里固化了前置检查与成功判据（`Hash of data verified.`），手敲会漏
- 2026-11-17 — **WiFi 启动时串口一直断开** —— `esp_wifi_start()` 的射频校准电流尖峰触发棕断（复位原因 9）→ USB 重新枚举 —— 用带供电的 USB HUB / 独立 5V 电源；软件侧 10dBm + modem sleep + 启动错开刷屏
- 2026-11-17 — **`esp_wifi_set_config` 的 SSID 是 32 字节定长** —— 用 `snprintf` 写会触发 `-Werror=format-truncation` —— 改用 `memcpy` + 显式长度截断
- 2026-11-17 — **配网提交后 HTTP 响应为空** —— 处理函数里立刻 `esp_wifi_disconnect()`，TCP 跟着断开，响应没发出去 —— 延时 500ms 再用定时器切换凭据
- 2026-11-18 — **`i2s_new_channel()` 出来的通道不在 STD 模式** —— 直接调 `i2s_channel_reconfig_std_gpio()` 报 "This handle is not working in standard mode"（ESP_ERR_INVALID_ARG），`audio_init()` 直接 panic —— 先 `i2s_channel_init_std_mode(tx/rx)` 再 reconfig
- 2026-11-18 — **ES8311 做从机时恒定输出 I2S 标准格式（左右两个 slot）** —— I2S 侧必须用 STD **立体声** 帧（16bit×2 slot，BCLK=32×fs），用单声道帧会全是噪声 —— 单声道在软件里转换
- 2026-11-18 — **板子 I2S 收发在网表上是反的** —— net 名 `DOUT` 接的是 ES8311 的 **ASDOUT(ADC 输出)**、`DIN` 接的是 **DSDIN(DAC 输入)**，芯片发送脚怼在 codec 输出脚上 → 输出对打 → 播放时电流脉冲把 3.3V 拉塌成棕断 + 喇叭「哒哒」咔哒声 —— `bsp_pins.h` 里把 DOUT/DIN 的 GPIO 对调（GPIO23↔GPIO12）
- 2026-11-18 — **麦克风的 GND 被接到 +3V3** —— ZTS6216 的 pin2/pin3 两个 GND 脚经 FB3 接 +3V3 而非 GND —— 麦克风不工作、ES8311 的 MIC1N 被顶到 3.3V 导致 ADC 恒定饱和（实测静音恒为 1）—— 断开 FB3，MICN 接 GND
- 2026-11-18 — **NS4150B 是 filterless D 类，输出与喇叭之间不该有串联电容** —— 输出是 400kHz ±5V 的 PWM，喇叭必须直连 VoP/VON —— 板上串了 C17/C18，取值是死结：I = C·f·V，1nF → 音频被衰减 74dB（听不清）+ 功放正常；1µF → 2A 充电电流 → 过流保护 → 完全没声 —— **正解：拆掉 C17/C18（或换 0Ω）**；注意别动 C16（Bypass 脚的 1µF，数据手册要求必须装）
- 2026-11-18 — **别想当然给 D 类功放补 LC 滤波** —— NS4150B 本身就是 filterless，输出直连喇叭是设计如此；先查数据手册确认，再判断电路对错
- 2026-11-18 — **麦克风的地被接到 +3V3** —— ZTS6216 的 pin2/pin3 两个 GND 脚经 FB3 接 +3V3 而非 GND —— 麦克风不工作、ES8311 的 MIC1N 被顶到 3.3V 导致 ADC 恒定饱和（实测静音恒为 1）—— 断开 FB3，MICN 接 GND
- 2026-11-18 — **C5 芯片进下载模式不一定是 BOOT 键** —— GPIO26/27/28 三个 strapping 脚里任一被拉低都可能进下载模式；本板 GPIO26/27 是 I2C、GPIO28 是 BOOT 键 —— 芯片停在 "waiting for download" 时先量 GPIO28，必要时**同时断掉 USB 和外接电源**做真断电复位（只拔 USB 不算，外接电源还在供电）
