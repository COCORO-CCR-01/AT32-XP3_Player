/*
 * ESP32-P4 + LVGL 9.6 + AXS15260 (HL062CTIPS-M 452x1280 MIPI-DSI)
 *
 * 目标板：Esp32p4-Aibox（ESP32-P4NRW32 rev3.2，16MB Flash / 32MB PSRAM）
 * 屏幕  ：HL062CTIPS-M，6.2" IPS，452x1280，AXS15260，RAMless，2-lane MIPI-DSI
 * 背光  ：SY7200 升压，EN/PWM 由 GPIO30 控制（LCD_BL 网络）
 * 复位  ：LCD_RST = GPIO26（与 TP_RST 短接）
 *
 * 数据通路（与已验证的 esp32-p4-c5-aibox-mipi_lcd 工程一致）：
 *   LVGL 渲染 RGB888 局部缓冲 -> esp_lcd DPI panel (DMA2D) 拷贝到 PSRAM 帧缓存
 *   -> DSI 以 2 lane @ 1000Mbps、48MHz 像素时钟持续扫描输出（面板无 GRAM）
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_ldo_regulator.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/ppa.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_axs15260.h"
#include "esp_lcd_touch_axs15260.h"
#include "lvgl.h"
#include "xpk_fonts.h"
#include "xpk_player.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "app_entry.h"
#include "esp_system.h"

static const char *TAG = "p4_player";

/* ------------------------------------------------------------------ */
/* 硬件参数（来自 Esp32p4-Aibox 原理图 + HL062CTIPS-M 规格书）          */
/* ------------------------------------------------------------------ */
#define LCD_H_RES               452
#define LCD_V_RES               1280
#define UI_H_RES                1280
#define UI_V_RES                452

#define XPK_GAME_PATH           "/sdcard/ginka_p4_rgb888_1280x452.xpk"

#define LCD_RST_GPIO            26      /* IO26 -> LCD_RST                */
#define LCD_BL_GPIO             30      /* IO30 -> LCD_BL -> BL_CTR       */

#define LCD_DSI_LANE_MBPS       1000    /* 已验证值：2 lane @ 1000Mbps    */
#define LCD_DPI_CLOCK_MHZ       48      /* 已验证值：约 47Hz 刷新         */

#define LCD_BL_PWM_HZ           5000
#define LCD_BL_DUTY_PERCENT     70      /* 0~100，按需调整                 */

/* LVGL renders the complete 1280x452 UI in RGB888.  Flush transposes it to a
 * physical 452x1280 RGB888 buffer; no LVGL matrix rotation and no RGB565. */
#define LVGL_BUF_SIZE           (UI_H_RES * UI_V_RES * 3)
#define ROT_BUF_SIZE            (LCD_H_RES * LCD_V_RES * 3)

static esp_lcd_panel_handle_t s_panel;      /* vendor 包装句柄（控制命令用） */
static esp_lcd_panel_handle_t s_dpi_panel;  /* 真正的 DPI 面板（绘制/回调）  */
static lv_display_t *s_disp;
static uint8_t *s_rot_buf;                  /* physical 452x1280 RGB888 */
static ppa_client_handle_t s_ppa;
static lv_image_dsc_t s_bg_dsc;
static xpk_smoke_view_t s_xpk_view;
static lv_obj_t *s_bg_obj;
static lv_obj_t *s_title_label;
static lv_obj_t *s_speaker_label;
static lv_obj_t *s_text_label;
static lv_obj_t *s_foot_label;

#define GAME_COUNT 4
static const char *const s_game_paths[GAME_COUNT] = {
    "/sdcard/kinsenka_p4_rgb888_1280x452.xpk",
    "/sdcard/ginka_p4_rgb888_1280x452.xpk",
    "/sdcard/valktune_p4_rgb888_1280x452.xpk",
    "/sdcard/atri_p4_rgb888_1280x452.xpk",
};
static char s_game_titles[GAME_COUNT][XPK_SMOKE_TITLE_CAP];
static uint32_t s_game_line_counts[GAME_COUNT];
static int s_active_game = -1;
static bool s_in_reader;

#define BACKLOG_CAP 64
#define BACKLOG_PAGE_SIZE 3
typedef struct {
    char speaker[128];
    char text[1024];
} backlog_entry_t;
static backlog_entry_t *s_backlog;
static int s_backlog_count;
static int s_backlog_next;
static int s_log_page;
static lv_obj_t *s_modal;
static lv_obj_t *s_log_text_label;
static lv_obj_t *s_log_page_label;
static bool s_modal_open;
static char s_log_render[8192];

/* AXS15260 touch (I2C0, 0x3B). */
static axs15260_touch_handle_t s_touch;
static lv_indev_t *s_indev;
static TaskHandle_t s_touch_task;
static volatile int16_t s_touch_x;
static volatile int16_t s_touch_y;
static volatile bool s_touch_pressed;
static bool s_last_touch_pressed;

/* ------------------------------------------------------------------ */
/* 背光（LEDC PWM -> SY7200 EN/PWM）                                   */
/* ------------------------------------------------------------------ */
static void backlight_init(void)
{
    ledc_timer_config_t timer_cfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = LCD_BL_PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    ledc_channel_config_t ch_cfg = {
        .gpio_num = LCD_BL_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));
}

static void backlight_set_percent(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = (1023 * percent) / 100;
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0));
}

/* ------------------------------------------------------------------ */
/* LVGL 显示端口                                                       */
/* ------------------------------------------------------------------ */
static uint32_t lv_tick_get_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

/* DMA2D 把 LVGL 缓冲拷进帧缓存完成后，在中断里通知 LVGL 可以继续 */
static bool on_color_trans_done(esp_lcd_panel_handle_t panel,
                                esp_lcd_dpi_panel_event_data_t *edata,
                                void *user_ctx)
{
    lv_display_t *disp = (lv_display_t *)user_ctx;
    lv_display_flush_ready(disp);
    return false;
}

