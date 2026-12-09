#!/usr/bin/env python3
"""Exercise the installed BlastIRC Flatpak on a private Sway compositor and D-Bus.

Use the pinned tools:
  flatpak=$(nix develop .#flatpak --command which flatpak)
  nix develop .#smoke --command python3 -B tests/flatpak_smoke.py \
    --flatpak "$flatpak" --scope desktop-only

Pass --flatpak-user-dir for a private installation; otherwise use the current
user installation. Full scope needs working FUSE and a dedicated smoke UID or
private mount namespace: replace --scope desktop-only with --scope full
--document-runtime-dir "/run/user/$(id -u)". The canonical doc mountpoint must
not already exist. Full uses the real document portal, never a sandbox grant.
"""

import argparse
from contextlib import ExitStack
from email.parser import BytesParser
from email.policy import default
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tempfile
from urllib.parse import unquote, urlsplit

import gui_smoke as gui
from upload_soju_smoke import (
    DesktopServices, UploadServer, focus_composer, label_rect, native_choose,
    native_chooser, panel_action, paperclip,
)

APP = "io.github.trevarj.blastirc"
SIZE = (1440, 940)
CHANNEL, ACTIVATED = "#flatpak-consumer", "#flatpak-uri"
NICK, OBSERVER = "flatpakconsumer", "flatpakobserver"


def start_portals(cleanup, env, output, mount, chooser_folder):
    portal = Path(env["BLASTIRC_PORTAL"])
    services = cleanup.enter_context(DesktopServices(env, output, portal, env["BLASTIRC_PORTAL_BACKEND"]))
    if mount is not None:
        # Flatpak fixes the sandbox URI prefix at /run/user/$UID/doc. Only the
        # document daemon needs that canonical runtime; Sway and D-Bus stay private.
        document = services.spawn("document-portal", [str(portal.with_name("xdg-document-portal"))],
                                  XDG_RUNTIME_DIR=str(mount.parent))

        def mounted():
            assert document.poll() is None, f"document portal exited; see {output / 'document-portal.log'}"
            return mount.is_mount()

        gui.SESSION.until("the private document portal's real FUSE mount", mounted)
    services.start_portals(chooser_folder=chooser_folder)
    services.spawn("portal-dbus", ["dbus-monitor", "--session",
        "type='method_call',interface='org.freedesktop.portal.FileChooser',member='OpenFile'",
        "type='signal',interface='org.freedesktop.portal.Request',member='Response'"])
    trace = output / "portal-dbus.log"
    gui.SESSION.until("private D-Bus monitor ready", lambda: "NameAcquired" in trace.read_text())
    return services, trace


def open_picker(window, preferences, trace):
    focus_composer(window)
    offset = trace.stat().st_size
    point = paperclip(window, preferences, 1)
    popup = gui.open_native_popup(window, lambda: gui.click(window, *point))
    gui.popup_keys(window, popup, "Home", "Return", root_changed=False)
    return offset


def chooser_response(trace, offset, expected_code):
    def response():
        with trace.open("rb") as stream:
            stream.seek(offset)
            wire = stream.read().decode(errors="replace")
        request = re.search(
            r'^method call [^\n]*sender=:(\S+) [^\n]*member=OpenFile\n'
            r'(?:(?!^\S).)*?string "handle_token"\s+variant\s+string "(\w+)"',
            wire, re.M | re.S)
        if request is None:
            return None
        sender, token = request.groups()
        path = f"/org/freedesktop/portal/desktop/request/{sender.replace('.', '_')}/{token}"
        reply = re.search(
            rf'^signal [^\n]*path={re.escape(path)};[^\n]*member=Response\n'
            r'\s+uint32 (\d+)\n((?: +[^\n]*\n)*?   \]\n)', wire, re.M)
        if reply is None:
            return None
        code, options = reply.groups()
        assert int(code) == expected_code, (path, code, options)
        return options

    return gui.SESSION.until(f"FileChooser response {expected_code} to the native request", response)


