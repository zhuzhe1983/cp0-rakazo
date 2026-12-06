#!/usr/bin/env python3
"""Standalone Kandao Focus (3283:1110) controller for CardputerZero / Rakazo.

Zero external Python dependencies (Python 3 standard library only).
Supports BOTH:
  - Direct Linux USB control via /sys/bus/usb/devices + USBDEVFS_CONTROL ioctl
    (with automatic UVCIOC_CTRL_QUERY fallback on /dev/video* and V4L2 snapshots)
  - LAN ESP32 Focus Bridge via WS-Discovery (239.255.255.250:3702) and HTTP REST API.
"""
from __future__ import annotations

import argparse
import base64
import contextlib
import ctypes
import fcntl
import getpass
import json
import math
import os
from pathlib import Path
import platform
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
from urllib import error, parse, request
import uuid
import xml.etree.ElementTree as ET

VID = 0x3283
PID = 0x1110
XU_UNIT = 2
GUID = bytes.fromhex("6ad1492cb83285443ea8643a152362f2")
DIRECTIONS = {"up": 0, "down": 1, "left": 2, "right": 3}

# Linux ioctl encoding helpers (generic asm-generic/ioctl.h used on arm64/x86_64)
_IOC_NONE = 0
_IOC_WRITE = 1
_IOC_READ = 2


def _ioc(direction: int, ioc_type: int, nr: int, size: int) -> int:
    return (direction << 30) | (size << 16) | (ioc_type << 8) | nr


def _io(ioc_type: int, nr: int) -> int:
    return _ioc(_IOC_NONE, ioc_type, nr, 0)


def _ior(ioc_type: int, nr: int, size: int) -> int:
    return _ioc(_IOC_READ, ioc_type, nr, size)


def _iow(ioc_type: int, nr: int, size: int) -> int:
    return _ioc(_IOC_WRITE, ioc_type, nr, size)


def _iowr(ioc_type: int, nr: int, size: int) -> int:
    return _ioc(_IOC_READ | _IOC_WRITE, ioc_type, nr, size)


class _UsbdevfsCtrlTransfer(ctypes.Structure):
    _fields_ = [
        ("bRequestType", ctypes.c_uint8),
        ("bRequest", ctypes.c_uint8),
        ("wValue", ctypes.c_uint16),
        ("wIndex", ctypes.c_uint16),
        ("wLength", ctypes.c_uint16),
        ("timeout", ctypes.c_uint32),
        ("data", ctypes.c_void_p),
    ]


class _UsbdevfsGetDriver(ctypes.Structure):
    _fields_ = [
        ("interface", ctypes.c_uint),
        ("driver", ctypes.c_char * 256),
    ]


class _UsbdevfsIoctl(ctypes.Structure):
    _fields_ = [
        ("ifno", ctypes.c_int),
        ("ioctl_code", ctypes.c_int),
        ("data", ctypes.c_void_p),
    ]


class _UvcXuControlQuery(ctypes.Structure):
    _fields_ = [
        ("unit", ctypes.c_uint8),
        ("selector", ctypes.c_uint8),
        ("query", ctypes.c_uint8),
        ("size", ctypes.c_uint16),
        ("data", ctypes.c_void_p),
    ]


USBDEVFS_CONTROL = _iowr(ord("U"), 0, ctypes.sizeof(_UsbdevfsCtrlTransfer))
USBDEVFS_GETDRIVER = _iow(ord("U"), 8, ctypes.sizeof(_UsbdevfsGetDriver))
USBDEVFS_CLAIMINTERFACE = _ior(ord("U"), 15, ctypes.sizeof(ctypes.c_uint))
USBDEVFS_RELEASEINTERFACE = _ior(ord("U"), 16, ctypes.sizeof(ctypes.c_uint))
USBDEVFS_IOCTL = _iowr(ord("U"), 18, ctypes.sizeof(_UsbdevfsIoctl))
USBDEVFS_DISCONNECT = _io(ord("U"), 22)
USBDEVFS_CONNECT = _io(ord("U"), 23)
UVCIOC_CTRL_QUERY = _iowr(ord("u"), 0x21, ctypes.sizeof(_UvcXuControlQuery))


