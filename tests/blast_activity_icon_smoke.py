#!/usr/bin/env python3
"""Exercise the installed stock Noctalia widget in an isolated Wayland session.

Run explicitly, with Noctalia and the project's smoke tools available:
  nix develop .#smoke --offline -c python3 tests/blast_activity_icon_smoke.py \
    --output-dir output/blast-activity-icon-smoke

The fixture copies the plugin to a private XDG profile and supplies synthetic
activity snapshots. It does not communicate with a running BlastIRC instance.
"""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from threading import Event, Thread
import time

from PIL import Image, ImageChops, ImageDraw

from dpi_smoke import HeadlessSway, require, stop_group
from gui_smoke import VirtualSeat
from upload_soju_smoke import DesktopServices


ROOT = Path(__file__).resolve().parents[1]
SIZE = (1440, 960)
SESSION = "702abb6d-f58f-47ee-ab24-a27af72f3666"
CHAT = "629c3364-bb88-455a-a766-6b8bf5ae382d"

PALETTES = {
    "FixtureA": {
        "dark": ("#17171b", "#f6f1e7", "#8fecb0", "#ff9a94", "#272830"),
        "light": ("#f6f4eb", "#25221b", "#005daf", "#a11b31", "#e7e2d7"),
    },
    "FixtureB": {
        "dark": ("#121b2c", "#3ad5bd", "#ffcc70", "#e8abff", "#24314a"),
        "light": ("#eff6ef", "#174b93", "#6740bb", "#b14500", "#d9e8d8"),
    },
}


def contrast(first, second):
    def luminance(color):
        components = [value / 255 for value in color]
        linear = [value / 12.92 if value <= 0.04045 else ((value + 0.055) / 1.055) ** 2.4
                  for value in components]
        return 0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2]

    brighter, darker = sorted((luminance(first), luminance(second)), reverse=True)
    return (brighter + 0.05) / (darker + 0.05)


def palette_variant(colors):
    surface, on_surface, primary, error, container = colors
    return {
        "surface": surface, "on_surface": on_surface, "surface_container": container,
        "on_surface_variant": on_surface, "outline_variant": on_surface,
        "primary": primary, "on_primary": surface,
        "secondary": primary, "on_secondary": surface,
        "tertiary": primary, "on_tertiary": surface,
        "error": error, "on_error": surface,
        "hover": container, "on_hover": on_surface, "terminal": {},
    }


