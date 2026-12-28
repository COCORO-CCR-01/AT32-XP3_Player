"""Inspect / verify / preview an XPK1 single-file pack on Windows."""
from __future__ import annotations

import argparse
import json
import mmap
import struct
import sys
from collections import Counter
from pathlib import Path

import xpk_format as fmt


class XpkError(RuntimeError):
    pass


def _read_cstring(mm: mmap.mmap, text_off: int, text_size: int, offset: int) -> str:
    if offset == 0:
        return ""
    if offset >= text_size:
        raise XpkError(f"string offset outside TEXT: {offset}")
    beginning = text_off + offset
    end = mm.find(b"\0", beginning, text_off + text_size)
    if end < 0:
        raise XpkError(f"unterminated string at TEXT+{offset}")
    return mm[beginning:end].decode("utf-8")


def _section_info(mm: mmap.mmap):
    magic, version, header_size, flags, section_count, file_size, created_unix, _ = fmt.HEADER.unpack_from(mm, 0)
    if magic != fmt.MAGIC:
        raise XpkError("not an XPK1 file (bad magic)")
    if version != fmt.VERSION:
        raise XpkError(f"unsupported version {version}")
    if header_size != fmt.HEADER_SIZE:
        raise XpkError(f"unexpected header size {header_size}")
    if section_count != fmt.SECTION_COUNT:
        raise XpkError(f"unexpected section count {section_count}")
    if file_size != len(mm):
        raise XpkError(f"header file_size={file_size} but actual size={len(mm)}")
    sections = {}
    for index in range(section_count):
        raw = fmt.SECTION.unpack_from(mm, fmt.HEADER_SIZE + index * fmt.SECTION_ENTRY_SIZE)
        tag = raw[0].rstrip(b"\0").decode("ascii", "replace")
        offset, size, count = raw[1], raw[2], raw[3]
        if offset + size > len(mm):
            raise XpkError(f"section {tag} out of file bounds")
        if offset % fmt.ALIGNMENT:
            raise XpkError(f"section {tag} is not {fmt.ALIGNMENT}-byte aligned")
        sections[tag] = {"offset": offset, "size": size, "count": count}
    expected = set(fmt.SECTION_TAGS)
    if set(sections) != expected:
        raise XpkError(f"section tags mismatch: {sorted(sections)}")
    return {
        "magic": magic, "version": version, "flags": flags, "file_size": file_size,
        "created_unix": created_unix, "sections": sections,
    }


