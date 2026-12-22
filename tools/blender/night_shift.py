"""Night Shift: orthographic snowpark, articulated rider turntables and contact effects."""

import math
from math import cos, sin, tau
from pathlib import Path
import random
import re
import sys

import bpy
from mathutils import Vector


source = Path("src/games/halfpipe.hpp").read_text(encoding="utf-8")

def dimension(name):
    value = re.search(rf"\b{name}\s*=\s*(\d+(?:\.\d+)?)f?[,;]", source)[1]
    return float(value) if "." in value else int(value)


width, height = dimension("atlasWidth"), dimension("atlasHeight")
cell, views = dimension("cell"), dimension("views")
contact, row = dimension("contact"), dimension("firstRow")
floor, panorama = dimension("floorY"), dimension("panorama")
scale = dimension("pixelsPerMetre")
gravity = dimension("earthGravity")
wall = dimension("wallHeight") * scale
radius = dimension("radius") * scale
span = dimension("width") * scale / 2
centre = width / 2
lip = floor - wall
rng = random.Random(931)

bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.name = "Night Shift"
scene.unit_settings.system = "METRIC"
scene.unit_settings.scale_length = 1 / scale
scene.gravity = (0, -gravity * scale, 0)
scene.render.engine = "CYCLES"
scene.cycles.device = "CPU"
scene.cycles.samples = 4
scene.cycles.seed = 123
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
scene.render.image_settings.color_depth = "8"
scene.render.image_settings.compression = 85
camera = bpy.data.cameras.new("Registration")
camera.type = "ORTHO"
camera.ortho_scale = width
camera.clip_end = 4096
scene.camera = bpy.data.objects.new(camera.name, camera)
scene.collection.objects.link(scene.camera)
scene.camera.location = (centre, height / 2, 3000)


def material(name, shaded):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    nodes = mat.node_tree.nodes
    nodes.clear()
    link = mat.node_tree.links.new
    pigment = nodes.new("ShaderNodeVertexColor")
    pigment.layer_name = "Pigment"
    emission = nodes.new("ShaderNodeEmission")
    link(pigment.outputs[0], emission.inputs[0])
    if shaded:
        dot = nodes.new("ShaderNodeVectorMath")
        dot.operation = "DOT_PRODUCT"
        dot.inputs[1].default_value = (-.43, .56, .71)
        link(nodes.new("ShaderNodeNewGeometry").outputs["Normal"], dot.inputs[0])
        light = nodes.new("ShaderNodeMath")
        light.operation = "MULTIPLY_ADD"
        light.inputs[1].default_value = .46
        light.inputs[2].default_value = .78
        link(dot.outputs["Value"], light.inputs[0])
        link(light.outputs[0], emission.inputs[1])
    link(emission.outputs[0], nodes.new("ShaderNodeOutputMaterial").inputs[0])
    return mat


sky = material("Polar light", False)
suit = material("Softbox and moon bounce", True)


def rgba(hex_value):
    return tuple((v / 255) ** 2.2 for v in bytes.fromhex(hex_value)) + (1.,)


class Model:
    def __init__(self):
        self.points = []
        self.faces = []
        self.colors = []

    def polygon(self, points, colors):
        start = len(self.points)
        self.points.extend(points)
        self.faces.append(tuple(range(start, len(self.points))))
        if isinstance(colors, str):
            colors = [colors] * len(points)
        for color in colors:
            self.colors.extend(rgba(color))

    def build(self, name, mat):
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata(self.points, [], self.faces)
        mesh.materials.append(mat)
        pigment = mesh.color_attributes.new(name="Pigment", type="FLOAT_COLOR", domain="CORNER")
        pigment.data.foreach_set("color", self.colors)
        mesh.update()
        return mesh


def instance(mesh, name, x=0, y=0, yaw=0):
    obj = bpy.data.objects.new(name, mesh)
    scene.collection.objects.link(obj)
    obj.location = (x, height - y, 0)
    obj.rotation_euler.y = yaw


