# audio

音频通路：麦克风 → ES8311 → ESP32（采集），ESP32 → ES8311 → NS4150B → 喇叭（播放）。

## 职责

- 用 `espressif/esp_codec_dev` 托管组件驱动 ES8311（寄存器配置、PGA/ALC、音量曲线）
- 按原理图引脚创建 I2S 全双工通道（ESP32 是主机，ES8311 是从机）
- 控制 NS4150B 功放的使能脚
- 麦克风采集 / 扬声器播放的阻塞式读写

## 对外接口

```c
esp_err_t audio_init(void);
esp_err_t audio_set_enabled(bool enabled);
esp_err_t audio_read(uint8_t *buf, size_t len, size_t *out_read, uint32_t timeout_ms);
esp_err_t audio_write(const uint8_t *buf, size_t len, size_t *out_written, uint32_t timeout_ms);
esp_err_t audio_set_input_volume(int volume);   /* 0~100 → -30dB~+30dB */
esp_err_t audio_set_output_volume(int volume);  /* 0~100 */
```

采样格式固定为 **16kHz / 16bit / 单声道**（`AUDIO_SAMPLE_RATE` 等宏）。
I2S 侧是 **立体声帧**（ES8311 从机模式的硬性要求），单声道在软件里转换。

**麦克风通路状态（2026-11-21）**：硬件缺陷（FB3 把麦克风地接到 +3V3）已修复，
MICN 已接 GND。软件上 `codec_mode` 已从 `WORK_MODE_DAC` 改为 `WORK_MODE_BOTH`，
不再手动写 `REG0E=0x62` 给 ADC/PGA 断电；`audio_set_enabled()` 同时启停 TX/RX。

**当前状态（2026-12-01）**：ES8311 曾一度**完全不应答**（I2C 写、读全部失败，
`I2C_If: Fail to write to dev 30`）。排查过程：

1. I2C 全地址扫描（0x08~0x77）→ 0 个器件应答，但每个地址约 90µs 快速失败
   （若总线被拉死会走 timeout 分支、每个地址耗满 20ms）⇒ **总线电气正常**
2. SDA/SCL 空闲 pad 电平都是高 ⇒ 上拉（R2/R3）正常、总线没被短路
3. GPIO bit-bang 手动时序读 ES8311 地址 0x18 → 依然 NACK ⇒ **不是 IDF 控制器问题**
4. 模组手册核对引脚：pin18 = GPIO27(SCL)、pin27 = GPIO26(SDA)，与 `bsp_pins.h` 一致
5. ES8311 手册核对地址：`0011 00x`（x = CE 脚），网表 `U2.20(CE) → GND` ⇒ 7 位地址 0x18
   ⇒ 驱动用 `0x30 >> 1 = 0x18` 是对的

⇒ 结论：**ES8311 芯片侧的焊接/接触问题**（供电正常）。**重新焊接后完全恢复正常**：
`ES8311 打开成功，16000 Hz / 16 bit / 2 声道`，寄存器快照 `00: 80` `01: 3f`（芯片 ID 正确）。

`app_main` 已改成**音频失败即跳过**（不再 abort）—— 音频是可选外设，
它失败不该让整机反复复位（表现为屏幕一闪一闪）、继电器/Web/模型全不可用。

## 依赖

- `bsp`：I2C 总线句柄、引脚
- `esp_driver_i2s`：I2S 通道
- `espressif/esp_codec_dev`：ES8311 驱动（托管组件，版本 1.6.2）

## 踩过的坑

- **`gpio_get_level()` 读的是 GPIO 的「输入」寄存器，不是输出寄存器**。
  对配成 `GPIO_MODE_OUTPUT` 的脚，它恒返回 0 —— 用它判断「功放 CTRL 有没有拉高」
  会得到**假警报**（本项目就误判过一次，以为功放一直关断）。
  要读真实 pad 电平，必须把脚配成 `GPIO_MODE_INPUT_OUTPUT` 再读。
- **`i2s_new_channel()` 出来的通道还没进 STD 模式**，必须先 `i2s_channel_init_std_mode()`，
  否则后面调 `i2s_channel_reconfig_std_gpio()` 会报
  `i2s_channel_reconfig_std_gpio: This handle is not working in standard mode`（ESP_ERR_INVALID_ARG）。
  之前 `audio_init()` 的 panic 就是这个原因。正确顺序：
  `i2s_new_channel()` → `i2s_channel_init_std_mode(tx)` → `i2s_channel_init_std_mode(rx)`
  → `i2s_channel_reconfig_std_gpio()`（收发配置必须完全一致，驱动才会组成全双工）。
