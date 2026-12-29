import json
import sys
import threading
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import control_server as cs  # noqa: E402


class FakeBridge:
    def __init__(self):
        self.port = "COM8"
        self.connected = True
        self.last_error = ""
        self.on_event = None
        self.calls = []
        self.tracks = [
            {"index": 0, "title": "测试 MP3", "path": "/sdcard/test.mp3", "format": "mp3", "size": 12345},
            {"index": 1, "title": "无损 FLAC", "path": "/sdcard/Music/lossless.flac", "format": "flac", "size": 987654},
        ]
        self.devices = [{"address": "9C:DE:F0:FF:87:BF", "name": "YUANDAO OriG in", "cod": 0x240404,
                         "rssi": -40, "audio": True, "has_name": True}]

    def start(self):
        pass

    def stop(self):
        pass

    def request(self, cmd, args=None, timeout=3.0):
        self.calls.append((cmd, dict(args or {})))
        if cmd == "status":
            return {"ok": True, "data": {"firmware_version": "0.1.0", "protocol_version": 1,
                    "storage": {"mounted": True, "track_count": len(self.tracks), "total_bytes": 1000, "free_bytes": 600},
                    "playback": {"state": "stopped", "track_index": -1, "volume": 60, "buffer_bytes": 0,
                                 "buffer_capacity": 262144},
                    "bt": {"initialized": True, "conn_state": "disconnected", "connected": False,
                           "scanning": False, "codec_ready": False}}}
        if cmd == "library" or cmd == "library.rescan":
            return {"ok": True, "data": {"tracks": self.tracks, "count": len(self.tracks),
                    "storage": {"mounted": True, "track_count": len(self.tracks)}}}
        if cmd == "bt.devices":
            return {"ok": True, "data": {"devices": self.devices, "count": len(self.devices)}}
        if cmd == "volume":
            return {"ok": True, "data": {"value": args["value"]}}
        return {"ok": True, "data": {"accepted": True}}


class StateTests(unittest.TestCase):
    def test_event_merges_status_and_library_revision(self):
        st = cs.ServiceState()
        st.ingest_status({"storage": {"mounted": True, "track_count": 1},
                          "playback": {"state": "stopped", "last_error": ""},
                          "bt": {"conn_state": "disconnected"}})
        st.ingest_event("bt_state", {"conn_state": "connected", "connected": True, "codec_ready": True})
        self.assertEqual(st.snapshot()["device"]["bt"]["conn_state"], "connected")
        self.assertTrue(st.snapshot()["device"]["bt"]["codec_ready"])
        st.ingest_event("playback_state", {"state": "error", "error": "decode_error", "title": "A"})
        self.assertEqual(st.snapshot()["device"]["playback"]["last_error"], "decode_error")
        st.ingest_event("playback_state", {"state": "stopped", "error": ""})
        self.assertEqual(st.snapshot()["device"]["playback"]["last_error"], "")
        st.ingest_library({"tracks": [{"index": 0}], "storage": {"mounted": True}})
        rev = st.snapshot()["library_rev"]
        st.ingest_library({"tracks": [{"index": 0}], "storage": {"mounted": True}})
        self.assertEqual(st.snapshot()["library_rev"], rev)
        st.ingest_library({"tracks": [{"index": 0}, {"index": 1}]})
        self.assertEqual(st.snapshot()["library_rev"], rev + 1)
        st.ingest_event("bt_error", {"code": "sbc_unsupported"})
        self.assertEqual(st.snapshot()["events"][-1]["event"], "bt_error")
        st.ingest_device if hasattr(st, "ingest_device") else None

    def test_devices_sorted_audio_first(self):
        st = cs.ServiceState()
        st.ingest_devices([{"address": "aa", "audio": False, "rssi": 0},
                           {"address": "bb", "audio": True, "rssi": -80},
                           {"address": "cc", "audio": True, "rssi": -40}])
        self.assertEqual([d["address"] for d in st.device_list()], ["cc", "bb", "aa"])


