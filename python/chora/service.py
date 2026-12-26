"""The eight operations behind the MCP server. Each takes a workspace and returns a JSON text below 2 KiB."""

import math
import os
import tempfile
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow as pa

from chora import _engine, card, field, gate, kernel_v1, model, pictures, schema, sketch, sources, step, sweep, table
from chora.bridges import laplace_seam, life_sweep, logos_seam, mev_routing, mev_sweep, morphe_thermal, physics_sweep, system_cascade
from chora.canonical import digest, dumps, sha256
from chora.errors import ChoraError, engine_errors
from chora.files import read_bytes, read_document, read_json
from chora.keys import load_key
from chora.workspace import Workspace, split

MAX_WINDOW = 100_000
SHOWN = 8  # values in an answer; all of them are in the artifact
ALGORITHMS = {"force": 2, "force3d": 3}
BOUNDARY = {"pcg_heat": ("sides", "air", "parts", "time"), "fdtd_wave": ("absorbing", "layer", "sources", "receivers", "duration")}


def _short(value: Any) -> Any:
    """Six digits are enough to read; the artifacts hold every bit."""
    if isinstance(value, float):
        return float(f"{value:.6g}") if math.isfinite(value) else None
    if isinstance(value, dict):
        return {k: _short(v) for k, v in value.items()}
    return [_short(v) for v in value] if isinstance(value, (list, tuple)) else value


def validate_model(ws: Workspace, model_uri: str | dict[str, Any], changes: dict[str, Any] | None = None) -> str:
    given = ws.document(model_uri)
    if given.get("schema") == "chora.model-v1":
        if changes:
            given = sources.merge(given, changes)
        return kernel_v1.validate_model_service(ws, given)
    _, document, _ = sources.to_model(given, changes)
    report = model.validate(document)
    fine = report["start"]["status"] == "OK" and not any(w["code"] == "STEP_TOO_LARGE" for w in report["warnings"])
    start = {k: v for k, v in report.pop("start").items() if v not in ("", None)}
    conserved = sorted(document.get("ledgers", {}))
    made = {} if document is given else {"model": ws.artifact(dumps(document).encode(), "json")}
    if given.get("schema") == "chora.sketch-v1":
        reading = sketch.document_of(given)[1]
        made |= {"read_as": {e.get("name") or e["id"]: e["read_as"] for e in reading["elements"]}, "guesses": reading["problems"]}
    return ws.fit({"ok": True, "approved": fine, **made, **report, "start": _short(start), "ledgers": conserved, "dt": document["dt"], "time_unit": document.get("time_unit", "s")}, ("clampable", "read_as", "guesses", "invariants", "ledgers", "warnings"))


def _uri(base: str, seed: int, parameters: dict[str, float]) -> str:
    return f"{base}#seed={seed}" + "".join(f"&{k}={v!r}" for k, v in parameters.items())


def run_sweep(ws: Workspace, model_uri: str | dict[str, Any], sweep_spec: str | dict[str, Any] | None = None, changes: dict[str, Any] | None = None, key: str | None = None) -> str:
    given = ws.document(model_uri)
    if given.get("schema") == "chora.model-v1":
        if changes:
            given = sources.merge(given, changes)
        return kernel_v1.run_sweep_service(ws, given)
    kind, document, spec = sources.to_model(given, changes)
    if spec and sweep_spec is not None:
        raise ChoraError("sweep.fixed", f"a {kind} file has a fixed sweep; leave sweep_spec out")
    if spec is None:
        if sweep_spec is None:
            raise ChoraError("request.invalid", "a model needs a sweep_spec")
        spec = ws.document(sweep_spec)
    done = sweep.run_sweep(document, spec, load_key(Path(key)) if key else None)
    receipt, rows, run = done.receipt, done.results, ws.save_run(done)
    ws.artifact(sweep.arrow_bytes(rows), "arrow")  # the receipt names both files by these URIs
    if done.trace:
        ws.artifact(done.trace, "arrow")
    status = rows["status"].to_numpy()
    first, count = spec["seeds"].get("first", 0), spec["seeds"]["count"]

    def named(i: int) -> dict[str, Any]:
        return {"seed": first + i % count, "tick": rows["tick"][i].as_py()} | ({"parameters": sweep.parameters_of(spec, i)} if spec.get("grid") else {})

    worst = None
    margins = [n for n in rows.column_names if n.startswith("margin.")]
    for name in margins:
        values = rows[name].to_numpy()
        if np.isnan(values).all():
            continue
        i = int(np.nanargmin(values))
        if worst is None or values[i] < worst["value"]:
            worst = {"invariant": name.removeprefix("margin."), "value": float(values[i])} | named(i)
    failing = [named(int(i)) | {"status": sweep.STATUS[status[i]], "state_xxh64": f"{rows['state_xxh64'][int(i)].as_py():016x}"} for i in np.flatnonzero(status)[:5]]
    answer: dict[str, Any] = {
        "ok": True, "approved": receipt["approved"], "run": run, "runs": receipt["runs"], "survival_rate": 1 - (receipt["breaches"] + receipt["invalid"]) / receipt["runs"],
        "breaches": receipt["breaches"], "invalid": receipt["invalid"], "worst_margin": _short(worst), "failing": failing, "signed": "signature" in receipt,
        "receipt": ws.artifact(dumps(receipt).encode(), "json"), "results": receipt["results"]["uri"],
    }  # fmt: skip
    if finding := receipt["finding"]:
        cause = finding["counterfactual"]
        answer["finding"] = _short({k: finding[k] for k in ("status", "reason", "where", "measured", "limit", "seed", "tick", "parameters")}) | {"cause": cause["cause"], "prevented_by": cause["prevented_by"][:4]}
        answer["trace"] = receipt["trace"]["uri"]
        answer["inspect"] = _uri(run, finding["seed"], finding["parameters"])
    if not receipt["approved"]:
        name = run.removeprefix("run://")
        card.write(card.of_run(ws.run(run)[0], kind, "chora.not_approved"), ws.path(f"{card.CARDS}/{name}"))
        answer["card"] = f"{card.CARDS}/{name}"
    return ws.fit(answer, ("failing", "worst_margin", "finding"))