def frame(command: int, payload: bytes = b"", *, write: bool = True) -> bytes:
    if not 0 <= command <= 255 or len(payload) > 54:
        raise ValueError("XU command or payload out of range")
    return struct.pack("<IBB", len(payload), int(write), command) + payload


def start_packet(direction: str, speed: int, duration_ms: int) -> bytes:
    if direction not in DIRECTIONS or not 1 <= speed <= 20 or not 1 <= duration_ms <= 1000:
        raise ValueError("direction up/down/left/right; speed 1..20; duration 1..1000 ms")
    return frame(1, struct.pack("<III", DIRECTIONS[direction], speed, duration_ms))


def stop_packet(direction: str) -> bytes:
    return frame(2, struct.pack("<I", DIRECTIONS[direction]))


def parse_config(raw: bytes) -> dict:
    if len(raw) < 9 or raw[0] != 9 or raw[1] not in (2, 7):
        raise ValueError("invalid USB configuration header")
    total = int.from_bytes(raw[2:4], "little")
    if len(raw) != total:
        raise ValueError("truncated or overlong USB configuration")
    result: dict = {"interfaces": [], "extension_units": []}
    interface = None
    offset = 0
    while offset < total:
        n = raw[offset]
        if n < 2 or offset + n > total:
            raise ValueError(f"invalid descriptor length at {offset}")
        d = raw[offset : offset + n]
        if d[1] == 4:
            if n < 9:
                raise ValueError("short interface descriptor")
            interface = {"number": d[2], "alternate": d[3], "class": d[5], "subclass": d[6]}
            result["interfaces"].append(interface)
        elif d[1] == 0x24 and interface is not None and (interface["class"], interface["subclass"]) == (14, 1) and interface["alternate"] == 0:
            if n < 3:
                raise ValueError("short VC descriptor")
            if d[2] == 6:
                if n < 23:
                    raise ValueError("short XU descriptor")
                pins = d[21]
                if n < 24 + pins:
                    raise ValueError("truncated XU pins")
                control_size = d[22 + pins]
                if n != 24 + pins + control_size:
                    raise ValueError("invalid XU control bitmap")
                result["extension_units"].append(
                    {
                        "interface": interface["number"],
                        "id": d[3],
                        "guid_hex": d[4:20].hex(),
                        "num_controls": d[20],
                        "controls_hex": d[23 + pins : 23 + pins + control_size].hex(),
                    }
                )
        offset += n
    return result


def require_kandao_topology(config: dict) -> int:
    matches = [x for x in config["extension_units"] if x["id"] == XU_UNIT and x["guid_hex"] == GUID.hex()]
    if len(matches) != 1:
        raise RuntimeError("expected Kandao XU ID 2 and known GUID; inspect firmware before controlling")
    xu = matches[0]
    if not int.from_bytes(bytes.fromhex(xu["controls_hex"]), "little") & (1 << 2):
        raise RuntimeError("PTZ selector 3 not advertised")
    return int(xu["interface"])


def parse_sysfs_descriptors(raw: bytes) -> tuple[bytes, int]:
    if len(raw) < 18 or raw[0] != 18 or raw[1] != 1:
        raise ValueError("invalid sysfs USB device descriptor")
    vid = int.from_bytes(raw[8:10], "little")
    pid = int.from_bytes(raw[10:12], "little")
    if (vid, pid) != (VID, PID):
        raise ValueError(f"unexpected VID:PID {vid:04x}:{pid:04x}")
    pos = raw[0]
    last_err: Exception | None = None
    while pos + 9 <= len(raw):
        if raw[pos] == 9 and raw[pos + 1] in (2, 7):
            total = int.from_bytes(raw[pos + 2 : pos + 4], "little")
            if total >= 9 and pos + total <= len(raw):
                cfg = raw[pos : pos + total]
                try:
                    iface = require_kandao_topology(parse_config(cfg))
                    return cfg, iface
                except Exception as exc:
                    last_err = exc
                pos += total
                continue
        break
    raise RuntimeError(str(last_err or "no valid Kandao Focus configuration descriptor found"))


