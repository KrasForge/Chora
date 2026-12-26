"""The eight tools over a real MCP connection."""

import json
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

import anyio
import numpy as np
import pyarrow as pa
import pytest

from chora import jobs, table
from chora.errors import ChoraError
from chora.workspace import LIMIT, Workspace, split

EXAMPLES = Path(__file__).parents[2] / "examples"
SPEC = {"schema": "chora.sweep-v2", "seeds": {"first": 0, "count": 300}, "window": 60}
TOOLS = [
    "chora_validate_model",
    "chora_run_sweep",
    "chora_rewind_inspect",
    "chora_layout_graph",
    "chora_solve_field",
    "chora_render_frame",
    "personalized_pagerank",
    "chora_sweep_system",
    "chora_mev_route_closure",
    "chora_mev_sweep",
    "chora_physics_sweep",
    "chora_life_sweep",
    "chora_analyze_csr",
    "chora_logos_boundary_hunt",
    "chora_sweep_with_logos_envelope",
    "chora_calibrate_from_laplace",
    "chora_des_sweep_for_laplace",
    "compile_dynamical_model",
    "sweep_envelope",
    "inspect_witness_trajectory",
    "project_csr_viewport",
]


def has_egl() -> bool:
    from chora import _engine

    try:
        _engine.draw_chart(240, 160, "", [("x", "y", np.zeros(1), np.zeros(1), False, [], -1)])
    except _engine.EngineError as exc:
        if exc.args[0] != "render.unavailable" or os.environ.get("CHORA_REQUIRE_EGL"):
            raise
        return False
    return True


needs_egl = pytest.mark.skipif(not has_egl(), reason="no surfaceless EGL here")


@pytest.fixture(scope="module")
def root(tmp_path_factory):
    root = tmp_path_factory.mktemp("workspace")
    for name in ("models", "fields", "boards", "sketches", "workers", "markets"):
        shutil.copytree(EXAMPLES / name, root / name)
    (root / "sweep.json").write_text(json.dumps(SPEC))
    names = np.array([f"a node with a rather long name, number {i:05d}, {'x' * 60}" for i in range(400)])
    table.write(root / "edges.arrow", pa.table({"source": names[:-1], "target": names[1:], "time": np.arange(399)}))
    return root


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start(root, *options):
    port = free_port()
    process = subprocess.Popen([sys.executable, "-m", "chora.cli", "serve", "--workspace", str(root), "--port", str(port), *options])
    for _ in range(300):
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            return process, port
        except OSError:
            assert process.poll() is None, "the server stopped"
            time.sleep(0.1)
    raise AssertionError("the server did not start")


@pytest.fixture(scope="module")
def server(root):
    process, port = start(root)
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
                assert len(text.encode()) < LIMIT, tool
                return json.loads(text) if text.startswith("{") else {"ok": False, "approved": False, "error": "protocol", "detail": text}

            await script(session, call)

    anyio.run(main)


def stored(root, uri):
    return root / ".praxis/artifacts" / uri.removeprefix("artifact://")


def test_an_agent_finds_and_inspects_a_failure(server, root):
    async def script(session, call):
        tools = (await session.list_tools()).tools
        assert [t.name for t in tools] == TOOLS and all(t.description for t in tools)
        model = "models/lending_cascade.json"
        assert (await call(TOOLS[0], model_uri=model))["approved"]
        swept = await call(TOOLS[1], model_uri=model, sweep_spec="sweep.json")
        assert swept["ok"] and not swept["approved"] and swept["survival_rate"] == pytest.approx(1 - swept["breaches"] / 300)
        assert swept["worst_margin"]["value"] < 0 and swept["failing"][0].keys() == {"seed", "tick", "status", "state_xxh64"}
        assert "news" in str(swept["finding"]["prevented_by"])
        same = await call(TOOLS[1], model_uri=model, sweep_spec=SPEC)
        assert same["run"] == swept["run"]
        tick = swept["finding"]["tick"]
        past = await call(TOOLS[2], trace_uri=swept["inspect"], target_tick=tick, window=20, watch_vars=["oracle", "pool_eth"])
        receipt = json.loads(stored(root, swept["receipt"]).read_text())
        assert past["run_status"] == "BREACH" and past["state_sha256"] == receipt["finding"]["state_sha256"]
        assert [v["name"] for v in past["values"]] == ["oracle", "pool_eth"] and all("derivative" in v for v in past["values"])
        file = await call(TOOLS[2], trace_uri=swept["trace"], target_tick=tick, window=20, watch_vars=["oracle", "pool_eth"])
        assert [(v["value"], v["change"]) for v in file["values"]] == [(v["value"], v["change"]) for v in past["values"]]
        everything = await call(TOOLS[2], trace_uri=swept["run"], target_tick=tick)
        assert everything["value_count"] > 20 and table.read(stored(root, everything["window"])).num_rows == min(tick, 20) + 1
        late = await call(TOOLS[2], trace_uri=swept["run"], target_tick=tick + 1)
        assert late["error"] == "inspect.tick" and str(tick) in late["detail"]

    in_session(server, script)


