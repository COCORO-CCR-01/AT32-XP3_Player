/*
 * Minimal read-only XPK1 parser for the P4 player bring-up.
 *
 * Reads header + section table, META, SCEN, LINE records, TEXT strings and
 * RGB888 images from ASET/DATA.  No audio, decoding or animation yet.
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "xpk_format.h"
#include "xpk_player.h"

static const char *TAG = "xpk_player";

static bool read_at(FILE *fp, uint64_t offset, void *dst, size_t size)
{
    if (fseek(fp, (long)offset, SEEK_SET) != 0) {
        return false;
    }
    return fread(dst, 1, size, fp) == size;
}

static const XpkSection *find_section(XpkSection *sections, const char *tag)
{
    for (int i = 0; i < XPK_SECTION_COUNT; ++i) {
        if (strncmp(sections[i].tag, tag, sizeof(sections[i].tag)) == 0) {
            return &sections[i];
        }
    }
    return NULL;
}

static esp_err_t read_text(FILE *fp, const XpkSection *text, uint32_t offset,
                           char *dst, size_t cap)
{
    if (cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    dst[0] = '\0';
    if (offset == 0) {
        return ESP_OK;
    }
    if (offset >= text->size) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    size_t available = (size_t)(text->size - offset);
    size_t take = available;
    if (take > cap - 1) {
        take = cap - 1;
    }
    if (!read_at(fp, text->offset + offset, dst, take)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    dst[take] = '\0';
    return ESP_OK;
}

static esp_err_t read_line_record(FILE *fp, const XpkSection *line_section,
                                  uint32_t line_index, XpkLine *out)
{
    if (line_index >= line_section->count) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!read_at(fp, line_section->offset + (uint64_t)line_index * sizeof(XpkLine),
                 out, sizeof(*out))) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t find_image_asset(FILE *fp, const XpkSection *aset_section,
                                  uint32_t asset_count, uint32_t wanted_id,
                                  XpkAsset *out)
{
    if (wanted_id == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    /* Fast path: asset ids are normally 1..asset_count in file order. */
    if (wanted_id <= asset_count) {
        XpkAsset candidate;
        if (read_at(fp, aset_section->offset +
                         (uint64_t)(wanted_id - 1) * sizeof(XpkAsset),
                    &candidate, sizeof(candidate)) &&
            candidate.id == wanted_id) {
            *out = candidate;
            return ESP_OK;
        }
    }

    for (uint32_t i = 0; i < asset_count; ++i) {
        XpkAsset candidate;
        if (!read_at(fp, aset_section->offset + (uint64_t)i * sizeof(XpkAsset),
                     &candidate, sizeof(candidate))) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (candidate.id == wanted_id) {
            *out = candidate;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t read_string_with_fallback(FILE *fp, const XpkSection *text,
                                           const uint32_t offsets[XPK_MAX_LANGUAGES],
                                           uint8_t preferred_language,
                                           char *dst, size_t cap)
{
    if (preferred_language >= XPK_MAX_LANGUAGES) {
        preferred_language = 0;
    }
    for (int i = 0; i < XPK_MAX_LANGUAGES; ++i) {
        uint8_t language = (uint8_t)((preferred_language + i) % XPK_MAX_LANGUAGES);
        uint32_t off = offsets[language];
        if (off != 0) {
            return read_text(fp, text, off, dst, cap);
        }
    }
    dst[0] = '\0';
    return ESP_OK;
}

void xpk_smoke_view_free(xpk_smoke_view_t *view)
{
    if (!view) {
        return;
    }
    if (view->pixels) {
        heap_caps_free(view->pixels);
        view->pixels = NULL;
    }
}

esp_err_t xpk_load_view_at(const char *path, uint32_t global_line,
                           xpk_smoke_view_t *view, bool keep_image)
{
    if (!path || !view) {
        return ESP_ERR_INVALID_ARG;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "cannot open %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    XpkHeader header;
    XpkSection sections[XPK_SECTION_COUNT];
    if (fread(&header, 1, sizeof(header), fp) != sizeof(header) ||
        fread(sections, 1, sizeof(sections), fp) != sizeof(sections)) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (memcmp(header.magic, XPK_MAGIC, sizeof(header.magic)) != 0 ||
        header.version != XPK_VERSION || header.header_size != XPK_HEADER_SIZE ||
        header.section_count != XPK_SECTION_COUNT) {
        ESP_LOGE(TAG, "not a supported XPK1 file: version=%lu sections=%lu",
                 (unsigned long)header.version, (unsigned long)header.section_count);
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const XpkSection *meta_section = find_section(sections, "META");
    const XpkSection *scen_section = find_section(sections, "SCEN");
    const XpkSection *line_section = find_section(sections, "LINE");
    const XpkSection *text_section = find_section(sections, "TEXT");
    const XpkSection *aset_section = find_section(sections, "ASET");
    if (!meta_section || !scen_section || !line_section || !text_section || !aset_section ||
        meta_section->size < sizeof(XpkMeta) || scen_section->count == 0 ||
        global_line >= line_section->count) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }

    XpkMeta meta;
    XpkScene scene;
    XpkLine line;
    if (!read_at(fp, meta_section->offset, &meta, sizeof(meta)) ||
        !read_at(fp, scen_section->offset, &scene, sizeof(scene)) ||
        scene.line_count == 0 ||
        read_line_record(fp, line_section, global_line, &line) != ESP_OK) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }

    uint8_t preferred = meta.default_language;
    esp_err_t err = read_string_with_fallback(fp, text_section, line.text_off, preferred,
                                              view->text, sizeof(view->text));
    if (err == ESP_OK) {
        err = read_string_with_fallback(fp, text_section, line.speaker_off, preferred,
                                        view->speaker, sizeof(view->speaker));
    }
    if (err != ESP_OK) {
        fclose(fp);
        return err;
    }

    uint32_t title_off = meta.display_title_off ? meta.display_title_off : meta.title_off;
    if (title_off) {
        if (read_text(fp, text_section, title_off, view->title, sizeof(view->title)) != ESP_OK) {
            view->title[0] = '\0';
        }
    } else {
        view->title[0] = '\0';
    }

    uint32_t wanted_image = line.image_id;
    bool keep_existing = keep_image && view->pixels != NULL;
    if (wanted_image == 0 && keep_existing) {
        /* image_id 0 means keep the previous background. */
    } else {
        if (wanted_image == 0) {
            wanted_image = meta.cover_asset_id;
        }
        if (wanted_image == 0) {
            /* Some games open on a black screen.  Find an early background so
             * the smoke test still has an image. */
            uint32_t search_count = scene.line_count;
            if (search_count > 120) {
                search_count = 120;
            }
            for (uint32_t i = 0; i < search_count; ++i) {
                XpkLine candidate;
                if (read_line_record(fp, line_section, scene.first_line + i, &candidate) == ESP_OK &&
                    candidate.image_id != 0) {
                    wanted_image = candidate.image_id;
                    break;
                }
            }
        }

        if (wanted_image == 0) {
            if (!keep_existing) {
                ESP_LOGE(TAG, "line %lu has no usable background", (unsigned long)global_line);
                fclose(fp);
                return ESP_ERR_NOT_FOUND;
            }
        } else if (!(keep_existing && wanted_image == view->image_asset_id)) {
            XpkAsset asset;
            err = find_image_asset(fp, aset_section, meta.asset_count, wanted_image, &asset);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "no image asset %lu", (unsigned long)wanted_image);
                fclose(fp);
                return err;
            }
            if (asset.kind != XPK_ASSET_IMAGE || asset.codec != XPK_CODEC_RGB888 ||
                asset.width == 0 || asset.height == 0) {
                ESP_LOGE(TAG, "asset %lu is not an RGB888 image", (unsigned long)wanted_image);
                fclose(fp);
                return ESP_ERR_NOT_SUPPORTED;
            }
            uint64_t expected_bytes = (uint64_t)asset.width * asset.height * 3u;
            if (expected_bytes != asset.data_size || asset.data_size == 0) {
                ESP_LOGE(TAG, "asset %lu size mismatch: %lu != %lu",
                         (unsigned long)wanted_image, (unsigned long)asset.data_size,
                         (unsigned long)expected_bytes);
                fclose(fp);
                return ESP_ERR_INVALID_SIZE;
            }
            uint8_t *pixels = heap_caps_malloc((size_t)asset.data_size, MALLOC_CAP_SPIRAM);
            if (!pixels) {
                ESP_LOGE(TAG, "no PSRAM for %lu-byte image", (unsigned long)asset.data_size);
                fclose(fp);
                return ESP_ERR_NO_MEM;
            }
            if (!read_at(fp, asset.data_offset, pixels, asset.data_size)) {
                heap_caps_free(pixels);
                fclose(fp);
                return ESP_ERR_INVALID_RESPONSE;
            }
            /* XPK RGB888 is R,G,B byte order; LVGL 9's RGB888 image memory
             * layout is B,G,R (lv_color_t fields blue,green,red).  Convert on
             * load so LVGL draws the image with the intended colours. */
            for (size_t i = 0; i + 2 < asset.data_size; i += 3) {
                uint8_t t = pixels[i];
                pixels[i] = pixels[i + 2];
                pixels[i + 2] = t;
            }
            if (view->pixels) {
                heap_caps_free(view->pixels);
            }
            view->pixels = pixels;
            view->width = asset.width;
            view->height = asset.height;
            view->image_asset_id = asset.id;
            ESP_LOGI(TAG, "background asset %lu: %ux%u RGB888, %lu bytes",
                     (unsigned long)asset.id, (unsigned)asset.width,
                     (unsigned)asset.height, (unsigned long)asset.data_size);
        }
    }

    view->global_line = global_line;
    view->total_line_count = (uint32_t)line_section->count;
    view->scene_first_line = scene.first_line;
    view->scene_line_count = scene.line_count;
    fclose(fp);

    ESP_LOGI(TAG, "line %lu: title='%s' speaker='%s' text=%u bytes image_id=%lu",
             (unsigned long)global_line, view->title, view->speaker,
             (unsigned)strlen(view->text), (unsigned long)view->image_asset_id);
    return ESP_OK;
}

