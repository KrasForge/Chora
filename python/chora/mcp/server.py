"""MCP server with six tools, and the endpoint for Praxis. Each call runs in its own process, inside one
workspace folder. Other machines get in only with mutual TLS and a token."""

import asyncio
import ipaddress
import os
import ssl
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import anyio
from mcp.server import MCPServer

from chora import gate, jobs
from chora.canonical import dumps
from chora.errors import ChoraError
from chora.workspace import LIMIT, Workspace

HOST, PORT = "127.0.0.1", 8200

INSTRUCTIONS = """Checks building layouts: clear widths, areas without an exit, evacuation time.
Call import_scene, then simulate_scenario. If a check fails, call simulate_scenario again with the same
scene and edits that move an obstacle, until it passes. Every edit gives a new scene; none is changed in place.
The work is done only when simulate_scenario says approved=true for the last scene.
Lengths in results are in 0.1 mm, edits in metres. artifact://NAME is the file .praxis/artifacts/NAME."""


def failure(code: str, detail: str) -> str:
    """Every error says approved=false, so that it can never be mistaken for a pass."""
    text = dumps({"ok": False, "approved": False, "error": code, "detail": detail[:600]})
    return text if len(text.encode()) < LIMIT else dumps({"ok": False, "approved": False, "error": code[:100], "detail": "the message was too long"})


def make_server(root: Path, timeout: float = jobs.TIMEOUT_S, trusted: Path | None = None) -> MCPServer:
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
    async def simulate_scenario(scene: str, scenario: str | dict[str, Any], evidence: str | None = None, edits: list[dict[str, Any]] | None = None) -> str:
        """Run all checks of a scenario: its file path as plain text, or a complete chora.scenario-v1
        object. Returns the verdict and a run ID.
        With edits=[{"op":"move","id":"cabinet","by":[dx,dy]}] in metres, or {"op":"remove","id":…}, it
        checks a revision of the scene instead and returns that revision's digest as scene."""
        return await call("simulate", scene=scene, scenario=scenario, evidence=evidence, edits=edits, key=os.environ.get("CHORA_SIGNING_KEY"))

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

    if trusted:

        @server.custom_route("/v1/validate", methods=["POST"])
        async def validate(request: Any) -> Any:
            from starlette.responses import JSONResponse

            body = bytearray()
            async for chunk in request.stream():
                body += chunk
                if len(body) > gate.LARGEST_REQUEST:
                    return JSONResponse({"error": "request.too_large"}, 413)
            try:
                return JSONResponse(await anyio.to_thread.run_sync(lambda: gate.answer(ws, bytes(body), trusted, timeout), limiter=slots))
            except ChoraError as exc:
                # Praxis may ask again after a 503. A request it cannot repair by asking again gets a 422.
                again = exc.code.startswith(("limit.", "job.", "internal", "key.", "file."))
                return JSONResponse({"error": exc.code, "detail": exc.detail[:600]}, 503 if again else 422)

    return server


@dataclass(frozen=True)
class Tls:
    cert: Path
    key: Path
    client_ca: Path


def _loopback(host: str) -> bool:
    try:
        return host == "localhost" or ipaddress.ip_address(host).is_loopback
    except ValueError:
        return False


def serve(root: Path, host: str = HOST, port: int = PORT, *, tokens: Path | None = None, tls: Tls | None = None, trusted: Path | None = None, health_port: int | None = None) -> None:
    import uvicorn
    from starlette.applications import Starlette
    from starlette.responses import PlainTextResponse
    from starlette.routing import Route

    from chora.mcp.access import Guard

    if not _loopback(host) and not (tokens and tls):
        raise ChoraError("serve.open", "beyond localhost the server needs --tokens and the three --tls options")
    app: Any = make_server(root, trusted=trusted).streamable_http_app(host=host)
    if tokens:
        app = Guard(app, tokens)
    secure: dict[str, Any] = {}
    if tls:
        secure = {"ssl_certfile": tls.cert, "ssl_keyfile": tls.key, "ssl_ca_certs": str(tls.client_ca), "ssl_cert_reqs": ssl.CERT_REQUIRED}
    servers = [uvicorn.Server(uvicorn.Config(app, host=host, port=port, log_level="warning", lifespan="on", **secure))]
    if health_port:  # a kubelet has no client certificate

        async def health(_: Any) -> Any:
            return PlainTextResponse("ok")

        servers.append(uvicorn.Server(uvicorn.Config(Starlette(routes=[Route("/healthz", health)]), host=host, port=health_port, log_level="warning")))

    async def both() -> None:
        await asyncio.gather(*(s.serve() for s in servers))

    asyncio.run(both())
