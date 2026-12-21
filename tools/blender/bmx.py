"""Signal Ridge: a side-on BMX rig and two independently looping desert panoramas."""

import math
from pathlib import Path
import random
import re
import sys

import bpy


header = Path("src/games/bmx.hpp").read_text(encoding="utf-8")

def metres(name):
    return float(re.search(rf"\b{name}\s*=\s*([0-9.]+)", header)[1])


rng = random.Random(507)
width, height = 2048, 1024
axle = metres("wheelBase") / 2
radius = metres("wheelRadius")
ppu = 132
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.name = "Signal Ridge"
scene.render.engine = "CYCLES"
scene.cycles.device = "CPU"
scene.cycles.samples = 4
scene.cycles.seed = 13
scene.cycles.max_bounces = 0
scene.cycles.use_denoising = False
scene.cycles.use_adaptive_sampling = False
scene.view_settings.view_transform = "Standard"
scene.render.film_transparent = True
scene.render.dither_intensity = 0
scene.render.resolution_x = width
scene.render.resolution_y = height
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"
scene.render.image_settings.color_mode = "RGBA"
scene.render.image_settings.compression = 85
camera = bpy.data.cameras.new("Broadside")
camera.type = "ORTHO"
camera.ortho_scale = width
camera.clip_end = 4096
scene.camera = bpy.data.objects.new(camera.name, camera)
scene.collection.objects.link(scene.camera)
scene.camera.location = (width / 2, height / 2, 3000)

mat = bpy.data.materials.new("Signal ink")
mat.use_nodes = True
nodes = mat.node_tree.nodes
nodes.clear()
color = nodes.new("ShaderNodeVertexColor")
color.layer_name = "Ink"
emission = nodes.new("ShaderNodeEmission")
mat.node_tree.links.new(color.outputs[0], emission.inputs[0])
mat.node_tree.links.new(emission.outputs[0], nodes.new("ShaderNodeOutputMaterial").inputs[0])


class Layer:
    def __init__(self):
        self.vertices, self.faces, self.colors = [], [], []

    def fill(self, points, ink):
        first = len(self.vertices)
        z = len(self.faces) * .015
        self.vertices.extend((x, -y, z) for x, y in points)
        self.faces.append(tuple(range(first, len(self.vertices))))
        for key in [ink] * len(points) if isinstance(ink, str) else ink:
            self.colors.extend([(v / 255) ** 2.2 for v in bytes.fromhex(key)] + [1])

    def rect(self, x, y, w, h, ink):
        self.fill([(x, y), (x + w, y), (x + w, y + h), (x, y + h)], ink)

    def disc(self, x, y, r, ink, n=20):
        self.fill([(x + r * math.cos(i * math.tau / n), y + r * math.sin(i * math.tau / n))
                   for i in range(n)], ink)

    def line(self, a, b, weight, ink):
        x, y = a
        u, v = b
        scale = .5 * weight / math.hypot(u - x, v - y)
        i, j = (y - v) * scale, (u - x) * scale
        self.fill([(x + i, y + j), (u + i, v + j), (u - i, v - j), (x - i, y - j)], ink)

    def mount(self, name, x=0, y=0, scale=1):
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata(self.vertices, [], self.faces)
        mesh.materials.append(mat)
        pigment = mesh.color_attributes.new(name="Ink", type="FLOAT_COLOR", domain="CORNER")
        pigment.data.foreach_set("color", self.colors)
        mesh.update()
        obj = bpy.data.objects.new(name, mesh)
        scene.collection.objects.link(obj)
        obj.location = (x, height - y, 0)
        obj.scale = (scale, scale, 1)


def horizon(j):
    angle = math.tau * j / 64
    return 181 - 13 * math.sin(5 * angle) + 4 * math.cos(17 * angle)


def crest(index):
    angle = math.tau * index / 48
    return 183 + 10 * math.cos(8 * angle) + 32 * math.sin(3 * angle)


sky = Layer()
for y, bottom, c, d in [(-2, 55, "292344", "5f3353"), (55, 134, "5f3353", "f78767"),
                        (134, 274, "f78767", "ffd58c")]:
    sky.rect(0, y, width, bottom - y, [c, c, d, d])
for i in range(25):
    x, y = rng.uniform(16, 1850), rng.uniform(60, 146)
    sky.rect(x, y, rng.uniform(32, 167), rng.uniform(1, 3.3), rng.choice(["e68578", "ffac82"]))
for r, ink in [(54, "ff9668"), (45, "ffc278"), (41, "fff3b1")]:
    sky.disc(1320, 131, r, ink, 64)
