/**
 * @file display.c
 * @brief 显示屏实现：ST77916 面板驱动（QSPI 接口）+ 分块刷屏。
 *
 * 面板模组的 FPC 上没有 DC 脚（FPC3.11 是 NC），命令与数据靠 QSPI 的
 * 特殊 opcode 区分，所以用乐鑫驱动组件的 QSPI 模式（dc_gpio_num = -1）。
 *
 * 板上没有 PSRAM，可用堆只有 243KB，装不下 360×360×2B = 259KB 的整屏
 * 缓冲，所有绘制都按 LCD_BLOCK_ROWS 行分块流式刷。
 */
#include "display.h"

#include <string.h>

#include "bsp.h"
#include "bsp_pins.h"
#include "display_img.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77916.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "st77916_init.h"

static const char *TAG = "display";

/* 设置面板地址窗口（CASET/RASET），见函数实现处的说明 */
static void set_window(int nbytes, uint16_t x0, uint16_t x1, uint16_t y0, uint16_t y1);

/* C5 上 SPI1_HOST 被 flash(MSPI) 占用，屏幕只能用 SPI2_HOST（即 FSPI） */
#define LCD_HOST SPI2_HOST
#define LCD_PCLK_HZ (10 * 1000 * 1000) /* 10MHz：FPC 走线较长，40MHz 四线 QSPI 信号完整性存疑 */

/* 刷屏缓冲大小。
 *
 * ⚠️ 刷屏必须**一笔发完**（一次 tx_color 传完，中间不切成多笔 SPI 传输）。
 * 原因：C5 的 SPI 单笔上限是 256KB，而 io 层按 `.max_transfer_sz` 切分每一笔；
 * 每笔的边界处会错开 1 个像素 —— 累积起来就是"画面整体偏上 + 左边几条阶梯细线"。
 *
 * 整屏图 360×360×2B = 259200 字节 < 262143（硬件上限），**刚好能一笔发完**。
 * 这块 253KB 的 SRAM 不常驻：刷屏时临时申请、刷完立刻释放，
 * 所以平时堆是空的，WiFi / 音频都有地方放。
 *
 * 下面的 s_buf 只服务 fill_rect 这类小面积绘制（分块即可，错位看不出来）。
 */
#define LCD_BLOCK_ROWS 20
#define LCD_BUF_PIXELS (DISPLAY_WIDTH * LCD_BLOCK_ROWS)
#define LCD_IMG_PIXELS (DISPLAY_IMG_WIDTH * DISPLAY_IMG_HEIGHT)

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static uint16_t *s_buf;

/* 颜色传输完成信号量。
 *
 * esp_lcd_panel_io_tx_color() 内部是 spi_device_queue_trans() **异步排队**，
 * 函数返回时 DMA 可能还在读调用方的缓冲。分块刷屏时如果立刻用同一块 s_buf
 * 准备下一块，上一块还在传输的像素就会被踩坏 —— 这就是之前块边界细横线的根因。
 * 每笔颜色传输结束后由 lcd_trans_done() 给信号量，调用方等它再复用缓冲。
 */
static SemaphoreHandle_t s_color_done;

/* 临时排查：接口模式扫描。
 *
 * 屏模组图纸 NOTE 写的是「Interface: 4Wire SPI」，但市售同款 16P 模组又普遍标 QSPI，
 * 而我们手上一路按 QSPI 驱动（命令单线走 MOSI=data0，像素数据四线 quad），
 * 结果只有背光没有图像 —— 说明命令多半没被面板接受。
 * 所以这里把接口模式、数据线序、接线角色全部扫一遍：
 *   阶段 1：QSPI，4 根数据线的全部 24 种排列
 *   阶段 2：4 线 SPI，DC/MOSI 在 4 根线上的全部 12 种有序组合
 *   阶段 3：寄存器回读，看面板到底有没有应答
 *   阶段 4：其他接线场景（CS↔SCK 互换、RST↔数据线互换），排查 PCB 布局错位
 * 每种组合都会刷一张测试图并停留几秒，屏幕上出现图案就说明那一组是对的。
 */
#define SWEEP_HOLD_MS 2500 /* 每种组合停留时间 */
#define SWEEP_LINES 4      /* 面板 IO 线数量（IO0~IO3） */

/**
 * @brief 一组接线方案：面板的 7 根线分别接到哪个 GPIO。
 *
 * io[] 是面板 IO0~IO3 对应的 GPIO 顺序（QSPI 时 io[0] 兼作命令线 MOSI）。
 */
typedef struct {
    uint8_t cs;
    uint8_t sck;
    uint8_t rst;
    uint8_t io[SWEEP_LINES];
} wiring_t;

/* 网表方案：CS=3 SCK=0 RST=1，IO0~IO3 = 9,8,7,6 */
static const wiring_t s_wiring_base = {
    .cs = BSP_PIN_LCD_CS,
    .sck = BSP_PIN_LCD_SCK,
    .rst = BSP_PIN_LCD_RST,
    .io = {BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3},
};

/* 其他接线场景：CS↔SCK 互换、RST 与某根数据线互换 */
static const wiring_t s_wiring_alt[] = {
    /* CS 与 SCK 互换 */
    {BSP_PIN_LCD_SCK, BSP_PIN_LCD_CS, BSP_PIN_LCD_RST, {9, 8, 7, 6}},
    /* RST 与 IO0 互换：面板 IO0 落到原先的复位线上 */
    {BSP_PIN_LCD_CS, BSP_PIN_LCD_SCK, 9, {1, 8, 7, 6}},
    /* RST 与 IO1 互换 */
    {BSP_PIN_LCD_CS, BSP_PIN_LCD_SCK, 8, {1, 9, 7, 6}},
    /* RST 与 IO2 互换 */
    {BSP_PIN_LCD_CS, BSP_PIN_LCD_SCK, 7, {1, 9, 8, 6}},
    /* RST 与 IO3 互换 */
    {BSP_PIN_LCD_CS, BSP_PIN_LCD_SCK, 6, {1, 9, 8, 7}},
};
#define WIRING_ALT_COUNT (sizeof(s_wiring_alt) / sizeof(s_wiring_alt[0]))

