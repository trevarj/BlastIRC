import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
from tempfile import NamedTemporaryFile
import tomllib

import tomlkit


PLUGIN = "trev/blast-activity"
WIDGET = f"{PLUGIN}:strip"
DESKTOP = "io.github.trevarj.blastirc.dev.desktop"
LAUNCH = "nix develop ./.cache/blastirc-dev-env -c bash packaging/run-dev.sh"
SECTIONS = ("start", "center", "end")


def home_path(fallback, *variables):
    for variable in variables:
        path = Path(os.environ.get(variable, ""))
        if path.is_absolute():
            return path
    return Path.home() / fallback


def noctalia(*args, offline_ok=False):
    result = subprocess.run(["noctalia", *args], capture_output=True, text=True, timeout=15)
    if result.returncode or result.stdout.startswith("error:"):
        if offline_ok and result.stderr.strip() in {"error: noctalia is not running",
                                                   "error: XDG_RUNTIME_DIR is not set"}:
            return None
        raise RuntimeError(f"Noctalia {' '.join(args)} failed.")
    return result.stdout


def same_link(path, source):
    return path.is_symlink() and path.resolve() == source


def plugin_link(root, source):
    target = root / "blast-activity"
    for child in root.iterdir() if root.exists() else ():
        if same_link(child, source):
            target = child
        else:
            manifest = child / "plugin.toml"
            if manifest.is_file():
                try:
                    found = tomllib.loads(manifest.read_text(encoding="utf-8"))
                except (tomllib.TOMLDecodeError, UnicodeError):
                    continue
                if found.get("id") == PLUGIN:
                    raise RuntimeError(f"Another local Blast Activity copy is already installed at {child}")
    return target


def check_link(path, source):
    if (path.exists() or path.is_symlink()) and not same_link(path, source):
        raise RuntimeError(f"Refusing to replace {path}; it does not link to this checkout.")


def install_link(path, source):
    if same_link(path, source):
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.symlink_to(source)
    return True


def write_file(path, old, new, mode):
    if old == new:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(dir=path.parent, delete=False) as file:
        temp = Path(file.name)
        os.fchmod(file.fileno(), mode)
        try:
            file.write(new)
            file.flush()
            if path.is_symlink() or (path.read_bytes() if path.exists() else None) != old:
                raise RuntimeError(f"{path} changed during install; run the installer again.")
            temp.replace(path)
        finally:
            temp.unlink(missing_ok=True)
    return True


def desktop_entry(checkout):
    def value(path):
        return (str(path).replace("\\", "\\\\").replace(" ", "\\s")
                .replace("\t", "\\t").replace("\n", "\\n").replace("\r", "\\r"))

    return f"""[Desktop Entry]
Type=Application
Name=BlastIRC (Dev)
Exec={LAUNCH}
TryExec=nix
Path={value(checkout)}
Icon={value(checkout / 'assets/icon.png')}
Terminal=false
Categories=Network;IRCClient;Chat;
""".encode()


def ensure(container, key, default):
    if key not in container:
        container[key] = default
    return container[key]


def table(container, key):
    return ensure(container, key, tomlkit.table())