- **ES8311 做从机时恒定输出 I2S 标准格式（每帧左右两个 slot）**，
  所以 I2S 侧必须用 STD **立体声** 帧（16bit × 2 slot，BCLK = 32 × 采样率），
  不能用单声道帧 —— 帧宽对不上会全是噪声。
  对外的 `audio_read/audio_write` 仍是**单声道**语义，由本组件在软件里转换
  （写：复制到 L/R；读：取左声道）。
- **ES8311 的 ADC 数据在右声道**（实测：左声道恒为 0~1，右声道才是有效信号）。
  所以 `audio_read()` 不能固定取左声道 —— 现在会逐块比较左右峰值并带迟滞自动选道
  （差 4 倍才切换），静音段选错了进入有声段也能纠正。
- **ES8311 的 I2C 地址要传 8 位地址**：`ES8311_CODEC_DEFAULT_ADDR` 是 0x30，
  托管组件内部会右移一位得到 7 位地址 0x18（ES8311 的真实 7 位地址）。
- **ESP-IDF v6.1 没有 `i2s_channel_config_std_gpio()`**，只有 `i2s_channel_reconfig_std_gpio()`。
- **`hw_gain.pa_gain` 直接决定 DAC 数字音量，必须按本板实际增益填**。
  原来填 13.0，而本板 NS4150B 的实际增益是 `240k/Rin = 240k/100k = 2.4`（+7.6dB），
  多扣的 13dB 再叠加默认曲线把 vol=80 映射成 -10dB，输出电平比数据手册参考设计
  低约 20dB，人声完全埋在功放/电源噪声底里 → 「听不清」。现改为 `pa_gain = 0`
  且 `codec_dac_voltage = pa_voltage`（两项互相抵消 `20log10(dac/pa)`），
  使「输出音量 100」正好对应 DAC 寄存器 `0xBF = 0dB`。
- **板上的功放增益比数据手册参考设计低 10.5dB**：参考电路用 30K 接到 INP/INN，
  本板用 100K（R4/R5），`A_ID = 240k/Rin` 只有 2.4 而不是 8。
  想要参考设计的增益就得把 R4/R5 换成 30K（改板）。
- **千万不要把 `REG04(DAC_OSR)` 改成 `0x10`**（曾经以为是 bug，实测是坑）。
  esp_codec_dev 在 8k/16k 档写 `0x20`，而芯片默认和 ESP-ADF 都写 `0x10`，看起来像驱动 bug；
  但 2026-11-19 实测：按 ESP-ADF 改成 `0x10` 之后，**1kHz 正弦变成「波波」的敲门声、
  语音完全听不出**，改回 `0x20` 才恢复。手册的 OSR 公式 `OSR = dac_mclk ÷ LRCK ÷ 8`
  = `256 ÷ 8 = 32`，正好是 `0x20` —— 驱动是对的，ESP-ADF 的 `0x10` 只配它自己的时钟组合。
- **`REG44(0x44)` 是数字 MUX，位定义以 Linux 内核驱动 `sound/soc/codecs/es8311.h` 为准**：
  `bit[7] = ADC2DAC_SEL`（把 ADC 输出直接灌进 DAC 输入）、`bit[6:4] = ADCDAT_SEL`
  （ASDOUT 的数据源）。托管组件 `esp_codec_dev` 默认写 `0x58`（ADCDAT_SEL=5），
  `audio_init()` 里显式改回 `0x08`（ADCDAT_SEL=0，录音用）。
  ⚠️ **旧版本这段注释写反了**（说 0x58 是「ASDOUT 右槽塞 DAC 数据」、0x68 是「ASDOUT
  直接输出 DAC 收到的数据」）。2026-11-25 实测：ADCDAT_SEL=5/6 时 **DAC 数据出现在
  ASDOUT 的左槽**，其余档位两槽都不含 DAC 数据；`0x68` 走的是 **DAC 数字输入 →
  ASDOUT 的直通，绕过整个 ADC 调制器** —— 所以用它做的回环证明不了麦克风通路。
- **别在听音测试时开 hex dump**：64KB 录音在 115200 下要灌 128KB 文本、耗时十几秒，
  会把串口占满、拖慢其它任务。`main/app_main.c` 的 `SELFTEST_DUMP_PCM` 默认关。

