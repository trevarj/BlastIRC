import argparse
import asyncio
import ctypes
import errno
import json
import os
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

from mcp.server import MCPServer
from mcp.server.mcpserver.exceptions import ToolError


JOB_TIMEOUT = 300
AT_FDCWD = -100
RENAME_NOREPLACE = 1
renameat2 = ctypes.CDLL(None, use_errno=True).renameat2
renameat2.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]


def publish_directory(source, destination):
    if renameat2(AT_FDCWD, os.fsencode(source), AT_FDCWD, os.fsencode(destination), RENAME_NOREPLACE):
        error = ctypes.get_errno()
        if error == errno.EEXIST:
            raise ToolError(f"Output already exists: {destination.name}")
        raise OSError(error, os.strerror(error), destination)


class BlenderJobs:
    def __init__(self, workspace, output_root, blender, sandbox, trusted_scripts):
        self.workspace = workspace
        self.output_root = self.path(output_root)
        self.blender = blender
        self.sandbox = sandbox
        self.scene_helper = Path(__file__).resolve().with_name("blender-mcp-scene.py")
        self.scripts = {}
        for name in trusted_scripts:
            path = self.path(name)
            if not name.startswith("tools/blender/") or path.suffix != ".py" or not path.is_file():
                raise ValueError(f"Expected a scene script under tools/blender/: {name}")
            self.scripts[name] = path.read_bytes()
        self.output_root.mkdir(exist_ok=True)

    def path(self, name):
        if "\0" in name or any(not part or part.startswith(".") for part in name.split("/")):
            raise ToolError(f"Expected a visible checkout-relative path: {name!r}")
        path = self.workspace / name
        if path.resolve() != path:
            raise ToolError(f"Symlinks are not allowed in checkout paths: {name}")
        return path

    def blend_path(self, name):
        path = self.path(name)
        if path.suffix != ".blend" or not path.is_file():
            raise ToolError(f"Expected an existing .blend file: {name}")
        return f"/workspace/{name}"

    def destination(self, name):
        path = self.path(name)
        if self.output_root not in path.parents:
            raise ToolError(f"Output must be under {self.output_root.relative_to(self.workspace)}/")
        if path.exists():
            raise ToolError(f"Output already exists: {name}")
        if not path.parent.is_dir():
            raise ToolError(f"Output parent must already exist: {path.parent.relative_to(self.workspace)}")
        return path

    async def run(self, scratch, *args):
        process = await asyncio.create_subprocess_exec(
            self.sandbox,
            "--unshare-all", "--die-with-parent", "--new-session", "--clearenv",
            "--ro-bind", "/nix/store", "/nix/store",
            "--ro-bind", str(self.workspace), "/workspace",
            "--ro-bind", str(self.scene_helper), "/blender-mcp-scene.py",
            "--bind", str(scratch), "/job",
            "--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp",
            "--dir", "/home/blender", "--setenv", "HOME", "/home/blender",
            "--setenv", "TMPDIR", "/tmp", "--setenv", "LC_ALL", "C.UTF-8",
            "--chdir", "/workspace", "--",
            self.blender,
            "--background", "--factory-startup", "--disable-autoexec", "--offline-mode",
            "--threads", "4", "--python-exit-code", "1", *args,
            stdin=subprocess.DEVNULL, stdout=sys.stderr,
        )
        try:
            if await asyncio.wait_for(process.wait(), JOB_TIMEOUT):
                raise ToolError(f"Headless Blender exited with code {process.returncode}; see server stderr")
        except TimeoutError:
            raise ToolError(f"Headless Blender timed out after {JOB_TIMEOUT} seconds; see server stderr") from None
        finally:
            if process.returncode is None:
                process.kill()
                await process.wait()

    async def produce(self, name, args, script=None):
        destination = self.destination(name)
        with tempfile.TemporaryDirectory(prefix=".blender-mcp-", dir=destination.parent) as temp:
            scratch = Path(temp)
            output = scratch / "output"
            output.mkdir()
            if script is not None:
                (scratch / "script.py").write_bytes(script)
            await self.run(scratch, *args)
            if not stat.S_ISDIR(output.lstat().st_mode):
                raise ToolError("Blender job replaced its output directory")
            files = []
            for path in output.rglob("*"):
                mode = path.lstat().st_mode
                if stat.S_ISREG(mode):
                    files.append(path.relative_to(output).as_posix())
                elif not stat.S_ISDIR(mode):
                    raise ToolError("Blender output may contain only files and directories")
            if not files:
                raise ToolError("Blender job produced no files")
            publish_directory(output, destination)
        return {"output_dir": name, "files": sorted(files)}


def create_server(jobs):
    server = MCPServer(
        "BlastIRC Blender",
        instructions=(
            "Local Blender asset authoring in the BlastIRC checkout. Paths are checkout-relative. "
            "Approve scripts with --trust-script at server launch. Output directories must be new, "
            "inside the configured --output-root, with an existing parent."
        ),
    )

    @server.tool()
    def list_blender_scripts() -> dict[str, list[str]]:
        """List scene scripts explicitly trusted for this server process."""
        return {"scripts": sorted(jobs.scripts)}

    @server.tool()
    async def run_blender_script(script: str, output_dir: str) -> dict[str, str | list[str]]:
        """Run an approved scene script headlessly. Its only argument after -- is the fresh output directory."""
        if script not in jobs.scripts:
            raise ToolError(f"Script is not trusted by this server: {script}")
        return await jobs.produce(
            output_dir, ("--python", "/job/script.py", "--", "/job/output"), jobs.scripts[script],
        )

    @server.tool()
    async def inspect_blend(blend_file: str) -> dict[str, object]:
        """Inspect an existing checkout .blend file: Blender version, scenes, camera, engine, and object types."""
        blend = jobs.blend_path(blend_file)
        with tempfile.TemporaryDirectory(prefix="blender-mcp-") as temp:
            scratch = Path(temp)
            await jobs.run(scratch, blend, "--python", "/blender-mcp-scene.py", "--", "inspect", "/job/scene.json")
            return json.loads((scratch / "scene.json").read_text(encoding="utf-8"))

    @server.tool()
    async def render_blend(blend_file: str, output_dir: str) -> dict[str, str | list[str]]:
        """Render the active camera to render.png with CPU Cycles (16 samples, max 1024 px per side)."""
        blend = jobs.blend_path(blend_file)
        return await jobs.produce(
            output_dir, (blend, "--python", "/blender-mcp-scene.py", "--", "render", "/job/output/render.png"),
        )

    return server


def main():
    parser = argparse.ArgumentParser(description="BlastIRC local stdio Blender MCP server")
    parser.add_argument("--trust-script", action="append", default=[], metavar="TOOLS/BLENDER/SCRIPT.PY",
                        help="approve and snapshot a checkout scene script at startup (repeatable)")
    parser.add_argument("--output-root", default="output", metavar="CHECKOUT_SUBDIR",
                        help="create this subdirectory if needed and publish only below it (default: output)")
    parser.add_argument("--blender", required=True, help=argparse.SUPPRESS)
    parser.add_argument("--sandbox", required=True, help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        jobs = BlenderJobs(Path.cwd(), args.output_root, args.blender, args.sandbox, args.trust_script)
    except (OSError, ToolError, ValueError) as error:
        parser.error(str(error))
    create_server(jobs).run(transport="stdio")


if __name__ == "__main__":
    main()