def probe_linux_usb() -> dict:
    usb_root = Path("/sys/bus/usb/devices")
    if platform.system() != "Linux" or not usb_root.is_dir():
        return {"present": False, "error": "Linux USB sysfs unavailable"}
    matches = []
    for entry in sorted(usb_root.iterdir()):
        vid_f = entry / "idVendor"
        pid_f = entry / "idProduct"
        if not vid_f.is_file() or not pid_f.is_file():
            continue
        if vid_f.read_text().strip().lower() != f"{VID:04x}" or pid_f.read_text().strip().lower() != f"{PID:04x}":
            continue
        bus = int((entry / "busnum").read_text().strip())
        dev = int((entry / "devnum").read_text().strip())
        usbfs = f"/dev/bus/usb/{bus:03d}/{dev:03d}"
        raw = (entry / "descriptors").read_bytes()
        cfg, vc_iface = parse_sysfs_descriptors(raw)
        canon = str(entry.resolve())
        video_dev = ""
        v4l = Path("/sys/class/video4linux")
        if v4l.is_dir():
            for vn in sorted(v4l.iterdir()):
                if not vn.name.startswith("video"):
                    continue
                try:
                    if str((vn / "device").resolve()).startswith(canon):
                        idx_file = vn / "index"
                        if not idx_file.is_file() or idx_file.read_text().strip() == "0":
                            video_dev = f"/dev/{vn.name}"
                            break
                        if not video_dev:
                            video_dev = f"/dev/{vn.name}"
                except OSError:
                    continue
        matches.append(
            {
                "present": True,
                "bus": bus,
                "devnum": dev,
                "usbfs_path": usbfs,
                "video_device": video_dev,
                "vc_interface": vc_iface,
                "raw_config": cfg,
            }
        )
    if not matches:
        return {"present": False, "error": "No Kandao Focus (3283:1110) USB camera detected"}
    if len(matches) > 1:
        return {"present": False, "error": f"Multiple 3283:1110 devices detected ({len(matches)})"}
    return matches[0]


@contextlib.contextmanager
def task_lock():
    cache = Path.home() / ".cache/kandao-focus"
    cache.mkdir(parents=True, exist_ok=True, mode=0o700)
    with (cache / "control.lock").open("a") as fh:
        for _ in range(20):
            try:
                fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                time.sleep(0.05)
        else:
            raise RuntimeError("another Kandao Focus command is active")
        yield


