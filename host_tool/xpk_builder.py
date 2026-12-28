"""Windows host tool: convert an imported game into one MCU-friendly XPK1 file.

Example:
    python host_tool/xpk_builder.py --game kinsenka \
        --out dist/kinsenka_p4_rgb888_1280x452.xpk --width 1280 --height 452

The source is the already decrypted/imported library in
windows_player/games/<game>/ plus work/<extracted-root>/.
"""
from __future__ import annotations

import argparse
import json
import shutil
import struct
import sys
import time
from pathlib import Path
from typing import Callable, Iterable

import xpk_format as fmt


HOST_DIR = Path(__file__).resolve().parent
ROOT = HOST_DIR.parent
PLAYER_DIR = ROOT / "windows_player"
WORK_DIR = ROOT / "work"
LIBRARY_PATH = PLAYER_DIR / "games.json"

try:
    from PIL import Image
except ImportError as exc:  # pragma: no cover - helpful for a fresh machine
    raise SystemExit(
        "Pillow is required. Run this tool with the DSH bundled Python or: "
        "python -m pip install pillow"
    ) from exc

try:
    import numpy as np
except ImportError:  # RGB888 still works without numpy; RGB565 needs numpy
    np = None


ProgressFn = Callable[[str, int, int], None]


class PackError(RuntimeError):
    pass


class StringPool:
    """UTF-8 NUL-terminated strings; offset 0 is always the empty string."""

    def __init__(self) -> None:
        self.data = bytearray(b"\0")
        self.offsets: dict[str, int] = {}

    def add(self, value: object) -> int:
        if value is None:
            return 0
        text = str(value)
        if not text:
            return 0
        cached = self.offsets.get(text)
        if cached is not None:
            return cached
        offset = len(self.data)
        encoded = text.encode("utf-8", "replace") + b"\0"
        if offset > 0xFFFFFFFF:
            raise PackError("TEXT section exceeded 32-bit offsets")
        self.data.extend(encoded)
        self.offsets[text] = offset
        return offset

    @property
    def count(self) -> int:
        return len(self.offsets) + 1


def load_library(path: Path = LIBRARY_PATH) -> list[dict]:
    raw = json.loads(path.read_text(encoding="utf-8"))
    games = raw.get("games", [])
    if not games:
        raise PackError(f"no games in {path}")
    return games


def find_game(game_id: str) -> dict:
    for game in load_library():
        if game["id"] == game_id:
            return game
    raise PackError(f"unknown game id: {game_id}")


def _localized(value: object, language: str) -> str:
    """Mirror player.js fallback: requested → ja → zh → en → any."""
    if isinstance(value, str):
        return value
    if not isinstance(value, dict):
        return ""
    for key in (language, "ja", "zh", "en"):
        candidate = value.get(key)
        if isinstance(candidate, str) and candidate:
            return candidate
    for candidate in value.values():
        if isinstance(candidate, str) and candidate:
            return candidate
    return ""


def _fit_size(src_w: int, src_h: int, max_w: int, max_h: int) -> tuple[int, int]:
    """Scale to fit within max_w×max_h, keep aspect ratio (may upscale)."""
    scale = min(max_w / src_w, max_h / src_h)
    width = max(1, min(max_w, int(round(src_w * scale))))
    height = max(1, min(max_h, int(round(src_h * scale))))
    return width, height


def _open_rgb(source: Path):
    image = Image.open(source)
    image.load()
    has_alpha = image.mode in ("RGBA", "LA", "PA") or "transparency" in image.info
    if has_alpha:
        rgba = image.convert("RGBA")
        background = Image.new("RGBA", rgba.size, (0, 0, 0, 255))
        image.close()
        background.alpha_composite(rgba)
        rgba.close()
        rgb = background.convert("RGB")
        background.close()
        return rgb
    rgb = image.convert("RGB")
    image.close()
    return rgb


def image_target_size(source: Path, max_w: int, max_h: int) -> tuple[int, int]:
    with Image.open(source) as probe:
        src_w, src_h = probe.size
    if src_w <= 0 or src_h <= 0:
        raise PackError(f"bad image dimensions: {source}")
    return _fit_size(src_w, src_h, max_w, max_h)


def _rgb565_bytes(rgb) -> bytes:
    if np is None:
        raise PackError("numpy is required for --pixel-format rgb565")
    arr = np.asarray(rgb, dtype=np.uint32)
    value = ((arr[:, :, 0] >> 3) << 11) | ((arr[:, :, 1] >> 2) << 5) | (arr[:, :, 2] >> 3)
    return value.astype("<u2").tobytes()


