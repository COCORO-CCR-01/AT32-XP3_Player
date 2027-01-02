"""Private host driver for the ESP32-P4 TF-card link (XTF protocol).

This is a user-space host driver, not a Windows kernel driver.  The P4 exposes
only a TinyUSB CDC-ACM port; the TF card is never mounted as a drive.  A plain
terminal that opens the port will not get file access - the framed protocol in
this module is required.
"""
from __future__ import annotations

import argparse
import struct
import sys
import time
from pathlib import Path
from typing import Callable

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    sys.path.insert(0, str(Path(__file__).resolve().parent / "vendor"))
    import serial
    from serial.tools import list_ports


TFH_MAGIC = b"XT"
TFH_VERSION = 1
TFH_MAX_PAYLOAD = 32768

CMD_PING = 0x01
CMD_HELLO = 0x02
CMD_STAT = 0x03
CMD_LIST = 0x04
CMD_OPEN_READ = 0x10
CMD_READ = 0x11
CMD_CLOSE_READ = 0x12
CMD_OPEN_WRITE = 0x20
CMD_WRITE_DATA = 0x21
CMD_CLOSE_WRITE = 0x22
RSP_FAIL = 0x7F
FLAG_RESPONSE = 0x80

HEADER = struct.Struct("<2sBBHH")
HELLO = struct.Struct("<8sIIQQ16sIIII")
STAT = struct.Struct("<QII")
LIST_ENTRY = struct.Struct("<B3xIHH")


class TfLinkError(RuntimeError):
    pass


class TfLinkTimeout(TfLinkError):
    pass


def _port_description(port) -> str:
    vid = getattr(port, "vid", None)
    pid = getattr(port, "pid", None)
    return f"{port.device}  VID_PID={vid:04x}:{pid:04x}  {port.description}" if vid is not None else f"{port.device}  {port.description}"


