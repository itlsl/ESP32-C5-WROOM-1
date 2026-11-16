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

/* 临时：QSPI 数据线排列搜索。万一板上 D0~D3 与面板 IO0~IO3 的实际对应
   和网表不一致（贴反/错位），换一种排列重新初始化面板就能出画面。
   每种排列保持 4 秒，观察屏幕有没有出现测试图。排查完删掉。 */
static const uint8_t s_dline_perms[][4] = {
    {9, 8, 7, 6}, /* 0: 按网表（D0=GPIO9 D1=GPIO8 D2=GPIO7 D3=GPIO6） */
    {8, 9, 7, 6}, /* 1: 换 D0/D1 */
    {9, 8, 6, 7}, /* 2: 换 D2/D3 */
    {8, 9, 6, 7}, /* 3: 两对都换 */
    {6, 7, 8, 9}, /* 4: 完全反序 */
    {7, 6, 9, 8}, /* 5: 前后两对互换 */
    {7, 6, 8, 9}, /* 6: 前后两对互换且后两对反序 */
    {6, 7, 9, 8}, /* 7: 反序且前后两对互换 */
};

static bool lcd_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    return false;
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
 * @brief 用指定的数据线引脚组合重建 SPI 总线、面板 IO 和面板。
 *
 * 临时排查用：数据线接法存疑时换一种排列重来一遍面板初始化。
 */
static esp_err_t panel_setup(const uint8_t d_pins[4])
{
    /* 先拆旧的 */
    if (s_panel != NULL) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io != NULL) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    spi_bus_free(LCD_HOST);

    /* QSPI 总线：SCK + D0-D3 */
    spi_bus_config_t bus_cfg = ST77916_PANEL_BUS_QSPI_CONFIG(
        BSP_PIN_LCD_SCK, d_pins[0], d_pins[1], d_pins[2], d_pins[3],
        LCD_BUF_PIXELS * sizeof(uint16_t));
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "初始化 SPI 总线失败");

    /* 面板 IO：QSPI 模式，无 DC 脚 */
    esp_lcd_panel_io_spi_config_t io_cfg = ST77916_PANEL_IO_QSPI_CONFIG(
        BSP_PIN_LCD_CS, lcd_trans_done, NULL);
    io_cfg.pclk_hz = LCD_PCLK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io),
                        TAG, "创建面板 IO 失败");

    /* 面板：走 QSPI 接口，初始化序列用屏厂官方那份
       （驱动内置默认表的 0xF0=0x08 没置 QSPI 使能位，面板会完全无响应） */
    st77916_vendor_config_t vendor_cfg = {
        .init_cmds = st77916_init_cmds,
        .init_cmds_size = (uint16_t)st77916_init_cmds_size,
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BSP_PIN_LCD_RST,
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

esp_err_t display_init(void)
{
    ESP_RETURN_ON_FALSE(s_panel == NULL, ESP_ERR_INVALID_STATE, TAG, "显示屏已初始化");

    s_buf = heap_caps_malloc(LCD_BUF_PIXELS * sizeof(uint16_t), MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(s_buf != NULL, ESP_ERR_NO_MEM, TAG, "分配刷屏缓冲失败");

    ESP_RETURN_ON_ERROR(panel_setup(s_dline_perms[0]), TAG, "面板初始化失败");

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
 * @brief 临时排查：轮流尝试各种数据线排列，每种保持 4 秒并持续刷测试图。
 *
 * 用法：display_start_dataline_search() 之后盯着屏幕看，
 * 某一轮出现画面就说明板上 D0~D3 的实际接法与网表不一致。
 */
static void dline_search_task(void *arg)
{
    (void)arg;
    const int count = (int)(sizeof(s_dline_perms) / sizeof(s_dline_perms[0]));

    for (int k = 1; k < count; k++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        ESP_LOGW(TAG, ">>> 试数据线排列 %d: D0=%d D1=%d D2=%d D3=%d",
                 k, s_dline_perms[k][0], s_dline_perms[k][1], s_dline_perms[k][2], s_dline_perms[k][3]);
        if (panel_setup(s_dline_perms[k]) != ESP_OK) {
            ESP_LOGE(TAG, "排列 %d 初始化失败", k);
            continue;
        }
        for (int i = 0; i < 4; i++) {
            display_draw_test_pattern();
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    ESP_LOGW(TAG, ">>> 排列搜索结束，回到排列 0");
    panel_setup(s_dline_perms[0]);
    while (true) {
        display_draw_test_pattern();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void display_start_dataline_search(void)
{
    xTaskCreate(dline_search_task, "dline", 4096, NULL, 3, NULL);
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