def image_payload(source: Path, width: int, height: int, pixel_format: str) -> bytes:
    rgb = _open_rgb(source)
    if rgb.size != (width, height):
        rgb = rgb.resize((width, height), Image.Resampling.LANCZOS)
    try:
        if pixel_format == "rgb888":
            return rgb.tobytes("raw", "RGB")
        if pixel_format == "rgb565":
            return _rgb565_bytes(rgb)
        raise PackError(f"unsupported pixel format: {pixel_format}")
    finally:
        rgb.close()


def probe_audio(path: Path) -> dict:
    """Read basic Ogg Vorbis/Opus metadata; fall back gracefully."""
    size = path.stat().st_size
    result = {
        "codec": fmt.CODEC_UNKNOWN,
        "channels": 0,
        "sample_rate": 0,
        "duration_ms": 0,
        "size": size,
    }
    with path.open("rb") as stream:
        head = stream.read(4096)
        if head.startswith(b"RIFF") and head[8:12] == b"WAVE":
            result["codec"] = fmt.CODEC_WAV_PCM
            # Minimal fmt/data scan for uncompressed PCM WAV.
            rest = head + stream.read()
            pos = rest.find(b"fmt ")
            if pos >= 0 and pos + 24 <= len(rest):
                _, _, channels, rate, byte_rate = struct.unpack_from("<4sIHHI", rest, pos)
                result["channels"] = channels & 0xFF
                result["sample_rate"] = rate
                data_pos = rest.find(b"data", pos + 8)
                if data_pos >= 0 and byte_rate:
                    data_len = len(rest) - (data_pos + 8)
                    result["duration_ms"] = int(data_len * 1000 / byte_rate)
            return result

        opus_pos = head.find(b"OpusHead")
        vorbis_pos = head.find(b"\x01vorbis")
        if opus_pos >= 0 and opus_pos + 20 <= len(head):
            result["codec"] = fmt.CODEC_OGG_OPUS
            result["channels"] = head[opus_pos + 9]
            result["sample_rate"] = 48000
            granule_rate = 48000
        elif vorbis_pos >= 0 and vorbis_pos + 16 <= len(head):
            result["codec"] = fmt.CODEC_OGG_VORBIS
            result["channels"] = head[vorbis_pos + 11]
            rate = struct.unpack_from("<I", head, vorbis_pos + 12)[0]
            result["sample_rate"] = rate
            granule_rate = rate
        else:
            return result

        tail_len = min(size, 131072)
        stream.seek(size - tail_len)
        tail = stream.read(tail_len)
        last_page = tail.rfind(b"OggS")
        if last_page >= 0 and last_page + 14 <= len(tail) and granule_rate:
            granule = struct.unpack_from("<q", tail, last_page + 6)[0]
            if granule >= 0:
                result["duration_ms"] = int(round(granule * 1000 / granule_rate))
    return result


def _wipe_direction(rule: str) -> int:
    # Must match wipeDirection() in windows_player/player.js.
    value = 0
    for char in str(rule or ""):
        value = (value * 31 + ord(char)) & 0xFFFFFFFF
    return value % 4


def _align(value: int, alignment: int = fmt.ALIGNMENT) -> int:
    return fmt.align_up(value, alignment)


def _build_output_path(game: dict, output_dir: Path) -> Path:
    return output_dir / f"{game['id']}_p4_rgb888_1280x452.xpk"