class LinuxUsbTransport:
    """Zero-dependency Linux usbfs transport with UVCIOC_CTRL_QUERY fallback."""

    def __init__(self):
        info = probe_linux_usb()
        if not info.get("present"):
            raise RuntimeError(info.get("error", "USB camera not found"))
        self.info = info
        self.interface = int(info["vc_interface"])
        self.raw_config = info["raw_config"]
        self.video_device = info.get("video_device", "")
        self.fd = -1
        self.vfd = -1
        self.claimed = False
        self.detached = False
        self.use_uvc_ioctl = False

        usbfs_err = ""
        try:
            self.fd = os.open(info["usbfs_path"], os.O_RDWR)
            gd = _UsbdevfsGetDriver()
            gd.interface = self.interface
            try:
                fcntl.ioctl(self.fd, USBDEVFS_GETDRIVER, gd)
                if gd.driver:
                    cmd = _UsbdevfsIoctl(ifno=self.interface, ioctl_code=USBDEVFS_DISCONNECT, data=None)
                    fcntl.ioctl(self.fd, USBDEVFS_IOCTL, cmd)
                    self.detached = True
            except OSError:
                pass
            iface_c = ctypes.c_uint(self.interface)
            fcntl.ioctl(self.fd, USBDEVFS_CLAIMINTERFACE, iface_c)
            self.claimed = True
        except OSError as exc:
            usbfs_err = str(exc)
            self.close()
            if self.video_device:
                try:
                    self.vfd = os.open(self.video_device, os.O_RDWR | os.O_NONBLOCK)
                    self.use_uvc_ioctl = True
                except OSError as vexc:
                    raise RuntimeError(f"usbfs: {usbfs_err}; v4l2: {vexc}") from vexc
            else:
                raise RuntimeError(f"Cannot access {info['usbfs_path']}: {usbfs_err}") from exc

    def transfer(self, unit: int, selector: int, req: int, data: bytes | int) -> bytes:
        is_read = isinstance(data, int)
        length = data if is_read else len(data)
        if self.use_uvc_ioctl:
            ctrl_len = 60
            lbuf = (ctypes.c_uint8 * 2)()
            lq = _UvcXuControlQuery(unit=unit, selector=selector, query=0x85, size=2, data=ctypes.addressof(lbuf))
            try:
                fcntl.ioctl(self.vfd, UVCIOC_CTRL_QUERY, lq)
                reported = lbuf[0] | (lbuf[1] << 8)
                if 6 <= reported <= 256:
                    ctrl_len = reported
            except OSError:
                pass
            buf = (ctypes.c_uint8 * ctrl_len)()
            if not is_read:
                if length > ctrl_len:
                    raise RuntimeError("XU payload exceeds control length")
                ctypes.memmove(buf, data, length)
            q = _UvcXuControlQuery(unit=unit, selector=selector, query=req, size=ctrl_len, data=ctypes.addressof(buf))
            fcntl.ioctl(self.vfd, UVCIOC_CTRL_QUERY, q)
            return bytes(buf[:length]) if is_read else bytes(data)

        buf = (ctypes.c_uint8 * length)()
        if not is_read and length > 0:
            ctypes.memmove(buf, data, length)
        ct = _UsbdevfsCtrlTransfer(
            bRequestType=0xA1 if is_read else 0x21,
            bRequest=req,
            wValue=selector << 8,
            wIndex=(unit << 8) | self.interface,
            wLength=length,
            timeout=1000,
            data=ctypes.addressof(buf),
        )
        ret = fcntl.ioctl(self.fd, USBDEVFS_CONTROL, ct)
        if ret != length:
            raise RuntimeError(f"short USB transfer: expected {length}, got {ret}")
        return bytes(buf) if is_read else bytes(data)

    def close(self) -> None:
        if self.vfd >= 0:
            try:
                os.close(self.vfd)
            finally:
                self.vfd = -1
        if self.fd >= 0:
            try:
                if self.claimed:
                    try:
                        fcntl.ioctl(self.fd, USBDEVFS_RELEASEINTERFACE, ctypes.c_uint(self.interface))
                    except OSError:
                        pass
                    self.claimed = False
                if self.detached:
                    try:
                        cmd = _UsbdevfsIoctl(ifno=self.interface, ioctl_code=USBDEVFS_CONNECT, data=None)
                        fcntl.ioctl(self.fd, USBDEVFS_IOCTL, cmd)
                    except OSError:
                        pass
                    self.detached = False
            finally:
                os.close(self.fd)
                self.fd = -1


