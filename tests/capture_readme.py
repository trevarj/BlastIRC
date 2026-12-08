#!/usr/bin/env python3
"""Capture README images from BlastIRC with a private Wayland and IRC fixture."""
import argparse
from contextlib import ExitStack, closing
from dataclasses import asdict, dataclass
from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import re
from shutil import copyfile
import socketserver
import sqlite3
import subprocess
import tempfile
from threading import Thread

from dpi_smoke import HeadlessSway, capture_png, require, stop_group, tree_windows
import gui_smoke as gui

ROOT = Path(__file__).resolve().parents[1]
SIZE = (1440, 900)
DPR = 1.25
NETWORK = "Moonbase"
NICK = "sol"
CHANNEL = "#observatory"
QUERY = "nova"
CHATS = (CHANNEL, "#mission-control", "#hardware", "#off-topic", QUERY, "mira", "orbitbot")
LONG_NICK = "LunarEphemerisCartographer"
MATRIX_HEIGHT = 1080
MATRIX_WIDTHS = (1440, 720)


@dataclass(frozen=True)
class Study:
    name: str
    ui_font: str = "Geist"
    message_font: str = "Inter"
    channel_layout: str = "stacked"
    dm_layout: str = "bubbles"
    baseline: bool = False
    ui_scale: float = 1.0
    message_scale: float = 1.0
    avatars: bool = True
    wrap_columns: int = 80
    note: str = ""


README = Study("readme", "Iosevka", "Iosevka", message_scale=1.05)
STUDIES = (
    Study("original-system-sans", "", "", baseline=True,
          note="Original layout; both generic sans faces resolve to DejaVu Sans."),
    Study("original-geist-inter", baseline=True, note="Original layout with the revised fonts."),
    Study("refined-geist-inter", "", "", note="Refined layout using the shipped Geist and Inter defaults."),
    Study("refined-geist-jetbrains-mono", message_font="JetBrains Mono"),
    Study("operator-study", "IBM Plex Sans", "IBM Plex Sans", "irc", "irc", avatars=False,
          note="Approximate Operator font/layout study using the existing IRC (Columns) layout."),
    Study("reading-room-study", "Source Sans 3", "Source Serif 4", dm_layout="stacked",
          message_scale=1.06, wrap_columns=66,
          note="Approximate Reading Room font/layout study using the existing Stacked layout."),
    Study("refined-message-200", message_scale=2.0),
    Study("refined-ui-200", ui_scale=2.0),
)


class DemoIRC(socketserver.StreamRequestHandler):
    def send(self, line):
        self.wfile.write((line + "\r\n").encode())

    def join(self, channel):
        self.send(f":{NICK}!demo@localhost JOIN :{channel}")
        self.send(f":irc.demo 332 {NICK} {channel} :Night sky sketches and telescope projects")
        extra = f" {LONG_NICK}" if getattr(self.server, "typography", False) else ""
        self.send(f":irc.demo 353 {NICK} = {channel} :@nova +mira {NICK} orbitbot{extra}")
        self.send(f":irc.demo 366 {NICK} {channel} :End of names")

    def handle(self):
        for raw in self.rfile:
            command, _, args = raw.decode().strip().partition(" ")
            if command == "CAP" and args.startswith("LS"):
                self.send(":irc.demo CAP * LS :message-tags server-time")
            elif command == "CAP" and args.startswith("REQ"):
                self.send(f":irc.demo CAP {NICK} ACK :{args[4:].lstrip(':')}")
            elif command == "CAP" and args == "END":
                self.send(f":irc.demo 001 {NICK} :Welcome to Moonbase")
                self.send(f":irc.demo 005 {NICK} CHANTYPES=# PREFIX=(ov)@+ CASEMAPPING=rfc1459 :supported")
                self.send(f":irc.demo 376 {NICK} :End of MOTD")
            elif command == "JOIN":
                for channel in args.split(","):
                    self.join(channel)
            elif command == "PING":
                self.send(f":irc.demo PONG irc.demo :{args.lstrip(':')}")