static uint8_t s_perm[24][4]; /* QSPI 数据线排列 */
static int s_perm_count;
static uint8_t s_spi4[12][2]; /* 4 线 SPI：{DC, MOSI} */
static int s_spi4_count;

/* 显示相关的 7 根信号线（网表 FPC3.4~FPC3.10），电气诊断按这个顺序遍历 */
#define LCD_PIN_COUNT 7
static const gpio_num_t s_lcd_pins[LCD_PIN_COUNT] = {
    BSP_PIN_LCD_SCK, BSP_PIN_LCD_RST, BSP_PIN_LCD_CS,
    BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3,
};
static const char *s_lcd_pin_names[LCD_PIN_COUNT] = {
    "SCK", "RST", "CS", "D0", "D1", "D2", "D3",
};

/** 颜色传输完成回调（ISR 上下文）。 */
static bool lcd_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_color_done != NULL) {
        xSemaphoreGiveFromISR(s_color_done, &woken);
    }
    return woken == pdTRUE;
}

/**
 * @brief 刷一块矩形，并等这一笔 DMA 真正结束。
 *
 * 调用方在返回后可以安全复用/覆盖 pixels 指向的缓冲。
 */
static esp_err_t draw_bitmap_sync(int x0, int y0, int x1, int y1, const void *pixels)
{
    if (s_color_done != NULL) {
        xSemaphoreTake(s_color_done, 0); /* 丢掉上一笔遗留的完成信号 */
    }
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, x0, y0, x1, y1, pixels);
    if (err != ESP_OK) {
        return err;
    }
    if (s_color_done != NULL &&
        xSemaphoreTake(s_color_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "等待刷屏 DMA 完成超时");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/**
 * @brief 生成 4 根数据线的全部排列与 4 线 SPI 的 DC/MOSI 组合。
 */
static void build_sweep_table(void)
{
    const uint8_t *base = s_wiring_base.io;

    s_perm_count = 0;
    for (int a = 0; a < SWEEP_LINES; a++) {
        for (int b = 0; b < SWEEP_LINES; b++) {
            if (b == a) {
                continue;
            }
            for (int c = 0; c < SWEEP_LINES; c++) {
                if (c == a || c == b) {
                    continue;
                }
                for (int d = 0; d < SWEEP_LINES; d++) {
                    if (d == a || d == b || d == c) {
                        continue;
                    }
                    s_perm[s_perm_count][0] = base[a];
                    s_perm[s_perm_count][1] = base[b];
                    s_perm[s_perm_count][2] = base[c];
                    s_perm[s_perm_count][3] = base[d];
                    s_perm_count++;
                }
            }
        }
    }

    s_spi4_count = 0;
    for (int a = 0; a < SWEEP_LINES; a++) {
        for (int b = 0; b < SWEEP_LINES; b++) {
            if (b == a) {
                continue;
            }
            s_spi4[s_spi4_count][0] = base[a]; /* D/C */
            s_spi4[s_spi4_count][1] = base[b]; /* MOSI */
            s_spi4_count++;
        }
    }
}



/**
 * @brief 按需申请分块缓冲。
 *
 * 只有 fill_rect / draw_area 这类小面积绘制才需要它；
 * 整屏 UI 自带缓冲，不走这条路。
 */
static esp_err_t ensure_buf(void)
{
    if (s_buf != NULL) {
        return ESP_OK;
    }
    s_buf = heap_caps_malloc((size_t)LCD_BUF_PIXELS * sizeof(uint16_t), MALLOC_CAP_INTERNAL);
    return (s_buf != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
}

/**
 * @brief 把一块矩形刷到屏上。src 为 NULL 时用纯色填充。
 *
 * 数据按 LCD_BLOCK_ROWS 行分块，块内用 s_buf 中转，避免调用方持有整屏缓冲。
 */
static esp_err_t flush_area(int x, int y, int w, int h, const uint16_t *src, uint16_t fill)
{
    /* 裁剪到屏幕范围内 */
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > DISPLAY_WIDTH) {
        w = DISPLAY_WIDTH - x;
    }
    if (y + h > DISPLAY_HEIGHT) {
        h = DISPLAY_HEIGHT - y;
    }
    if (w <= 0 || h <= 0) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(ensure_buf(), TAG, "分配分块缓冲失败");

    for (int row = 0; row < h;) {
        int rows = (h - row > LCD_BLOCK_ROWS) ? LCD_BLOCK_ROWS : (h - row);
        size_t pixels = (size_t)rows * w;

        if (src != NULL) {
            memcpy(s_buf, src + (size_t)row * w, pixels * sizeof(uint16_t));
        } else {
            for (size_t i = 0; i < pixels; i++) {
                s_buf[i] = fill;
            }
        }

        ESP_RETURN_ON_ERROR(draw_bitmap_sync(x, y + row, x + w, y + row + rows, s_buf), TAG, "刷屏失败");
        row += rows;
    }
    return ESP_OK;
}

/**
 * @brief 拆掉当前的面板与总线，准备换一种接法重建。
 */
static void panel_teardown(void)
{
    if (s_panel != NULL) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io != NULL) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    spi_bus_free(LCD_HOST);
}

/**
 * @brief 用给定的初始化序列创建面板并走完复位→初始化→开显示。
 */
