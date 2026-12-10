/**
 * @file ui_draw.h
 * @brief 圆形屏幕仪表盘的合成（纯绘制，不碰硬件、不取状态）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 眼睛颜色。
 *
 * 白 = 任务栏是空的；绿 = 有任务且都不打架；红 = 有任务在抢同一个硬件。
 */
#define UI_EYE_WHITE  0
#define UI_EYE_GREEN  1
#define UI_EYE_RED    2

/**
 * @brief 仪表盘要显示的一屏状态。
 */
typedef struct {
    bool wifi_connected;  /*!< WiFi 是否已连上（决定 IP 前指示灯的红绿） */
    bool has_ip;          /*!< 是否拿到了 IP */
    char ip[16];          /*!< 本地 IP 文本，没拿到时是 "--.--.--.--" */
    /* 下面两个缓冲按 snprintf 的最坏情况给足：编译器不知道 tm_* 的取值范围，
       会按 int 的 11 位来算，放小了直接 -Werror=format-truncation。 */
    char date_text[40];   /*!< 本地日期「2026-12-04」，没校过时是 "----/--/--" */
    char time_text[40];   /*!< 本地时间「14:20:34」，没校过时是 "--:--:--" */
    char brand[16];       /*!< 当前模型的品牌名（MiniMax / DeepSeek / GLM / Kimi …） */
    int8_t eye_ry;        /*!< 眼睛当前高度（半轴），眨眼时由 UI 任务逐帧改小 */
    float temperature;    /*!< 温度（摄氏度） */
    bool temp_valid;     /*!< 温度读数是否有效（无效时显示 "--"） */
    bool relay_on[2];     /*!< 两路继电器通断 */
    /**
     * @brief 眼睛颜色：0 = 白（无任务）、1 = 绿（有任务且都不冲突）、2 = 红（有冲突）。
     *
     * 用数字而不是 enum，是为了不把 ui_draw.h 拖进 taskmgr.h 的依赖里。
     */
    uint8_t eye_color;    /*!< 眼睛颜色（0 白 / 1 绿 / 2 红） */
} ui_state_t;

/** 分区合成一次刷多少行（10 行 = 7,200 字节）。
 *
 * 这块带缓冲是静态内存，每大一点都是给堆腾的余量 —— TLS 握手要一整块
 * 连续内存做 RSA-4096 验签，静态区越大堆越碎（见 llm 组件的踩坑记录）。 */
#define UI_DRAW_BAND_ROWS 10

/**
 * @brief 把仪表盘的第 y0 行起、rows 行合成进一块带缓冲。
 *
 * 缓冲只有 rows×360 个像素，行号从 0 开始对应屏幕的 y0 行。
 * 调用方按 UI_DRAW_BAND_ROWS 逐带合成并刷屏，就不需要常驻整帧 259KB。
 *
 * @param band 带缓冲，长度 rows×360
 * @param st   要显示的状态
 * @param y0   本带在屏幕上的起始行
 * @param rows 本带行数
 */
void ui_draw_dashboard_band(uint16_t *band, const ui_state_t *st, int y0, int rows);

#ifdef __cplusplus
}
#endif
