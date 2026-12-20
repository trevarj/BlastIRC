"""Render the stock Noctalia image variants using Tray::loadPixmaps' alpha mask and inks."""

from argparse import ArgumentParser
from pathlib import Path

from PIL import Image, ImageDraw


assets = Path(__file__).resolve().parent
plugin = assets.parent / "blast-activity"
alpha = Image.open(assets / "tray-icon.png").getchannel("A")
letters = (8, 17, 59, 44)
overflow = (
    "### ###    ",
    "# # # #  # ",
    "### ### ###",
    "  #   #  # ",
    "### ###    ",
)
digits = (
    (((10, 3), (0, 3, 0, 25, 10, 25), (20, 25, 20, 3, 10, 3)),),
    (((5, 7), (10, 3), (10, 25)), ((5, 25), (15, 25))),
    (((3, 7), (4, 1, 17, 1, 17, 7), (17, 13, 4, 17, 3, 25), (17, 25)),),
    (((3, 5), (9, 0, 22, 4, 15, 11), (12, 14, 8, 14, 8, 14),
      (21, 12, 21, 26, 10, 25), (7, 25, 4, 24, 3, 22)),),
    (((14, 25), (14, 3), (2, 18), (18, 18)),),
    (((17, 3), (5, 3), (4, 13), (13, 8, 20, 15, 17, 21), (15, 26, 7, 26, 3, 22)),),
    (((16, 4), (7, 0, 2, 10, 3, 18), (3, 28, 17, 28, 17, 19), (17, 12, 9, 11, 4, 16)),),
    (((3, 3), (17, 3), (11, 11, 8, 18, 7, 25)),),
    (((10, 3), (1, 3, 1, 11, 10, 14), (21, 17, 20, 25, 10, 25),
      (0, 25, 0, 17, 10, 14), (19, 11, 19, 3, 10, 3)),),
    (((4, 24), (13, 28, 18, 18, 17, 10), (17, 0, 3, 0, 3, 9), (3, 16, 11, 17, 16, 12)),),
)
digit_scale = 8
digit_height = 28


def digit_mask(strokes):
    mask = Image.new("L", (24 * digit_scale, digit_height * digit_scale))
    draw = ImageDraw.Draw(mask)
    weight = round(4.4 * digit_scale)
    for start, *segments in strokes:
        points = [start]
        for segment in segments:
            if len(segment) == 2:
                points.append(segment)
                continue
            x, y = points[-1]
            x1, y1, x2, y2, x3, y3 = segment
            for i in range(1, 25):
                t = i / 24
                u = 1 - t
                points.append((u**3 * x + 3 * u**2 * t * x1 + 3 * u * t**2 * x2 + t**3 * x3,
                               u**3 * y + 3 * u**2 * t * y1 + 3 * u * t**2 * y2 + t**3 * y3))
        pixels = [(round((x + 2) * digit_scale), round(y * digit_scale)) for x, y in points]
        draw.line(pixels, fill=255, width=weight, joint="curve")
        for x, y in (pixels[0], pixels[-1]):
            r = weight / 2
            draw.ellipse((x - r, y - r, x + r, y + r), fill=255)
    left, top, right, bottom = mask.getbbox()
    return mask.crop((left - 2, top - 2, right + 2, bottom + 2))


parser = ArgumentParser(description=__doc__)
parser.add_argument(
    "--overlay-only", action="store_true", help="Leave existing IRC logos untouched."
)
overlay_only = parser.parse_args().overlay_only
glyphs = tuple(digit_mask(strokes) for strokes in digits)
glyph_dir = plugin / "tray-digits"
glyph_dir.mkdir(exist_ok=True)
body = alpha.crop((0, 0, alpha.width, 56)).point(lambda value: 255 if value >= 128 else 0)
_, body_top, _, body_bottom = body.getbbox()
(glyph_dir / "metrics.luau").write_text(
    "return {\n"
    f"    centerY = {(body_top + body_bottom) / (2 * alpha.height)},\n"
    f"    height = {digit_height / alpha.height},\n"
    f"    widths = {{ {', '.join(str(glyph.width / glyph.height) for glyph in glyphs)} }},\n"
    "}\n",
    encoding="utf-8",
)
for theme, shade, unread, mention in (
    ("dark", "#f5f5f5", "#174ea6", "#b4232d"),
    ("light", "#242424", "#78bdff", "#ff786e"),
):
    silhouette = Image.new("RGBA", alpha.size, shade)
    silhouette.putalpha(alpha)
    bubble = silhouette.copy()
    bubble.paste(shade, letters)
    bubble.save(plugin / f"tray-{theme}-bubble.png", optimize=True)
    capped = bubble.copy()
    for y, row in enumerate(overflow, 5):
        for x, pixel in enumerate(row, 3):
            if pixel == "#":
                capped.paste(unread, (x * 4, y * 4, (x + 1) * 4, (y + 1) * 4))
    capped.save(plugin / f"tray-{theme}-overflow.png", optimize=True)
    for value, glyph in enumerate(glyphs):
        image = Image.new("RGBA", glyph.size, unread)
        image.putalpha(glyph)
        image.save(glyph_dir / f"{theme}-{value}.png", optimize=True)
    if overlay_only:
        continue
    silhouette.save(plugin / f"tray-{theme}-idle.png", optimize=True)
    for state, ink in (("unread", unread), ("mention", mention)):
        image = silhouette.copy()
        image.paste(ink, letters)
        image.alpha_composite(silhouette.crop(letters), letters[:2])
        image.save(plugin / f"tray-{theme}-{state}.png", optimize=True)