def sweep_system(
    ws: Workspace,
    system_uri: str | dict[str, Any],
    changes: dict[str, Any] | None = None,
    runs: int | None = None,
    execution_receipt: dict[str, Any] | None = None,
    template_out: str | None = None,
    key: str | None = None,
) -> str:
    """Zero-source distributed system cascade sweep (ADR-0015 / BASANOS-248)."""
    system_cascade.assert_zero_source(system_uri)
    if changes is not None:
        system_cascade.assert_zero_source(changes)
    if execution_receipt is not None:
        system_cascade.assert_zero_source(execution_receipt)
    if runs is not None and (isinstance(runs, bool) or not isinstance(runs, int) or not 1 <= runs <= 20_000):
        raise ChoraError("request.invalid", "runs must be an integer between 1 and 20000")

    document = ws.document(system_uri)
    system_cascade.assert_zero_source(document)
    if changes:
        if "schema" in changes:
            raise ChoraError("request.invalid", "changes cannot change what kind of file it is")
        document = sources.merge(document, changes)
        system_cascade.assert_zero_source(document)

    template_rel = template_out or system_cascade.SYSTEM_TEMPLATE_FILENAME
    template_path = ws.path(template_rel)
    if template_path.is_dir():
        template_path = template_path / system_cascade.SYSTEM_TEMPLATE_FILENAME

    with tempfile.TemporaryDirectory() as tmp_dir:
        finding, done = system_cascade.hunt(
            document,
            Path(tmp_dir),
            execution_receipt=execution_receipt,
            key=load_key(Path(key)) if key else None,
            runs=system_cascade.RUNS if runs is None else runs,
        )
        if finding["status"] == "needs-parameters":
            written = Path(finding["template_path"]).read_bytes()
            template_path.parent.mkdir(parents=True, exist_ok=True)
            template_path.write_bytes(written)
            rel = template_path.relative_to(ws.root).as_posix()
            answer: dict[str, Any] = {
                "ok": True,
                "approved": False,
                "status": "needs-parameters",
                "kind": "model_result",
                "reproduced": False,
                "missing_parameters": finding["missing_parameters"],
                "template": rel,
                "template_artifact": ws.artifact(written, "json"),
                "reproduction_spec": None,
            }
            return ws.fit(answer, ("missing_parameters",))

        assert done is not None
        receipt, rows, run = done.receipt, done.results, ws.save_run(done)
        ws.artifact(sweep.arrow_bytes(rows), "arrow")
        if done.trace:
            ws.artifact(done.trace, "arrow")
        answer = {
            "ok": True,
            "approved": finding["approved"],
            "status": finding["status"],
            "kind": finding["kind"],
            "reproduced": finding["reproduced"],
            "run": run,
            "runs": receipt["runs"],
            "breaches": receipt["breaches"],
            "invalid": receipt["invalid"],
            "survival_rate": 1 - (receipt["breaches"] + receipt["invalid"]) / receipt["runs"],
            "signed": "signature" in receipt,
            "receipt": ws.artifact(dumps(receipt).encode(), "json"),
            "results": receipt["results"]["uri"],
            "finding": ws.artifact(dumps(finding).encode(), "json"),
        }
        if finding["reproduction_spec"] is not None:
            repro_spec = finding["reproduction_spec"]
            answer["failure"] = finding["failure"]
            answer["seed"] = finding["seed"]
            answer["second"] = finding["second"]
            answer["measured"] = _short(finding["measured"])
            answer["limit"] = _short(finding["limit"])
            answer["prevented_by"] = finding["prevented_by"][:4]
            answer["spec_sha256"] = repro_spec["spec_sha256"]
            answer["reproduction_spec"] = ws.artifact(dumps(repro_spec).encode(), "json")
            if receipt["trace"]:
                answer["trace"] = receipt["trace"]["uri"]
            if found := receipt["finding"]:
                answer["inspect"] = _uri(run, found["seed"], found["parameters"])
        if not receipt["approved"]:
            name = run.removeprefix("run://")
            card.write(card.of_run(ws.run(run)[0], "system", "chora.not_approved"), ws.path(f"{card.CARDS}/{name}"))
            answer["card"] = f"{card.CARDS}/{name}"
        return ws.fit(answer, ("prevented_by", "inspect", "trace", "card"))


def _session(ws: Workspace, uri: str) -> tuple[str, Any, Any, dict[str, Any] | None]:
    """Name, compiled model, a session at tick 0, and the finding when the URI names the run that was explained."""
    base, seed, given = split(uri)
    finding = None
    if base.startswith("run://"):
        folder, receipt = ws.run(base)
        document, spec = read_json(folder / "model.json"), read_json(folder / "sweep.json")
        if digest(document) != receipt["model_sha256"] or digest(spec) != receipt["sweep_sha256"]:
            raise ChoraError("receipt.artifact", "the model or the sweep is not the one in the receipt")
        document, finding = sweep.effective(document, spec), receipt["finding"]
        if seed is None and not given and finding:
            seed, given = finding["seed"], finding["parameters"]
        if finding and (seed, given) != (finding["seed"], finding["parameters"]):
            finding = None
        seed = spec["seeds"].get("first", 0) if seed is None else seed
    else:
        document = read_document(ws.file(base))
    seed = 1 if seed is None else seed
    compiled = model.compile_model(document)
    with engine_errors():
        return f"{compiled.name}, seed {seed}", compiled, _engine.Session(compiled, seed=seed, parameters=given), finding


def _is_table(ws: Workspace, uri: str) -> bool:
    if uri.startswith("run://"):
        return False
    with ws.file(split(uri)[0]).open("rb") as f:
        return f.read(6) in (b"ARROW1", b"PAR1\x15\x04") or uri.endswith((".arrow", ".parquet"))


def _watch(compiled: Any, wanted: list[str] | None) -> list[str]:
    return list(dict.fromkeys(wanted)) if wanted else model.watched(compiled, sweep.MAX_TRACE_COLUMNS)


def _forward(session: Any, tick: int) -> dict[str, Any]:
    outcome = session.forward(tick)
    if session.tick < tick:
        raise ChoraError("inspect.tick", f"the run ends at tick {session.tick} with {outcome['status']}")
    return outcome


