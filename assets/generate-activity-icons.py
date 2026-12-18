"""Render the stock Noctalia image variants using Tray::loadPixmaps' alpha mask and inks."""

from argparse import ArgumentParser
from pathlib import Path

from PIL import Image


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
parser = ArgumentParser(description=__doc__)
parser.add_argument(
    "--overlay-only", action="store_true", help="Leave existing IRC logos untouched."
)
overlay_only = parser.parse_args().overlay_only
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
    if overlay_only:
        continue
    silhouette.save(plugin / f"tray-{theme}-idle.png", optimize=True)
    for state, ink in (("unread", unread), ("mention", mention)):
        image = silhouette.copy()
        image.paste(ink, letters)
        image.alpha_composite(silhouette.crop(letters), letters[:2])
        image.save(plugin / f"tray-{theme}-{state}.png", optimize=True)