def seed(database, typography=False):
    # The app creates and migrates its own database before synthetic rows are added.
    with closing(sqlite3.connect(database)) as db, db:
        db.create_function("server_nanoseconds", 1, lambda _: 0, deterministic=True)
        for target in CHATS:
            kind = "channel" if target.startswith("#") else "query"
            db.execute("INSERT OR REPLACE INTO buffers(id,server,target,title,kind) VALUES (?,?,?,?,?)",
                       (f"{NETWORK}/{target}", NETWORK, target, target, kind))
        db.execute("INSERT OR REPLACE INTO meta VALUES ('active_buffer',?)", (f"{NETWORK}/{CHANNEL}",))
        base = datetime(2026, 10, 8, 21, 14, tzinfo=timezone.utc)
        conversations = {
            CHANNEL: (
                ("map", "nova", 2, "First light! The new mount tracked Saturn for twenty minutes.", "", ""),
                ("rings", "nova", 15, "I could pick out the rings before the clouds came in.", "", ""),
                ("test", "mira", 35, "I’ll bring the wide-angle lens next time.", "", ""),
                ("calibrate", NICK, 62, "The calibration notes are ready for the next run.", "", ""),
                ("sky", "orbitbot", 78, "Forecast: clear skies after 22:00 local time.", "", ""),
                ("mention", "nova", 122, "sol: want to run the rooftop session on Friday?", "", "🔭"),
                ("confirm", NICK, 145, "Count me in. I’ll bring a thermos.", "", ""),
            ),
            QUERY: (
                ("poster", "nova", 3, "I finished the poster for Friday’s stargazing session.", "", "✨"),
                ("palette", "nova", 26, "Midnight blue with a little silver for the star trails.", "", ""),
                ("reply", NICK, 65, "That sounds perfect. Can you send a print-ready copy?", "poster", ""),
                ("print", "nova", 124, "Absolutely. I’ll bring a few extras for the sign-in table.", "", ""),
            ),
            "#mission-control": (
                ("schedule", "mira", 150, "The rooftop is reserved for Friday.", "", ""),
                ("weather", "orbitbot", 164, "Wind should stay below ten knots.", "", ""),
                ("station", "nova", 169, "I’ll set up by the west railing.", "", ""),
                ("checklist", "mira", 195, "The battery checklist is ready.", "", ""),
            ),
            "#hardware": (
                ("washer", "nova", 173, "The new washer fits the tripod plate.", "", ""),
                ("wrench", "mira", 199, "I left the wrench in the blue case.", "", ""),
            ),
            "mira": (("lens", "mira", 200, "The wide-angle lens is packed.", "", ""),),
        }
        if typography:
            channel = conversations[CHANNEL]
            conversations[CHANNEL] = (
                ("map", LONG_NICK, 2,
                 "First light! 🔭 The new mount tracked Saturn for twenty minutes while we logged "
                 "focus drift, sketched the division in the rings, and timed the pass over the western "
                 "railing. Before Friday we should recheck the balance with the heavier camera and "
                 "put a cloth over the bright power indicator.", "", ""),
                *channel[1:-1],
                ("mention-two", "mira", 135,
                 "sol: the calibration card is by the spare batteries; grab it on the way upstairs.", "", ""),
                ("confirm", NICK, 145,
                 "Count me in. I’ll bring a thermos and print the map with the new alignment marks "
                 "so the next team can repeat the setup without moving the tripod.", "map", ""),
            )
            dm = conversations[QUERY]
            conversations[QUERY] = (
                ("poster", QUERY, 3,
                 "I finished the poster for Friday’s stargazing session. ✨ I moved the schedule "
                 "above the map so people can find it quickly, added a short note about the red "
                 "flashlights, and left a blank corner for the weather update. I’ll pin a copy by "
                 "the elevator and put another one at the top of the roof stairs.", "", "✨"),
                dm[1],
                ("reply", NICK, 65,
                 "That sounds perfect. Can you send a print-ready copy? I’d like to check that "
                 "the labels are readable from the sign-in table even if the hall lights are dim.",
                 "poster", ""),
                dm[-1],
            )
            control = conversations["#mission-control"]
            conversations["#mission-control"] = (
                ("mention-control", "mira", 150, "sol: the rooftop is reserved for Friday.", "", ""),
                *control[1:],
            )
        for target, rows in conversations.items():
            buffer = f"{NETWORK}/{target}"
            for key, author, seconds, text, reply, reaction in rows:
                instant = base + timedelta(seconds=seconds)
                stamp = int(instant.timestamp())
                seq = db.execute(
                    "INSERT INTO messages(buffer,id,nick,text,time,reply,label,timestamp,received_at,"
                    "sort_time,own,pending,deleted,mention,action,presence) VALUES (?,?,?,?,?,?,?,?,?,?,?,0,0,?,0,0)",
                    (buffer, key, author, text, instant.strftime("%Y-%m-%dT%H:%M:%SZ"), reply, "", stamp,
                     stamp, stamp, author == NICK, key.startswith("mention")),
                ).lastrowid
                if reaction:
                    db.executemany("INSERT INTO reactions(message,emoji,nick,ordinal) VALUES (?,?,?,?)",
                                   [(seq, reaction, nick, order) for order, nick in enumerate((NICK, "mira"))])
            db.execute("INSERT INTO history_state VALUES (?,?,'',?,'',1)", (buffer, rows[0][0], rows[-1][0]))