for i in range(5):
    sky.rect(1260, 139 + i * 7, 120, i * .8, "ff9968")
for x, w, h in [(120, 87, 124), (412, 153, 94), (544, 63, 135), (839, 133, 87),
                (1010, 47, 134), (1487, 105, 117), (1747, 53, 161), (1886, 94, 135)]:
    sky.fill([(x - 116, 266), (x - 36, h + 62), (x - 15, h + 56), (x, h),
              (x + w, h - 4), (x + w + 10, h + 50), (x + w + 135, 267)], "af5260")
    sky.fill([(x, h), (x + w * .5, h - 2), (x + w * .45, h + 65),
              (x + 5, h + 111), (x - 20, h + 65)], "cd635c")
    sky.fill([(x + w, h - 4), (x + w - 24, h + 55), (x + w - 47, h + 60),
              (x + w - 52, 248), (x + w + 97, 260), (x + w + 10, h + 50)], "8d4159")
    sky.line((x, h), (x + w, h - 4), 2.3, "ff9e67")
    for i in range(3):
        sky.rect(x + 3, h + 12 + i * 14, w * .42, 3.2, "b35759")
for i in range(64):
    x = i * width / 64
    sky.fill([(x, horizon(i)), (x + 32, horizon(i + 1)), (x + 32, 274), (x, 274)],
             ["884357", "884357", "4f304f", "4f304f"])
sky.mount("Sunset mesas")

ridge = Layer()
for i in range(48):
    a, b = width * i / 48, width * (i + 1) / 48
    ridge.fill([(a, crest(i)), (b, crest(i + 1)), (b, 262), (a, 262)],
               ["553154", "553154", "2f2846", "2f2846"])
for x in (186, 1520):
    for side in (-1, 1):
        ridge.line((x, 54), (x + side * 25, 217), 4, "402741")
        for i in range(5):
            ridge.line((x - side * (i * 3 + 2), 75 + i * 23),
                       (x + side * (i * 3 + 5), 98 + i * 23), 2, "402741")
        ridge.line((x + side * 9, 97), (x + side * 86, 216), 1.8, "402741")
    ridge.rect(x - 11, 72, 22, 6, "412a49")
    ridge.disc(x, 54, 6, "e7423d")
    ridge.disc(x, 54, 3, "fff0af")
for x in (65, 366, 434, 711, 1040, 1104, 1175, 1390, 1741, 1895, 1948):
    h = rng.uniform(19, 84)
    ridge.rect(x - 4, 214 - h, 8, h, "302740")
    for side in (-1, 1):
        y = 206 - h * rng.uniform(.25, .6)
        ridge.line((x, y), (x + 13 * side, y - 3), 6, "302740")
        ridge.line((x + 13 * side, y), (x + 13 * side, y - h * .29), 6, "302740")
ridge.mount("Transmitter ridge", y=288)

soil = Layer()
soil.rect(0, 0, 1024, 200, ["d9774d", "d9774d", "3c243e", "3c243e"])
for i in range(204):
    x, y = rng.uniform(8, 974), rng.uniform(9, 192)
    w = rng.uniform(4, 38)
    soil.fill([(x, y), (x + w, y), (x + w * .73, y + 3), (x + 4, y + 5)],
              rng.choice(["9a4943", "653442", "e98048"]))
soil.rect(0, 0, 1024, 18, "562e38")
soil.rect(0, 0, 1024, 11, "e67840")
soil.rect(0, 0, 1024, 5, "ffe59d")
for i in range(24):
    soil.rect(i * 42.6 + 6, 7, 21, 2, "ffb460")
soil.mount("Packed clay", y=552)

navy, blue, cyan, cream = "101c37", "125a83", "53fff0", "fff4dd"
wheel = Layer()
for i in range(56):
    a, b = math.tau * i / 56, math.tau * (i + 1) / 56
    for outer, inner, ink in [(0, .033, navy), (.033, .049, cream), (.049, .064, navy)]:
        wheel.fill([((radius - inset) * math.cos(t), (radius - inset) * math.sin(t))
                    for t, inset in [(a, outer), (b, outer), (b, inner), (a, inner)]], ink)
for i in range(10):
    a = math.tau * i / 10
    wheel.line((0, 0), (.218 * math.cos(a), .218 * math.sin(a)), .012, "7397af")
wheel.line((.21, -.12), (.24, -.01), .026, cyan)
wheel.disc(0, 0, .057, cream)
wheel.disc(0, 0, .032, navy)
wheel.mount("Alloy wheel", 1920, 648, 300)

