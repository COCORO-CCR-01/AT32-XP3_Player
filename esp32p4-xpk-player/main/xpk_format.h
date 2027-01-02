/*
 * XPK1 single-file pack format (host_tool/xpk_format.py is the writer).
 * Little-endian.  All section starts and asset payloads are 16-byte aligned.
 * P4 profile: 1280x452 landscape, RGB888, images aspect-fit and never stretched.
 */
#ifndef XPK_FORMAT_H
#define XPK_FORMAT_H

#include <stdint.h>

#define XPK_MAGIC "XPK1\r\n\x1a\n"
#define XPK_VERSION 1u
#define XPK_HEADER_SIZE 64u
#define XPK_SECTION_ENTRY_SIZE 32u
#define XPK_SECTION_COUNT 7u
#define XPK_ALIGNMENT 16u
#define XPK_MAX_LANGUAGES 5u

#define XPK_FLAG_IMAGES_RGB565_LE (1u << 0)
#define XPK_FLAG_AUDIO_ORIGINAL   (1u << 1)
#define XPK_FLAG_IMAGES_RGB888    (1u << 2)

enum {
    XPK_ASSET_IMAGE = 1,
    XPK_ASSET_AUDIO = 2
};

enum {
    XPK_CODEC_RGB565_LE = 0,
    XPK_CODEC_RGB888    = 1,   /* R, G, B byte order */
    XPK_CODEC_OGG_VORBIS = 1,  /* audio namespace */
    XPK_CODEC_OGG_OPUS   = 2,
    XPK_CODEC_WAV_PCM    = 3,
    XPK_CODEC_UNKNOWN    = 0
};

enum {
    XPK_ANIM_NONE = 0,
    XPK_ANIM_FADE = 1,
    XPK_ANIM_WIPE = 2          /* approximate; direction 0..3 */
};

#pragma pack(push, 1)

typedef struct {
    uint8_t  magic[8];
    uint32_t version;
    uint32_t header_size;
    uint32_t flags;
    uint32_t section_count;
    uint64_t file_size;
    uint64_t created_unix;
    uint8_t  reserved[24];
} XpkHeader;

typedef struct {
    char     tag[8];           /* "META", "CHAP", "SCEN", "LINE", "TEXT", "ASET", "DATA" */
    uint64_t offset;
    uint64_t size;
    uint32_t count;
    uint32_t reserved;
} XpkSection;

typedef struct {
    uint32_t title_off;              /* all *_off are byte offsets into TEXT */
    uint32_t brand_off;
    uint32_t display_title_off;
    uint32_t display_subtitle_off;
    uint32_t cover_asset_id;         /* 1-based; 0 = none */
    uint8_t  default_language;       /* index 0..language_count-1 */
    uint8_t  language_count;
    uint16_t reserved0;
    uint32_t language_code_off[5];
    uint32_t language_label_off[5];
    uint32_t max_image_width;        /* profile bounds; images may be smaller */
    uint32_t max_image_height;
    uint32_t chapter_count;
    uint32_t scene_count;
    uint32_t line_count;
    uint32_t asset_count;
    uint32_t text_size;
    uint32_t flags;
    uint32_t reserved[4];
} XpkMeta;

typedef struct {
    uint32_t id;
    uint32_t label_off;
} XpkChapter;

typedef struct {
    uint32_t id_off;
    uint32_t title_off[5];
    uint32_t first_line;
    uint32_t line_count;
    uint16_t chapter;
    uint16_t flags;
    uint32_t reserved;
} XpkScene;

typedef struct {
    uint32_t text_off[5];            /* slot k corresponds to XpkMeta.language_code_off[k] */
    uint32_t speaker_off[5];
    uint32_t image_id;               /* 1-based asset id; 0 = keep previous/no image */
    uint32_t bgm_id;
    uint32_t voice_id;
    uint16_t anim_ms;
    uint8_t  anim_kind;              /* XPK_ANIM_* */
    uint8_t  anim_dir;               /* 0..3 for XPK_ANIM_WIPE */
    uint8_t  reserved[8];
} XpkLine;

typedef struct {
    uint32_t id;                     /* 1..asset_count */
    uint8_t  kind;                   /* XPK_ASSET_* */
    uint8_t  codec;                  /* kind-specific */
    uint8_t  channels;
    uint8_t  flags;
    uint16_t width;                  /* images: packed pixel dimensions */
    uint16_t height;
    uint32_t sample_rate;            /* audio */
    uint64_t data_offset;            /* absolute file offset */
    uint32_t data_size;
    uint32_t duration_ms;
    uint32_t reserved[2];
} XpkAsset;

#pragma pack(pop)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(XpkHeader) == 64, "XpkHeader size");
_Static_assert(sizeof(XpkSection) == 32, "XpkSection size");
_Static_assert(sizeof(XpkMeta) == 112, "XpkMeta size");
_Static_assert(sizeof(XpkChapter) == 8, "XpkChapter size");
_Static_assert(sizeof(XpkScene) == 40, "XpkScene size");
_Static_assert(sizeof(XpkLine) == 64, "XpkLine size");
_Static_assert(sizeof(XpkAsset) == 40, "XpkAsset size");
#endif

/* Language slots are ordered by the meta language_code_off[] table.  A zero
 * string offset means an empty string.  Firmware should fall back to
 * default_language (then Japanese) when a slot is empty. */

#endif /* XPK_FORMAT_H */