/* Fallback only: the normal path is the P4 PPA hardware SRM below. */
static void transpose_rgb888_cpu(const uint8_t *px_map)
{
    for (int y = 0; y < UI_V_RES; ++y) {
        const uint8_t *src_row = px_map + (size_t)y * UI_H_RES * 3u;
        for (int x = 0; x < UI_H_RES; ++x) {
            const uint8_t *src = src_row + (size_t)x * 3u;
            uint8_t *dst = s_rot_buf +
                           ((size_t)x * LCD_H_RES + (LCD_H_RES - 1 - y)) * 3u;
            /* LVGL RGB888 memory order equals the DPI/PPA RGB888 order:
             * pass the channels through unchanged (images are converted
             * from XPK R,G,B to LVGL B,G,R at load time). */
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        }
    }
}

static void lv_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    static bool first_flush = true;

    /* Normal path: P4 PPA hardware rotation from LVGL RGB888 into the physical
     * 452x1280 RGB888 buffer; then DMA2D/DPI sends it to the panel.  Never
     * use LVGL matrix rotation on this RAMless panel (mis-scaled flush strips
     * cause horizontal-screen garbling). */
    esp_err_t rotate_err = s_ppa ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (s_ppa) {
        ppa_srm_oper_config_t op = {
            .in = {
                .buffer = px_map,
                .pic_w = UI_H_RES, .pic_h = UI_V_RES,
                .block_w = UI_H_RES, .block_h = UI_V_RES,
                .block_offset_x = 0, .block_offset_y = 0,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
            },
            .out = {
                .buffer = s_rot_buf,
                .buffer_size = ROT_BUF_SIZE,
                .pic_w = LCD_H_RES, .pic_h = LCD_V_RES,
                .block_offset_x = 0, .block_offset_y = 0,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
            },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
            .scale_x = 1.0f, .scale_y = 1.0f,
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        rotate_err = ppa_do_scale_rotate_mirror(s_ppa, &op);
    }
    if (rotate_err != ESP_OK) {
        static bool warned;
        if (!warned) {
            warned = true;
            ESP_LOGW(TAG, "PPA rotate failed (%s); using CPU transpose fallback",
                     esp_err_to_name(rotate_err));
        }
        transpose_rgb888_cpu(px_map);
    }

    esp_lcd_panel_handle_t panel = s_dpi_panel ? s_dpi_panel : s_panel;
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, 0, 0,
                                              LCD_H_RES, LCD_V_RES, s_rot_buf);
    if (err == ESP_OK && first_flush) {
        first_flush = false;
        ESP_LOGI(TAG, "first RGB888 frame PPA-rotated and DMA-flushed (%dx%d -> %dx%d)",
                 UI_H_RES, UI_V_RES, LCD_H_RES, LCD_V_RES);
    }
    if (err != ESP_OK) {
        /* 正常不会发生：上一笔 DMA 未完成。放行避免 LVGL 卡死 */
        ESP_LOGE(TAG, "draw_bitmap failed: %s", esp_err_to_name(err));
        lv_display_flush_ready(disp);
    }
}

static void lvgl_port_init(void)
{
    lv_init();
    lv_tick_set_cb(lv_tick_get_ms);
    ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
    };
    ESP_ERROR_CHECK(ppa_register_client(&ppa_cfg, &s_ppa));

    /* Render the logical landscape UI directly at 1280x452.  The physical
     * panel stays portrait 452x1280; lv_flush_cb transposes RGB888 pixels. */
    s_disp = lv_display_create(UI_H_RES, UI_V_RES);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB888);

    void *buf1 = heap_caps_aligned_alloc(64, LVGL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    s_rot_buf = heap_caps_aligned_alloc(64, ROT_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!buf1 || !s_rot_buf) {
        ESP_LOGE(TAG, "no memory for RGB888 frame buffers (%d + %d bytes)",
                 LVGL_BUF_SIZE, ROT_BUF_SIZE);
        abort();
    }
    lv_display_set_buffers(s_disp, buf1, NULL, LVGL_BUF_SIZE, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(s_disp, lv_flush_cb);
}

/* ------------------------------------------------------------------ */
/* 面板 + DSI 初始化                                                   */
/* ------------------------------------------------------------------ */
static void display_init(void)
{
    /* 1) 背光先关（LEDC 已在 app_main 里初始化为 0 占空比） */
    backlight_set_percent(0);

    /* 2) MIPI DSI PHY 供电（P4 内部 LDO 通道 3，2.5V） */
    esp_ldo_channel_handle_t ldo_mipi_phy = NULL;
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = 3,
        .voltage_mv = 2500,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo_cfg, &ldo_mipi_phy));

    /* 3) 手动复位：低 10ms -> 高 170ms（AXS15260 上电时序） */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << LCD_RST_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&rst_cfg));
    gpio_set_level(LCD_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(LCD_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(170));

    /* 4) DSI 总线：2 lane @ 1000Mbps */
    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    esp_lcd_dsi_bus_config_t bus_cfg = AXS15260_PANEL_BUS_DSI_2CH_CONFIG();
    /* 0 = 让 IDF 按芯片版本选择：rev<3 用 PLL_F20M，rev>=3 用 XTAL。
     * 组件宏里的 MIPI_DSI_PHY_CLK_SRC_DEFAULT 是 legacy F20M，在 rev3.2 上会 abort。 */
    bus_cfg.phy_clk_src = 0;
    bus_cfg.lane_bit_rate_mbps = LCD_DSI_LANE_MBPS;
    ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus));

    /* 5) DBI 命令通道 */
    esp_lcd_panel_io_handle_t dbi_io = NULL;
    esp_lcd_dbi_io_config_t dbi_cfg = AXS15260_PANEL_IO_DBI_CONFIG();
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &dbi_io));

    /* 6) DPI 视频模式：452x1280，RGB888，1 个 PSRAM 帧缓存 + DMA2D */
    esp_lcd_dpi_panel_config_t dpi_cfg =
        AXS15260_452_1280_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB888);
    dpi_cfg.dpi_clock_freq_mhz = LCD_DPI_CLOCK_MHZ;
    dpi_cfg.num_fbs = 1;
    dpi_cfg.in_color_format = LCD_COLOR_FMT_RGB888;
    dpi_cfg.out_color_format = LCD_COLOR_FMT_RGB888;

    axs15260_vendor_config_t vendor_cfg = {
        .mipi_config = {
            .dsi_bus = dsi_bus,
            .dpi_config = &dpi_cfg,
            .lane_num = 2,
        },
        .flags = { .use_mipi_interface = 1 },
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        /* 复位已在上电时序里手动完成，这里禁止驱动重复复位 */
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 24,           /* 3Ah = 0x77 (RGB888) */
        .vendor_config = &vendor_cfg,
    };

    ESP_ERROR_CHECK(esp_lcd_new_panel_axs15260(dbi_io, &panel_cfg, &s_panel));

    /* 7) 启动 DPI 视频流 + 开显示 */
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    s_dpi_panel = esp_lcd_axs15260_get_dpi_panel(s_panel);
    if (s_dpi_panel == NULL) {
        ESP_LOGE(TAG, "get DPI panel failed");
        abort();
    }

    /* 8) 注册 DMA 完成回调，让 LVGL 知道一笔 flush 结束 */
    esp_lcd_dpi_panel_event_callbacks_t cbs = {
        .on_color_trans_done = on_color_trans_done,
    };
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_register_event_callbacks(s_dpi_panel, &cbs, s_disp));

    ESP_LOGI(TAG, "AXS15260 panel ready: %dx%d, 2-lane DSI @%dMbps, dpi %dMHz, RGB888",
             LCD_H_RES, LCD_V_RES, LCD_DSI_LANE_MBPS, LCD_DPI_CLOCK_MHZ);
}