static esp_err_t panel_create(const st77916_lcd_init_cmd_t *cmds, size_t cmds_size, bool qspi, uint8_t rst_pin)
{
    st77916_vendor_config_t vendor_cfg = {
        .init_cmds = cmds,
        .init_cmds_size = (uint16_t)cmds_size,
        .flags = {
            .use_qspi_interface = qspi ? 1 : 0,
        },
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = rst_pin,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_cfg,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st77916(s_io, &panel_cfg, &s_panel), TAG, "创建面板失败");

    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "复位面板失败");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "初始化面板失败");

    /* 方向：屏厂官方序列不含 0x36(MADCTL)，方向由我们自己的初始化序列
     * st77916_init.c 里的 0x36 = 0xA8（MY|MV|BGR）决定 —— 画面整体逆时针转 90°。
     * 所以这里**不能**再调 swap_xy()/mirror() —— 那会覆盖掉驱动的 MADCTL 缓存。
     *
     * 地址窗口：官方序列也没给 0x2A/0x2B，面板上电默认窗口不是整屏。
     * init 之后显式补发 0~359，正好覆盖 360×360 全屏。 */
    set_window(4, 0x0000, 0x0167, 0x0000, 0x0167);

    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "开显示失败");

    /* 驱动发完 DISPON 没有任何延时，面板需要时间才能真正开始显示。
       这里补 200ms，否则紧接着的第一次写屏很可能被丢掉。 */
    vTaskDelay(pdMS_TO_TICKS(200));
    return ESP_OK;
}

/**
 * @brief QSPI 的时序与电气选项。
 *
 * 这几项是之前 61 种组合完全没覆盖的维度：SPI 模式（CPOL/CPHA）、时钟、
 * CS 极性、位序。ST77916 对 SPI 模式比较挑，驱动默认只给 Mode 0。
 */
typedef struct {
    int spi_mode;          /*!< 0~3 */
    unsigned int pclk_hz;  /*!< 时钟 */
    bool cs_high_active;   /*!< CS 高有效 */
    bool lsb_first;        /*!< 低位先发 */
    bool sw_reset;         /*!< 用 SWRESET 软件复位代替硬件 RST 引脚 */
} qspi_opts_t;

static const qspi_opts_t s_qspi_default = {0, LCD_PCLK_HZ, false, false, false};

static void log_lcd_pin_levels(void);

/**
 * @brief QSPI 接法：SCK + 4 根数据线，命令单线走 MOSI(data0)，像素数据四线 quad。
 */
static esp_err_t panel_setup_qspi(const wiring_t *w, const uint8_t d_pins[4], const qspi_opts_t *opts)
{
    panel_teardown();

    spi_bus_config_t bus_cfg = ST77916_PANEL_BUS_QSPI_CONFIG(
        w->sck, d_pins[0], d_pins[1], d_pins[2], d_pins[3],
        LCD_BUF_PIXELS * sizeof(uint16_t));
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "初始化 SPI 总线失败");

    esp_lcd_panel_io_spi_config_t io_cfg = ST77916_PANEL_IO_QSPI_CONFIG(
        w->cs, lcd_trans_done, NULL);
    io_cfg.pclk_hz = opts->pclk_hz;
    io_cfg.spi_mode = opts->spi_mode;
    io_cfg.flags.cs_high_active = opts->cs_high_active;
    io_cfg.flags.lsb_first = opts->lsb_first;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io),
                        TAG, "创建面板 IO 失败");

    /* 配置完 SPI 先打一行电平：这样无论什么时候接上串口都能看到当前接法下
       各信号线的实际电平（RST 被拉低 = 面板被永久复位；CS 空闲应为高）。 */
    log_lcd_pin_levels();

    esp_err_t err = panel_create(st77916_init_cmds, st77916_init_cmds_size, true,
                                 opts->sw_reset ? -1 : w->rst);

    /* 复位/初始化之后再打一行：此时 RST 应已被释放为高、CS 应回到空闲高。
       若 RST 仍为 0，说明 GPIO1 到 FPC 的走线被短接到地 —— 面板会永远停在
       复位态，任何命令都不会应答。 */
    log_lcd_pin_levels();

    return err;
}

/**
 * @brief 4 线 SPI 接法：SCK + MOSI + D/C，MISO 可为 -1（只写不读）。
 */
static esp_err_t panel_setup_spi4(const wiring_t *w, uint8_t dc_pin, uint8_t mosi_pin, int miso_pin)
{
    panel_teardown();

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = mosi_pin,
        .miso_io_num = miso_pin,
        .sclk_io_num = w->sck,
        /* SPI 单笔上限：必须 ≥ 一次写完的字节数（360×360×2 = 259200），
       否则 io 层会把它切成多笔，每笔边界错 1 像素，画面就偏。
       C5 的硬件上限是 262143 字节，259200 刚好在限内。 */
    .max_transfer_sz = DISPLAY_IMG_WIDTH * DISPLAY_IMG_HEIGHT * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "初始化 SPI 总线失败");

    esp_lcd_panel_io_spi_config_t io_cfg = ST77916_PANEL_IO_SPI_CONFIG(
        w->cs, dc_pin, lcd_trans_done, NULL);
    io_cfg.pclk_hz = LCD_PCLK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io),
                        TAG, "创建面板 IO 失败");

    return panel_create(st77916_init_cmds, st77916_init_cmds_size, false, w->rst);
}


/**
 * @brief 回读一个寄存器，判定面板到底有没有在应答。
 *
 * 0x3A（COLMOD）在初始化时会被写成 0x55（驱动）或 0x05（屏厂表），
 * 读回这两个值就说明命令链路是通的。
 */
static void probe_register(uint8_t reg, bool qspi)
{
    uint8_t val = 0;
    /* QSPI 模式下读命令的 opcode 是 0x0B，命令字编码规则与写命令一致 */
    int cmd = qspi ? (0x0B << 24) | (reg << 8) : reg;
    esp_err_t err = esp_lcd_panel_io_rx_param(s_io, cmd, &val, 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "    回读 0x%02X 失败: %s", reg, esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "    回读 0x%02X = 0x%02X%s", reg, val,
                 (val == 0x55 || val == 0x05) ? "  <== 面板有应答！" : "");
    }
}

/**
 * @brief 打印 LCD 各信号线的空闲电平。
 *
 * 用来判断 FPC 到底有没有接到面板：
 * - RST 被外部拉低 → 面板永远停在复位态，命令一条都不会应答
 * - CS 空闲应为高（低有效）
 * - D0~D3 停在面板 IO 的空闲态；FPC 没压合时这几根全是浮空/低
 */
