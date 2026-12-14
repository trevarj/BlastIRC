"""Render the stock Noctalia image variants using Tray::loadPixmaps' alpha mask and inks."""

from pathlib import Path

from PIL import Image


assets = Path(__file__).resolve().parent
plugin = assets.parent / "blast-activity"
alpha = Image.open(assets / "tray-icon.png").getchannel("A")
letters = (8, 17, 59, 44)
for theme, shade, unread, mention in (
    ("dark", "#f5f5f5", "#174ea6", "#b4232d"),
    ("light", "#242424", "#78bdff", "#ff786e"),
):
    silhouette = Image.new("RGBA", alpha.size, shade)
    silhouette.putalpha(alpha)
    silhouette.save(plugin / f"tray-{theme}-idle.png", optimize=True)
    for state, ink in (("unread", unread), ("mention", mention)):
        image = silhouette.copy()
        image.paste(ink, letters)
        image.alpha_composite(silhouette.crop(letters), letters[:2])
        image.save(plugin / f"tray-{theme}-{state}.png", optimize=True)