esp_err_t xpk_read_meta(const char *path, char *title, size_t title_cap,
                        uint32_t *line_count)
{
    if (!path || !title || title_cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    title[0] = '\0';
    if (line_count) {
        *line_count = 0;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return ESP_ERR_NOT_FOUND;
    }
    XpkHeader header;
    XpkSection sections[XPK_SECTION_COUNT];
    if (fread(&header, 1, sizeof(header), fp) != sizeof(header) ||
        fread(sections, 1, sizeof(sections), fp) != sizeof(sections)) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (memcmp(header.magic, XPK_MAGIC, sizeof(header.magic)) != 0 ||
        header.version != XPK_VERSION || header.header_size != XPK_HEADER_SIZE ||
        header.section_count != XPK_SECTION_COUNT) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const XpkSection *meta_section = find_section(sections, "META");
    const XpkSection *line_section = find_section(sections, "LINE");
    const XpkSection *text_section = find_section(sections, "TEXT");
    if (!meta_section || !line_section || !text_section ||
        meta_section->size < sizeof(XpkMeta)) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    XpkMeta meta;
    if (!read_at(fp, meta_section->offset, &meta, sizeof(meta))) {
        fclose(fp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint32_t title_off = meta.display_title_off ? meta.display_title_off : meta.title_off;
    if (title_off) {
        read_text(fp, text_section, title_off, title, title_cap);
    }
    if (line_count) {
        *line_count = (uint32_t)line_section->count;
    }
    fclose(fp);
    return ESP_OK;
}

esp_err_t xpk_load_smoke_view(const char *path, xpk_smoke_view_t *view)
{
    if (!view) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(view, 0, sizeof(*view));
    return xpk_load_view_at(path, 0, view, false);
}