/* ------------------------------------------------------------------ */
/* Player smoke-test UI: first line of GINKA, image + text side panel */
/* ------------------------------------------------------------------ */
static void log_button_cb(lv_event_t *e);
static void save_button_cb(lv_event_t *e);
static void load_button_cb(lv_event_t *e);
static void quick_save_button_cb(lv_event_t *e);
static void quick_load_button_cb(lv_event_t *e);
static void backlog_clear(void);
static void backlog_append(const xpk_smoke_view_t *view);

/* Shared small button style for the reader toolbar and modal footer. */
static lv_obj_t *make_button(lv_obj_t *parent, const char *text,
                             int32_t x, int32_t y, int32_t w, int32_t h,
                             lv_event_cb_t cb, void *userdata)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x152840), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_90, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x294568), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x3F5672), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xD9B86A), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 7, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, userdata);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xDDE7F3), 0);
    lv_obj_center(label);
    return btn;
}

static bool reader_controls_hit(int32_t x, int32_t y)
{
    /* y=404..442, x=778..1260: 历史 / 快存 / 快读 / 存档 / 读档. */
    return y >= 396 && x >= 770;
}

static const lv_font_t *choose_text_font(const char *text)
{
    size_t chars = 0;
    for (const unsigned char *p = (const unsigned char *)text; p && *p; ++p) {
        if ((*p & 0xC0) != 0x80) {
            chars++;
        }
    }
    /* 40px fits about six lines in the 476px panel; longer lines fall back
     * to 24px so they stay inside the card. */
    return chars <= 58 ? &lyrics_font_40 : &lyrics_font_24;
}

