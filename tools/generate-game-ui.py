#!/usr/bin/env python3
import argparse
import io
from pathlib import Path
import random
import subprocess

from PIL import Image, ImageDraw
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

ROOT = Path(__file__).resolve().parents[1]
WIDTH, ROW = 896, 128
THEMES = (
    ((49, 27, 21), (19, 13, 16), (245, 153, 77), (255, 213, 147)),
    ((16, 43, 66), (8, 20, 38), (98, 193, 237), (193, 238, 255)),
    ((49, 19, 27), (18, 11, 19), (236, 83, 79), (255, 172, 123)),
    ((56, 23, 63), (26, 13, 43), (233, 108, 197), (255, 188, 236)),
    ((53, 38, 17), (25, 20, 15), (243, 181, 64), (255, 226, 129)),
    ((14, 53, 52), (9, 25, 36), (70, 193, 165), (169, 249, 218)),
    ((41, 27, 65), (20, 16, 39), (168, 119, 252), (235, 190, 255)),
    ((59, 39, 20), (26, 19, 18), (223, 158, 69), (255, 224, 152)),
)
ICONS = (
    'Pause', 'Play', 'Replay', 'Close', 'Back', 'Up', 'Down', 'Left', 'Right',
    'Jump', 'Grab', 'Spin', 'Heart', 'Target', 'Wave', 'Spark', 'Key', 'Drop', 'Gear',
    'Boot', 'Fuel', 'Shield', 'Trophy', 'Step', 'Filter', 'Link', 'Core', 'Asteroid', 'Previous', 'Next', 'Flame',
)
TANK_TOOLS = (
    'aquarium/tool-pour', 'aquarium/tool-drain', 'aquarium/tool-erase', 'material-sand',
    'material-water', 'material-fire', 'material-wood', 'material-stone', 'material-oil',
    'material-ice', 'material-steam', 'material-lava', 'material-tnt', 'aquarium/rock',
    'aquarium/plant', 'aquarium/coral', 'aquarium/wood', 'aquarium/fish', 'aquarium/predator',
    'aquarium/crab', 'aquarium/hermit', 'aquarium/turtle', 'aquarium/food', 'aquarium/tool-pump',
    'aquarium/tool-probe', 'aquarium/tool-air', 'aquarium/tool-dye', 'aquarium/tool-move',
)


def mix(a, b, t):
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def frame_shape(w, h, cut, inset=0):
    l, t, r, b = inset, inset, w - 1 - inset, h - 1 - inset
    c = max(0, cut - inset)
    return [(l + c, t), (r - c, t), (r, t + c), (r, b - c),
            (r - c, b), (l + c, b), (l, b - c), (l, t + c)]


def ends(d, skin, w, h, edge, hot):
    mid = h // 2
    for sign in (1, -1):
        def points(*coords):
            return [(x if sign > 0 else w - 1 - x, y) for x, y in coords]

        if skin == 0:
            for y in (10, h - 11):
                x = 11 if sign > 0 else w - 12
                d.ellipse((x - 3, y - 3, x + 3, y + 3), fill=edge)
                d.line((x - 1, y + 1, x + 1, y - 1), fill=hot)
            d.line(points((7, mid), (15, mid), (22, mid - 7), (31, mid - 7)), fill=edge, width=2)
        elif skin == 1:
            d.polygon(points((5, mid + 3), (14, 6), (19, 15), (30, 12), (21, 28), (12, h - 5)),
                      fill=edge)
            d.line(points((6, mid + 3), (15, 7), (18, 17), (26, 15), (20, 26), (12, h - 6)),
                   fill=hot)
            d.line(points((12, h - 6), (15, 23), (20, 26)), fill=hot)
        elif skin == 2:
            for y in range(mid - 6, mid + 7, 6):
                d.polygon(points((7, y), (15, y), (17, y + 3), (7, y + 3)), fill=edge)
            d.line(points((11, 6), (23, 6), (29, 12), (35, 12)), fill=hot)
            d.line(points((10, h - 6), (21, h - 6), (28, h - 12)), fill=edge)
        elif skin in (3, 4):
            for x in (8, 16, 24):
                d.polygon(points((x, 7), (x + 4, 7), (x + 15, h - 7), (x + 11, h - 7)), fill=edge)
            if skin == 3:
                d.polygon(points((14, mid - 8), (20, mid), (14, mid + 8), (8, mid)), outline=hot)
            else:
                d.line(points((15, 10), (10, mid + 1), (17, mid + 1), (12, h - 8)), fill=hot, width=2)
        elif skin == 5:
            for x, y, r in ((10, mid + 3, 4), (19, mid - 5, 6), (31, mid + 4, 3)):
                x = x if sign > 0 else w - 1 - x
                d.ellipse((x - r, y - r, x + r, y + r), outline=edge, width=2)
                d.point((x, y - r + 1), fill=hot)
        elif skin == 6:
            for x, y, size in ((8, 10, 7), (18, 15, 4), (10, 24, 5), (29, 22, 7), (20, 30, 3)):
                d.polygon(points((x, y), (x + size, y), (x + size, y + size), (x, y + size)), fill=edge)
            d.line(points((8, 10), (15, 10), (15, 17)), fill=hot)
        else:
            d.polygon(points((8, h - 9), (12, 8), (25, 13), (31, 24), (20, h - 7)), fill=edge)
            d.line(points((8, h - 9), (19, 25), (12, 8), (25, 13), (19, 25), (31, 24)), fill=hot)


