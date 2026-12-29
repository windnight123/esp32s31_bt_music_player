#!/usr/bin/env python3
"""Hardware-in-the-loop probe for the ST7789 + CST816 + LVGL additions.

Run with the PC control service stopped (both own COM8). Examples:
  python tests/display_probe.py --port COM8
  python tests/display_probe.py --port COM8 --seconds 6

It only uses the existing NDJSON protocol:
  - hello: capabilities must include display + touch
  - status / diag: display node (initialized, touch_ready, flush_count, flush_errors, ...)
  - optional: watch flush_count grow to prove LVGL is really pushing frames
"""
from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tests"))
from hil_probe import Client  # noqa: E402


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--port", default="COM8")
    p.add_argument("--seconds", type=float, default=3.0)
    args = p.parse_args()

    c = Client(args.port, verbose=False)
    try:
        c.start()
        hello = c.req("hello")["data"]
        caps = hello.get("capabilities", [])
        print("CAPS", json.dumps({k: (k in caps) for k in ("display", "touch", "status_led")}, ensure_ascii=False))
        status = c.req("status")["data"]
        disp = status.get("display") or {}
        diag = c.req("diag")["data"]
        ddisp = diag.get("display") or {}
        print("STATUS.display", json.dumps(disp, ensure_ascii=False))
        print("DIAG.display", json.dumps(ddisp, ensure_ascii=False))
        print("DIAG.heap", json.dumps({k: diag.get(k) for k in ("heap_internal_free", "heap_internal_min_free",
                                                                 "heap_largest_internal", "heap_psram_free")}, ensure_ascii=False))
        ok = True
        if "display" not in caps or "touch" not in caps:
            print("FAIL: hello capabilities missing display/touch", file=sys.stderr)
            ok = False
        if not disp.get("initialized"):
            print("FAIL: display not initialized", file=sys.stderr)
            ok = False
        if not disp.get("touch_ready"):
            print("WARN: touch I2C bus not ready", file=sys.stderr)
        elif not disp.get("touch_probed"):
            print("WARN: touch bus ready, but CST816 has not ACKed yet (module unwired/asleep?)", file=sys.stderr)
        first = int(disp.get("flush_count", 0))
        # Idle screens do not redraw (LVGL dirty-area rendering), so nudge the
        # volume by +1 and restore it to force a repaint and prove LVGL is alive.
        vol = int((status.get("playback") or {}).get("volume", 60))
        try:
            c.req("volume", {"value": vol + 1 if vol < 100 else vol - 1})
            time.sleep(args.seconds)
        finally:
            c.req("volume", {"value": vol})
        status2 = c.req("status")["data"]
        disp2 = status2.get("display") or {}
        second = int(disp2.get("flush_count", 0))
        print("FLUSH", json.dumps({"first": first, "second": second, "delta": second - first,
                                    "errors": disp2.get("flush_errors"), "lv_timer_max_ms": disp2.get("lv_timer_max_ms")}))
        if second <= first:
            print("FAIL: LVGL did not repaint after a volume change", file=sys.stderr)
            ok = False
        if int(disp2.get("flush_errors", 0)) > 0:
            print("FAIL: LVGL flush errors reported", file=sys.stderr)
            ok = False
        return 0 if ok else 1
    except Exception as exc:  # noqa: BLE001
        print("ERROR:", exc, file=sys.stderr)
        return 1
    finally:
        c.stop()


if __name__ == "__main__":
    raise SystemExit(main())