def test_drawings_worker_pools_and_markets_are_models_too(server, root):
    def card_of(answer):
        return json.loads((root / answer["card"] / "card.json").read_text())

    async def script(_, call):
        drawn = await call(TOOLS[0], model_uri="sketches/bathtub.json")
        assert drawn["ok"] and drawn["read_as"]["water"] == "stock" and (await call(TOOLS[0], model_uri=drawn["model"]))["ok"]
        few = {"schema": "chora.sweep-v2", "seeds": {"count": 2}}
        assert (await call(TOOLS[1], model_uri="sketches/bathtub.json", sweep_spec=few))["error"] == "sweep.invariant"
        limit = {"invariants": [{"name": "no flood", "value": "water", "max": 35}]}
        flood = await call(TOOLS[1], model_uri="sketches/bathtub.json", sweep_spec=few, changes=limit)
        assert not flood["approved"] and card_of(flood)["run"]["model"]["invariants"][0]["max"] == 35
        assert (await call(TOOLS[1], model_uri="sketches/bathtub.json"))["error"] == "request.invalid"
        assert (await call(TOOLS[1], model_uri="sketches/chip_on_board.json", sweep_spec=SPEC))["error"] == "sketch.kind"
        assert (await call(TOOLS[4], geometry_uri="sketches/chip_on_board.json"))["ok"]

        fine = await call(TOOLS[1], model_uri="workers/metron_compact.json")
        assert fine["approved"] and "card" not in fine
        crowded = await call(TOOLS[1], model_uri="workers/metron_compact.json", changes={"workers": 2})
        assert not crowded["approved"] and crowded["finding"]["where"] == "no OOM cascade"
        assert card_of(crowded)["kind"] == "workers" and card_of(crowded)["run"]["tick"] == crowded["finding"]["tick"]
        assert (await call(TOOLS[1], model_uri="workers/metron_compact.json", sweep_spec=SPEC))["error"] == "sweep.fixed"
        assert (await call(TOOLS[0], model_uri="workers/metron_compact.json", changes={"schema": "chora.model-v2"}))["error"] == "request.invalid"
        assert (await call(TOOLS[1], model_uri="workers/metron_compact.json", changes={"workers": None}))["error"] == "schema.invalid"
        market = await call(TOOLS[1], model_uri="markets/lagging_vault.json")
        assert not market["approved"] and card_of(market)["kind"] == "market"

    in_session(server, script)


@needs_egl
def test_everything_can_be_drawn(server, root):
    async def script(_, call):
        laid = await call(TOOLS[3], arrow_edges_uri="edges.arrow", filter_expr="time >= 5")
        heat = await call(TOOLS[4], geometry_uri="fields/cooled_board.json", solver_kind="pcg_heat")
        model = "models/hares_and_lynxes.json"
        for uri, tick, preset in (
            (laid["canvas"], None, "auto"), (laid["canvas"], None, "cluster=1"), (heat["grid"], None, "slice-x"), (heat["grid"], None, "slice-z=9"), (model, 700, "auto"),
            (model + "#food=2.5", 40, "phase:hares,lynxes"), ("models/logistic_map.json", 200, "bifurcation:growth=2.9..3.5,share"),
        ):  # fmt: skip
            answer = await call(TOOLS[5], trace_or_graph_uri=uri, tick=tick, camera_preset=preset)
            assert answer["ok"], (preset, answer)
            assert stored(root, answer["image"]).read_bytes()[:4] == b"\x89PNG"
        assert answer["changes"][0]["from"] == 1 and answer["changes"][0]["to"] == 2 and answer["changes"][0]["between"][0] > 2.95

    in_session(server, script)


