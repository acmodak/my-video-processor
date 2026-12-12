# SPDX-License-Identifier: GPL-3.0-or-later
"""Room control: events, triggers, actions and the automation protocol."""

import json
import os
import socket
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from kestrel_ui import room as rm  # noqa: E402
from kestrel_ui.profiles import Profiles  # noqa: E402


class FakeEngine:
    def __init__(self):
        self.settings = {"tonemap": {"brightness": 0.0}, "input": {"source": "file", "pattern": "black_clipping"}}
        self.calls = []

    def call(self, cmd, **kw):
        self.calls.append(dict(kw, cmd=cmd))
        if cmd == "get_settings":
            return {"ok": True, "settings": self.settings}
        if cmd == "set_settings":
            def merge(a, b):
                for k, v in b.items():
                    if isinstance(v, dict) and isinstance(a.get(k), dict):
                        merge(a[k], v)
                    else:
                        a[k] = v
            merge(self.settings, kw["patch"])
            if self.settings["input"].get("pattern") not in ("black_clipping", "framing"):
                self.settings["input"]["pattern"] = "black_clipping"  # as the engine sanitises
            return {"ok": True, "settings": self.settings}
        if cmd == "projector":
            return {"ok": True, "memory": kw.get("memory", 0), "error": ""}
        return {"ok": True}


def status(hdr=False, ratio=1.78, play="playing", game=False):
    return {"source": {"hdr": hdr, "width": 3840, "height": 2160, "fps": 23.976},
            "aspect": {"ratio": ratio}, "playback": {"state": play}, "game_mode": game}


class Clock:
    def __init__(self):
        self.t = 100.0

    def __call__(self):
        return self.t


class HelpersTest(unittest.TestCase):
    def test_unescape_and_fill(self):
        self.assertEqual(rm.unescape(r"PWON\r"), b"PWON\r")
        self.assertEqual(rm.unescape(r"\x21\x89\x01x\\n"), b"\x21\x89\x01x\\n")
        self.assertEqual(rm.fill("ratio {ratio} {nope}", {"ratio": "2.39"}), "ratio 2.39 {nope}")
        self.assertEqual([rm.aspect_band(r) for r in (1.78, 2.0, 2.39, 0)], ["narrow", "medium", "wide", ""])

    def test_validate(self):
        ok = rm.validate({"triggers": [{"on": "aspect", "is": "wide",
                                        "action": {"type": "tcp", "host": " 10.0.0.5 ", "port": 23, "data": "x"}}]})
        self.assertEqual(ok["triggers"][0]["action"]["host"], "10.0.0.5")
        self.assertEqual(ok["automation"], {"enabled": True, "port": 44077})
        bad = [
            {"triggers": [{"on": "moon", "action": {"type": "tcp", "host": "a", "port": 1}}]},
            {"triggers": [{"on": "hdr", "is": "dolby", "action": {"type": "tcp", "host": "a", "port": 1}}]},
            {"triggers": [{"on": "hdr", "action": {"type": "ssh"}}]},
            {"triggers": [{"on": "hdr", "action": {"type": "http", "url": "file:///etc/passwd"}}]},
            {"triggers": [{"on": "hdr", "action": {"type": "udp", "host": "a", "port": 70000}}]},
            {"automation": {"port": 80}},
        ]
        for b in bad:
            with self.assertRaises(ValueError, msg=json.dumps(b)):
                rm.validate(b)


class EventsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.sent = []
        self.clock = Clock()
        self.room = rm.Room(os.path.join(self.tmp.name, "room.json"), FakeEngine(),
                            runner=lambda a, st: self.sent.append((rm.fill(a["data"], st), dict(st))) or "",
                            clock=self.clock)

    def tearDown(self):
        self.tmp.cleanup()

    def wait_sent(self, n):
        for _ in range(100):
            if len(self.sent) >= n:
                return
            time.sleep(0.01)

    def test_events_and_aspect_hold(self):
        ev = self.room.observe(status(), {"input": {"source": "file"}})
        self.assertIn(("hdr", "sdr"), ev)
        self.assertIn(("playback", "playing"), ev)
        self.assertIn(("input", "file"), ev)
        self.assertNotIn("aspect", dict(ev))  # not held long enough yet
        self.clock.t += 1
        self.assertEqual(self.room.observe(status()), [])
        self.clock.t += 1.5
        self.assertEqual(self.room.observe(status()), [("aspect", "narrow")])
        # A short wide moment does not count; a lasting one does.
        self.clock.t += 0.5
        self.room.observe(status(ratio=2.39))
        self.clock.t += 0.5
        self.room.observe(status(ratio=1.78))
        self.clock.t += 3
        self.assertEqual(self.room.observe(status(ratio=1.78)), [])
        self.room.observe(status(ratio=2.39))
        self.clock.t += 2.1
        self.assertEqual(self.room.observe(status(ratio=2.39, hdr=True)), [("hdr", "hdr"), ("aspect", "wide")])

    def test_triggers_fire_on_their_value_with_fields(self):
        self.room.set_config({"triggers": [
            {"on": "aspect", "is": "wide", "action": {"type": "tcp", "host": "h", "port": 1, "data": "SCOPE {ratio}"}},
            {"on": "hdr", "action": {"type": "tcp", "host": "h", "port": 1, "data": "any {hdr}"}},
            {"on": "hdr", "is": "hdr", "enabled": False, "action": {"type": "tcp", "host": "h", "port": 1, "data": "off"}},
        ]})
        self.room.observe(status(ratio=2.39))
        self.clock.t += 2.5
        self.room.observe(status(ratio=2.39))
        self.wait_sent(2)
        got = sorted(d for d, _ in self.sent)
        self.assertEqual(got, ["SCOPE 2.39", "any sdr"])  # fields filled when sent
        self.assertEqual(self.room.test(1), "")
        with self.assertRaises(ValueError):
            self.room.test(9)

    def test_config_survives_a_restart(self):
        self.room.set_config({"automation": {"enabled": False, "port": 45000}, "triggers": []})
        again = rm.Room(self.room.path, FakeEngine())
        self.assertEqual(again.config()["automation"], {"enabled": False, "port": 45000})


