"""Build the multi-game static-reader library from decrypted Hxv4/KiriKiri data.

For each game this extracts the compiled KAG/PSB scenarios into compact JSON:
  windows_player/games/<game>/story.json
  windows_player/games/<game>/scenes/<unit>.json

Only the static-reader subset is kept:
  - localized speaker / displayed text
  - the voice attached to a line (if any)
  - one static picture per line (background or the topmost valid event CG)
  - the BGM set at that line
"""
from __future__ import annotations

import hashlib
import json
import re
import sys
from collections import Counter
from pathlib import Path
from typing import Any


ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "work"
PLAYER = ROOT / "windows_player"
GAMES_DIR = PLAYER / "games"

sys.path.insert(0, str(ROOT / "tools" / "psb_python"))
from psb import parse_psb  # noqa: E402


MEDIA_NAME = "xp3hnp"
UUID_RE = re.compile(r"\[[^\]\r\n]{1,64}\]")
SCENE_RE = re.compile(r"^scn(\d+)_(\d+)$")
VAL_RE = re.compile(r"^scn(\d+)_(\d+)([a-z]*)$")
EVENT_EFFECT_PREFIXES = (
    "mask_", "clip_", "color,", "lay_", "bgi_", "bge", "wipe", "rule",
)
LANG_LABELS = {
    "zh": "简体中文",
    "ja": "日本語",
    "en": "English",
    "tw": "繁體中文",
    "kr": "한국어",
}
LANG_ORDER = ("zh", "ja", "en", "tw", "kr")

CONFIGS: list[dict[str, Any]] = [
    {
        "id": "kinsenka",
        "extracted": "extracted",
        "archives": ["full_data"],
        "title": "将花朵献与你 -Kinsenka-",
        "brand": "KINSENKA",
        "displayTitle": "将花朵献与你",
        "displaySubtitle": "-Kinsenka-",
        "chapters": [
            {"id": 1, "label": "第一章"},
            {"id": 2, "label": "第二章"},
            {"id": 3, "label": "第三章"},
            {"id": 4, "label": "第四章"},
            {"id": 5, "label": "第五章"},
        ],
        "coverCandidates": ["eyecatch01.png"],
    },
    {
        "id": "ginka",
        "extracted": "extracted_ginka",
        "archives": None,
        "title": "GINKA",
        "brand": "GINKA",
        "displayTitle": "GINKA",
        "displaySubtitle": "銀花",
        "chapters": [
            {"id": 1, "label": "本篇"},
            {"id": 2, "label": "短篇 / 体验版"},
        ],
        "coverCandidates": [],
    },
    {
        "id": "valktune",
        "extracted": "extracted_valktune",
        "archives": None,
        "title": "Valkyrie Tune",
        "brand": "VALKYRIE TUNE",
        "displayTitle": "Valkyrie Tune",
        "displaySubtitle": "ヴァルキリーチューン",
        "chapters": [{"id": 1, "label": "本篇"}],
        "coverCandidates": [],
    },
    {
        "id": "atri",
        "extracted": "extracted_atri",
        "source": "direct_psb",
        "text_layout": "atri",
        "language_codes": ["ja", "en", "zh", "tw"],
        "archives": None,
        "title": "ATRI -My Dear Moments-",
        "brand": "ATRI",
        "displayTitle": "ATRI",
        "displaySubtitle": "-My Dear Moments-",
        "chapters": [{"id": 1, "label": "本篇"}],
        "coverCandidates": [],
    },
]


def file_hash_hex(filename: str) -> str:
    data = filename.lower().encode("utf-16le") + MEDIA_NAME.encode("utf-16le")
    return hashlib.blake2s(data, digest_size=32).hexdigest()


def load_hash_map(extract_dir: Path) -> dict[str, dict]:
    by_hash: dict[str, dict] = {}
    for manifest in extract_dir.glob("*/manifest.jsonl"):
        for line in manifest.read_text(encoding="utf-8").splitlines():
            item = json.loads(line)
            by_hash[item["file_hash"]] = item
    return by_hash


def normalize_lang(code: str) -> str:
    code = code.lower()
    if code in ("cn", "zh", "zhs", "zh-cn", "sc"):
        return "zh"
    if code in ("jp", "ja", "ja-jp"):
        return "ja"
    if code in ("tw", "zht", "zh-tw", "tc"):
        return "tw"
    if code in ("kr", "ko", "ko-kr"):
        return "kr"
    if code in ("en", "en-us"):
        return "en"
    return code


