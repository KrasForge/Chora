"""Runs inside the image, see smoke.sh. The expected digests are those of tests on other machines."""

import json
import os
import shutil
import subprocess
import time
import urllib.error
import urllib.request
from pathlib import Path

import anyio
import numpy as np
import pyarrow as pa
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client

from chora import table

RESULTS = "f293c5744fe9187e6bba863c2edc3643f76b78173ed5bd948901ddbe25b5cd0b"
STATE = "be318eef9d321561daad43fb6d52da7f245992ddf18af2031e62e11252c8cf5a"
NODES = 100_000


def chora(*args: str, code: int = 0) -> str:
    done = subprocess.run(["chora", *args], capture_output=True, text=True, check=False)
    assert done.returncode == code, f"chora {args[0]}: exit {done.returncode}, expected {code}\n{done.stdout}{done.stderr}"
    return done.stdout


async def use_the_tools() -> None:
    async with streamable_http_client("http://127.0.0.1:8200/mcp") as streams, ClientSession(streams[0], streams[1]) as session:
        await session.initialize()

        async def call(tool: str, **arguments: object) -> dict:
            started = time.monotonic()
            result = await session.call_tool(tool, arguments)
            answer = json.loads("".join(c.text for c in result.content))
            print(f"{tool}: {answer.get('error', 'ok')}, {time.monotonic() - started:.1f} s")
            return answer

        swept = await call("chora_run_sweep", model_uri="models/lending_cascade.json", sweep_spec="sweeps/lending_cascade.json")
        receipt = json.loads(Path(".chora/runs", swept["run"].removeprefix("run://"), "receipt.json").read_text())
        assert receipt["runs"] == 10_000 and receipt["results_sha256"] == RESULTS and receipt["finding"]["state_sha256"] == STATE, receipt
        assert not swept["approved"] and swept["signed"] and Path(swept["card"], "card.json").is_file()
        chora("verify-receipt", f".chora/runs/{swept['run'].removeprefix('run://')}", "--trusted", "trusted.json", code=1)

        huge = {"schema": "chora.sweep-v2", "seeds": {"count": 10_000_000}}
        assert (await call("chora_run_sweep", model_uri="models/lending_cascade.json", sweep_spec=huge))["error"] == "limit.memory"
        crowded = await call("chora_run_sweep", model_uri="workers/metron_compact.json", changes={"workers": 2})
        assert crowded["finding"]["where"] == "no OOM cascade"

        laid = await call("chora_layout_graph", arrow_edges_uri="edges.arrow")
        assert laid["ok"] and laid["nodes"] == NODES
        solved = await call("chora_solve_field", geometry_uri="boards/two_chips.toml")
        assert solved["approved"], solved
        for uri, preset in ((swept["inspect"], "timeline"), (laid["canvas"], "graph"), (solved["grid"], "slice")):
            drawn = await call("chora_render_frame", trace_or_graph_uri=uri, camera_preset=preset, **({"tick": swept["finding"]["tick"]} if preset == "timeline" else {}))
            assert drawn["ok"], drawn


def main() -> None:
    for folder in ("models", "sweeps", "workers", "boards"):
        shutil.copytree(f"/examples/{folder}", folder)
    n = np.arange(1, NODES)
    table.write(Path("edges.arrow"), pa.table({"source": np.concatenate([n, n]), "target": np.concatenate([n // 2, (n * 7919) % NODES])}))
    subprocess.run(["chora-cli", "selftest"], check=True, stdout=subprocess.DEVNULL)
    Path("trusted.json").write_text(chora("keygen", "key.pem"))
    server = subprocess.Popen(["chora", "serve"], env=os.environ | {"CHORA_SIGNING_KEY": "/work/key.pem"}, stderr=subprocess.DEVNULL)
    try:
        for _ in range(300):
            try:
                urllib.request.urlopen("http://127.0.0.1:8200/healthz", timeout=1).close()
                break
            except (urllib.error.URLError, OSError):
                time.sleep(0.1)
        anyio.run(use_the_tools)
        assert server.poll() is None, "the server was stopped"
    finally:
        server.terminate()
    events = dict(line.split() for line in Path("/sys/fs/cgroup/memory.events").read_text().splitlines())
    print(f"at most {int(Path('/sys/fs/cgroup/memory.peak').read_text()) >> 20} MB of memory, files in /work included")
    assert events["oom_kill"] == "0", events


main()
