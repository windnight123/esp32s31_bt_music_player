#!/usr/bin/env python3
"""ESP32-S31 USB serial bridge and local web control service.

The firmware speaks newline-delimited JSON over its dedicated USB Serial/JTAG
port (COM8 by default). This service owns that port, matches request ids,
maintains a cached status/library snapshot, and serves a local browser UI.
"""
from __future__ import annotations

import argparse
import copy
import json
import re
import sys
import threading
import time
import webbrowser
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import urlparse

try:
    import serial  # type: ignore
except ImportError:  # pragma: no cover - reported at runtime
    serial = None

DEFAULT_PORT = "COM8"
DEFAULT_HTTP_PORT = 8098
LOG_EVENTS = {
    "ready", "bt_state", "bt_error", "bt_auth", "bt_pairing", "bt_scan_done",
    "playback_state", "playback_error", "track_end", "sd_state",
}
ADDRESS_RE = re.compile(r"^[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}$")


class BridgeError(Exception):
    def __init__(self, code: str, message: str = ""):
        super().__init__(message or code)
        self.code = code
        self.message = message or code


class ServiceError(Exception):
    def __init__(self, code: str, message: str = "", status: int = 400):
        super().__init__(message or code)
        self.code = code
        self.message = message or code
        self.status = status


class SerialBridge:
    """Owns one serial port and multiplexes requests/responses by numeric id."""

    def __init__(self, port: str, baud: int = 115200, on_event=None, on_log=None):
        self.port = port
        self.baud = baud
        self.on_event = on_event
        self.on_log = on_log
        self._ser = None
        self._io_lock = threading.RLock()
        self._pending_lock = threading.Lock()
        self._pending: dict[int, dict[str, Any]] = {}
        self._request_lock = threading.Lock()
        self._next_id = 1
        self._stop = threading.Event()
        self._reader: threading.Thread | None = None
        self._connected = False
        self.last_error = ""
        self.last_open_at = 0.0

    @property
    def connected(self) -> bool:
        with self._io_lock:
            return self._connected and self._ser is not None

    def start(self) -> None:
        if self._reader is not None and self._reader.is_alive():
            return
        self._stop.clear()
        self._reader = threading.Thread(target=self._reader_loop, name="serial-reader", daemon=True)
        self._reader.start()

    def stop(self) -> None:
        self._stop.set()
        self._drop_connection("stopped")
        if self._reader is not None:
            self._reader.join(timeout=2.0)

    def _log(self, message: str) -> None:
        if self.on_log is not None:
            try:
                self.on_log(message)
            except Exception:
                pass

    def _drop_connection(self, reason: str) -> None:
        with self._io_lock:
            ser, self._ser = self._ser, None
            was_connected = self._connected
            self._connected = False
            if reason and reason != "stopped":
                self.last_error = reason
            if ser is not None:
                try:
                    ser.close()
                except Exception:
                    pass
        with self._pending_lock:
            pending = list(self._pending.values())
            self._pending.clear()
        for pen in pending:
            pen["error"] = BridgeError("serial_disconnected", reason or "Serial port disconnected")
            pen["event"].set()
        if was_connected:
            self._log(f"serial disconnected: {reason}")

    def _open(self) -> bool:
        if serial is None:
            self.last_error = "pyserial not installed"
            return False
        try:
            ser = serial.Serial()
            ser.port = self.port
            ser.baudrate = self.baud
            ser.timeout = 0.05
            ser.write_timeout = 1.0
            ser.xonxoff = False
            ser.rtscts = False
            ser.dsrdtr = False
            # Set these BEFORE open(): pyserial defaults both high, and on the
            # ESP32-S31 USB Serial/JTAG toggling them causes CHIP_USB_UART_RESET.
            ser.dtr = False
            ser.rts = False
            ser.open()
            with self._io_lock:
                self._ser = ser
                self._connected = True
                self.last_error = ""
                self.last_open_at = time.time()
            self._log(f"serial connected: {self.port}")
            return True
        except Exception as exc:
            self.last_error = str(exc)
            return False

    def _reader_loop(self) -> None:
        buf = bytearray()
        while not self._stop.is_set():
            if not self.connected:
                buf.clear()
                if not self._open():
                    self._stop.wait(1.0)
                    continue
            with self._io_lock:
                ser = self._ser
            if ser is None:
                self._stop.wait(0.2)
                continue
            try:
                data = ser.read(4096)
            except Exception as exc:
                self._drop_connection(str(exc))
                self._stop.wait(0.3)
                continue
            if not data:
                continue
            buf.extend(data)
            while True:
                pos = buf.find(b"\n")
                if pos < 0:
                    if len(buf) > 4 * 1024 * 1024:
                        buf.clear()
                        self._log("dropped oversized serial line")
                    break
                raw = bytes(buf[:pos])
                del buf[:pos + 1]
                raw = raw.rstrip(b"\r")
                if not raw:
                    continue
                try:
                    text = raw.decode("utf-8")
                except UnicodeDecodeError:
                    self._log("ignored non-UTF8 serial line")
                    continue
                self._handle_line(text)

    def _handle_line(self, text: str) -> None:
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            self._log(f"ignored non-JSON line: {text[:120]}")
            return
        if not isinstance(obj, dict):
            return
        if "event" in obj:
            if self.on_event is not None:
                try:
                    self.on_event(str(obj["event"]), obj.get("data") or {})
                except Exception as exc:
                    self._log(f"event handler error: {exc}")
            return
        rid = obj.get("id")
        if isinstance(rid, int) and "ok" in obj:
            with self._pending_lock:
                pen = self._pending.pop(rid, None)
            if pen is not None:
                pen["response"] = obj
                pen["event"].set()
            return
        if obj.get("ok") is False:
            self._log(f"device protocol error: {obj.get('error')} {obj.get('message', '')}")

    def request(self, cmd: str, args: dict[str, Any] | None = None, timeout: float = 3.0) -> dict[str, Any]:
        with self._request_lock:
            if not self.connected:
                raise BridgeError("serial_disconnected", self.last_error or f"{self.port} not connected")
            with self._pending_lock:
                rid = self._next_id
                self._next_id += 1
                pen: dict[str, Any] = {"event": threading.Event(), "response": None, "error": None}
                self._pending[rid] = pen
            payload: dict[str, Any] = {"id": rid, "cmd": cmd}
            if args:
                payload["args"] = args
            line = (json.dumps(payload, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8")
            try:
                with self._io_lock:
                    ser = self._ser
                    if ser is None or not self._connected:
                        raise serial.SerialException("port closed") if serial is not None else OSError("port closed")
                    ser.write(line)
            except Exception as exc:
                with self._pending_lock:
                    self._pending.pop(rid, None)
                self._drop_connection(str(exc))
                raise BridgeError("serial_disconnected", str(exc)) from exc
            if not pen["event"].wait(timeout):
                with self._pending_lock:
                    self._pending.pop(rid, None)
                raise BridgeError("timeout", f"No response to {cmd} within {timeout:.1f}s")
            if pen["error"] is not None:
                raise pen["error"]
            resp = pen["response"]
            if not isinstance(resp, dict):
                raise BridgeError("bad_response", "Malformed device reply")
            if not resp.get("ok"):
                raise BridgeError(str(resp.get("error") or "device_error"), str(resp.get("message") or ""))
            return resp


def device_status_skeleton() -> dict[str, Any]:
    return {
        "storage": {"mounted": False, "track_count": 0, "total_bytes": 0, "free_bytes": 0,
                    "mount_khz": 0, "error_code": ""},
        "playback": {"state": "stopped", "track_index": -1, "title": "", "path": "", "format": "",
                     "sample_rate": 0, "channels": 0, "volume": 60, "buffer_bytes": 0,
                     "buffer_capacity": 0, "prebuffer_bytes": 0, "decoded_frames": 0, "last_error": ""},
        "bt": {"initialized": False, "init_error": "", "conn_state": "disconnected", "connected": False,
               "scanning": False, "codec_ready": False, "local_address": "", "peer_address": "",
               "peer_name": "", "stream_requested": False, "audio_active": False, "media_state": "idle",
               "underruns": 0, "bytes_supplied": 0, "media_mtu": 0, "sbc_sample_rate": 0,
               "sbc_channels": 0, "sbc_bitpool_max": 0, "last_disc_reason": 0},
    }


class ServiceState:
    """Thread-safe cache built from polled status and asynchronous events."""

    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._cond = threading.Condition(self._lock)
        self.version = 0
        self.device = device_status_skeleton()
        self.library: list[dict[str, Any]] = []
        self.library_rev = 0
        self.devices: dict[str, dict[str, Any]] = {}
        self.events: deque[dict[str, Any]] = deque(maxlen=30)
        self.last_status_at = 0.0
        self.last_bridge_error = ""

    def _bump_locked(self) -> None:
        # caller holds self._lock (same RLock as self._cond)
        self.version += 1
        self._cond.notify_all()

    def wait_for_change(self, last_version: int, timeout: float) -> int:
        with self._cond:
            if self.version == last_version:
                self._cond.wait(timeout)
            return self.version

    def ingest_status(self, data: dict[str, Any]) -> None:
        if not isinstance(data, dict):
            return
        with self._lock:
            self.device = copy.deepcopy(data)
            self.last_status_at = time.time()
            self.last_bridge_error = ""
            self._bump_locked()

    def ingest_status_delta(self, data: dict[str, Any]) -> None:
        delta = data.get("delta")
        if not isinstance(delta, dict):
            return
        with self._lock:
            for key, value in delta.items():
                self.device[key] = copy.deepcopy(value)
            if "uptime_ms" in data:
                self.device["uptime_ms"] = data["uptime_ms"]
            if "rev" in data:
                self.device["rev"] = data["rev"]
            self.last_status_at = time.time()
            self.last_bridge_error = ""
            self._bump_locked()

    def touch_status(self) -> None:
        with self._lock:
            self.last_status_at = time.time()
            self.last_bridge_error = ""

    def ingest_library(self, data: dict[str, Any]) -> None:
        tracks = data.get("tracks")
        if not isinstance(tracks, list):
            return
        with self._lock:
            if tracks != self.library:
                self.library = copy.deepcopy(tracks)
                self.library_rev += 1
            storage = data.get("storage")
            if isinstance(storage, dict):
                self.device.setdefault("storage", {}).update(storage)
            self._bump_locked()

    def ingest_devices(self, items: Any) -> None:
        if not isinstance(items, list):
            return
        with self._lock:
            for item in items:
                if isinstance(item, dict) and item.get("address"):
                    self.devices[str(item["address"]).upper()] = copy.deepcopy(item)
            self._bump_locked()

    def ingest_event(self, event: str, data: dict[str, Any]) -> None:
        if not isinstance(data, dict):
            data = {}
        with self._lock:
            self.device.setdefault("bt", {})
            self.device.setdefault("playback", {})
            if event == "ready":
                pass
            elif event == "bt_state":
                self.device["bt"].update(copy.deepcopy(data))
            elif event == "bt_stream":
                self.device["bt"].update(copy.deepcopy(data))
            elif event == "playback_state":
                pb = self.device["playback"]
                for key, value in data.items():
                    if key == "error":
                        pb["last_error"] = value
                    else:
                        pb[key] = value
                if data.get("state") in ("paused", "stopped", "error"):
                    self.device["bt"]["audio_active"] = False
            elif event == "playback_volume":
                self.device["playback"]["volume"] = int(data.get("value", 60))
            elif event == "sd_state":
                storage = self.device.setdefault("storage", {})
                mounted = bool(data.get("mounted"))
                storage["mounted"] = mounted
                if "track_count" in data:
                    storage["track_count"] = int(data.get("track_count") or 0)
                if "error_code" in data:
                    storage["error_code"] = str(data.get("error_code") or "")
                if not mounted:
                    storage["total_bytes"] = 0
                    storage["free_bytes"] = 0
                    storage["mount_khz"] = 0
            elif event == "bt_device":
                dev = data.get("device")
                if isinstance(dev, dict) and dev.get("address"):
                    self.devices[str(dev["address"]).upper()] = copy.deepcopy(dev)
            if event in LOG_EVENTS:
                self.events.append({"ts": time.time(), "event": event, "data": copy.deepcopy(data)})
            self._bump_locked()

    def mark_bridge_error(self, message: str) -> None:
        with self._lock:
            self.last_bridge_error = message
            self._bump_locked()

    def library_snapshot(self) -> list[dict[str, Any]]:
        with self._lock:
            return copy.deepcopy(self.library)

    def device_list(self) -> list[dict[str, Any]]:
        with self._lock:
            return sorted(copy.deepcopy(self.devices).values(),
                          key=lambda d: (not bool(d.get("audio")), -int(d.get("rssi", -127))))

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return {
                "device": copy.deepcopy(self.device),
                "library_count": len(self.library),
                "library_rev": self.library_rev,
                "devices": sorted(copy.deepcopy(self.devices).values(),
                                  key=lambda d: (not bool(d.get("audio")), -int(d.get("rssi", -127)))),
                "events": list(self.events),
                "last_status_at": self.last_status_at,
                "last_bridge_error": self.last_bridge_error,
            }


class ControlService:
    def __init__(self, bridge: SerialBridge, web_path: Path | None = None) -> None:
        self.bridge = bridge
        self.state = ServiceState()
        self.web_path = web_path or Path(__file__).with_name("bt_music_web.html")
        self._stop = threading.Event()
        self._poller: threading.Thread | None = None
        self._refresh_lock = threading.Lock()
        self._last_count = -1
        self._status_rev: int | float | None = None
        self.bridge.on_event = self._on_event

    def _on_event(self, event: str, data: dict[str, Any]) -> None:
        self.state.ingest_event(event, data)

    def start(self) -> None:
        self.bridge.start()
        if self._poller is None or not self._poller.is_alive():
            self._poller = threading.Thread(target=self._poll_loop, name="status-poller", daemon=True)
            self._poller.start()

    def stop(self) -> None:
        self._stop.set()
        self.bridge.stop()

    def call(self, cmd: str, args: dict[str, Any] | None = None, timeout: float = 3.0) -> dict[str, Any]:
        return self.bridge.request(cmd, args, timeout=timeout)

    def refresh_library(self) -> dict[str, Any]:
        with self._refresh_lock:
            resp = self.call("library", timeout=5.0)
            data = resp.get("data") or {}
            self.state.ingest_library(data)
            self._last_count = len(self.state.library_snapshot())
            return data

    def refresh_devices(self) -> dict[str, Any]:
        resp = self.call("bt.devices", timeout=3.0)
        data = resp.get("data") or {}
        self.state.ingest_devices(data.get("devices") or [])
        return data

    def _poll_loop(self) -> None:
        while not self._stop.is_set():
            if self.bridge.connected:
                try:
                    args = {"since": self._status_rev} if isinstance(self._status_rev, (int, float)) else None
                    resp = self.call("status", args, timeout=1.5)
                    data = resp.get("data") or {}
                    if isinstance(data.get("rev"), (int, float)):
                        self._status_rev = data["rev"]
                    if data.get("unchanged"):
                        self.state.touch_status()
                    elif isinstance(data.get("delta"), dict):
                        self.state.ingest_status_delta(data)
                    else:
                        self.state.ingest_status(data)
                    count = int((self.state.device.get("storage") or {}).get("track_count", 0))
                    if count != self._last_count:
                        self._last_count = count
                        try:
                            self.refresh_library()
                        except BridgeError:
                            pass
                except BridgeError as exc:
                    self.state.mark_bridge_error(exc.message)
                    self._status_rev = None
            self._stop.wait(0.4)

    def status_payload(self) -> dict[str, Any]:
        snap = self.state.snapshot()
        now = time.time()
        return {
            "ok": True,
            "serial": {
                "connected": self.bridge.connected,
                "port": self.bridge.port,
                "last_error": self.bridge.last_error,
                "last_status_age_ms": int((now - snap["last_status_at"]) * 1000) if snap["last_status_at"] else None,
            },
            "device": snap["device"],
            "library_count": snap["library_count"],
            "library_rev": snap["library_rev"],
            "events": snap["events"],
            "bridge_error": snap["last_bridge_error"],
        }

    def handle_action(self, action: str, payload: dict[str, Any]) -> dict[str, Any]:
        if not isinstance(payload, dict):
            payload = {}
        if not isinstance(action, str) or not action:
            raise ServiceError("missing_action", "action is required")
        if not self.bridge.connected:
            raise ServiceError("serial_disconnected", "设备串口未连接，请检查 USB 线、COM 口和板子供电", 503)

        try:
            if action == "play":
                args: dict[str, Any] = {}
                if "track" in payload and payload["track"] is not None:
                    if isinstance(payload["track"], bool) or not isinstance(payload["track"], int):
                        raise ServiceError("invalid_arg", "track 必须是整数")
                    args["track"] = payload["track"]
                resp = self.call("play", args)
            elif action in ("pause", "resume", "stop", "next", "prev"):
                resp = self.call(action)
            elif action == "seek":
                position_ms = payload.get("position_ms")
                if isinstance(position_ms, bool) or not isinstance(position_ms, int) or position_ms < 0 or position_ms > 2147483647:
                    raise ServiceError("invalid_arg", "position_ms 必须是非负整数毫秒")
                resp = self.call("seek", {"position_ms": position_ms}, timeout=5.0)
            elif action == "volume":
                value = payload.get("value")
                if isinstance(value, bool) or not isinstance(value, int) or not 0 <= value <= 100:
                    raise ServiceError("invalid_arg", "音量必须是 0–100 的整数")
                resp = self.call("volume", {"value": value})
            elif action == "rescan":
                resp = self.call("library.rescan", timeout=6.0)
                data = resp.get("data") or {}
                self.state.ingest_library(data)
                self._last_count = int(data.get("count", len(data.get("tracks") or [])))
            elif action == "scan":
                args = {}
                if "seconds" in payload and payload["seconds"] is not None:
                    seconds = payload["seconds"]
                    if isinstance(seconds, bool) or not isinstance(seconds, int):
                        raise ServiceError("invalid_arg", "扫描时长必须是整数秒")
                    args["seconds"] = seconds
                resp = self.call("bt.scan", args)
            elif action == "scan_stop":
                resp = self.call("bt.scan_stop")
            elif action == "connect":
                address = str(payload.get("address", "")).strip().upper()
                if not ADDRESS_RE.match(address):
                    raise ServiceError("invalid_arg", "蓝牙地址格式应为 AA:BB:CC:DD:EE:FF")
                args = {"address": address}
                name = payload.get("name")
                if isinstance(name, str) and name:
                    args["name"] = name[:127]
                resp = self.call("bt.connect", args, timeout=5.0)
            elif action == "disconnect":
                resp = self.call("bt.disconnect")
            elif action == "set_codec":
                codec = str(payload.get("codec", "")).strip().lower()
                if codec not in ("sbc", "aac", "lhdc"):
                    raise ServiceError("invalid_arg", "编码格式必须是 sbc、aac 或 lhdc")
                resp = self.call("bt.set_codec", {"codec": codec}, timeout=5.0)
            else:
                raise ServiceError("unknown_action", f"不允许的动作: {action}")
            return resp.get("data") or {}
        except BridgeError as exc:
            raise ServiceError(exc.code, exc.message, 502 if exc.code != "serial_disconnected" else 503) from exc


def make_handler(service: ControlService):
    web_bytes = service.web_path.read_bytes()

    class Handler(BaseHTTPRequestHandler):
        server_version = "ESP32S31MusicControl/1.0"

        def log_message(self, fmt: str, *args) -> None:
            if getattr(self.server, "verbose", False):
                sys.stderr.write("%s - %s\n" % (self.address_string(), fmt % args))

        def _send_json(self, status: int, obj: Any) -> None:
            body = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def _send_error_json(self, exc: ServiceError) -> None:
            self._send_json(exc.status, {"ok": False, "error": exc.code, "message": exc.message})

        def do_GET(self) -> None:  # noqa: N802
            path = urlparse(self.path).path
            try:
                if path in ("/", "/index.html"):
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Content-Length", str(len(web_bytes)))
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    self.wfile.write(web_bytes)
                    return
                if path == "/healthz":
                    self._send_json(200, {"ok": True, "time": time.time()})
                    return
                if path == "/api/events":
                    # Server-Sent Events: push the same payload as /api/status
                    # whenever the cached state changes (poll loop + serial events).
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                    self.send_header("Cache-Control", "no-cache")
                    self.send_header("Connection", "keep-alive")
                    self.send_header("X-Accel-Buffering", "no")
                    self.end_headers()
                    try:
                        self.wfile.write(b"retry: 2000\n\n")
                        self.wfile.flush()
                        last = -1
                        while not service._stop.is_set():
                            ver = service.state.wait_for_change(last, 0.75)
                            if ver != last:
                                last = ver
                                body = json.dumps(service.status_payload(), ensure_ascii=False, separators=(",", ":")).encode("utf-8")
                                self.wfile.write(b"data: " + body + b"\n\n")
                                self.wfile.flush()
                            else:
                                self.wfile.write(b": keepalive\n\n")
                                self.wfile.flush()
                    except (BrokenPipeError, ConnectionResetError, OSError):
                        pass
                    return
                if path == "/api/status":
                    self._send_json(200, service.status_payload())
                    return
                if path == "/api/library":
                    if not service.bridge.connected:
                        raise ServiceError("serial_disconnected", "设备串口未连接", 503)
                    try:
                        service.refresh_library()
                    except BridgeError as exc:
                        raise ServiceError(exc.code, exc.message, 503) from exc
                    snap = service.state.snapshot()
                    tracks = service.state.library_snapshot()
                    self._send_json(200, {"ok": True, "tracks": tracks,
                                          "count": len(tracks),
                                          "device": snap["device"]})
                    return
                if path == "/api/devices":
                    if not service.bridge.connected:
                        raise ServiceError("serial_disconnected", "设备串口未连接", 503)
                    try:
                        data = service.refresh_devices()
                    except BridgeError as exc:
                        raise ServiceError(exc.code, exc.message, 503) from exc
                    devices = data.get("devices", [])
                    self._send_json(200, {"ok": True, "devices": devices, "count": len(devices)})
                    return
                if path == "/favicon.ico":
                    self.send_response(204)
                    self.end_headers()
                    return
                self._send_json(404, {"ok": False, "error": "not_found", "message": "Not found"})
            except ServiceError as exc:
                self._send_error_json(exc)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def do_POST(self) -> None:  # noqa: N802
            path = urlparse(self.path).path
            if path != "/api/command":
                self._send_json(404, {"ok": False, "error": "not_found", "message": "Not found"})
                return
            try:
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    raise ServiceError("bad_request", "Invalid Content-Length")
                if length <= 0 or length > 64 * 1024:
                    raise ServiceError("bad_request", "Request body must be 1..64 KiB")
                try:
                    body = json.loads(self.rfile.read(length).decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    raise ServiceError("bad_json", "请求不是有效的 JSON")
                if not isinstance(body, dict):
                    raise ServiceError("bad_request", "JSON body must be an object")
                action = body.get("action")
                data = service.handle_action(action if isinstance(action, str) else "", body)
                self._send_json(200, {"ok": True, "data": data})
            except ServiceError as exc:
                self._send_error_json(exc)
            except (BrokenPipeError, ConnectionResetError):
                pass

    return Handler


def make_http_server(service: ControlService, host: str, port: int, verbose: bool = False) -> ThreadingHTTPServer:
    handler = make_handler(service)
    server = ThreadingHTTPServer((host, port), handler)
    server.daemon_threads = True
    server.verbose = verbose  # type: ignore[attr-defined]
    return server


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="ESP32-S31 Bluetooth music player local web control service")
    p.add_argument("--port", default=DEFAULT_PORT, help="serial port (default: COM8)")
    p.add_argument("--baud", type=int, default=115200, help="serial baud (USB Serial/JTAG ignores baud)")
    p.add_argument("--host", default="127.0.0.1", help="HTTP bind address (default: loopback only)")
    p.add_argument("--http-port", type=int, default=DEFAULT_HTTP_PORT, help="HTTP port (default: 8098)")
    p.add_argument("--no-browser", action="store_true", help="do not open the browser automatically")
    p.add_argument("--verbose", action="store_true", help="log each HTTP request")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    if serial is None:
        print("Missing dependency: pyserial. Run: python -m pip install -r tools/requirements.txt", file=sys.stderr)
        return 2
    bridge = SerialBridge(args.port, args.baud, on_log=lambda m: print(f"[serial] {m}", flush=True))
    service = ControlService(bridge)
    server = make_http_server(service, args.host, args.http_port, args.verbose)
    service.start()
    url = f"http://{args.host}:{server.server_address[1]}/"
    print(f"ESP32-S31 music control: {url} (serial {args.port})", flush=True)
    print("Press Ctrl+C to stop. Close this service before flashing.", flush=True)
    if not args.no_browser:
        threading.Timer(0.5, lambda: webbrowser.open(url)).start()
    try:
        server.serve_forever(poll_interval=0.25)
    except KeyboardInterrupt:
        print("\nStopping...", flush=True)
    finally:
        server.server_close()
        service.stop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