## 板级自测手段（2026-11-19 加）

`audio.c` 里的 `AUDIO_I2S_TX_LOOPBACK_DIAG` 开关打开后，把 I2S 接收脚指向发送脚 GPIO23
（该脚本来就连在 ES8311 的 DSDIN 上），ESP32 就能把自己发出去的数据读回来。
配合 `main/app_main.c` 里的 hex dump，可以在**不接喇叭、不用示波器、不改硬件**的前提下，
用电脑客观分析「I2S TX → DSDIN」这一段数字链路。

2026-11-19 实测结论（16kHz/16bit 立体声）：

| 检查项 | 结果 |
|---|---|
| 1kHz 正弦峰值 | 8000（= 代码设定值） |
| 1kHz 正弦 RMS | 5657（= 8000/√2，正弦无失真） |
| 基频 Goertzel 幅度 | 1000Hz → 4000（= 8000/2），其余频点 0 |
| 语音段与 `voice_test.pcm` 源文件 | **最长连续 52KB 逐比特完全相同** |
| DC 偏置 | 0 |
| I2S / DMA 报错 | 无 |

第二个开关 `AUDIO_DIAG_CODEC_ECHO`（在 `audio.h`）把 `REG44` 的 `ADCDAT_SEL` 设成 6，
让 ASDOUT 直接输出 **DAC 实际收到的数字数据**，ESP32 从 GPIO12 读回来。
这一步验证的是「ES8311 内部的 I2S 接收 + 字长 + 位对齐」，是 ESP32 自己看不到的那一段。

2026-11-19 实测（阶段B 发恒定平台 0x1000 / 0x4000）：

| 发送 | 回读 | 结论 |
|---|---|---|
| `0x1000` | `0x1001` | 值 **+1 LSB**（误差 0.003%） |
| `0x4000` | `0x4001` | 同上 |

**结论：数字链路从 ESP32 一直到 ES8311 的 DAC 输入都完全正确，故障必然在模拟段
（ES8311 DAC → OUTP/OUTN → 耦合网络 → NS4150B → 喇叭）。**

同时 `audio_dump_regs()` 会把 ES8311 的全部寄存器打出来，可与托管组件 `es8311.c`
系数表以及 ESP-ADF 官方驱动逐位对账；功放 CTRL（GPIO5）实测 pad 电平 = 1，功放确实被使能。

## 硬件缺陷（需要改板，2026-11-18 定位，2026-11-19 修正）

1. ~~**SPK 电路的隔直电容 C17/C18 必须拆掉，喇叭直连 VoP/VON**~~ —— **这条结论是错的，已推翻。**
   按网表（`hardware/Netlist_Schematic1_2026-11-14.tel`）逐节点核对：
   `C17.1 = FPC1.2 = U3.5(VON)`、`C17.2 = GND`；`C18.2 = FPC1.1 = U3.8(VoP)`、`C18.1 = GND`。
   **C17/C18 是对地旁路电容，不在喇叭信号通路里**，与 NS4150B 数据手册 9.11 节
   「磁珠与电容」推荐接法（每个输出对地各挂 1nF）完全一致，**不要拆**。
   之前那句「16kHz 音频被衰减 74dB」是把它们当成串联隔直电容算出来的，
   而旁路电容不衰减喇叭上的差模音频。喇叭本来就是直连 VoP/VON 的（BTL 输出）。
2. **麦克风的地被接到了 +3V3**：ZTS6216 的 pin2/pin3（两个 GND 脚）经 FB3 接 **+3V3** 而不是 GND
   （网表 `'+3V3' ; ... FB3.1 ...` + `MICN ; ... FB3.2 MIC1.2 MIC1.3`）。
   后果：麦克风 VDD 与 GND 都是 3.3V，**两端 0V，麦克风完全不工作**；
   ES8311 的 MIC1N 节点被顶到 3.3V，ADC 输入过驱动。
   2026-11-19 实测印证：ADC 左右声道峰值恒为 1~2 LSB（等于浮空噪声），录不到任何声音。
   **正解：断开 FB3，把 MICN 节点接到 GND。**
   **2026-11-21：硬件已按此修复，麦克风通路开始启用。**
3. **3.3V 轨只有 500mA**（U4 = SY8089A1AAC 降压，USB VBUS 经 1.5A 保险丝供电），
   ESP32-C5 开 WiFi 就接近上限，音频/背光/继电器都叠在上面 → 必须外接电源。