def run_case(host, output, vertical, light, scale):
    with ExitStack() as cleanup:
        temporary = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix="blast-activity-icon-")))
        plugin = temporary / "checkout" / "blast-activity"
        plugin.parent.mkdir()
        shutil.copytree(ROOT / "blast-activity", plugin)
        env = {key: os.environ[key] for key in (
            "PATH", "PKG_CONFIG_PATH", "LD_LIBRARY_PATH", "XDG_DATA_DIRS", "XKB_CONFIG_ROOT",
            "LANG", "LC_ALL", "BLASTIRC_SCREENSHOT_FONTCONFIG") if key in os.environ}
        env.update(TZ="UTC", LIBGL_ALWAYS_SOFTWARE="1",
                   DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={temporary}/no-system-bus")
        if "BLASTIRC_SCREENSHOT_FONTCONFIG" in env:
            env["FONTCONFIG_FILE"] = env["BLASTIRC_SCREENSHOT_FONTCONFIG"]
        for key, name in (("HOME", "home"), ("XDG_CONFIG_HOME", "config"),
                          ("XDG_DATA_HOME", "data"), ("XDG_STATE_HOME", "state"),
                          ("XDG_CACHE_HOME", "cache")):
            folder = temporary / name
            folder.mkdir(mode=0o700)
            env[key] = str(folder)
        plugins = temporary / "data/noctalia/plugins"
        plugins.mkdir(parents=True)
        (plugins / "blast-activity").symlink_to(plugin, target_is_directory=True)
        config = temporary / "config/noctalia"
        config.mkdir(parents=True)
        palettes = config / "palettes"
        palettes.mkdir()
        for name, modes in PALETTES.items():
            (palettes / f"{name}.json").write_text(json.dumps({
                "version": 2, **{mode: palette_variant(colors) for mode, colors in modes.items()},
            }))
        (config / "config.toml").write_text(f'''[shell]
offline_mode = true
setup_wizard_enabled = false
[theme]
mode = "{'light' if light else 'dark'}"
shell_mode = "{'light' if light else 'dark'}"
source = "custom"
custom_palette = "FixtureA"
sync_color_scheme = false
[plugins]
enabled = ["trev/blast-activity", "fixture/reference"]
auto_update = "none"
[[plugins.source]]
name = "empty"
kind = "path"
location = "/nonexistent"
enabled = false
[bar]
order = ["default"]
[bar.default]
position = "{'left' if vertical else 'top'}"
enabled = true
thickness = 22
margin_ends = 0
padding = 0
start = ["reference"]
center = ["activity"]
end = []
[widget.reference]
type = "fixture/reference:label"
[widget.activity]
type = "trev/blast-activity:strip"
''')
        frame = {"v": 1, "session": SESSION, "total": 0, "unread": 0,
                 "mentions": 0, "chats": []}
        chat = {"id": CHAT, "title": "Fixture", "network": "Synthetic", "direct": True,
                "unread": 1, "mentions": 0, "avatar": "", "lines": []}
        path = temporary / "runtime/activity.json"
        lease = Path(str(path) + ".widget")
        calls = temporary / "calls.jsonl"
        reference = temporary / "reference.txt"
        reference_ack = temporary / "reference-ack.txt"
        reference_plugin = plugins / "reference"
        reference_plugin.mkdir()
        (reference_plugin / "plugin.toml").write_text('''id = "fixture/reference"
name = "Native reference"
version = "1.0.0"
plugin_api = 43
[[widget]]
id = "label"
entry = "reference.luau"
''')
        reference_source = '''
local previous, previousVertical
function update()
    local text = noctalia.readFile(REFERENCE_PATH)
    local vertical = barWidget.isVertical()
    if not text or (text == previous and vertical == previousVertical) then return end
    local base = if text == "IRC" or text == "99+" then 6 elseif #text == 1 then 9 else 8
    local ink = if text == "@" then MENTION_COLOR else "surface"
    local cells = {}
    local offsets = { 0, 0.4, 0.5, 1, 1.5, 1.75, 2, 2.5, 3, 4 }
    for _, offset in ipairs(offsets) do
        table.insert(cells, ui.row({ width = 24, height = 16, align = "center", justify = "center", gap = -24 }, {
            ui.box({ width = 24, height = 16, fill = FACE_COLOR }),
            ui.column({ width = 24, height = 16, align = "stretch", justify = "center", translateY = -0.5 }, {
                ui.label({ text = text, fontSize = base + offset, fontWeight = "bold",
                    baseline = "inkCentered", textAlign = "center", maxLines = 1, color = ink,
                    scaleX = if #text == 1 then 1 else 0.8 }),
            }),
        }))
    end
    local code = if text == "IRC" then 0 elseif text == "@" then 102
        elseif text == "99+" then 101 else tonumber(text)
    local marker = string.format("#%02x%02x%02x", 20 + 2 * code, 220 - code, 45 + (37 * code) % 120)
    table.insert(cells, ui.box({ width = 6, height = 6, fill = marker }))
    local group = if vertical then ui.column else ui.row
    barWidget.render(group({ align = "center", gap = 0 }, cells))
    previous, previousVertical = text, vertical
    noctalia.writeFile(ACK_PATH, text)
end
noctalia.setUpdateInterval(55)
update()
'''
        for key, value in {
            "REFERENCE_PATH": str(reference), "ACK_PATH": str(reference_ack),
            "MENTION_COLOR": "#ff786e" if light else "#b4232d",
            "FACE_COLOR": "#242424" if light else "#f5f5f5",
        }.items():
            reference_source = reference_source.replace(key, json.dumps(value))
        (reference_plugin / "reference.luau").write_text(reference_source)
        bindir = temporary / "bin"
        bindir.mkdir()
        fake = bindir / "blastirc"
        fake.write_text(f'''#!{sys.executable}
import json, sys
with open({str(calls)!r}, "a") as log:
    log.write(json.dumps(sys.argv[1:]) + "\\n")
if sys.argv[1:] == ["--activity-path"]:
    print({str(path)!r})
''')
        fake.chmod(0o700)
        (bindir / "noctalia").symlink_to(host)
        env["PATH"] = str(bindir) + os.pathsep + env["PATH"]
        sway = cleanup.enter_context(HeadlessSway(
            temporary / "runtime", output, env, outputs=(("HEADLESS-1", *SIZE, 0, 0, scale),)))
        env = sway.env
        cleanup.enter_context(DesktopServices(env, output, None, None))

        def publish(total, unread, mentions):
            text = "@" if mentions else "99+" if unread > 99 else str(unread) if unread else "IRC"
            reference_pending = reference.with_suffix(".next")
            reference_pending.write_text(text)
            os.replace(reference_pending, reference)
            frame.update(total=total, unread=unread, mentions=mentions,
                         chats=[dict(chat, unread=unread, mentions=mentions)] if total else [])
            pending = path.with_suffix(".next")
            pending.write_text(json.dumps(frame))
            os.replace(pending, path)

        publish(0, 0, 0)
        stopping = Event()

        def maintain_freshness():
            while not stopping.wait(1.5):
                path.touch()

        thread = Thread(target=maintain_freshness, daemon=True)
        thread.start()
        cleanup.callback(thread.join, 3)
        cleanup.callback(stopping.set)
        log = cleanup.enter_context((output / "noctalia.log").open("wb"))
        process = subprocess.Popen([host], env=env, stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True)
        cleanup.callback(stop_group, process)
        pointer = cleanup.enter_context(VirtualSeat(temporary / "runtime" / env["WAYLAND_DISPLAY"]))
        logical = (round(SIZE[0] / scale), round(SIZE[1] / scale))
        pointer.move(logical[0] // 2, logical[1] // 2, *logical)
        sway.until("widget lease", lambda: process.poll() is None and lease.exists()
                   and lease.read_text() == "blast-activity/1 " + SESSION)

        def message(*args):
            result = subprocess.run([host, "msg", *args], env=env, capture_output=True,
                                    text=True, timeout=5)
            require(result.returncode == 0, f"private Noctalia IPC {args[0]} failed: {result.stderr.strip()}")
            return result.stdout.strip()

        def switch_palette(name):
            mode = message("theme-mode-get")
            message("color-scheme-set", "custom", name)
            sway.until(f"palette {name}", lambda: message("color-scheme-get") == f"custom {name}")
            require(message("theme-mode-get") == mode, "palette transition changed theme mode")
            require(process.poll() is None, "palette transition restarted Noctalia")
            require(lease.read_text() == "blast-activity/1 " + SESSION,
                    "palette transition changed the synthetic activity session")

        def capture(name):
            image_path = output / f"{name}.png"
            extent = (22, logical[1]) if vertical else (logical[0], 22)
            region = f"0,0 {extent[0]}x{extent[1]}"
            subprocess.run(["grim", "-g", region, "-s", str(scale), str(image_path)], env=env,
                           check=True, stdout=subprocess.DEVNULL, timeout=5)
            dimensions = (round(extent[0] * scale), round(extent[1] * scale))
            with Image.open(image_path) as image:
                require(all(abs(actual - wanted) <= 1 for actual, wanted in zip(image.size, dimensions)),
                        f"unexpected screenshot size {image.size}, expected approximately {dimensions}")
                return image.convert("RGB")

        theme = "light" if light else "dark"
        size = round(16 * scale)
        bar = capture("bootstrap")
        anchor = (bar.width / 2, bar.height / 2)
        face = (36, 36, 36) if light else (245, 245, 245)
        mention_red = (255, 120, 110) if light else (180, 35, 45)
        with Image.open(plugin / "widget" / f"{theme}-blast.png") as image:
            require(image.size == (64, 64), "invalid widget logo artwork")
            silhouette = image.convert("RGBA").getchannel("A").resize((size, size),
                                                                        Image.Resampling.BILINEAR)
        reference_anchors = [((bar.width / 2, round((8 + i * 16) * scale)) if vertical
                              else (round((12 + i * 24) * scale), bar.height / 2))
                             for i in range(10)]

        def background(image):
            x, y = anchor
            x, y = (x, y + round(40 * scale)) if vertical else (x + round(40 * scale), y)
            return image.getpixel((round(x), round(y)))


        def crop_at(image, point):
            left = round(point[0] - size / 2)
            top = round(point[1] - size / 2)
            return image.crop((left, top, left + size, top + size))

        def save_detail(image, name, point):
            radius = round(11 * scale)
            x, y = round(point[0]), round(point[1])
            detail = image.crop((x - radius, y - radius, x + radius, y + radius))
            detail.resize((detail.width * 8, detail.height * 8),
                          Image.Resampling.NEAREST).save(output / f"{name}-detail.png")

        def glyph_pixels(image, point, state, reference_label=False):
            left = round(point[0] - size / 2)
            top = round(point[1] - size / 2)
            margin = round(4 * scale) if reference_label else 0
            target = mention_red if state == "mention" else background(image)
            direction = tuple(target[i] - face[i] for i in range(3))
            length = sum(value * value for value in direction)
            points = set()
            for y in range(size):
                for x in range(-margin, size + margin):
                    if not (0 <= left + x < image.width and 0 <= top + y < image.height):
                        continue
                    if not reference_label and silhouette.getpixel((x, y)) < 192:
                        continue
                    pixel = image.getpixel((left + x, top + y))
                    coverage = sum((pixel[i] - face[i]) * direction[i] for i in range(3)) / length
                    residual = max(abs(pixel[i] - (face[i] + coverage * direction[i])) for i in range(3))
                    if coverage >= 0.35 and residual <= 35:
                        points.add((x, y))
            return points

        def ready_for(state, point=anchor):
            text = "IRC" if state == "0" else "@" if state == "mention" else state
            if not reference_ack.exists() or reference_ack.read_text() != text:
                return None
            image = capture("latest")
            code = 0 if state == "0" else 102 if state == "mention" else 101 if state == "99+" else int(state)
            marker = (20 + 2 * code, 220 - code, 45 + (37 * code) % 120)
            marker_center = ((bar.width / 2, round(163 * scale)) if vertical
                             else (round(243 * scale), bar.height / 2))
            if not any(max(abs(image.getpixel((x, y))[i] - marker[i]) for i in range(3)) <= 3
                       for x in range(round(marker_center[0]) - 1, round(marker_center[0]) + 2)
                       for y in range(round(marker_center[1]) - 1, round(marker_center[1]) + 2)):
                return None
            actual = glyph_pixels(image, point, state)
            if not actual:
                return None
            candidates = [glyph_pixels(image, ref, state, reference_label=True)
                          for ref in reference_anchors]
            mismatch = min((len({(x + dx, y + dy) for x, y in expected} ^ actual)
                            for expected in candidates if expected
                            for dx in (-1, 0, 1) for dy in (-1, 0, 1)), default=size * size)
            if mismatch > 1:
                return None
            return image

        idle = sway.until("idle icon", lambda: ready_for("0"))
        idle.save(output / "idle.png")
        save_detail(idle, "idle", anchor)
        output_info = next(item for item in sway.ipc("get_outputs") if item["name"] == "HEADLESS-1")
        require(output_info["scale"] == scale, f"unexpected effective output scale {output_info['scale']}")

        def icon_bounds(image):
            color = background(image)
            radius = round(11 * scale)
            points = []
            for y in range(max(0, round(anchor[1]) - radius), min(image.height, round(anchor[1]) + radius)):
                for x in range(max(0, round(anchor[0]) - radius), min(image.width, round(anchor[0]) + radius)):
                    if max(abs(image.getpixel((x, y))[c] - color[c]) for c in range(3)) >= 35:
                        points.append((x, y))
            require(points, "no visible artwork in host slot")
            bounds = (min(x for x, _ in points), min(y for _, y in points),
                      max(x for x, _ in points) + 1, max(y for _, y in points) + 1)
            center = ((bounds[0] + bounds[2]) / 2, (bounds[1] + bounds[3]) / 2)
            require(abs(center[0] - anchor[0]) <= 1
                    and abs(center[1] - anchor[1]) <= 1,
                    f"artwork {bounds} is not centered in the host slot at {anchor}")
            return bounds

        def ink_samples(image, state):
            actual = crop_at(image, anchor)
            target = mention_red if state == "mention" else background(image)
            direction = tuple(target[i] - face[i] for i in range(3))
            length = sum(value * value for value in direction)
            samples = []
            for x, y in glyph_pixels(image, anchor, state):
                pixel = actual.getpixel((x, y))
                coverage = sum((pixel[i] - face[i]) * direction[i] for i in range(3)) / length
                samples.append((x, y, coverage, pixel))
            require(samples, f"no visible {state} foreground ink")
            return samples

        def ink_bounds(image, state):
            colored = ink_samples(image, state)
            left, right = min(x for x, _, _, _ in colored), max(x for x, _, _, _ in colored)
            top, bottom = min(y for _, y, _, _ in colored), max(y for _, y, _, _ in colored)
            cx, cy = (left + right + 1) / 2, (top + bottom + 1) / 2
            face_center = (size / 2, size * 7.5 / 16)
            require(abs(cx - face_center[0]) <= 1
                    and abs(cy - face_center[1]) <= 1,
                    f"colored ink bounds {(left, top, right, bottom)} not centered on face {face_center}")
            body = [(x, y) for y in range(round(14 * size / 16)) for x in range(size)
                    if silhouette.getpixel((x, y)) >= 128]
            require(left > min(x for x, _ in body) and right < max(x for x, _ in body),
                    f"{state} ink touches the logo's outer side edge: {(left, right)}")
            return left, top, right, bottom

        def measured_colors(image, state):
            actual = crop_at(image, anchor)
            candidates = [actual.getpixel((x, y))
                          for y in range(round(14 * size / 16)) for x in range(size)
                          if silhouette.getpixel((x, y)) >= 250]
            require(candidates, "no unobscured face pixels")
            observed_face = min(candidates, key=lambda pixel: sum((pixel[i] - face[i]) ** 2 for i in range(3)))
            require(max(abs(observed_face[i] - face[i]) for i in range(3)) <= 12,
                    f"{state} face pixel {observed_face} changed from {face}")
            _, _, coverage, observed_ink = max(ink_samples(image, state), key=lambda sample: sample[2])
            target = mention_red if state == "mention" else background(image)
            require(coverage >= 0.6, f"{state} foreground is too faint to identify")
            require(contrast(face, target) >= 4.5, f"{state} foreground lacks face contrast")
            return {"face": face, "face_pixel": observed_face, "foreground": target,
                    "ink_pixel": observed_ink, "ink_coverage": round(coverage, 3),
                    "foreground_face_contrast": round(contrast(face, target), 3),
                    "sampled_ink_face_contrast": round(contrast(observed_face, observed_ink), 3)}

        def unchanged_face(before, after, state):
            first, second = crop_at(before, anchor), crop_at(after, anchor)
            ink = glyph_pixels(after, anchor, state)
            excluded = {(x + dx, y + dy) for x, y in ink for dx in (-1, 0, 1) for dy in (-1, 0, 1)}
            points = [(x, y) for y in range(round(14 * size / 16)) for x in range(size)
                      if silhouette.getpixel((x, y)) >= 250 and (x, y) not in excluded]
            require(len(points) >= 4, "cannot isolate opaque fixed face")
            require(all(max(abs(first.getpixel(point)[i] - second.getpixel(point)[i])
                            for i in range(3)) <= 2 for point in points),
                    f"same-mode palette switch changed fixed {state} face")

        def tail_geometry(image):
            actual = crop_at(image, anchor)
            bar_color = background(image)
            direction = tuple(face[i] - bar_color[i] for i in range(3))
            length = sum(value * value for value in direction)
            rows = {}
            for y in range(size):
                for x in range(size):
                    pixel = actual.getpixel((x, y))
                    coverage = sum((pixel[i] - bar_color[i]) * direction[i] for i in range(3)) / length
                    residual = max(abs(pixel[i] - (bar_color[i] + coverage * direction[i])) for i in range(3))
                    if coverage >= 0.5 and residual <= 35:
                        rows.setdefault(y, []).append(x)
            require(rows, "no visible bubble silhouette")
            widths = {y: max(xs) - min(xs) + 1 for y, xs in rows.items()}
            widest = max(widths.values())
            require(widest >= size * 0.65, "bubble body is too narrow")
            body_end = max(y for y, width in widths.items() if width >= widest * 0.75)
            tip_y = max(rows)
            require(tip_y > body_end, "bubble has no protruding bottom tail")
            tip = rows[tip_y]
            tip_center = sum(x + 0.5 for x in tip) / len(tip)
            require(len(tip) <= widest * 0.65 and tip_center >= size * 0.6,
                    f"bubble tail is not in the bottom-right quadrant: row={tip_y}, pixels={tip}")
            footprint = tuple((x, y) for y, xs in sorted(rows.items()) if y > body_end for x in xs)
            return {"body_end": body_end, "tip_y": tip_y, "tip_center_x": round(tip_center, 2),
                    "footprint": footprint}

        with Image.open(ROOT / "assets/tray-icon.png") as original:
            original_alpha = original.convert("RGBA").getchannel("A").resize(
                (size, size), Image.Resampling.BILINEAR)

        def original_outline(image):
            actual = crop_at(image, anchor)
            bar_color = background(image)
            direction = tuple(face[i] - bar_color[i] for i in range(3))
            length = sum(value * value for value in direction)
            deviations = []
            for y in range(size):
                expected = [x for x in range(size) if original_alpha.getpixel((x, y)) >= 128]
                observed = []
                for x in range(size):
                    pixel = actual.getpixel((x, y))
                    coverage = sum((pixel[i] - bar_color[i]) * direction[i] for i in range(3)) / length
                    residual = max(abs(pixel[i] - (bar_color[i] + coverage * direction[i]))
                                   for i in range(3))
                    if coverage >= 0.5 and residual <= 35:
                        observed.append(x)
                if not expected or not observed:
                    require(not expected and not observed or y in (0, size - 1),
                            f"original logo outline missing at row {y}")
                    continue
                deviations.extend((abs(min(expected) - min(observed)),
                                   abs(max(expected) - max(observed))))
            require(deviations and max(deviations) <= 1,
                    f"rendered logo differs from original outer outline: {deviations}")
            return max(deviations)

        def footprint(before, after):
            radius = round(12 * scale)
            x, y = round(anchor[0]), round(anchor[1])
            zone = (x - radius, y - radius, x + radius, y + radius)
            diff = ImageChops.difference(before.crop(zone), after.crop(zone)).convert("L")
            outside = Image.new("L", diff.size, 255)
            margin = 1
            ImageDraw.Draw(outside).rectangle(
                (radius - size // 2 - margin, radius - size // 2 - margin,
                 radius + (size + 1) // 2 + margin, radius + (size + 1) // 2 + margin),
                fill=0)
            require(ImageChops.multiply(diff, outside).getbbox() is None,
                    "unread artwork changed pixels outside its original 16px seat")

        idle_tail = tail_geometry(idle)
        geometry = {"anchor": anchor, "scale": output_info["scale"],
                    "idle_artwork": icon_bounds(idle), "idle_ink": ink_bounds(idle, "0"),
                    "tail": idle_tail, "original_outline_max_error": original_outline(idle),
                    "states": {}}
        numbers = range(1, 100) if not vertical else (1, 3, 9, 10, 11, 52, 88, 99)
        illustrated = {1, 3, 9, 10, 11, 52, 88, 99}
        for number in numbers:
            publish(1 + number % 3, number, 0)
            image = sway.until(f"unread {number}", lambda: ready_for(str(number)))
            artwork = icon_bounds(image)
            ink = ink_bounds(image, str(number))
            geometry["states"][str(number)] = {"artwork": artwork, "ink": ink}
            if number in illustrated:
                footprint(idle, image)
                if number in (3, 52):
                    require(tail_geometry(image) == idle_tail, f"unread {number} changed the bubble tail")
                    original_outline(image)
                image.save(output / f"unread-{number}.png")
                save_detail(image, f"unread-{number}", anchor)
        publish(2, 100, 0)
        overflow = sway.until("100 displayed as 99+", lambda: ready_for("99+"))
        geometry["states"]["99+"] = {"artwork": icon_bounds(overflow), "ink": ink_bounds(overflow, "99+")}
        footprint(idle, overflow)
        require(tail_geometry(overflow) == idle_tail, "overflow changed the bubble tail")
        original_outline(overflow)
        overflow.save(output / "unread-100.png")
        save_detail(overflow, "unread-100", anchor)
        publish(3, 120, 0)
        time.sleep(1)
        require(ready_for("99+") is not None, "120 must display the same overflow")
        publish(3, 52, 2)
        mention = sway.until("mention overrides unread count", lambda: ready_for("mention"))
        geometry["states"]["mention"] = {"artwork": icon_bounds(mention),
                                          "ink": ink_bounds(mention, "mention")}
        footprint(idle, mention)
        require(tail_geometry(mention) == idle_tail, "mention changed the bubble tail")
        original_outline(mention)
        mention.save(output / "mention.png")
        save_detail(mention, "mention", anchor)
        publish(1, 9, 2)
        time.sleep(1)
        require(ready_for("mention") is not None, "mention must override both chat and unread counts")
        publish(0, 0, 0)
        restored = sway.until("idle restored", lambda: ready_for("0"))
        require(ImageChops.difference(crop_at(idle, anchor), crop_at(restored, anchor)).getbbox() is None,
                "idle pixels changed after unread states")
        restored.save(output / "idle-restored.png")

        publish(3, 3, 0)
        three = sway.until("unread before hover", lambda: ready_for("3"))
        with Image.open(output / "unread-3.png") as original:
            require(ImageChops.difference(crop_at(original.convert("RGB"), anchor),
                                         crop_at(three, anchor)).getbbox() is None,
                    "same unread count changed when the number of chats changed")
        geometry["palettes"] = {"FixtureA": {
            "idle": measured_colors(idle, "0"),
            "unread": measured_colors(three, "3"),
            "mention": measured_colors(mention, "mention"),
        }}
        for label, filename in (("52", "unread-52.png"), ("99+", "unread-100.png")):
            with Image.open(output / filename) as original:
                geometry["palettes"]["FixtureA"][label] = measured_colors(original.convert("RGB"), label)

        switch_palette("FixtureB")
        expected_bar = tuple(bytes.fromhex(PALETTES["FixtureB"][theme][0][1:]))

        def switched_unread():
            image = ready_for("3")
            if image and max(abs(background(image)[i] - expected_bar[i]) for i in range(3)) <= 2:
                return image
            return None

        recolored = sway.until("same unread count repainted for new palette", switched_unread)
        require(ImageChops.difference(crop_at(three, anchor), crop_at(recolored, anchor)).getbbox() is not None,
                "same-mode palette transition left the old unread texture on screen")
        unchanged_face(three, recolored, "3")
        icon_bounds(recolored)
        ink_bounds(recolored, "3")
        recolored.save(output / "palette-b-unread.png")
        save_detail(recolored, "palette-b-unread", anchor)
        changed_colors = {}
        for label, count in (("52", 52), ("99+", 100)):
            with Image.open(output / f"unread-{'100' if count == 100 else count}.png") as original:
                previous = original.convert("RGB")
            publish(1, count, 0)
            changed = sway.until(f"{label} foreground changed with palette", lambda: ready_for(label))
            unchanged_face(previous, changed, label)
            require(background(previous) != background(changed), "host bar background did not change")
            changed_colors[label] = measured_colors(changed, label)
            changed.save(output / f"palette-b-{label}.png")
            save_detail(changed, f"palette-b-{label}", anchor)
        publish(1, 3, 2)
        recolored_mention = sway.until("mention repainted for new palette", lambda: ready_for("mention"))
        unchanged_face(mention, recolored_mention, "mention")
        ink_bounds(recolored_mention, "mention")
        recolored_mention.save(output / "palette-b-mention.png")
        save_detail(recolored_mention, "palette-b-mention", anchor)
        publish(0, 0, 0)
        recolored_idle = sway.until("idle repainted for new palette", lambda: ready_for("0"))
        require(ImageChops.difference(crop_at(idle, anchor), crop_at(recolored_idle, anchor)).getbbox() is not None,
                "same-mode palette transition left the old idle texture on screen")
        unchanged_face(idle, recolored_idle, "0")
        geometry["palettes"]["FixtureB"] = {
            "idle": measured_colors(recolored_idle, "0"),
            "unread": measured_colors(recolored, "3"),
            "mention": measured_colors(recolored_mention, "mention"),
            **changed_colors,
        }
        recolored_idle.save(output / "palette-b-idle.png")
        save_detail(recolored_idle, "palette-b-idle", anchor)
        require(geometry["palettes"]["FixtureA"]["mention"]["foreground"] ==
                geometry["palettes"]["FixtureB"]["mention"]["foreground"],
                "mention red changed with the palette")
        before_red = geometry["palettes"]["FixtureA"]["mention"]["ink_pixel"]
        after_red = geometry["palettes"]["FixtureB"]["mention"]["ink_pixel"]
        require(max(abs(before_red[i] - after_red[i]) for i in range(3)) <= 3,
                "rendered mention ink changed with the palette")

        publish(1, 3, 0)
        before_hover = sway.until("unread before hover in new palette", lambda: ready_for("3"))
        pointer.move(round(anchor[0] / scale), round(anchor[1] / scale), *logical)
        avatar = (anchor[0], anchor[1] - round(14 * scale)) if vertical \
            else (anchor[0] - round(14 * scale), anchor[1])
        expanded = (anchor[0], anchor[1] + round(14 * scale)) if vertical \
            else (anchor[0] + round(14 * scale), anchor[1])

        def avatar_appeared():
            image = capture("hover-transition")
            return ImageChops.difference(crop_at(before_hover, avatar), crop_at(image, avatar)).getbbox()

        sway.until("actual avatar expansion", avatar_appeared)
        pointer.move(round(avatar[0] / scale), round(avatar[1] / scale), *logical)
        image = sway.until("expanded trailing icon seat", lambda: ready_for("3", expanded))
        image.save(output / "expanded.png")
        pointer.move(round(expanded[0] / scale), round(expanded[1] / scale), *logical)
        pointer.button(True)
        pointer.button(False)

        def clicked():
            if not calls.exists():
                return False
            entries = [json.loads(line) for line in calls.read_text().splitlines()]
            return sum(entry == ["--activity-action", SESSION, "open"] for entry in entries) == 1

        sway.until("one real icon click", clicked)
        geometry["expanded_icon_center"] = expanded
        face_center = (size / 2, size * 7.5 / 16)
        geometry["max_artwork_slot_error_px"] = max(
            max(abs((entry["artwork"][0] + entry["artwork"][2]) / 2 - anchor[0]),
                abs((entry["artwork"][1] + entry["artwork"][3]) / 2 - anchor[1]))
            for entry in geometry["states"].values())
        geometry["max_ink_face_error_px"] = max(
            max(abs((entry["ink"][0] + entry["ink"][2] + 1) / 2 - face_center[0]),
                abs((entry["ink"][1] + entry["ink"][3] + 1) / 2 - face_center[1]))
            for entry in geometry["states"].values())
        (output / "geometry.json").write_text(json.dumps(geometry, indent=2) + "\n")
        print(f"PASS: {'vertical' if vertical else 'horizontal'}, {theme}, scale {scale}: "
              f"{len(numbers)} numeric states, overflow, mention priority, centered host slot, hover and click; "
              f"max artwork/slot {geometry['max_artwork_slot_error_px']}px, "
              f"ink/face {geometry['max_ink_face_error_px']}px")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--noctalia", default=shutil.which("noctalia"),
                        help="installed stock Noctalia executable")
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    require(args.noctalia and Path(args.noctalia).is_file(), "stock Noctalia executable is required")
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=False)
    for name, vertical, light, scale in (("horizontal-dark", False, False, 1),
                                         ("vertical-light", True, True, 1.25)):
        folder = output / name
        folder.mkdir()
        run_case(str(Path(args.noctalia).resolve()), folder, vertical, light, scale)


if __name__ == "__main__":
    main()