def cancel_picker(window, preferences, services, trace, output):
    offset = open_picker(window, preferences, trace)
    chooser = native_chooser(services)["id"]
    gui.SESSION.ipc("command", f"[con_id={chooser}] floating enable, resize set 1000 760, move position 0 0, focus")
    gui.SESSION.until("GTK chooser receives focus", lambda: gui.native_window(chooser)["focused"])
    x, y, width, height = gui.SESSION.until("visible GTK Cancel button in chooser header", lambda:
        label_rect(chooser, output / "chooser.png", "Cancel", region=(0, 0, 300, 64)))
    gui.capture_png(gui.SESSION.env, output / "file-chooser.png", scale=1, expected_pixels=SIZE, output="HEADLESS-1")
    gui.click(chooser, x + width / 2, y + height / 2)
    gui.SESSION.until("GTK chooser unmaps after native Cancel click", lambda:
        all(node["id"] != chooser for node, _ in gui.tree_windows(gui.SESSION.ipc("get_tree"))))
    chooser_response(trace, offset, 1)
    focus_composer(window)
    gui._composer_native(window, "", 0, 0)
    print("PASS genuine GTK FileChooser mapped and returned Cancel to the sandbox", flush=True)


def export_and_upload(window, preferences, services, trace, output, mount, file, fixture):
    destination = output / "document.png"
    offset = open_picker(window, preferences, trace)
    native_choose(window, file, destination, services)
    response = chooser_response(trace, offset, 0)
    (uri,) = re.findall(r'^\s+string "(file://[^"\n]+)"$', response, re.M)
    parsed = urlsplit(uri)
    assert parsed.scheme == "file" and not parsed.netloc, uri
    exported = Path(unquote(parsed.path))
    assert exported.parent.parent == mount and exported.name == file.name, f"not a document export: {uri}"
    granted = mount / "by-app" / APP / exported.parent.name / exported.name
    payload = file.read_bytes()
    assert granted.read_bytes() == payload, f"wrong contents in the app's document grant: {granted}"
    assert fixture.requests.empty(), "file selection sent an upload before consent"
    panel_action(window, destination, "Upload")
    path, headers, body = fixture.requests.get(timeout=20)
    assert path == "/upload", path
    message = BytesParser(policy=default).parsebytes(
        b"Content-Type: " + headers["Content-Type"].encode() + b"\r\nMIME-Version: 1.0\r\n\r\n" + body)
    assert message.is_multipart(), "actual upload did not send a multipart attachment"
    (part,) = (part for part in message.iter_parts()
               if part.get_param("name", header="content-disposition") == "file")
    assert part.get_filename() == file.name, part.get_filename()
    assert part.get_content_type() == "text/plain", part.get_content_type()
    assert part.get_payload(decode=True) == payload, "upload did not contain the selected fixture bytes"
    link = fixture.endpoint.removesuffix("/upload") + "/file/document-proof"
    fixture.responses.put((201, link))
    focus_composer(window)
    gui._composer_native(window, link, len(link), len(link))
    print(f"PASS real document export {uri} granted to {APP} and uploaded intact over fixture TLS", flush=True)