def test_fields_and_graphs(server, root):
    async def script(_, call):
        good, bad = [await call(TOOLS[4], geometry_uri=f"fields/{n}.json") for n in ("cooled_board", "sealed_board")]
        assert good["approved"] and good["results"]["U1"]["within"] and not bad["approved"] and bad["status"] == "THERMAL_RUNAWAY"
        hot = await call(TOOLS[4], geometry_uri="fields/cooled_board.json", boundary_spec={"air": {"temperature": 80, "film": 60}})
        assert hot["ok"] and not hot["approved"]
        laid = await call(TOOLS[3], arrow_edges_uri="edges.arrow")
        assert laid["nodes"] == 400 and laid["cut_edge_count"] == 399 and laid["cut_node_count"] == 398
        assert table.read(stored(root, laid["table"])).num_rows == 400
        assert "z" in table.read(stored(root, (await call(TOOLS[3], arrow_edges_uri="edges.arrow", algorithm="force3d"))["table"])).column_names

    in_session(server, script)


def test_errors_are_short_and_never_approve(server, root):
    outside = root.parent / "outside.json"
    outside.write_text("{}")
    (root / "link.json").symlink_to(outside)
    long, model = "x" * 50000, "models/coupled_tanks.json"
    bad = [
        (0, {"model_uri": "../outside.json"}, "workspace.outside"),
        (0, {"model_uri": "/etc/passwd"}, "workspace.outside"),
        (0, {"model_uri": "link.json"}, "workspace.outside"),
        (0, {"model_uri": "coupled_tanks.json"}, "file.missing"),
        (0, {"model_uri": "file:///etc/passwd"}, "workspace.uri"),
        (0, {"model_uri": "artifact://../../sweep.json"}, "workspace.uri"),
        (0, {"model_uri": long}, None),
        (0, {"model_uri": "sweep.json"}, "schema.invalid"),
        (1, {"model_uri": model, "sweep_spec": {"schema": long}}, "schema.invalid"),
        (1, {"model_uri": model, "sweep_spec": SPEC | {"seeds": {"count": 100_000_000}}}, None),
        (2, {"trace_uri": "run://" + "0" * 64, "target_tick": 1}, "file.missing"),
        (2, {"trace_uri": model + "#seed=-1", "target_tick": 1}, "workspace.uri"),
        (2, {"trace_uri": model, "target_tick": -1}, "request.invalid"),
        (2, {"trace_uri": model, "target_tick": 5, "watch_vars": [long]}, "model.name"),
        (3, {"arrow_edges_uri": model}, "table.format"),
        (3, {"arrow_edges_uri": "edges.arrow", "algorithm": "magic"}, "request.invalid"),
        (3, {"arrow_edges_uri": "edges.arrow", "filter_expr": "1 +"}, None),
        (4, {"geometry_uri": "fields/pipe.json", "solver_kind": "pcg_heat"}, "request.invalid"),
        (4, {"geometry_uri": "fields/pipe.json", "boundary_spec": {"size": [1, 1, 1]}}, "request.invalid"),
        (5, {"trace_or_graph_uri": model, "camera_preset": "nonsense"}, "render.preset"),
        (5, {"trace_or_graph_uri": "edges.arrow"}, "render.data"),
        (5, {"trace_or_graph_uri": model, "camera_preset": "bifurcation:inflow=1..0,upper"}, "render.preset"),
        (5, {}, None),
    ]

    async def script(_, call):
        for tool, arguments, code in bad:
            answer = await call(TOOLS[tool], **arguments)
            assert answer["ok"] is False and answer["approved"] is False, arguments
            assert code is None or answer["error"] == code, (tool, str(arguments)[:200], answer)

    in_session(server, script)