class TfLink:
    def __init__(self, port: str, baud: int = 115200, timeout: float = 0.05):
        self.port = port
        self.serial = serial.Serial(port, baudrate=baud, timeout=timeout, write_timeout=60)
        self.seq = 0
        self._rx = bytearray()
        self._last_rx_time = time.monotonic()

    def close(self) -> None:
        try:
            self.serial.close()
        except Exception:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    # ------------------------------------------------------------- transport

    def _read_frame(self, timeout: float):
        deadline = time.monotonic() + timeout
        while True:
            start = self._rx.find(TFH_MAGIC)
            if start < 0:
                if len(self._rx) > 1:
                    del self._rx[:-1]
            else:
                if start:
                    del self._rx[:start]
                if len(self._rx) >= 8:
                    version, kind, seq, length = struct.unpack_from("<BBHH", self._rx, 2)
                    if version != TFH_VERSION or length > TFH_MAX_PAYLOAD:
                        del self._rx[0]
                        continue
                    needed = 8 + length
                    if len(self._rx) >= needed:
                        payload = bytes(self._rx[8:needed])
                        del self._rx[:needed]
                        return kind, seq, payload
            if time.monotonic() >= deadline:
                raise TfLinkTimeout(
                    f"timeout waiting for XTF frame on {self.port} "
                    f"(buffered {len(self._rx)} bytes)"
                )
            try:
                chunk = self.serial.read(4096)
            except serial.SerialException as exc:
                raise TfLinkError(f"serial read failed: {exc}") from exc
            if chunk:
                self._rx.extend(chunk)
            else:
                time.sleep(0.002)

    def request(self, command: int, payload: bytes = b"", timeout: float = 8.0) -> bytes:
        if len(payload) > TFH_MAX_PAYLOAD:
            raise ValueError("payload too large")
        self.seq = (self.seq + 1) & 0xFFFF
        header = HEADER.pack(TFH_MAGIC, TFH_VERSION, command, self.seq, len(payload))
        try:
            self.serial.write(header + payload)
        except serial.SerialException as exc:
            raise TfLinkError(f"serial write failed: {exc}") from exc
        deadline = time.monotonic() + timeout
        while True:
            kind, received_seq, response = self._read_frame(max(0.01, deadline - time.monotonic()))
            if received_seq != self.seq:
                # A late response from an earlier timed-out command: discard.
                continue
            if kind == RSP_FAIL:
                status = struct.unpack("<i", response[:4])[0] if len(response) >= 4 else -1
                raise TfLinkError(f"device returned error for command 0x{command:02x}: {status}")
            if kind != (command | FLAG_RESPONSE):
                raise TfLinkError(
                    f"unexpected response type 0x{kind:02x} for command 0x{command:02x}"
                )
            return response

    def ping(self, timeout: float = 1.5) -> int:
        response = self.request(CMD_PING, timeout=timeout)
        if len(response) < 4:
            raise TfLinkError("short PING response")
        return struct.unpack("<I", response[:4])[0]

    # ------------------------------------------------------------- commands

    def hello(self) -> dict:
        raw = self.request(CMD_HELLO)
        if len(raw) != HELLO.size:
            raise TfLinkError(f"HELLO size {len(raw)} != {HELLO.size}")
        (magic, protocol, mounted, total, free, card_name, max_freq, real_freq,
         bus_width, reserved) = HELLO.unpack(raw)
        if magic != b"P4TF0001":
            raise TfLinkError(f"bad HELLO magic {magic!r}")
        return {
            "magic": magic.decode("ascii"),
            "protocol": protocol,
            "mounted": bool(mounted),
            "total_bytes": total,
            "free_bytes": free,
            "card_name": card_name.split(b"\0", 1)[0].decode("ascii", "replace"),
            "max_freq_khz": max_freq,
            "real_freq_khz": real_freq,
            "bus_width": bus_width,
            "reserved": reserved,
        }

    def list(self, path: str | None = None) -> list[dict]:
        raw = self.request(CMD_LIST, path.encode("utf-8") if path else b"")
        if len(raw) < 4:
            raise TfLinkError("short LIST response")
        count = struct.unpack_from("<I", raw, 0)[0]
        offset = 4
        entries = []
        for _ in range(count):
            if offset + LIST_ENTRY.size > len(raw):
                raise TfLinkError("truncated LIST response")
            kind, size, name_len, reserved = LIST_ENTRY.unpack_from(raw, offset)
            offset += LIST_ENTRY.size
            name = raw[offset:offset + name_len].decode("utf-8", "replace")
            offset += name_len
            entries.append({"type": "dir" if kind == 1 else "file", "size": size, "name": name})
        return entries

    def stat(self, name: str) -> dict:
        raw = self.request(CMD_STAT, name.encode("utf-8"))
        if len(raw) != STAT.size:
            raise TfLinkError("bad STAT response")
        size, is_dir, reserved = STAT.unpack(raw)
        return {"size": size, "type": "dir" if is_dir else "file"}

    def open_read(self, name: str) -> int:
        raw = self.request(CMD_OPEN_READ, name.encode("utf-8"))
        if len(raw) < 8:
            raise TfLinkError("bad OPEN_READ response")
        return struct.unpack("<Q", raw[:8])[0]

    def read_at(self, offset: int, length: int) -> bytes:
        if not (0 < length <= TFH_MAX_PAYLOAD):
            raise ValueError("invalid READ length")
        raw = self.request(CMD_READ, struct.pack("<QI", offset, length))
        return raw

    def close_read(self) -> None:
        self.request(CMD_CLOSE_READ)

    def download(self, remote_name: str, local_path: Path | str,
                 progress: Callable[[int, int], None] | None = None,
                 chunk_size: int = TFH_MAX_PAYLOAD) -> int:
        size = self.open_read(remote_name)
        out = Path(local_path)
        out.parent.mkdir(parents=True, exist_ok=True)
        done = 0
        try:
            with out.open("wb") as stream:
                while done < size:
                    wanted = min(chunk_size, size - done)
                    data = self.read_at(done, wanted)
                    if not data:
                        break
                    stream.write(data)
                    done += len(data)
                    if progress:
                        progress(done, size)
        finally:
            self.close_read()
        if done != size:
            raise TfLinkError(f"download short: {done} != {size}")
        return done

    def upload(self, local_path: Path | str, remote_name: str | None = None,
               progress: Callable[[int, int], None] | None = None,
               chunk_size: int = 32256) -> dict:
        """Upload one file to /sdcard/<remote_name> over the private link."""
        local_path = Path(local_path)
        if remote_name is None:
            remote_name = local_path.name
        name_bytes = remote_name.encode("utf-8")
        if not name_bytes or len(name_bytes) > 255:
            raise ValueError("remote name must be 1..255 UTF-8 bytes")
        size = local_path.stat().st_size
        if size > 0xFFFFFFFFFFFFFFFF:
            raise ValueError("file too large")
        if chunk_size > TFH_MAX_PAYLOAD - 8 or chunk_size < 1:
            raise ValueError("chunk size out of range")
        self.request(CMD_OPEN_WRITE, struct.pack("<QI", size, len(name_bytes)) + name_bytes)
        done = 0
        try:
            with local_path.open("rb") as stream:
                while done < size:
                    data = stream.read(min(chunk_size, size - done))
                    if not data:
                        raise TfLinkError("local file ended early")
                    response = self.request(CMD_WRITE_DATA, struct.pack("<Q", done) + data,
                                            timeout=30.0)
                    if len(response) >= 8:
                        remote_progress = struct.unpack("<Q", response[:8])[0]
                        if remote_progress != done + len(data):
                            raise TfLinkError(
                                f"remote progress mismatch: {remote_progress} != {done + len(data)}"
                            )
                    done += len(data)
                    if progress:
                        progress(done, size)
            self.request(CMD_CLOSE_WRITE, timeout=30.0)
        except Exception:
            try:
                self.request(CMD_CLOSE_WRITE, timeout=2.0)
            except Exception:
                pass
            raise
        remote = self.stat(remote_name)
        if remote["size"] != size:
            raise TfLinkError(f"remote size {remote['size']} != local size {size}")
        return {"name": remote_name, "size": size}


