#!/usr/bin/env python3
"""Exercise the native tray from a private Sway, D-Bus and IRC session."""

import argparse
import ast
from contextlib import ExitStack
import ctypes as C
from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import queue
import re
from signal import SIGUSR1
import socketserver
import struct
import subprocess
import tempfile
from threading import Thread

from PIL import Image

from capture_readme import DemoIRC, NETWORK, NICK, CHANNEL
from dpi_smoke import HeadlessSway, capture_png, main_surface_ids, require, stop_group, tree_windows
from gui_smoke import VirtualSeat, native_library
from interface_refresh_smoke import _RefreshNotificationService, _notification_activation
from upload_soju_smoke import DesktopServices

WATCHER = b"org.kde.StatusNotifierWatcher"
ITEM = "org.kde.StatusNotifierItem"
ITEM_PATH = "/StatusNotifierItem"
MENU = "com.canonical.dbusmenu"
OTHER_CHANNEL = "#mission-control"
JUMP = "Jump to next mention"
SIZE = (1440, 960)
TRAY_SIZE = 64
LETTER_STROKES = ((13, 29), (22, 29), (40, 29))
LETTER_GAPS = ((26, 26), (48, 29))
LETTER_FILL = {
    0x24: {"unread": 0x78bdff, "mention": 0xff786e},
    0xf5: {"unread": 0x174ea6, "mention": 0xb4232d},
}
P, S, U = C.c_void_p, C.c_char_p, C.c_uint
Method = C.CFUNCTYPE(None, P, S, S, S, S, P, P, P)
GetProperty = C.CFUNCTYPE(P, P, S, S, S, S, P, P)
Signal = C.CFUNCTYPE(None, P, S, S, S, S, P, P)


class VTable(C.Structure):
    _fields_ = [("method", Method), ("get_property", GetProperty),
                ("set_property", P), ("padding", P * 8)]


