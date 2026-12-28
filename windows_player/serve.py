"""Local server for the Windows static-reader prototype.

Run:
    python windows_player/serve.py

It serves windows_player/ at / and the decrypted files in work/extracted/
under /assets/.  Only 127.0.0.1 is bound, and the browser is opened locally.
"""
from __future__ import annotations

import argparse
import json
import posixpath
import threading
import time
import urllib.parse
import webbrowser
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


PLAYER = Path(__file__).resolve().parent
WORKSPACE = PLAYER.parent
EXTRACTED = WORKSPACE / "work" / "extracted"


def load_game_roots() -> dict[str, Path]:
    """Asset roots per game, as built by build_library.py."""
    index = PLAYER / "games.json"
    if not index.exists():
        return {"kinsenka": EXTRACTED} if EXTRACTED.exists() else {}
    library = json.loads(index.read_text(encoding="utf-8"))
    return {
        game["id"]: WORKSPACE / "work" / game["extractedRoot"]
        for game in library.get("games", [])
        if game.get("id") and game.get("extractedRoot")
    }


GAME_ROOTS = load_game_roots()


class Handler(SimpleHTTPRequestHandler):
    server_version = "KinsenkaStaticReader/0.1"

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(PLAYER), **kwargs)

    def _safe_path(self, root: Path, relative: str) -> Path | None:
        relative = posixpath.normpath(relative.replace("\\", "/")).lstrip("/")
        if relative in ("", "."):
            return root
        candidate = (root / relative).resolve()
        try:
            candidate.relative_to(root.resolve())
        except ValueError:
            return None
        return candidate

    def translate_path(self, path: str) -> str:
        parsed = urllib.parse.urlsplit(path)
        url_path = urllib.parse.unquote(parsed.path)
        if url_path.startswith("/assets/"):
            rest = url_path[len("/assets/") :]
            game_id, _, relative = rest.partition("/")
            root = GAME_ROOTS.get(game_id)
            if root is None:
                return str(PLAYER / "__missing_game__")
            resolved = self._safe_path(root, relative)
            if resolved and resolved.is_file():
                return str(resolved)
            return str(PLAYER / "__missing_asset__")

        resolved = self._safe_path(PLAYER, url_path)
        if resolved is None:
            return str(PLAYER / "__missing__")
        if resolved.is_dir():
            resolved = resolved / "index.html"
        return str(resolved)

    def log_message(self, fmt: str, *args: object) -> None:
        # Keep the console usable; only report actual request failures.
        try:
            code = int(args[1]) if len(args) > 1 else 0
        except Exception:
            code = 0
        if code >= 400:
            super().log_message(fmt, *args)

    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--no-open", action="store_true")
    args = ap.parse_args()

    if not (PLAYER / "games.json").exists():
        raise SystemExit(
            "games.json 不存在，请先运行: python windows_player/build_library.py"
        )
    if not GAME_ROOTS or not any(root.exists() for root in GAME_ROOTS.values()):
        raise SystemExit("没有可用的解密资源目录，请先解密 XP3 资源")

    httpd: ThreadingHTTPServer | None = None
    last_error: OSError | None = None
    for port in range(args.port, args.port + 20):
        try:
            httpd = ThreadingHTTPServer(("127.0.0.1", port), Handler)
            break
        except OSError as exc:
            last_error = exc
    if httpd is None:
        raise SystemExit(f"无法绑定本地端口: {last_error}")

    url = f"http://127.0.0.1:{httpd.server_address[1]}/"
    print("XP3 静态阅读器（Windows 原型）")
    print(f"打开: {url}")
    print("只监听 127.0.0.1；按 Ctrl+C 结束。")
    if not args.no_open:
        threading.Thread(target=lambda: (time.sleep(0.3), webbrowser.open(url)), daemon=True).start()
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n已停止。")
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
