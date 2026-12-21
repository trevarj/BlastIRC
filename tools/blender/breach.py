import math
from pathlib import Path
import sys

import bpy


bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.name = "Relay Below"
scene.render.engine = "CYCLES"
scene.cycles.device = "CPU"
scene.cycles.samples = 8
scene.cycles.max_bounces = 0
scene.cycles.use_denoising = False
scene.view_settings.view_transform = "Standard"
scene.render.film_transparent = True
scene.render.dither_intensity = 0
scene.render.resolution_x = scene.render.resolution_y = 256
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"
scene.render.image_settings.color_mode = "RGBA"
camera = bpy.data.cameras.new("Relay register")
camera.type = "ORTHO"
camera.ortho_scale = 256
camera.clip_end = 2048
scene.camera = bpy.data.objects.new(camera.name, camera)
scene.camera.location = (128, 128, 1200)
scene.collection.objects.link(scene.camera)
material = bpy.data.materials.new("Nickel and neon")
material.use_nodes = True
nodes = material.node_tree.nodes
nodes.clear()
ink = nodes.new("ShaderNodeVertexColor")
ink.layer_name = "Ink"
emit = nodes.new("ShaderNodeEmission")
material.node_tree.links.new(ink.outputs[0], emit.inputs[0])
material.node_tree.links.new(emit.outputs[0], nodes.new("ShaderNodeOutputMaterial").inputs[0])

black, coal, iron, nickel, white = "0c0d19", "242335", "474756", "9399a8", "fcf1d8"
garnet, red, rust, gold, mint, cyan = "622534", "bb3b32", "e15e32", "ffba3b", "94fff0", "1bcce6"
vertices, faces, colors = [], [], []


def face(points, color, light=1):
    start = len(vertices)
    vertices.extend((x, -y, z) for x, y, z in points)
    faces.append(tuple(range(start, len(vertices))))
    colors.extend([*(light * (v / 255) ** 2.2 for v in bytes.fromhex(color)), 1.] * len(points))


def plate(x, y, w, h, color, bevel=0):
    z = len(faces)
    if bevel:
        a, b = x + w, y + h
        k = bevel
        rim = [(x+k,y), (a-k,y), (a,y+k), (a,b-k), (a-k,b), (x+k,b), (x,b-k), (x,y+k)]
        top = [(u + (x+w/2-u)*2*k/w, v + (y+h/2-v)*2*k/h, z+.8) for u, v in rim]
        for i, light in enumerate((1.8, 1.1, .53, .33, .24, .45, .84, 1.4)):
            j = (i+1) % 8
            face([(*rim[i],z), (*rim[j],z), top[j], top[i]], color, light)
        face(top, color)
    else:
        face([(x,y,z), (x+w,y,z), (x+w,y+h,z), (x,y+h,z)], color)