class ActionsTest(unittest.TestCase):
    def test_tcp_udp_http(self):
        got = {}
        # TCP
        srv = socket.socket()
        srv.bind(("127.0.0.1", 0))
        srv.listen(1)

        def tcp():
            c, _ = srv.accept()
            got["tcp"] = c.recv(100)
            c.close()
        th = threading.Thread(target=tcp)
        th.start()
        err = rm.run_action({"type": "tcp", "host": "127.0.0.1", "port": srv.getsockname()[1],
                             "data": r"MASK {ratio}\r"}, {"ratio": "2.39"})
        th.join(2)
        srv.close()
        self.assertEqual(err, "")
        self.assertEqual(got["tcp"], b"MASK 2.39\r")
        # UDP
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.bind(("127.0.0.1", 0))
        u.settimeout(2)
        self.assertEqual(rm.run_action({"type": "udp", "host": "127.0.0.1", "port": u.getsockname()[1],
                                        "data": r"\x01\x02"}, {}), "")
        self.assertEqual(u.recv(10), b"\x01\x02")
        u.close()

        # HTTP
        class H(BaseHTTPRequestHandler):
            def do_POST(self):
                got["http"] = (self.path, self.rfile.read(int(self.headers["Content-Length"])))
                self.send_response(204)
                self.end_headers()

            def log_message(self, *a):
                pass
        hs = HTTPServer(("127.0.0.1", 0), H)
        threading.Thread(target=hs.handle_request).start()
        url = f"http://127.0.0.1:{hs.server_address[1]}/scene?hdr={{hdr}}"
        self.assertEqual(rm.run_action({"type": "http", "url": url, "method": "POST", "body": '{"a":"{hdr}"}'},
                                       {"hdr": "hdr"}), "")
        hs.server_close()
        self.assertEqual(got["http"], ("/scene?hdr=hdr", b'{"a":"hdr"}'))
        # Nothing listening: an error, not an exception. (A port bound and closed
        # again, not port 1: something on kestrel2 accepts connections there.)
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            free_port = probe.getsockname()[1]
        self.assertNotEqual(rm.run_action({"type": "tcp", "host": "127.0.0.1", "port": free_port, "data": "x"}, {}, 0.5), "")


class AutomationTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.engine = FakeEngine()
        prof = Profiles(os.path.join(self.tmp.name, "p"))
        prof.save("Film", {"tonemap": {"brightness": 0.4}})
        self.room = rm.Room(os.path.join(self.tmp.name, "room.json"), self.engine, prof)
        self.srv = rm.start_automation_server(self.room, "127.0.0.1", 0)
        self.c = socket.create_connection(self.srv.server_address, timeout=3)
        self.f = self.c.makefile("rw", newline="\r\n")
        self.assertEqual(self.read(), "OK Kestrel ready")

    def tearDown(self):
        self.c.close()
        self.srv.shutdown()
        self.srv.server_close()
        self.tmp.cleanup()

    def read(self):
        return self.f.readline().strip()

    def ask(self, line):
        self.f.write(line + "\r\n")
        self.f.flush()
        return self.read()

    def test_commands(self):
        self.assertTrue(self.ask("HELLO").startswith("OK Kestrel "))
        self.assertEqual(self.ask("key menu"), "OK")
        self.assertEqual(self.engine.calls[-1], {"cmd": "key", "name": "menu"})
        self.assertTrue(self.ask("KEY reboot").startswith("ERROR"))
        self.assertEqual(self.ask("SET tonemap.brightness 0.5"), "OK 0.5")
        self.assertEqual(self.ask("GET tonemap.brightness"), "OK 0.5")
        self.assertTrue(self.ask("GET nope.nothing").startswith("ERROR"))
        self.assertEqual(self.ask("PROFILE Film"), "OK")
        self.assertEqual(self.engine.settings["tonemap"]["brightness"], 0.4)
        self.assertEqual(self.ask("PATTERN framing"), "OK")
        self.assertEqual(self.engine.settings["input"], {"source": "patterns", "pattern": "framing"})
        self.assertTrue(self.ask("PATTERN nonsense").startswith("ERROR"))
        self.assertEqual(self.ask("PATTERN OFF"), "OK")
        self.assertEqual(self.engine.settings["input"]["source"], "file")  # back to what it was
        self.assertEqual(self.ask("LENS 3"), "OK")
        self.assertTrue(self.ask("LENS 30").startswith("ERROR"))
        self.assertEqual(self.ask("PICTUREMODE 0C"), "OK")
        self.assertEqual(self.engine.calls[-1], {"cmd": "projector", "picture_mode": "0C"})
        self.assertEqual(self.ask("PAUSE"), "OK")
        self.assertEqual(self.engine.calls[-1], {"cmd": "pause", "on": True})
        self.assertTrue(self.ask("FLY").startswith("ERROR unknown command"))
        self.assertTrue(self.ask("STATUS").startswith("OK hdr="))

    def test_events_are_pushed(self):
        self.room.observe(status(hdr=True), {"input": {"source": "file"}})
        lines = {self.read() for _ in range(4)}
        self.assertIn("EVENT hdr hdr", lines)
        self.assertIn("EVENT playback playing", lines)
        self.assertIn("EVENT input file", lines)
        self.assertIn("EVENT game off", lines)


if __name__ == "__main__":
    unittest.main()