def rewind_inspect(ws: Workspace, trace_uri: str, target_tick: int, window: int = 20, watch_vars: list[str] | None = None) -> str:
    if not 0 <= target_tick <= 1 << 40 or not 1 <= window <= MAX_WINDOW:
        raise ChoraError("request.invalid", f"target_tick is 0 or more, window 1 to {MAX_WINDOW}")
    start = max(0, target_tick - window)
    answer: dict[str, Any] = {"ok": True, "tick": target_tick}
    rates: dict[str, float] = {}
    if _is_table(ws, trace_uri):
        past = table.read(ws.file(trace_uri))
        if "tick" not in past.column_names:
            raise ChoraError("table.columns", "a trace has a column 'tick'")
        ticks = past["tick"].to_numpy()
        if not len(ticks) or not ticks[0] <= target_tick <= ticks[-1]:
            raise ChoraError("inspect.tick", f"the trace has ticks {ticks[0]} to {ticks[-1]}" if len(ticks) else "the trace is empty")
        names = watch_vars or [n for n in past.column_names if n != "tick"]
        if missing := [n for n in names if n not in past.column_names]:
            raise ChoraError("table.columns", f"the trace has no '{missing[0][:60]}'")
        past = past.select(["tick", *dict.fromkeys(names)]).filter(pa.array((ticks >= start) & (ticks <= target_tick)))
        dt = None
    else:
        title, compiled, session, finding = _session(ws, trace_uri)
        with engine_errors():
            outcome = _forward(session, target_tick)
            past = pa.table(session.trace(_watch(compiled, watch_vars), first=start))
            for name in past.column_names[1:]:
                base, _, entity = name.partition("[")
                if compiled.quantities()[base][0] in ("stock", "variable"):
                    rates[name] = session.rate(base, int(entity[:-1] or 0) if entity else 0)
            answer |= {"run_status": outcome["status"], "state_sha256": session.state_sha256, "margins": _short(session.margins())}
        if finding and finding["tick"] == target_tick and finding["state_sha256"] != session.state_sha256:
            raise ChoraError("replay.differs", "this engine does not get the state that the receipt names")
        answer["run"], dt = title, compiled.dt
    if not past.num_rows:
        raise ChoraError("inspect.tick", "no tick of the trace lies in the window")
    steps = past["tick"].to_numpy()
    changes = []
    for name in past.column_names[1:]:
        v = past[name].to_numpy().astype(float)
        a, b = float(v[0]), float(v[-1])
        size = max(abs(a), abs(b))
        entry: dict[str, Any] = {"name": name, "value": b, "change": b - a, "relative": (b - a) / size if size else 0.0}
        if name in rates:
            entry["derivative"] = rates[name]
        elif len(v) > 1:
            entry["derivative"] = (b - float(v[-2])) / (float(steps[-1] - steps[-2]) * (dt or 1))
        if len(v) > 1:
            jump = int(np.nanargmax(np.abs(np.diff(v)))) if np.isfinite(np.diff(v)).any() else 0
            entry["largest_step_at"] = int(steps[jump + 1])
        changes.append(entry)
    if not watch_vars:  # what moved most comes first
        changes.sort(key=lambda c: (-abs(c["relative"]) if math.isfinite(c["relative"]) else -math.inf, c["name"]))
    answer |= {"from_tick": int(steps[0]), "values": [_short(c) for c in changes[:SHOWN]], "value_count": len(changes), "derivative_per": "time unit" if dt else "tick"}
    answer["window"] = ws.artifact(sweep.arrow_bytes(past), "arrow")
    return ws.fit(answer, ("margins", "values"))


def layout_graph(ws: Workspace, arrow_edges_uri: str, algorithm: str = "force", filter_expr: str | None = None) -> str:
    if algorithm not in ALGORITHMS:
        raise ChoraError("request.invalid", f"algorithm is {' or '.join(ALGORITHMS)}")
    edges = table.read(ws.file(arrow_edges_uri))
    with engine_errors():
        graph = _engine.Graph(edges, weight="weight" if "weight" in edges.column_names else "")
        if filter_expr:
            graph = graph.filtered(edges, filter_expr)
        laid = graph.layout(dimensions=ALGORITHMS[algorithm], threads=sweep.threads())
        cluster, clusters, modularity = graph.communities()
        rank, (cut_nodes, cut_edges), components = graph.pagerank(), graph.cuts(), graph.components()
        position, ids = laid["position"], graph.node_ids()
        nodes = pa.table({"id": ids, **{a: position[:, i] for i, a in enumerate("xyz"[: position.shape[1]])}, "cluster": cluster, "pagerank": rank, "component": components})
        answer = {
            "ok": True, "nodes": graph.node_count, "edges": graph.edge_count, "converged": laid["converged"], "iterations": laid["iterations"], "clusters": clusters,
            "modularity": round(modularity, 4), "largest_clusters": [{"cluster": int(c), "nodes": int(np.bincount(cluster)[c])} for c in np.argsort(-np.bincount(cluster), kind="stable")[:3]],
            "components": len(np.unique(components)), "cut_node_count": len(cut_nodes), "cut_nodes": [str(ids[int(i)])[:40] for i in cut_nodes[:5]], "cut_edge_count": len(cut_edges),
            "cut_edge_rows": [int(e) for e in cut_edges[:5]], "top_nodes": [str(ids[int(i)])[:40] for i in np.argsort(-rank, kind="stable")[:5]], "position_sha256": sha256(position.tobytes()),
            "table": ws.artifact(sweep.arrow_bytes(nodes), "arrow"),
        }  # fmt: skip
        if position.shape[1] == 2:
            size = np.sqrt(rank * graph.node_count).astype("f4")
            canvas = _engine.write_viewport("graph", 0, "", [("node.position", position), ("node.size", size), ("node.cluster", cluster), ("edge.nodes", graph.pairs())])
            answer["canvas"] = ws.artifact(canvas, "bin")
    return ws.fit(answer, ("cut_nodes", "top_nodes"))


def _seed_vector(graph: Any, ids: Any, seed_weights: dict[str, float] | list[float]) -> list[float]:
    n = graph.node_count
    if isinstance(seed_weights, dict):
        if not seed_weights:
            raise ChoraError("graph.seed", "seed_weights must not be empty")
        id_list = ids.tolist() if hasattr(ids, "tolist") else list(ids)
        index = {str(x): i for i, x in enumerate(id_list)}
        vec = [0.0] * n
        for raw_key, raw_val in seed_weights.items():
            if isinstance(raw_val, bool) or not isinstance(raw_val, (int, float)):
                raise ChoraError("graph.seed", "seed weights must be finite and non-negative")
            val = float(raw_val)
            if not math.isfinite(val) or val < 0.0:
                raise ChoraError("graph.seed", "seed weights must be finite and non-negative")
            key = str(raw_key)
            if key not in index:
                raise ChoraError("graph.seed", f"unknown seed node '{key[:60]}'")
            vec[index[key]] = val
        if not any(v > 0.0 for v in vec):
            raise ChoraError("graph.seed", "seed weights must have a positive sum")
        return vec
    if isinstance(seed_weights, list):
        if len(seed_weights) != n:
            raise ChoraError("graph.size", "seed_weights must match the number of nodes")
        vec = []
        for raw_val in seed_weights:
            if isinstance(raw_val, bool) or not isinstance(raw_val, (int, float)):
                raise ChoraError("graph.seed", "seed weights must be finite and non-negative")
            val = float(raw_val)
            if not math.isfinite(val) or val < 0.0:
                raise ChoraError("graph.seed", "seed weights must be finite and non-negative")
            vec.append(val)
        if not any(v > 0.0 for v in vec):
            raise ChoraError("graph.seed", "seed weights must have a positive sum")
        return vec
    raise ChoraError("graph.seed", "seed_weights must be a mapping of node id to weight or a list of weights")


