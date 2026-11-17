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
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77916.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "st77916_init.h"

static const char *TAG = "display";

/* C5 上 SPI1_HOST 被 flash(MSPI) 占用，屏幕只能用 SPI2_HOST（即 FSPI） */
#define LCD_HOST SPI2_HOST
#define LCD_PCLK_HZ (10 * 1000 * 1000) /* 10MHz：FPC 走线较长，40MHz 四线 QSPI 信号完整性存疑 */

/* 每块 40 行：360 × 40 × 2B = 28.8KB */
#define LCD_BLOCK_ROWS 40
#define LCD_BUF_PIXELS (DISPLAY_WIDTH * LCD_BLOCK_ROWS)

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static uint16_t *s_buf;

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

static bool lcd_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    return false;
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

        ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(s_panel, x, y + row, x + w, y + row + rows, s_buf),
                            TAG, "刷屏失败");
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
        .max_transfer_sz = LCD_BUF_PIXELS * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "初始化 SPI 总线失败");

    esp_lcd_panel_io_spi_config_t io_cfg = ST77916_PANEL_IO_SPI_CONFIG(
        w->cs, dc_pin, lcd_trans_done, NULL);
    io_cfg.pclk_hz = LCD_PCLK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io),
                        TAG, "创建面板 IO 失败");

    return panel_create(st77916_init_cmds_spi4, st77916_init_cmds_spi4_size, false, w->rst);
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

esp_err_t display_init(void)
{
    ESP_RETURN_ON_FALSE(s_panel == NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏已初始化");

    s_buf = heap_caps_malloc(LCD_BUF_PIXELS * sizeof(uint16_t), MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(s_buf != NULL, ESP_ERR_NO_MEM, TAG, "分配刷屏缓冲失败");

    build_sweep_table();
    ESP_RETURN_ON_ERROR(panel_setup_qspi(&s_wiring_base, s_perm[0], &s_qspi_default), TAG, "面板初始化失败");

    /* 这里不点亮背光：WiFi 发射的瞬间电流最大，此时再叠背光负载会把 3.3V 拉低触发棕断复位。
       由 app_main 在 net_start() 之后再开。 */
    ESP_LOGI(TAG, "ST77916 %dx%d 初始化完成（QSPI，%dMHz）", DISPLAY_WIDTH, DISPLAY_HEIGHT, LCD_PCLK_HZ / 1000000);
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

esp_err_t display_draw_test_pattern(void)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏未初始化");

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
        ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(s_panel, 0, ty, DISPLAY_WIDTH, ty + rows, s_buf),
                            TAG, "刷棋盘格失败");
    }

    /* 下段：9 级灰阶 */
    for (int i = 0; i < 9; i++) {
        uint16_t g = (uint16_t)(i * 7);
        uint16_t color = (uint16_t)(g | (g << 5) | (g << 10));
        ESP_RETURN_ON_ERROR(display_fill_rect(0, quarter * 3 + i * 10, DISPLAY_WIDTH, 10, color),
                            TAG, "刷灰阶失败");
    }

    ESP_LOGI(TAG, "测试图刷完");
    return ESP_OK;
}