## 麦克风通路对照诊断（2026-11-25）

`audio_diag_mic_probe()` 重写成 F0~F9 共十组对照实验，一次启动跑完，
每组都有硬判据（输出峰值/RMS/DC/过零率/**不同取值个数**/幅度直方图）。
「不同取值个数」是核心指标：只有 1 个说明 ADC 输出是常量（通路没在采样），
而不是「声音太小」。

### 三轮实测的结论

| # | 实验 | 结果 | 排除了什么 |
|---|---|---|---|
| F0 | 关键寄存器实测值 | REG0D=0x02（VMID 正常工作）、REG0E=0x02（PGA+调制器都开）、REG09=0A=0x0C（字长 16bit、I2S）、REG16=0x02（ADC_SCALE 档位 2 = 12dB）、REG18=REG19=REG1A=0x00 | 寄存器配置 |
| F5 | ALC/自动静音/噪声门开关对比 | 两档读数完全一样 —— 这三项**上电默认就是关的**，不是元凶 | ALC、噪声门、自动静音 |
| F3 | LINSEL 扫 4 档 | 输出纹丝不动（恒定 +1/-2） | 输入选择 |
| F4 | PGAGAIN 扫 11 档（写后读回逐档确认写入成功） | 输出纹丝不动 | PGA 增益 |
| F7 | **ESP32 侧 I2S 自环**（RX 脚切到 GPIO23，灌斜坡） | 槽0/槽1 相邻差合法 **95.9%**、幅度跨度 **32752**，读回 18016,18016/18032,18032（差值正好 +16） | **ESP32 的 I2S RX 通路完全正常**：采样点、位宽、声道顺序、DMA 都没问题 |
| F8 | REG44 全扫 16 档（灌斜坡） | 只有 ADCDAT_SEL=5/6 时槽0 有 DAC 数据（跨度 8192/16384），其余档位两槽跨度均为 0；**ADCDAT_SEL=4 + bit7(ADC2DAC_SEL)=`0xC8` 时左槽仍恒定** | **ES8311 的 ADC 本身就没有任何输出** —— 绕过了 MUX 路由的怀疑 |
| F9 | MCLK 源切换（外部 256Fs ↔ 内部由 BCLK 生成） | 两种配置读数完全一样 | MCLK 源（寄存器层面） |

### 由此得到的结论

1. **问题不在 ESP32 侧**（F7 自环通过），**不在 ALC/噪声门/PGA/LINSEL/MUX 路由**。
2. **ES8311 的 ADC 输出恒定**：正常录音配置（REG44=0x08）下，ASDOUT 左槽恒 `+1`、
   右槽恒 `-2`，16000 个样本逐比特相同（录音 dump 出来是 `feff` 重复）。
   连 `ADC2DAC_SEL` 回环都测不到 ADC 数据 ⇒ **不是路由问题，是 ADC 确实没输出**。
3. **最强假设：MIC1P/MIC1N 那一侧开路或虚焊，PGA 输入浮空** ——
   这能同时解释「ADC 恒定」和「改 PGA 增益纹丝不动」（浮空输入放大 45dB 也是 0）。
   判据：万用表量 ES8311 pin17(MIC1N)/pin18(MIC1P) 对 GND，**都应 ≈1.66V**（内部偏置到 VMID）；
   量到 0V 说明该线开路。同时量麦克风输出脚 MICP 对 GND 应 ≈1.65V。

### 踩过的坑

- **不能用「读回值 == 发送值」判 DAC 直通**：写与读之间有 DMA 延迟，读到的往往是前几轮
  写进去的，相位对不上。第一轮 F7/F8 因此全部误判成 0%。
  **相位无关的判据是「相邻样本差值恒为 +16」和「幅度跨度 ≈ 32752」**。
- **PCNT 的 `high_limit` 硬件上限是 32767**：填 65000 配置直接失效、计出来全是 0。
  真正要靠 `pcnt_unit_config_t.flags.accum_count = 1` —— 溢出时累加而不是清零。
- **`esp_codec_dev_set_in_gain()` 是对的**（曾误判为 bug）：它把 dB 值除以每档 6dB
  换算成 `ADC_SCALE` 的档位号，`set_in_gain(12.0)` → 写 REG16=0x02 → 12dB。