class UsbFocus:
    def __init__(self, transport: LinuxUsbTransport):
        self.t = transport

    def read(self, selector: int, command: int, capacity: int) -> bytes:
        self.t.transfer(XU_UNIT, selector, 1, frame(command, write=False))
        resp = self.t.transfer(XU_UNIT, selector, 0x81, capacity + 4)
        if len(resp) < 4:
            raise RuntimeError("short XU response header")
        actual = struct.unpack_from("<I", resp)[0]
        if actual > capacity or actual > len(resp) - 4:
            raise RuntimeError(f"invalid XU response size: {actual}, capacity {capacity}")
        return resp[4 : 4 + actual]

    def tracking(self, enabled: bool) -> None:
        self.t.transfer(XU_UNIT, 1, 1, frame(1, bytes([int(enabled)])))

    def stop(self, direction: str | None = None) -> None:
        errs = []
        for d in ([direction] if direction else list(DIRECTIONS)):
            try:
                self.t.transfer(XU_UNIT, 3, 1, stop_packet(d))
            except Exception as exc:
                errs.append(f"{d}: {exc}")
        if errs:
            raise RuntimeError("stop failed: " + "; ".join(errs))

    def move(self, direction: str, speed: int, duration_ms: int, pause_tracking: bool = False) -> dict:
        pkt = start_packet(direction, speed, duration_ms)
        ai = self.read(1, 5, 5)
        if len(ai) != 5:
            raise RuntimeError("unexpected AI tracking state length")
        if ai[0] and not pause_tracking:
            raise RuntimeError("AI tracking is on; use --pause-tracking for temporary disable/restore")
        disabled = False
        try:
            if ai[0]:
                disabled = True
                self.tracking(False)
            try:
                self.t.transfer(XU_UNIT, 3, 1, pkt)
                time.sleep(duration_ms / 1000.0)
            finally:
                self.stop(direction)
        finally:
            if disabled:
                self.tracking(True)
        return {
            "ok": True,
            "transport": "usb",
            "direction": direction,
            "speed_raw": speed,
            "host_duration_ms": duration_ms,
            "stop_sent": True,
            "position_feedback": False,
        }

    def status(self) -> dict:
        fields: dict = {}
        specs = [
            ("firmware", 6, 1, 8),
            ("tracking", 1, 5, 5),
            ("gestures", 2, 5, 4),
            ("image", 4, 4, 12),
            ("more", 5, 10, 9),
            ("desk_view", 6, 6, 2),
            ("stream", 7, 1, 21),
        ]
        for name, sel, cmd, cap in specs:
            try:
                data = self.read(sel, cmd, cap)
                val: dict = {"hex": data.hex()}
                if name == "firmware":
                    val["text"] = data.rstrip(b"\0").decode("ascii", errors="replace")
                if name == "tracking" and len(data) == 5:
                    val.update(zip(["enabled", "composition_a", "composition_b", "mode", "speed"], data))
                fields[name] = val
            except Exception as exc:
                fields[name] = {"error": str(exc)}
        return {"ok": True, "transport": "usb", "position_feedback": False, "fields": fields}


