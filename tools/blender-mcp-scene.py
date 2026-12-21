import json
import sys
from collections import Counter
from pathlib import Path

import bpy


def inspect_scene(output):
    report = {
        "blender_version": bpy.app.version_string,
        "active_scene": bpy.context.scene.name,
        "scenes": [
            {
                "name": scene.name,
                "camera": scene.camera.name if scene.camera else None,
                "engine": scene.render.engine,
                "objects": dict(Counter(obj.type for obj in scene.objects)),
            }
            for scene in bpy.data.scenes
        ],
    }
    Path(output).write_text(json.dumps(report), encoding="utf-8")


def render_scene(output):
    scene = bpy.context.scene
    if scene.camera is None:
        raise ValueError(f"Scene {scene.name!r} has no active camera")
    scene.render.engine = "CYCLES"
    scene.cycles.device = "CPU"
    scene.cycles.samples = min(scene.cycles.samples, 16)
    render = scene.render
    scale = min(render.resolution_percentage / 100, 1024 / max(render.resolution_x, render.resolution_y))
    render.resolution_percentage = 100
    render.resolution_x = max(4, round(render.resolution_x * scale))
    render.resolution_y = max(4, round(render.resolution_y * scale))
    render.image_settings.file_format = "PNG"
    render.use_multiview = False
    render.use_file_extension = True
    render.filepath = output
    bpy.ops.render.render(write_still=True)


operation, output = sys.argv[sys.argv.index("--") + 1:]
{"inspect": inspect_scene, "render": render_scene}[operation](output)
