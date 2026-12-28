"""XPK1: single-file, unencrypted, indexable pack format for the P4 reader.

All integers are little-endian.  The file is designed so firmware can mmap
or fread() the fixed-size header/section table, then stream assets by absolute
offset without parsing JSON, ZIP directories, DEFLATE streams or Hxv4 tables.

Layout
------
  0x000  XpkHeader            64 bytes
  0x040  XpkSection[7]       224 bytes
  ...    META, CHAP, SCEN, LINE, TEXT, ASET (each starts 16-byte aligned)
  ...    DATA: image/audio payloads, each 16-byte aligned

State
-----
  * images: raw RGB888 (R,G,B byte order) by default for the P4 panel,
            downscaled with aspect ratio preserved; RGB565 is an optional
            compact mode for other targets
  * audio : original Ogg Vorbis / Ogg Opus bytes (P4 decodes them; no re-encode)
  * text  : UTF-8 NUL-terminated strings in TEXT, referenced by byte offsets
  * lines : fixed 64-byte records, flattened in playback order

The Python struct formats below are the single source of truth for this host
tool.  host_tool/xpk_format.h mirrors them for C firmware.
"""
from __future__ import annotations

from struct import Struct


MAGIC = b"XPK1\r\n\x1a\n"
VERSION = 1

HEADER_SIZE = 64
SECTION_ENTRY_SIZE = 32
SECTION_COUNT = 7
ALIGNMENT = 16

HEADER = Struct("<8sIIIIQQ24s")          # 64 bytes
SECTION = Struct("<8sQQII")               # 32 bytes
META = Struct("<4IIBBH5I5I8I4I")          # 112 bytes
CHAPTER = Struct("<II")                   # 8 bytes
SCENE = Struct("<I5I2IHHI")               # 40 bytes
LINE = Struct("<5I5I3IHBB8s")             # 64 bytes
ASSET = Struct("<IBBBBHHIQ4I")            # 40 bytes

assert HEADER.size == HEADER_SIZE
assert SECTION.size == SECTION_ENTRY_SIZE
assert META.size == 112
assert CHAPTER.size == 8
assert SCENE.size == 40
assert LINE.size == 64
assert ASSET.size == 40

SECTION_TAGS = ("META", "CHAP", "SCEN", "LINE", "TEXT", "ASET", "DATA")

# XpkMeta.flags
FLAG_IMAGES_RGB565_LE = 1 << 0
FLAG_AUDIO_ORIGINAL = 1 << 1
FLAG_IMAGES_RGB888 = 1 << 2
FLAGS_P4_DEFAULT = FLAG_IMAGES_RGB888 | FLAG_AUDIO_ORIGINAL

# XpkAsset.kind
ASSET_IMAGE = 1
ASSET_AUDIO = 2

# XpkAsset.codec (image)
CODEC_RGB565_LE = 0
CODEC_RGB888 = 1           # bytes: R, G, B, R, G, B, ... (no padding)

# XpkAsset.codec (audio)
CODEC_OGG_VORBIS = 1
CODEC_OGG_OPUS = 2
CODEC_WAV_PCM = 3
CODEC_UNKNOWN = 0

# XpkLine.anim_kind
ANIM_NONE = 0
ANIM_FADE = 1
ANIM_WIPE = 2

MAX_LANGUAGES = 5


def align_up(value: int, alignment: int = ALIGNMENT) -> int:
    return (value + alignment - 1) // alignment * alignment


def tag_bytes(tag: str) -> bytes:
    raw = tag.encode("ascii")
    if len(raw) > 8:
        raise ValueError(f"section tag too long: {tag!r}")
    return raw.ljust(8, b"\0")


def make_header(*, flags: int, file_size: int, created_unix: int) -> bytes:
    return HEADER.pack(
        MAGIC, VERSION, HEADER_SIZE, flags, SECTION_COUNT, file_size, created_unix, b"\0" * 24
    )