def build_pack(
    game_id: str,
    out_path: Path | str,
    *,
    max_width: int = 1280,
    max_height: int = 452,
    pixel_format: str = "rgb888",
    include_audio: bool = True,
    progress: ProgressFn | None = None,
) -> dict:
    """Build one XPK1 file and return a result/summary dictionary."""
    if pixel_format not in ("rgb888", "rgb565"):
        raise PackError("pixel_format must be rgb888 or rgb565")
    if not (1 <= max_width <= 65535 and 1 <= max_height <= 65535):
        raise PackError("invalid target bounds")

    def report(stage: str, current: int = 0, total: int = 0) -> None:
        if progress is not None:
            progress(stage, current, total)

    game = find_game(game_id)
    story_dir = PLAYER_DIR / "games" / game_id
    story_path = story_dir / "story.json"
    if not story_path.exists():
        raise PackError(f"missing story data: {story_path}")
    story = json.loads(story_path.read_text(encoding="utf-8"))
    extract_root = WORK_DIR / game["extractedRoot"]
    if not extract_root.exists():
        raise PackError(f"missing extracted resources: {extract_root}")
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)

    report("加载剧本数据")
    scene_docs: list[tuple[dict, dict]] = []
    for scene_meta in story.get("scenes", []):
        scene_file = story_dir / "scenes" / f"{scene_meta['id']}.json"
        if not scene_file.exists():
            raise PackError(f"missing scene file: {scene_file}")
        scene_doc = json.loads(scene_file.read_text(encoding="utf-8"))
        if len(scene_doc.get("lines", [])) != scene_meta["lines"]:
            raise PackError(f"{scene_meta['id']}: line count mismatch")
        scene_docs.append((scene_meta, scene_doc))

    languages = [(entry[0], entry[1]) for entry in story.get("languages", [])]
    if not (1 <= len(languages) <= fmt.MAX_LANGUAGES):
        raise PackError("the XPK1 format supports 1..5 languages")
    lang_codes = [code for code, _label in languages]
    default_language = story.get("defaultLanguage") or lang_codes[0]
    default_index = lang_codes.index(default_language) if default_language in lang_codes else 0

    # ------------------------------------------------------------- assets
    assets: list[dict] = []
    asset_map: dict[tuple[str, str], int] = {}

    def register_asset(relative_path: str | None, kind: str) -> int:
        if not relative_path:
            return 0
        if kind == "audio" and not include_audio:
            return 0
        key = (kind, relative_path)
        existing = asset_map.get(key)
        if existing is not None:
            return existing
        source = extract_root / relative_path
        if not source.is_file():
            raise PackError(f"referenced asset missing: {relative_path}")
        asset_id = len(assets) + 1
        asset_map[key] = asset_id
        assets.append({
            "id": asset_id,
            "kind": "image" if kind == "image" else "audio",
            "path": relative_path,
            "source": source,
        })
        return asset_id

    register_asset(story.get("cover"), "image")
    for _scene_meta, scene_doc in scene_docs:
        for line in scene_doc["lines"]:
            register_asset(line.get("bg"), "image")
            if include_audio:
                register_asset(line.get("bgm"), "audio")
                register_asset(line.get("voice"), "audio")

    image_codec = fmt.CODEC_RGB888 if pixel_format == "rgb888" else fmt.CODEC_RGB565_LE
    image_bpp = 3 if pixel_format == "rgb888" else 2
    image_assets = [asset for asset in assets if asset["kind"] == "image"]
    audio_assets = [asset for asset in assets if asset["kind"] == "audio"]

    for index, asset in enumerate(image_assets, 1):
        report("分析图片尺寸", index, len(image_assets))
        width, height = image_target_size(asset["source"], max_width, max_height)
        asset.update({
            "codec": image_codec,
            "width": width,
            "height": height,
            "size": width * height * image_bpp,
            "channels": 0,
            "sample_rate": 0,
            "duration_ms": 0,
        })
    for index, asset in enumerate(audio_assets, 1):
        report("分析音频信息", index, len(audio_assets))
        info = probe_audio(asset["source"])
        asset.update({
            "codec": info["codec"],
            "width": 0,
            "height": 0,
            "size": info["size"],
            "channels": info["channels"],
            "sample_rate": info["sample_rate"],
            "duration_ms": info["duration_ms"],
        })

    # -------------------------------------------------------------- strings
    pool = StringPool()
    score = None
    report("整理文本索引")
    title_off = pool.add(story.get("game") or game.get("title"))
    brand_off = pool.add(story.get("brand") or game.get("brand"))
    display_title_off = pool.add(story.get("displayTitle") or game.get("displayTitle"))
    display_subtitle_off = pool.add(story.get("displaySubtitle") or game.get("displaySubtitle"))
    language_code_offsets = [pool.add(code) for code, _label in languages]
    language_label_offsets = [pool.add(label) for _code, label in languages]
    language_code_offsets += [0] * (fmt.MAX_LANGUAGES - len(language_code_offsets))
    language_label_offsets += [0] * (fmt.MAX_LANGUAGES - len(language_label_offsets))

    chapters = story.get("chapters", [])
    chapter_blob = bytearray()
    for chapter in chapters:
        chapter_blob.extend(fmt.CHAPTER.pack(int(chapter["id"]), pool.add(chapter.get("label"))))

    # scene titles use a language dict in the static-reader data
    scene_meta_by_id = {meta["id"]: meta for meta, _doc in scene_docs}
    scene_blob = bytearray()
    line_blob = bytearray()
    total_lines = 0
    for meta, scene_doc in scene_docs:
        scene_id = meta["id"]
        id_off = pool.add(scene_id)
        title_offs: list[int] = []
        for code in lang_codes:
            title_offs.append(pool.add(_localized(meta.get("title"), code)))
        title_offs += [0] * (fmt.MAX_LANGUAGES - len(title_offs))
        first_line = total_lines
        line_count = 0
        previous_image = 0
        for line in scene_doc["lines"]:
            text_offsets = []
            speaker_offsets = []
            for code in lang_codes:
                text_offsets.append(pool.add(_localized(line.get("text"), code)))
                speaker_offsets.append(pool.add(_localized(line.get("speaker"), code)))
            text_offsets += [0] * (fmt.MAX_LANGUAGES - len(text_offsets))
            speaker_offsets += [0] * (fmt.MAX_LANGUAGES - len(speaker_offsets))

            image_id = asset_map.get(("image", line.get("bg")), 0) if line.get("bg") else 0
            bgm_id = asset_map.get(("audio", line.get("bgm")), 0) if include_audio and line.get("bgm") else 0
            voice_id = asset_map.get(("audio", line.get("voice")), 0) if include_audio and line.get("voice") else 0

            anim = line.get("anim") if isinstance(line.get("anim"), dict) else None
            if anim and anim.get("kind") in ("fade", "wipe"):
                anim_kind = fmt.ANIM_WIPE if anim["kind"] == "wipe" else fmt.ANIM_FADE
                anim_ms = max(0, min(65535, int(round(float(anim.get("ms", 0))))))
                anim_dir = _wipe_direction(anim.get("rule", "")) if anim_kind == fmt.ANIM_WIPE else 0
            elif line_count > 0 and image_id != previous_image:
                anim_kind, anim_ms, anim_dir = fmt.ANIM_FADE, 320, 0
            else:
                anim_kind, anim_ms, anim_dir = fmt.ANIM_NONE, 0, 0
            previous_image = image_id

            packed = fmt.LINE.pack(
                *text_offsets, *speaker_offsets,
                image_id, bgm_id, voice_id,
                anim_ms, anim_kind, anim_dir, b"\0" * 8,
            )
            if len(packed) != fmt.LINE.size:
                raise PackError("internal LINE record size error")
            line_blob.extend(packed)
            line_count += 1
            total_lines += 1

        scene_blob.extend(fmt.SCENE.pack(
            id_off, *title_offs, first_line, line_count,
            int(meta.get("chapter", 1)) & 0xFFFF, 0, 0,
        ))

    # ---------------------------------------------------------- asset table
    asset_blob = bytearray()
    # Data offsets are relative to the start of the file (absolute).
    # 1) fixed-size sections come first, 2) DATA starts 16-byte aligned.
    meta_size = fmt.META.size
    line_count = total_lines
    cursor = fmt.HEADER_SIZE + fmt.SECTION_COUNT * fmt.SECTION_ENTRY_SIZE
    meta_off = _align(cursor)
    cursor = meta_off + meta_size
    chap_off = _align(cursor)
    cursor = chap_off + len(chapter_blob)
    scen_off = _align(cursor)
    cursor = scen_off + len(scene_blob)
    line_off = _align(cursor)
    cursor = line_off + len(line_blob)
    text_off = _align(cursor)
    cursor = text_off + len(pool.data)
    aset_off = _align(cursor)
    cursor = aset_off + len(assets) * fmt.ASSET.size
    data_off = _align(cursor)

    # asset payload offsets
    cursor = data_off
    for asset in assets:
        asset["data_offset"] = _align(cursor)
        cursor = asset["data_offset"] + asset["size"]
    data_end = cursor
    file_size = data_end

    for asset in assets:
        kind_code = fmt.ASSET_IMAGE if asset["kind"] == "image" else fmt.ASSET_AUDIO
        asset_blob.extend(fmt.ASSET.pack(
            asset["id"], kind_code, asset["codec"],
            min(255, int(asset.get("channels", 0))), 0,
            min(65535, int(asset.get("width", 0))),
            min(65535, int(asset.get("height", 0))),
            min(0xFFFFFFFF, int(asset.get("sample_rate", 0))),
            int(asset["data_offset"]), int(asset["size"]),
            min(0xFFFFFFFF, int(asset.get("duration_ms", 0))),
            0, 0,
        ))
    if len(asset_blob) != len(assets) * fmt.ASSET.size:
        raise PackError("internal ASSET record size error")

    cover_asset_id = 0
    if story.get("cover"):
        cover_asset_id = asset_map.get(("image", story["cover"]), 0)

    flags = fmt.FLAG_AUDIO_ORIGINAL if include_audio else 0
    flags |= fmt.FLAG_IMAGES_RGB888 if pixel_format == "rgb888" else fmt.FLAG_IMAGES_RGB565_LE

    meta_blob = fmt.META.pack(
        title_off, brand_off, display_title_off, display_subtitle_off,
        cover_asset_id, default_index, len(languages), 0,
        *language_code_offsets, *language_label_offsets,
        max_width, max_height,
        len(chapters), len(scene_docs), line_count, len(assets), len(pool.data), flags,
        0, 0, 0, 0,
    )
    assert len(meta_blob) == fmt.META.size

    sections = [
        ("META", meta_off, len(meta_blob), 1),
        ("CHAP", chap_off, len(chapter_blob), len(chapters)),
        ("SCEN", scen_off, len(scene_blob), len(scene_docs)),
        ("LINE", line_off, len(line_blob), line_count),
        ("TEXT", text_off, len(pool.data), pool.count),
        ("ASET", aset_off, len(asset_blob), len(assets)),
        ("DATA", data_off, data_end - data_off, 0),
    ]
    header_blob = fmt.make_header(flags=flags, file_size=file_size, created_unix=int(time.time()))

    report("写入包索引")
    part = out_path.with_suffix(out_path.suffix + ".part")
    with part.open("wb") as stream:
        stream.write(header_blob)
        stream.seek(fmt.HEADER_SIZE)
        for tag, offset, size, count in sections:
            stream.write(fmt.SECTION.pack(fmt.tag_bytes(tag), offset, size, count, 0))
        stream.seek(meta_off)
        stream.write(meta_blob)
        stream.seek(chap_off)
        stream.write(chapter_blob)
        stream.seek(scen_off)
        stream.write(scene_blob)
        stream.seek(line_off)
        stream.write(line_blob)
        stream.seek(text_off)
        stream.write(pool.data)
        stream.seek(aset_off)
        stream.write(asset_blob)

        # write payloads in offset order
        for index, asset in enumerate(image_assets, 1):
            report("写入图片", index, len(image_assets))
            payload = image_payload(asset["source"], asset["width"], asset["height"], pixel_format)
            if len(payload) != asset["size"]:
                raise PackError(f"image payload size mismatch: {asset['path']}")
            stream.seek(asset["data_offset"])
            stream.write(payload)
        for index, asset in enumerate(audio_assets, 1):
            report("写入音频", index, len(audio_assets))
            stream.seek(asset["data_offset"])
            remaining = asset["size"]
            with asset["source"].open("rb") as source_stream:
                while remaining > 0:
                    chunk = source_stream.read(min(1024 * 1024, remaining))
                    if not chunk:
                        raise PackError(f"short read: {asset['path']}")
                    stream.write(chunk)
                    remaining -= len(chunk)
        stream.truncate(file_size)

    part.replace(out_path)
    report("打包完成")
    return {
        "path": str(out_path),
        "size": file_size,
        "game": game_id,
        "title": str(story.get("game") or game.get("title")),
        "width": max_width,
        "height": max_height,
        "pixel_format": pixel_format,
        "chapters": len(chapters),
        "scenes": len(scene_docs),
        "lines": line_count,
        "images": len(image_assets),
        "audio": len(audio_assets),
        "assets": len(assets),
        "languages": len(languages),
    }


