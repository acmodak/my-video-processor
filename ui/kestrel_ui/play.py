# SPDX-License-Identifier: GPL-3.0-or-later
"""kestrel-play: play one file on the Kestrel engine and wait until it is done.

Made for Kodi's external-player hook (see docs/kodi.md): Kodi starts
`kestrel-play "<file>"`, hides itself, and comes back when this exits.

- Resumes where the film was stopped last time (unless --resume no).
- Saves the position when stopped (Ctrl-C / SIGTERM / the remote's stop key,
  which the engine reports as the input going idle).
- Puts the engine back to its home input on exit (input.home): auto (Kodi's
  menus when Kodi is connected to Kestrel, else black), idle (black screen, so
  a Kodi window on the desktop shows again) or kodi (Kodi's menus shown
  through Kestrel, docs/kodi.md "Kodi inside Kestrel").
"""

import argparse
import json
import os
import signal
import sys
import time

from .engine_client import EngineClient, EngineError

RESUME_MIN = 60.0        # don't offer to resume in the first minute...
RESUME_MAX_SHARE = 0.95  # ...or in the end credits


class ResumeStore:
    def __init__(self, path):
        self.path = path

    def _load(self):
        try:
            with open(self.path) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def get(self, key):
        return self._load().get(key)

    def put(self, key, position):
        data = self._load()
        if position is None:
            data.pop(key, None)
        else:
            data[key] = round(position, 2)
        os.makedirs(os.path.dirname(self.path) or ".", exist_ok=True)
        tmp = self.path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(data, f, indent=1)
        os.replace(tmp, self.path)


def home_input(engine):
    """What the screen goes back to after the film, for engines without the
    'home' command: 'idle' or 'kodi' ('auto' counts as idle there)."""
    try:
        home = engine.call("get_settings")["settings"]["input"].get("home", "idle")
    except (EngineError, KeyError, TypeError):
        return "idle"
    return home if home in ("idle", "kodi") else "idle"


def go_home(engine, fallback):
    """Ask the engine to go back to its home input (input.home; auto = Kodi's
    menus when Kodi is connected). Older engines: set the input ourselves."""
    try:
        r = engine.call("home")
        if isinstance(r, dict) and r.get("ok"):
            return
    except EngineError:
        pass
    engine.call("set_settings", patch={"input": {"source": fallback}})


def play(engine, path, store, resume="auto", poll=0.25, timeout=15.0, out=sys.stderr):
    """Returns the final state: 'ended', 'stopped' or 'error'."""
    path = os.path.abspath(path)
    home = home_input(engine)
    engine.call("set_settings", patch={"input": {"source": "file", "path": path, "loop": False}})

    # Wait for the engine to open it.
    t0 = time.time()
    pb = {}
    while time.time() - t0 < timeout:
        pb = engine.call("status")["status"]["playback"]
        if pb.get("path") == path and pb.get("state") in ("playing", "paused"):
            break
        time.sleep(poll)
    else:
        print(f"kestrel-play: engine did not start {path}", file=out)
        return "error"

    saved = store.get(path)
    dur = pb.get("duration") or 0
    if resume != "no" and saved and saved >= RESUME_MIN and (not dur or saved < dur * RESUME_MAX_SHARE):
        engine.call("seek", to=saved)
        print(f"kestrel-play: resuming at {int(saved // 60)}:{int(saved % 60):02d}", file=out)

    stopping = {"flag": False}

    def on_signal(*_):
        stopping["flag"] = True

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    position, state = pb.get("position", 0), "stopped"
    while not stopping["flag"]:
        time.sleep(poll)
        try:
            pb = engine.call("status")["status"]["playback"]
        except EngineError:
            state = "error"
            break
        if pb.get("path") != path or pb.get("state") in ("idle", "menu"):
            break  # stopped from the remote / UI, or another film started
        position = pb.get("position", position)
        if pb.get("state") == "ended":
            state = "ended"
            break

    store.put(path, None if state == "ended" else position)
    try:
        if engine.call("status")["status"]["playback"].get("path") in (path, ""):
            go_home(engine, home)
    except EngineError:
        pass
    return state


def main():
    ap = argparse.ArgumentParser(prog="kestrel-play", description="Play a file on Kestrel (for Kodi)")
    ap.add_argument("file")
    ap.add_argument("--socket", default="/run/kestrel/kestreld.sock")
    ap.add_argument("--resume", choices=("auto", "no"), default="auto")
    ap.add_argument("--state", default=os.environ.get("KESTREL_RESUME", "/var/lib/kestrel/resume.json"))
    a = ap.parse_args()
    try:
        state = play(EngineClient(a.socket, timeout=5.0), a.file, ResumeStore(a.state), a.resume)
    except EngineError as e:
        print(f"kestrel-play: {e}", file=sys.stderr)
        return 1
    return 0 if state in ("ended", "stopped") else 1


if __name__ == "__main__":
    sys.exit(main())