def personalized_pagerank(
    ws: Workspace,
    arrow_edges_uri: str,
    seed_weights: dict[str, float] | list[float],
    alpha: float = 0.85,
    tol: float = 1e-7,
    max_iter: int = 200,
    top_k: int | None = None,
    include_viewport: bool = True,
    filter_expr: str | None = None,
) -> str:
    if isinstance(alpha, bool) or not isinstance(alpha, (int, float)) or not (math.isfinite(float(alpha)) and 0.0 <= float(alpha) < 1.0):
        raise ChoraError("graph.damping", "alpha must be at least 0 and below 1")
    if isinstance(tol, bool) or not isinstance(tol, (int, float)) or not (math.isfinite(float(tol)) and float(tol) > 0.0):
        raise ChoraError("graph.tolerance", "tolerance must be positive and finite")
    if isinstance(max_iter, bool) or not isinstance(max_iter, int) or not (1 <= max_iter <= 100_000):
        raise ChoraError("graph.iterations", "max_iter must be an integer between 1 and 100000")
    if top_k is not None and (isinstance(top_k, bool) or not isinstance(top_k, int) or top_k < 1):
        raise ChoraError("request.invalid", "top_k must be a positive integer")
    edges = table.read(ws.file(arrow_edges_uri))
    with engine_errors():
        graph = _engine.Graph(edges, weight="weight" if "weight" in edges.column_names else "")
        if filter_expr:
            graph = graph.filtered(edges, filter_expr)
        ids = graph.node_ids()
        weights_vec = _seed_vector(graph, ids, seed_weights)
        threads = sweep.threads()
        scores = graph.personalized_pagerank(weights_vec, alpha=float(alpha), tol=float(tol), max_iter=max_iter, threads=threads)
        if top_k is not None and top_k < graph.node_count:
            active, orig_nodes, _ = graph.extract_subgraph(scores, top_k)
            active_scores = scores[orig_nodes]
        else:
            active = graph
            active_scores = scores
        active_ids = active.node_ids()
        active_id_list = active_ids.tolist() if hasattr(active_ids, "tolist") else list(active_ids)
        cluster, clusters, modularity = active.communities()
        cut_nodes, cut_edges = active.cuts()
        is_cut = np.zeros(active.node_count, dtype=np.uint8)
        if len(cut_nodes):
            is_cut[cut_nodes] = 1
        order = np.argsort(-active_scores, kind="stable")
        scores_digest = sha256(scores.tobytes())
        columns: dict[str, Any] = {
            "id": active_ids,
            "score": active_scores,
            "cluster": cluster,
            "is_cut_node": is_cut,
        }
        answer: dict[str, Any] = {
            "ok": True,
            "nodes": graph.node_count,
            "edges": graph.edge_count,
            "subgraph_nodes": active.node_count,
            "subgraph_edges": active.edge_count,
            "alpha": float(alpha),
            "tol": float(tol),
            "scores_sha256": scores_digest,
            "clusters": clusters,
            "modularity": round(modularity, 4),
            "cut_node_count": len(cut_nodes),
            "cut_nodes": [str(active_id_list[int(i)])[:40] for i in cut_nodes[:8]],
            "cut_edge_count": len(cut_edges),
            "cut_edge_rows": [int(e) for e in cut_edges[:8]],
            "top_nodes": [
                {"id": str(active_id_list[int(i)])[:40], "score": _short(float(active_scores[int(i)])), "cluster": int(cluster[int(i)])}
                for i in order[:SHOWN]
            ],
        }
        if include_viewport and active.node_count > 0:
            laid = active.layout(dimensions=2, threads=threads)
            position = laid["position"]
            columns["x"] = position[:, 0]
            columns["y"] = position[:, 1]
            size = np.sqrt(np.maximum(active_scores, 0.0) * active.node_count).astype("f4")
            vp_bytes = _engine.write_viewport(
                "graph",
                0,
                scores_digest[:16],
                [("node.position", position), ("node.size", size), ("node.cluster", cluster), ("edge.nodes", active.pairs())],
            )
            answer["viewport"] = ws.artifact(vp_bytes, "bin")
            answer["position_sha256"] = sha256(position.tobytes())
        nodes_table = pa.table(columns)
        answer["table"] = ws.artifact(sweep.arrow_bytes(nodes_table), "arrow")
    return ws.fit(answer, ("cut_edge_rows", "cut_nodes", "top_nodes"))


def solve_field(ws: Workspace, geometry_uri: str, boundary_spec: str | dict[str, Any] | None = None, solver_kind: str | None = None) -> str:
    if solver_kind not in (None, *BOUNDARY):
        raise ChoraError("request.invalid", "solver_kind is pcg_heat or fdtd_wave")
    board = False
    path, boundary = ws.file(geometry_uri), ws.document(boundary_spec) if boundary_spec is not None else {}
    if path.suffix.lower() in (".step", ".stp") or (geometry := read_document(path)).get("schema") == "chora.board-v1":
        if solver_kind == "fdtd_wave":
            raise ChoraError("request.invalid", "a STEP assembly is solved for heat only")
        if path.suffix.lower() in (".step", ".stp"):
            document, source = {"schema": "chora.board-v1", "name": path.stem, **boundary, "step": path.name}, path
        else:
            document = geometry | boundary
            schema.check("chora.board-v1", document)
            source = ws.path(str(path.parent.relative_to(ws.root) / document["step"]))
        cell, solver = document.get("cell"), "pcg_heat"
        schema.check("chora.board-v1", document)
        out = morphe_thermal.check(document, step.solids(read_bytes(source, morphe_thermal.MAX_STEP)))
        board = True
    else:
        if geometry.get("schema") == "chora.sketch-v1":
            geometry, _ = sketch.document_of(geometry)
        schema.check("chora.field-v1", geometry)
        solver, cell = geometry["solver"], geometry["cell"]
        if solver_kind not in (None, solver):
            raise ChoraError("request.invalid", f"the geometry is made for {solver}")
        if unknown := sorted(set(boundary) - set(BOUNDARY[solver])):
            raise ChoraError("request.invalid", f"boundary_spec may hold {', '.join(BOUNDARY[solver])}, not '{unknown[0][:60]}'")
        out = field.solve(geometry | boundary, sweep.threads())
    failed = None
    if board and not out.accepted:
        failed = f"{card.CARDS}/{digest(out.report)}"
        card.write(card.of_board(out, cell, "chora.not_approved"), ws.path(failed))
    report = dict(out.report)
    approved, solved = report.pop("accepted"), report["status"] == "OK"
    rows = report.pop("parts", None) or report.pop("receivers", None) or {}
    report.pop("receivers", None)
    order = sorted(rows, key=lambda n: rows[n].get("within", True))  # what breaks a limit comes first
    answer = {"ok": True, "approved": approved, **_short(report), "results": {n: _short(rows[n]) for n in order[:SHOWN]}, "result_count": len(rows)}
    if failed:
        answer["card"] = failed
    if solved:
        answer["grid"] = ws.artifact(sweep.arrow_bytes(pictures.grid_table(out.values, out.size, cell, solver, out.report["name"])), "arrow")
        if out.series:
            answer["series"] = ws.artifact(sweep.arrow_bytes(pa.table(out.series)), "arrow")
    answer["report"] = ws.artifact(dumps(out.report).encode(), "json")
    return ws.fit(answer, ("warnings", "results"))