class Scenery(Model):
    def shape(self, points, colors):
        z = len(self.faces) * .01
        self.polygon([(x, -y, z) for x, y in points], colors)

    def rect(self, x, y, w, h, color):
        self.shape([(x, y), (x, y + h), (x + w, y + h), (x + w, y)], color)

    def disc(self, x, y, r, color, sides=18):
        self.shape([(x + r * cos(i * tau / sides), y + r * sin(i * tau / sides))
                    for i in range(sides)], color)

    def stroke(self, a, b, weight, color):
        u, v = a
        x, y = b
        k = weight * .5 / math.hypot(x - u, y - v)
        i, j = (y - v) * k, (u - x) * k
        self.shape([(u + i, v + j), (x + i, y + j), (x - i, y - j), (u - i, v - j)], color)


park = Scenery()
park.rect(0, 0, width, panorama, ["10152f", "52649a", "52649a", "10152f"])
for i in range(125):
    park.disc(rng.uniform(3, width - 3), rng.uniform(4, 154), rng.uniform(.45, 1.65),
              rng.choice(["e6feff", "7b9cc9", "7197b8"]), 6)
for x in range(0, width, 16):
    def ribbon(t):
        return 96 + 18 * sin(.009 * t) + 10 * cos(.018 * t)
    y1, y2 = ribbon(x), ribbon(x + 16)
    park.shape([(x, y1 - 35), (x, y1), (x + 16, y2), (x + 16, y2 - 35)],
               ["1f2c51", "327789", "327789", "1f2c51"])
for r, color in [(36, "29416b"), (29, "40668d"), (23, "d7f6fb"), (20, "fff3d4")]:
    park.disc(centre + 142, 49, r, color, 48)
for i in range(2):
    for x in range(-40, width + 140, 112):
        peak = x + rng.uniform(-42, 42)
        y = rng.uniform(48, 105) + i * 58
        w = rng.uniform(112, 212)
        park.shape([(peak, y), (peak - w, 235), (peak + w, 235)], ["455b85", "233653", "253350"])
        park.shape([(peak, y), (peak - 17, y + 52), (peak + w, 235)], "243653")
        park.shape([(peak, y), (peak - .28 * w, y + (235 - y) * .28),
                    (peak - 11, y + 22), (peak - 15, y + 40), (peak + 13, y + 23),
                    (peak + .16 * w, y + (235 - y) * .16)], "859cc0" if i == 0 else "5d799c")


def spruce(x, y, h, color):
    park.rect(x - .03 * h, y - h * .7, .06 * h, h * .7, color)
    for j in range(3):
        w = (.13 + j * .045) * h
        top = y - h + j * h * .22
        park.shape([(x, top), (x - w, top + .43 * h), (x + w, top + .43 * h)], color)
        park.shape([(x, top), (x - w * .84, top + .36 * h), (x, top + .23 * h)], "466084")


for x in range(-10, width + 24, 16):
    spruce(x + rng.uniform(-8, 8), 214, rng.uniform(22, 74), "142941")