def clean_display(text: object) -> str:
    if not isinstance(text, str):
        return ""
    # Drop ruby/emphasis annotations like [Tsui,0] from compiled KAG text.
    return UUID_RE.sub("", text).strip()


def text_of_row(row: object) -> tuple[str, str]:
    if not isinstance(row, list) or len(row) < 2:
        return "", ""
    speaker = row[0] if isinstance(row[0], str) else ""
    raw = row[1] if isinstance(row[1], str) else ""
    display = raw
    if len(row) > 3 and isinstance(row[3], str) and row[3].strip():
        display = row[3]
    return speaker.strip(), clean_display(display)


def title_to_dict(title: object, language_codes: list[str]) -> dict[str, str]:
    if isinstance(title, str):
        return {"ja": title} if title else {}
    if not isinstance(title, list):
        return {}
    result: dict[str, str] = {}
    for idx, code in enumerate(language_codes):
        if idx < len(title) and isinstance(title[idx], str) and title[idx]:
            result[code] = title[idx]
    return result


def derive_text_transitions(scene: dict) -> list[dict | None]:
    """Map each text entry to the last KAG `trans` command before its runtime line.

    In the compiled scene, text-displaying numeric entries have a length of 8.
    This holds for all four games' script layouts.  When a scene's count does
    not line up exactly (some special chapters include extra *8-length* control
    lines), we deliberately return no timing for that chapter instead of
    applying a doubtful transition to the wrong sentence.
    """
    texts = scene.get("texts") or []
    pending = None
    schedule: list[dict | None] = []
    for line in scene.get("lines") or []:
        if not isinstance(line, list):
            continue
        if "trans" in line:
            pos = line.index("trans")
            if pos + 1 < len(line) and isinstance(line[pos + 1], dict):
                pending = line[pos + 1]
        if len(line) == 8 and isinstance(line[0], int):
            schedule.append(pending)
            pending = None
    if len(schedule) != len(texts):
        return [None] * len(texts)
    return schedule


def find_scenario_roots(extract_dir: Path, allowed_archives: list[str] | None) -> dict[str, dict]:
    """Return latest/largest scenario PSB for each .ks name."""
    picked: dict[str, dict] = {}
    for manifest in sorted(extract_dir.glob("*/manifest.jsonl")):
        archive = manifest.parent.name
        if allowed_archives is not None and archive not in allowed_archives:
            continue
        for line in manifest.read_text(encoding="utf-8").splitlines():
            item = json.loads(line)
            if not (item.get("detected_type") or "").startswith("PSB v3"):
                continue
            path = extract_dir / item["output"]
            try:
                raw = path.read_bytes()
                if not raw.startswith(b"PSB\0"):
                    continue
                parsed = parse_psb(raw).root
            except Exception:
                continue
            if not isinstance(parsed, dict):
                continue
            name = parsed.get("name")
            scenes = parsed.get("scenes")
            if not isinstance(name, str) or not name.endswith(".ks") or not scenes:
                continue
            if not any(isinstance(scene, dict) and (scene.get("texts") or []) for scene in scenes):
                continue
            previous = picked.get(name)
            # Patches normally are bigger than the base version.  A same-sized
            # duplicate simply stays with the first encountered copy.
            if previous is None or item["original_size"] > previous["item"]["original_size"]:
                picked[name] = {
                    "item": item,
                    "archive": archive,
                    "root": parsed,
                }
    return picked


def find_direct_scenario_roots(extract_dir: Path) -> dict[str, dict]:
    """ATRI (old CxEncryption scheme) is extracted with real filenames.

    Its compiled scenarios sit in the extraction root as *.ks.scn; their root
    PSB object has the same scene/text structure as the Hxv4 games.
    """
    picked: dict[str, dict] = {}
    for path in sorted(extract_dir.glob("*.ks.scn")):
        try:
            root = parse_psb(path.read_bytes()).root
        except Exception:
            continue
        if not isinstance(root, dict):
            continue
        name = root.get("name")
        if not isinstance(name, str) or not root.get("scenes"):
            continue
        picked[name] = {"root": root, "path": path}
    return picked


def unit_key_kinsenka(base: str, label: str, scene_idx: int) -> tuple[int, tuple]:
    match = SCENE_RE.match(base)
    if not match:
        raise ValueError(f"unexpected Kinsenka scene name: {base}")
    return int(match.group(1)), (int(match.group(2)), scene_idx)