def main() -> None:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    ap = argparse.ArgumentParser(description="Convert an imported game to one XPK1 file.")
    ap.add_argument("--game", required=True, help="library id, e.g. kinsenka/ginka/valktune/atri")
    ap.add_argument("--out", help="output .xpk path")
    ap.add_argument("--width", type=int, default=1280, help="target max width (default 1280)")
    ap.add_argument("--height", type=int, default=452, help="target max height (default 452)")
    ap.add_argument("--pixel-format", choices=("rgb888", "rgb565"), default="rgb888")
    ap.add_argument("--no-audio", action="store_true")
    ap.add_argument("--list", action="store_true", help="list imported games and exit")
    args = ap.parse_args()

    if args.list:
        for game in load_library():
            print(f"{game['id']:10} {game['title']}  ({game['scenes']} scenes, {game['lines']} lines)")
        return

    game = find_game(args.game)
    out = Path(args.out) if args.out else ROOT / "dist" / f"{game['id']}_p4_rgb888_{args.width}x{args.height}.xpk"
    started = time.time()

    def progress(stage: str, current: int, total: int) -> None:
        if total:
            print(f"\r{stage}: {current}/{total}", end="", flush=True)
        else:
            print(stage, flush=True)

    result = build_pack(
        args.game, out, max_width=args.width, max_height=args.height,
        pixel_format=args.pixel_format, include_audio=not args.no_audio,
        progress=progress,
    )
    print()
    print(json.dumps(result, ensure_ascii=False, indent=2))
    print(f"耗时 {time.time() - started:.1f}s")


if __name__ == "__main__":
    main()