park.rect(0, 209, width, 71, ["45688b", "16233c", "16233c", "45688b"])
for side in (-1, 1):
    edge = centre + side * span
    def sx(d):
        return edge + side * d
    for x in (322, 460, 531, 118):
        spruce(sx(x), 226, rng.uniform(88, 143), "0f2039")
    for x in (277, 409):
        park.rect(sx(x) - 53, 146, 106, 59, "18263e")
        park.shape([(sx(x) - 72, 152), (sx(x), 111), (sx(x) + 72, 152)], "203859")
        park.stroke((sx(x) - 72, 152), (sx(x), 111), 8, "a7c7db")
        park.stroke((sx(x), 111), (sx(x) + 72, 152), 8, "658caf")
        for j in range(-2, 3):
            park.rect(sx(x) + j * 18 - 6, 166, 12, 16, rng.choice(["ffcf7e", "daa270", "5b6b85"]))
    for j in range(18):
        x = sx(rng.uniform(98, 620))
        park.rect(x, rng.uniform(223, 270), rng.uniform(6, 68), 1.5, "4d6f91")
    park.shape([(sx(4), lip + 4), (sx(104), lip + 4), (sx(178), 210), (sx(2), floor)],
               ["294460", "26405f", "101c31", "1d3453"])
    for j in range(4):
        park.stroke((sx(48), lip + 15 + j * 39), (sx(103 + j * 14), lip + 51 + j * 39), 6, "3e6183")
        park.stroke((sx(103 + j * 14), lip + 15 + j * 39), (sx(48), lip + 51 + j * 39), 5, "375575")
    park.rect(sx(51), lip, 5, 202, "6491ae")
    park.stroke((sx(105), lip), (sx(176), 212), 5, "699cbc")
    park.stroke((sx(112), lip), (sx(184), 208), 3, "b7e3ed")
    park.stroke((sx(0), lip + 5), (sx(119), lip + 5), 14, "94bfdb")
    park.stroke((sx(0), lip), (sx(119), lip), 5, "e6fcff")
    for j in range(6):
        park.rect(sx(14 + j * 17), lip + 15, 8, 4, "fdac55")
    post = sx(189)
    park.rect(post - 3, 69, 6, 151, "162641")
    park.rect(post - 2, 68, 2, 149, "799db8")
    park.rect(post - 29, 45, 58, 28, "172b40")
    for j in range(4):
        for k in range(2):
            park.rect(post + j * 13 - 24, 49 + 11 * k, 10, 8, "ffebbd")


profile = [(span, lip), (span, floor - radius)]
for i in range(1, 65):
    a = (1 - i / 64) * math.pi / 2
    profile.append((span - radius + radius * sin(a), floor - radius + radius * cos(a)))
profile = [(centre - x, y) for x, y in profile] + [(centre + x, y) for x, y in reversed(profile)]


def snow_edge(point, inset):
    x, y = point
    dx = x - centre
    offset = math.copysign(max(0, abs(dx) - span + radius) / radius, dx)
    return x + inset * offset, y + inset * math.sqrt(max(0, 1 - offset * offset))


for a, b in zip(profile, profile[1:]):
    for top, bottom, c1, c2 in [(0, 4, "f1ffff", "ccf8ff"), (4, 10, "85d9f9", "449ce5"),
                                 (10, 14, "203c80", "274d96"), (14, 34, "a6d7f1", "678bb8"),
                                 (34, 57, "5785ac", "283e61")]:
        park.shape([snow_edge(a, top), snow_edge(a, bottom), snow_edge(b, bottom), snow_edge(b, top)],
                   [c1, c2, c2, c1])
for p in profile[::5]:
    park.stroke(snow_edge(p, 16), snow_edge(p, 26), 2, "c9eef8")
for x in (centre - span, centre + span):
    park.disc(x, lip, 5.2, "132543")
    park.disc(x, lip, 3.2, "ffbf62")
instance(park.build("Night Shift | Superpipe profile", sky), "Snowpark")