def run(flatpak, repository, output, private, runtime, cleanup, lab, mount):
    fixture = cleanup.enter_context(UploadServer(lab)) if mount is not None else None
    home = private / "home"
    app = home / ".var/app" / APP
    config = app / "config/blastirc"
    config.mkdir(parents=True, mode=0o700)
    file = home / "host-only" / "portal-proof.txt" if mount is not None else None
    if file is not None:
        file.parent.mkdir(mode=0o700)
        file.write_bytes("Private Flatpak document export 猫\r\n".encode())
    port = lab.endpoints["direct"]["port"]
    shutil.copyfile(lab.ca_file, config.parent / "fixture-ca.pem")
    (config / "config.toml").write_text(f'''schema_version = 1
[[identity]]
name = "default"
nick = "{NICK}"
username = "{NICK}"
realname = "Private Flatpak smoke"
[[server]]
name = "Local"
address = "localhost"
port = {port}
tls = true
identity = "default"
''')
    preferences = config / "settings.toml"
    endpoint = fixture.endpoint if fixture is not None else "https://localhost:9/upload"
    preferences.write_text(f'''schema_version = 1
[appearance]
scale = 1.0
reduced_motion = true
[desktop]
check_releases = false
[uploads]
provider = "custom"
custom_endpoint = "{endpoint}"
''')
    env = dict(os.environ, HOME=str(home), FLATPAK_USER_DIR=str(repository),
               XDG_CONFIG_HOME=str(config.parent), XDG_DATA_HOME=str(private / "data"),
               XDG_STATE_HOME=str(private / "state"), XDG_CACHE_HOME=str(private / "cache"),
               XDG_DESKTOP_PORTAL_DIR=os.environ["BLASTIRC_PORTAL_BACKEND_DIR"],
               DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={runtime}/no-system-bus",
               FONTCONFIG_FILE=os.environ["BLASTIRC_SCREENSHOT_FONTCONFIG"], LC_ALL="C.UTF-8", LANGUAGE="C",
               PATH=str(flatpak.parent) + os.pathsep + os.environ["PATH"])
    for name in ("DBUS_STARTER_ADDRESS", "DBUS_STARTER_BUS_TYPE", "SSH_AUTH_SOCK", "PULSE_SERVER",
                 "PIPEWIRE_REMOTE", "XDG_ACTIVATION_TOKEN", "DESKTOP_STARTUP_ID",
                 "XDG_DESKTOP_PORTAL_TEST_APP_INFO_KIND"):
        env.pop(name, None)
    session = gui.SESSION = cleanup.enter_context(gui.HeadlessSway(
        runtime, output, env, outputs=(("HEADLESS-1", *SIZE, 0, 0, 1),)))
    env = session.env
    gui.POINTER = cleanup.enter_context(gui.VirtualSeat(runtime / env["WAYLAND_DISPLAY"]))
    cleanup.enter_context(gui.NativeInputMethod(gui.POINTER))
    services, portal_trace = start_portals(cleanup, env, output, mount, file.parent if file else None)
    location = Path(subprocess.check_output([flatpak, "info", "--user", "--show-location", APP],
                                            env=env, text=True, timeout=5).strip())
    assert location.resolve().is_relative_to(repository), location
    desktop = location / "export/share/applications" / (APP + ".desktop")
    registration = desktop.read_text()
    assert "x-scheme-handler/irc;" in registration and "x-scheme-handler/ircs;" in registration

    endpoint = dict(lab.endpoints["direct"], nick=OBSERVER, username=OBSERVER)
    peer = cleanup.enter_context(gui.WireObserver(endpoint, lab.ca_file, authenticate=False))
    for channel in (CHANNEL, ACTIVATED):
        peer.send("JOIN " + channel)
        gui.receive_until(peer, "JOIN", [channel], OBSERVER)

    def ircs(channel):
        return f"ircs://localhost:{port}/%23{channel[1:]}"

    trace = output / "blastirc.wayland.log"
    log = cleanup.enter_context(trace.open("wb"))
    proc = subprocess.Popen([flatpak, "run", "--user", "--env=WAYLAND_DEBUG=client",
                             "--env=LIBGL_ALWAYS_SOFTWARE=1", "--env=SSL_CERT_FILE=/var/config/fixture-ca.pem",
                             "--env=CURL_CA_BUNDLE=/var/config/fixture-ca.pem",
                             APP, "--size", "1440x940", ircs(CHANNEL)],
                            env=env, stdout=log, stderr=log, start_new_session=True)
    cleanup.callback(gui.stop_group, proc)
    proc.native_database_path = app / "data/blastirc/state.sqlite3"

    def app_window():
        assert proc.poll() is None, f"Flatpak exited {proc.returncode}; see {trace}"
        nodes = [node for node, _ in gui.tree_windows(session.ipc("get_tree")) if node.get("app_id") == APP]
        assert len(nodes) <= 1, nodes
        return nodes[0] if nodes else None

    native = session.until("installed Flatpak's native Wayland window", app_window)
    assert native["shell"] == "xdg_shell", native
    window = native["id"]
    surface, _, _ = gui.main_surface_ids(trace)
    gui.GUI_DEBUG[window] = (proc, trace, surface)
    gui.receive_until(peer, "JOIN", [CHANNEL], NICK)
    gui.switch_buffer(CHANNEL)
    saved, selected, _ = gui.save_state(proc, preferences, proc.native_database_path)
    assert saved["visible_buffers"] == f"Local/{CHANNEL}" and selected == (f"Local/{CHANNEL}",)
    focus_composer(window)
    print("PASS installed Flatpak: verified TLS, IRC JOIN and real Wayland surface", flush=True)

    text = "typed-clipboard-猫"
    gui.type_text("typed-")
    gui._composer_native(window, "typed-", 6, 6)
    gui.seed_clipboard("clipboard-猫", cleanup)
    gui.key("ctrl+v")
    length = len(text.encode())
    gui._composer_native(window, text, length, length)
    gui.framed_keys(window, "ctrl+Home", "ctrl+shift+End")
    gui._composer_native(window, text, length, 0)
    gui.seed_clipboard("copy sentinel", cleanup)
    gui.key("alt+w")
    session.until("host reads sandbox clipboard selection", lambda: gui.clipboard_text() == text)
    gui.key("ctrl+g", "Return")
    gui.receive_until(peer, "PRIVMSG", [CHANNEL, text], NICK)
    print("PASS host-to-sandbox paste, sandbox-to-host copy and native IRC send", flush=True)

    cancel_picker(window, preferences, services, portal_trace, output)
    if file is not None:
        export_and_upload(window, preferences, services, portal_trace, output, mount, file, fixture)

    subprocess.run(["gio", "launch", str(desktop), ircs(ACTIVATED)], env=env, check=True, timeout=8)
    gui.receive_until(peer, "JOIN", [ACTIVATED], NICK)
    activated = app_window()
    assert (activated["id"], activated["pid"]) == (window, native["pid"]), activated
    gui.capture_png(env, output / "activation.png", scale=1, expected_pixels=SIZE, output="HEADLESS-1")
    print("PASS installed desktop entry forwarded IRCS URI to the original sandbox and joined the channel", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--scope", choices=("full", "desktop-only"), default="full")
    parser.add_argument("--flatpak", default="flatpak", help="executable from nix develop .#flatpak")
    parser.add_argument("--flatpak-user-dir", type=Path, help="private Flatpak user installation root")
    parser.add_argument("--document-runtime-dir", type=Path,
                        help="canonical runtime of a dedicated smoke UID or private mount namespace (full only)")
    parser.add_argument("--output-dir", type=Path, help="parent directory for retained logs and screenshots")
    args = parser.parse_args()
    if args.scope == "full":
        fuse = Path("/dev/fuse")
        if not fuse.is_char_device() or not os.access(fuse, os.R_OK | os.W_OK):
            parser.error("full scope requires accessible /dev/fuse; use --scope desktop-only for desktop checks only")
        canonical = Path(f"/run/user/{os.getuid()}")
        if args.document_runtime_dir != canonical:
            parser.error(f"full scope requires --document-runtime-dir {canonical} in a dedicated smoke UID or private mount namespace")
        try:
            runtime_stat = canonical.lstat()
        except FileNotFoundError:
            parser.error(f"dedicated runtime directory does not exist: {canonical}")
        if (not stat.S_ISDIR(runtime_stat.st_mode) or runtime_stat.st_uid != os.getuid()
                or stat.S_IMODE(runtime_stat.st_mode) != 0o700):
            parser.error(f"dedicated runtime directory must be owned by this user with mode 0700: {canonical}")
        mount = canonical / "doc"
    else:
        if args.document_runtime_dir is not None:
            parser.error("--document-runtime-dir is only used by full scope")
        mount = None

    flatpak = shutil.which(args.flatpak)
    if not flatpak:
        parser.error("pass --flatpak pointing to the pinned executable from nix develop .#flatpak")
    repository = args.flatpak_user_dir or Path(os.environ.get("FLATPAK_USER_DIR") or
        Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share") / "flatpak")
    with ExitStack() as cleanup:
        if mount is not None:
            try:
                mount.mkdir(mode=0o700)
            except FileExistsError:
                parser.error(f"refusing existing document portal path: {mount}")
            cleanup.callback(mount.rmdir)
        output = Path(tempfile.mkdtemp(prefix="blastirc-flatpak-", dir=args.output_dir)).resolve()
        print(f"Flatpak {args.scope} evidence: {output}", flush=True)
        # Keep Unix sockets below sockaddr_un's path limit and app state out of the user's home.
        runtime = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix="blastirc-wayland-", dir="/tmp")))
        private = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix="profile-", dir=output)))
        lab = cleanup.enter_context(gui.fixtures.LocalTopology())
        run(Path(flatpak).absolute(), repository.resolve(), output, private, runtime, cleanup, lab, mount)
    if args.scope == "desktop-only":
        print("PASS desktop-only scope; document export and upload were not exercised", flush=True)
    else:
        print("PASS full Flatpak smoke", flush=True)


if __name__ == "__main__":
    main()