static void log_lcd_pin_levels(void)
{
    ESP_LOGI(TAG, "引脚电平 SCK=%d RST=%d CS=%d D0=%d D1=%d D2=%d D3=%d",
             gpio_get_level(BSP_PIN_LCD_SCK), gpio_get_level(BSP_PIN_LCD_RST),
             gpio_get_level(BSP_PIN_LCD_CS), gpio_get_level(BSP_PIN_LCD_D0),
             gpio_get_level(BSP_PIN_LCD_D1), gpio_get_level(BSP_PIN_LCD_D2),
             gpio_get_level(BSP_PIN_LCD_D3));
}

/**
 * @brief 逐根测 LCD 信号线的电气状态。
 *
 * 现象：驱动已把 RST 配成推挽输出并释放为高（GPIO_MODE_OUTPUT + gpio_set_level(1)），
 * 但 gpio_get_level() 仍读到 0，说明 pad 上不是高电平。这里对每根线测三次：
 *   A. 配成输出推挽并拉高 —— 看板子这边到底有没有把高电平送出去
 *   B. 配成输入并打开内部上拉（~45K）—— 看能不能被上拉拉起来
 *   C. 配成输入并打开内部下拉（~45K）—— 看有没有被外部顶起来
 * 判读：
 *   A=1            → 这根线是通的
 *   A=0 且 B=1     → 不是硬短路，但 pad 被外部钳在低电位（面板未上电时 IO 钳位等）
 *   A=0 且 B=0     → 对地有强下拉（短路到地，或存在 <~700Ω 的下拉电阻）
 *   C=1            → 被外部上拉（这条线上挂了上拉电阻）
 */
