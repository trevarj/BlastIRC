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

from capture_readme import DemoIRC, NETWORK, NICK, CHANNEL
from dpi_smoke import HeadlessSway, capture_png, main_surface_ids, require, stop_group, tree_windows
from gui_smoke import native_library
from interface_refresh_smoke import _RefreshNotificationService, _notification_activation
from upload_soju_smoke import DesktopServices

WATCHER = b"org.kde.StatusNotifierWatcher"
ITEM = "org.kde.StatusNotifierItem"
ITEM_PATH = "/StatusNotifierItem"
MENU = "com.canonical.dbusmenu"
OTHER_CHANNEL = "#mission-control"
JUMP = "Jump to next mention"
SIZE = (1440, 960)
MENTION_DOT = 0xfff45a67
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("build-native/blastirc"))
    parser.add_argument("--output-dir", type=Path, required=True, help="new directory for smoke logs")
    args = parser.parse_args()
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
        sway = cleanup.enter_context(HeadlessSway(tmp / "runtime", artifacts, env,
                                     outputs=(("HEADLESS-1", *SIZE, 0, 0, 1),)))
        env = sway.env
        cleanup.enter_context(DesktopServices(env, artifacts, None, None))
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
            pixmaps = [(width, height, bytes(pixels))
                       for width, height, pixels in ast.literal_eval(match[1].replace("byte ", ""))]
            require(pixmaps, "expected at least one tray pixmap")
            require(property_value("IconName") == "(<''>,)",
                    "IconName must yield to the tray glyph, even without a badge")
            return pixmaps

        def check_icon(pixmaps, badge=None, baseline=None):
            if baseline is not None:
                require(len(pixmaps) == len(baseline), "tray badge changed the pixmap count")
            shades = []
            for index, (width, height, pixels) in enumerate(pixmaps):
                require(0 < width <= 64 and 0 < height <= 64 and len(pixels) == width * height * 4,
                        f"invalid ARGB tray pixmap, got {width}x{height}")
                argb = [pixel for pixel, in struct.iter_unpack("!I", pixels)]
                ink = [pixel & 0xffffff for pixel in argb if pixel >> 24 >= 128 and pixel != MENTION_DOT]
                require(len(ink) > width * height // 4 and len(set(ink)) == 1,
                        "expected large, flat tray glyph")
                tint = ink[0]
                shade = tint & 255
                require(tint == shade * 0x010101, "tray glyph must be monochrome")
                shades.append(shade)
                require((MENTION_DOT in argb) == (badge == "mention"), "wrong red mention badge state")
                if badge is None:
                    continue
                idle_width, idle_height, idle = baseline[index]
                require((width, height) == (idle_width, idle_height), "tray badge resized the glyph")
                require(all(pixels[i:i + 4] == idle[i:i + 4]
                            for i in range(0, len(pixels), 4)
                            if (i // 4) % width >= width // 2 or (i // 4) // width < height * .6),
                        "tray badge must leave the lettering area and right-hand tail intact")

                color = MENTION_DOT if badge == "mention" else 0xff000000 | tint
                start = (width // 5, height * 4 // 5)
                require(argb[start[1] * width + start[0]] == color, "wrong ink at the lower-left badge")
                dot = {start}
                pending = [start]
                while pending:
                    x, y = pending.pop()
                    for ny in range(max(y - 1, 0), min(y + 2, height)):
                        for nx in range(max(x - 1, 0), min(x + 2, width)):
                            if (nx, ny) in dot:
                                continue
                            pixel = argb[ny * width + nx]
                            if pixel == color:
                                dot.add((nx, ny))
                                pending.append((nx, ny))
                            else:
                                require(pixel >> 24 == 0, "tray badge touches the glyph")
                require(len(dot) >= width * height * 0.08, "tray badge is too small")
                xs, ys = zip(*dot)
                x, y = (min(xs) + max(xs)) // 2, (min(ys) + max(ys)) // 2
                require(x < width / 4 and y > height * 3 / 4, "tray badge must be in the lower left")
                require(all((x + dx, y + dy) in dot for dx in (-1, 0, 1) for dy in (-1, 0, 1)),
                        "tray badge center is not solid")
                for y in range(min(ys), max(ys) + 1):
                    row = [x for x, py in dot if py == y]
                    require(len(row) == max(row) - min(row) + 1, "tray badge has a gap")
            return shades

        initial, = sway.until("initial native window", windows)
        surface, _, top = main_surface_ids(trace)
        _, path = sway.until("SNI registration with the watcher", watcher.dispatch)
        require(path == ITEM_PATH, f"unexpected registered SNI path: {path}")
        require(property_value("ItemIsMenu") == "(<false>,)", "tray left click must activate the item")
        sway.until("empty BlastIRC tooltip", lambda: tooltip("No unread channels"))
        sway.until("disabled jump without unread channels", lambda: jump_enabled("false"))
        original_pixmaps = passive_pixmaps = icon()
        require(all(shade > 127 for shade in check_icon(passive_pixmaps)),
                "expected light tray ink under the default dark palette")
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

        def updates_tray(line, badge, icon_changed, *expected):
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
                sway.until("NewIcon for the changed unread badge",
                           lambda: watcher.dispatch() and watcher.changes[b"NewIcon"] > previous_icon)
            pixmaps = icon()
            check_icon(pixmaps, badge, passive_pixmaps)
            watcher.dispatch()
            require(watcher.changes[b"NewIcon"] == previous_icon + icon_changed,
                    "NewIcon must fire once per badge transition and not for count-only changes")
            require(not windows(), "IRC traffic remapped the hidden native window")
            return pixmaps

        def message(channel, stamp, text):
            return f"@time={stamp};msgid={channel[1:]}-{stamp} :nova!demo@localhost PRIVMSG {channel} :{text}"

        def unread(channel, stamp, text, badge, icon_changed, *expected):
            return updates_tray(message(channel, stamp, text), badge, icon_changed, *expected)

        base = datetime.now(timezone.utc).replace(microsecond=0) - timedelta(minutes=2)

        def stamp(seconds):
            return (base + timedelta(seconds=seconds)).strftime("%Y-%m-%dT%H:%M:%S.000Z")

        palette = config / "noctalia.toml"
        primary = f"{CHANNEL} ({NETWORK})"
        other = f"{OTHER_CHANNEL} ({NETWORK})"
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
                    pixmaps = icon()
                    return pixmaps if all(shade < 128 for shade in check_icon(pixmaps)) else None

                passive_pixmaps = sway.until("light palette with dark tray ink", light_palette)
            offset = 4 if light else 0
            first, second, elsewhere, mention = map(stamp, range(offset, offset + 4))
            unread(CHANNEL, first, "first unread", "unread", True, f"{primary}: 1")
            plain_pixmaps = unread(CHANNEL, second, "second unread", "unread", False, f"{primary}: 2")
            unread(OTHER_CHANNEL, elsewhere, "first elsewhere",
                   "unread", False, f"{other}: 1", f"{primary}: 2")
            sway.until("disabled jump with only plain unread messages", lambda: jump_enabled("false"))
            unread(OTHER_CHANNEL, mention, f"{NICK}: second elsewhere",
                   "mention", True, f"{other}: 1 mention", f"{other}: 2", f"{primary}: 2")
            sway.until("enabled jump with one unread mention", lambda: jump_enabled("true"))
            plain_again = updates_tray(f":irc.demo MARKREAD {OTHER_CHANNEL} timestamp={mention}",
                                       "unread", True, f"{primary}: 2")
            require(plain_again == plain_pixmaps, "reading the mention channel did not restore the unread icon")
            cleared = updates_tray(f":irc.demo MARKREAD {CHANNEL} timestamp={second}",
                                   None, True, "No unread channels")
            require(cleared == passive_pixmaps, "reading all channels did not restore the idle icon")
            sway.until("disabled jump after read markers clear the mentions", lambda: jump_enabled("false"))

        palette.unlink()
        client.send_signal(SIGUSR1)
        sway.until("default dark palette to restore light tray ink", lambda: icon() == original_pixmaps)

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
          "unread badges in both palettes, exact mention jumps, notification activation, "
          "Open, watcher loss, and Quit")


if __name__ == "__main__":
    main()
