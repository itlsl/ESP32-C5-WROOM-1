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
 * 下面的 LCD_BUF_PIXELS 同时是 io 层的单笔上限：分区合成后一笔就是这么多像素。
 */
#define LCD_BLOCK_ROWS 20
#define LCD_BUF_PIXELS (DISPLAY_WIDTH * LCD_BLOCK_ROWS)

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;

/* 颜色传输完成信号量。
 *
 * esp_lcd_panel_io_tx_color() 内部是 spi_device_queue_trans() **异步排队**，
 * 函数返回时 DMA 可能还在读调用方的缓冲。分块刷屏时如果立刻用同一块缓冲
 * 准备下一块，上一块还在传输的像素就会被踩坏 —— 这就是之前块边界细横线的根因。
 * 每笔颜色传输结束后由 lcd_trans_done() 给信号量，调用方等它再复用缓冲。
 */
static SemaphoreHandle_t s_color_done;

#define SWEEP_LINES 4 /* 面板 IO 线数量（IO0~IO3） */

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

    /* 分块缓冲改成**按需申请**：整屏 UI 自己带一块常驻缓冲（UI 那块在它的静态区里），
     * 用不到 fill_rect / draw_area 的时候这份空间就留给别的组件。
     * 注意分块粒度是 LCD_BLOCK_ROWS = 20 行（360×20×2 = 14.4KB）。 */
    ESP_LOGI(TAG, "面板初始化前剩余堆 %u", (unsigned)esp_get_free_heap_size());

    if (s_color_done == NULL) {
        s_color_done = xSemaphoreCreateBinary();
        ESP_RETURN_ON_FALSE(s_color_done != NULL, ESP_ERR_NO_MEM, TAG, "创建刷屏完成信号量失败");
    }

    /* 数据线顺序固定用网表方案（IO0~IO3 = D0..D3）：
       显示问题早已定位收官（见 components/display/README.md），
       原来的 24 种排列扫描只是排查脚手架，已删。 */
    ESP_RETURN_ON_ERROR(panel_setup_qspi(&s_wiring_base, s_wiring_base.io, &s_qspi_default),
                        TAG, "面板初始化失败");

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