static void lcd_pin_diag(void)
{
    ESP_LOGW(TAG, "===== LCD 信号线电气诊断 =====");
    for (int i = 0; i < LCD_PIN_COUNT; i++) {
        gpio_config_t out_cfg = {
            .pin_bit_mask = 1ULL << s_lcd_pins[i],
            .mode = GPIO_MODE_OUTPUT,
        };
        gpio_config(&out_cfg);
        gpio_set_level(s_lcd_pins[i], 1);
        vTaskDelay(pdMS_TO_TICKS(5));
        int hi = gpio_get_level(s_lcd_pins[i]);

        gpio_config_t in_cfg = {
            .pin_bit_mask = 1ULL << s_lcd_pins[i],
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        gpio_config(&in_cfg);
        vTaskDelay(pdMS_TO_TICKS(5));
        int pu = gpio_get_level(s_lcd_pins[i]);

        gpio_config_t down_cfg = {
            .pin_bit_mask = 1ULL << s_lcd_pins[i],
            .mode = GPIO_MODE_INPUT,
            .pull_down_en = GPIO_PULLDOWN_ENABLE,
        };
        gpio_config(&down_cfg);
        vTaskDelay(pdMS_TO_TICKS(5));
        int pd = gpio_get_level(s_lcd_pins[i]);

        const char *verdict = (hi == 1) ? "通" : (pu == 1 ? "被钳在低(非硬短)" : "对地强下拉/短路");
        ESP_LOGW(TAG, "  %-3s GPIO%-2d 输出高=%d 内部上拉=%d 内部下拉=%d  => %s",
                 s_lcd_pin_names[i], s_lcd_pins[i], hi, pu, pd, verdict);

        gpio_reset_pin(s_lcd_pins[i]);
    }
    ESP_LOGW(TAG, "===== 电气诊断结束 =====");
}

/**
 * @brief 逐对检测信号线之间是否互短。
 *
 * 做法：A 配成弱驱动输出高，B 配成输入并打开内部下拉（~45K）。
 *   B 读到 1 → A 与 B 之间有低阻通路（互短）
 *   B 读到 0 → A 与 B 之间是断开的（正常）
 * A 用最低驱动能力，即使真的互短，电流也只有 mA 级，不会伤到引脚。
 */
static void lcd_pin_cross_test(void)
{
    ESP_LOGW(TAG, "----- 线间互短检测（21 对）-----");
    for (int a = 0; a < LCD_PIN_COUNT; a++) {
        for (int b = 0; b < LCD_PIN_COUNT; b++) {
            if (a == b) {
                continue;
            }
            gpio_config_t out_cfg = {
                .pin_bit_mask = 1ULL << s_lcd_pins[a],
                .mode = GPIO_MODE_OUTPUT,
            };
            gpio_config(&out_cfg);
            gpio_set_drive_capability(s_lcd_pins[a], GPIO_DRIVE_CAP_0);
            gpio_set_level(s_lcd_pins[a], 1);
            vTaskDelay(pdMS_TO_TICKS(2));

            gpio_config_t in_cfg = {
                .pin_bit_mask = 1ULL << s_lcd_pins[b],
                .mode = GPIO_MODE_INPUT,
                .pull_down_en = GPIO_PULLDOWN_ENABLE,
            };
            gpio_config(&in_cfg);
            vTaskDelay(pdMS_TO_TICKS(2));
            int lvl = gpio_get_level(s_lcd_pins[b]);
            if (lvl == 1) {
                ESP_LOGW(TAG, "  !! %s 与 %s 之间互短", s_lcd_pin_names[a], s_lcd_pin_names[b]);
            }

            gpio_reset_pin(s_lcd_pins[a]);
            gpio_reset_pin(s_lcd_pins[b]);
        }
    }
    ESP_LOGW(TAG, "----- 线间互短检测结束（没打印 !! 即无互短）-----");
}

/**
 * @brief 电气诊断循环任务：每几秒重跑一次，方便边动硬件边看变化。
 *
 * 每轮：拆掉面板把 GPIO 交回 GPIO 控制器 → 测对地 / 测线间互短 →
 * 重建面板并刷测试图。插拔排线、按压 FPC 座时不用复位就能看到读数变化。
 */
static void pin_diag_task(void *arg)
{
    (void)arg;

    while (true) {
        panel_teardown();
        lcd_pin_diag();
        lcd_pin_cross_test();

        if (panel_setup_qspi(&s_wiring_base, s_perm[0], &s_qspi_default) == ESP_OK) {
            display_draw_test_pattern();
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

esp_err_t display_init(void)
{
    ESP_RETURN_ON_FALSE(s_panel == NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏已初始化");

    /* 分块缓冲（40 行 / 28.8KB）改成**按需申请**：整屏 UI 自己带一块常驻缓冲，
     * 用不到 fill_rect / draw_area 的时候这 28.8KB 就留给别的组件。 */
    ESP_LOGI(TAG, "面板初始化前剩余堆 %u", (unsigned)esp_get_free_heap_size());

    if (s_color_done == NULL) {
        s_color_done = xSemaphoreCreateBinary();
        ESP_RETURN_ON_FALSE(s_color_done != NULL, ESP_ERR_NO_MEM, TAG, "创建刷屏完成信号量失败");
    }

    build_sweep_table();
    ESP_RETURN_ON_ERROR(panel_setup_qspi(&s_wiring_base, s_perm[0], &s_qspi_default), TAG, "面板初始化失败");

    /* 这里不点亮背光：WiFi 发射的瞬间电流最大，此时再叠背光负载会把 3.3V 拉低触发棕断复位。
       由 app_main 在 net_start() 之后再开。 */
    ESP_LOGI(TAG, "ST77916 %dx%d 初始化完成（QSPI，%dMHz）", DISPLAY_WIDTH, DISPLAY_HEIGHT, LCD_PCLK_HZ / 1000000);

    /* 读回关键寄存器，确认面板真的收到了我们设的参数
       （0x36=MADCTL 应为 0x00，0x3A=COLMOD 应为 0x55，0x2A/0x2B 应为 0x00,0x00,0x01,0x67） */
    probe_register(0x36, true);
    probe_register(0x3A, true);
    {
        uint8_t win[4] = {0, 0, 0, 0};
        int cmd = (0x0B << 24) | (0x2A << 8);
        esp_err_t err = esp_lcd_panel_io_rx_param(s_io, cmd, win, 4);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "读回 0x2A(CASET) = %02X %02X %02X %02X", win[0], win[1], win[2], win[3]);
        } else {
            ESP_LOGW(TAG, "读回 0x2A(CASET) 失败: %s", esp_err_to_name(err));
        }
    }

    return ESP_OK;
}


esp_err_t display_backlight_set(bool on)
{
    bsp_display_backlight_set(on);
    ESP_LOGI(TAG, "背光 -> %s", on ? "开" : "关");
    return ESP_OK;
}

/**
 * @brief 临时排查：轮流尝试各种接口接法，每种保持几秒并持续刷测试图。
 *
 * 用法：display_start_interface_sweep() 之后盯着屏幕看，
 * 哪一轮出现画面就说明板上与面板的实际接法是那一组。
 */
static void interface_sweep_task(void *arg)
{
    (void)arg;

    while (true) {
        /* 阶段 0：SPI 模式 / 时钟 / CS 极性 / 位序
           —— 这四个维度在之前 61 种组合里一次都没覆盖过，而 ST77916 对
           SPI 模式（CPOL/CPHA）很挑，驱动默认只给 Mode 0。
           线序固定用最可能正确的一组（D0=9 D1=8 D2=7 D3=6，即 Moji2 接法）。 */
        static const unsigned int pclks[] = {100000, 1000000, 5000000, LCD_PCLK_HZ};
        ESP_LOGW(TAG, "===== 阶段 0：SPI 模式 × 时钟 =====");
        for (int mode = 0; mode < 4; mode++) {
            for (int c = 0; c < 4; c++) {
                qspi_opts_t o = {mode, pclks[c], false, false, false};
                ESP_LOGW(TAG, ">>> mode=%d pclk=%u", mode, pclks[c]);
                if (panel_setup_qspi(&s_wiring_base, s_perm[0], &o) == ESP_OK) {
                    probe_register(0x3A, true);
                    display_draw_test_pattern();
                }
                vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
            }
        }

        ESP_LOGW(TAG, "===== 阶段 0b：CS 高有效 =====");
        for (int mode = 0; mode < 4; mode++) {
            qspi_opts_t o = {mode, LCD_PCLK_HZ, true, false, false};
            ESP_LOGW(TAG, ">>> CS高有效 mode=%d", mode);
            if (panel_setup_qspi(&s_wiring_base, s_perm[0], &o) == ESP_OK) {
                probe_register(0x3A, true);
                display_draw_test_pattern();
            }
            vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
        }

        ESP_LOGW(TAG, "===== 阶段 0c：低位先发 =====");
        for (int mode = 0; mode < 4; mode++) {
            qspi_opts_t o = {mode, LCD_PCLK_HZ, false, true, false};
            ESP_LOGW(TAG, ">>> LSB先发 mode=%d", mode);
            if (panel_setup_qspi(&s_wiring_base, s_perm[0], &o) == ESP_OK) {
                probe_register(0x3A, true);
                display_draw_test_pattern();
            }
            vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
        }

        /* 阶段 0d：完全不用硬件 RST 引脚，改用 SWRESET 软件复位。
           硬件 RST 的 pad 电平实测为 0（被外部拉低），若面板因此被永久复位，
           软件复位同样无效 —— 这一步能直接判定是不是 RST 短路。 */
        ESP_LOGW(TAG, "===== 阶段 0d：SWRESET 软件复位（不用硬件 RST） =====");
        for (int mode = 0; mode < 4; mode++) {
            qspi_opts_t o = {mode, LCD_PCLK_HZ, false, false, true};
            ESP_LOGW(TAG, ">>> SWRESET mode=%d", mode);
            if (panel_setup_qspi(&s_wiring_base, s_perm[0], &o) == ESP_OK) {
                probe_register(0x3A, true);
                display_draw_test_pattern();
            }
            vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
        }

        /* 阶段 1：QSPI，4 根数据线的全部 24 种排列 */
        ESP_LOGW(TAG, "===== 阶段 1：QSPI，%d 种数据线排列 =====", s_perm_count);
        for (int i = 0; i < s_perm_count; i++) {
            ESP_LOGW(TAG, ">>> QSPI %d/%d: D0=%d D1=%d D2=%d D3=%d",
                     i + 1, s_perm_count,
                     s_perm[i][0], s_perm[i][1], s_perm[i][2], s_perm[i][3]);
            if (panel_setup_qspi(&s_wiring_base, s_perm[i], &s_qspi_default) == ESP_OK) {
                probe_register(0x3A, true);
                display_draw_test_pattern();
            }
            vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
        }

        /* 阶段 2：4 线 SPI，DC/MOSI 的全部 12 种组合 */
        ESP_LOGW(TAG, "===== 阶段 2：4 线 SPI，%d 种 DC/MOSI 组合 =====", s_spi4_count);
        for (int i = 0; i < s_spi4_count; i++) {
            ESP_LOGW(TAG, ">>> 4线SPI %d/%d: DC=%d MOSI=%d",
                     i + 1, s_spi4_count, s_spi4[i][0], s_spi4[i][1]);
            if (panel_setup_spi4(&s_wiring_base, s_spi4[i][0], s_spi4[i][1], -1) == ESP_OK) {
                display_draw_test_pattern();
            }
            vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
        }

        /* 阶段 3：4 线 SPI 加上 MISO，回读寄存器看面板有没有应答 */
        ESP_LOGW(TAG, "===== 阶段 3：4 线 SPI 回读 =====");
        for (int i = 0; i < s_spi4_count; i++) {
            for (int m = 0; m < SWEEP_LINES; m++) {
                uint8_t miso = s_wiring_base.io[m];
                if (miso == s_spi4[i][0] || miso == s_spi4[i][1]) {
                    continue;
                }
                ESP_LOGW(TAG, ">>> 回读 DC=%d MOSI=%d MISO=%d",
                         s_spi4[i][0], s_spi4[i][1], miso);
                if (panel_setup_spi4(&s_wiring_base, s_spi4[i][0], s_spi4[i][1], miso) == ESP_OK) {
                    probe_register(0x3A, false);
                    probe_register(0x36, false);
                }
                vTaskDelay(pdMS_TO_TICKS(300));
            }
        }

        /* 阶段 4：其他接线场景，排查 PCB 布局错位（CS↔SCK、RST↔数据线） */
        ESP_LOGW(TAG, "===== 阶段 4：其他接线场景 =====");
        for (int w = 0; w < (int)WIRING_ALT_COUNT; w++) {
            const wiring_t *alt = &s_wiring_alt[w];
            ESP_LOGW(TAG, ">>> 场景 %d: CS=%d SCK=%d RST=%d IO=%d,%d,%d,%d",
                     w + 1, alt->cs, alt->sck, alt->rst,
                     alt->io[0], alt->io[1], alt->io[2], alt->io[3]);
            if (panel_setup_qspi(alt, alt->io, &s_qspi_default) == ESP_OK) {
                probe_register(0x3A, true);
                display_draw_test_pattern();
            }
            vTaskDelay(pdMS_TO_TICKS(SWEEP_HOLD_MS));
        }

        ESP_LOGW(TAG, "===== 一轮扫描结束，回到开头 =====");
    }
}

void display_start_interface_sweep(void)
{
    xTaskCreate(interface_sweep_task, "sweep", 4096, NULL, 3, NULL);
}

/**
 * @brief 启动电气诊断循环任务：周期性重测各信号线对地 / 线间是否短路。
 *
 * 配合硬件操作使用：一边用镊子按压 FPC 座各脚、插拔排线，一边看串口日志，
 * 读数变化会立刻反映出来，不需要复位板子。
 */
esp_err_t display_start_pin_diag(void)
{
    return xTaskCreate(pin_diag_task, "pindiag", 4096, NULL, 3, NULL) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

static void orientation_scan_task(void *arg);

/**
 * @brief 启动方向组合扫描任务：轮流试 8 种 MADCTL 组合，每种停 4 秒。
 *
 * 配合录像使用：对着屏幕录一遍，从日志里对应的时间点就能对上是哪一档。
 */
esp_err_t display_start_orientation_scan(void)
{
    return xTaskCreate(orientation_scan_task, "orient", 4096, NULL, 3, NULL) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}


/**
 * @brief 设置面板的地址窗口（CASET/RASET）。
 *
 * @param nbytes 参数个数：ST77916 不同版本对这两个寄存器的参数长度不一样
 *               （4 字节 = {start_hi,start_lo,end_hi,end_lo}，
 *                3 字节 = {start_hi,start_lo,end_lo}），所以两种都要试。
 */
static void set_window(int nbytes, uint16_t x0, uint16_t x1, uint16_t y0, uint16_t y1)
{
    uint8_t buf[4];
    int len;

    if (nbytes == 3) {
        buf[0] = x0 >> 8;
        buf[1] = x0 & 0xFF;
        buf[2] = x1 & 0xFF;
        len = 3;
    } else {
        buf[0] = x0 >> 8;
        buf[1] = x0 & 0xFF;
        buf[2] = x1 >> 8;
        buf[3] = x1 & 0xFF;
        len = 4;
    }
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x2A << 8), buf, len);
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x2B << 8), buf, len);
}