static void create_player_ui(const xpk_smoke_view_t *view)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x05080D), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);

    memset(&s_bg_dsc, 0, sizeof(s_bg_dsc));
    s_bg_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_bg_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
    s_bg_dsc.header.w = view->width;
    s_bg_dsc.header.h = view->height;
    s_bg_dsc.header.stride = (uint32_t)view->width * 3u;
    s_bg_dsc.data_size = (uint32_t)view->width * view->height * 3u;
    s_bg_dsc.data = view->pixels;

    s_bg_obj = lv_image_create(scr);
    lv_image_set_src(s_bg_obj, &s_bg_dsc);
    lv_obj_set_pos(s_bg_obj, 0, 0);

    int32_t panel_width = UI_H_RES - view->width;
    lv_obj_t *panel = lv_obj_create(scr);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, panel_width, UI_V_RES);
    lv_obj_set_pos(panel, view->width, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x0A111C), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x3F4A5A), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_pad_left(panel, 24, 0);
    lv_obj_set_style_pad_right(panel, 24, 0);
    lv_obj_set_style_pad_top(panel, 22, 0);
    lv_obj_set_style_pad_bottom(panel, 20, 0);
    lv_obj_set_style_pad_row(panel, 14, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    int32_t inner_width = panel_width - 48;
    s_title_label = lv_label_create(panel);
    lv_label_set_text(s_title_label, view->title[0] ? view->title : "XPK");
    lv_obj_set_style_text_font(s_title_label, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xD9B86A), 0);
    lv_obj_set_width(s_title_label, inner_width);
    lv_label_set_long_mode(s_title_label, LV_LABEL_LONG_WRAP);

    lv_obj_t *bar = lv_obj_create(panel);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 54, 3);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0xD9B86A), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    s_speaker_label = lv_label_create(panel);
    lv_label_set_text(s_speaker_label, view->speaker[0] ? view->speaker : " ");
    lv_obj_set_style_text_font(s_speaker_label, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(s_speaker_label, lv_color_hex(0xE8C577), 0);
    lv_obj_set_width(s_speaker_label, inner_width);
    lv_label_set_long_mode(s_speaker_label, LV_LABEL_LONG_WRAP);

    s_text_label = lv_label_create(panel);
    lv_label_set_text(s_text_label, view->text);
    lv_obj_set_style_text_font(s_text_label, choose_text_font(view->text), 0);
    lv_obj_set_style_text_color(s_text_label, lv_color_hex(0xE8EDF4), 0);
    lv_obj_set_style_text_line_space(s_text_label, 6, 0);
    lv_obj_set_width(s_text_label, inner_width);
    lv_label_set_long_mode(s_text_label, LV_LABEL_LONG_WRAP);

    s_foot_label = lv_label_create(scr);
    lv_label_set_text_fmt(s_foot_label, "XPK1  |  line %lu / %lu  |  image #%lu  %ux%u RGB888",
                          (unsigned long)view->global_line,
                          (unsigned long)view->total_line_count,
                          (unsigned long)view->image_asset_id,
                          (unsigned)view->width, (unsigned)view->height);
    lv_obj_set_style_text_font(s_foot_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_foot_label, lv_color_hex(0xC0CCD8), 0);
    lv_obj_set_style_bg_color(s_foot_label, lv_color_hex(0x05080D), 0);
    lv_obj_set_style_bg_opa(s_foot_label, LV_OPA_70, 0);
    lv_obj_align(s_foot_label, LV_ALIGN_BOTTOM_LEFT, 8, -8);

    make_button(scr, "历史", 778, 404, 90, 38, log_button_cb, NULL);
    make_button(scr, "快存", 876, 404, 90, 38, quick_save_button_cb, NULL);
    make_button(scr, "快读", 974, 404, 90, 38, quick_load_button_cb, NULL);
    make_button(scr, "存档", 1072, 404, 90, 38, save_button_cb, NULL);
    make_button(scr, "读档", 1170, 404, 90, 38, load_button_cb, NULL);

    ESP_LOGI(TAG, "player UI created, LVGL version %d.%d.%d; panel width=%ld",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH,
             (long)panel_width);
}

static void create_message_ui(const char *message)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0A111C), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_t *label = lv_label_create(scr);
    lv_label_set_text(label, message);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_width(label, 1120);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_center(label);
}

/* ------------------------------------------------------------------ */
/* Backlog ring buffer + NVS progress                                    */
/* ------------------------------------------------------------------ */
static void backlog_clear(void)
{
    s_backlog_count = 0;
    s_backlog_next = 0;
    s_log_page = 0;
}

static void backlog_append(const xpk_smoke_view_t *view)
{
    if (!s_backlog || !view) {
        return;
    }
    backlog_entry_t *entry = &s_backlog[s_backlog_next];
    snprintf(entry->speaker, sizeof(entry->speaker), "%.*s",
             (int)sizeof(entry->speaker) - 1, view->speaker);
    snprintf(entry->text, sizeof(entry->text), "%.*s",
             (int)sizeof(entry->text) - 1, view->text);
    s_backlog_next = (s_backlog_next + 1) % BACKLOG_CAP;
    if (s_backlog_count < BACKLOG_CAP) {
        s_backlog_count++;
    }
}

static void progress_key(int game, bool quick, char *key, size_t cap)
{
    snprintf(key, cap, "%c%d", quick ? 'q' : 'g', game);
}

static bool progress_load_slot(int game, bool quick, uint32_t *line)
{
    if (game < 0 || game >= GAME_COUNT || !line) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open("xp3", NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    char key[8];
    progress_key(game, quick, key, sizeof(key));
    uint32_t value = 0;
    esp_err_t err = nvs_get_u32(handle, key, &value);
    nvs_close(handle);
    if (err != ESP_OK) {
        return false;
    }
    *line = value;
    return true;
}

static bool progress_save_slot(int game, bool quick, uint32_t line)
{
    if (game < 0 || game >= GAME_COUNT) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open("xp3", NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    char key[8];
    progress_key(game, quick, key, sizeof(key));
    esp_err_t err = nvs_set_u32(handle, key, line);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
}

/* Manual save/load slot: only the Save button writes it. */
static bool progress_load(int game, uint32_t *line)
{
    return progress_load_slot(game, false, line);
}

static bool progress_save(int game, uint32_t line)
{
    return progress_save_slot(game, false, line);
}

/* Quick save/load slot: QSave button and periodic auto-save write it. */
static bool quick_load(int game, uint32_t *line)
{
    return progress_load_slot(game, true, line);
}

static bool quick_save(int game, uint32_t line)
{
    return progress_save_slot(game, true, line);
}

/* ------------------------------------------------------------------ */
/* Game selection menu                                                  */
/* ------------------------------------------------------------------ */
static void launcher_button_cb(lv_event_t *e);
static void show_launcher(void);

static void game_button_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= GAME_COUNT) {
        return;
    }
    if (s_xpk_view.pixels) {
        xpk_smoke_view_free(&s_xpk_view);
    }
    memset(&s_xpk_view, 0, sizeof(s_xpk_view));
    esp_err_t err = xpk_load_view_at(s_game_paths[idx], 0, &s_xpk_view, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "game %d open failed: %s", idx, esp_err_to_name(err));
        return;
    }
    s_active_game = idx;
    backlog_clear();
    backlog_append(&s_xpk_view);
    lv_obj_t *reader = lv_obj_create(NULL);
    if (!reader) {
        ESP_LOGE(TAG, "no LVGL screen for reader");
        return;
    }
    lv_screen_load(reader);
    create_player_ui(&s_xpk_view);
    s_in_reader = true;
    ESP_LOGI(TAG, "selected game %d: %s (%lu lines)", idx, s_game_titles[idx],
             (unsigned long)s_game_line_counts[idx]);
}