def capture_env(tmp):
    env = dict(os.environ, LIBGL_ALWAYS_SOFTWARE="1", SDL_AUDIODRIVER="dummy", TZ="UTC", LC_ALL="C.UTF-8")
    for key, directory in (("HOME", "home"), ("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"),
                           ("XDG_STATE_HOME", "state"), ("XDG_CACHE_HOME", "cache")):
        (tmp / directory).mkdir(mode=0o700)
        env[key] = str(tmp / directory)
    if fontconfig := env.get("BLASTIRC_SCREENSHOT_FONTCONFIG"):
        env["FONTCONFIG_FILE"] = fontconfig
        for variable in ("FONTCONFIG_PATH", "FONTCONFIG_SYSROOT"):
            env.pop(variable, None)
    return env


def check_fonts(parser, typography):
    required = ({"sans-serif": "DejaVu Sans", "Noto Color Emoji": "Noto Color Emoji"}
                if typography else {})
    for study in STUDIES if typography else (README,):
        for family in (study.ui_font, study.message_font):
            if family:
                required[family] = family
    with tempfile.TemporaryDirectory(prefix="blastirc-fonts-") as directory:
        env = capture_env(Path(directory))
        for family, expected in required.items():
            resolved = subprocess.check_output(["fc-match", "-f", "%{family}", family],
                                               env=env, text=True, timeout=5).split(",")
            if expected not in (name.strip() for name in resolved):
                parser.error(f"{family} must resolve to {expected}, got {', '.join(resolved)}; "
                             "run the capture with nix develop .#smoke")