def port_infos() -> list[dict]:
    result = []
    for p in list_ports.comports():
        result.append({
            "device": p.device,
            "description": p.description,
            "vid": getattr(p, "vid", None),
            "pid": getattr(p, "pid", None),
        })
    return result


def find_p4_port(verbose: bool = False) -> str | None:
    ports = list(list_ports.comports())
    candidates = []
    for port in ports:
        vid = getattr(port, "vid", None)
        pid = getattr(port, "pid", None)
        if verbose:
            print("port:", _port_description(port))
        if vid == 0x303A and pid != 0x1001:
            candidates.append(port)
    # The native CDC uses an Espressif VID; ignore the Serial/JTAG PID 0x1001.
    candidates.sort(key=lambda p: getattr(p, "device", ""))
    for port in candidates:
        try:
            with TfLink(port.device) as link:
                if link.ping(timeout=1.2) == TFH_VERSION:
                    return port.device
        except Exception as exc:
            if verbose:
                print(f"not XTF: {port.device}: {exc}")
    return None


def _print_hello(link: TfLink) -> None:
    info = link.hello()
    print(f"port      : {link.port}")
    print(f"protocol  : XTF v{info['protocol']} ({info['magic']})")
    print(f"mounted   : {info['mounted']}")
    print(f"card      : {info['card_name']}  {info['bus_width']}-bit  "
          f"{info['real_freq_khz']/1000:.2f} MHz")
    print(f"free/total: {info['free_bytes']/1048576:.1f} / {info['total_bytes']/1048576:.1f} MiB")


def open_link(port: str | None, verbose: bool = False) -> TfLink:
    if port is None:
        port = find_p4_port(verbose=verbose)
    if not port:
        raise SystemExit("P4 native USB CDC port not found; connect the USB OTG port and power-cycle the P4.")
    return TfLink(port)


def main() -> None:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    ap = argparse.ArgumentParser(description="Private XTF host driver for the P4 TF card.")
    ap.add_argument("--port", help="COM port; auto-detect Espressif native USB CDC if omitted")
    sub = ap.add_subparsers(dest="command", required=True)
    sub.add_parser("ports", help="list serial ports")
    sub.add_parser("hello", help="handshake and show card info")
    sub.add_parser("list", help="list /sdcard root")
    p_upload = sub.add_parser("upload", help="copy a local file to /sdcard")
    p_upload.add_argument("file")
    p_upload.add_argument("--name", default=None)
    p_read = sub.add_parser("download", help="copy a file from /sdcard")
    p_read.add_argument("name")
    p_read.add_argument("out")
    p_stat = sub.add_parser("stat", help="stat one /sdcard file")
    p_stat.add_argument("name")
    args = ap.parse_args()

    if args.command == "ports":
        for p in port_infos():
            print(p)
        return

    link = open_link(args.port)
    try:
        if args.command == "hello":
            _print_hello(link)
        elif args.command == "list":
            entries = link.list()
            for e in entries:
                print(f"{e['type']:4} {e['size']:14,d}  {e['name']}")
            if not entries:
                print("(empty)")
        elif args.command == "stat":
            print(link.stat(args.name))
        elif args.command == "upload":
            src = Path(args.file)
            if not src.is_file():
                raise SystemExit(f"not a file: {src}")
            started = time.monotonic()
            last = [0.0]
            def progress(done: int, total: int) -> None:
                now = time.monotonic()
                if now - last[0] > 0.5 or done == total:
                    last[0] = now
                    elapsed = max(0.001, now - started)
                    print(f"\r{done/1048576:.1f}/{total/1048576:.1f} MiB  "
                          f"{done/elapsed/1048576:.2f} MiB/s", end="", flush=True)
            result = link.upload(src, args.name, progress=progress)
            print()
            print(f"uploaded {result['name']} ({result['size']:,} bytes)")
        elif args.command == "download":
            last = [0.0]
            started = time.monotonic()
            def progress(done: int, total: int) -> None:
                now = time.monotonic()
                if now - last[0] > 0.5 or done == total:
                    last[0] = now
                    print(f"\r{done/1048576:.1f}/{total/1048576:.1f} MiB", end="", flush=True)
            size = link.download(args.name, args.out, progress=progress)
            print(f"\ndownloaded {size:,} bytes -> {args.out}")
    finally:
        link.close()


if __name__ == "__main__":
    main()