static void show_menu(void)
{
    s_in_reader = false;
    if (s_xpk_view.pixels) {
        xpk_smoke_view_free(&s_xpk_view);
    }
    memset(&s_xpk_view, 0, sizeof(s_xpk_view));

    lv_obj_t *scr = lv_obj_create(NULL);
    if (!scr) {
        ESP_LOGE(TAG, "no LVGL screen for menu");
        return;
    }
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x05080D), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);

    lv_obj_t *hdr = lv_label_create(scr);
    lv_label_set_text(hdr, "XP3 PLAYER");
    lv_obj_set_style_text_font(hdr, &lyrics_font_40, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0xD9B86A), 0);
    lv_obj_set_pos(hdr, 38, 24);

    make_button(scr, "启动器", 1080, 20, 158, 38, launcher_button_cb, NULL);

    const int card_w = 588;
    const int card_h = 140;
    for (int i = 0; i < GAME_COUNT; ++i) {
        uint32_t lines = 0;
        esp_err_t err = xpk_read_meta(s_game_paths[i], s_game_titles[i],
                                      sizeof(s_game_titles[i]), &lines);
        if (err != ESP_OK) {
            snprintf(s_game_titles[i], sizeof(s_game_titles[i]), "读取失败 (%d)", i + 1);
            lines = 0;
        }
        s_game_line_counts[i] = lines;
        uint32_t saved = 0;
        bool has_saved = progress_load(i, &saved) && saved > 0 && saved < lines;
        uint32_t quick = 0;
        bool has_quick = quick_load(i, &quick) && quick > 0 && quick < lines;

        int col = i % 2;
        int row = i / 2;
        lv_obj_t *btn = lv_button_create(scr);
        lv_obj_remove_style_all(btn);
        lv_obj_set_size(btn, card_w, card_h);
        lv_obj_set_pos(btn, 38 + col * (card_w + 18), 106 + row * 154);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x132238), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x223B5B), LV_STATE_PRESSED);
        lv_obj_set_style_border_color(btn, lv_color_hex(0x3E536E), 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(0xD9B86A), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_radius(btn, 14, 0);
        lv_obj_set_style_pad_left(btn, 26, 0);
        lv_obj_set_style_pad_right(btn, 20, 0);
        lv_obj_set_style_pad_top(btn, 18, 0);
        lv_obj_set_style_pad_bottom(btn, 14, 0);
        lv_obj_set_style_pad_row(btn, 4, 0);
        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START);
        lv_obj_add_event_cb(btn, game_button_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *title = lv_label_create(btn);
        lv_label_set_text(title, s_game_titles[i]);
        lv_obj_set_style_text_font(title, &lyrics_font_40, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0xEDF2F8), 0);
        lv_obj_set_width(title, card_w - 50);
        lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);

        lv_obj_t *count = lv_label_create(btn);
        if (lines) {
            if (has_saved || has_quick) {
                char sub[160];
                size_t used = (size_t)snprintf(sub, sizeof(sub), "共 %lu 句",
                                               (unsigned long)lines);
                if (has_saved) {
                    used += (size_t)snprintf(sub + used, sizeof(sub) - used,
                                             "\n存档 line %lu", (unsigned long)saved);
                }
                if (has_quick && used < sizeof(sub)) {
                    snprintf(sub + used, sizeof(sub) - used,
                             "%s快存 line %lu", has_saved ? " · " : "\n",
                             (unsigned long)quick);
                }
                lv_label_set_text(count, sub);
            } else {
                lv_label_set_text_fmt(count, "共 %lu 句", (unsigned long)lines);
            }
        } else {
            lv_label_set_text(count, "未找到 XPK 或读取失败");
        }
        lv_obj_set_style_text_font(count, &lyrics_font_24, 0);
        lv_obj_set_style_text_color(count, lv_color_hex(0x93A6BD), 0);
        lv_obj_set_width(count, card_w - 50);
        lv_label_set_long_mode(count, LV_LABEL_LONG_WRAP);
    }

    lv_obj_t *foot = lv_label_create(scr);
    lv_label_set_text(foot, "ESP32-P4  ·  XPK1 RGB888  ·  触摸翻页");
    lv_obj_set_style_text_font(foot, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(foot, lv_color_hex(0x62758D), 0);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -6);

    lv_screen_load(scr);
    ESP_LOGI(TAG, "game menu ready (%d entries)", GAME_COUNT);
}

/* ------------------------------------------------------------------ */
/* Top-level app launcher                                                */
/* ------------------------------------------------------------------ */
static void launcher_lyrics_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "launcher -> lyrics screen (persist boot mode, restart)");
    app_mode_set(APP_MODE_LYRICS);
    vTaskDelay(pdMS_TO_TICKS(80));
    esp_restart();
}

static void launcher_xpk_cb(lv_event_t *e)
{
    (void)e;
    show_menu();
}

static void launcher_button_cb(lv_event_t *e)
{
    (void)e;
    show_launcher();
}

static void launcher_card(lv_obj_t *scr, int col, const char *title_text,
                          const char *subtitle, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 560, 248);
    lv_obj_set_pos(btn, 70 + col * 580, 126);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x132238), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x223B5B), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x3E536E), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xD9B86A), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_pad_left(btn, 32, 0);
    lv_obj_set_style_pad_right(btn, 28, 0);
    lv_obj_set_style_pad_top(btn, 28, 0);
    lv_obj_set_style_pad_bottom(btn, 24, 0);
    lv_obj_set_style_pad_row(btn, 14, 0);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = lv_label_create(btn);
    lv_label_set_text(title, title_text);
    lv_obj_set_style_text_font(title, &lyrics_font_40, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xEDF2F8), 0);
    lv_obj_set_width(title, 500);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);

    lv_obj_t *bar = lv_obj_create(btn);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 62, 3);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0xD9B86A), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    lv_obj_t *sub = lv_label_create(btn);
    lv_label_set_text(sub, subtitle);
    lv_obj_set_style_text_font(sub, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x93A6BD), 0);
    lv_obj_set_width(sub, 500);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_WRAP);
}