def make_panel(skin, w, kind, state=0):
    h = 42
    top, base, accent, hot = THEMES[skin]
    light = (0, .20, .12, -.16, .15, .34)[state]
    top = mix(top, accent, max(0, light)) if light >= 0 else mix(top, base, -light)
    cut = (9, 11, 8, 11, 9, 12, 8, 12)[skin]
    if kind == 'key':
        cut = min(8, cut)
    mask = Image.new('L', (w, h))
    ImageDraw.Draw(mask).polygon(frame_shape(w, h, cut), fill=255)
    panel = Image.new('RGBA', (w, h))
    d = ImageDraw.Draw(panel)
    rnd = random.Random(18431 + skin * 13 + w)
    for y in range(h):
        shade = 0.06 if y % (3 if skin == 2 else 4) == 1 else 0
        color = mix(mix(top, base, y / (h - 1)), accent, shade)
        d.line((0, y, w, y), fill=(*color, 240 if kind == 'header' else 255))
        for _ in range(w // 7):
            x = rnd.randrange(w)
            d.point((x, y), fill=(*mix(color, accent, rnd.uniform(.01, .09)), 248))
    border = mix(top, accent, (.48, .82, .88, .22, 1, .95)[state])
    d.line(frame_shape(w, h, cut) + [frame_shape(w, h, cut)[0]], fill=border, width=2)
    lip = mix(accent, base, .47 if state in (0, 3) else .25)
    d.line((cut + 3, 3, w - cut - 4, 3), fill=lip, width=1)
    d.line((cut + 3, h - (5 if state == 2 else 4), w - cut - 4, h - (5 if state == 2 else 4)),
           fill=mix(base, accent, .29), width=2)
    if kind in ('header', 'footer'):
        ends(d, skin, w, h, mix(top, accent, .39), mix(top, hot, .68))
        if kind == 'footer':
            d.line((48, h - 8, w - 49, h - 8), fill=mix(base, accent, .39))
    else:
        for x in (7, w - 8):
            d.line((x, 11, x, h - 12), fill=lip, width=1)
    if state == 4:
        edge = frame_shape(w, h, cut, 3)
        d.line(edge + [edge[0]], fill=hot, width=1)
    if state == 5:
        d.line((15, h - 5, w - 16, h - 5), fill=hot, width=2)
        d.polygon(((w // 2, h - 13), (w // 2 + 7, h - 7),
                   (w // 2, h - 3), (w // 2 - 7, h - 7)), fill=accent)
    out = Image.new('RGBA', (w, h))
    out.paste(panel, mask=mask)
    return out


def draw_icon(tile, name, accent, hot):
    d = ImageDraw.Draw(tile)
    def line(*points, color=hot, width=2):
        d.line(points, fill=color, width=width, joint='curve')

    def fill(*points, color=hot):
        d.polygon(points, fill=color)

    if name == 'Pause':
        for x in (6, 14):
            d.rectangle((x, 5, x + 3, 18), fill=hot)
    elif name in ('Play', 'Step', 'Next', 'Previous'):
        if name == 'Previous':
            fill((18, 5), (6, 12), (18, 19))
            d.rectangle((4, 5, 6, 19), fill=accent)
        else:
            fill((5, 5), (18, 12), (5, 19))
            if name != 'Play':
                d.rectangle((18, 5, 20, 19), fill=accent)
    elif name in ('Replay', 'Spin'):
        d.arc((4, 4, 19, 19), 22, 325, fill=hot, width=3)
        fill((20, 4), (20, 12), (13, 8))
        if name == 'Spin':
            d.point((12, 12), fill=accent)
    elif name == 'Close':
        line((6, 6), (17, 17), width=3)
        line((17, 6), (6, 17), width=3)
    elif name in ('Back', 'Up', 'Down', 'Left', 'Right'):
        points = ((5, 12), (18, 12), (13, 7), (18, 12), (13, 17))
        turn = {'Right': 0, 'Down': 1, 'Back': 2, 'Left': 2, 'Up': 3}[name]
        for _ in range(turn):
            points = tuple((24 - y, x) for x, y in points)
        line(*points, width=3)
    elif name in ('Jump', 'Spark', 'Fuel'):
        fill((13, 2), (5, 13), (11, 13), (9, 22), (20, 9), (14, 9))
        if name != 'Jump':
            line((3, 5), (3, 8), color=accent)
            line((20, 17), (20, 20), color=accent)
    elif name == 'Grab':
        line((5, 16), (5, 10), (8, 7), (11, 7), (11, 13))
        line((18, 16), (18, 10), (15, 7), (12, 7), color=accent)
        line((5, 16), (18, 16), width=3)
    elif name == 'Heart':
        fill((4, 7), (7, 4), (12, 7), (17, 4), (20, 7), (20, 12), (12, 20), (4, 12))
    elif name in ('Target', 'Gear'):
        d.ellipse((5, 5, 18, 18), outline=hot, width=2)
        for a, b in (((12, 2), (12, 7)), ((12, 17), (12, 22)), ((2, 12), (7, 12)), ((17, 12), (22, 12))):
            line(a, b, color=accent, width=2 if name == 'Target' else 3)
        d.rectangle((11, 11, 13, 13), fill=hot)
    elif name == 'Wave':
        for y in (8, 14):
            line((3, y + 3), (8, y), (13, y + 3), (19, y), (21, y + 1), color=hot if y == 8 else accent)
    elif name == 'Key':
        d.ellipse((4, 4, 13, 13), outline=hot, width=2)
        line((11, 11), (20, 20), (20, 16), width=2)
        line((16, 16), (19, 13), color=accent)
    elif name == 'Drop':
        fill((12, 3), (5, 13), (5, 16), (9, 20), (15, 20), (19, 16), (19, 13))
        line((8, 14), (8, 17), (11, 18), color=accent)
    elif name == 'Flame':
        fill((12, 2), (16, 8), (17, 12), (20, 10), (20, 16), (16, 21), (8, 21),
             (4, 17), (4, 13), (8, 7), (9, 12), color=accent)
        fill((13, 10), (16, 16), (14, 20), (10, 20), (8, 17))
    elif name == 'Boot':
        fill((8, 3), (15, 3), (15, 11), (20, 14), (20, 18), (5, 18), (5, 14), (8, 10))
        line((6, 19), (20, 19), color=accent)
    elif name == 'Shield':
        fill((5, 5), (12, 3), (19, 5), (18, 15), (12, 21), (6, 15))
        line((8, 12), (11, 15), (16, 9), color=accent)
    elif name == 'Trophy':
        line((4, 6), (4, 11), (8, 13), (16, 13), (20, 11), (20, 6), color=accent)
        fill((7, 4), (17, 4), (17, 11), (13, 16), (13, 18), (16, 18), (16, 20), (8, 20),
             (8, 18), (11, 18), (11, 16), (7, 11))
    elif name == 'Filter':
        fill((3, 5), (21, 5), (15, 13), (15, 18), (9, 21), (9, 13))
        line((5, 7), (19, 7), color=accent)
    elif name == 'Link':
        d.rounded_rectangle((3, 5, 14, 13), radius=3, outline=accent, width=2)
        d.rounded_rectangle((9, 11, 20, 19), radius=3, outline=hot, width=2)
        line((8, 9), (15, 16), color=hot)
    elif name in ('Core', 'Asteroid'):
        fill((8, 3), (16, 4), (21, 11), (18, 19), (8, 21), (3, 14), (4, 8), color=accent)
        if name == 'Core':
            fill((12, 5), (18, 12), (12, 19), (6, 12))
        else:
            line((4, 8), (11, 10), (13, 17), (18, 19), width=1)
            line((16, 4), (15, 9), (20, 12), width=1)


def make_atlas(out):
    atlas = Image.new('RGBA', (WIDTH, ROW * len(THEMES)))
    for skin, (_, _, accent, hot) in enumerate(THEMES):
        y = ROW * skin
        for x, width, kind in ((2, 252, 'header'), (258, 252, 'footer'), (514, 126, 'badge')):
            atlas.paste(make_panel(skin, width, kind), (x, y + 2))
        for state in range(6):
            atlas.paste(make_panel(skin, 100, 'key', state), (2 + 104 * state, y + 50))
        for i, icon in enumerate(ICONS):
            tile = Image.new('RGBA', (24, 24))
            draw_icon(tile, icon, accent, hot)
            atlas.paste(tile, (2 + 28 * i, y + 100))
    atlas.save(out / 'chrome.png', compress_level=9)


GLYPHS = {
    'A':'0e11111f111111', 'B':'1e11111e11111e', 'C':'0f10101010100f', 'D':'1e11111111111e',
    'E':'1f10101c10101f', 'F':'1f10101c101010', 'G':'0f10101711110f', 'H':'1111111f111111',
    'I':'0e04040404040e', 'J':'0702020212120c', 'K':'11121418141211', 'L':'1010101010101f',
    'M':'111b1515111111', 'N':'11191513111111', 'O':'0e11111111110e', 'P':'1e11111e101010',
    'Q':'0e11111115120d', 'R':'1e11111e141211', 'S':'0f10100e01011e', 'T':'1f040404040404',
    'U':'1111111111110e', 'V':'11111111110a04', 'W':'11111115151b11', 'X':'11110a040a1111',
    'Y':'11110a04040404', 'Z':'1f01020408101f',
    'a':'00000e010f110f', 'b':'10101e1111111e', 'c':'00000f1010100f', 'd':'01010f1111110f',
    'e':'00000e111f100f', 'f':'0609081c080808', 'g':'00000f11110f010e', 'h':'10101e11111111',
    'i':'04000404040404', 'j':'020002020202120c', 'k':'101011121c1211', 'l':'04040404040402',
    'm':'00001a15151515', 'n':'00001e11111111', 'o':'00000e1111110e', 'p':'00001e11111e1010',
    'q':'00000f11110f0101', 'r':'00001619101010', 's':'00000f100e011e', 't':'00081e08080906',
    'u':'0000111111110f', 'v':'00001111110a04', 'w':'0000111115150a', 'x':'0000110a040a11',
    'y':'00001111110f010e', 'z':'00001f0204081f',
    '0':'0e11131519110e', '1':'040c040404040e', '2':'0e11010204081f', '3':'1e01010601011e',
    '4':'02060a121f0202', '5':'1f10101e01011e', '6':'0e10101e11110e', '7':'1f010204080808',
    '8':'0e11110e11110e', '9':'0e11110f01010e',
    ' ':'00000000000000', '·':'00000404000000', '.':'00000000000404', ',':'0000000000040408',
    ':':'00040400040400', ';':'00040400040408', '/':'01010204081010', '\\':'10100804020101',
    '+':'0004041f040400', '-':'0000001f000000', '—':'0000003f000000', '×':'0000110a040a1100',
    '=':'00001f001f0000', '<':'01020408040201', '>':'08040201020408', '!':'04040404040004',
    '?':'0e110102040004', '%':'19190204081313', '#':'0a0a1f0a1f0a0a', '°':'06090600000000',
    '(':'02040808080402', ')':'08040202020408', '[':'0e08080808080e', ']':'0e02020202020e',
    '“':'0a0a1400000000', '”':'0a0a0500000000', '’':'04040800000000', "'":'04040800000000',
    '"':'0a0a1400000000', '&':'0c120c15120e00', '…':'00000000001515', '✓':'000001020a140800',
    '↑':'040e1504040404', '↓':'04040404150e04', '←':'0004081f080400', '→':'0004021f020400',
    '↖':'001e1814110000', '↗':'000f0305090000', '↙':'000014181e0000', '↘':'000005030f0000',
    '↶':'00040f1410100800', '↷':'00041e0501010200',
}


def make_font(out):
    font = FontBuilder(1000, isTTF=True)
    names = {ord(ch): 'uni%04X' % ord(ch) for ch in GLYPHS}
    order = ['.notdef', *names.values()]
    glyphs = {'.notdef': TTGlyphPen(None).glyph()}
    metrics = {'.notdef': (480, 0)}
    for ch, encoding in GLYPHS.items():
        rows = list(bytes.fromhex(encoding))
        extent = 6 if ch == '—' else 5
        active = [x for x in range(extent) if any(bits & (1 << (extent - 1 - x)) for bits in rows)]
        pen = TTGlyphPen(None)
        name = names[ord(ch)]
        left = min(active, default=0)
        right = max(active, default=2)
        for j, bits in enumerate(rows):
            start = left
            while start <= right:
                if not bits & (1 << (extent - 1 - start)):
                    start += 1
                    continue
                end = start + 1
                while end <= right and bits & (1 << (extent - 1 - end)):
                    end += 1
                x0, x1 = 47 + (start - left) * 101, 47 + (end - left) * 101
                y0 = (6 - j) * 105
                pen.moveTo((x0, y0))
                pen.lineTo((x0, y0 + 105))
                pen.lineTo((x1, y0 + 105))
                pen.lineTo((x1, y0))
                pen.closePath()
                start = end
        glyphs[name] = pen.glyph()
        advance = 599 if ch.isascii() and ch.isdigit() else 94 + (right + 1 - left) * 101
        metrics[name] = (advance, 47 if active else 0)
    font.setupGlyphOrder(order)
    font.setupCharacterMap(names)
    font.setupGlyf(glyphs)
    font.setupHorizontalMetrics(metrics)
    font.setupHorizontalHeader(ascent=810, descent=-170, lineGap=60)
    font.setupNameTable({'familyName': 'Blast Cabinet', 'styleName': 'Regular',
                         'uniqueFontIdentifier': 'Blast Cabinet 1.0', 'fullName': 'Blast Cabinet Regular',
                         'psName': 'BlastCabinet-Regular', 'version': 'Version 1.0',
                         'copyright': 'Copyright (c) 2026 Trevor Arjeski', 'licenseDescription': 'MIT License'})
    font.setupOS2(sTypoAscender=810, sTypoDescender=-170, sTypoLineGap=60,
                  usWinAscent=810, usWinDescent=170, sCapHeight=735, sxHeight=525)
    font.setupPost()
    font.font.recalcTimestamp = False
    font.font['head'].created = font.font['head'].modified = 3786912000
    font.save(out / 'BlastCabinet-Regular.ttf')


def make_tools(out):
    for key in TANK_TOOLS:
        dest = out / 'tools' / f'{key}.png'
        dest.parent.mkdir(parents=True, exist_ok=True)
        raster = subprocess.check_output(['rsvg-convert', '--width=96', '--height=96', '--keep-aspect-ratio',
                                          ROOT / 'assets' / 'games' / f'{key}.svg'])
        with Image.open(io.BytesIO(raster)) as image:
            image.convert('RGBA').save(dest, compress_level=9)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, default=ROOT / 'assets' / 'games' / 'ui')
    output = parser.parse_args().output
    output.mkdir(parents=True, exist_ok=True)
    make_atlas(output)
    make_font(output)
    make_tools(output)
    (output / 'LICENSE').write_bytes((ROOT / 'LICENSE').read_bytes())


if __name__ == '__main__':
    main()