def test_an_altered_receipt_is_refused(root):
    from chora import service

    ws = Workspace(root)
    run = json.loads(service.run_sweep(ws, "models/lending_cascade.json", SPEC))["run"]
    receipt = root / ".chora/runs" / run.removeprefix("run://") / "receipt.json"
    good = receipt.read_text()
    receipt.write_text(good.replace('"approved":false', '"approved":true'))
    with pytest.raises(ChoraError, match="altered"):
        service.rewind_inspect(ws, run, 1)
    receipt.write_text(good)
    model = receipt.with_name("model.json")
    was = model.read_text()
    model.write_text(was.replace('"heartbeat"', '"heartbeat2"', 1))
    with pytest.raises(ChoraError, match="not the one"):
        service.rewind_inspect(ws, run, 1)
    model.write_text(was)


def jobs_running():
    """Process numbers of running jobs."""
    out = set()
    for path in Path("/proc").glob("[0-9]*/cmdline"):
        try:
            if b"chora.jobs" in path.read_bytes().split(b"\0"):
                out.add(path.parent.name)
        except OSError:
            pass  # it just ended
    return out


LONG = {"model_uri": "models/hares_and_lynxes.json", "sweep_spec": SPEC | {"seeds": {"first": 0, "count": 200_000}}}


def test_time_limit_and_cancel_end_the_process(root, monkeypatch):
    monkeypatch.setenv("CHORA_THREADS", "1")
    before = jobs_running()

    async def limited():
        await jobs.run(root, "run_sweep", LONG, timeout=1.5)

    with pytest.raises(ChoraError) as caught:
        anyio.run(limited)
    assert caught.value.code == "limit.time" and jobs_running() <= before

    async def canceled():
        async with anyio.create_task_group() as tasks:
            tasks.start_soon(jobs.run, root, "run_sweep", LONG)
            await anyio.sleep(1.5)
            assert jobs_running() > before
            tasks.cancel_scope.cancel()

    anyio.run(canceled)
    assert jobs_running() <= before


def test_a_client_can_cancel(server):
    before = jobs_running()

    async def script(session, call):
        async with anyio.create_task_group() as tasks:
            tasks.start_soon(lambda: call(TOOLS[1], **LONG))
            await anyio.sleep(2)
            assert jobs_running() > before
            tasks.cancel_scope.cancel()
        for _ in range(50):
            if jobs_running() <= before:
                break
            await anyio.sleep(0.1)
        assert jobs_running() <= before, "the job goes on"
        assert (await call(TOOLS[0], model_uri="models/coupled_tanks.json"))["ok"]

    in_session(server, script)


def test_long_answers_spill(tmp_path):
    ws = Workspace(tmp_path)
    short = json.loads(ws.fit({"ok": True, "approved": False, "rows": ["ü" * 100] * 50}, ("rows",)))
    stuck = json.loads(ws.fit({"ok": True, "approved": False, "rows": ["ü" * 100] * 50}))
    assert short["approved"] is False and "rows" not in short and stuck["approved"] is False
    assert len(json.loads(stored(tmp_path, short["full"]).read_text())["rows"]) == 50


def test_uris_name_one_run():
    assert split("a/b.json#seed=12&leverage=0.8") == ("a/b.json", 12, {"leverage": 0.8})
    for bad in ("m#seed=x", "m#seed", "m#seed=1.5", "m#a=b"):
        with pytest.raises(ChoraError):
            split(bad)


@pytest.fixture(scope="module")
def certificates(tmp_path_factory):
    """An authority, and a server and a client that it knows."""
    import datetime
    import ipaddress

    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID

    folder, now = tmp_path_factory.mktemp("tls"), datetime.datetime.now(datetime.UTC)

    def make(name, issuer=None):
        key = ec.generate_private_key(ec.SECP256R1())
        subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
        builder = x509.CertificateBuilder().subject_name(subject).issuer_name(issuer[1].subject if issuer else subject).public_key(key.public_key())
        builder = builder.serial_number(x509.random_serial_number()).not_valid_before(now - datetime.timedelta(1)).not_valid_after(now + datetime.timedelta(1))
        builder = builder.add_extension(x509.BasicConstraints(ca=issuer is None, path_length=None), True)
        builder = builder.add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), False)
        builder = builder.add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key((issuer[0] if issuer else key).public_key()), False)
        if issuer:
            builder = builder.add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]), False)
        else:
            usage = {k: k in ("key_cert_sign", "crl_sign") for k in ("digital_signature", "content_commitment", "key_encipherment", "data_encipherment", "key_agreement", "key_cert_sign", "crl_sign", "encipher_only", "decipher_only")}
            builder = builder.add_extension(x509.KeyUsage(**usage), True)
        certificate = builder.sign(issuer[0] if issuer else key, hashes.SHA256())
        (folder / f"{name}.crt").write_bytes(certificate.public_bytes(serialization.Encoding.PEM))
        (folder / f"{name}.key").write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        return key, certificate

    ca = make("ca")
    make("server", ca)
    make("client", ca)
    return folder