static void show_launcher(void)
{
    s_in_reader = false;
    if (s_xpk_view.pixels) {
        xpk_smoke_view_free(&s_xpk_view);
    }
    memset(&s_xpk_view, 0, sizeof(s_xpk_view));

    lv_obj_t *scr = lv_obj_create(NULL);
    if (!scr) {
        ESP_LOGE(TAG, "no LVGL screen for launcher");
        return;
    }
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x05080D), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);

    lv_obj_t *hdr = lv_label_create(scr);
    lv_label_set_text(hdr, "APP LAUNCHER");
    lv_obj_set_style_text_font(hdr, &lyrics_font_40, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0xD9B86A), 0);
    lv_obj_set_pos(hdr, 42, 24);

    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, "ESP32-P4 · 选择要打开的应用");
    lv_obj_set_style_text_font(hint, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x93A6BD), 0);
    lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, -42, 38);

    launcher_card(scr, 0, "XP3 阅读器", "XPK1 · 四款游戏\n历史记录 · 存档 / 快存", launcher_xpk_cb);
    launcher_card(scr, 1, "歌词屏", "音乐歌词 · 时钟 / 天气\n设置页面", launcher_lyrics_cb);

    lv_obj_t *foot = lv_label_create(scr);
    lv_label_set_text(foot, "触摸卡片进入  ·  两套显示后端经重启安全切换");
    lv_obj_set_style_text_font(foot, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(foot, lv_color_hex(0x62758D), 0);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -22);

    lv_screen_load(scr);
    ESP_LOGI(TAG, "app launcher ready");
}

/* ------------------------------------------------------------------ */
/* Player line navigation + AXS15260 touch                              */
/* ------------------------------------------------------------------ */
static void update_player_labels(const xpk_smoke_view_t *view)
{
    lv_label_set_text(s_title_label, view->title[0] ? view->title : "XPK");
    lv_label_set_text(s_speaker_label, view->speaker[0] ? view->speaker : " ");
    lv_label_set_text(s_text_label, view->text);
    lv_obj_set_style_text_font(s_text_label, choose_text_font(view->text), 0);
    lv_label_set_text_fmt(s_foot_label,
                          "XPK1  |  line %lu / %lu  |  image #%lu  %ux%u RGB888",
                          (unsigned long)view->global_line,
                          (unsigned long)view->total_line_count,
                          (unsigned long)view->image_asset_id,
                          (unsigned)view->width, (unsigned)view->height);
}

static bool player_load_line(uint32_t line)
{
    uint32_t old_image = s_xpk_view.image_asset_id;
    const char *path = (s_active_game >= 0 && s_active_game < GAME_COUNT)
                           ? s_game_paths[s_active_game] : XPK_GAME_PATH;
    esp_err_t err = xpk_load_view_at(path, line, &s_xpk_view, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "load line %lu failed: %s", (unsigned long)line, esp_err_to_name(err));
        return false;
    }
    update_player_labels(&s_xpk_view);
    if (s_xpk_view.image_asset_id != old_image) {
        memset(&s_bg_dsc, 0, sizeof(s_bg_dsc));
        s_bg_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_bg_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
        s_bg_dsc.header.w = s_xpk_view.width;
        s_bg_dsc.header.h = s_xpk_view.height;
        s_bg_dsc.header.stride = (uint32_t)s_xpk_view.width * 3u;
        s_bg_dsc.data_size = (uint32_t)s_xpk_view.width * s_xpk_view.height * 3u;
        s_bg_dsc.data = s_xpk_view.pixels;
        lv_image_set_src(s_bg_obj, &s_bg_dsc);
        lv_obj_invalidate(s_bg_obj);
    }
    ESP_LOGI(TAG, "tap -> line %lu, image #%lu", (unsigned long)line,
             (unsigned long)s_xpk_view.image_asset_id);
    return true;
}