def verify_xpk(path: str | Path) -> dict:
    """Validate structure and return a summary. Raises XpkError on failure."""
    path = Path(path)
    with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        header = _section_info(mm)
        sections = header["sections"]
        meta_sec = sections["META"]
        if meta_sec["count"] != 1 or meta_sec["size"] != fmt.META.size:
            raise XpkError("META section has wrong size/count")
        meta = fmt.META.unpack_from(mm, meta_sec["offset"])
        title_off, brand_off, display_title_off, display_subtitle_off, cover_id = meta[0:5]
        default_lang, lang_count, reserved0 = meta[5:8]
        lang_code_offsets = meta[8:13]
        lang_label_offsets = meta[13:18]
        (max_w, max_h, chapter_count, scene_count, line_count, asset_count,
         text_size, flags) = meta[18:26]
        if not (1 <= lang_count <= fmt.MAX_LANGUAGES):
            raise XpkError("bad language count")
        text_sec = sections["TEXT"]
        if text_sec["size"] != text_size:
            raise XpkError("TEXT section size does not match META.text_size")
        text_off = text_sec["offset"]
        if sections["CHAP"]["size"] != chapter_count * fmt.CHAPTER.size:
            raise XpkError("CHAP size mismatch")
        if sections["SCEN"]["count"] != scene_count or sections["SCEN"]["size"] != scene_count * fmt.SCENE.size:
            raise XpkError("SCEN size/count mismatch")
        if sections["LINE"]["count"] != line_count or sections["LINE"]["size"] != line_count * fmt.LINE.size:
            raise XpkError("LINE size/count mismatch")
        if sections["ASET"]["count"] != asset_count or sections["ASET"]["size"] != asset_count * fmt.ASSET.size:
            raise XpkError("ASET size/count mismatch")
        data_sec = sections["DATA"]
        if data_sec["offset"] % fmt.ALIGNMENT:
            raise XpkError("DATA section not aligned")

        # metadata strings
        title = _read_cstring(mm, text_off, text_size, title_off)
        brand = _read_cstring(mm, text_off, text_size, brand_off)
        display_title = _read_cstring(mm, text_off, text_size, display_title_off)
        display_subtitle = _read_cstring(mm, text_off, text_size, display_subtitle_off)
        languages = []
        for index in range(lang_count):
            languages.append({
                "code": _read_cstring(mm, text_off, text_size, lang_code_offsets[index]),
                "label": _read_cstring(mm, text_off, text_size, lang_label_offsets[index]),
            })

        # chapters
        chapters = []
        chapters_off = sections["CHAP"]["offset"]
        for index in range(chapter_count):
            chapter_id, label_off = fmt.CHAPTER.unpack_from(mm, chapters_off + index * fmt.CHAPTER.size)
            chapters.append({"id": chapter_id, "label": _read_cstring(mm, text_off, text_size, label_off)})

        # scenes
        scenes = []
        scenes_off = sections["SCEN"]["offset"]
        expected_first_line = 0
        for index in range(scene_count):
            values = fmt.SCENE.unpack_from(mm, scenes_off + index * fmt.SCENE.size)
            id_off = values[0]
            title_offsets = values[1:6]
            first_line, scene_lines, chapter_id, scene_flags, scene_reserved = values[6:]
            if first_line != expected_first_line:
                raise XpkError("scene first_line is not contiguous")
            expected_first_line += scene_lines
            scenes.append({
                "index": index,
                "id": _read_cstring(mm, text_off, text_size, id_off),
                "title": [_read_cstring(mm, text_off, text_size, off) for off in title_offsets],
                "first_line": first_line,
                "line_count": scene_lines,
                "chapter": chapter_id,
                "flags": scene_flags,
            })
        if expected_first_line != line_count:
            raise XpkError("scene ranges do not cover all lines")

        # assets
        assets = []
        assets_off = sections["ASET"]["offset"]
        seen_ids = set()
        for index in range(asset_count):
            values = fmt.ASSET.unpack_from(mm, assets_off + index * fmt.ASSET.size)
            asset_id, kind, codec, channels, asset_flags, width, height, sample_rate, data_offset, data_size, duration_ms, r0, r1 = values
            if asset_id != index + 1 or asset_id in seen_ids:
                raise XpkError("asset ids must be 1..N in order")
            seen_ids.add(asset_id)
            if data_offset % fmt.ALIGNMENT:
                raise XpkError(f"asset {asset_id} data not aligned")
            if data_offset < data_sec["offset"] or data_offset + data_size > data_sec["offset"] + data_sec["size"]:
                raise XpkError(f"asset {asset_id} data outside DATA section")
            if data_offset + data_size > len(mm):
                raise XpkError(f"asset {asset_id} extends past file")
            if kind == fmt.ASSET_IMAGE:
                bpp = 3 if codec == fmt.CODEC_RGB888 else 2 if codec == fmt.CODEC_RGB565_LE else None
                if bpp is None:
                    raise XpkError(f"asset {asset_id}: unknown image codec {codec}")
                if width == 0 or height == 0 or data_size != width * height * bpp:
                    raise XpkError(f"asset {asset_id}: image size/dimension mismatch")
            elif kind == fmt.ASSET_AUDIO:
                if codec not in (fmt.CODEC_OGG_VORBIS, fmt.CODEC_OGG_OPUS, fmt.CODEC_WAV_PCM, fmt.CODEC_UNKNOWN):
                    raise XpkError(f"asset {asset_id}: unknown audio codec {codec}")
            else:
                raise XpkError(f"asset {asset_id}: unknown kind {kind}")
            assets.append({
                "id": asset_id, "kind": kind, "codec": codec, "channels": channels,
                "width": width, "height": height, "sample_rate": sample_rate,
                "data_offset": data_offset, "data_size": data_size, "duration_ms": duration_ms,
                "flags": asset_flags,
            })
        if cover_id > asset_count:
            raise XpkError("cover asset id out of range")

        # lines
        lines_off = sections["LINE"]["offset"]
        anim_counts = Counter()
        asset_kind_hist = Counter()
        for asset in assets:
            asset_kind_hist[asset["kind"]] += 1
        line_texts = []
        for index in range(line_count):
            values = fmt.LINE.unpack_from(mm, lines_off + index * fmt.LINE.size)
            text_offsets = values[0:5]
            speaker_offsets = values[5:10]
            image_id, bgm_id, voice_id, anim_ms, anim_kind, anim_dir = values[10:16]
            if image_id > asset_count or bgm_id > asset_count or voice_id > asset_count:
                raise XpkError(f"line {index}: asset id out of range")
            if image_id and assets[image_id - 1]["kind"] != fmt.ASSET_IMAGE:
                raise XpkError(f"line {index}: image id points to non-image")
            if bgm_id and assets[bgm_id - 1]["kind"] != fmt.ASSET_AUDIO:
                raise XpkError(f"line {index}: BGM id points to non-audio")
            if voice_id and assets[voice_id - 1]["kind"] != fmt.ASSET_AUDIO:
                raise XpkError(f"line {index}: voice id points to non-audio")
            if anim_kind > fmt.ANIM_WIPE:
                raise XpkError(f"line {index}: unknown animation kind {anim_kind}")
            anim_counts[anim_kind] += 1
            for language_index in range(lang_count):
                _read_cstring(mm, text_off, text_size, text_offsets[language_index])
                _read_cstring(mm, text_off, text_size, speaker_offsets[language_index])
            if index < 24 and lang_count:
                line_texts.append(_read_cstring(mm, text_off, text_size, text_offsets[0]))

        image_assets = [a for a in assets if a["kind"] == fmt.ASSET_IMAGE]
        audio_assets = [a for a in assets if a["kind"] == fmt.ASSET_AUDIO]
        image_bytes = sum(a["data_size"] for a in image_assets)
        audio_bytes = sum(a["data_size"] for a in audio_assets)
        codec_counts = Counter(
            "image:" + ("RGB888" if a["codec"] == fmt.CODEC_RGB888 else "RGB565")
            if a["kind"] == fmt.ASSET_IMAGE else
            {fmt.CODEC_OGG_VORBIS: "ogg_vorbis", fmt.CODEC_OGG_OPUS: "ogg_opus",
             fmt.CODEC_WAV_PCM: "wav", fmt.CODEC_UNKNOWN: "unknown"}.get(a["codec"], str(a["codec"]))
            for a in assets
        )
        summary = {
            "path": str(path),
            "file_size": len(mm),
            "flags": flags,
            "title": title,
            "brand": brand,
            "display_title": display_title,
            "display_subtitle": display_subtitle,
            "languages": languages,
            "default_language": default_lang,
            "chapter_count": chapter_count,
            "scene_count": scene_count,
            "line_count": line_count,
            "asset_count": asset_count,
            "image_count": len(image_assets),
            "audio_count": len(audio_assets),
            "image_bytes": image_bytes,
            "audio_bytes": audio_bytes,
            "max_image_width": max_w,
            "max_image_height": max_h,
            "chapters": chapters,
            "scenes_sample": scenes[:3],
            "text_bytes": text_size,
            "image_size_sample": [(a["width"], a["height"]) for a in image_assets[:5]],
            "metadata_cover_asset": cover_id,
            "anim_counts": {"none": anim_counts[fmt.ANIM_NONE], "fade": anim_counts[fmt.ANIM_FADE], "wipe": anim_counts[fmt.ANIM_WIPE]},
            "codecs": dict(codec_counts),
            "line_text_sample": line_texts,
        }
        return summary


