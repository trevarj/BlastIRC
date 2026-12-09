#!/usr/bin/env python3
"""Exercise profile-scoped URI forwarding and native idle subscription on private Sway."""

import argparse
from pathlib import Path
import re
import select
import socket
import subprocess
import tempfile

from dpi_smoke import HeadlessSway, require, stop_group


def exercise(binary):
    with tempfile.TemporaryDirectory(prefix="blastirc-desktop-") as temporary:
        root = Path(temporary)
        first, second = root / "one", root / "two"
        prefs = first / "config" / "blastirc" / "settings.toml"
        prefs.parent.mkdir(parents=True)
        prefs.write_text("schema_version = 1\n[desktop]\nidle_away_minutes = 1\n")
        default = root / "default"
        sway = HeadlessSway(root / "run", root / "artifacts", timeout=8)
        sway.env.update(XDG_CONFIG_HOME=str(root / "compositor" / "config"),
                        XDG_DATA_HOME=str(root / "compositor" / "data"),
                        XDG_CACHE_HOME=str(root / "compositor" / "cache"),
                        LIBGL_ALWAYS_SOFTWARE="1")
        with sway, socket.socket() as irc, (root / "wayland.log").open("w") as log:
            irc.bind(("127.0.0.1", 0))
            irc.listen()
            uri = f"irc://127.0.0.1:{irc.getsockname()[1]}/%23test"
            env = dict(sway.env, WAYLAND_DEBUG="client",
                       XDG_CONFIG_HOME=str(default / "config"),
                       XDG_DATA_HOME=str(default / "data"),
                       XDG_CACHE_HOME=str(default / "cache"))
            client = subprocess.Popen([binary, "--profile-dir", str(first), uri], env=env,
                                      stderr=log, stdout=log, start_new_session=True)
            trace = lambda: Path(log.name).read_text(errors="replace")
            try:
                sway.until("one-minute idle notification", lambda: re.search(
                    r"ext_idle_notifier_v1[@#]\d+\.get_idle_notification\(.*60000, wl_seat",
                    trace()))
                alias = root / "alias"
                alias.symlink_to(first, target_is_directory=True)
                forward = subprocess.run([binary, "--profile-dir", str(alias), uri],
                                         env=dict(env, WAYLAND_DISPLAY="no-such-display"),
                                         timeout=3, capture_output=True, text=True)
                require(forward.returncode == 0, f"same profile did not forward: {forward.stderr}")
                different = subprocess.run([binary, "--profile-dir", str(second), "--frames", "8"],
                                           env=env, timeout=8, capture_output=True, text=True)
                require(different.returncode == 0, f"second profile failed: {different.stderr}")
                require(".get_idle_notification(" not in different.stderr,
                        "disabled idle detection subscribed to the compositor")
                for profile in (first, second):
                    database = profile / "data" / "blastirc" / "state.sqlite3"
                    require(database.is_file(), f"no storage for independent profile {profile}")
                require(not any((default / part / "blastirc").exists()
                                for part in ("config", "data", "cache")),
                        "portable instance wrote into the default BlastIRC profile")
                require(not select.select([irc], [], [], 0.1)[0],
                        "a plaintext URL reached IRC without user consent")
                require(client.poll() is None, "primary stopped during second profile startup")
            finally:
                stop_group(client)
            require(re.search(r"ext_idle_notification_v1[@#]\d+\.destroy\(", trace()),
                    "idle notification was not destroyed at shutdown")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, nargs="?", default=Path("build-native/blastirc"))
    exercise(str(parser.parse_args().binary.resolve()))
    print("Desktop smoke: separate portable stores, same-profile forwarding, and Wayland idle lifecycle")


if __name__ == "__main__":
    main()