def mount(tile, name):
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata(vertices, [], faces)
    mesh.materials.append(material)
    mesh.color_attributes.new(name="Ink", type="FLOAT_COLOR", domain="CORNER").data.foreach_set("color", colors)
    mesh.update()
    model = bpy.data.objects.new(name, mesh)
    model.location = (tile % 4 * 64, 256 - tile // 4 * 64, 0)
    scene.collection.objects.link(model)
    vertices.clear()
    faces.clear()
    colors.clear()


for tile in (0, 1, 2, 3, 7):
    plate(0, 0, 64, 64, black)
    if tile == 2:
        plate(1, 1, 62, 62, "444052", 2)
        for x in (4, 51):
            for y in range(6, 60, 6):
                plate(x, y, 9, 3, coal)
        for x in (15, 47):
            plate(x, 3, 1, 58, nickel)
        for y in (5, 57):
            plate(27, y, 10, 2, rust)
    elif tile in (3, 7):
        tint = gold if tile == 3 else mint
        for x in (1, 33):
            plate(x, 0, 30, 64, iron, 3)
            for y in range(7, 64, 9):
                plate(x+3, y, 24, 2, coal)
        for x in (2, 59):
            plate(x, 4, 3, 56, tint)
        plate(17, 15, 30, 31, black, 3)
        if tile == 3:
            plate(27, 21, 10, 14, tint, 2)
            plate(30, 24, 4, 9, black)
            plate(23, 29, 18, 11, tint, 1)
            plate(31, 32, 2, 5, coal)
        else:
            for i in range(8):
                plate(25+i, 21+i, 5, 3, tint)
                plate(25+i, 37-i, 5, 3, tint)
    else:
        plate(1, 2, 62, 59, garnet, 2)
        plate(5, 4, 54, 51, red, 4)
        for x in (0, 57):
            plate(x, 1, 7, 62, iron, 2)
            for y in (6, 48, 56):
                plate(x+2, y, 3, 3, nickel)
        plate(9, 5, 46, 4, coal)
        plate(14, 5, 36, 2, gold if not tile else mint)
        plate(10, 13, 44, 29, coal, 3)
        if tile:
            plate(13, 16, 38, 22, "09405a", 2)
            for x in range(16, 49, 2):
                plate(x, 26 + round(5*math.sin(x*.49)), 2, 3, mint)
            plate(16, 34, 19, 1, cyan)
        else:
            for y in range(17, 40, 4):
                plate(14, y, 36, 3, black)
                plate(14, y, 36, 1, nickel)
        for y in (45, 54):
            plate(6, y, 52, 7, iron, 2)
        for x in (9, 49):
            plate(x, 44, 6, 18, garnet, 1)
    mount(tile, ["Louvre", "Oscilloscope", "Walkway", "Interlock", "", "", "", "Open relay"][tile])

for tile in (4, 5, 6):
    for x in (3, 43):
        plate(x, 18 if tile != 6 else 42, 18, 16, iron, 4)
        plate(x+4, 24 if tile != 6 else 48, 10, 5, cyan if tile != 6 else garnet, 1)
        if tile != 6:
            plate(x+2, 31, 14, 12, coal, 3)
            plate(x+5, 39, 8, 10, cyan, 3)
            plate(x+7, 41, 4, 11, mint, 1)
    if tile == 6:
        plate(11, 45, 40, 13, garnet, 4)
        plate(18, 40, 26, 13, iron, 3)
    else:
        plate(12, 8, 40, 40, black, 6)
        plate(14, 7, 36, 38, rust if tile == 4 else gold, 7)
        plate(21, 36, 22, 17, iron, 4)
        for x in range(25, 41, 4):
            plate(x, 40, 2, 8, black)
        plate(12, 16, 40, 19, coal, 4)
        plate(16, 20, 32, 10, black, 2)
        plate(18, 23, 28, 4, red if tile == 4 else gold)
        plate(25, 19, 14, 13, "ff4638" if tile == 4 else white, 3)
        plate(29, 21, 6, 8, gold if tile == 4 else red, 1)
        for x in (14, 45):
            plate(x, 3, 5, 14, nickel, 1)
        if tile == 5:
            for x in (2, 54):
                plate(x, 16, 8, 17, gold, 2)
                plate(x+2, 19, 4, 11, white)
    mount(tile, ["Sentinel", "Charging", "Scrap"][tile-4])

for tile in (8, 9, 10):
    plate(5, 16, 54, 41, coal, 4)
    plate(8, 18, 48, 33, [white, iron, gold][tile-8], 4)
    if tile == 8:
        plate(27, 21, 10, 27, red)
        plate(18, 30, 28, 9, red)
    elif tile == 9:
        for x in (16, 28, 40):
            plate(x, 22, 8, 24, cyan, 2)
            plate(x+2, 24, 4, 12, mint)
    else:
        plate(11, 23, 42, 6, coal)
        plate(15, 34, 14, 10, white, 2)
        for x in (35, 40, 45):
            plate(x, 36, 3, 7, garnet)
    mount(tile, ["First aid", "Power cells", "Relay pass"][tile-8])

for size, ink in ((30, rust), (22, gold), (12, white)):
    for i in range(12):
        a, b = i * math.tau / 12, (i+1) * math.tau / 12
        z = len(faces)
        face([(32,32,z), (32+size*math.cos(a),32+size*math.sin(a),z),
              (32+size*.38*math.cos(b),32+size*.38*math.sin(b),z)], ink)
mount(11, "Arc flash")
for x in (21, 77):
    plate(x, 41, 30, 27, garnet, 7)
    plate(x+4, 34, 22, 27, iron, 6)
plate(39, 5, 50, 62, black, 10)
plate(43, 6, 42, 59, nickel, 8)
plate(46, 10, 36, 55, coal, 6)
plate(51, 15, 26, 50, iron, 4)
for x in (39, 82):
    plate(x, 25, 7, 40, rust, 2)
for y in range(19, 42, 6):
    plate(55, y, 18, 4, black)
    plate(58, y, 12, 2, cyan)
plate(46, 46, 36, 18, coal, 3)
plate(51, 50, 26, 7, black)
plate(53, 52, 22, 3, mint)
mount(12, "Induction driver")

output = Path(sys.argv[sys.argv.index("--") + 1])
scene.render.filepath = "//vault.png"
bpy.ops.wm.save_as_mainfile(filepath=str(output / "vault.blend"), compress=True)
bpy.ops.render.render(write_still=True)