class NoRedirect(request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


class NetBridge:
    def __init__(self, host: str, password: str | None = None, timeout: float = 3.0):
        u = parse.urlsplit(host if "://" in host else "http://" + host)
        if u.scheme != "http" or not u.hostname or u.username or u.password or u.path not in ("", "/") or u.query or u.fragment:
            raise ValueError("Use a local HTTP hostname/IP, optionally with port")
        self.base = "http://" + u.netloc
        self.auth = "Basic " + base64.b64encode(f"admin:{password}".encode()).decode() if password else None
        self.timeout = timeout
        self.opener = request.build_opener(request.ProxyHandler({}), NoRedirect)

    def call(self, path: str, data: dict | None = None, method: str | None = None, extra_headers: dict | None = None, timeout: float | None = None):
        headers = {}
        if self.auth:
            headers["Authorization"] = self.auth
        if extra_headers:
            headers.update(extra_headers)
        body = None
        if data is not None:
            headers["Content-Type"] = "application/json"
            body = json.dumps(data).encode("utf-8")
        elif method == "POST":
            body = b""
        req = request.Request(self.base + path, headers=headers, data=body, method=method)
        with self.opener.open(req, timeout=timeout or self.timeout) as resp:
            raw = resp.read(4 * 1024 * 1024 + 1)
            if len(raw) > 4 * 1024 * 1024:
                raise ValueError("Response exceeds 4 MiB limit")
            return json.loads(raw) if resp.headers.get_content_type() == "application/json" else raw

    def stop(self) -> dict:
        return self.call("/api/stop", method="POST")

    def move(self, direction: str, speed: int, duration_ms: int, pause_tracking: bool = False) -> dict:
        if direction not in DIRECTIONS or not 1 <= speed <= 20 or not 1 <= duration_ms <= 1000:
            raise ValueError("direction up/down/left/right; speed 1..20; duration 1..1000 ms")
        vel = speed / 20.0
        pan, tilt = {"left": (-vel, 0.0), "right": (vel, 0.0), "up": (0.0, vel), "down": (0.0, -vel)}[direction]
        paused = False
        if pause_tracking:
            st = self.call("/api/status")
            if isinstance(st, dict) and st.get("camera", {}).get("tracking") is True:
                self.call("/api/tracking", {"enabled": False}, method="POST")
                paused = True
                time.sleep(0.1)
        try:
            try:
                self.call("/api/ptz", {"pan": pan, "tilt": tilt, "duration_ms": duration_ms}, method="POST")
                time.sleep(duration_ms / 1000.0)
            finally:
                self.stop()
        finally:
            if paused:
                self.call("/api/tracking", {"enabled": True}, method="POST")
        return {"ok": True, "transport": "net", "host": self.base, "direction": direction, "speed_raw": speed, "host_duration_ms": duration_ms, "stop_sent": True}


def discover_bridges(timeout: float = 1.8) -> list[dict]:
    msg_id = "urn:uuid:" + str(uuid.uuid4())
    xml = (
        '<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
        'xmlns:a="http://schemas.xmlsoap.org/ws/2004/08/addressing" '
        'xmlns:d="http://schemas.xmlsoap.org/ws/2005/04/discovery" '
        'xmlns:dn="http://www.onvif.org/ver10/network/wsdl">'
        f"<s:Header><a:MessageID>{msg_id}</a:MessageID>"
        "<a:To>urn:schemas-xmlsoap-org:ws:2005:04/discovery</a:To>"
        "<a:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</a:Action></s:Header>"
        "<s:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></s:Body></s:Envelope>"
    )
    results: dict[str, dict] = {}
    deadline = time.monotonic() + timeout
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
        sock.sendto(xml.encode("utf-8"), ("239.255.255.250", 3702))
        while time.monotonic() < deadline:
            sock.settimeout(max(0.05, deadline - time.monotonic()))
            try:
                data, peer = sock.recvfrom(16384)
            except socket.timeout:
                break
            try:
                root = ET.fromstring(data)
            except ET.ParseError:
                continue
            if root.findtext(".//{http://schemas.xmlsoap.org/ws/2004/08/addressing}RelatesTo") != msg_id:
                continue
            for match in root.findall(".//{http://schemas.xmlsoap.org/ws/2005/04/discovery}ProbeMatch"):
                types = match.findtext("{http://schemas.xmlsoap.org/ws/2005/04/discovery}Types", "")
                is_nvt = "NetworkVideoTransmitter" in types
                for addr in match.findtext("{http://schemas.xmlsoap.org/ws/2005/04/discovery}XAddrs", "").split():
                    if not is_nvt and "/onvif/" not in addr:
                        continue
                    u = parse.urlsplit(addr)
                    results[addr] = {"host": u.netloc or peer[0], "address": addr, "source": peer[0]}
    return list(results.values())


def capture_v4l2_snapshot(video_dev: str, out_path: Path) -> dict:
    if not video_dev:
        raise RuntimeError("No V4L2 video device found for Kandao Focus")
    if not shutil.which("ffmpeg"):
        raise RuntimeError("ffmpeg is required for Python V4L2 snapshot (or use native rakazo-kandao-focus binary)")
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-f", "v4l2", "-input_format", "mjpeg", "-video_size", "1280x720",
        "-i", video_dev, "-frames:v", "1", "-q:v", "2", "-y", str(out_path),
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    if proc.returncode != 0 or not out_path.is_file():
        raise RuntimeError(proc.stderr.strip() or "ffmpeg V4L2 snapshot failed")
    return {"ok": True, "transport": "usb", "saved": str(out_path), "bytes": out_path.stat().st_size}


def resolve_target(mode: str, host: str | None, timeout: float) -> tuple[str, str | None]:
    host = host or os.environ.get("FOCUS_BRIDGE_HOST")
    if mode == "usb":
        return "usb", None
    if mode == "net":
        if host:
            return "net", host
        found = discover_bridges(timeout)
        if found:
            return "net", found[0]["host"]
        raise RuntimeError("--host required (no ESP32 Focus Bridge discovered on LAN)")
    # auto: prefer USB direct if present, else explicit host, else WS-Discovery
    usb_info = probe_linux_usb()
    if usb_info.get("present"):
        return "usb", None
    if host:
        return "net", host
    found = discover_bridges(min(timeout, 1.8))
    if found:
        return "net", found[0]["host"]
    raise RuntimeError("No Kandao Focus USB camera (3283:1110) or LAN Focus Bridge found")


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--mode", choices=["auto", "usb", "net"], default="auto")
    p.add_argument("--host", help="ESP32 Focus Bridge IP or host:port")
    p.add_argument("--timeout", type=float, default=3.0)
    sub = p.add_subparsers(dest="command", required=True)
    for name in ("detect", "discover", "status", "options", "scan", "ota-status"):
        sub.add_parser(name)
    m = sub.add_parser("move")
    m.add_argument("direction", choices=list(DIRECTIONS))
    m.add_argument("--speed", type=int, default=5)
    m.add_argument("--duration-ms", type=int, default=150)
    m.add_argument("--pause-tracking", action="store_true")
    m.add_argument("--execute", action="store_true")

    s = sub.add_parser("stop")
    s.add_argument("direction", nargs="?", choices=list(DIRECTIONS))

    t = sub.add_parser("tracking")
    t.add_argument("state", choices=["on", "off"])
    t.add_argument("--execute", action="store_true")

    sn = sub.add_parser("snapshot")
    sn.add_argument("--output", "-o", type=Path, required=True)

    v = sub.add_parser("video")
    v.add_argument("mode_id", type=int)
    v.add_argument("--execute", action="store_true")

    c = sub.add_parser("control")
    c.add_argument("id")
    c.add_argument("value", type=int)
    c.add_argument("--execute", action="store_true")

    r = sub.add_parser("recover-usb")
    r.add_argument("--execute", action="store_true")

    rb = sub.add_parser("reboot")
    rb.add_argument("--execute", action="store_true")

    w = sub.add_parser("wifi")
    w.add_argument("--ssid", required=True)
    w.add_argument("--open-network", action="store_true")
    w.add_argument("--execute", action="store_true")

    a = p.parse_args(argv)

    if a.command == "discover":
        print(json.dumps(discover_bridges(a.timeout), ensure_ascii=False, indent=2))
        return 0
    if a.command == "detect":
        usb = probe_linux_usb()
        usb_out = {k: v for k, v in usb.items() if k != "raw_config"}
        out = {"usb": usb_out, "bridges": discover_bridges(min(a.timeout, 1.5))}
        print(json.dumps(out, ensure_ascii=False, indent=2))
        return 0

    if a.command in ("move", "tracking", "video", "control", "recover-usb", "reboot", "wifi") and not a.execute:
        plan: dict = {"dry_run": True, "command": a.command, "mode": a.mode, "host": a.host}
        if a.command == "move":
            plan["direction"] = a.direction
            plan["speed"] = a.speed
            plan["duration_ms"] = a.duration_ms
            plan["start_packet_hex"] = start_packet(a.direction, a.speed, a.duration_ms).hex()
            plan["stop_packet_hex"] = stop_packet(a.direction).hex()
        print(json.dumps(plan, ensure_ascii=False, indent=2))
        return 0

    def interrupted(signum, _):
        raise InterruptedError(f"signal {signum}")

    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, interrupted)

    transport_kind, host = resolve_target(a.mode, a.host, a.timeout)

    if transport_kind == "usb":
        if a.command == "snapshot":
            info = probe_linux_usb()
            res = capture_v4l2_snapshot(info.get("video_device", ""), a.output)
            print(json.dumps(res, ensure_ascii=False, indent=2))
            return 0
        with task_lock():
            tr = LinuxUsbTransport()
            try:
                cam = UsbFocus(tr)
                if a.command == "status":
                    res = cam.status()
                elif a.command == "move":
                    res = cam.move(a.direction, a.speed, a.duration_ms, a.pause_tracking)
                elif a.command == "stop":
                    cam.stop(a.direction)
                    res = {"ok": True, "transport": "usb", "stop_sent": True, "direction": a.direction or "all"}
                elif a.command == "tracking":
                    en = a.state == "on"
                    cam.tracking(en)
                    rb_state = cam.read(1, 5, 5)
                    if not rb_state or bool(rb_state[0]) != en:
                        raise RuntimeError("tracking readback did not match requested state")
                    res = {"ok": True, "transport": "usb", "tracking": en, "readback_hex": rb_state.hex()}
                else:
                    raise RuntimeError(f"Command '{a.command}' requires LAN ESP32 Focus Bridge (--mode net --host <IP>)")
            finally:
                tr.close()
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    bridge = NetBridge(host, os.environ.get("FOCUS_PASSWORD"), a.timeout)
    if a.command == "status":
        res = bridge.call("/api/status")
    elif a.command == "options":
        res = bridge.call("/api/camera/options")
    elif a.command == "scan":
        res = bridge.call("/api/wifi/scan")
    elif a.command == "ota-status":
        res = bridge.call("/api/ota")
    elif a.command == "stop":
        res = bridge.stop()
    elif a.command == "move":
        res = bridge.move(a.direction, a.speed, a.duration_ms, a.pause_tracking)
    elif a.command == "tracking":
        res = bridge.call("/api/tracking", {"enabled": a.state == "on"}, method="POST")
    elif a.command == "video":
        opts = bridge.call("/api/camera/options")
        res = bridge.call("/api/camera/video", {"epoch": opts["epoch"], "mode": a.mode_id}, method="POST")
    elif a.command == "control":
        opts = bridge.call("/api/camera/options")
        res = bridge.call("/api/camera/control", {"epoch": opts["epoch"], "id": a.id, "value": a.value}, method="POST")
    elif a.command == "recover-usb":
        res = bridge.call("/api/camera/recover", method="POST", extra_headers={"X-Focus-USB": "1"}, timeout=max(a.timeout, 16.0))
    elif a.command == "reboot":
        res = bridge.call("/api/reboot", method="POST", extra_headers={"X-Focus-OTA": "1"})
    elif a.command == "snapshot":
        jpg = bridge.call("/snapshot.jpg")
        if not isinstance(jpg, bytes) or not jpg.startswith(b"\xff\xd8") or not jpg.endswith(b"\xff\xd9"):
            raise ValueError("Incomplete JPEG snapshot")
        a.output.parent.mkdir(parents=True, exist_ok=True)
        a.output.write_bytes(jpg)
        res = {"ok": True, "transport": "net", "saved": str(a.output), "bytes": len(jpg)}
    elif a.command == "wifi":
        pw = "" if a.open_network else os.environ.get("FOCUS_WIFI_PASSWORD")
        if pw is None:
            if not sys.stdin.isatty():
                raise ValueError("Set FOCUS_WIFI_PASSWORD or pass --open-network")
            pw = getpass.getpass("Router password: ")
        res = bridge.call("/api/wifi", {"ssid": a.ssid, "password": pw}, method="POST")
    else:
        raise ValueError(f"Unknown command: {a.command}")
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (Exception, KeyboardInterrupt) as exc:
        print(json.dumps({"ok": False, "error": str(exc) or type(exc).__name__}, ensure_ascii=False), file=sys.stderr)
        sys.exit(1)