- **PCNT 数 MCLK 会偏大**（实测 7181818 vs 期望 4096000，偏高 1.75 倍）：
  MCLK 是最高频的线，引脚振铃被当成额外沿。**权威值是 IDF 初始化时 `I2S_IF` 打的
  INFO 日志**（`sample_rate_hz: 16000, mclk_multiple: 256`）。
- **C5 的 I2S0 做全双工时，RX 会被驱动从 master 切成 slave**
  （`i2s_common: the rx channel on I2S0 is switched from master to slave for full-duplex mode`），
  并伴随两条 `i2s_channel_disable: the channel has not been enabled yet` 的 ERROR（无害）。

### 第四~六轮：软件侧穷尽后的结论（2026-11-25）

| # | 实验 | 结果 | 排除了 |
|---|---|---|---|
| H8 | 读芯片 ID | `REGFD=0x83`、`REGFE=0x11` ✓ | 确认对面确实是 ES8311 |
| H1 | 扫 ADC 数字音量 `REG17`（6 档） | 全部恒定 +1/-2 | ADC 音量/静音位 |
| H2 | 扫串行输出端口 `REG0A`（16/18/20/24/32 bit + 静音位 + bit7，8 档） | **全部恒定 +1/-2** | **输出字宽/格式/静音位** |
| H3 | 完整重配 ES8311（`use_mclk` 外部/内部两版，抄驱动 open()+start() 序列） | 两种都恒定 | 初始化序列、MCLK 源 |
| H4 | 读时钟管理寄存器 `REG01~REG08` | 各种配置下**一个 bit 都没变** | —— |
| J1 | 用 I2S RX 直接采样 GPIO25(MCLK)/GPIO11(BCLK)/GPIO24(LRCK) | MCLK 读到精确 0（4.096MHz÷16kHz=256 整除，每次采样都落在 MCLK 同一相位 → 说明 MCLK **确实在输出**）；BCLK/LRCK 恒定是 RX 自采样的必然结果 | —— |
| J4 | 扫 I2S `mclk_multiple` 256/384/512 | 三种比例**读数完全相同** | MCLK/LRCK 比例 |
| K1 | 注入测试基线 | 见下 | —— |

**关键推论**：改 `REG0A` 的输出字长（16→24→32 bit）后 ASDOUT 读数**纹丝不动** ——
如果 ES8311 的 ADC 一直在输出数据，字宽一改读到的必然是「错位的、变化的」数据。
所以 **ASDOUT 上根本没有数据流，只有一个固定的数字 pattern**。

**而寄存器（走 I2C，独立时钟）一切正常** —— 这个组合只有一种解释：
**ES8311 的模拟部分没有电**（AVDD 缺失）导致 ADC 无参考、无偏置，
数字部分照常工作但串行输出只能吐固定 pattern。
这能同时解释：寄存器全对、ADC 无输出、改任何 ADC 寄存器都无效、
以及 DAC **数字**直通能通（它不经过 DAC 的模拟部分）。

#### 待验证的测点（都用 0805 大元件，万用表表笔直接夹）

| 测点 | 期望 | 不对说明 |
|---|---|---|
| **FB2 两端**（= ES8311 pin11 AVDD 对 GND） | **3.3V** | 0V → FB2 虚焊/断路 → **模拟部分没电** |
| **C6 两端**（= pin16 VMID 对 GND） | ≈1.66V | 0V → 模拟基准没起来 |
| **C7 两端**（= pin15 ADCVREF 对 GND） | ≈1.66V | 0V → **ADC 没有参考电压** |
| **C8 两端**（= pin14 DACVREF 对 GND） | ≈1.66V | 0V → DAC 基准也没了 |
| **FB1 两端**（= pin3/4 PVDD/DVDD 对 GND） | 3.3V | 0V → 数字部分也没电（与「寄存器正常」矛盾，可排除） |
| C4 两端（MICP ↔ MIC1P） | 两端都 ≈1.65V（差值 ≈0） | 一端 0V → PGA 输入开路 / C4 开路 |
| C5 两端（MICN ↔ MIC1N） | 两端都 ≈1.65V | 同上 |
| 麦克风输出脚 MICP 对 GND | ≈1.65V | 0V/3.3V → 麦克风器件没工作 |
| **GPIO12 (ASDOUT) 对 GND，AC 档** | 几十~几百 mV | ≈0 → ES8311 确实没在输出数据流 |

#### K1 注入测试（`diag_k1_inject_test`）