def unit_key_ginka(base: str, label: str, scene_idx: int) -> tuple[int, tuple]:
    if base.startswith("pro_"):
        return 2, (base, scene_idx)
    if base == "after":
        return 1, (100000, scene_idx)
    match = re.match(r"scn(\d+)", base)
    if not match:
        raise ValueError(f"unexpected GINKA scene name: {base}")
    return 1, (int(match.group(1)), scene_idx)


def unit_key_valktune(base: str, label: str, scene_idx: int) -> tuple[int, tuple]:
    match = VAL_RE.match(base)
    if not match:
        raise ValueError(f"unexpected ValkyrieTune scene name: {base}")
    suffix = match.group(3) or ""
    suffix_order = (0, "") if not suffix else (1, suffix)
    return 1, (int(match.group(1)), int(match.group(2)), suffix_order, scene_idx)


def unit_key_atri(base: str, label: str, scene_idx: int) -> tuple[int, tuple]:
    match = re.match(r"^b(\d+)$", base)
    if not match:
        raise ValueError(f"unexpected ATRI scene name: {base}")
    return 1, (int(match.group(1)), scene_idx)


UNIT_KEY_FUNCS = {
    "kinsenka": unit_key_kinsenka,
    "ginka": unit_key_ginka,
    "valktune": unit_key_valktune,
    "atri": unit_key_atri,
}