def test_nobody_gets_in_without_certificate_and_token(root, certificates, tmp_path):
    import http.client
    import ssl

    tokens = tmp_path / "tokens.json"
    use, read_only, other = "u" * 40, "r" * 40, "v" * 40
    tokens.write_text(
        json.dumps(
            {
                use: {"client_id": "techne", "scopes": ["chora:use"]},
                read_only: {"client_id": "noesis", "scopes": ["chora:read"]},
                other: {"client_id": "praxis", "scopes": ["chora:validate"]},
            }
        )
    )
    tokens.chmod(0o600)
    files = [f"--tls-{o}={certificates / f}" for o, f in (("cert", "server.crt"), ("key", "server.key"), ("client-ca", "ca.crt"))]
    process, port = start(root, f"--tokens={tokens}", *files)

    def status(token, certificate=True, payload=None, path="/mcp"):
        context = ssl.create_default_context(cafile=str(certificates / "ca.crt"))
        if certificate:
            context.load_cert_chain(certificates / "client.crt", certificates / "client.key")
        connection = http.client.HTTPSConnection("127.0.0.1", port, context=context, timeout=10)
        body = json.dumps(payload or {"jsonrpc": "2.0", "id": 1, "method": "tools/list"})
        headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"} | ({"Authorization": f"Bearer {token}"} if token else {})
        connection.request("POST", path, body, headers)
        return connection.getresponse().status

    try:
        assert status(None) == status("w" * 40) == 401 and status(other) == 403
        assert status(use) not in (401, 403)
        assert status(read_only) not in (401, 403)
        assert status(read_only, payload={"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "personalized_pagerank", "arguments": {}}}) not in (401, 403)
        assert status(read_only, payload={"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "chora_run_sweep", "arguments": {}}}) == 403
        assert status(read_only, path="/v1/validate") == 403
        with pytest.raises((ssl.SSLError, ConnectionError, http.client.RemoteDisconnected)):
            status(use, certificate=False)
        tokens.write_text("broken")
        assert status(use) == 401
    finally:
        process.terminate()
        process.wait(10)


def test_personalized_pagerank_tool(server, root):
    from chora import _engine

    # Build a graph with two dense triangles joined by a single bridge edge (b -> c):
    # triangle 1: a-b-e, triangle 2: c-d-f, bridge b->c => articulation nodes are b and c, bridge edge count is 1.
    edges_data = [
        ("a", "b", 1.0), ("b", "a", 1.0),
        ("b", "e", 1.0), ("e", "b", 1.0),
        ("e", "a", 1.0), ("a", "e", 1.0),
        ("b", "c", 1.0),
        ("c", "d", 1.0), ("d", "c", 1.0),
        ("d", "f", 1.0), ("f", "d", 1.0),
        ("f", "c", 1.0), ("c", "f", 1.0),
    ]
    kg_table = pa.table(
        {
            "source": [s for s, _, _ in edges_data],
            "target": [t for _, t, _ in edges_data],
            "weight": [w for _, _, w in edges_data],
        }
    )
    table.write(root / "kg_edges.arrow", kg_table)

    async def script(_, call):
        res = await call("personalized_pagerank", arrow_edges_uri="kg_edges.arrow", seed_weights={"a": 1.0}, alpha=0.85, tol=1e-12)
        assert res["ok"] is True
        assert res["nodes"] == 6 and res["edges"] == 13
        assert res["clusters"] == 2 and res["modularity"] > 0.3
        assert res["cut_node_count"] == 2 and set(res["cut_nodes"]) == {"b", "c"}
        assert res["cut_edge_count"] == 1
        assert res["top_nodes"][0]["id"] == "a"

        # Verify CHORAVP1 viewport buffer header and sections.
        vp_bytes = stored(root, res["viewport"]).read_bytes()
        assert vp_bytes[:8] == b"CHORAVP1"
        sections = _engine.check_viewport(vp_bytes)
        assert sections == [("node.position", 6), ("node.size", 6), ("node.cluster", 6), ("edge.nodes", 13)]

        # Verify Arrow table artifact holds full PPR scores, clusters, and cut flags.
        out_tbl = table.read(stored(root, res["table"]))
        assert {"id", "score", "cluster", "is_cut_node", "x", "y"}.issubset(out_tbl.column_names)
        assert abs(sum(out_tbl["score"].to_pylist()) - 1.0) < 1e-12

        # Parquet edge table with uniform seed_weights matches standard pagerank within 1e-12.
        import pyarrow.parquet as pq

        pq.write_table(kg_table, root / "kg_edges.parquet")
        uniform_res = await call("personalized_pagerank", arrow_edges_uri="kg_edges.parquet", seed_weights=[1.0] * 6, alpha=0.85, tol=1e-12, include_viewport=False)
        assert uniform_res["ok"] is True
        laid_kg = await call("chora_layout_graph", arrow_edges_uri="kg_edges.parquet")
        ppr_scores = table.read(stored(root, uniform_res["table"]))["score"].to_numpy()
        pr_scores = table.read(stored(root, laid_kg["table"]))["pagerank"].to_numpy()
        assert float(np.abs(ppr_scores - pr_scores).max()) < 1e-12

        # Determinism across repeated calls.
        again = await call("personalized_pagerank", arrow_edges_uri="kg_edges.arrow", seed_weights={"a": 1.0}, alpha=0.85, tol=1e-12)
        assert again["scores_sha256"] == res["scores_sha256"]
        assert again["position_sha256"] == res["position_sha256"]

        # Dense list seed_weights + top_k bounded subgraph + include_viewport=False.
        bounded = await call(
            "personalized_pagerank",
            arrow_edges_uri="kg_edges.arrow",
            seed_weights=[1.0, 0.0, 0.0, 0.0, 0.0, 0.0],
            top_k=3,
            include_viewport=False,
        )
        assert bounded["ok"] is True and bounded["subgraph_nodes"] == 3 and "viewport" not in bounded
        assert table.read(stored(root, bounded["table"])).num_rows == 3

        # top_k with viewport builds a bounded CHORAVP1 buffer.
        bounded_vp = await call("personalized_pagerank", arrow_edges_uri="kg_edges.arrow", seed_weights={"a": 1.0}, top_k=3, include_viewport=True)
        vp3 = stored(root, bounded_vp["viewport"]).read_bytes()
        assert vp3[:8] == b"CHORAVP1"
        assert _engine.check_viewport(vp3)[0] == ("node.position", 3)

        # Invalid seed rejections.
        for bad_args, expected_code in (
            ({"seed_weights": {"a": -1.0}}, "graph.seed"),
            ({"seed_weights": {"a": 0.0}}, "graph.seed"),
            ({"seed_weights": {"missing_node": 1.0}}, "graph.seed"),
            ({"seed_weights": {}}, "graph.seed"),
            ({"seed_weights": [0.0] * 6}, "graph.seed"),
            ({"seed_weights": [1.0, 0.0]}, "graph.size"),
            ({"seed_weights": {"a": 1.0}, "alpha": 1.0}, "graph.damping"),
            ({"seed_weights": {"a": 1.0}, "tol": 0.0}, "graph.tolerance"),
            ({"seed_weights": {"a": 1.0}, "top_k": 0}, "request.invalid"),
        ):
            bad = await call("personalized_pagerank", arrow_edges_uri="kg_edges.arrow", **bad_args)
            assert bad["ok"] is False and bad["approved"] is False and bad["error"] == expected_code, (bad_args, bad)

    in_session(server, script)


def test_an_open_server_stays_on_this_machine(root):
    done = subprocess.run([sys.executable, "-m", "chora.cli", "serve", "--workspace", str(root), "--host", "0.0.0.0"], capture_output=True, text=True, timeout=60, check=False)  # noqa: S104
    assert done.returncode == 2 and "serve.open" in done.stderr