static void player_next_line(void)
{
    if (!s_in_reader || !s_xpk_view.pixels || s_xpk_view.total_line_count == 0) {
        return;
    }
    uint32_t next = s_xpk_view.global_line + 1;
    if (next >= s_xpk_view.total_line_count) {
        next = 0;
    }
    if (player_load_line(next)) {
        backlog_append(&s_xpk_view);
        if (next == 0 || (next % 8) == 0) {
            quick_save(s_active_game, next);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Backlog overlay + save/load toolbar callbacks                       */
/* ------------------------------------------------------------------ */
static void modal_close_cb(lv_event_t *e)
{
    (void)e;
    s_modal_open = false;
    if (s_modal) {
        lv_obj_delete(s_modal);
        s_modal = NULL;
    }
    s_log_text_label = NULL;
    s_log_page_label = NULL;
}

static void backlog_render_page(void)
{
    if (!s_log_text_label) {
        return;
    }
    int pages = (s_backlog_count + BACKLOG_PAGE_SIZE - 1) / BACKLOG_PAGE_SIZE;
    if (pages < 1) {
        pages = 1;
    }
    if (s_log_page < 0) {
        s_log_page = 0;
    }
    if (s_log_page >= pages) {
        s_log_page = pages - 1;
    }

    size_t used = 0;
    s_log_render[0] = '\0';
    if (s_backlog_count == 0 || !s_backlog) {
        snprintf(s_log_render, sizeof(s_log_render), "暂无历史记录。");
    } else {
        int first = s_log_page * BACKLOG_PAGE_SIZE;
        int end = first + BACKLOG_PAGE_SIZE;
        if (end > s_backlog_count) {
            end = s_backlog_count;
        }
        for (int i = first; i < end; ++i) {
            int age = s_backlog_count - 1 - i;   /* newest entry is age 0 */
            int idx = (s_backlog_next - 1 - age) % BACKLOG_CAP;
            if (idx < 0) {
                idx += BACKLOG_CAP;
            }
            const backlog_entry_t *entry = &s_backlog[idx];
            int wrote;
            if (entry->speaker[0]) {
                wrote = snprintf(s_log_render + used, sizeof(s_log_render) - used,
                                 "%s：%s\n\n", entry->speaker, entry->text);
            } else {
                wrote = snprintf(s_log_render + used, sizeof(s_log_render) - used,
                                 "%s\n\n", entry->text);
            }
            if (wrote < 0) {
                break;
            }
            used += (size_t)wrote;
            if (used >= sizeof(s_log_render)) {
                used = sizeof(s_log_render) - 1;
                break;
            }
        }
    }
    lv_label_set_text(s_log_text_label, s_log_render);
    if (s_log_page_label) {
        lv_label_set_text_fmt(s_log_page_label, "第 %d / %d 页", s_log_page + 1, pages);
    }
}

static void backlog_page_cb(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    s_log_page += delta;
    backlog_render_page();
}

static void log_button_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal_open) {
        return;
    }
    s_log_page = s_backlog_count > 0
                     ? (s_backlog_count - 1) / BACKLOG_PAGE_SIZE : 0;
    s_modal_open = true;

    lv_obj_t *scr = lv_screen_active();
    s_modal = lv_obj_create(scr);
    lv_obj_remove_style_all(s_modal);
    lv_obj_set_pos(s_modal, 0, 0);
    lv_obj_set_size(s_modal, UI_H_RES, UI_V_RES);
    lv_obj_set_style_bg_color(s_modal, lv_color_hex(0x05080D), 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_modal);
    lv_label_set_text(title, "BACKLOG · 历史记录");
    lv_obj_set_style_text_font(title, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xD9B86A), 0);
    lv_obj_set_pos(title, 28, 14);

    s_log_page_label = lv_label_create(s_modal);
    lv_obj_set_style_text_font(s_log_page_label, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(s_log_page_label, lv_color_hex(0x93A6BD), 0);
    lv_obj_align(s_log_page_label, LV_ALIGN_TOP_RIGHT, -28, 16);

    s_log_text_label = lv_label_create(s_modal);
    lv_label_set_long_mode(s_log_text_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(s_log_text_label, 28, 58);
    lv_obj_set_size(s_log_text_label, UI_H_RES - 56, 332);
    lv_obj_set_style_text_font(s_log_text_label, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(s_log_text_label, lv_color_hex(0xE8EDF4), 0);
    lv_obj_set_style_text_line_space(s_log_text_label, 4, 0);

    make_button(s_modal, "上一页", 850, 404, 120, 38, backlog_page_cb, (void *)(intptr_t)-1);
    make_button(s_modal, "下一页", 984, 404, 120, 38, backlog_page_cb, (void *)(intptr_t)1);
    make_button(s_modal, "关闭", 1130, 404, 120, 38, modal_close_cb, NULL);
    backlog_render_page();
    ESP_LOGI(TAG, "backlog opened: %d entries, page %d", s_backlog_count, s_log_page);
}

static void save_button_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal_open || s_active_game < 0) {
        return;
    }
    if (progress_save(s_active_game, s_xpk_view.global_line)) {
        lv_label_set_text_fmt(s_foot_label, "已存档  ·  line %lu / %lu",
                              (unsigned long)s_xpk_view.global_line,
                              (unsigned long)s_xpk_view.total_line_count);
        ESP_LOGI(TAG, "saved game %d at line %lu", s_active_game,
                 (unsigned long)s_xpk_view.global_line);
    } else {
        lv_label_set_text(s_foot_label, "存档失败：NVS 写入错误");
    }
}

static void load_button_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal_open || s_active_game < 0) {
        return;
    }
    uint32_t line = 0;
    if (!progress_load(s_active_game, &line) ||
        line >= s_xpk_view.total_line_count) {
        lv_label_set_text(s_foot_label, "没有可用存档");
        ESP_LOGW(TAG, "load: no valid save for game %d", s_active_game);
        return;
    }
    if (player_load_line(line)) {
        backlog_clear();
        backlog_append(&s_xpk_view);
        ESP_LOGI(TAG, "loaded game %d at line %lu", s_active_game, (unsigned long)line);
    } else {
        lv_label_set_text(s_foot_label, "读档失败");
    }
}

static void quick_save_button_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal_open || s_active_game < 0) {
        return;
    }
    if (quick_save(s_active_game, s_xpk_view.global_line)) {
        lv_label_set_text_fmt(s_foot_label, "已快速存档  ·  line %lu / %lu",
                              (unsigned long)s_xpk_view.global_line,
                              (unsigned long)s_xpk_view.total_line_count);
        ESP_LOGI(TAG, "quick-saved game %d at line %lu", s_active_game,
                 (unsigned long)s_xpk_view.global_line);
    } else {
        lv_label_set_text(s_foot_label, "快存失败：NVS 写入错误");
    }
}

static void quick_load_button_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal_open || s_active_game < 0) {
        return;
    }
    uint32_t line = 0;
    if (!quick_load(s_active_game, &line) ||
        line >= s_xpk_view.total_line_count) {
        lv_label_set_text(s_foot_label, "没有快速存档");
        ESP_LOGW(TAG, "quick-load: no valid save for game %d", s_active_game);
        return;
    }
    if (player_load_line(line)) {
        backlog_clear();
        backlog_append(&s_xpk_view);
        ESP_LOGI(TAG, "quick-loaded game %d at line %lu", s_active_game,
                 (unsigned long)line);
    } else {
        lv_label_set_text(s_foot_label, "快读失败");
    }
}

