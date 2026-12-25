"""The command ``chora``. Results go to standard output as JSON. Status 0: done and approved. 1: not
approved. 2: refused, with a code and a reason."""

import argparse
import json
import sys
from pathlib import Path
from typing import Any

from chora.canonical import sha256
from chora.errors import ChoraError


def _show(value: Any) -> None:
    print(json.dumps(value, indent=2, ensure_ascii=False))


def _validate(a: argparse.Namespace) -> int:
    from chora.files import read_document
    from chora.model import validate

    report = validate(read_document(a.model))
    _show(report)
    return 0 if report["start"]["status"] == "OK" and not any(w["code"] == "STEP_TOO_LARGE" for w in report["warnings"]) else 1


def _sweep(a: argparse.Namespace) -> int:
    from chora.files import read_document
    from chora.keys import load_key
    from chora.sweep import run_sweep

    run = run_sweep(read_document(a.model), read_document(a.sweep), load_key(a.key) if a.key else None, a.threads)
    run.save(a.out)
    _show(run.receipt)
    return 0 if run.receipt["approved"] else 1


def _rewind(a: argparse.Namespace) -> int:
    from chora.service import rewind_inspect
    from chora.workspace import ARTIFACTS, Workspace

    ws = Workspace(a.workspace)
    watch = [v for item in (a.watch or []) for v in (s.strip() for s in item.split(",")) if v] or None
    answer = json.loads(rewind_inspect(ws, a.trace, a.tick, a.window, watch))
    if a.out:
        window_uri = answer.get("window")
        if not window_uri and "full" in answer:
            window_uri = json.loads((ws.path(ARTIFACTS) / answer["full"].removeprefix("artifact://")).read_text(encoding="utf-8")).get("window")
        if window_uri:
            a.out.write_bytes((ws.path(ARTIFACTS) / window_uri.removeprefix("artifact://")).read_bytes())
    _show(answer)
    return 0


def _verify(a: argparse.Namespace) -> int:
    from chora.keys import load_trusted
    from chora.sweep import verify_run

    receipt = verify_run(a.run, load_trusted(a.trusted), replay=not a.no_replay, workers=a.threads)
    _show({"valid": True, "replayed": not a.no_replay, "approved": receipt["approved"], "key_id": receipt["signature"]["key_id"]})
    return 0 if receipt["approved"] else 1


def _keygen(a: argparse.Namespace) -> int:
    from chora.keys import new_key

    _show({"schema": "chora.trusted-keys-v1", "keys": [new_key(a.path)]})
    return 0


def _hunt(a: argparse.Namespace) -> int:
    from chora.bridges.audit_econ import hunt
    from chora.files import read_document
    from chora.keys import load_key

    finding = hunt(read_document(a.market), a.out, a.project, load_key(a.key) if a.key else None, a.runs)
    _show(finding)
    return 0 if finding["status"] == "none" else 1


def _workers(a: argparse.Namespace) -> int:
    from chora.bridges.praxis_queue import predict
    from chora.files import read_document
    from chora.keys import load_key

    verdict, run = predict(read_document(a.workers), load_key(a.key) if a.key else None, a.runs)
    if a.out:
        run.save(a.out)
    _show(verdict)
    return 0 if verdict["accepted"] else 1


def _sweep_system(a: argparse.Namespace) -> int:
    from chora.bridges.system_cascade import hunt
    from chora.files import read_document
    from chora.keys import load_key

    receipt = read_document(a.receipt) if a.receipt else None
    finding, _ = hunt(
        read_document(a.system),
        a.out,
        execution_receipt=receipt,
        key=load_key(a.key) if a.key else None,
        runs=a.runs,
    )
    _show(finding)
    return 0 if finding["status"] == "none" else 1