/**
 * @brief 画一张标尺图：判断坐标轴比例、方向、偏移。
 *
 *   白底
 *   中央一个 120×120 的黑边框正方形 —— 正方形在屏上是不是正方形，
 *        一眼就知道行/列的缩放比对不对（这是判断窗口设对没的关键）
 *   正方形内一条水平细线、一条竖直细线 —— 与正方形边平行即为方向正确
 *   上中黑块 / 左中黑块 —— 判断上下、左右有没有翻转
 *   上中黑块正下方竖排 level 个小点 —— 标出当前是第几档
 */
static esp_err_t draw_orientation_chart(int level)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");

    ESP_RETURN_ON_ERROR(display_fill_screen(0xFFFF), TAG, "填充底色失败");

    const int c = 160;  /* 图案中心：取 320 窗口的中心，保证在窄窗口里也完整 */
    const int m = 28;   /* 中点标记边长 */
    const int k = m / 2;
    const int s = 60;   /* 正方形半边长 */

    /* 中央正方形边框（12 像素粗）*/
    ESP_RETURN_ON_ERROR(display_fill_rect(c - s, c - s, 2 * s, 12, 0x0000), TAG, "方框失败");
    ESP_RETURN_ON_ERROR(display_fill_rect(c - s, c + s - 12, 2 * s, 12, 0x0000), TAG, "方框失败");
    ESP_RETURN_ON_ERROR(display_fill_rect(c - s, c - s, 12, 2 * s, 0x0000), TAG, "方框失败");
    ESP_RETURN_ON_ERROR(display_fill_rect(c + s - 12, c - s, 12, 2 * s, 0x0000), TAG, "方框失败");

    /* 方框内的十字：横线 + 竖线 */
    ESP_RETURN_ON_ERROR(display_fill_rect(c - s + 16, c - 3, 2 * s - 32, 6, 0x0000), TAG, "横线失败");
    ESP_RETURN_ON_ERROR(display_fill_rect(c - 3, c - s + 16, 6, 2 * s - 32, 0x0000), TAG, "竖线失败");

    /* 上中黑块 / 左中黑块 */
    ESP_RETURN_ON_ERROR(display_fill_rect(c - k, 0, m, m, 0x0000), TAG, "标记失败");
    ESP_RETURN_ON_ERROR(display_fill_rect(0, c - k, m, m, 0x0000), TAG, "标记失败");

    /* 上中黑块正下方竖排 level 个点标出档位（圆形屏四角不可见，只能放这儿）*/
    for (int i = 0; i < level; i++) {
        ESP_RETURN_ON_ERROR(display_fill_rect(c - 4, 40 + i * 10, 8, 8, 0x0000), TAG, "档位标记失败");
    }

    return ESP_OK;
}