class Rider(Model):
    def solid(self, center, size, tint, sides=12, rings=7):
        x, y, z = center
        w, h, d = size
        def point(i, j):
            phi = (j / rings - .5) * math.pi
            a = tau * i / sides
            return (x + w * sin(a) * cos(phi), y + h * sin(phi), z + d * cos(a) * cos(phi))
        for j in range(rings):
            for i in range(sides):
                face = [point(i, j), point(i + 1, j), point(i + 1, j + 1), point(i, j + 1)]
                if j == 0:
                    del face[0]
                elif j == rings - 1:
                    del face[-1]
                self.polygon(face, tint)

    def limb(self, start, end, size, tint):
        a, b = Vector(start), Vector(end)
        axis = (b - a).normalized()
        u = axis.orthogonal().normalized() * size
        v = axis.cross(u)
        ring = [u * cos(i * tau / 9) + v * sin(i * tau / 9) for i in range(9)]
        for i in range(9):
            p, q = ring[i - 1], ring[i]
            self.polygon([a + p, a + q, b + q, b + p], tint)
        self.solid(end, (size, size, size), tint, 9, 4)

    def board(self):
        sections = [(-56, 9, 3), (-50, 5, 8), (-39, 3.4, 9), (0, 3.4, 8),
                    (39, 3.4, 9), (50, 5, 8), (56, 10, 3)]
        for (x, y, d), (u, v, e) in zip(sections, sections[1:]):
            for side in (-1, 1):
                self.polygon([(x, y, side * d), (u, v, side * e), (u, v - 4.5, side * e),
                              (x, y - 4.5, side * d)], "ff4f52")
            for level, color in [(0, "ffad68"), (-4.5, "b91c52")]:
                self.polygon([(x, y + level, -d), (x, y + level, d),
                              (u, v + level, e), (u, v + level, -e)], color)

    def pose(self, index):
        self.board()
        hips = [(0, 36, 0), (-6, 23, 0), (0, 24, 0), (-4, 19, 0), (-17, 15, 0)][index]
        shoulders = [(5, 62, 1), (9, 45, 6), (0, 45, 7), (10, 39, 8), (4, 17, 3)][index]
        head = [(10, 78, 3), (18, 60, 9), (5, 59, 10), (15, 53, 10), (25, 16, 5)][index]
        navy, lining, coat = "13233e", "254064", "ff9f1e"
        for side in (-1, 1):
            foot = (side * 16, 8, 1)
            knee = (side * 21 + (6 if index == 1 else 0), 20 if index == 0 else 15, 8)
            self.limb((hips[0] + side * 4, hips[1], 0), knee, 7.7, lining)
            self.limb(knee, foot, 6, navy)
            self.solid(foot, (10, 5, 7.5), navy)
            self.solid((foot[0], 10, 2), (7, 2, 8), "84eef2")
        self.solid(hips, (13, 9, 10), navy)
        self.limb(hips, shoulders, 12.5, coat)
        hx, hy, hz = head
        sx, sy, sz = shoulders
        self.solid((sx, sy + 2, sz), (15, 7, 11), "f35837")
        for side in (-1, 1):
            elbow = (sx + side * 22, sy - 5, sz + 3)
            hand = (sx + side * 36, sy + side * 2, sz + 5)
            if index == 1:
                hand = (sx + side * 27, sy - 16, sz + 12)
            elif index == 2:
                elbow = (sx + side * 19, sy - 9, sz + 5)
                hand = (side * 14, 22, 16)
            elif index == 3:
                elbow = (sx + side * 16, sy - side * 14, sz + 4)
                hand = (29, 7, 12) if side > 0 else (-32, 63, 15)
            elif index == 4:
                hand = (sx + side * 30, 7, sz + 12)
            self.limb((sx + side * 7, sy, sz), elbow, 6.4, coat)
            self.limb(elbow, hand, 5.4, "ffd35d")
            self.solid(hand, (6, 6.5, 6), navy)
        self.solid(head, (16, 16.8, 15), navy, 16)
        self.solid((hx, hy + 4, hz), (16.7, 14, 15.8), "f6ede6", 16)
        self.solid((hx + 3, hy, hz + 6), (16, 9.2, 12), navy, 16)
        self.solid((hx + 4, hy + 1, hz + 8), (14.5, 6.9, 11), "19b6d0", 16)
        self.solid((hx + 4, hy + 4, hz + 15), (10, 1.7, 3.5), "b4fff9")
        self.solid((hx - 12, hy - 2, hz), (5.8, 6.8, 7), "f56b37")


