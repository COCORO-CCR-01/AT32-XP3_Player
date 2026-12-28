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
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_axs15260.h"
#include "lvgl.h"

static const char *TAG = "p4_hello";

/* ------------------------------------------------------------------ */
/* 硬件参数（来自 Esp32p4-Aibox 原理图 + HL062CTIPS-M 规格书）          */
/* ------------------------------------------------------------------ */
#define LCD_H_RES               452
#define LCD_V_RES               1280

#define LCD_RST_GPIO            26      /* IO26 -> LCD_RST                */
#define LCD_BL_GPIO             30      /* IO30 -> LCD_BL -> BL_CTR       */

#define LCD_DSI_LANE_MBPS       1000    /* 已验证值：2 lane @ 1000Mbps    */
#define LCD_DPI_CLOCK_MHZ       48      /* 已验证值：约 47Hz 刷新         */

#define LCD_BL_PWM_HZ           5000
#define LCD_BL_DUTY_PERCENT     70      /* 0~100，按需调整                 */

/* LVGL 局部刷新缓冲：2 块，每块 40 行 RGB888，放 PSRAM（DMA2D 可直接读） */
#define LVGL_BUF_LINES          40
#define LVGL_BUF_SIZE           (LCD_H_RES * LVGL_BUF_LINES * 3)

static esp_lcd_panel_handle_t s_panel;      /* vendor 包装句柄（控制命令用） */
static esp_lcd_panel_handle_t s_dpi_panel;  /* 真正的 DPI 面板（绘制/回调）  */
static lv_display_t *s_disp;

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

static void lv_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    static bool first_flush = true;

    esp_lcd_panel_handle_t panel = s_dpi_panel ? s_dpi_panel : s_panel;
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel,
                                              area->x1, area->y1,
                                              area->x2 + 1, area->y2 + 1,
                                              px_map);
    if (err == ESP_OK && first_flush) {
        first_flush = false;
        ESP_LOGI(TAG, "first frame flushed to panel (%d,%d)-(%d,%d)",
                 area->x1, area->y1, area->x2, area->y2);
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

    s_disp = lv_display_create(LCD_H_RES, LCD_V_RES);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB888);

    void *buf1 = heap_caps_aligned_alloc(64, LVGL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    void *buf2 = heap_caps_aligned_alloc(64, LVGL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!buf1 || !buf2) {
        ESP_LOGE(TAG, "no memory for LVGL draw buffers (%d bytes each)", LVGL_BUF_SIZE);
        abort();
    }
    lv_display_set_buffers(s_disp, buf1, buf2, LVGL_BUF_SIZE, LV_DISPLAY_RENDER_MODE_PARTIAL);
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
/* Hello World UI                                                      */
/* ------------------------------------------------------------------ */
static void create_ui(void)
{
    lv_obj_t *scr = lv_screen_active();

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x06090F), 0);
    lv_obj_set_style_bg_grad_color(scr, lv_color_hex(0x13233F), 0);
    lv_obj_set_style_bg_grad_dir(scr, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);

    /* 居中竖排容器 */
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(box, 16, 0);
    lv_obj_center(box);

    lv_obj_t *title = lv_label_create(box);
    lv_label_set_text(title, "Hello World");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);

    /* 细的强调线 */
    lv_obj_t *bar = lv_obj_create(box);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 168, 3);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x4DA3FF), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    lv_obj_t *sub = lv_label_create(box);
    lv_label_set_text_fmt(sub, "ESP32-P4  +  LVGL v%d.%d.%d",
                          LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0xB9C7DB), 0);

    lv_obj_t *foot = lv_label_create(scr);
    lv_label_set_text(foot, "HL062CTIPS-M  |  452x1280  |  MIPI-DSI");
    lv_obj_set_style_text_font(foot, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(foot, lv_color_hex(0x5F7290), 0);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -40);

    ESP_LOGI(TAG, "UI created, LVGL version %d.%d.%d",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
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
void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-P4 LVGL Hello World bring-up");

    backlight_init();
    lvgl_port_init();
    display_init();
    create_ui();

    backlight_set_percent(LCD_BL_DUTY_PERCENT);

    xTaskCreate(lvgl_task, "lvgl", 8192, NULL, 4, NULL);

    ESP_LOGI(TAG, "backlight on (%d%%), LVGL task running", LCD_BL_DUTY_PERCENT);
}
