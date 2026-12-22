"""MCP server with six tools. Each call runs in its own process, inside one workspace folder."""

import os
from pathlib import Path
from typing import Any

import anyio
from mcp.server import MCPServer

from chora import jobs
from chora.canonical import dumps
from chora.errors import ChoraError
from chora.workspace import LIMIT, Workspace

HOST, PORT = "127.0.0.1", 8200

INSTRUCTIONS = """Checks building layouts: clear widths, areas without an exit, evacuation time.
Work in a loop: import_scene, simulate_scenario, read the failed checks, then import_scene again with
base=<scene> and edits to move an obstacle. Every edit gives a new scene; none is changed in place.
Lengths in results are in 0.1 mm, edits in metres. artifact://NAME is the file .praxis/artifacts/NAME."""


def failure(code: str, detail: str) -> str:
    """Every error says approved=false, so that it can never be mistaken for a pass."""
    text = dumps({"ok": False, "approved": False, "error": code, "detail": detail[:600]})
    return text if len(text.encode()) < LIMIT else dumps({"ok": False, "approved": False, "error": code[:100], "detail": "the message was too long"})


def make_server(root: Path, timeout: float = jobs.TIMEOUT_S) -> MCPServer:
    ws = Workspace(root)
    server = MCPServer("chora", instructions=INSTRUCTIONS)
    slots = anyio.CapacityLimiter(max(1, min(4, (os.cpu_count() or 2) // 2)))

    async def call(operation: str, **arguments: Any) -> str:
        given = {k: v for k, v in arguments.items() if v is not None}
        try:
            text = await anyio.to_thread.run_sync(lambda: jobs.run(ws.root, operation, given, timeout), limiter=slots)
        except ChoraError as exc:
            return failure(exc.code, exc.detail)
        except Exception as exc:
            return failure("internal", f"unexpected {type(exc).__name__}")
        return text if len(text.encode()) < LIMIT else failure("internal", "the response was too long")

    @server.tool(structured_output=False)
    async def import_scene(manifest: str | None = None, base: str | None = None, edits: list[dict[str, Any]] | None = None) -> str:
        """Build a scene from a manifest file, or derive a revision: base=<scene digest> with
        edits=[{"op":"move","id":"cabinet","by":[dx,dy]}] in metres, or {"op":"remove","id":…}."""
        return await call("import_scene", manifest=manifest, base=base, edits=edits)

    @server.tool(structured_output=False)
    async def analyze_topology_and_clearance(scene: str, min_clearance_m: float = 1.0, body_radius_m: float = 0.25) -> str:
        """Clear widths of corridors, doors and routes, areas cut off from every exit, and overlaps."""
        return await call("analyze", scene=scene, min_clearance_m=min_clearance_m, body_radius_m=body_radius_m)

    @server.tool(structured_output=False)
    async def simulate_scenario(scene: str, scenario: str | dict[str, Any], evidence: str | None = None) -> str:
        """Run all checks of a chora.scenario-v1 (file path or object). Returns the verdict and a run ID."""
        return await call("simulate", scene=scene, scenario=scenario, evidence=evidence, key=os.environ.get("CHORA_SIGNING_KEY"))

    @server.tool(structured_output=False)
    async def rewind_and_inspect(scene: str, scenario: str | dict[str, Any], tick: int) -> str:
        """Where everybody is at one tick of the evacuation."""
        return await call("rewind", scene=scene, scenario=scenario, tick=tick)

    @server.tool(structured_output=False)
    async def render_snapshot(scene: str, view: str = "plan", floor: str | None = None, width: int = 960, height: int = 600) -> str:
        """Draw a floor as "plan" or "isometric" and return the picture's artifact URI."""
        return await call("render", scene=scene, view=view, floor=floor, width=width, height=height)

    @server.tool(structured_output=False)
    async def diff_scenarios(baseline: str, proposal: str) -> str:
        """Compare two runs of simulate_scenario: each metric before and after, and what moved."""
        return await call("diff", baseline=baseline, proposal=proposal)

    @server.custom_route("/healthz", methods=["GET"])
    async def health(_: Any) -> Any:
        from starlette.responses import PlainTextResponse

        return PlainTextResponse("ok")

    return server


def serve(root: Path, host: str = HOST, port: int = PORT) -> None:
    make_server(root).run("streamable-http", host=host, port=port)
