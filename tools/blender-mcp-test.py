import asyncio
import shutil
import struct
import sys
import tempfile
from pathlib import Path

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client


SCENE = '''
import sys
from pathlib import Path

import bpy

output = Path(sys.argv[sys.argv.index("--") + 1])
scene = bpy.context.scene
scene.name = "MCP Smoke"
scene.render.resolution_x = 16
scene.render.resolution_y = 12
scene.render.resolution_percentage = 100
scene.cycles.samples = 1
bpy.ops.wm.save_as_mainfile(filepath=str(output / "smoke.blend"))
'''


async def test_mcp(workspace):
    script = "tools/blender/smoke.py"
    (workspace / script).parent.mkdir(parents=True)
    (workspace / script).write_text(SCENE, encoding="utf-8")
    (workspace / "other").mkdir()

    server = StdioServerParameters(
        command=sys.executable,
        args=[
            str(Path(__file__).resolve().with_name("blender-mcp.py")),
            "--blender", shutil.which("blender"), "--sandbox", shutil.which("bwrap"),
            "--trust-script", script,
        ],
        cwd=workspace,
    )
    async with stdio_client(server) as (reader, writer), ClientSession(reader, writer) as session:
        async def call(tool, **args):
            result = await session.call_tool(tool, args)
            assert not result.is_error, result
            return result.structured_content

        async def reject(tool, message, **args):
            result = await session.call_tool(tool, args)
            assert result.is_error and any(message in getattr(item, "text", "") for item in result.content), result

        initialized = await session.initialize()
        (workspace / "output/link").symlink_to(workspace / "other", target_is_directory=True)
        allowed = await call("list_blender_scripts")
        assert allowed == {"scripts": [script]}, allowed
        await reject("run_blender_script", "Script is not trusted", script="tools/blender/other.py", output_dir="output/blocked")
        for destination, message in [
            ("output/../escape", "checkout-relative path"),
            ("output//malformed", "checkout-relative path"),
            (str(workspace / "outside"), "checkout-relative path"),
            ("other/off-limits", "Output must be under output/"),
            ("output/link/escape", "Symlinks are not allowed"),
        ]:
            await reject("run_blender_script", message, script=script, output_dir=destination)

        authored = await call("run_blender_script", script=script, output_dir="output/scene")
        assert authored == {"output_dir": "output/scene", "files": ["smoke.blend"]}, authored
        blend_file = "output/scene/smoke.blend"
        await reject("inspect_blend", "checkout-relative path", blend_file="../outside.blend")
        inspected = await call("inspect_blend", blend_file=blend_file)
        assert inspected["active_scene"] == "MCP Smoke" and inspected["scenes"][0]["objects"]["CAMERA"] == 1, inspected

        rendered = await call("render_blend", blend_file=blend_file, output_dir="output/render")
        assert rendered == {"output_dir": "output/render", "files": ["render.png"]}, rendered
        with (workspace / "output/render/render.png").open("rb") as png:
            header = png.read(24)
        assert header[:8] == b"\x89PNG\r\n\x1a\n" and struct.unpack(">II", header[16:24]) == (16, 12), header
        await reject("render_blend", "Output already exists", blend_file=blend_file, output_dir="output/render")
        assert not list((workspace / "other").iterdir())
        assert sorted(path.name for path in (workspace / "output").iterdir()) == ["link", "render", "scene"]
        print(f"MCP {initialized.protocol_version}: Blender {inspected['blender_version']} saved, inspected, and rendered 16x12 PNG; invalid paths rejected")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="blastirc-blender-mcp-test-") as temp:
        asyncio.run(test_mcp(Path(temp).resolve()))