class ActionTests(unittest.TestCase):
    def setUp(self):
        self.bridge = FakeBridge()
        self.service = cs.ControlService(self.bridge)

    def test_whitelist_and_validation(self):
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("rm -rf", {})
        self.assertEqual(ctx.exception.code, "unknown_action")
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("volume", {"value": 101})
        self.assertEqual(ctx.exception.code, "invalid_arg")
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("volume", {"value": True})
        self.assertEqual(ctx.exception.code, "invalid_arg")
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("play", {"track": False})
        self.assertEqual(ctx.exception.code, "invalid_arg")
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("connect", {"address": "not-an-address"})
        self.assertEqual(ctx.exception.code, "invalid_arg")
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("set_codec", {"codec": "ldac"})
        self.assertEqual(ctx.exception.code, "invalid_arg")
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("set_codec", {})
        self.assertEqual(ctx.exception.code, "invalid_arg")
        for bad_seek in ({}, {"position_ms": -1}, {"position_ms": 1.5}, {"position_ms": True}):
            with self.assertRaises(cs.ServiceError) as ctx:
                self.service.handle_action("seek", bad_seek)
            self.assertEqual(ctx.exception.code, "invalid_arg")

    def test_action_forwarding(self):
        self.service.handle_action("volume", {"value": 73})
        self.assertEqual(self.bridge.calls[-1], ("volume", {"value": 73}))
        self.service.handle_action("play", {"track": 1})
        self.assertEqual(self.bridge.calls[-1], ("play", {"track": 1}))
        self.service.handle_action("connect", {"address": "9c:de:f0:ff:87:bf", "name": "YUANDAO OriG in"})
        self.assertEqual(self.bridge.calls[-1][0], "bt.connect")
        self.assertEqual(self.bridge.calls[-1][1]["address"], "9C:DE:F0:FF:87:BF")
        self.service.handle_action("set_codec", {"codec": "LHDC"})
        self.assertEqual(self.bridge.calls[-1], ("bt.set_codec", {"codec": "lhdc"}))
        self.service.handle_action("set_codec", {"codec": "aac"})
        self.assertEqual(self.bridge.calls[-1], ("bt.set_codec", {"codec": "aac"}))
        self.service.handle_action("seek", {"position_ms": 12345})
        self.assertEqual(self.bridge.calls[-1], ("seek", {"position_ms": 12345}))
        self.service.handle_action("seek", {"position_ms": 0})
        self.assertEqual(self.bridge.calls[-1], ("seek", {"position_ms": 0}))
        self.service.handle_action("rescan", {})
        self.assertEqual(self.bridge.calls[-1][0], "library.rescan")
        self.assertEqual(self.service.status_payload()["library_count"], 2)
        self.assertEqual(self.service.state.snapshot()["device"]["storage"]["track_count"], 2)

    def test_disconnected_reports_503(self):
        self.bridge.connected = False
        with self.assertRaises(cs.ServiceError) as ctx:
            self.service.handle_action("play", {})
        self.assertEqual(ctx.exception.status, 503)
        self.assertEqual(ctx.exception.code, "serial_disconnected")


class HttpTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bridge = FakeBridge()
        cls.service = cs.ControlService(cls.bridge)
        cls.service.state.ingest_status(cls.bridge.request("status")["data"])
        cls.server = cs.make_http_server(cls.service, "127.0.0.1", 0)
        cls.port = cls.server.server_address[1]
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def url(self, path):
        return f"http://127.0.0.1:{self.port}{path}"

    def get(self, path):
        with urllib.request.urlopen(self.url(path), timeout=3) as r:
            return r.status, r.headers.get("Content-Type"), r.read()

    def post(self, path, body):
        req = urllib.request.Request(self.url(path), data=json.dumps(body).encode("utf-8"),
                                     headers={"Content-Type": "application/json"}, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=3) as r:
                return r.status, json.loads(r.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read().decode("utf-8"))

    def test_static_page_and_status(self):
        status, ctype, body = self.get("/")
        self.assertEqual(status, 200)
        self.assertIn("text/html", ctype)
        self.assertIn("本地声场".encode("utf-8"), body)
        status, _, body = self.get("/api/status")
        self.assertEqual(status, 200)
        data = json.loads(body)
        self.assertTrue(data["serial"]["connected"])
        self.assertEqual(data["serial"]["port"], "COM8")
        self.assertEqual(data["device"]["firmware_version"], "0.1.0")

    def test_library_and_devices(self):
        status, _, body = self.get("/api/library")
        self.assertEqual(status, 200)
        data = json.loads(body)
        self.assertEqual(data["count"], 2)
        self.assertEqual(data["tracks"][1]["format"], "flac")
        status, _, body = self.get("/api/devices")
        data = json.loads(body)
        self.assertEqual(data["devices"][0]["name"], "YUANDAO OriG in")

    def test_command_success_and_errors(self):
        status, data = self.post("/api/command", {"action": "volume", "value": 42})
        self.assertEqual(status, 200)
        self.assertTrue(data["ok"])
        self.assertEqual(self.bridge.calls[-1], ("volume", {"value": 42}))
        status, data = self.post("/api/command", {"action": "volume", "value": 500})
        self.assertEqual(status, 400)
        self.assertFalse(data["ok"])
        self.assertEqual(data["error"], "invalid_arg")
        status, data = self.post("/api/command", {"action": "unknown"})
        self.assertEqual(status, 400)
        self.assertEqual(data["error"], "unknown_action")
        status, data = self.post("/api/command", {"action": "play", "track": 1})
        self.assertEqual(status, 200)
        self.assertEqual(self.bridge.calls[-1], ("play", {"track": 1}))

    def test_healthz(self):
        status, _, body = self.get("/healthz")
        self.assertEqual(status, 200)
        self.assertTrue(json.loads(body)["ok"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