唯一能把「ES8311 的 ADC 通路」和「麦克风器件/线路」一刀切开的实验：

- **GPIO4（= CN1.2，2.54mm 排针，好插）**用 LEDC 输出 **1kHz 方波**
  （`LEDC_TIMER_2`/`LEDC_CHANNEL_2`，XTAL 40MHz 分频，避开背光占用的 TIMER_0）
  —— ⚠️ **不要用 GPIO5**：那是功放 CTRL 脚，方波驱动它会让功放不停开关，
  而本板 3.3V 轨只有 500mA 余量（WiFi 还在跑），**实测就是因此把 USB 整条链路搞掉过**
- 从 CN1.2 拉一根线（串 1kΩ）到 **C4 的任一端**
  —— 麦克风**不用拆**，MEMS 麦输出阻抗只有 100Ω，注入信号只被衰减到约 70%
- 注入点有两档，轮流测：
  - **MICP 端**（量到 0.61V 的那端）→ 测「麦克风 + C4 + ES8311」整条
  - **MIC1P 端**（量到 1.63V 的那端）→ **绕过麦克风和 C4**，只测 ES8311 自身

  | MICP 注入 | MIC1P 注入 | 结论 |
  |---|---|---|
  | 采到 | 采到 | ES8311 完好 → 麦克风 / C4 / 供电问题 |
  | 采不到 | **采到** | **C4 虚焊开路** → 修 C4，不用换芯片 |
  | 采不到 | 采不到 | ES8311 侧还有问题 |
- 测试期间 PGA 临时降到 0dB、关掉 ALC/噪声门
- **判据：过零率**。1kHz 信号每周期过零两次 → 过零率应 ≈2000 Hz；
  恒定信号是 0 Hz
  - 采到 1kHz → ADC 通路是活的，问题在麦克风器件/地线/C4
  - 仍然 0 Hz → **ES8311 的 ADC 通路本身是死的**，与麦克风无关

### 万用表实测（2026-11-25）—— 故障已缩到麦克风器件一侧

| 测点 | 实测 | 判读 |
|---|---|---|
| FB2 两端（ES8311 AVDD 对地） | 3.32V | ✅ 模拟部分有电（**「AVDD 缺电」的假设被否掉**） |
| C6 两端（VMID 对地） | 1.62V | ✅ 模拟基准正常 |
| C4 芯片端（MIC1P） | 1.63V | ✅ PGA 输入级有内部偏置，活着 |
| C5 芯片端（MIC1N） | 1.63V | ✅ |
| C5 另一端（MICN，麦克风地） | 0V | ✅ 麦克风地已接 GND |
| **C4 麦克风端（MICP，麦克风输出）** | **0.61V** | ⚠️ **异常**：ZTS6216 供电 3.3V 时输出偏置应 ≈1.65V（≈VDD/2） |
| C7 两端（ADCVREF） | 2.78V | ⚠️ 偏高（预期 ≈ AVDD/2 = 1.66V），待确认 C7 是否焊好 |
| C8 两端（DACVREF） | 2.80V | ⚠️ 同上 |
| FB1 两端（PVDD/DVDD） | 3.31V | ✅ |

**差分通路分析（说明信号通路本身是通的）**：

```
MIC1P = 1.63V（ES8311 内部偏置，经 C4 隔直）+ 麦克风的交流
MIC1N = 1.63V（ES8311 内部偏置，经 C5 隔直）+ 0（MICN 接地）
差分   = 麦克风的交流
```

所以 **只要麦克风能发出交流，ADC 就该采到**。观测到的「ASDOUT 恒定 +1/-2、连 1 LSB 抖动都没有」
= 差分恒为 0 = **麦克风没有交流输出** ⇒ 指向麦克风器件本身 / 它的供电 / 它的焊接。

**ZTS6216 规格（用于核对）**：Pin1=OUT、Pin2/GND、Pin3=GND、Pin4=VDD（与网表一致）；
供电 1.5~3.6V；**输出直流偏置 ≈ VDD/2**（VDD=1.5V 时典型 0.9V）；**输出阻抗 100Ω @1kHz**；
灵敏度 -38dBV/Pa；SNR 65dB(A)。pin2/pin3 两个地脚都必须可靠接地。

**待补测**：MIC1 pin4（VDD）对 GND 是否 3.3V（FB4 是否虚焊）、pin2/pin3 各自是否都接地。
