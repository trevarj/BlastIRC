"""Render Blast Activity's blank strip bubbles and panel/preview logos with Pillow."""

from argparse import ArgumentParser
from pathlib import Path

from PIL import Image


assets = Path(__file__).resolve().parent
plugin = assets.parent / "blast-activity"
widget = plugin / "widget"
alpha = Image.open(assets / "tray-icon.png").getchannel("A")
letters = (8, 17, 59, 44)
dialog = alpha.copy()
dialog.paste(255, letters)


parser = ArgumentParser(description=__doc__)
parser.add_argument("--widget-only", action="store_true", help="Leave panel and preview logos untouched.")
widget_only = parser.parse_args().widget_only
widget.mkdir(exist_ok=True)
for theme, shade, unread, mention in (
    ("dark", "#f5f5f5", "#174ea6", "#b4232d"),
    ("light", "#242424", "#78bdff", "#ff786e"),
):
    background = Image.new("RGBA", dialog.size, shade)
    background.putalpha(dialog)
    background.save(widget / f"{theme}-blast.png", optimize=True)
    if widget_only:
        continue
    silhouette = Image.new("RGBA", alpha.size, shade)
    silhouette.putalpha(alpha)
    silhouette.save(plugin / f"tray-{theme}-idle.png", optimize=True)
    for state, ink in (("unread", unread), ("mention", mention)):
        image = silhouette.copy()
        image.paste(ink, letters)
        image.alpha_composite(silhouette.crop(letters), letters[:2])
        image.save(plugin / f"tray-{theme}-{state}.png", optimize=True)