for index in range(8):
    bike = Layer()
    crouch, tuck, trick, fall = (index == i for i in range(4, 8))
    def tube(a, b, weight, ink):
        bike.line(a, b, weight, ink)
        bike.disc(*a, weight / 2, ink, 12)
        bike.disc(*b, weight / 2, ink, 12)
    rear, front = (-axle, 0), (axle, 0)
    seat, crank, stem, bars = (-.3, -.42), (-.12, .01), (.27, -.38), (.34, -.66)
    if fall:
        seat, stem, bars = (-.34, -.16), (.26, -.12), (.39, -.22)
    if index == 0 or fall:
        frame = [(rear, seat), (rear, crank), (crank, seat), (seat, stem),
                 (crank, stem), (stem, front), (stem, bars)]
        for line, pigment in ((.074, navy), (.039, cyan)):
            for a, b in frame:
                tube(a, b, line, pigment)
        tube((seat[0] - .12, seat[1]), (seat[0] + .06, seat[1]), .068, navy)
        tube((bars[0] - .06, bars[1]), (bars[0] + .06, bars[1]), .056, navy)
        bike.disc(*crank, .101, navy)
        bike.disc(*crank, .068, cream)
        bike.mount("Bail frame" if fall else "Bike frame", 1736 if fall else 1576, 692, ppu)
        bike = Layer()
    hip, shoulder, head = (-.22, -.55), (.14, -.86), (.24, -.99)
    if crouch or tuck:
        hip, shoulder, head = (-.32, -.48), (.08, -.65), (.18, -.78)
    elif trick:
        hip, shoulder, head = (-.24, -.53), (-.08, -.91), (-.02, -1.08)
    elif fall:
        hip, shoulder, head = (-.27, -.18), (.13, -.23), (.4, -.31)
    phase = (index % 4) * math.pi / 2
    for side in (1, -1):
        foot = (crank[0] + side * .14 * math.cos(phase), crank[1] + side * .14 * math.sin(phase))
        knee = ((-.04 if tuck else .06) + side * .09, -.35 + side * .11 * math.sin(phase))
        if fall:
            foot, knee = (-.59 + side * .13, .15), (-.39, .03)
        tube(crank, foot, .033, navy)
        tube(hip, knee, .134, navy)
        tube(knee, foot, .099, navy)
        tube(hip, knee, .078, "326090" if side < 0 else blue)
        tube((foot[0] - .04, foot[1]), (foot[0] + .10, foot[1]), .069, cream)
    tube(hip, shoulder, .261, navy)
    tube(hip, shoulder, .206, "0ccbc9")
    tube(shoulder, (shoulder[0] - .068, shoulder[1] + .026), .165, cream)
    for side in (-1, 1):
        elbow = (shoulder[0] + .12 + side * .09, shoulder[1] + .23)
        hand = bars
        if trick and side == 1:
            elbow, hand = (-.34, -.94), (-.57, -1.14)
        if fall:
            elbow, hand = (.19, -.04), (.51, .12)
        for weight, ink in ((.105, navy), (.065, "ffcf49")):
            tube(shoulder, elbow, weight, ink)
            tube(elbow, hand, weight, ink)
        bike.disc(*hand, .064, navy)
    x, y = head
    bike.disc(x, y, .181, navy)
    bike.disc(x, y - .018, .15, cream)
    tube((x + .02, y), (x + .145, y), .13, navy)
    tube((x + .068, y - .023), (x + .15, y - .023), .051, cyan)
    tube((x - .16, y + .02), (x - .07, y - .134), .05, "ff7546")
    tube((x + .03, y - .108), (x + .215, y - .091), .049, cream)
    bike.mount(["Drive A", "Drive B", "Drive C", "Drive D", "Pump", "Tuck", "One-hander", "Bail"][index],
               128 + index * 256, 950, ppu)

flag = Layer()
flag.rect(9, 7, 5, 88, navy)
flag.rect(9, 7, 65, 39, navy)
for x in (21, 40):
    flag.line((x, 14), (x + 13, 27), 7, cyan)
    flag.line((x + 13, 27), (x, 39), 7, cyan)
flag.mount("Jump gate", 1100, 592)
trail = Layer()
for i in range(29):
    x = rng.uniform(9, 177)
    y = 66 - rng.uniform(0, 54) * (1 - x / 184)
    trail.disc(x, y, rng.uniform(1, 5), rng.choice(["fff4cc", "ed9459", "f89648"]), 6)
trail.mount("Roost", 1300, 593)

output = Path(sys.argv[sys.argv.index("--") + 1])
scene.render.filepath = "//ridge.png"
bpy.ops.wm.save_as_mainfile(filepath=str(output / "ridge.blend"), compress=True)
bpy.ops.render.render(write_still=True)
