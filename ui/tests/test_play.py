# SPDX-License-Identifier: GPL-3.0-or-later
"""kestrel-play against a simulated engine."""

import os
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from kestrel_ui.play import ResumeStore, play  # noqa: E402


class SimEngine:
    """Plays a 'film' of `duration` seconds, `speed` times faster than real time."""

    def __init__(self, duration=600.0, speed=200.0, home=None, kodi_connected=False, home_cmd=True):
        self.duration, self.speed, self.home = duration, speed, home
        self.kodi_connected, self.home_cmd = kodi_connected, home_cmd
        self.path, self.state, self.pos = "", "idle", 0.0
        self.calls = []
        self.lock = threading.Lock()
        self.t = time.time()

    def _advance(self):
        now = time.time()
        if self.state == "playing":
            self.pos += (now - self.t) * self.speed
            if self.pos >= self.duration:
                self.pos, self.state = self.duration, "ended"
        self.t = now

    def call(self, cmd, **a):
        with self.lock:
            self._advance()
            self.calls.append((cmd, a))
            if cmd == "set_settings":
                inp = a["patch"]["input"]
                if inp["source"] == "file":
                    self.path, self.state, self.pos = inp["path"], "playing", 0.0
                elif inp["source"] == "kodi":
                    self.path, self.state = "", "menu"
                else:
                    self.path, self.state = "", "idle"
                return {"ok": True}
            if cmd == "home" and self.home_cmd:  # the engine resolves input.home
                h = self.home or "auto"
                if h == "kodi" or (h == "auto" and self.kodi_connected):
                    self.path, self.state = "", "menu"
                    return {"ok": True, "source": "kodi"}
                self.path, self.state = "", "idle"
                return {"ok": True, "source": "idle"}
            if cmd == "seek":
                self.pos = a["to"]
                return {"ok": True}
            if cmd == "get_settings" and self.home is not None:
                return {"ok": True, "settings": {"input": {"home": self.home}}}
            if cmd == "status":
                return {"ok": True, "status": {"playback": {
                    "state": self.state, "path": self.path, "position": self.pos, "duration": self.duration}}}
        return {"ok": False}


class PlayTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.store = ResumeStore(os.path.join(self.tmp.name, "resume.json"))
        self.film = os.path.join(self.tmp.name, "film.mkv")

    def tearDown(self):
        self.tmp.cleanup()

    def test_plays_to_the_end_and_clears_resume(self):
        self.store.put(self.film, 30.0)  # too early to resume
        e = SimEngine(duration=60, speed=600)
        self.assertEqual(play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w")), "ended")
        self.assertIsNone(self.store.get(self.film))
        self.assertFalse(any(c == "seek" for c, _ in e.calls))
        self.assertEqual(e.calls[-1][0], "home")  # the engine goes back to its home input
        self.assertEqual(e.state, "idle")  # no Kodi connected: black, a Kodi window on the desktop shows again

    def test_returns_to_kodi_when_kodi_is_home(self):
        e = SimEngine(duration=60, speed=600, home="kodi")
        self.assertEqual(play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w")), "ended")
        self.assertEqual(e.calls[-1][0], "home")  # the engine goes home itself
        self.assertEqual(e.state, "menu")  # Kodi's menus through Kestrel

    def test_auto_home_goes_to_kodi_when_connected(self):
        e = SimEngine(duration=60, speed=600, home="auto", kodi_connected=True)
        play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w"))
        self.assertEqual(e.state, "menu")
        e = SimEngine(duration=60, speed=600, home="auto", kodi_connected=False)
        play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w"))
        self.assertEqual(e.state, "idle")

    def test_older_engine_without_home_command(self):
        e = SimEngine(duration=60, speed=600, home="kodi", home_cmd=False)
        play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w"))
        self.assertEqual(e.calls[-1][1]["patch"]["input"]["source"], "kodi")

    def test_stop_key_back_to_kodi_ends_play(self):
        e = SimEngine(duration=7200, speed=600, home="kodi")

        def stop_later():
            time.sleep(0.3)
            e.call("set_settings", patch={"input": {"source": "kodi"}})  # engine's stop key with home = kodi

        threading.Thread(target=stop_later).start()
        self.assertEqual(play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w")), "stopped")
        self.assertIsNotNone(self.store.get(self.film))

    def test_stop_saves_position_and_resumes_next_time(self):
        e = SimEngine(duration=7200, speed=600)

        def stop_later():
            time.sleep(0.5)
            e.call("set_settings", patch={"input": {"source": "idle"}})  # stop key on the remote

        threading.Thread(target=stop_later).start()
        self.assertEqual(play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w")), "stopped")
        saved = self.store.get(self.film)
        self.assertGreater(saved, 60)

        e2 = SimEngine(duration=7200, speed=0.0)
        threading.Timer(0.3, lambda: e2.call("set_settings", patch={"input": {"source": "idle"}})).start()
        play(e2, self.film, self.store, poll=0.01, out=open(os.devnull, "w"))
        seeks = [a["to"] for c, a in e2.calls if c == "seek"]
        self.assertEqual(seeks, [saved])

    def test_no_resume_in_credits(self):
        self.store.put(self.film, 6990.0)  # 97 % of the film
        e = SimEngine(duration=7200, speed=0.0)
        threading.Timer(0.2, lambda: e.call("set_settings", patch={"input": {"source": "idle"}})).start()
        play(e, self.film, self.store, poll=0.01, out=open(os.devnull, "w"))
        self.assertFalse(any(c == "seek" for c, _ in e.calls))


if __name__ == "__main__":
    unittest.main()