class Watcher:
    """Export the watcher used by the private tray consumer; no Python D-Bus dependency."""

    def __init__(self, address, cleanup):
        gio = native_library("gio-2.0", "libgio-2.0.so.0")

        def bind(name, result, *args):
            function = getattr(gio, name)
            function.restype, function.argtypes = result, args
            return function

        connect = bind("g_dbus_connection_new_for_address_sync", P, S, U, P, P, P)
        close = bind("g_dbus_connection_close_sync", C.c_int, P, P, P)
        unref = bind("g_object_unref", None, P)
        # AUTHENTICATION_CLIENT | MESSAGE_BUS_CONNECTION: never use the process's host bus.
        self.connection = connect(address.encode(), 1 | 8, None, None, None)
        require(self.connection, "could not connect to the private session bus")
        cleanup.callback(unref, self.connection)
        cleanup.callback(close, self.connection, None, None)

        parse = bind("g_dbus_node_info_new_for_xml", P, S, P)
        interface = bind("g_dbus_node_info_lookup_interface", P, P, S)
        node_unref = bind("g_dbus_node_info_unref", None, P)
        register = bind("g_dbus_connection_register_object", U, P, S, P, C.POINTER(VTable), P, P, P)
        unregister = bind("g_dbus_connection_unregister_object", C.c_int, P, U)
        child = bind("g_variant_get_child_value", P, P, C.c_size_t)
        string = bind("g_variant_get_string", S, P, P)
        variant_unref = bind("g_variant_unref", None, P)
        boolean = bind("g_variant_new_boolean", P, C.c_int)
        reply = bind("g_dbus_method_invocation_return_value", None, P, P)
        self.call_sync = bind("g_dbus_connection_call_sync", P, P, S, S, S, S, P, P, U,
                              C.c_int, P, P)
        self.parse_variant = bind("g_variant_parse", P, P, S, P, P, P)
        self.take_variant = bind("g_variant_take_ref", P, P)
        self.unref_variant = variant_unref
        self.own = bind("g_bus_own_name_on_connection", U, P, S, U, P, P, P, P)
        self.unown = bind("g_bus_unown_name", None, U)
        self.iteration = bind("g_main_context_iteration", C.c_int, P, C.c_int)
        subscribe = bind("g_dbus_connection_signal_subscribe", U, P, S, S, S, S, S, U, Signal, P, P)
        unsubscribe = bind("g_dbus_connection_signal_unsubscribe", None, P, U)
        self.item = None
        self.owner = 0
        self.changes = {b"NewToolTip": 0, b"NewIcon": 0}

        @Method
        def registered(connection, sender, path, bus_interface, method, parameters, invocation, data):
            argument = child(parameters, 0)
            self.item = sender.decode(), string(argument, None).decode()
            variant_unref(argument)
            reply(invocation, None)

        @GetProperty
        def host_registered(*args):
            return boolean(True)

        @Signal
        def changed(connection, sender, path, bus_interface, signal, parameters, data):
            if self.item and sender.decode() == self.item[0]:
                self.changes[signal] += 1

        node = parse(b'''<node><interface name="org.kde.StatusNotifierWatcher">
          <method name="RegisterStatusNotifierItem"><arg type="s" direction="in"/></method>
          <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
        </interface></node>''', None)
        require(node, "invalid test watcher introspection data")
        cleanup.callback(node_unref, node)
        self.vtable = VTable(registered, host_registered)
        oid = register(self.connection, b"/StatusNotifierWatcher", interface(node, WATCHER),
                       C.byref(self.vtable), None, None, None)
        require(oid, "could not export the test watcher")
        cleanup.callback(unregister, self.connection, oid)
        self.changed = changed
        for signal in self.changes:
            subscription = subscribe(self.connection, None, ITEM.encode(), signal,
                                     ITEM_PATH.encode(), None, 0, self.changed, None, None)
            cleanup.callback(unsubscribe, self.connection, subscription)
        cleanup.callback(self.stop)
        self.start()

    def start(self):
        self.item = None
        self.owner = self.own(self.connection, WATCHER, 0, None, None, None, None)

    def stop(self):
        if self.owner:
            self.unown(self.owner)
            self.owner = 0

    def dispatch(self):
        while self.iteration(None, False):
            pass
        return self.item

    def call_item(self, method, parameters):
        args = self.parse_variant(None, parameters.encode(), None, None, None)
        require(args, f"invalid StatusNotifierItem arguments: {parameters}")
        args = self.take_variant(args)
        destination, path = self.item
        try:
            result = self.call_sync(self.connection, destination.encode(), path.encode(),
                                    ITEM.encode(), method.encode(), args, None, 0, 5000, None, None)
        finally:
            self.unref_variant(args)
        require(result, f"StatusNotifierItem.{method} failed on the watcher connection")
        self.unref_variant(result)


class TrayIRC(DemoIRC):
    def send(self, line):
        if line.startswith(":irc.demo CAP * LS :"):
            line += " draft/read-marker"
        super().send(line)

    def join(self, channel):
        super().join(channel)
        self.server.joined.put((channel, self))