def _layout(a: argparse.Namespace) -> int:
    import time

    import numpy as np
    import pyarrow as pa

    from chora import _engine, table
    from chora.errors import engine_errors
    from chora.sweep import threads

    if a.out and a.dimensions == 3 and a.out.suffix != ".arrow":
        raise ChoraError("viewport.dimensions", "a canvas file is flat; give --out a name that ends in .arrow for three dimensions")
    begin = time.perf_counter()
    with engine_errors():
        edges = table.read(a.edges)  # a filter may name any column
        graph = _engine.Graph(edges, source=a.source, target=a.target, weight=a.weight or "")
        if a.filter:
            graph = graph.filtered(edges, a.filter)
        start = time.perf_counter()
        laid = graph.layout(dimensions=a.dimensions, iterations=a.iterations, seed=a.seed, threads=a.threads or threads())
        seconds = time.perf_counter() - start
        cluster, clusters, modularity = graph.communities()
        rank = graph.pagerank() if a.out else None
        if a.out and a.out.suffix == ".arrow":
            axes = {axis: laid["position"][:, i] for i, axis in enumerate("xyz"[: a.dimensions])}
            table.write(a.out, pa.table({"id": graph.node_ids(), **axes, "cluster": cluster, "pagerank": rank}))
        elif a.out:
            size = np.sqrt(rank * graph.node_count).astype("f4")  # 1 for an average node
            sections = [("node.position", laid["position"]), ("node.size", size), ("node.cluster", cluster), ("edge.nodes", graph.pairs())]
            a.out.write_bytes(_engine.write_viewport("graph", 0, "", sections))
    _show({
        "nodes": graph.node_count, "edges": graph.edge_count, "converged": laid["converged"], "iterations": laid["iterations"], "movement": laid["movement"],
        "clusters": clusters, "modularity": round(modularity, 4), "components": len(np.unique(graph.components())),
        "position_sha256": sha256(laid["position"].tobytes()), "layout_s": round(seconds, 3), "total_s": round(time.perf_counter() - begin, 3),
    })  # fmt: skip
    return 0 if laid["converged"] else 1


def _field(a: argparse.Namespace) -> int:
    from chora import table
    from chora.bridges import morphe_thermal
    from chora.field import solve
    from chora.files import read_document
    from chora.sweep import threads

    document = read_document(a.field)
    out = morphe_thermal.check_file(a.field) if document.get("schema") == "chora.board-v1" else solve(document, a.threads or threads())
    if a.out and out.report["status"] == "OK":
        if a.out.suffix == ".arrow":
            table.write(a.out, out.series or {"value": out.values})
        else:
            a.out.write_bytes(out.frame())
    _show(out.report)
    return 0 if out.accepted else 1


