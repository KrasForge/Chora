"""The six tools over a real MCP connection: an agent moves a cabinet until every check passes."""

import json
import socket
import subprocess
import sys
import time

import anyio
import pytest
from chora import jobs
from chora.errors import ChoraError
from chora.mcp.server import make_server
from conftest import scenario

TOOLS = {"import_scene", "analyze_topology_and_clearance", "simulate_scenario", "rewind_and_inspect", "render_snapshot", "diff_scenarios"}


@pytest.fixture
def server(workspace):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    argv = [sys.executable, "-m", "chora.cli", "--workspace", str(workspace), "serve", "--port", str(port)]
    process = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            break
        except OSError:
            assert process.poll() is None, "the server stopped"
            time.sleep(0.1)
    yield f"http://127.0.0.1:{port}/mcp"
    process.terminate()
    process.wait(10)


def in_session(url, script):
    from mcp.client.session import ClientSession
    from mcp.client.streamable_http import streamable_http_client

    async def main():
        async with streamable_http_client(url) as streams, ClientSession(streams[0], streams[1]) as session:
            await session.initialize()

            async def call(tool, **arguments):
                result = await session.call_tool(tool, arguments)
                text = "".join(c.text for c in result.content)
                assert len(text.encode()) < 2048, tool
                return json.loads(text) if text.startswith("{") else {"ok": False, "approved": False, "error": "protocol", "detail": text}

            await script(session, call)

    anyio.run(main)


def test_agent_moves_the_cabinet_until_it_passes(server, workspace):
    async def script(session, call):
        assert {t.name for t in (await session.list_tools()).tools} == TOOLS
        scene = (await call("import_scene", manifest="in/manifest.json"))["scene"]
        runs, seen = [], {scene}
        for _ in range(6):
            verdict = await call("simulate_scenario", scene=scene, scenario="scenario.json")
            runs.append(verdict["run"])
            if verdict["approved"]:
                break
            failed = next(c for c in verdict["checks"] if c["status"] == "fail")
            assert failed["name"] in ("min_clearance", "no_encroachment") and "cabinet" in failed["ids"]
            assert "import_scene" in verdict["next"]
            answer = await call("import_scene", base=scene, edits=[{"op": "move", "id": "cabinet", "by": [0, 1.3]}])
            assert "simulate_scenario" in answer["next"]
            scene = answer["scene"]
            assert scene not in seen
            seen.add(scene)
        assert verdict["approved"] and "next" not in verdict and len(runs) > 1
        diff = await call("diff_scenarios", baseline=runs[0], proposal=runs[-1])
        assert diff["approved"] == [False, True] and diff["changed_obstacles"] == ["cabinet"]
        look = await call("analyze_topology_and_clearance", scene=scene)
        assert look["clear"] and look["narrow_count"] == 0
        past = await call("rewind_and_inspect", scene=scene, scenario="scenario.json", tick=40)
        assert past["people"]["L0"]["walking"] > 0
        for uri in (look["report"], past["agents"], *verdict["renders"].values()):
            assert (workspace / ".praxis/artifacts" / uri.removeprefix("artifact://")).is_file()

    in_session(server, script)


def test_errors_are_short_and_never_approve(server, workspace):
    outside = workspace.parent / "outside.json"
    outside.write_text("{}")
    (workspace / "link.json").symlink_to(outside)
    long = "x" * 50000

    async def script(_, call):
        scene = (await call("import_scene", manifest="in/manifest.json"))["scene"]
        bad = [
            ("import_scene", {"manifest": "../outside.json"}, "workspace.outside"),
            ("import_scene", {"manifest": "link.json"}, "workspace.outside"),
            ("import_scene", {}, "request.invalid"),
            ("import_scene", {"base": scene, "edits": [{"op": "move", "id": "cabinet", "by": [long, 0]}]}, "request.invalid"),
            ("analyze_topology_and_clearance", {"scene": long}, "workspace.id"),
            ("analyze_topology_and_clearance", {"scene": scene, "min_clearance_m": -1}, "request.invalid"),
            ("simulate_scenario", {"scene": scene, "scenario": {"schema": long}}, "schema.invalid"),
            ("simulate_scenario", {"scene": scene, "scenario": scenario(max_ticks=1000000)}, "limit.ticks"),
            ("rewind_and_inspect", {"scene": scene, "scenario": "scenario.json", "tick": -1}, "request.invalid"),
            ("render_snapshot", {"scene": scene, "floor": long}, None),
            ("render_snapshot", {"scene": scene, "width": 100000}, None),
            ("diff_scenarios", {"baseline": "00000000", "proposal": "00000000"}, "workspace.id"),
            ("diff_scenarios", {"baseline": 5}, None),
        ]
        for tool, arguments, code in bad:
            answer = await call(tool, **arguments)
            assert answer["ok"] is False and answer["approved"] is False, tool
            assert code is None or answer["error"] == code, (tool, answer)

    in_session(server, script)


def test_time_limit(workspace):
    with pytest.raises(ChoraError) as caught:
        jobs.run(workspace, "import_scene", {"manifest": "in/manifest.json"}, timeout=0.01)
    assert caught.value.code == "limit.time"


def test_long_answers_spill(tmp_path):
    from chora.workspace import Workspace

    ws = Workspace(tmp_path)
    short = json.loads(ws.fit({"ok": True, "approved": False, "rows": ["ü" * 100] * 50}, ("rows",)))
    stuck = json.loads(ws.fit({"ok": True, "approved": False, "next": "go on", "rows": ["ü" * 100] * 50}))
    assert stuck["next"] == "go on" and stuck["approved"] is False
    assert short["approved"] is False and "rows" not in short
    kept = json.loads((tmp_path / ".praxis/artifacts" / short["full"].removeprefix("artifact://")).read_text())
    assert len(kept["rows"]) == 50


def test_binds_to_localhost_by_default():
    from chora.cli import _parser

    args = _parser().parse_args(["serve"])
    assert (args.host, args.port) == ("127.0.0.1", 8200)
    assert make_server.__module__ == "chora.mcp.server"