def activity_smoke(binary, env, sway, watcher, server, client, windows, close, rendered_source,
                   read_all=False):
    def command(*args):
        return subprocess.check_output([binary, *args], env=env, text=True, timeout=4).strip()

    path = Path(command("--activity-path"))
    lease = Path(str(path) + ".widget")
    lease.write_text("blast-activity/1 ")
    lease.chmod(0o600)
    initial, = sway.until("initial window", windows)
    joined = dict(server.joined.get(timeout=8) for _ in range(2))
    sway.until("activity handshake", path.is_file)
    handshake = path.stat().st_mtime_ns
    session = json.loads(path.read_text())["session"]
    lease.write_text("blast-activity/1 " + session)
    sway.until("acknowledged activity lease", lambda: path.stat().st_mtime_ns != handshake)
    require(not watcher.dispatch(), "tray icon registered despite disabled setting")
    close(initial)
    joined[CHANNEL].send(f"@msgid=activity-channel :nova!n@localhost PRIVMSG {CHANNEL} :{NICK}: channel body")
    joined[CHANNEL].send(f"@msgid=activity-peer :mira!m@localhost PRIVMSG {NICK} :private body")

    def snapshot():
        raw = path.read_text()
        require("private body" not in raw and "channel body" not in raw,
                "message text escaped the private or unavailable lock guard")
        return json.loads(raw)

    sway.until("unread channel and private chat", lambda: snapshot()["total"] == 2)
    data = snapshot()
    require(data["mentions"] == 1 and not windows(), "activity restored the hidden window")
    dm = next(chat for chat in data["chats"] if chat["direct"])
    require(dm["title"] == "mira" and not dm["lines"], "missing direct chat metadata")
    if read_all:
        require(data["readAll"]["chats"] == 2, "read-all scope missed a channel or DM")
        lease.touch()
        command("--activity-action", session, "read-all")
        sway.until("native mark all acknowledgement", lambda: snapshot()["readAll"]["requestId"] == 1)
        cleared = snapshot()
        require(cleared["readAll"]["success"] and cleared["readAll"]["chats"] == 0 and
                cleared["total"] == 0 and not windows(), "mark all restored the window or left unread chats")
        command("--activity-action", session, "quit")
        require(client.wait(timeout=8) == 0 and not path.exists(), "private app did not exit")
        stopped = subprocess.run([binary, "--activity-action", session, "read-all"], env=env, timeout=4)
        require(stopped.returncode == 1 and not path.exists(), "mark all started the stopped app")
        print("Blast Activity: native Mark all as read clears channel and DM without opening or starting the app")
        return
    command("--activity-action", session, dm["id"])
    shown, = sway.until("direct activation remaps the original process", windows)
    sway.until("only the chosen DM became read",
               lambda: [chat["title"] for chat in snapshot()["chats"]] == [CHANNEL])
    rendered_source("activity-chat", "private body", "channel body")
    require(server.joined.empty(), "opening a chat issued a new join")
    lease.touch()
    close(shown)
    command("--activity-action", session, "mention")
    jumped, = sway.until("next mention remaps the window", windows)
    rendered_source("activity-mention", "channel body", "private body")
    lease.touch()
    close(jumped)
    command("--activity-action", session, "open")
    opened, = sway.until("open remaps the original process", windows)
    close(opened)
    lease.unlink()
    recovered, = sway.until("expired widget restores the window", windows)
    sway.until("retired activity feed", lambda: not path.exists())
    sway.ipc("command", f'[con_id={recovered["id"]}] kill')
    require(client.wait(timeout=6) == 0, "closing without a widget or tray did not quit")
    lease.write_text("blast-activity/1 " + session)
    lease.chmod(0o600)
    restarted = subprocess.Popen([binary], env=env, start_new_session=True)
    try:
        sway.until("new activity session", path.is_file)
        current = json.loads(path.read_text())["session"]
        require(session != current, "restart reused a prior activity session")
        lease.write_text("blast-activity/1 " + current)
        command("--activity-action", session, "quit")
        command("--activity-action", current, "quit")
        require(restarted.wait(timeout=8) == 0 and not path.exists(),
                "widget Quit did not exit and retire the snapshot")
    finally:
        stop_group(restarted)
    print("Blast Activity: tray off, private metadata, direct activation, mention, Open, lease loss, close and Quit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("build-native/blastirc"))
    parser.add_argument("--output-dir", type=Path, required=True, help="new directory for smoke artifacts")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--activity", action="store_true", help="exercise the stock widget bridge")
    mode.add_argument("--activity-read-all", action="store_true", help="exercise background Mark all as read")
    args = parser.parse_args()
    activity = args.activity or args.activity_read_all
    binary = args.binary.resolve(strict=True)
    artifacts = args.output_dir.resolve()
    artifacts.mkdir(parents=True, exist_ok=False)

    with ExitStack() as cleanup:
        tmp = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix="blastirc-tray-")))
        env = dict(os.environ, LIBGL_ALWAYS_SOFTWARE="1")
        for key, name in (("HOME", "home"), ("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"),
                          ("XDG_STATE_HOME", "state"), ("XDG_CACHE_HOME", "cache")):
            (tmp / name).mkdir(mode=0o700)
            env[key] = str(tmp / name)
        server = cleanup.enter_context(socketserver.ThreadingTCPServer(("127.0.0.1", 0), TrayIRC))
        server.daemon_threads = True
        server.joined = queue.Queue()
        Thread(target=server.serve_forever, daemon=True).start()
        cleanup.callback(server.shutdown)
        config = tmp / "config/blastirc"
        config.mkdir(mode=0o700)
        profile = config / "config.toml"
        profile.write_text(f'''schema_version = 1
[[identity]]
name = "demo"
nick = "{NICK}"
username = "demo"
realname = "Tray smoke"
[[server]]
name = "{NETWORK}"
address = "127.0.0.1"
port = {server.server_address[1]}
tls = false
identity = "demo"
channels = {json.dumps([CHANNEL, OTHER_CHANNEL])}
''')
        profile.chmod(0o600)
        if activity:
            (config / "settings.toml").write_text(
                "schema_version = 1\n[desktop]\nshow_tray_icon = false\nactivity_previews = true\n")
        sway = cleanup.enter_context(HeadlessSway(tmp / "runtime", artifacts, env,
                                     outputs=(("HEADLESS-1", *SIZE, 0, 0, 1),)))
        env = sway.env
        cleanup.enter_context(DesktopServices(env, artifacts, None, None))
        if activity:
            env["DBUS_SYSTEM_BUS_ADDRESS"] = env["DBUS_SESSION_BUS_ADDRESS"]
            cleanup.enter_context(VirtualSeat(Path(env["XDG_RUNTIME_DIR"]) / env["WAYLAND_DISPLAY"]))
        watcher = Watcher(env["DBUS_SESSION_BUS_ADDRESS"], cleanup)
        notifications = cleanup.enter_context(_RefreshNotificationService(env["DBUS_SESSION_BUS_ADDRESS"]))
        trace = artifacts / "client.log"
        log = cleanup.enter_context(trace.open("wb"))
        client = subprocess.Popen([binary], env=env | {"WAYLAND_DEBUG": "client"},
                                  stdout=log, stderr=log, start_new_session=True)
        cleanup.callback(stop_group, client)

        def windows():
            require(client.poll() is None, f"client exited {client.returncode}; see {trace}")
            result = [node for node, _ in tree_windows(sway.ipc("get_tree")) if node["pid"] == client.pid]
            require(all(node.get("shell") == "xdg_shell" for node in result), "not a native Wayland window")
            return result

        def close(window):
            sway.ipc("command", f'[con_id={window["id"]}] kill')
            sway.until("native close to unmap the window without exiting", lambda: not windows())

        def rendered_source(name, expected, *outside):
            screenshot = artifacts / f"{name}.png"
            words = ""

            def rendered():
                nonlocal words
                capture_png(env, screenshot, scale=1, expected_pixels=SIZE, output="HEADLESS-1")
                text = subprocess.check_output(["tesseract", str(screenshot), "stdout", "--psm", "11"],
                                               stderr=subprocess.DEVNULL, text=True, timeout=8)
                words = " ".join(text.casefold().split())
                return expected.casefold() in words and not any(probe.casefold() in words for probe in outside)

            try:
                sway.until(f"exact source text {expected!r} in the native transcript", rendered)
            except RuntimeError as error:
                raise RuntimeError(f"{error}; rendered text: {words}") from error

        if activity:
            return activity_smoke(binary, env, sway, watcher, server, client, windows, close,
                                  rendered_source, read_all=args.activity_read_all)

        def call(path, method, *parameters):
            return subprocess.check_output(
                ["gdbus", "call", "--session", "--dest", watcher.item[0], "--object-path", path,
                 "--method", method, "--", *parameters], env=env, text=True, timeout=5).strip()

        def property_value(name):
            return call(ITEM_PATH, "org.freedesktop.DBus.Properties.Get", ITEM, name)

        def menu_actions():
            value = property_value("Menu")
            match = re.fullmatch(r"\(<objectpath '(/[^']+)'>,\)", value)
            require(match, f"invalid StatusNotifierItem.Menu: {value}")
            path = match[1]
            layout = call(path, MENU + ".GetLayout", "0", "-1", "['label']")
            labels = re.findall(r"\((-?\d+), \{'label': <'([^']+)'>", layout)
            require({label for _, label in labels} == {"Open BlastIRC", JUMP, "Quit BlastIRC"},
                    f"expected Open, Jump and Quit in the exported menu: {layout}")
            return path, {label: item for item, label in labels}

        def jump_enabled(expected):
            path, actions = menu_actions()
            return call(path, MENU + ".GetProperty", actions[JUMP], "enabled") == f"(<{expected}>,)"

        def click(action):
            path, actions = menu_actions()
            call(path, MENU + ".Event", actions[action], "clicked", "<0>", "0")

        def tooltip(*expected):
            value = property_value("ToolTip")
            match = re.search(r", 'BlastIRC', '([^']*)'\)>,\)$", value)
            require(match, f"invalid BlastIRC tooltip: {value}")
            return match[1].split(r"\n") == list(expected)

        def icon():
            value = property_value("IconPixmap")
            match = re.fullmatch(r"\(<(\[.*\])>,\)", value)
            require(match, "expected nonempty StatusNotifierItem.IconPixmap")
            pixmaps = ast.literal_eval(match[1].replace("byte ", ""))
            require(len(pixmaps) == 1, "expected one native tray pixmap")
            width, height, pixels = pixmaps[0]
            require((width, height) == (TRAY_SIZE, TRAY_SIZE) and len(pixels) == width * height * 4,
                    f"invalid ARGB tray pixmap, got {width}x{height}")
            require(property_value("IconName") == "(<''>,)", "IconName must yield to the tray glyph")
            return bytes(pixels)

        def pixel(pixmap, x, y):
            return struct.unpack_from("!I", pixmap, 4 * (y * TRAY_SIZE + x))[0]

        def idle_shade(pixmap):
            ink = [argb & 0xffffff for argb, in struct.iter_unpack("!I", pixmap) if argb >> 24 >= 128]
            require(len(ink) > TRAY_SIZE ** 2 // 4 and len(set(ink)) == 1,
                    "expected large, flat tray glyph")
            shade = ink[0] & 255
            require(ink[0] == shade * 0x010101, "idle tray glyph must be monochrome")
            alpha = Image.frombytes("L", (TRAY_SIZE, TRAY_SIZE), pixmap[::4])
            left, top, right, bottom = alpha.point(lambda value: 255 if value >= 128 else 0).getbbox()
            require(right - left >= 56 and bottom - top >= 56, "wickless glyph must fill the tray canvas")
            require(sum(value >= 128 for value in pixmap[top * TRAY_SIZE * 4:(top + 1) * TRAY_SIZE * 4:4])
                    >= TRAY_SIZE // 3, "tray glyph must have a broad top edge, not a wick")
            require(all(pixel(pixmap, x, y) >> 24 == 0 for x, y in LETTER_STROKES),
                    "idle IRC strokes must remain transparent")
            require(all(pixel(pixmap, x, y) == 0xff000000 | ink[0] for x, y in LETTER_GAPS),
                    "idle R counter and C opening must retain solid glyph ink")
            return shade

        def check_fill(pixmap, fill):
            if fill is None:
                require(pixmap == passive_pixmap, "reading all channels did not restore the idle icon")
                return
            color = 0xff000000 | LETTER_FILL[shade][fill]
            for letter, (x, y) in zip("IRC", LETTER_STROKES):
                require(pixel(pixmap, x, y) == color, f"{fill} tray icon has the wrong {letter} fill")
            for i, ((after,), (before,)) in enumerate(zip(struct.iter_unpack("!I", pixmap),
                                                          struct.iter_unpack("!I", passive_pixmap))):
                y, x = divmod(i, TRAY_SIZE)
                if 8 <= x < 59 and 17 <= y < 44 and before >> 24 < 255:
                    continue
                require(after == before, f"{fill} tray changed non-letter ink at ({x}, {y})")

        initial, = sway.until("initial native window", windows)
        surface, _, top = main_surface_ids(trace)
        _, path = sway.until("SNI registration with the watcher", watcher.dispatch)
        require(path == ITEM_PATH, f"unexpected registered SNI path: {path}")
        require(property_value("ItemIsMenu") == "(<false>,)", "tray left click must activate the item")
        sway.until("empty BlastIRC tooltip", lambda: tooltip("No unread channels"))
        sway.until("disabled jump without unread channels", lambda: jump_enabled("false"))
        original_pixmap = passive_pixmap = icon()
        shade = idle_shade(passive_pixmap)
        require(shade == 0xf5, "expected light tray ink under the default dark palette")
        joined = dict(server.joined.get(timeout=10) for _ in range(2))
        require(set(joined) == {CHANNEL, OTHER_CHANNEL}, f"unexpected IRC joins: {list(joined)}")

        def initial_focus(focused):
            return any(node["id"] == initial["id"] and node["focused"] == focused for node in windows())

        def activate():
            watcher.call_item("Activate", "(0, 0)")

        sway.until("launch window to have focus", lambda: initial_focus(True))
        tray_token = "blastirc-smoke-tray-launch-window"
        token_pattern = _notification_activation(tray_token)
        watcher.call_item("ProvideXdgActivationToken", f"({json.dumps(tray_token)},)")
        activate()
        # Sway cannot grant focus with a synthetic token; the wire still shows which surface got it.
        sway.until("tray token forwarded to the launch window",
                   lambda: _notification_activation(tray_token, str(surface)).search(
                       trace.read_text(errors="replace")))
        sway.ipc("command", "workspace tray-smoke-away")
        sway.until("launch window to lose focus on another workspace", lambda: initial_focus(False))
        activate()
        sway.until("bare SNI Activate to refocus the same native window", lambda: initial_focus(True))

        close(initial)

        def native_closed():
            wire = trace.read_text(errors="replace")
            return re.search(rf"xdg_toplevel[@#]{top}\.close\(\).*?xdg_toplevel[@#]{top}\.destroy\(\)",
                             wire, re.S)

        sway.until("xdg_toplevel close followed by destruction", native_closed)

        def updates_tray(line, fill, icon_changed, *expected):
            watcher.dispatch()
            previous = watcher.changes[b"NewToolTip"]
            previous_icon = watcher.changes[b"NewIcon"]
            joined[CHANNEL].send(line)

            def updated():
                nonlocal previous
                watcher.dispatch()
                if watcher.changes[b"NewToolTip"] == previous:
                    return False
                previous = watcher.changes[b"NewToolTip"]
                return tooltip(*expected)

            sway.until(f"NewToolTip and hidden IRC unread counts {expected}", updated)
            if icon_changed:
                sway.until("NewIcon for the changed lettering",
                           lambda: watcher.dispatch() and watcher.changes[b"NewIcon"] > previous_icon)
            pixmap = icon()
            check_fill(pixmap, fill)
            watcher.dispatch()
            require(watcher.changes[b"NewIcon"] == previous_icon + icon_changed,
                    "NewIcon must fire once per lettering transition and not for count-only changes")
            require(not windows(), "IRC traffic remapped the hidden native window")
            return pixmap

        def message(channel, stamp, text):
            return f"@time={stamp};msgid={channel[1:]}-{stamp} :nova!demo@localhost PRIVMSG {channel} :{text}"

        def unread(channel, stamp, text, fill, icon_changed, *expected):
            return updates_tray(message(channel, stamp, text), fill, icon_changed, *expected)

        base = datetime.now(timezone.utc).replace(microsecond=0) - timedelta(minutes=2)

        def stamp(seconds):
            return (base + timedelta(seconds=seconds)).strftime("%Y-%m-%dT%H:%M:%S.000Z")

        palette = config / "noctalia.toml"
        primary = f"{CHANNEL} ({NETWORK})"
        other = f"{OTHER_CHANNEL} ({NETWORK})"
        # Columns: idle, unread, mention. Rows: 16px then 24px, dark palette above light.
        sheet = Image.new("RGB", (84, 112))
        for light in (False, True):
            if light:
                palette.write_text("""[colors]
primary = '#385788'
on_primary = '#ffffff'
surface = '#ffffff'
on_surface = '#000000'
tertiary = '#6750a4'
error = '#ba1a1a'
""")
                client.send_signal(SIGUSR1)

                def light_palette():
                    pixmap = icon()
                    return pixmap if idle_shade(pixmap) == 0x24 else None

                passive_pixmap = sway.until("light palette with dark tray ink", light_palette)
                shade = 0x24
            offset = 4 if light else 0
            first, second, elsewhere, mention = map(stamp, range(offset, offset + 4))
            unread(CHANNEL, first, "first unread", "unread", True, f"{primary}: 1")
            plain_pixmap = unread(CHANNEL, second, "second unread", "unread", False, f"{primary}: 2")
            unread(OTHER_CHANNEL, elsewhere, "first elsewhere",
                   "unread", False, f"{other}: 1", f"{primary}: 2")
            sway.until("disabled jump with only plain unread messages", lambda: jump_enabled("false"))
            mention_pixmap = unread(OTHER_CHANNEL, mention, f"{NICK}: second elsewhere",
                                    "mention", True, f"{other}: 1 mention", f"{other}: 2", f"{primary}: 2")
            sway.until("enabled jump with one unread mention", lambda: jump_enabled("true"))
            plain_again = updates_tray(f":irc.demo MARKREAD {OTHER_CHANNEL} timestamp={mention}",
                                       "unread", True, f"{primary}: 2")
            require(plain_again == plain_pixmap, "reading the mention channel did not restore the unread icon")
            updates_tray(f":irc.demo MARKREAD {CHANNEL} timestamp={second}",
                         None, True, "No unread channels")
            sway.until("disabled jump after read markers clear the mentions", lambda: jump_enabled("false"))
            for column, pixmap in enumerate((passive_pixmap, plain_pixmap, mention_pixmap)):
                rgba = Image.frombytes("RGBA", (TRAY_SIZE, TRAY_SIZE), pixmap, "raw", "ARGB")
                for row, size in enumerate((16, 24), 2 * light):
                    x, y = 28 * column, 28 * row
                    sheet.paste("#f5f5f5" if light else "#242424", (x, y, x + 28, y + 28))
                    cell = rgba.resize((size, size), Image.Resampling.LANCZOS)
                    pad = (28 - size) // 2
                    sheet.paste(cell, (x + pad, y + pad), cell)
        sheet.save(artifacts / "tray-pixmaps.png")

        palette.unlink()
        client.send_signal(SIGUSR1)
        sway.until("default dark palette to restore light tray ink", lambda: icon() == original_pixmap)

        oldest = "Copper telescope"
        following = "Silver compass"
        later = "Golden lantern"
        tail = "Latest equipment check"
        backlog = 64
        # Send the newer conversation first. A full viewport of trailing history in
        # each channel makes a plain conversation switch to the tail insufficient.
        for channel, offset, source, last in (
            (OTHER_CHANNEL, 11, following, f"{NICK}: {later}"),
            (CHANNEL, 10, oldest, tail),
        ):
            joined[channel].send(message(channel, stamp(offset), f"{NICK}: {source}"))
            for index in range(backlog):
                joined[channel].send(message(channel, stamp(12 + index), "Routine telescope log"))
            joined[channel].send(message(channel, stamp(12 + backlog), last))
        total = backlog + 2
        hover = (f"{other}: 2 mentions", f"{primary}: 1 mention", f"{other}: {total}", f"{primary}: {total}")
        sway.until("exact mention-first tooltip without any message previews", lambda: tooltip(*hover))
        sway.until("enabled jump with unread mentions in both channels", lambda: jump_enabled("true"))
        require(not windows(), "unread mentions remapped the hidden native window without a menu click")

        def oldest_notification():
            notifications.raise_errors()
            while not notifications.records.empty():
                item = notifications.records.get_nowait()
                if item["body"] == f"{NICK}: {oldest}":
                    return item
            return None

        notice = sway.until("desktop notification for the first hidden mention", oldest_notification)

        click(JUMP)
        jumped, = sway.until("Jump to next mention to remap the original process", windows)
        require(jumped["id"] != initial["id"], "Jump did not create a new native toplevel")
        rendered_source("first-mention", oldest, "second unread", tail)
        require(tooltip(*hover), "jumping away from the tail should leave the first mention unread")
        click(JUMP)
        rendered_source("next-mention", following, oldest, "second elsewhere", later)
        close(jumped)

        token = "blastirc-smoke-notification-hidden"
        offset = trace.stat().st_size
        notifications.click(notice, token)
        notified, = sway.until("notification click to remap the original process", windows)
        require(notified["id"] not in (initial["id"], jumped["id"]),
                "notification click did not create a new native toplevel")
        rendered_source("hidden-notification-source", oldest, following, tail)

        def activated_after_map():
            wire = trace.read_bytes()[offset:].decode(errors="replace")
            activate = _notification_activation(token).search(wire)
            if not activate:
                return False
            surface = activate[1]
            return re.search(
                rf"\.get_xdg_surface\(new id xdg_surface[@#]\d+, wl_surface[@#]{surface}\).*?"
                rf"wl_surface[@#]{surface}\.attach\(wl_buffer[@#]\d+,.*?"
                rf"wl_surface[@#]{surface}\.commit\(", wire[:activate.start()], re.S)

        sway.until("supplied token forwarded after a real buffer commit on the remapped surface",
                   activated_after_map)
        close(notified)

        click("Open BlastIRC")
        reopened, = sway.until("Open menu action to remap the original process", windows)
        require(reopened["id"] not in (initial["id"], jumped["id"], notified["id"]),
                "Open did not create a new native toplevel")
        close(reopened)
        activate()
        activated, = sway.until("bare SNI Activate to remap the hidden original process", windows)
        require(activated["id"] != reopened["id"], "hidden tray activation did not create a new native toplevel")
        require(token_pattern.findall(trace.read_text(errors="replace")) == [str(surface)],
                "the tray token must be forwarded exactly once, to the launch window")
        close(activated)
        watcher.stop()
        restored, = sway.until("watcher loss to restore the hidden window", windows)
        require(restored["id"] != activated["id"], "watcher loss did not create a new native toplevel")
        watcher.start()
        sway.until("re-registration with the returning watcher", watcher.dispatch)
        click("Quit BlastIRC")
        require(client.wait(timeout=10) == 0, "Quit menu action did not exit cleanly")

    print("Tray smoke passed: native focus and remap, one-shot tray activation token, "
          "unread and mention lettering in both palettes, exact mention jumps, notification activation, "
          "Open, watcher loss, and Quit")


if __name__ == "__main__":
    main()