def _sketch(a: argparse.Namespace) -> int:
    from chora.sketch import read

    reading = read(a.sketch)
    if a.out:
        a.out.write_text(json.dumps(reading["document"], indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    _show(reading)
    return 1 if reading["problems"] else 0


def _render(a: argparse.Namespace) -> int:
    from chora.service import render_frame
    from chora.workspace import ARTIFACTS, Workspace

    ws = Workspace(a.workspace)
    answer = json.loads(render_frame(ws, a.source, a.tick, a.preset, a.width, a.height))
    if a.out:
        a.out.write_bytes((ws.path(ARTIFACTS) / answer["image"].removeprefix("artifact://")).read_bytes())
    _show(answer)
    return 0


def _card(a: argparse.Namespace) -> int:
    from chora import card
    from chora.keys import load_trusted
    from chora.sweep import verify_run

    receipt = verify_run(a.run, load_trusted(a.trusted))
    made = card.of_run(a.run, a.kind, "chora.approved" if receipt["approved"] else "chora.not_approved")
    _show({k: v for k, v in card.write(made, a.out).items() if k != "run"})
    return 0


def _serve(a: argparse.Namespace) -> int:
    from chora.mcp.server import Tls, serve

    given = (a.tls_cert, a.tls_key, a.tls_client_ca)
    if any(given) and not all(given):
        raise ChoraError("serve.tls", "--tls-cert, --tls-key and --tls-client-ca go together")
    serve(a.workspace, a.host, a.port, tokens=a.tokens, tls=Tls(*given) if all(given) else None, health_port=a.health_port, timeout=a.timeout, trusted=a.trusted)
    return 0


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="chora", description="Simulates dynamical systems so that every result can be repeated bit for bit.")
    sub = p.add_subparsers(dest="command", required=True)

    c = sub.add_parser("validate", help="check a model's units, names, ledgers and step size")
    c.add_argument("model", type=Path, help="chora.model-v2 in JSON or TOML")
    c.set_defaults(run_command=_validate)

    c = sub.add_parser("sweep", help="run a model for many seeds and parameters, and explain the first failure")
    c.add_argument("model", type=Path)
    c.add_argument("sweep", type=Path, help="chora.sweep-v2 in JSON or TOML")
    c.add_argument("--out", type=Path, required=True, help="folder for the receipt, the results and the trace")
    c.add_argument("--key", type=Path, help="private key that signs the receipt")
    c.add_argument("--threads", type=int, help="default: CHORA_THREADS, or 3")
    c.set_defaults(run_command=_sweep)

    c = sub.add_parser("rewind", help="inspect state values, derivatives and top changes in a window ending at a tick")
    c.add_argument("trace", help="path in the workspace, artifact:// or run:// URI; #seed=12 picks a run")
    c.add_argument("--tick", type=int, required=True, help="target tick to inspect")
    c.add_argument("--window", type=int, default=20, help="ticks before --tick to include (default: 20)")
    c.add_argument("--watch", action="append", help="variables to inspect (repeat or separate with commas)")
    c.add_argument("--workspace", type=Path, default=Path("."))
    c.add_argument("--out", type=Path, help="also write the inspected window Arrow table here")
    c.set_defaults(run_command=_rewind)

    c = sub.add_parser("verify-receipt", help="check a sweep's receipt and files, and run it again")
    c.add_argument("run", type=Path, help="folder that chora sweep wrote")
    c.add_argument("--trusted", type=Path, required=True, help="chora.trusted-keys-v1")
    c.add_argument("--no-replay", action="store_true", help="only check the signature and the files")
    c.add_argument("--threads", type=int)
    c.set_defaults(run_command=_verify)

    c = sub.add_parser("keygen", help="make a signing key and print the entry for the trusted keys")
    c.add_argument("path", type=Path)
    c.set_defaults(run_command=_keygen)

    c = sub.add_parser("layout-graph", help="place the nodes of a graph; the same input always gives the same bits")
    c.add_argument("edges", type=Path, help="Parquet or Arrow file with one row for each edge")
    c.add_argument("--source", default="source")
    c.add_argument("--target", default="target")
    c.add_argument("--weight", help="column with the strength of each edge")
    c.add_argument("--filter", help='condition on the columns, such as "time >= 100 and weight > 2"')
    c.add_argument("--dimensions", type=int, choices=(2, 3), default=2)
    c.add_argument("--iterations", type=int, default=1000)
    c.add_argument("--seed", type=int, default=0)
    c.add_argument("--threads", type=int)
    c.add_argument("--out", type=Path, help="file for the canvas (chora.viewport-v1), or a table of the nodes if the name ends in .arrow")
    c.set_defaults(run_command=_layout)

    c = sub.add_parser("solve-field", help="heat in solids or sound in fluids, checked against limits")
    c.add_argument("field", type=Path, help="chora.field-v1, or chora.board-v1 for a STEP assembly")
    c.add_argument("--threads", type=int, help="for sound; the result does not depend on it")
    c.add_argument("--out", type=Path, help="canvas file with the layer of the largest value; if the name ends in .arrow, a table with the sound at each receiver or the temperature of each cell")
    c.set_defaults(run_command=_field)

    c = sub.add_parser("hunt-econ", help="look for bad debt in a lending market, and reproduce it with Foundry")
    c.add_argument("market", type=Path, help="chora.market-v1")
    c.add_argument("--out", type=Path, required=True)
    c.add_argument("--project", type=Path, help="Foundry project; the generated test is written to its folder test/ and run")
    c.add_argument("--runs", type=int, default=4000)
    c.add_argument("--key", type=Path)
    c.set_defaults(run_command=_hunt)

    c = sub.add_parser("check-workers", help="predict OOM cascades, retry storms and deadlocks of a worker pool")
    c.add_argument("workers", type=Path, help="chora.workers-v1")
    c.add_argument("--out", type=Path, help="folder for the run")
    c.add_argument("--runs", type=int, default=500)
    c.add_argument("--key", type=Path)
    c.set_defaults(run_command=_workers)

    c = sub.add_parser("sweep-system", help="sweep distributed system cascade dynamics (queues, retries, leases, pools, rate limits, locks)")
    c.add_argument("system", type=Path, help="chora.system-v1 JSON/TOML (extracted parameters only; zero source code)")
    c.add_argument("--out", type=Path, required=True, help="folder for finding.json, run/, reproduction_spec.json, or chora-system.template.json")
    c.add_argument("--receipt", type=Path, help="optional real target execution receipt JSON to verify reproduction")
    c.add_argument("--runs", type=int, default=200)
    c.add_argument("--key", type=Path)
    c.set_defaults(run_command=_sweep_system)

    c = sub.add_parser("read-sketch", help="turn a drawing into a model or a field, and say what had to be guessed")
    c.add_argument("sketch", type=Path, help="chora.sketch-v1")
    c.add_argument("--out", type=Path, help="write the model or field here")
    c.set_defaults(run_command=_sketch)

    c = sub.add_parser("render", help="draw a run, a model, a solved field or a graph as PNG")
    c.add_argument("source", help="path in the workspace, artifact:// or run:// URI; #seed=12 picks a run")
    c.add_argument("--workspace", type=Path, default=Path("."))
    c.add_argument("--preset", default="auto", help="timeline:a,b  phase:x,y  bifurcation:p=low..high,x  slice-z=3  graph  cluster=3")
    c.add_argument("--tick", type=int)
    c.add_argument("--width", type=int, default=960)
    c.add_argument("--height", type=int, default=600)
    c.add_argument("--out", type=Path, help="also write the picture here")
    c.set_defaults(run_command=_render)

    c = sub.add_parser("sim-card", help="turn a verified sweep into a card for Modulo's inbox")
    c.add_argument("run", type=Path, help="folder of the sweep")
    c.add_argument("--trusted", type=Path, required=True, help="chora.trusted-keys-v1")
    c.add_argument("--kind", choices=("model", "workers", "market", "system"), default="model")
    c.add_argument("--out", type=Path, required=True)
    c.set_defaults(run_command=_card)

    c = sub.add_parser("serve", help="start the MCP server")
    c.add_argument("--workspace", type=Path, default=Path("."))
    c.add_argument("--host", default="127.0.0.1")
    c.add_argument("--port", type=int, default=8200)
    c.add_argument("--health-port", type=int, help="a second port that only answers /healthz, without TLS")
    c.add_argument("--timeout", type=float, default=300, help="seconds that one call may take")
    c.add_argument("--tokens", type=Path, help="JSON file with the callers")
    c.add_argument("--trusted", type=Path, help="chora.trusted-keys-v1; opens POST /v1/validate for the Praxis host")
    c.add_argument("--tls-cert", type=Path)
    c.add_argument("--tls-key", type=Path)
    c.add_argument("--tls-client-ca", type=Path, help="callers must have a certificate from this authority")
    c.set_defaults(run_command=_serve)
    return p


def main(argv: list[str] | None = None) -> int:
    a = parser().parse_args(argv)
    try:
        return a.run_command(a)
    except ChoraError as exc:
        print(json.dumps({"error": exc.code, "detail": exc.detail}, ensure_ascii=False), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