def place_widget(state, effective):
    bars, widgets = effective.get("bar", {}), effective.get("widget", {})
    order = dict.fromkeys([*bars.get("order", []), *bars])
    enabled = [(name, bars[name]) for name in order if isinstance(bars.get(name), dict)
               and bars[name].get("enabled", True)]
    if not enabled:
        raise RuntimeError("Noctalia has no enabled bar for Blast Activity.")

    def is_activity(name):
        return isinstance(name, str) and widgets.get(name, {}).get("type", name) == WIDGET

    def placement(bar_name, monitor=None):
        bar = table(table(state, "bar"), bar_name)
        return bar if monitor is None else table(table(bar, "monitor"), monitor)

    def store_widget(name):
        if name != WIDGET:
            ensure(table(table(state, "widget"), name), "type", WIDGET)

    for bar_name, bar in enabled:
        for monitor, config in [(None, bar), *bar.get("monitor", {}).items()]:
            for section in SECTIONS:
                entries = config.get(section, [])
                name = next((name for name in entries if is_activity(name)), None)
                if name is not None:
                    store_widget(name)
                    ensure(placement(bar_name, monitor), section, list(entries))
                    return

    bar_name, bar = next((entry for entry in enabled if entry[1].get("position") in ("top", "bottom")), enabled[0])
    name = "blast-activity"
    suffix = 1
    while name in widgets and not is_activity(name):
        suffix += 1
        name = f"blast-activity-{suffix}"
    store_widget(name)
    ensure(placement(bar_name), "end", list(bar.get("end", []))).append(name)
    for monitor, config in bar.get("monitor", {}).items():
        if "end" in config:
            ensure(placement(bar_name, monitor), "end", list(config["end"])).append(name)


def install(checkout):
    binary = checkout / "build-native/blastirc"
    source = checkout / "blast-activity"
    if not os.access(binary, os.X_OK) or not (source / "plugin.toml").is_file():
        raise RuntimeError("Build BlastIRC from its checkout before installing it.")
    launcher = home_path(".local/bin", "XDG_BIN_HOME") / "blastirc"
    desktop = home_path(".local/share", "XDG_DATA_HOME") / "applications" / DESKTOP
    plugins = home_path(".local/share", "NOCTALIA_DATA_HOME", "XDG_DATA_HOME") / "noctalia/plugins"
    settings = home_path(".local/state", "NOCTALIA_STATE_HOME", "XDG_STATE_HOME") / "noctalia/settings.toml"
    check_link(launcher, binary)
    if desktop.is_symlink():
        raise RuntimeError(f"Refusing to replace the desktop launcher symlink {desktop}.")
    desktop_old = desktop.read_bytes() if desktop.exists() else None
    if desktop_old is not None and {b"Name=BlastIRC (Dev)", f"Exec={LAUNCH}".encode()} - set(desktop_old.splitlines()):
        raise RuntimeError(f"Refusing to replace an unrelated desktop launcher at {desktop}.")

    def install_app():
        changed = install_link(launcher, binary)
        changed |= write_file(desktop, desktop_old, desktop_entry(checkout), 0o644)
        return changed

    if shutil.which("noctalia") is None:
        install_app()
        print(f"Installed BlastIRC (Dev) from {checkout}; the widget requires Noctalia.")
        return

    link = plugin_link(plugins, source)
    check_link(link, source)
    settings = settings.resolve(strict=settings.is_symlink())
    if settings.is_relative_to("/nix/store"):
        raise RuntimeError("Noctalia's state settings.toml must be writable; not changing its Nix store target.")
    settings_old = settings.read_bytes() if settings.exists() else None
    mode = stat.S_IMODE(settings.stat().st_mode) if settings_old is not None else 0o600
    state = tomlkit.parse(settings_old.decode()) if settings_old else tomlkit.document()
    effective = tomllib.loads(noctalia("config", "export", "full", "--credentials", "omit"))
    enabled = ensure(table(state, "plugins"), "enabled", list(effective.get("plugins", {}).get("enabled", [])))
    if PLUGIN not in enabled:
        enabled.append(PLUGIN)
    place_widget(state, effective)
    plugin = table(table(state, "plugin_settings"), PLUGIN)
    if plugin.get("executable") != str(launcher):
        plugin["executable"] = str(launcher)

    changed = install_app()
    changed |= install_link(link, source)
    changed |= write_file(settings, settings_old, state.as_string().encode(), mode)
    if changed:
        if noctalia("msg", "status", offline_ok=True) is None:
            print("Blast Activity will appear the next time Noctalia starts.")
        else:
            noctalia("msg", "config-reload")
    print(f"Installed BlastIRC (Dev) and its local Blast Activity widget from {checkout}")


if __name__ == "__main__":
    try:
        install(Path.cwd().resolve())
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(f"BlastIRC (Dev): {error}")
