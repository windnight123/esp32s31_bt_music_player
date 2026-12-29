#!/usr/bin/env python3
"""Small hardware-in-the-loop probe for the ESP32-S31 NDJSON serial protocol.

Run with the computer control service stopped (both own COM8). Examples:
  python tests/hil_probe.py probe --port COM8
  python tests/hil_probe.py scan --port COM8 --connect "YUANDAO"
  python tests/hil_probe.py play --port COM8 --track 0 --seconds 6
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from control_server import SerialBridge, BridgeError  # noqa: E402


class Client:
    def __init__(self, port: str, verbose: bool = True):
        self.events: list[tuple[str, dict]] = []
        self.cv = threading.Condition()
        self.verbose = verbose
        self.bridge = SerialBridge(port, on_log=lambda m: print("[serial] " + m, flush=True))
        self.bridge.on_event = self._on_event

    def _on_event(self, event: str, data: dict) -> None:
        with self.cv:
            self.events.append((event, data))
            self.cv.notify_all()
        if self.verbose:
            print("EVENT", event, json.dumps(data, ensure_ascii=False), flush=True)

    def start(self, timeout: float = 8.0) -> None:
        self.bridge.start()
        end = time.time() + timeout
        while time.time() < end and not self.bridge.connected:
            time.sleep(0.1)
        if not self.bridge.connected:
            raise RuntimeError(f"could not open {self.bridge.port}: {self.bridge.last_error}")

    def stop(self) -> None:
        self.bridge.stop()

    def req(self, cmd: str, args=None, timeout: float = 4.0) -> dict:
        return self.bridge.request(cmd, args, timeout=timeout)

    def wait_event(self, predicate, start_index: int = 0, timeout: float = 20.0):
        end = time.time() + timeout
        with self.cv:
            while True:
                for event, data in self.events[start_index:]:
                    if predicate(event, data):
                        return event, data
                left = end - time.time()
                if left <= 0:
                    raise TimeoutError("timed out waiting for Bluetooth/playback event")
                self.cv.wait(timeout=min(left, 0.5))

    def event_count(self) -> int:
        with self.cv:
            return len(self.events)


def cmd_probe(c: Client, expect_sd: bool) -> int:
    hello = c.req("hello")["data"]
    status = c.req("status")["data"]
    library = c.req("library")["data"]
    diag = c.req("diag")["data"]
    print("HELLO", json.dumps(hello, ensure_ascii=False))
    print("STATUS", json.dumps({"storage": status.get("storage"), "playback": status.get("playback"),
                                "bt": status.get("bt")}, ensure_ascii=False))
    print("LIBRARY", json.dumps({"count": library.get("count"),
                                 "first": (library.get("tracks") or [])[:5]}, ensure_ascii=False))
    print("DIAG", json.dumps({k: diag.get(k) for k in ("heap_internal_free", "heap_internal_min_free",
                                                        "heap_psram_free", "usb_driver_ready")}, ensure_ascii=False))
    ok = "mp3" in hello.get("capabilities", []) and "flac" in hello.get("capabilities", [])
    if expect_sd and not (status.get("storage") or {}).get("mounted"):
        print("FAIL: SD card is not mounted", file=sys.stderr)
        return 2
    if expect_sd and not library.get("count"):
        print("FAIL: SD mounted but no MP3/FLAC tracks found", file=sys.stderr)
        return 3
    return 0 if ok else 4


def cmd_scan(c: Client, connect_regex: str | None, scan_seconds: int, connect_timeout: float) -> int:
    start = c.event_count()
    c.req("bt.scan", {"seconds": scan_seconds})
    c.wait_event(lambda e, d: e == "bt_scan_done", start, timeout=scan_seconds + 8.0)
    devs = (c.req("bt.devices")["data"] or {}).get("devices") or []
    print("DEVICES", json.dumps(devs, ensure_ascii=False))
    if not connect_regex:
        return 0
    rx = re.compile(connect_regex, re.I)
    target = next((d for d in devs if rx.search(d.get("name", "")) or rx.search(d.get("address", ""))), None)
    if target is None:
        print(f"FAIL: no discovered device matching {connect_regex!r}", file=sys.stderr)
        return 5
    start = c.event_count()
    print("CONNECTING", target.get("name"), target.get("address"), flush=True)
    c.req("bt.connect", {"address": target["address"], "name": target.get("name", "")})
    deadline = time.time() + connect_timeout
    last = None
    while time.time() < deadline:
        try:
            last = c.req("status")["data"].get("bt")
        except BridgeError:
            last = None
        if last and last.get("connected") and last.get("codec_ready"):
            print("CONNECTED", json.dumps(last, ensure_ascii=False))
            return 0
        if last and last.get("conn_state") == "disconnected" and time.time() - (deadline - connect_timeout) > 3.0:
            # Authentication/connect failure usually returns to disconnected.
            pass
        time.sleep(0.5)
    print("FAIL: connection/codec negotiation not ready in time; last state:", json.dumps(last, ensure_ascii=False),
          file=sys.stderr)
    return 6


def cmd_play(c: Client, track: int, seconds: float) -> int:
    status = c.req("status")["data"]
    if not ((status.get("bt") or {}).get("connected") and (status.get("bt") or {}).get("codec_ready")):
        print("FAIL: Bluetooth A2DP is not connected/codec_ready", file=sys.stderr)
        return 7
    start = c.event_count()
    c.req("play", {"track": track})
    c.wait_event(lambda e, d: e == "playback_state" and d.get("state") == "playing", start, timeout=5.0)
    end = time.time() + seconds
    worst_underruns = 0
    was_paused = False
    while time.time() < end:
        status = c.req("status")["data"]
        pb, bt = status.get("playback") or {}, status.get("bt") or {}
        worst_underruns = max(worst_underruns, int(bt.get("underruns", 0)))
        print("PLAY", json.dumps({"state": pb.get("state"), "title": pb.get("title"),
              "track_index": pb.get("track_index"), "rate": pb.get("sample_rate"),
              "channels": pb.get("channels"), "buffer": pb.get("buffer_bytes"),
              "audio_active": bt.get("audio_active"), "media_state": bt.get("media_state"),
              "bytes_supplied": bt.get("bytes_supplied"), "underruns": bt.get("underruns")},
              ensure_ascii=False), flush=True)
        if not was_paused and seconds >= 4 and time.time() + 1.5 < end:
            # Exercise pause/resume once while audio is genuinely streaming.
            if bt.get("audio_active") and pb.get("state") == "playing":
                c.req("pause")
                time.sleep(0.8)
                paused = c.req("status")["data"]["playback"]
                print("PAUSED", json.dumps({"state": paused.get("state"), "buffer": paused.get("buffer_bytes")}, ensure_ascii=False))
                c.req("resume")
                time.sleep(1.2)
                resumed = c.req("status")["data"]["playback"]
                print("RESUMED", json.dumps({"state": resumed.get("state")}, ensure_ascii=False))
                was_paused = True
        time.sleep(1.0)
    c.req("stop")
    time.sleep(0.3)
    final = c.req("status")["data"]
    print("FINAL", json.dumps({"playback": final.get("playback"), "bt": final.get("bt")}, ensure_ascii=False))
    return 0


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("action", choices=["probe", "scan", "play"])
    p.add_argument("--port", default="COM8")
    p.add_argument("--expect-sd", action="store_true")
    p.add_argument("--connect", default=None, help="for scan: regex matching device name/address, then connect")
    p.add_argument("--scan-seconds", type=int, default=12)
    p.add_argument("--connect-timeout", type=float, default=20.0)
    p.add_argument("--track", type=int, default=0)
    p.add_argument("--seconds", type=float, default=6.0)
    p.add_argument("--quiet-events", action="store_true")
    args = p.parse_args()
    c = Client(args.port, verbose=not args.quiet_events)
    try:
        c.start()
        if args.action == "probe":
            return cmd_probe(c, args.expect_sd)
        if args.action == "scan":
            return cmd_scan(c, args.connect, args.scan_seconds, args.connect_timeout)
        return cmd_play(c, args.track, args.seconds)
    except (RuntimeError, TimeoutError, BridgeError) as exc:
        print("ERROR:", exc, file=sys.stderr)
        return 1
    finally:
        c.stop()


if __name__ == "__main__":
    raise SystemExit(main())
