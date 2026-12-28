"""Tkinter host application: import an imported game → one XPK1 single file."""
from __future__ import annotations

import json
import os
import queue
import sys
import threading
import time
import traceback
from pathlib import Path

import tkinter as tk
from tkinter import filedialog, messagebox, ttk

from xpk_builder import PackError, build_pack, load_library, ROOT, PLAYER_DIR


APP_TITLE = "XP3 → XPK 上位机 · P4"
HEADER_BG = "#0c1d30"
ACCENT = "#d7a64a"
INK = "#172033"
MUTED = "#627087"
BG = "#eef2f7"
CARD_BORDER = "#d9e0ea"


class XpkApp:
    def __init__(self, root: tk.Tk):
        self.root = root
        self.root.title(APP_TITLE)
        self.root.geometry("960x850")
        self.root.minsize(900, 760)
        self.root.configure(background=BG)

        self.games: list[dict] = []
        self.games_by_label: dict[str, dict] = {}
        self.output_dir = ROOT / "dist"
        self.output_dir.mkdir(exist_ok=True)
        self._auto_output = True
        self._running = False
        self._queue: queue.Queue = queue.Queue()
        self._current_game: dict | None = None

        self._style()
        self._build_ui()
        self._refresh_games()
        self.root.after(80, self._poll_queue)

    # ---------------------------------------------------------------- styling

    def _style(self) -> None:
        style = ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass
        style.configure(".", font=("Microsoft YaHei UI", 10), background=BG, foreground=INK)
        style.configure("TCombobox", padding=5)
        style.configure("TEntry", padding=5)
        style.configure("TCheckbutton", background="#ffffff", foreground=INK)
        style.configure("Card.TFrame", background="#ffffff")
        style.configure("TProgressbar", troughcolor="#e3e9f1", background=ACCENT)

    def _card(self, parent: tk.Misc, title: str) -> tk.Frame:
        frame = tk.Frame(parent, background="#ffffff", highlightbackground=CARD_BORDER,
                         highlightthickness=1, padx=18, pady=13)
        frame.pack(fill="x", pady=(0, 12))
        tk.Label(frame, text=title, background="#ffffff", foreground=HEADER_BG,
                 font=("Microsoft YaHei UI", 11, "bold")).pack(anchor="w", pady=(0, 9))
        return frame

    # ------------------------------------------------------------------- UI

    def _build_ui(self) -> None:
        header = tk.Frame(self.root, background=HEADER_BG, height=96)
        header.pack(fill="x")
        header.pack_propagate(False)
        tk.Label(header, text="XP3 → XPK 上位机", background=HEADER_BG, foreground="#ffffff",
                 font=("Microsoft YaHei UI", 21, "bold")).pack(anchor="w", padx=24, pady=(16, 1))
        tk.Label(header,
                 text="Windows 转码工作台  ·  P4 横屏 1280×452  ·  RGB888  ·  带索引的单文件包",
                 background=HEADER_BG, foreground="#9fb4cb",
                 font=("Microsoft YaHei UI", 10)).pack(anchor="w", padx=26)

        body = tk.Frame(self.root, background=BG)
        body.pack(fill="both", expand=True, padx=16, pady=14)

        # ---- 1. game
        card = self._card(body, "1  导入游戏")
        row = tk.Frame(card, background="#ffffff")
        row.pack(fill="x")
        tk.Label(row, text="已识别游戏库", background="#ffffff", foreground=INK, width=14,
                 anchor="w").pack(side="left")
        self.game_var = tk.StringVar()
        self.game_combo = ttk.Combobox(row, textvariable=self.game_var, state="readonly",
                                       width=52, font=("Microsoft YaHei UI", 10))
        self.game_combo.pack(side="left", fill="x", expand=True, padx=(0, 10))
        self.game_combo.bind("<<ComboboxSelected>>", self._on_game_selected)
        self.refresh_btn = ttk.Button(row, text="刷新游戏库", command=self._refresh_games)
        self.refresh_btn.pack(side="right")
        self.game_info_var = tk.StringVar(value="")
        tk.Label(card, textvariable=self.game_info_var, background="#ffffff", foreground=MUTED,
                 anchor="w", justify="left", wraplength=860).pack(fill="x", pady=(9, 0))

        # ---- 2. output settings
        card = self._card(body, "2  画面与输出设置")
        grid = tk.Frame(card, background="#ffffff")
        grid.pack(fill="x")
        grid.columnconfigure(1, weight=1)

        def info_row(row_index: int, label: str, value: str) -> None:
            tk.Label(grid, text=label, background="#ffffff", foreground=MUTED, width=13,
                     anchor="nw").grid(row=row_index, column=0, sticky="nw", pady=3)
            tk.Label(grid, text=value, background="#ffffff", foreground=INK,
                     anchor="w", justify="left", wraplength=760).grid(
                row=row_index, column=1, sticky="w", pady=3)

        info_row(0, "目标屏幕", "P4 横屏 1280×452")
        info_row(1, "像素格式", "RGB888，raw R,G,B 字节顺序（P4 面板要求，不经 RGB565）")
        info_row(2, "画面缩放",
                 "保留纵横比，等比缩到 1280×452 的框内，不拉伸。16:9 图片约 804×452，"
                 "右侧余下的 476×452 长条区域留给文字/UI。")
        info_row(3, "文件结构",
                 "未加密单文件 .xpk：固定头部 + 分区目录 + 逐句文本/动画索引 + 资源表 + 图片/音频数据。")

        audio_row = tk.Frame(card, background="#ffffff")
        audio_row.pack(fill="x", pady=(8, 0))
        self.audio_var = tk.BooleanVar(value=True)
        self.audio_check = ttk.Checkbutton(
            audio_row, text="包含语音与 BGM（保持原始 Ogg Vorbis / Opus 编码）",
            variable=self.audio_var,
        )
        self.audio_check.pack(side="left")

        out_row = tk.Frame(card, background="#ffffff")
        out_row.pack(fill="x", pady=(11, 0))
        tk.Label(out_row, text="输出文件", background="#ffffff", foreground=MUTED,
                 width=13, anchor="w").pack(side="left")
        self.out_var = tk.StringVar()
        self.out_entry = ttk.Entry(out_row, textvariable=self.out_var)
        self.out_entry.pack(side="left", fill="x", expand=True, padx=(0, 8))
        self.out_entry.bind("<KeyRelease>", self._on_output_edited)
        self.browse_btn = ttk.Button(out_row, text="浏览…", command=self._choose_output)
        self.browse_btn.pack(side="right")

        # ---- 3. convert
        card = self._card(body, "3  生成 XPK")
        action_row = tk.Frame(card, background="#ffffff")
        action_row.pack(fill="x")
        self.start_btn = tk.Button(
            action_row, text="开始转换  ▶", command=self._start_convert,
            bg=ACCENT, fg="#1c1608", activebackground="#efc56c", activeforeground="#1c1608",
            relief="flat", font=("Microsoft YaHei UI", 11, "bold"),
            padx=22, pady=8, cursor="hand2",
        )
        self.start_btn.pack(side="left")
        self.upload_btn = ttk.Button(action_row, text="上传到 P4", command=self._start_upload)
        self.upload_btn.pack(side="left", padx=(10, 0))
        self.open_dir_btn = ttk.Button(action_row, text="打开输出目录",
                                       command=self._open_output_dir, state="disabled")
        self.open_dir_btn.pack(side="left", padx=(10, 0))
        self.status_var = tk.StringVar(value="准备就绪")
        tk.Label(action_row, textvariable=self.status_var, background="#ffffff", foreground=MUTED,
                 anchor="e").pack(side="right", fill="x", expand=True)

        self.progress = ttk.Progressbar(card, mode="determinate", maximum=100,
                                        style="TProgressbar")
        self.progress.pack(fill="x", pady=(11, 0))

        log_frame = tk.Frame(body, background=BG)
        log_frame.pack(fill="both", expand=True, pady=(3, 0))
        self.log = tk.Text(log_frame, height=10, wrap="word", relief="flat",
                           background="#0d1825", foreground="#cbd8e8",
                           insertbackground="white", font=("Consolas", 9),
                           padx=12, pady=10, state="disabled")
        self.log.pack(side="left", fill="both", expand=True)
        scroll = ttk.Scrollbar(log_frame, orient="vertical", command=self.log.yview)
        scroll.pack(side="right", fill="y")
        self.log.configure(yscrollcommand=scroll.set)
        self._log("提示：选择游戏后点“开始转换”，输出一个 .xpk 单文件。")
        self._log("生成后点“上传到 P4”：经原生 USB 私有通道写入 TF 卡，不挂载成 U 盘。")
        self._log("P4 横屏包默认：1280×452 最大框、RGB888、保留纵横比；16:9 素材不会被拉伸。")
        self._log("AT32F435 / 320×240 暂缓，不在本版本生成预设。")

    # ------------------------------------------------------------- game list

    def _refresh_games(self) -> None:
        try:
            self.games = load_library()
        except Exception as error:
            messagebox.showerror("游戏库读取失败", str(error), parent=self.root)
            return
        labels = [f"{g['title']}  [{g['id']}]" for g in self.games]
        self.games_by_label = dict(zip(labels, self.games))
        self.game_combo["values"] = labels
        if labels:
            current_label = self.game_var.get()
            if current_label not in self.games_by_label:
                self.game_var.set(labels[0])
            self._on_game_selected()

    def _on_game_selected(self, _event=None) -> None:
        game = self.games_by_label.get(self.game_var.get())
        if not game:
            return
        self._current_game = game
        story_path = PLAYER_DIR / "games" / game["id"] / "story.json"
        try:
            story = json.loads(story_path.read_text(encoding="utf-8"))
            langs = " / ".join(label for _code, label in story.get("languages", []))
        except Exception:
            langs = "?"
        self.game_info_var.set(
            f"游戏 id：{game['id']}    ·    {game['scenes']} 个阅读单元    ·    "
            f"{game['lines']:,} 句文本    ·    语言：{langs}\n"
            f"已解密数据目录：work/{game['extractedRoot']}    ·    剧本文本来自 windows_player/games/{game['id']}"
        )
        if self._auto_output:
            self.out_var.set(str(self.output_dir / f"{game['id']}_p4_rgb888_1280x452.xpk"))

    def _on_output_edited(self, _event=None) -> None:
        if self._current_game and self.out_var.get() != str(
            self.output_dir / f"{self._current_game['id']}_p4_rgb888_1280x452.xpk"
        ):
            self._auto_output = False

    def _choose_output(self) -> None:
        game_id = self._current_game["id"] if self._current_game else "game"
        path = filedialog.asksaveasfilename(
            parent=self.root, title="选择 XPK 输出文件", initialdir=str(self.output_dir),
            initialfile=f"{game_id}_p4_rgb888_1280x452.xpk", defaultextension=".xpk",
            filetypes=[("XPK1 单文件包", "*.xpk"), ("所有文件", "*.*")],
        )
        if path:
            self.out_var.set(path)
            self._auto_output = False

    def _open_output_dir(self) -> None:
        self.output_dir.mkdir(exist_ok=True)
        try:
            os.startfile(str(self.output_dir))
        except Exception as error:
            messagebox.showerror("无法打开目录", str(error), parent=self.root)

    # --------------------------------------------------------------- building

    def _set_running(self, running: bool) -> None:
        self._running = running
        state = "disabled" if running else "normal"
        self.start_btn.configure(state=state, cursor="arrow" if running else "hand2")
        self.game_combo.configure(state="disabled" if running else "readonly")
        self.refresh_btn.configure(state=state)
        self.browse_btn.configure(state=state)
        self.audio_check.configure(state=state)
        self.upload_btn.configure(state=state)

    def _start_convert(self) -> None:
        if self._running:
            return
        game = self._current_game
        if not game:
            messagebox.showwarning("没有游戏", "请先导入并选择游戏。", parent=self.root)
            return
        out_text = self.out_var.get().strip()
        if not out_text:
            messagebox.showwarning("没有输出文件", "请选择输出 .xpk 路径。", parent=self.root)
            return
        if not out_text.lower().endswith(".xpk"):
            out_text += ".xpk"
            self.out_var.set(out_text)
        out_path = Path(out_text)
        if out_path.exists():
            if not messagebox.askyesno("覆盖文件", f"输出文件已存在：\n{out_path}\n\n是否覆盖？", parent=self.root):
                return
        try:
            out_path.parent.mkdir(parents=True, exist_ok=True)
        except Exception as error:
            messagebox.showerror("输出路径错误", str(error), parent=self.root)
            return

        self._set_running(True)
        self.progress["value"] = 0
        self.status_var.set("准备中…")
        self._clear_log()
        self._log(f"开始：{game['title']} → {out_path}")
        self._log("目标：P4 横屏 1280×452，RGB888，保留纵横比，未加密单文件 .xpk")
        worker = threading.Thread(
            target=self._worker, args=(game["id"], out_path, bool(self.audio_var.get())), daemon=True
        )
        worker.start()

    def _worker(self, game_id: str, out_path: Path, include_audio: bool) -> None:
        try:
            result = build_pack(
                game_id, out_path, max_width=1280, max_height=452,
                pixel_format="rgb888", include_audio=include_audio,
                progress=lambda stage, current, total: self._queue.put(
                    ("progress", stage, current, total)
                ),
            )
        except Exception:
            self._queue.put(("error", traceback.format_exc()))
        else:
            self._queue.put(("done", result))

    def _start_upload(self) -> None:
        if self._running:
            return
        out_text = self.out_var.get().strip()
        if not out_text or not Path(out_text).is_file():
            messagebox.showwarning("没有可上传的文件", "请先生成或选择一个存在的 .xpk 文件。", parent=self.root)
            return
        path = Path(out_text)
        try:
            with path.open("rb") as stream:
                signature = stream.read(8)
        except OSError as error:
            messagebox.showerror("无法读取文件", str(error), parent=self.root)
            return
        if signature != b"XPK1\r\n\x1a\n":
            messagebox.showwarning("不是 XPK1 文件", "上传前请确认输出文件是 XPK1 单文件包。", parent=self.root)
            return

        self._set_running(True)
        self.progress["value"] = 0
        self.status_var.set("正在查找 P4 的 USB 私有串口…")
        self._clear_log()
        self._log(f"准备上传：{path}")
        self._log("通道：P4 原生 USB OTG（TinyUSB CDC），协议 XTF，只在内存中转发，不挂载 TF 卡为磁盘。")
        worker = threading.Thread(target=self._upload_worker, args=(path,), daemon=True)
        worker.start()

    def _upload_worker(self, path: Path) -> None:
        try:
            from p4link import TfLink, find_p4_port
            port = find_p4_port()
            if not port:
                raise RuntimeError(
                    "未找到 P4 的 USB 私有串口。确认已插原生 USB 口并给 P4 断电重启，"
                    "不要选择 COM6（那是诊断串口）。"
                )
            with TfLink(port) as link:
                info = link.hello()
                self._queue.put((
                    "upload_status",
                    f"P4 已连接：{port} · {info['card_name']} · {info['free_bytes'] / 1048576:.1f} MiB 可用",
                ))
                result = link.upload(
                    path, progress=lambda done, total: self._queue.put(
                        ("progress", "上传到 P4", done, total)
                    ),
                )
                result["port"] = port
                result["card_name"] = info["card_name"]
            self._queue.put(("upload_done", result))
        except Exception:
            self._queue.put(("error", traceback.format_exc()))

    def _poll_queue(self) -> None:
        try:
            while True:
                message = self._queue.get_nowait()
                kind = message[0]
                if kind == "progress":
                    _, stage, current, total = message
                    if total:
                        self.progress["maximum"] = total
                        self.progress["value"] = current
                        if stage.startswith("上传"):
                            self.status_var.set(
                                f"{stage}  {current / 1048576:.1f} / {total / 1048576:.1f} MiB"
                            )
                        else:
                            self.status_var.set(f"{stage}  {current}/{total}")
                    else:
                        self.status_var.set(stage)
                elif kind == "upload_status":
                    self.status_var.set(message[1])
                    self._log(message[1])
                elif kind == "done":
                    result = message[1]
                    self._set_running(False)
                    self.progress["maximum"] = 100
                    self.progress["value"] = 100
                    self.status_var.set("转换完成")
                    self.open_dir_btn.configure(state="normal")
                    self._log("")
                    self._log("转换完成：")
                    self._log(f"  文件       : {result['path']}")
                    self._log(f"  文件大小   : {result['size']:,} 字节  ({result['size'] / 1048576:.1f} MiB)")
                    self._log(f"  内容       : {result['images']} 张 RGB888 图片 + {result['audio']} 个音频资源")
                    self._log(f"  索引       : {result['chapters']} 章 / {result['scenes']} 幕 / {result['lines']:,} 句 / {result['languages']} 种语言")
                    self._log("可用 host_tool/xpk_reader.py --verify 做独立结构校验。")
                    messagebox.showinfo(
                        "转换完成",
                        f"已生成 XPK 单文件：\n{result['path']}\n\n"
                        f"{result['size'] / 1048576:.1f} MiB  ·  {result['images']} 张 RGB888 图片  ·  "
                        f"{result['lines']:,} 句文本",
                        parent=self.root,
                    )
                elif kind == "upload_done":
                    result = message[1]
                    self._set_running(False)
                    self.progress["maximum"] = 100
                    self.progress["value"] = 100
                    self.status_var.set("上传完成，TF 卡写入完成")
                    self.open_dir_btn.configure(state="normal")
                    self._log("")
                    self._log("上传完成：")
                    self._log(f"  USB 端口   : {result['port']}")
                    self._log(f"  卡         : {result['card_name']}")
                    self._log(f"  文件       : /sdcard/{result['name']}")
                    self._log(f"  大小       : {result['size']:,} 字节  ({result['size'] / 1048576:.1f} MiB)")
                    self._log("已校验远端文件大小与本地一致。")
                    messagebox.showinfo(
                        "上传完成",
                        f"已写入 /sdcard/{result['name']}\n\n"
                        f"端口 {result['port']}  ·  {result['size'] / 1048576:.1f} MiB",
                        parent=self.root,
                    )
                elif kind == "error":
                    self._set_running(False)
                    self.progress["value"] = 0
                    self.status_var.set("操作失败")
                    self._log("")
                    self._log("操作失败：")
                    self._log(message[1])
                    messagebox.showerror("操作失败", message[1].strip().splitlines()[-1], parent=self.root)
        except queue.Empty:
            pass
        finally:
            self.root.after(80, self._poll_queue)

    # -------------------------------------------------------------------- log

    def _log(self, message: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        self.log.configure(state="normal")
        self.log.insert("end", f"[{stamp}] {message}\n")
        self.log.see("end")
        self.log.configure(state="disabled")

    def _clear_log(self) -> None:
        self.log.configure(state="normal")
        self.log.delete("1.0", "end")
        self.log.configure(state="disabled")


def main() -> None:
    try:
        import tkinter as _tk  # noqa: F401
    except Exception as error:
        raise SystemExit(f"Tkinter not available: {error}")
    root = tk.Tk()
    XpkApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