static void touch_isr(axs15260_touch_handle_t handle, void *user_data)
{
    (void)handle;
    (void)user_data;
    if (s_touch_task) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(s_touch_task, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

static void touch_task(void *arg)
{
    (void)arg;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        do {
            axs15260_touch_data_t td = { 0 };
            if (axs15260_touch_read(s_touch, &td) != ESP_OK || td.point_num == 0) {
                continue;
            }
            /* physical 452x1280 -> logical 1280x452, same mapping as lyrics */
            int32_t lx = td.points[0].y;
            int32_t ly = (LCD_H_RES - 1) - td.points[0].x;
            if (lx < 0) lx = 0;
            if (lx >= UI_H_RES) lx = UI_H_RES - 1;
            if (ly < 0) ly = 0;
            if (ly >= UI_V_RES) ly = UI_V_RES - 1;
            s_touch_x = (int16_t)lx;
            s_touch_y = (int16_t)ly;
            s_touch_pressed = td.points[0].event != AXS15260_TOUCH_EVT_UP;
        } while (ulTaskNotifyTake(pdTRUE, 0) > 0);
    }
}

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_touch_x;
    data->point.y = s_touch_y;
    data->state = s_touch_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void touch_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    bool now = s_touch_pressed;
    if (now && !s_last_touch_pressed && s_in_reader && !s_modal_open &&
        !reader_controls_hit(s_touch_x, s_touch_y)) {
        player_next_line();
    }
    s_last_touch_pressed = now;
}

static void touch_init(void)
{
    axs15260_touch_config_t cfg = {
        .i2c_sda = GPIO_NUM_28,
        .i2c_scl = GPIO_NUM_29,
        .rst_gpio = GPIO_NUM_NC,
        .int_gpio = GPIO_NUM_27,
        .i2c_port = I2C_NUM_0,
        .i2c_freq_hz = AXS15260_TOUCH_I2C_FREQ_HZ,
        .x_max = LCD_H_RES,
        .y_max = LCD_V_RES,
    };
    if (axs15260_touch_new(&cfg, &s_touch) != ESP_OK) {
        ESP_LOGW(TAG, "touch init failed (SDA28/SCL29/INT27)");
        return;
    }
    if (xTaskCreate(touch_task, "touch", 4096, NULL, 6, &s_touch_task) != pdPASS) {
        ESP_LOGW(TAG, "touch task create failed");
        return;
    }
    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, indev_read_cb);
    lv_indev_set_display(s_indev, s_disp);
    if (axs15260_touch_register_cb(s_touch, touch_isr, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "touch int register failed");
        return;
    }
    lv_timer_create(touch_timer_cb, 40, NULL);
    ESP_LOGI(TAG, "touch ready: tap advances, toolbar opens backlog/save/load");
}

/* ------------------------------------------------------------------ */
/* TF card mount (read-only for the smoke test)                         */
/* ------------------------------------------------------------------ */
static esp_err_t mount_tf_card(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    /* The C5 ESP-Hosted WiFi link uses SDMMC slot 1 (GPIO14..19).
     * Put the TF card on slot 0 (GPIO39..44) so both can coexist. */
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.cd = -1;
    slot.wp = -1;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mount_cfg, &card);
    if (err == ESP_OK && card) {
        ESP_LOGI(TAG, "TF mounted: %s, %d-bit, %d kHz",
                 card->cid.name, card->log_bus_width, card->real_freq_khz);
    }
    return err;
}

static void lvgl_task(void *arg)
{
    uint32_t last_report = lv_tick_get_ms();

    while (1) {
        uint32_t delay_ms = lv_timer_handler();
        uint32_t now = lv_tick_get_ms();
        if (now - last_report >= 5000) {
            last_report = now;
            ESP_LOGI(TAG, "heartbeat: lvgl ok, internal free=%u, psram free=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
        if (delay_ms == LV_NO_TIMER_READY) {
            delay_ms = 100;
        }
        if (delay_ms < 2) {
            delay_ms = 2;
        }
        if (delay_ms > 20) {
            delay_ms = 20;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

/* ------------------------------------------------------------------ */
void xpk_app_main(void)
{
    ESP_LOGI(TAG, "ESP32-P4 XPK player (menu + full-book stepping + backlog/save)");

    esp_err_t nerr = nvs_flash_init();
    if (nerr == ESP_ERR_NVS_NO_FREE_PAGES || nerr == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nerr = nvs_flash_init();
    }
    if (nerr != ESP_OK) {
        ESP_LOGW(TAG, "NVS init failed: %s (save/load disabled)", esp_err_to_name(nerr));
    }
    s_backlog = heap_caps_calloc(BACKLOG_CAP, sizeof(backlog_entry_t), MALLOC_CAP_SPIRAM);
    if (!s_backlog) {
        ESP_LOGW(TAG, "backlog allocation failed; history disabled");
    }

    backlight_init();
    lvgl_port_init();
    display_init();

    esp_err_t err = mount_tf_card();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TF mount failed: %s (launcher still opens; XPK games need the TF card)",
                 esp_err_to_name(err));
    }
    show_launcher();

    touch_init();
    backlight_set_percent(LCD_BL_DUTY_PERCENT);

    xTaskCreate(lvgl_task, "lvgl", 8192, NULL, 4, NULL);

    ESP_LOGI(TAG, "backlight on (%d%%), LVGL player task running", LCD_BL_DUTY_PERCENT);
}