def _rgb565_to_rgb(raw: bytes, width: int, height: int) -> bytes:
    try:
        import numpy as np
        from PIL import Image
    except ImportError as exc:
        raise XpkError("Pillow and numpy are required for RGB565 previews") from exc
    value = np.frombuffer(raw, dtype="<u2").reshape(height, width).astype(np.uint32)
    red = ((value >> 11) & 0x1F) * 255 // 31
    green = ((value >> 5) & 0x3F) * 255 // 63
    blue = (value & 0x1F) * 255 // 31
    rgb = np.stack([red, green, blue], axis=-1).astype(np.uint8)
    return Image.fromarray(rgb, "RGB")


def extract_image(pack_path: str | Path, asset_id: int, out_path: str | Path) -> dict:
    """Decode an image asset from XPK (RGB888 or RGB565) to PNG for inspection."""
    try:
        from PIL import Image
    except ImportError as exc:
        raise XpkError("Pillow is required for preview extraction") from exc
    pack_path = Path(pack_path)
    out_path = Path(out_path)
    with pack_path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        header = _section_info(mm)
        sections = header["sections"]
        assets_off = sections["ASET"]["offset"]
        asset_count = sections["ASET"]["count"]
        if not (1 <= asset_id <= asset_count):
            raise XpkError("asset id out of range")
        values = fmt.ASSET.unpack_from(mm, assets_off + (asset_id - 1) * fmt.ASSET.size)
        _, kind, codec, _, _, width, height, _, data_offset, data_size, _, _, _ = values
        if kind != fmt.ASSET_IMAGE:
            raise XpkError("asset is not an image")
        raw = mm[data_offset:data_offset + data_size]
        if codec == fmt.CODEC_RGB888:
            image = Image.frombytes("RGB", (width, height), raw)
        elif codec == fmt.CODEC_RGB565_LE:
            image = _rgb565_to_rgb(raw, width, height)
        else:
            raise XpkError(f"unsupported image codec {codec}")
        out_path.parent.mkdir(parents=True, exist_ok=True)
        image.save(out_path)
        info = {"asset_id": asset_id, "width": width, "height": height, "codec": codec, "out": str(out_path)}
        image.close()
        return info