/**
 * @brief 画一个 L 形探针：直角位置 + 两臂朝向在 8 种方向变换下各不相同，一眼可辨。
 *
 *   横臂：从 (60,60) 向右到 (300,60)   —— 长臂
 *   竖臂：从 (60,60) 向下到 (60,220)   —— 短臂
 *   正中 (180,150) 往下竖排 level 个黑点 = 档位号
 *
 * 8 种变换下 L 形的形态：
 *   恒等/转置      直角在左上
 *   水平镜像/转置+水平  直角在右上
 *   垂直镜像/转置+垂直  直角在左下
 *   180°/转置+180  直角在右下
 */
static esp_err_t draw_l_shape_chart(int level)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");

    ESP_RETURN_ON_ERROR(display_fill_screen(0xFFFF), TAG, "填充底色失败");

    const int t = 16; /* 线宽 */
    ESP_RETURN_ON_ERROR(display_fill_rect(60, 60, 240, t, 0x0000), TAG, "横臂失败");
    ESP_RETURN_ON_ERROR(display_fill_rect(60, 60, t, 160, 0x0000), TAG, "竖臂失败");

    for (int i = 0; i < level; i++) {
        ESP_RETURN_ON_ERROR(display_fill_rect(175, 150 + i * 12, 10, 10, 0x0000), TAG, "档位点失败");
    }
    return ESP_OK;
}

/**
 * @brief 窗口垂直偏移扫描：4 个候选，每种停 5 秒。
 *
 * 方向已经定死为 MV=0 MX=0 MY=0（照片里棋盘格是正的、排列正常）。
 * 剩下的疑点是画面的斜切 —— 那是因为面板显存行宽只有 320，我们按 360 写时
 * 列地址越界回绕、每行错位。改成 320 宽之后斜切应该消失，
 * 但圆形显示区在 480 行的显存里处于哪一段还不知道，所以扫一下 RASET 起点。
 */
static void orientation_scan_task(void *arg)
{
    (void)arg;

    static const uint16_t y_offsets[] = {0x0000, 0x0040, 0x0080, 0x00C0};

    while (true) {
        for (int i = 0; i < (int)(sizeof(y_offsets) / sizeof(y_offsets[0])); i++) {
            esp_lcd_panel_swap_xy(s_panel, false);
            esp_lcd_panel_mirror(s_panel, false, false);
            set_window(4, 0x0000, 0x013F, y_offsets[i], y_offsets[i] + 0x013F);

            ESP_LOGW(TAG, ">>> %d/4 窗口 320x320 y0=0x%04X", i, y_offsets[i]);
            display_draw_test_pattern();
            for (int k = 0; k < i; k++) {
                display_fill_rect(176, 20 + k * 12, 10, 10, 0x0000);
            }
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
        ESP_LOGW(TAG, "===== 一轮扫描结束 =====");
    }
}

esp_err_t display_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");
    return flush_area(x, y, w, h, NULL, color);
}

esp_err_t display_fill_screen(uint16_t color)
{
    return display_fill_rect(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, color);
}

esp_err_t display_draw_area(int x, int y, int w, int h, const uint16_t *pixels)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");
    ESP_RETURN_ON_FALSE(pixels != NULL, ESP_ERR_INVALID_ARG, TAG, "像素数据为空");
    return flush_area(x, y, w, h, pixels, 0);
}

/**
 * @brief 把内嵌的显示图刷到屏幕上（360×360，铺满整个圆屏）。
 *
 * 整屏图 259200 字节 < C5 的 SPI 单笔上限 262143，所以能**一笔发完**，
 * 中间不会被切成多笔 —— 分笔会在每笔边界错 1 像素，画面就偏。
 *
 * 这 253KB 的 SRAM 不常驻：刷屏时临时申请，刷完立刻释放，
 * 平时堆是空的，WiFi / 音频都有地方放。
 * 图本体在 flash 的 .rodata 里，SPI 的 DMA 不能直接读 flash，必须先 memcpy 到 SRAM。
 */