def render_frame(ws: Workspace, trace_or_graph_uri: str, tick: int | None = None, camera_preset: str = "auto", width: int = 960, height: int = 600) -> str:
    uri = trace_or_graph_uri
    if tick is not None and not 0 <= tick <= 1 << 40:
        raise ChoraError("request.invalid", "tick is 0 or more")
    size = {"width": width, "height": height}
    if uri.startswith("run://"):
        head = b""
    else:
        path = ws.file(split(uri)[0])
        with path.open("rb") as f:
            head = f.read(8)
    if head == b"CHORAVP1":
        drawn = pictures.of_viewport(read_bytes(path, 1 << 30), camera_preset, "Graph", **size)
    elif head[:6] == b"ARROW1" or head[:4] == b"PAR1":
        data = table.read(path)
        if pictures.GRID in (data.schema.metadata or {}):
            drawn = pictures.of_grid(data, camera_preset, **size)
        elif "tick" in data.column_names:
            drawn = pictures.of_trace(data, int(data["tick"][-1].as_py()) if tick is None and len(data) else tick or 0, camera_preset, "Trace", [], **size)
        else:
            raise ChoraError("render.data", "the table is neither a trace nor a field")
    elif camera_preset.startswith("bifurcation"):
        base, seed, given = split(uri)
        document = read_document(ws.file(base)) if not base.startswith("run://") else read_json(ws.run(base)[0] / "model.json")
        drawn = pictures.bifurcation(document, camera_preset, 300 if tick is None else tick, 1 if seed is None else seed, given, **size)
    else:
        title, compiled, session, finding = _session(ws, uri)
        with engine_errors():
            # The whole run, unless a tick beyond its end was asked for.
            outcome = session.forward(compiled.ticks)
            end = session.tick
            names = [n for n in camera_preset.partition(":")[2].replace(" ", "").split(",") if n]
            past = pa.table(session.trace(names or _watch(compiled, None), first=0, every=max(1, end // 50_000)))
        at = tick if tick is not None else finding["tick"] if finding else end
        drawn = pictures.of_trace(past, min(at, end) if tick is None else at, camera_preset, title, [outcome["tick"]] if outcome["status"] != "OK" else [], **size)
    return ws.fit({"ok": True, "image": ws.artifact(drawn.png, "png"), "pixel_sha256": drawn.pixels, "renderer": drawn.renderer, "width": width, "height": height, **_short(drawn.shows)})


def chora_mev_route_closure(
    ws: Workspace,
    graph_uri: str | dict[str, Any],
    target_token: str,
    optimal_trade_size_usd: float,
    numeraires: list[str] | None = None,
    min_depth_multiplier: float = 3.0,
    as_of_block: int | None = None,
    observed_as_of_block: int | None = None,
    max_hops: int = 5,
) -> str:
    """Domain I v3.0 MEV-106 bitemporal CSR flash-route closure query with CHORAVP1 viewport."""
    if isinstance(graph_uri, str):
        system_cascade.assert_zero_source(graph_uri)
    else:
        mev_routing.assert_zero_source_graph(graph_uri)
    mev_sweep.assert_zero_source(target_token)
    if numeraires is not None:
        mev_sweep.assert_zero_source(numeraires)

    document = ws.document(graph_uri)
    mev_routing.assert_zero_source_graph(document)

    closure = mev_routing.query_flash_route_closure(
        document,
        target_token,
        optimal_trade_size_usd=optimal_trade_size_usd,
        numeraires=mev_routing.CANONICAL_NUMERAIRES if numeraires is None else numeraires,
        min_depth_multiplier=min_depth_multiplier,
        as_of_block=as_of_block,
        observed_as_of_block=observed_as_of_block,
        max_hops=max_hops,
    )
    metrics = closure.to_dict()
    viewport_uri = ws.artifact(closure.viewport_bytes, "bin")
    report_uri = ws.artifact(dumps(metrics).encode(), "json")
    answer: dict[str, Any] = {
        "ok": True,
        "approved": closure.routable,
        "routable": closure.routable,
        "prune_reason": closure.prune_reason,
        "target_token": closure.target_token,
        "numeraire": closure.numeraire,
        "flash_source": _short(closure.flash_source),
        "bottleneck_liquidity_usd": _short(closure.bottleneck_liquidity_usd),
        "required_bottleneck_usd": _short(closure.required_bottleneck_usd),
        "depth_ratio": _short(closure.depth_ratio),
        "hops_to_numeraire": closure.hops_to_numeraire,
        "cycle_hops": closure.cycle_hops,
        "distinct_protocol_families": closure.distinct_protocol_families,
        "total_fee_bps": _short(closure.total_fee_bps),
        "csr_stats": closure.csr_stats,
        "viewport": viewport_uri,
        "viewport_sha256": closure.viewport_sha256,
        "report": report_uri,
    }
    return ws.fit(answer, ("flash_source", "csr_stats", "report"))


def chora_mev_sweep(
    ws: Workspace,
    mev_uri: str | dict[str, Any],
    changes: dict[str, Any] | None = None,
    seed: int = 0,
    trajectories: int | None = None,
    template_out: str | None = None,
) -> str:
    """Domain I v3.0 MEV-108 zero-source ``chora-mev.template.json`` -> ``chora.witness-v1`` sweep."""
    if isinstance(mev_uri, str):
        system_cascade.assert_zero_source(mev_uri)
    else:
        mev_sweep.assert_zero_source(mev_uri)
    if changes is not None:
        mev_sweep.assert_zero_source(changes)

    document = ws.document(mev_uri)
    mev_sweep.assert_zero_source(document)
    if changes:
        if "schema" in changes:
            raise ChoraError("request.invalid", "changes cannot change what kind of file it is")
        document = sources.merge(document, changes)
        mev_sweep.assert_zero_source(document)

    resolved_trajectories = mev_sweep.DEFAULT_TRAJECTORIES if trajectories is None else trajectories
    witness = mev_sweep.sweep_mev(document, out=None, seed=seed, trajectories=resolved_trajectories)

    if witness["status"] == "needs-market":
        template_rel = template_out or mev_sweep.MEV_TEMPLATE_FILENAME
        template_path = ws.path(template_rel)
        if template_path.is_dir():
            template_path = template_path / mev_sweep.MEV_TEMPLATE_FILENAME
        written_path = mev_sweep.write_template(
            template_path.parent,
            partial=document,
            missing=witness["missing_parameters"],
            filename=template_path.name,
        )
        written = written_path.read_bytes()
        rel = written_path.relative_to(ws.root).as_posix()
        answer: dict[str, Any] = {
            "ok": True,
            "approved": False,
            "status": "needs-market",
            "classification": None,
            "missing_parameters": witness["missing_parameters"],
            "template": rel,
            "template_artifact": ws.artifact(written, "json"),
            "witness": ws.artifact(dumps(witness).encode(), "json"),
            "witness_sha256": witness["witness_sha256"],
        }
        return ws.fit(answer, ("missing_parameters",))

    witness_uri = ws.artifact(dumps(witness).encode(), "json")
    answer = {
        "ok": True,
        "approved": witness["approved"],
        "status": witness["status"],
        "classification": witness["classification"],
        "archetype": witness["archetype"],
        "numeraire": witness["numeraire"],
        "seed": witness["seed"],
        "trajectories": witness["trajectories"],
        "optimal_trade_size_usd": _short(witness["optimal_trade_size_usd"]),
        "summary": _short(witness["summary"]),
        "by_latency_slip": _short(witness["by_latency_slip"]),
        "witness": witness_uri,
        "witness_sha256": witness["witness_sha256"],
    }
    return ws.fit(answer, ("by_latency_slip", "summary"))


def chora_physics_sweep(
    ws: Workspace,
    physics_uri: str | dict[str, Any],
    changes: dict[str, Any] | None = None,
    seed: int | None = None,
    iterations: int | None = None,
    template_out: str | None = None,
) -> str:
    """Domain IV ADR-0018 (MORPHE-110, 111, SAB-HW-05) zero-source multi-physics thermal & PDN droop sweep."""
    if isinstance(physics_uri, str):
        physics_sweep.assert_zero_source_uri(physics_uri)
    else:
        physics_sweep.assert_zero_source(physics_uri)
    if changes is not None:
        physics_sweep.assert_zero_source(changes)

    document = ws.document(physics_uri)
    physics_sweep.assert_zero_source(document)
    if changes:
        if "schema" in changes:
            raise ChoraError("request.invalid", "changes cannot change what kind of file it is")
        document = sources.merge(document, changes)
        physics_sweep.assert_zero_source(document)

    witness = physics_sweep.sweep_physics(document, out=None, seed=seed, iterations=iterations)

    if witness["status"] == "needs-parameters":
        template_rel = template_out or physics_sweep.PHYSICS_TEMPLATE_FILENAME
        template_path = ws.path(template_rel)
        if template_path.is_dir():
            template_path = template_path / physics_sweep.PHYSICS_TEMPLATE_FILENAME
        written_path = physics_sweep.write_template(
            template_path.parent,
            partial=document,
            missing=witness["missing_parameters"],
            filename=template_path.name,
        )
        written = written_path.read_bytes()
        rel = written_path.relative_to(ws.root).as_posix()
        answer: dict[str, Any] = {
            "ok": True,
            "approved": False,
            "pass_signoff": False,
            "status": "needs-parameters",
            "missing_parameters": witness["missing_parameters"],
            "template": rel,
            "template_artifact": ws.artifact(written, "json"),
            "witness": ws.artifact(dumps(witness).encode(), "json"),
            "witness_sha256": witness["witness_sha256"],
        }
        return ws.fit(answer, ("missing_parameters",))

    witness_uri = ws.artifact(dumps(witness).encode(), "json")
    compact_corners = {
        corner: {
            "worst_droop_mv": _short(slice_data["worst_droop_mv"]),
            "peak_junction_c": _short(slice_data["peak_junction_c"]),
            "derated_sta_guardband_ns": _short(slice_data["derated_sta_guardband_ns"]),
            "pass_signoff": slice_data["pass_signoff"],
        }
        for corner, slice_data in witness["corner_summary"].items()
    }
    answer = {
        "ok": True,
        "approved": witness["approved"],
        "pass_signoff": witness["pass_signoff"],
        "status": witness["status"],
        "design_id": witness["design_id"],
        "seed": witness["seed"],
        "iterations": witness["iterations"],
        "worst_droop_mv": _short(witness["worst_droop_mv"]),
        "peak_junction_c": _short(witness["peak_junction_c"]),
        "derated_sta_guardband_ns": _short(witness["derated_sta_guardband_ns"]),
        "thermal_runaway_detected": witness["thermal_runaway_detected"],
        "droop_violation_detected": witness["droop_violation_detected"],
        "corner_summary": compact_corners,
        "witness": witness_uri,
        "witness_sha256": witness["witness_sha256"],
    }
    return ws.fit(answer, ("corner_summary",))


def chora_life_sweep(
    ws: Workspace,
    life_uri: str | dict[str, Any],
    changes: dict[str, Any] | None = None,
    seed: int | None = None,
    iterations: int | None = None,
    template_out: str | None = None,
) -> str:
    """Domain VI ADR-0019 (MODULO-203, 206) zero-PII stochastic milestone & financial runway sweep."""
    if isinstance(life_uri, str):
        life_sweep.assert_zero_pii_uri(life_uri)
    else:
        life_sweep.assert_zero_pii(life_uri)
    if changes is not None:
        life_sweep.assert_zero_pii(changes)

    document = ws.document(life_uri)
    life_sweep.assert_zero_pii(document)
    if changes:
        if "schema" in changes:
            raise ChoraError("request.invalid", "changes cannot change what kind of file it is")
        document = sources.merge(document, changes)
        life_sweep.assert_zero_pii(document)

    witness = life_sweep.sweep_life(document, out=None, seed=seed, iterations=iterations)

    if witness["status"] == "needs-parameters":
        template_rel = template_out or life_sweep.LIFE_TEMPLATE_FILENAME
        template_path = ws.path(template_rel)
        if template_path.is_dir():
            template_path = template_path / life_sweep.LIFE_TEMPLATE_FILENAME
        written_path = life_sweep.write_template(
            template_path.parent,
            partial=document,
            missing=witness["missing_parameters"],
            filename=template_path.name,
        )
        written = written_path.read_bytes()
        rel = written_path.relative_to(ws.root).as_posix()
        answer: dict[str, Any] = {
            "ok": True,
            "approved": False,
            "status": "needs-parameters",
            "mode": witness["mode"],
            "missing_parameters": witness["missing_parameters"],
            "template": rel,
            "template_artifact": ws.artifact(written, "json"),
            "witness": ws.artifact(dumps(witness).encode(), "json"),
            "witness_sha256": witness["witness_sha256"],
        }
        return ws.fit(answer, ("missing_parameters",))

    witness_uri = ws.artifact(dumps(witness).encode(), "json")
    compact_milestone = None
    if witness["milestone_summary"] is not None:
        ms = witness["milestone_summary"]
        compact_milestone = {
            "p50_hours": _short(ms["p50_hours"]),
            "p80_hours": _short(ms["p80_hours"]),
            "p95_hours": _short(ms["p95_hours"]),
            "p50_completion_date": ms["p50_completion_date"],
            "p80_completion_date": ms["p80_completion_date"],
            "p95_completion_date": ms["p95_completion_date"],
            "p80_buffer_hours": _short(ms["p80_buffer_hours"]),
            "chora_p80_completion_prob": _short(ms["chora_p80_completion_prob"]),
            "pass_milestone": ms["pass_milestone"],
            "task_count": len(ms["per_task"]),
        }
    compact_runway = None
    if witness["runway_summary"] is not None:
        rs = witness["runway_summary"]
        compact_runway = {
            "target_runway_months": rs["target_runway_months"],
            "p10_runway_months": _short(rs["p10_runway_months"]),
            "p50_runway_months": _short(rs["p50_runway_months"]),
            "p80_runway_months": _short(rs["p80_runway_months"]),
            "p95_runway_months": _short(rs["p95_runway_months"]),
            "buffer_survival_prob": _short(rs["buffer_survival_prob"]),
            "solvency_prob": _short(rs["solvency_prob"]),
            "pass_runway": rs["pass_runway"],
        }
    answer = {
        "ok": True,
        "approved": witness["approved"],
        "status": witness["status"],
        "cycle_id": witness["cycle_id"],
        "custody_tier": witness["custody_tier"],
        "mode": witness["mode"],
        "seed": witness["seed"],
        "iterations": witness["iterations"],
        "chora_p80_completion_prob": _short(witness["chora_p80_completion_prob"]),
        "buffer_survival_prob": _short(witness["buffer_survival_prob"]),
        "milestone_summary": compact_milestone,
        "runway_summary": compact_runway,
        "witness": witness_uri,
        "witness_sha256": witness["witness_sha256"],
    }
    return ws.fit(answer, ("runway_summary", "milestone_summary"))


def analyze_csr(ws: Workspace, csr_uri: str | dict[str, Any]) -> str:
    """Execute ADR-0017 ``chora.csr-v1`` sparse graph analysis in C++17 with CHORAVP1 projection."""
    return kernel_v1.analyze_csr_service(ws, csr_uri)


def chora_logos_boundary_hunt(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    max_wall_ms: float = logos_seam.LOGOS_FAST_LANE_WALL_MS,
    threads: int | None = None,
) -> str:
    """ADR-0021 (LOGOS-230) pre-proof Fast Lane ``boundary_hunt`` falsification for ``Logos`` (:8300)."""
    return logos_seam.fast_boundary_hunt_service(ws, model_uri, max_wall_ms=max_wall_ms, threads=threads)


def chora_sweep_with_logos_envelope(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    envelope_uri: str | dict[str, Any],
    source_kind: str | None = None,
    threads: int | None = None,
) -> str:
    """ADR-0021 (LOGOS-230) ``logos.envelope-v1`` proven polytope sweep over ``chora.model-v1`` or ``chora.physics-v1``."""
    return logos_seam.envelope_sweep_service(ws, model_uri, envelope_uri, source_kind=source_kind, threads=threads)


def chora_calibrate_from_laplace(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    histograms_uri: str | dict[str, Any],
    parameter_map: dict[str, str] | None = None,
) -> str:
    """ADR-0022 (LAPLACE-308) bind ``laplace_calibrated`` empirical latency histograms into a DES ``chora.model-v1``."""
    return laplace_seam.calibrate_from_laplace_service(
        ws,
        model_uri,
        histograms_uri,
        parameter_map=parameter_map,
    )


def chora_des_sweep_for_laplace(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    event_map: dict[str, str] | None = None,
    virtual_clock_start_ns: int = laplace_seam.DEFAULT_VIRTUAL_CLOCK_START_NS,
    quantum_rbc: int = laplace_seam.DEFAULT_QUANTUM_RBC,
    threads: int | None = None,
) -> str:
    """ADR-0022 (LAPLACE-308) execute deterministic ``des_calendar`` sweep and lower violating witness into ``laplace.schedule-v1``."""
    return laplace_seam.des_sweep_for_laplace_service(
        ws,
        model_uri,
        event_map=event_map,
        virtual_clock_start_ns=virtual_clock_start_ns,
        quantum_rbc=quantum_rbc,
        threads=threads,
    )


def compile_dynamical_model(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    changes: dict[str, Any] | None = None,
    attempt_id: str | None = None,
) -> str:
    """ADR-0017 canonical alias (`TECHNE-130`): validate & compile a `chora.model-v1` (or legacy model) with `< 1 ms` provenance gate."""
    given = ws.document(model_uri)
    if given.get("schema") == "chora.model-v1":
        if changes:
            given = sources.merge(given, changes)
        return kernel_v1.validate_model_service(ws, given, attempt_id=attempt_id)
    return validate_model(ws, model_uri, changes=changes)


def sweep_envelope(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    envelope_uri: str | dict[str, Any] | None = None,
    sweep_spec: str | dict[str, Any] | None = None,
    changes: dict[str, Any] | None = None,
    facet_fraction: float | None = None,
    source_kind: str | None = None,
    attempt_id: str | None = None,
    key: str | None = None,
) -> str:
    """ADR-0017 canonical alias (`TECHNE-130` / `CHORA-105`): run a deterministic envelope sweep (facet-biased when a `logos.envelope-v1` is provided)."""
    given = ws.document(model_uri)
    if changes:
        given = sources.merge(given, changes)
    if envelope_uri is not None:
        if given.get("schema") == "chora.model-v1":
            frac = 0.65 if facet_fraction is None else facet_fraction
            return logos_seam.facet_biased_envelope_sweep_service(
                ws,
                envelope_uri,
                given,
                facet_fraction=frac,
                source_kind=source_kind,
                attempt_id=attempt_id,
            )
        return logos_seam.envelope_sweep_service(ws, given, envelope_uri, source_kind=source_kind)
    if given.get("schema") == "chora.model-v1":
        return kernel_v1.run_sweep_service(ws, given, attempt_id=attempt_id)
    return run_sweep(ws, model_uri, sweep_spec=sweep_spec, changes=changes, key=key)


def _inspect_witness_document(
    ws: Workspace,
    doc: dict[str, Any],
    *,
    target_tick: int | None = None,
    window: int = 20,
    watch_vars: list[str] | None = None,
) -> str:
    """Inspect a `chora.witness-v1` or `logos.witness-v1` trajectory and return a compact `< 2 KiB` summary."""
    witness_schema = str(doc.get("schema", ""))
    events_raw: list[dict[str, Any]]
    if witness_schema == "chora.witness-v1":
        events_raw = [
            {
                "step": int(ev.get("step_or_time_ns", idx)),
                "transition": str(ev.get("transition_id", "")),
                "state": dict(ev.get("state_snapshot") or {}),
            }
            for idx, ev in enumerate(doc.get("ordered_events") or [])
            if isinstance(ev, dict)
        ]
    else:
        events_raw = [
            {
                "step": int(ev.get("step", idx)),
                "transition": str(ev.get("transition", "")),
                "state": dict(ev.get("state") or {}),
            }
            for idx, ev in enumerate(doc.get("trace") or [])
            if isinstance(ev, dict)
        ]

    if target_tick is not None and events_raw:
        start_step = max(0, target_tick - window)
        windowed = [ev for ev in events_raw if start_step <= ev["step"] <= target_tick]
        if not windowed:
            windowed = events_raw[-max(1, min(window, len(events_raw))) :]
    else:
        windowed = events_raw[-max(1, min(window, len(events_raw))) :] if events_raw else []

    deltas: list[dict[str, Any]] = []
    if windowed:
        first_state = windowed[0]["state"]
        last_state = windowed[-1]["state"]
        names = list(dict.fromkeys(watch_vars)) if watch_vars else sorted(set(first_state) | set(last_state))
        for name in names:
            v0 = float(first_state.get(name, 0.0))
            v1 = float(last_state.get(name, 0.0))
            scale = max(abs(v0), abs(v1))
            deltas.append(
                {
                    "name": name,
                    "start": _short(v0),
                    "value": _short(v1),
                    "change": _short(v1 - v0),
                    "relative": _short((v1 - v0) / scale if scale else 0.0),
                }
            )
        if not watch_vars:
            deltas.sort(key=lambda d: (-abs(float(d["relative"] or 0.0)), str(d["name"])))

    answer: dict[str, Any] = {
        "ok": True,
        "schema": witness_schema,
        "model_id": doc.get("model_id"),
        "invariant_id": doc.get("invariant_id"),
        "margin": _short(doc.get("margin")),
        "violation_step_or_time_ns": doc.get("violation_step_or_time_ns"),
        "trajectory_id": doc.get("trajectory_id"),
        "master_seed": doc.get("master_seed"),
        "event_count": len(events_raw),
        "window_events": len(windowed),
        "parameter_point": _short(doc.get("parameter_point") or doc.get("input_assignment") or {}),
        "values": deltas[:SHOWN],
        "witness_sha256": doc.get("witness_sha256"),
        "spill_uri": ws.artifact(dumps(doc).encode("utf-8"), "json"),
    }
    return ws.fit(answer, ("parameter_point", "values"))


def inspect_witness_trajectory(
    ws: Workspace,
    trace_or_witness_uri: str | dict[str, Any],
    target_tick: int | None = None,
    window: int = 20,
    watch_vars: list[str] | None = None,
) -> str:
    """ADR-0017 canonical alias (`TECHNE-130`): inspect a `chora.witness-v1`/`logos.witness-v1` artifact, `run://`, or trace."""
    if isinstance(trace_or_witness_uri, dict):
        return _inspect_witness_document(
            ws,
            trace_or_witness_uri,
            target_tick=target_tick,
            window=window,
            watch_vars=watch_vars,
        )

    uri = trace_or_witness_uri
    if not uri.startswith("run://") and not _is_table(ws, uri):
        base = split(uri)[0]
        path = ws.file(base)
        if path.suffix.lower() == ".json":
            doc = read_json(path)
            if isinstance(doc, dict) and doc.get("schema") in ("chora.witness-v1", "logos.witness-v1"):
                return _inspect_witness_document(
                    ws,
                    doc,
                    target_tick=target_tick,
                    window=window,
                    watch_vars=watch_vars,
                )

    resolved_tick = target_tick
    if resolved_tick is None:
        if uri.startswith("run://"):
            _, receipt = ws.run(split(uri)[0])
            finding = receipt.get("finding")
            resolved_tick = int(finding["tick"]) if isinstance(finding, dict) and "tick" in finding else 0
        elif _is_table(ws, uri):
            past = table.read(ws.file(uri))
            if "tick" in past.column_names and past.num_rows > 0:
                resolved_tick = int(past["tick"][-1].as_py())
            else:
                resolved_tick = 0
        else:
            resolved_tick = 0
    return rewind_inspect(ws, uri, resolved_tick, window=window, watch_vars=watch_vars)


def project_csr_viewport(
    ws: Workspace,
    csr_uri: str | dict[str, Any],
    algorithm: str = "force",
    filter_expr: str | None = None,
) -> str:
    """ADR-0017 canonical alias (`TECHNE-130` / `MODULO-230`): project a `chora.csr-v1` (or edge table) into a 64-byte `CHORAVP1` viewport."""
    if isinstance(csr_uri, str) and not csr_uri.startswith("artifact://") and csr_uri.endswith((".arrow", ".parquet")):
        return layout_graph(ws, csr_uri, algorithm=algorithm, filter_expr=filter_expr)
    if isinstance(csr_uri, str) and _is_table(ws, csr_uri):
        return layout_graph(ws, csr_uri, algorithm=algorithm, filter_expr=filter_expr)
    doc = dict(ws.document(csr_uri))
    ops = list(doc.get("operators") or [])
    if "choravp1" not in ops:
        ops.append("choravp1")
    doc["operators"] = ops
    return kernel_v1.analyze_csr_service(ws, doc)


OPERATIONS = {
    "validate_model": validate_model,
    "run_sweep": run_sweep,
    "analyze_csr": analyze_csr,
    "compile_dynamical_model": compile_dynamical_model,
    "sweep_envelope": sweep_envelope,
    "inspect_witness_trajectory": inspect_witness_trajectory,
    "project_csr_viewport": project_csr_viewport,
    "chora_logos_boundary_hunt": chora_logos_boundary_hunt,
    "chora_sweep_with_logos_envelope": chora_sweep_with_logos_envelope,
    "chora_calibrate_from_laplace": chora_calibrate_from_laplace,
    "chora_des_sweep_for_laplace": chora_des_sweep_for_laplace,
    "sweep_system": sweep_system,
    "chora_mev_route_closure": chora_mev_route_closure,
    "chora_mev_sweep": chora_mev_sweep,
    "chora_physics_sweep": chora_physics_sweep,
    "chora_life_sweep": chora_life_sweep,
    "rewind_inspect": rewind_inspect,
    "layout_graph": layout_graph,
    "personalized_pagerank": personalized_pagerank,
    "solve_field": solve_field,
    "render_frame": render_frame,
    "judge": gate.judge,
}


def signing_key() -> str | None:
    return os.environ.get("CHORA_SIGNING_KEY")