def main() -> None:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    ap = argparse.ArgumentParser(description="Inspect / verify / preview an XPK1 pack.")
    ap.add_argument("path")
    ap.add_argument("--verify", action="store_true", help="validate full structure")
    ap.add_argument("--json", action="store_true", help="print summary as JSON")
    ap.add_argument("--extract-image", nargs=2, metavar=("ASSET_ID", "OUT_PNG"))
    args = ap.parse_args()
    summary = verify_xpk(args.path)
    if args.extract_image:
        asset_id = int(args.extract_image[0])
        print(json.dumps(extract_image(args.path, asset_id, args.extract_image[1]), ensure_ascii=False))

    if args.json:
        print(json.dumps(summary, ensure_ascii=False, indent=2))
        return
    print(f"XPK1: {summary['path']}")
    print(f"  file size     : {summary['file_size']:,} bytes ({summary['file_size']/1048576:.1f} MiB)")
    print(f"  game          : {summary['title']}  /  {summary['display_title']} {summary['display_subtitle']}")
    print("  languages     : " + ", ".join(f"{x['code']}={x['label']}" for x in summary["languages"]))
    print(f"  target bounds : {summary['max_image_width']} x {summary['max_image_height']}")
    print(f"  chapters/scenes/lines: {summary['chapter_count']} / {summary['scene_count']} / {summary['line_count']:,}")
    print(f"  assets        : {summary['asset_count']} = {summary['image_count']} images + {summary['audio_count']} audio")
    print(f"  image bytes   : {summary['image_bytes']/1048576:.1f} MiB; audio bytes: {summary['audio_bytes']/1048576:.1f} MiB")
    print(f"  codecs        : {summary['codecs']}")
    print(f"  animations    : {summary['anim_counts']}")
    print(f"  sample images : {summary['image_size_sample']}")
    print(f"  first lines   : {summary['line_text_sample'][:3]}")


if __name__ == "__main__":
    try:
        main()
    except XpkError as error:
        print(f"XPK ERROR: {error}", file=sys.stderr)
        raise SystemExit(2)
