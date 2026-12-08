#!/usr/bin/env python3
"""Exercise native startup while the saved-conversation database has a writer."""

import argparse
from contextlib import ExitStack, closing
from datetime import datetime, timezone
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile

from dpi_smoke import (HeadlessSway, LOGICAL, PROBE, capture_png, main_surface_ids,
                       protocol_evidence, require, stop_group, tree_windows)

CHAT = "Silver lantern history"
DRAFT = "Golden compass draft"


def seed(path):
    stamp = datetime.now(timezone.utc).replace(microsecond=0)
    seconds = int(stamp.timestamp())
    with closing(sqlite3.connect(path)) as db, db:
        db.create_function("server_nanoseconds", 1, lambda _: 0, deterministic=True)
        db.execute("INSERT OR REPLACE INTO buffers(id,server,target,title,kind,draft) "
                   "VALUES ('Cache/#archive','Cache','#archive','#archive','channel',?)", (DRAFT,))
        db.execute("INSERT OR REPLACE INTO meta VALUES ('active_buffer','Cache/#archive')")
        db.execute("INSERT INTO messages(buffer,id,nick,text,time,reply,label,timestamp,received_at,"
                   "sort_time,own,pending,deleted,mention,action,presence,tie_order) "
                   "VALUES ('Cache/#archive','retained','Alice',?,?,'','',?,?,?,0,0,0,0,0,0,1)",
                   (CHAT, stamp.isoformat().replace("+00:00", "Z"), seconds, seconds, seconds))


def exercise(binary):
    with tempfile.TemporaryDirectory(prefix="blastirc-startup-") as temporary, ExitStack() as cleanup:
        tmp = Path(temporary)
        env = dict(os.environ, LIBGL_ALWAYS_SOFTWARE="1", SDL_AUDIODRIVER="dummy", TZ="UTC")
        for key in ("HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME"):
            path = tmp / key.lower()
            path.mkdir(mode=0o700)
            env[key] = str(path)
        if fontconfig := env.get("BLASTIRC_SCREENSHOT_FONTCONFIG"):
            env["FONTCONFIG_FILE"] = fontconfig
            for key in ("FONTCONFIG_PATH", "FONTCONFIG_SYSROOT"):
                env.pop(key, None)
        config = Path(env["XDG_CONFIG_HOME"]) / "blastirc"
        config.mkdir(mode=0o700)
        profile = config / "config.toml"
        profile.write_text('''schema_version = 1
[[server]]
name = "Cache"
address = "127.0.0.1"
tls = false
soju_enabled = false
''')
        profile.chmod(0o600)
        sway = cleanup.enter_context(HeadlessSway(
            tmp / "wayland", tmp, env, outputs=(("HEADLESS-1", *LOGICAL, 0, 0, 1),)))
        command = [str(binary)]
        subprocess.run([*command, "--frames", "1"], env=sway.env, check=True, timeout=sway.timeout)
        settings = config / "settings.toml"
        settings.write_text('[appearance]\nscale = 1.15\nreduced_motion = true\n'
                            'theme_source = "builtin"\n[workspace]\nnative_navigation_mode = "hidden"\n')
        settings.chmod(0o600)
        database = Path(env["XDG_DATA_HOME"]) / "blastirc/state.sqlite3"
        seed(database)

        log = tmp / "client.stderr.log"
        words = ""
        try:
            with closing(sqlite3.connect(database)) as gate, log.open("wb") as stderr:
                gate.execute("BEGIN IMMEDIATE")
                client = subprocess.Popen(command, env=sway.env | {"WAYLAND_DEBUG": "client"},
                                          stderr=stderr, start_new_session=True)
                cleanup.callback(stop_group, client)

                def alive():
                    require(client.poll() is None, f"BlastIRC exited {client.returncode} during startup")

                def window():
                    alive()
                    for node, _ in tree_windows(sway.ipc("get_tree")):
                        if node["pid"] == client.pid:
                            require(node.get("shell") == "xdg_shell" and
                                    node.get("app_id") == "io.github.trevarj.blastirc",
                                    f"not the native BlastIRC window: {node}")
                            return node

                def renders(*expected):
                    nonlocal words
                    alive()
                    image = tmp / "frame.png"
                    capture_png(sway.env, image, scale=1, expected_pixels=PROBE, output="HEADLESS-1")
                    words = screenshot_words(image)
                    return all(phrase.casefold() in words for phrase in expected)

                def screenshot_words(image):
                    text = subprocess.check_output(["tesseract", str(image), "stdout", "--psm", "11"],
                                                   text=True, stderr=subprocess.DEVNULL, timeout=sway.timeout)
                    return " ".join(text.casefold().split())

                sway.until("loading toplevel while SQLite is locked", window)
                ids = main_surface_ids(log)
                marker = log.stat().st_size
                sway.ipc("command", f"output HEADLESS-1 mode --custom {PROBE[0]}x{PROBE[1]}@60Hz")
                sway.until("loading surface resize ack and new buffer while SQLite is locked",
                           lambda: protocol_evidence(log, ids, marker, PROBE, 1))
                loading_frame = tmp / "loading.png"
                capture_png(sway.env, loading_frame, scale=1, expected_pixels=PROBE, output="HEADLESS-1")
                gate.rollback()
                words = screenshot_words(loading_frame)
                require("loading saved conversations" in words, "loading text was not painted")
                sway.until("cached conversation and unsent draft in rendered window", lambda: renders(CHAT, DRAFT))
        except RuntimeError as error:
            trace = log.read_text(errors="replace").splitlines()
            tail = [line for line in trace if "xdg_" in line and "configure(" in line][-16:]
            tail += trace[-10:]
            raise RuntimeError(f"{error}\nLast rendered text: {words!r}\n" + "\n".join(tail)) from None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", type=Path, default=Path("build-native/blastirc"))
    args = parser.parse_args()
    binary = args.binary.resolve()
    for executable in ("sway", "swaymsg", "grim", "tesseract", str(binary)):
        if not shutil.which(executable):
            parser.error(f"{executable!r} is missing; build BlastIRC and invoke inside nix develop .#smoke")
    exercise(binary)
    print("Native startup rendered and resized under the SQLite writer lock, then restored chat and draft.")


if __name__ == "__main__":
    main()