esp_err_t display_draw_image(void)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");

    const size_t bytes = (size_t)LCD_IMG_PIXELS * sizeof(uint16_t);
    uint16_t *full = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL);
    if (full == NULL) {
        /* 内存不够刷整屏（WiFi 起来后可能发生），保留上一帧画面 */
        ESP_LOGW(TAG, "临时缓冲申请失败（要 %u 字节），跳过刷图", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }

    memcpy(full, s_display_img, bytes);
    ESP_RETURN_ON_ERROR(draw_bitmap_sync(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, full), TAG, "刷图片失败");
    free(full);
    ESP_LOGI(TAG, "整屏图刷完（%u 字节，一笔传输），剩余堆 %u",
             (unsigned)bytes, (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

/**
 * @brief 把内嵌的小智图拷进调用方的缓冲（不刷屏）。
 *
 * 图本体在 flash 的 .rodata 里，SPI 的 DMA 不能直接读 flash，
 * 所以要刷整屏图时先拷进 SRAM 再发。
 *
 * @param dst 目标缓冲，至少 360×360 个 uint16_t
 */
esp_err_t display_copy_logo(uint16_t *dst)
{
    ESP_RETURN_ON_FALSE(dst != NULL, ESP_ERR_INVALID_ARG, TAG, "目标缓冲为空");
    memcpy(dst, s_display_img, (size_t)LCD_IMG_PIXELS * sizeof(uint16_t));
    return ESP_OK;
}

/**
 * @brief 把内嵌小智图的第 y 行起、rows 行拷进调用方缓冲（不刷屏）。
 */
esp_err_t display_copy_logo_band(int y, int rows, uint16_t *dst)
{
    ESP_RETURN_ON_FALSE(dst != NULL, ESP_ERR_INVALID_ARG, TAG, "目标缓冲为空");
    ESP_RETURN_ON_FALSE(y >= 0 && rows > 0 && y + rows <= DISPLAY_HEIGHT, ESP_ERR_INVALID_ARG, TAG,
                        "分区越界");
    memcpy(dst, &s_display_img[(size_t)y * DISPLAY_WIDTH],
           (size_t)rows * DISPLAY_WIDTH * sizeof(uint16_t));
    return ESP_OK;
}

/**
 * @brief 把调用方合成好的一整帧（360×360 RGB565）刷到屏幕上。
 *
 * 帧缓冲必须放在内部 SRAM（SPI 的 DMA 不能读 flash），且**必须一笔发完**：
 * 259200 字节 < C5 的 SPI 单笔上限 262143，io 层不会把它切开，
 * 所以没有笔边界错位。调用方负责缓冲的分配与释放。
 */
esp_err_t display_push_frame(const uint16_t *frame)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");
    ESP_RETURN_ON_FALSE(frame != NULL, ESP_ERR_INVALID_ARG, TAG, "帧缓冲为空");

    ESP_RETURN_ON_ERROR(draw_bitmap_sync(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, frame), TAG, "刷整屏失败");
    return ESP_OK;
}

/**
 * @brief 刷一条横向分区（第 y 行起、rows 行）。
 *
 * 返回时这一笔 DMA 已经结束，调用方可以立刻复用 pixels。
 */
esp_err_t display_push_band(int y, int rows, const uint16_t *pixels)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");
    ESP_RETURN_ON_FALSE(pixels != NULL && y >= 0 && rows > 0 && y + rows <= DISPLAY_HEIGHT,
                        ESP_ERR_INVALID_ARG, TAG, "分区参数无效");
    return draw_bitmap_sync(0, y, DISPLAY_WIDTH, y + rows, pixels);
}

esp_err_t display_draw_test_pattern(void)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");
    ESP_RETURN_ON_ERROR(ensure_buf(), TAG, "分配分块缓冲失败");

    static const uint16_t bars[4] = {0xF800, 0x07E0, 0x001F, 0xFFFF};
    const int quarter = DISPLAY_HEIGHT / 4;

    /* 上半：红绿蓝白四色横条 */
    for (int i = 0; i < 4; i++) {
        ESP_RETURN_ON_ERROR(display_fill_rect(0, i * quarter, DISPLAY_WIDTH, quarter, bars[i]),
                            TAG, "刷色条失败");
    }

    /* 中段：黑白棋盘格，32 像素一格 */
    const int tile = 32;
    for (int ty = quarter; ty < quarter * 3; ty += tile) {
        int rows = (quarter * 3 - ty > tile) ? tile : (quarter * 3 - ty);
        for (int i = 0; i < rows * DISPLAY_WIDTH; i++) {
            int px = i % DISPLAY_WIDTH;
            int py = ty + i / DISPLAY_WIDTH;
            bool white = ((px / tile) + (py / tile)) % 2 == 0;
            s_buf[i] = white ? 0xFFFF : 0x0000;
        }
        ESP_RETURN_ON_ERROR(draw_bitmap_sync(0, ty, DISPLAY_WIDTH, ty + rows, s_buf), TAG, "刷棋盘格失败");
    }

    /* 下段：8 级灰阶 */
    for (int i = 0; i < 8; i++) {
        uint16_t g = (uint16_t)(i * 8);
        uint16_t color = (uint16_t)(g | (g << 5) | (g << 10));
        ESP_RETURN_ON_ERROR(display_fill_rect(0, quarter * 3 + i * 10, DISPLAY_WIDTH, 10, color),
                            TAG, "刷灰阶失败");
    }

    /* 四个不同颜色、位置明确的实心块，用来判断画面方向和颜色顺序。
       位置都放在圆形可见区内（距圆心 < 150 屏像素）：
       上偏左=红 上偏右=绿 左中=蓝 下中=黄 */
    const int mark = 26;
    const struct {
        int x, y;
        uint16_t color;
    } marks[] = {
        {75, 45, 0xF800},                        /* 上偏左：红 */
        {219, 45, 0x07E0},                       /* 上偏右：绿 */
        {22, 147, 0x001F},                       /* 左中：蓝 */
        {147, 249, 0xFFE0},                      /* 下中：黄 */
    };
    for (unsigned i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
        ESP_RETURN_ON_ERROR(display_fill_rect(marks[i].x, marks[i].y, mark, mark, marks[i].color),
                            TAG, "刷标记失败");
    }

    ESP_LOGI(TAG, "测试图刷完");
    return ESP_OK;
}