for j, name in enumerate(("Carve", "Load", "Tuck", "Grab", "Bail")):
    rider = Rider()
    rider.pose(j)
    model = rider.build(name, suit)
    for i in range(views if j != 4 else 1):
        instance(model, f"{name} | {i}", (i + .5) * cell, row + j * cell + contact, tau * i / views)

spray = Scenery()
for i in range(32):
    x = rng.uniform(9, 114)
    y = 93 - (1 - x / 120) ** 2 * rng.uniform(10, 80)
    spray.disc(x, y, rng.uniform(1, 4), rng.choice(["79d6ef", "b3e8fa", "ffffff"]), 7)
instance(spray.build("Powder", sky), "Powder", cell, row + 4 * cell)
for i, color in enumerate(["73ffcf", "ffbf67"]):
    guide = Scenery()
    for x in range(10, 115, 16):
        guide.rect(x, contact - 5, 10, 4, color)
    for side in (-1, 1):
        x = cell / 2 + side * 47
        guide.stroke((x, contact - 19), (x - side * 8, contact - 11), 4, color)
        guide.stroke((x, contact - 19), (x + side * 8, contact - 11), 4, color)
    instance(guide.build("Return edge", sky), "Return edge", (2 + i) * cell, row + 4 * cell)

def steering_sprite(model, name, column):
    instance(model.build(name, suit), name, (dimension(column) + .5) * cell,
             row + dimension("steeringRow") * cell + contact)


edge = Model()
edge.polygon([(-61, -1, 2), (-34, -4, 2), (7, -1, 3), (41, 4, 3), (6, 8, 6),
              (-32, 1, 4)], ["3d779b", "539dc2", "69c8e4", "ffeeab", "f6d778", "bbf8fd"])
edge.polygon([(-46, 0, 5), (3, 4, 6), (33, 5, 6), (1, 10, 7)],
             ["81c4dc", "ffdb7a", "ffffde", "fce5a1"])
for x, y, length in [(-52, 6, 8), (-42, 11, 12), (-30, 15, 7), (-18, 19, 6), (-8, 12, 11)]:
    edge.polygon([(x, y, 8), (x - length * .5, y + 1, 9), (x + length * .5, y + 5, 7)],
                 ["fead59", "acdcff", "fff6cb"])
steering_sprite(edge, "Steering | snow edge pressure", "edgeCell")

drift = Model()
for y, length in [(9, 49), (22, 34)]:
    drift.polygon([(-57, y + 1, 1), (-57 + length, y - 3, 8), (-48 + length, y + 2, 7),
                   (-57 + length, y + 6, 8)], ["325578", "93d9fb", "e4fcff", "7ebbe0"])
drift.polygon([(-2, 29, 6), (9, 26, 8), (14, 30, 7), (8, 33, 8)],
              ["549bca", "90deff", "d9faff", "9ae5ff"])
steering_sprite(drift, "Steering | normal air drift", "driftCell")

orbit = Model()
for start, end, span_x, span_y, y in [(0, 23, 50, 14, 6), (26, 46, 39, 10, 17)]:
    def point(t, inset):
        return ((span_x - inset) * cos(t), y + (span_y - inset) * sin(t), 12 * sin(t))
    for i in range(start, end):
        a, b = i * tau / 48, (i + 1) * tau / 48
        orbit.polygon([point(a, 0), point(b, 0), point(b, 4), point(a, 4)],
                      ["3bcabf", "75ffe2", "bafff7", "77ffe9"])
for x, y in [(-51, 8), (-36, 24), (38, 1), (53, 15)]:
    orbit.polygon([(x - 4, y, 7), (x, y - 3, 8), (x + 5, y, 10), (x, y + 4, 8)], "97ffed")
steering_sprite(orbit, "Steering | Low G slipstream", "lowGCell")

output = Path(sys.argv[sys.argv.index("--") + 1])
scene.render.filepath = "//night-shift.png"
bpy.ops.wm.save_as_mainfile(filepath=str(output / "night-shift.blend"), compress=True)
bpy.ops.render.render(write_still=True)
