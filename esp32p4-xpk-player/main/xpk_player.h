#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define XPK_SMOKE_TEXT_CAP 4096
#define XPK_SMOKE_SPEAKER_CAP 512
#define XPK_SMOKE_TITLE_CAP 512

typedef struct {
    uint8_t *pixels;           /* RGB888, owned by this view; free with xpk_smoke_view_free */
    uint16_t width;
    uint16_t height;
    uint32_t image_asset_id;
    uint32_t global_line;
    uint32_t total_line_count;
    uint32_t scene_first_line;
    uint32_t scene_line_count;
    char text[XPK_SMOKE_TEXT_CAP];
    char speaker[XPK_SMOKE_SPEAKER_CAP];
    char title[XPK_SMOKE_TITLE_CAP];
} xpk_smoke_view_t;

/* Read the first scene's first line (plus a usable background image). */
esp_err_t xpk_load_smoke_view(const char *path, xpk_smoke_view_t *view);

/* Load any flattened line in the first scene.  If keep_image is true and the
 * requested line does not change the background id, the existing PSRAM pixels
 * are reused; image id 0 also means "keep the previous background". */
esp_err_t xpk_load_view_at(const char *path, uint32_t global_line,
                           xpk_smoke_view_t *view, bool keep_image);

/* Read just the display title and flattened line count for the game menu. */
esp_err_t xpk_read_meta(const char *path, char *title, size_t title_cap,
                        uint32_t *line_count);

void xpk_smoke_view_free(xpk_smoke_view_t *view);