def capture_session(binary, output, study, *, size=SIZE, dpr=DPR):
    typography = study != README
    logical = tuple(round(dimension / dpr) for dimension in size)
    command = [binary, "--size", f"{logical[0]}x{logical[1]}"] if typography else [binary]
    with ExitStack() as cleanup:
        tmp = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix="blastirc-readme-")))
        env = capture_env(tmp)
        config = tmp / "config/blastirc"
        config.mkdir(mode=0o700)
        server = cleanup.enter_context(socketserver.ThreadingTCPServer(("127.0.0.1", 0), DemoIRC))
        server.typography = typography
        server.daemon_threads = True
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        cleanup.callback(server.shutdown)
        profile = config / "config.toml"
        profile.write_text(f'''schema_version = 1
[[identity]]
name = "demo"
nick = "{NICK}"
username = "demo"
realname = "Synthetic screenshot profile"
[[server]]
name = "{NETWORK}"
address = "127.0.0.1"
port = {server.server_address[1]}
tls = false
identity = "demo"
channels = {json.dumps([target for target in CHATS if target.startswith('#')])}
''')
        profile.chmod(0o600)
        settings = config / "settings.toml"
        preview_settings = f'''friends = ["nova"]
[appearance]
scale = {study.ui_scale}
message_scale = {study.message_scale}
ui_font = {json.dumps(study.ui_font)}
message_font = {json.dumps(study.message_font)}
avatars = {json.dumps(study.avatars)}
message_wrap_columns = {study.wrap_columns}
avatar_style = "sprite"
reduced_motion = true
theme_source = "builtin"
[history]
retention_days = 0
[presentation]
channel_message_layout = "{study.channel_layout}"
direct_message_layout = "{study.dm_layout}"
pinned_buffers = ["{NETWORK}/{CHANNEL}"]
[workspace]
native_navigation_mode = "expanded"
native_server_rail_visible = "true"
people_mode = "compact"
'''
        settings.write_text(preview_settings)
        settings.chmod(0o600)
        sway = cleanup.enter_context(HeadlessSway(tmp / "runtime", tmp / "compositor", env,
                                     outputs=(("HEADLESS-1", *size, 0, 0, dpr),)))
        gui.SESSION = sway
        seat = cleanup.enter_context(gui.VirtualSeat(Path(sway.env["XDG_RUNTIME_DIR"]) / sway.env["WAYLAND_DISPLAY"]))
        if typography:
            screen = next(item for item in sway.ipc("get_outputs") if item["name"] == "HEADLESS-1")
            rect = screen["rect"]
            require(screen["scale"] == dpr and (rect["x"], rect["y"], rect["width"], rect["height"]) ==
                    (0, 0, *logical), f"{study.name}: unexpected Wayland output: {screen}")
        subprocess.run([*command, "--frames", "1"], env=sway.env, check=True, stdout=subprocess.DEVNULL,
                       timeout=15)
        database = tmp / "data/blastirc/state.sqlite3"
        seed(database, typography)

        def start(client_cleanup):
            settings.write_text(preview_settings)
            log = client_cleanup.enter_context((tmp / "client.log").open("wb"))
            client = subprocess.Popen(command, env=sway.env, stdout=log, stderr=log, start_new_session=True)
            client_cleanup.callback(stop_group, client)

            def window_ready():
                if client.poll() is not None:
                    tail = (tmp / "client.log").read_text(errors="replace")[-4096:]
                    raise RuntimeError(f"{study.name}: BlastIRC exited: {tail}")
                for node, display in tree_windows(sway.ipc("get_tree")):
                    if node.get("pid") != client.pid:
                        continue
                    if not typography:
                        return True
                    require(node.get("shell") == "xdg_shell", f"{study.name}: not a native Wayland client")
                    outer, content = node["rect"], node["window_rect"]
                    return (display == "HEADLESS-1" and node.get("visible")
                            and (outer["x"], outer["y"], outer["width"], outer["height"]) == (0, 0, *logical)
                            and (content["width"], content["height"]) == logical)
                return False

            sway.until(f"{study.name}: demo window at {logical}", window_ready)
            seat.move(logical[0] // 2, 1, *logical)

        def capture(name, *expected_text):
            screenshot = tmp / name
            words = ""

            def ready():
                nonlocal words
                capture_png(sway.env, screenshot, scale=dpr, expected_pixels=size, output="HEADLESS-1")
                text = subprocess.check_output(["tesseract", str(screenshot), "stdout", "--psm", "11"],
                                               stderr=subprocess.DEVNULL, text=True, timeout=8)
                words = re.sub(r"\s+", " ", text).casefold()
                return all(re.search(r"(?<!\w)" + re.escape(probe.casefold()) + r"(?!\w)", words)
                           for probe in expected_text)

            try:
                sway.until(name + " fixture text", ready)
            except RuntimeError as error:
                raise RuntimeError(f"{error}; rendered text: {words}") from error

        if typography:
            names = []
            edge = 2.0 in (study.ui_scale, study.message_scale)
            for label, target, probes in (("channel", CHANNEL, ("rooftop", "upstairs", "thermos")),
                                          ("dm", QUERY, ("stargazing", "extras"))):
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute("UPDATE meta SET value=? WHERE key='active_buffer'", (f"{NETWORK}/{target}",))
                name = f"{study.name}-{logical[0]}x{logical[1]}-{label}.png"
                with ExitStack() as client_cleanup:
                    start(client_cleanup)
                    capture(name, *(probes[-1:] if edge else probes))
                    if label == "dm" and logical[0] == 1440 and study.name == "refined-geist-inter":
                        fonts = f"{study.name}-{logical[0]}x{logical[1]}-fonts.png"
                        gui.key("ctrl+comma")
                        capture(fonts, "Settings")
                        gui.key("ctrl+f")
                        gui.type_text("message font family")
                        gui.key("Return")
                        capture(fonts, "Message typography", "JetBrains Mono", "Message font family")
                        names.append(fonts)
                names.append(name)
        else:
            start(cleanup)
            names = ("screenshot.png", "screenshot-chats.png", "screenshot-dm.png")
            capture(names[0], "First light", "rooftop session", "Online")
            gui.key("ctrl+x", "b")
            capture(names[1], "Chats", "mission-control", "observatory")
            gui.type_text(QUERY)
            gui.key("Return")
            capture(names[2], "poster", "midnight blue", "sign-in")
        output.mkdir(parents=True, exist_ok=True)
        for name in names:
            copyfile(tmp / name, output / name)
            print(output / name)
        return names


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=ROOT / "build-native/blastirc")
    parser.add_argument("--output", type=Path, help="destination (assets; with --typography, output/typography)")
    parser.add_argument("--typography", action="store_true", help="capture the native Moonbase typography matrix")
    parser.add_argument("--baseline-binary", type=Path, help="pre-change BlastIRC binary required by --typography")
    args = parser.parse_args()
    if args.typography != bool(args.baseline_binary):
        parser.error("--typography and --baseline-binary must be supplied together")
    binary = args.binary.resolve(strict=True)
    output = (args.output or ROOT / ("output/typography" if args.typography else "assets")).resolve()
    check_fonts(parser, args.typography)
    if not args.typography:
        capture_session(binary, output, README)
        return

    baseline = args.baseline_binary.resolve(strict=True)
    matrix = []
    for study in STUDIES:
        client = baseline if study.baseline else binary
        for width in MATRIX_WIDTHS:
            size = (width, MATRIX_HEIGHT)
            names = capture_session(client, output, study, size=size, dpr=1)
            matrix.append({**asdict(study), "logical_size": size, "wayland_scale": 1, "captures": names})
    manifest = output / "matrix.json"
    manifest.write_text(json.dumps(matrix, indent=2) + "\n")
    print(manifest)


if __name__ == "__main__":
    main()