def build_game(config: dict[str, Any]) -> dict:
    game_id = config["id"]
    extract_dir = WORK / config["extracted"]
    out_dir = GAMES_DIR / game_id
    scenes_dir = out_dir / "scenes"
    scenes_dir.mkdir(parents=True, exist_ok=True)
    for old in scenes_dir.glob("*.json"):
        old.unlink()

    direct_source = config.get("source") == "direct_psb"
    if direct_source:
        # ATRI was unpacked by GARbro/CxEncryption and has real filenames.
        direct_by_name: dict[str, Path] = {}
        for path in extract_dir.rglob("*"):
            if not path.is_file():
                continue
            key = path.name.lower()
            old = direct_by_name.get(key)
            if old is None or path.stat().st_size > old.stat().st_size:
                direct_by_name[key] = path
        roots = find_direct_scenario_roots(extract_dir)

        def resolve(filename: str) -> str | None:
            path = direct_by_name.get(filename.lower())
            return path.relative_to(extract_dir).as_posix() if path else None
    else:
        by_hash = load_hash_map(extract_dir)
        roots = find_scenario_roots(extract_dir, config["archives"])

        def resolve(filename: str) -> str | None:
            item = by_hash.get(file_hash_hex(filename))
            if not item:
                return None
            path = item["output"]
            return path if (extract_dir / path).exists() else None

    def resolve_asset(base: str, extensions: tuple[str, ...]) -> str | None:
        for ext in extensions:
            found = resolve(base + ext)
            if found:
                return found
        return None

    # All language codes used by this game.  Original text is always Japanese;
    # the extra language order comes from each PSB's `languages` array.
    language_set: set[str] = {"ja"}
    root_language_codes: dict[str, list[str]] = {}
    for name, info in roots.items():
        if config.get("language_codes"):
            codes = [normalize_lang(code) for code in config["language_codes"]]
            if codes[0] != "ja":
                codes = ["ja"] + [code for code in codes if code != "ja"]
        else:
            extras = [normalize_lang(code) for code in (info["root"].get("languages") or [])]
            codes = ["ja"] + [code for code in extras if code != "ja"]
        root_language_codes[name] = codes
        language_set.update(codes)
    languages = [code for code in LANG_ORDER if code in language_set]
    # Include any unexpected language code too, with a readable fallback label.
    languages += sorted(code for code in language_set if code not in languages)

    raw_units: list[dict] = []
    for name, info in roots.items():
        root = info["root"]
        base = name.removesuffix(".ks")
        codes = root_language_codes[name]
        for scene_idx, scene in enumerate(root.get("scenes") or []):
            if not isinstance(scene, dict):
                continue
            texts = scene.get("texts") or []
            if not texts:
                continue
            label = str(scene.get("label") or "")
            chapter, sort_key = UNIT_KEY_FUNCS[game_id](base, label, scene_idx)
            unit_id = base if label == "*start" else f"{base}__{label.lstrip('*')}"
            title = title_to_dict(scene.get("title"), codes)
            if label != "*start":
                suffix = f" · {label.lstrip('*')}"
                title = {code: value + suffix for code, value in title.items()}
            raw_units.append({
                "root_name": name,
                "root": root,
                "base": base,
                "label": label,
                "scene": scene,
                "scene_idx": scene_idx,
                "codes": codes,
                "chapter": chapter,
                "sort_key": sort_key,
                "unit_id": unit_id,
                "title": title,
            })

    raw_units.sort(key=lambda u: (u["chapter"], u["sort_key"]))
    if len({u["unit_id"] for u in raw_units}) != len(raw_units):
        raise RuntimeError(f"{game_id}: duplicate unit ids")

    scenes_index: list[dict] = []
    all_lines_total = 0
    voice_total = 0
    visual_sources: Counter[str] = Counter()
    visual_changes = 0
    bgm_changes = 0
    unresolved_assets: Counter[str] = Counter()
    unresolved_visuals: set[str] = set()
    first_visual: str | None = None
    atri_layout = config.get("text_layout") == "atri"

    for order, unit in enumerate(raw_units):
        unit_id = unit["unit_id"]
        codes = unit["codes"]
        scene = unit["scene"]
        transition_schedule = derive_text_transitions(scene)
        lines: list[dict] = []
        last_visual: str | None = None
        last_bgm: str | None = None

        for text_idx, text_item in enumerate(scene["texts"]):
            if atri_layout:
                # Old CxEncryption-era compiled KAG: [speaker, alias, rows,
                # voice-info, length, env].  Localization rows are at [2].
                rows = text_item[2] if len(text_item) > 2 else []
                fallback_speaker = text_item[0] if isinstance(text_item[0], str) else ""
                voice_info_value = text_item[3] if len(text_item) > 3 else None
                env_index = 5
            else:
                # Hxv4-era compiled KAG: [text, rows, voice-info, length, env].
                rows = text_item[1] if len(text_item) > 1 else []
                fallback_speaker = ""
                voice_info_value = text_item[2] if len(text_item) > 2 else None
                env_index = 4
            if not isinstance(rows, list):
                continue
            localized: dict[str, dict[str, str]] = {}
            for idx, row in enumerate(rows):
                if idx >= len(codes):
                    break
                speaker, display = text_of_row(row)
                if not speaker and fallback_speaker:
                    speaker = fallback_speaker
                localized[codes[idx]] = {"speaker": speaker, "text": display}
            if not any(value["text"] for value in localized.values()):
                continue

            voice_names: list[str] = []
            info = voice_info_value
            if isinstance(info, list):
                for voice_info in info:
                    if isinstance(voice_info, dict):
                        voice_name = voice_info.get("voice")
                        if isinstance(voice_name, str) and voice_name:
                            voice_names.append(voice_name)
            voice_asset = None
            for voice_name in voice_names:
                voice_asset = resolve_asset(voice_name.lower(), (".ogg", ".opus", ".wav"))
                if voice_asset:
                    break
            if voice_asset:
                voice_total += 1
            elif voice_names:
                unresolved_assets["voice"] += 1

            env = text_item[env_index] if len(text_item) > env_index else None
            data = env.get("data") if isinstance(env, dict) else None
            ev_visual: str | None = None
            background_candidates: list[str] = []
            bgm: str | None = None
            if isinstance(data, list):
                for update in data:
                    if not isinstance(update, list) or len(update) < 3:
                        continue
                    kind, value = update[0], update[2]
                    if not isinstance(kind, str) or not isinstance(value, dict):
                        continue
                    if kind == "bgm":
                        replay = value.get("replay")
                        filename = replay.get("filename") if isinstance(replay, dict) else None
                        if isinstance(filename, str) and filename:
                            found = resolve_asset(filename.lower(), (".ogg", ".opus"))
                            if found:
                                bgm = found
                            else:
                                unresolved_assets["bgm"] += 1
                        else:
                            bgm = None
                    elif kind == "bg" or re.fullmatch(r"bg\d*", kind) or kind.startswith("ev"):
                        redraw = value.get("redraw")
                        image_file = redraw.get("imageFile") if isinstance(redraw, dict) else None
                        filename = image_file.get("file") if isinstance(image_file, dict) else None
                        if not isinstance(filename, str) or not filename:
                            continue
                        found = resolve_asset(filename.lower(), (".png", ".tlg", ".webp", ".jpg"))
                        if not found:
                            if kind not in ("bg",) or filename not in ("lay_white", "lay_red"):
                                if not kind.startswith("ev") and kind != "bg":
                                    pass
                            if not kind.startswith("ev") and kind in ("bg",):
                                unresolved_visuals.add(filename)
                            continue
                        if kind == "bg" or re.fullmatch(r"bg\d*", kind):
                            background_candidates.append(found)
                        elif not filename.startswith(EVENT_EFFECT_PREFIXES):
                            ev_visual = found

            visual = ev_visual
            if visual:
                visual_sources["event"] += 1
            elif background_candidates:
                visual = background_candidates[-1]
                visual_sources["background"] += 1
            else:
                visual_sources["none"] += 1

            anim = None
            if visual != last_visual:
                transition = transition_schedule[text_idx]
                if transition:
                    try:
                        ms = int(round(float(transition.get("time", 0))))
                    except (TypeError, ValueError):
                        ms = 0
                    if ms > 0:
                        method = str(transition.get("method") or "")
                        anim = {
                            "kind": "wipe" if method == "universal" else "fade",
                            "ms": min(ms, 4000),
                        }
                        rule = transition.get("rule")
                        if method == "universal" and isinstance(rule, str) and rule:
                            anim["rule"] = rule
                visual_changes += 1
                last_visual = visual
            if bgm != last_bgm:
                bgm_changes += 1
                last_bgm = bgm
            if first_visual is None and visual:
                first_visual = visual

            # Only present language entries are emitted for sparse/localized
            # text; the reader falls back to Japanese when a language is absent.
            line = {
                "speaker": {lang: localized.get(lang, {}).get("speaker", "") for lang in languages},
                "text": {lang: localized.get(lang, {}).get("text", "") for lang in languages},
                "voice": voice_asset,
                "bg": visual,
                "bgm": bgm,
            }
            if anim:
                line["anim"] = anim
            lines.append(line)

        scene_out = {"id": unit_id, "title": unit["title"], "lines": lines}
        (scenes_dir / f"{unit_id}.json").write_text(
            json.dumps(scene_out, ensure_ascii=False, separators=(",", ":")),
            encoding="utf-8",
        )
        scenes_index.append({
            "id": unit_id,
            "chapter": unit["chapter"],
            "order": order,
            "title": unit["title"],
            "lines": len(lines),
        })
        all_lines_total += len(lines)
        if len(raw_units) <= 40 or order % 10 == 0:
            print(f"  {unit_id:26} {len(lines):4} lines")

    cover = None
    for candidate in config.get("coverCandidates") or []:
        cover = resolve(candidate.lower())
        if cover:
            break
    if cover is None:
        cover = first_visual

    index = {
        "version": 1,
        "id": game_id,
        "game": config["title"],
        "brand": config["brand"],
        "displayTitle": config["displayTitle"],
        "displaySubtitle": config["displaySubtitle"],
        "subtitle": "Windows 静态阅读原型",
        "languages": [[code, LANG_LABELS.get(code, code)] for code in languages],
        "defaultLanguage": "zh" if "zh" in languages else languages[0],
        "cover": cover,
        "chapters": sorted(config["chapters"], key=lambda c: c["id"]),
        "scenes": scenes_index,
    }
    (out_dir / "story.json").write_text(
        json.dumps(index, ensure_ascii=False, separators=(",", ":")),
        encoding="utf-8",
    )
    print(
        f"[{game_id}] units={len(scenes_index)} lines={all_lines_total} voices={voice_total} "
        f"visuals={dict(visual_sources)} visualChanges={visual_changes} bgmChanges={bgm_changes} "
        f"unresolved={dict(unresolved_assets)}"
    )
    if unresolved_visuals:
        print(f"  unresolved visual names ({len(unresolved_visuals)}): {sorted(unresolved_visuals)[:20]}")

    return {
        "id": game_id,
        "title": config["title"],
        "brand": config["brand"],
        "displayTitle": config["displayTitle"],
        "displaySubtitle": config["displaySubtitle"],
        "extractedRoot": config["extracted"],
        "story": f"games/{game_id}/story.json",
        "scenes": len(scenes_index),
        "lines": all_lines_total,
    }


def main() -> None:
    GAMES_DIR.mkdir(parents=True, exist_ok=True)
    library_games: list[dict] = []
    for config in CONFIGS:
        print(f"\n=== {config['id']} ===")
        if not (WORK / config["extracted"]).exists():
            print(f"  SKIP: {WORK / config['extracted']} missing")
            continue
        library_games.append(build_game(config))

    (PLAYER / "games.json").write_text(
        json.dumps({"games": library_games}, ensure_ascii=False, indent=2),
        encoding="utf-8",
    )
    print("\nwrote", PLAYER / "games.json")


if __name__ == "__main__":
    main()
