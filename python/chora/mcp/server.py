"""MCP server with eight tools. Each call runs in its own process, inside one workspace folder. Other machines
get in only with mutual TLS and a token."""

import asyncio
import ipaddress
import ssl
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import anyio
from mcp.server import MCPServer
from mcp.types import CallToolResult, TextContent

from chora import gate, jobs, kernel_v1
from chora.bridges import laplace_seam, logos_seam
from chora.canonical import dumps
from chora.errors import ChoraError
from chora.keys import load_trusted
from chora.mcp.tracing import (
    HttpMcpTracingMiddleware,
    McpTracingMiddleware,
    SpanExporter,
    SpanRecord,
    build_default_exporter,
    compute_artifact_sha256,
    extract_trace_context,
    resolve_custody_class,
    sanitize_attributes,
    start_child_context,
)
from chora.service import signing_key
from chora.sweep import memory_limit
from chora.workspace import LIMIT, Workspace

HOST, PORT = "127.0.0.1", 8200

INSTRUCTIONS = """Simulates dynamical systems, graphs and fields so that every result repeats bit for bit.
Models: chora_validate_model, then chora_run_sweep. If a sweep is not approved, its answer names the first
failing run as "inspect"; give that to chora_rewind_inspect or chora_render_frame.
A URI is a path in the workspace, artifact://<name> (the file .praxis/artifacts/<name>) or run://<digest>.
After a model or run, #seed=12&name=value picks one run. Only approved=true is a pass."""


def failure(code: str, detail: str) -> str:
    """Every error says approved=false, so that it can never be mistaken for a pass."""
    text = dumps({"ok": False, "approved": False, "error": code, "detail": detail[:600]})
    return text if len(text.encode()) < LIMIT else dumps({"ok": False, "approved": False, "error": code[:100], "detail": "the message was too long"})


def _tool_error(code: str, detail: str) -> CallToolResult:
    """Wrap semantic tool errors as MCP ``isError: true`` results."""
    return CallToolResult(content=[TextContent(type="text", text=failure(code, detail))], is_error=True)


def make_server(
    root: Path,
    timeout: float = jobs.TIMEOUT_S,
    trusted: Path | None = None,
    *,
    exporter: SpanExporter | None = None,
    custody_class: str | None = None,
) -> MCPServer:
    ws = Workspace(root)
    server = MCPServer("chora", instructions=INSTRUCTIONS)
    tracing = McpTracingMiddleware(exporter=exporter, default_custody=custody_class)
    server.middleware[:] = [tracing, *(m for m in server.middleware if type(m).__name__ != "OpenTelemetryMiddleware")]
    slots = anyio.Semaphore(max(1, memory_limit() >> 30))  # jobs at once, each with a GiB to plan for

    async def call(operation: str, **arguments: Any) -> str | CallToolResult:
        given = {k: v for k, v in arguments.items() if v is not None}
        try:
            async with slots:
                text = await jobs.run(ws.root, operation, given, timeout)
        except ChoraError as exc:
            return _tool_error(exc.code, exc.detail)
        except Exception as exc:  # noqa: BLE001
            return _tool_error("internal", f"unexpected {type(exc).__name__}")
        return text if len(text.encode()) < LIMIT else _tool_error("internal", "the answer was too long")

    @server.tool(structured_output=False)
    async def chora_validate_model(model_uri: str | dict[str, Any], changes: dict[str, Any] | None = None) -> str | CallToolResult:
        """Check a model before running it: units, names, ledgers that conserve, and whether the step dt is small
        enough. model_uri is a chora.model-v2, a drawing (chora.sketch-v1), a worker pool (chora.workers-v1), a
        lending market (chora.market-v1), or a distributed system (chora.system-v1), as a URI or the object itself.
        changes is merged into it, such as {"parameters": {"leak": {"value": 0.2}}}; null removes a key. The file
        stays as it is."""
        return await call("validate_model", model_uri=model_uri, changes=changes)

    @server.tool(structured_output=False)
    async def chora_run_sweep(model_uri: str | dict[str, Any], sweep_spec: str | dict[str, Any] | None = None, changes: dict[str, Any] | None = None) -> str | CallToolResult:
        """Run a model for many seeds and parameter values. sweep_spec is the path of a chora.sweep-v2 file or
        the object itself; leave it out for a worker pool, a market, or a distributed system. Returns the survival
        rate, the worst margin, failing runs and why the first one failed. A failure also leaves a card for a person.
        changes is as in chora_validate_model."""
        return await call("run_sweep", model_uri=model_uri, sweep_spec=sweep_spec, changes=changes, key=signing_key())

    @server.tool(structured_output=False)
    async def chora_rewind_inspect(trace_uri: str, target_tick: int, window: int = 20, watch_vars: list[str] | None = None) -> str | CallToolResult:
        """The state at one tick: values, derivatives, and what changed most in the ticks of the window before
        it. trace_uri is a run, a model (with #seed=…) or a trace file."""
        return await call("rewind_inspect", trace_uri=trace_uri, target_tick=target_tick, window=window, watch_vars=watch_vars)

    @server.tool(structured_output=False)
    async def chora_layout_graph(arrow_edges_uri: str, algorithm: str = "force", filter_expr: str | None = None) -> str | CallToolResult:
        """Place the nodes of a graph and find clusters and cut points. The Parquet or Arrow file has the columns
        source and target, and optionally weight. algorithm is force or force3d; filter_expr is a condition on
        the columns, such as "time >= 100 and weight > 2"."""
        return await call("layout_graph", arrow_edges_uri=arrow_edges_uri, algorithm=algorithm, filter_expr=filter_expr)

    @server.tool(structured_output=False)
    async def chora_solve_field(geometry_uri: str, boundary_spec: str | dict[str, Any] | None = None, solver_kind: str | None = None) -> str | CallToolResult:
        """Heat (pcg_heat) or sound (fdtd_wave), with peaks against limits. geometry_uri is a chora.field-v1 or
        chora.board-v1 file, or a STEP assembly. boundary_spec replaces air, sides, parts and the like; for a
        STEP file it is the rest of chora.board-v1."""
        return await call("solve_field", geometry_uri=geometry_uri, boundary_spec=boundary_spec, solver_kind=solver_kind)

    @server.tool(structured_output=False)
    async def chora_render_frame(trace_or_graph_uri: str, tick: int | None = None, camera_preset: str = "auto") -> str | CallToolResult:
        """Draw a PNG. camera_preset for runs and traces: timeline, timeline:a,b or phase:x,y. For models also
        bifurcation:parameter=low..high,value (tick: how many ticks to skip first). For grids of
        chora_solve_field: slice, slice-x, slice-y, slice-z, slice-z=3. For canvas files of chora_layout_graph:
        graph or cluster=3."""
        return await call("render_frame", trace_or_graph_uri=trace_or_graph_uri, tick=tick, camera_preset=camera_preset)

    @server.tool(structured_output=False)
    async def personalized_pagerank(
        arrow_edges_uri: str,
        seed_weights: dict[str, float] | list[float],
        alpha: float = 0.85,
        tol: float = 1e-7,
        max_iter: int = 200,
        top_k: int | None = None,
        include_viewport: bool = True,
        filter_expr: str | None = None,
    ) -> str | CallToolResult:
        """Run deterministic Personalized PageRank over a Parquet or Arrow edge table with seed_weights
        (a mapping from node ID to weight, or a dense weight list). Returns PPR scores, Louvain communities,
        articulation cuts, an Arrow table artifact, and an optional CHORAVP1 viewport buffer."""
        return await call(
            "personalized_pagerank",
            arrow_edges_uri=arrow_edges_uri,
            seed_weights=seed_weights,
            alpha=alpha,
            tol=tol,
            max_iter=max_iter,
            top_k=top_k,
            include_viewport=include_viewport,
            filter_expr=filter_expr,
        )

    @server.tool(structured_output=False)
    async def chora_sweep_system(
        system_uri: str | dict[str, Any],
        changes: dict[str, Any] | None = None,
        runs: int | None = None,
        execution_receipt: dict[str, Any] | None = None,
        template_out: str | None = None,
    ) -> str | CallToolResult:
        """Run a zero-source distributed system cascade sweep (chora.system-v1: bounded queues, retry backoff,
        lease timeouts, connection pools, rate limiters, heavy_solver lock contention). Rejects raw target source
        code fail-closed. If any required parameter is missing, stops with status="needs-parameters" and writes
        chora-system.template.json listing the missing keys. Cascade breaches return kind="model_result" with
        reproduced=false and a deterministic reproduction_spec artifact; reproduced becomes true only when verified
        against a real target execution_receipt."""
        return await call(
            "sweep_system",
            system_uri=system_uri,
            changes=changes,
            runs=runs,
            execution_receipt=execution_receipt,
            template_out=template_out,
            key=signing_key(),
        )

    @server.tool(structured_output=False)
    async def chora_mev_route_closure(
        graph_uri: str | dict[str, Any],
        target_token: str,
        optimal_trade_size_usd: float,
        numeraires: list[str] | None = None,
        min_depth_multiplier: float = 3.0,
        as_of_block: int | None = None,
        observed_as_of_block: int | None = None,
        max_hops: int = 5,
    ) -> str | CallToolResult:
        """Domain I v3.0 Gate G3 (MEV-106): query a bitemporal CSR liquidity graph across Balancer, Morpho Blue,
        Aave V3, UniV3, UniV4, Curve, Aerodrome, and Pendle to confirm a solvent flash-liquidity source and a cycle
        back to canonical numeraire (WETH, USDC, USDT, WBTC) whose bottleneck pool depth strictly exceeds
        min_depth_multiplier (default 3x) times optimal_trade_size_usd. Emits a 64-byte-aligned CHORAVP1 viewport
        artifact alongside route metrics and prunes stranded tokens."""
        return await call(
            "chora_mev_route_closure",
            graph_uri=graph_uri,
            target_token=target_token,
            optimal_trade_size_usd=optimal_trade_size_usd,
            numeraires=numeraires,
            min_depth_multiplier=min_depth_multiplier,
            as_of_block=as_of_block,
            observed_as_of_block=observed_as_of_block,
            max_hops=max_hops,
        )

    @server.tool(structured_output=False)
    async def chora_mev_sweep(
        mev_uri: str | dict[str, Any],
        changes: dict[str, Any] | None = None,
        seed: int = 0,
        trajectories: int | None = None,
        template_out: str | None = None,
    ) -> str | CallToolResult:
        """Domain I v3.0 (MEV-108): run a strict zero-source MEV economic sweep from logos.envelope-v1 bounds and
        explicit on-chain snapshot parameters into chora.witness-v1. Rejects Solidity source, bytecode, and file
        paths fail-closed. Missing market parameters stop cleanly with status='needs-market' and write
        chora-mev.template.json listing exact missing keys. Classifies trajectories across basefee volatility,
        builder tip competition (b in [0.10, 0.92]), and latency slip (0, 1, 2 blocks) as viable_alpha,
        marginal_gas_bound, or dominated_by_competition with a deterministic sha256 witness digest."""
        return await call(
            "chora_mev_sweep",
            mev_uri=mev_uri,
            changes=changes,
            seed=seed,
            trajectories=trajectories,
            template_out=template_out,
        )

    @server.tool(structured_output=False)
    async def chora_physics_sweep(
        physics_uri: str | dict[str, Any],
        changes: dict[str, Any] | None = None,
        seed: int | None = None,
        iterations: int | None = None,
        template_out: str | None = None,
    ) -> str | CallToolResult:
        """Domain IV ADR-0018 (MORPHE-110, 111, SAB-HW-05): run a strict zero-source multi-physics RC thermal and
        transient L-R-C PDN droop sweep across PVT corners from aristoteles.chora.physics_template-v1 into
        chora.witness-v1. Rejects raw RTL/Verilog/SystemVerilog/VHDL/SPICE source snippets and file paths
        fail-closed. If theta_ca_c_per_w or any required physical constant is missing or null, halts immediately
        with status='needs-parameters' and writes chora-physics.template.json listing exact missing keys. Emits
        worst_droop_mv, peak_junction_c, derated_sta_guardband_ns, corner_summary, pass_signoff, and deterministic
        witness_sha256."""
        return await call(
            "chora_physics_sweep",
            physics_uri=physics_uri,
            changes=changes,
            seed=seed,
            iterations=iterations,
            template_out=template_out,
        )

    @server.tool(structured_output=False)
    async def chora_life_sweep(
        life_uri: str | dict[str, Any],
        changes: dict[str, Any] | None = None,
        seed: int | None = None,
        iterations: int | None = None,
        template_out: str | None = None,
    ) -> str | CallToolResult:
        """Domain VI ADR-0019 (MODULO-203, 206): run a strict zero-PII stochastic milestone completion and
        personal_vault financial runway sweep from aristoteles.chora.life_template-v1 into chora.witness-v1.
        Rejects raw PII fields (journal_text, email, name, account_number, notes, ssn, etc.) and free-text prose
        fail-closed. Missing duration, interruption, burn, or reserve constants halt cleanly with
        status='needs-parameters' and write chora-life.template.json listing exact missing keys. Emits p50/p80/p95
        completion dates/hours, chora_p80_completion_prob, runway months, buffer_survival_prob, and deterministic
        witness_sha256."""
        return await call(
            "chora_life_sweep",
            life_uri=life_uri,
            changes=changes,
            seed=seed,
            iterations=iterations,
            template_out=template_out,
        )

    @server.tool(structured_output=False)
    async def chora_analyze_csr(csr_uri: str | dict[str, Any]) -> str | CallToolResult:
        """ADR-0017 (CHORA-236): analyze a chora.csr-v1 contiguous CSR sparse graph in C++17 (Personalized
        PageRank, eigenvector & betweenness centrality, WCC/SCC, shortest/widest-path exposure, threshold
        percolation, deterministic layout, and 64-byte CHORAVP1 frame projection) with two-lane admission."""
        return await call("analyze_csr", csr_uri=csr_uri)

    @server.tool(structured_output=False)
    async def chora_logos_boundary_hunt(
        model_uri: str | dict[str, Any],
        max_wall_ms: float = logos_seam.LOGOS_FAST_LANE_WALL_MS,
    ) -> str | CallToolResult:
        """ADR-0021 (LOGOS-230): pre-proof Fast Lane boundary_hunt falsification (<= 64 MiB, < 100 ms wall
        budget, zero heavy_solver.flock acquisition) on a bounded chora.model-v1 lowered from Logos. Returns
        a compact < 2 KiB payload with falsified, elapsed_ms, logos.witness-v1 counterexample (when falsified),
        and chora.receipt-v1 so Logos can return REFUTED without acquiring heavy_solver.flock."""
        return await call("chora_logos_boundary_hunt", model_uri=model_uri, max_wall_ms=max_wall_ms)

    @server.tool(structured_output=False)
    async def chora_sweep_with_logos_envelope(
        model_uri: str | dict[str, Any],
        envelope_uri: str | dict[str, Any],
        source_kind: str | None = None,
    ) -> str | CallToolResult:
        """ADR-0021 (LOGOS-230): validate a canonical logos.envelope-v1 polytope fail-closed (rejecting
        VACUOUS_SPEC_ERROR, REFUTED, non_vacuous_covers_hit == 0, or unproven parameter clamps), bind proven
        toggle/power/clamp bounds with source_receipt_id provenance (noesis_cited or morphe_lumped; zero
        caller_assumed), and execute deterministic Chora sweeps within the proven polytope."""
        return await call(
            "chora_sweep_with_logos_envelope",
            model_uri=model_uri,
            envelope_uri=envelope_uri,
            source_kind=source_kind,
        )

    @server.tool(structured_output=False)
    async def chora_calibrate_from_laplace(
        model_uri: str | dict[str, Any],
        histograms_uri: str | dict[str, Any],
        parameter_map: dict[str, str] | None = None,
    ) -> str | CallToolResult:
        """ADR-0022 (LAPLACE-308): bind laplace_calibrated empirical syscall/lock/DMA latency distributions
        (p50, p95, p99, bucket CDFs) with canonical sha256: source_digest attestations into a des_calendar
        chora.model-v1, leaving unmapped parameter slots strictly unbound (zero guessing)."""
        return await call(
            "chora_calibrate_from_laplace",
            model_uri=model_uri,
            histograms_uri=histograms_uri,
            parameter_map=parameter_map,
        )

    @server.tool(structured_output=False)
    async def chora_des_sweep_for_laplace(
        model_uri: str | dict[str, Any],
        event_map: dict[str, str] | None = None,
        virtual_clock_start_ns: int = laplace_seam.DEFAULT_VIRTUAL_CLOCK_START_NS,
        quantum_rbc: int = laplace_seam.DEFAULT_QUANTUM_RBC,
    ) -> str | CallToolResult:
        """ADR-0022 (LAPLACE-308): execute a deterministic des_calendar sweep over a calibrated chora.model-v1
        (enforcing CHORA-INV-03 provenance preflight and two-lane Oikos admission) and lower any minimal
        violating chora.witness-v1 into a laplace.schedule-v1 import_chora_timeline envelope."""
        return await call(
            "chora_des_sweep_for_laplace",
            model_uri=model_uri,
            event_map=event_map,
            virtual_clock_start_ns=virtual_clock_start_ns,
            quantum_rbc=quantum_rbc,
        )

    @server.tool(structured_output=False)
    async def compile_dynamical_model(
        model_uri: str | dict[str, Any],
        changes: dict[str, Any] | None = None,
        attempt_id: str | None = None,
    ) -> str | CallToolResult:
        """ADR-0017 canonical roadmap alias (TECHNE-130): validate and compile a chora.model-v1 (or legacy model)
        with < 1 ms fail-closed provenance checking, writing a diagnostic receipt under
        .praxis/quarantine/<attempt>/chora_quarantine_receipt.json on unbound or rejected parameters."""
        return await call(
            "compile_dynamical_model",
            model_uri=model_uri,
            changes=changes,
            attempt_id=attempt_id,
        )

    @server.tool(structured_output=False)
    async def sweep_envelope(
        model_uri: str | dict[str, Any],
        envelope_uri: str | dict[str, Any] | None = None,
        sweep_spec: str | dict[str, Any] | None = None,
        changes: dict[str, Any] | None = None,
        facet_fraction: float | None = None,
        source_kind: str | None = None,
        attempt_id: str | None = None,
    ) -> str | CallToolResult:
        """ADR-0017 canonical roadmap alias (TECHNE-130 / CHORA-105): run a deterministic envelope sweep over a
        chora.model-v1 (using facet-biased polytope boundary sampling when a logos.envelope-v1 is supplied) or a
        legacy model, returning a < 2 KiB receipt and witness spill pointers."""
        return await call(
            "sweep_envelope",
            model_uri=model_uri,
            envelope_uri=envelope_uri,
            sweep_spec=sweep_spec,
            changes=changes,
            facet_fraction=facet_fraction,
            source_kind=source_kind,
            attempt_id=attempt_id,
            key=signing_key(),
        )

    @server.tool(structured_output=False)
    async def inspect_witness_trajectory(
        trace_or_witness_uri: str | dict[str, Any],
        target_tick: int | None = None,
        window: int = 20,
        watch_vars: list[str] | None = None,
    ) -> str | CallToolResult:
        """ADR-0017 canonical roadmap alias (TECHNE-130): inspect a chora.witness-v1 or logos.witness-v1 collapse
        trajectory (or rewind a run:// / Arrow trace URI) and return a compact < 2 KiB state-delta summary."""
        return await call(
            "inspect_witness_trajectory",
            trace_or_witness_uri=trace_or_witness_uri,
            target_tick=target_tick,
            window=window,
            watch_vars=watch_vars,
        )

    @server.tool(structured_output=False)
    async def project_csr_viewport(
        csr_uri: str | dict[str, Any],
        algorithm: str = "force",
        filter_expr: str | None = None,
    ) -> str | CallToolResult:
        """ADR-0017 canonical roadmap alias (TECHNE-130 / MODULO-230): analyze a chora.csr-v1 graph (or Arrow/Parquet
        edge table) and stream a deterministic 64-byte-aligned CHORAVP1 viewport artifact with < 2 KiB response."""
        return await call(
            "project_csr_viewport",
            csr_uri=csr_uri,
            algorithm=algorithm,
            filter_expr=filter_expr,
        )

    @server.custom_route("/healthz", methods=["GET"])
    async def health(_: Any) -> Any:
        from starlette.responses import PlainTextResponse

        return PlainTextResponse("ok")

    async def _v2_route(request: Any, route_name: str, op: str) -> Any:
        import json
        import time

        from starlette.responses import JSONResponse

        start_ns = time.time_ns()
        raw_body = await request.body()
        try:
            body = json.loads(raw_body.decode("utf-8")) if raw_body else {}
        except ValueError:
            return JSONResponse({"ok": False, "error": "request.invalid", "detail": "invalid JSON"}, status_code=400)
        if not isinstance(body, dict):
            return JSONResponse({"ok": False, "error": "request.invalid", "detail": "expected JSON object"}, status_code=400)

        meta_map = body.get("_meta") if isinstance(body.get("_meta"), dict) else None
        payload = {k: v for k, v in body.items() if k != "_meta"}
        parent = extract_trace_context(body, meta=meta_map, headers=request.headers)
        child, parent_span_id = start_child_context(parent)
        custody = resolve_custody_class(meta=meta_map, headers=request.headers, default=custody_class)

        status_code = 200
        outcome = "ok"
        error_type: str | None = None
        result_obj: dict[str, Any]
        try:
            if op == "validate_model":
                res_text = await anyio.to_thread.run_sync(kernel_v1.validate_model_service, ws, payload)
            elif op == "run_sweep":
                res_text = await anyio.to_thread.run_sync(kernel_v1.run_sweep_service, ws, payload)
            elif op == "analyze_csr":
                res_text = await anyio.to_thread.run_sync(kernel_v1.analyze_csr_service, ws, payload)
            elif op == "chora_logos_boundary_hunt":
                model_arg = payload.get("model", payload.get("model_uri", payload))
                max_wall_ms = payload.get("max_wall_ms", logos_seam.LOGOS_FAST_LANE_WALL_MS)
                res_text = await anyio.to_thread.run_sync(
                    lambda: logos_seam.fast_boundary_hunt_service(ws, model_arg, max_wall_ms=max_wall_ms)
                )
            elif op == "chora_sweep_with_logos_envelope":
                model_arg = payload.get("model", payload.get("model_uri"))
                env_arg = payload.get("envelope", payload.get("envelope_uri"))
                if model_arg is None or env_arg is None:
                    raise ChoraError("request.invalid", "expected 'model' (or 'model_uri') and 'envelope' (or 'envelope_uri')")
                source_kind = payload.get("source_kind")
                res_text = await anyio.to_thread.run_sync(
                    lambda: logos_seam.envelope_sweep_service(ws, model_arg, env_arg, source_kind=source_kind)
                )
            elif op == "chora_calibrate_from_laplace":
                model_arg = payload.get("model", payload.get("model_uri", payload.get("model_template")))
                hist_arg = payload.get("histograms", payload.get("histograms_uri", payload.get("laplace_histograms")))
                if model_arg is None or hist_arg is None:
                    raise ChoraError(
                        "request.invalid",
                        "expected 'model' (or 'model_uri'/'model_template') and 'histograms' (or 'histograms_uri'/'laplace_histograms')",
                    )
                param_map = payload.get("parameter_map")
                res_text = await anyio.to_thread.run_sync(
                    lambda: laplace_seam.calibrate_from_laplace_service(ws, model_arg, hist_arg, parameter_map=param_map)
                )
            elif op == "chora_des_sweep_for_laplace":
                model_arg = payload.get("model", payload.get("model_uri", payload))
                event_map = payload.get("event_map")
                vc_start = payload.get("virtual_clock_start_ns", laplace_seam.DEFAULT_VIRTUAL_CLOCK_START_NS)
                quantum_rbc = payload.get("quantum_rbc", laplace_seam.DEFAULT_QUANTUM_RBC)
                threads = payload.get("threads")
                res_text = await anyio.to_thread.run_sync(
                    lambda: laplace_seam.des_sweep_for_laplace_service(
                        ws,
                        model_arg,
                        event_map=event_map,
                        virtual_clock_start_ns=vc_start,
                        quantum_rbc=quantum_rbc,
                        threads=threads,
                    )
                )
            else:
                raise ChoraError("request.invalid", f"unknown v2 operation: {op}")
            result_obj = json.loads(res_text)
        except ChoraError as exc:
            status_code = 422
            outcome = "tool_error"
            error_type = exc.code
            result_obj = {"ok": False, "approved": False, "error": exc.code, "detail": exc.detail[:600]}

        end_ns = time.time_ns()
        attrs: dict[str, Any] = {
            "mcp.method.name": route_name,
            "mcp.tool.outcome": outcome,
            "gen_ai.operation.name": "execute_tool",
            "gen_ai.tool.name": f"chora/{op}",
            "http.response.status_code": status_code,
            "aristoteles.custody.class": custody,
            "aristoteles.artifact.sha256": compute_artifact_sha256(result_obj),
            "aristoteles.techne.spill_bytes": len(dumps(result_obj).encode("utf-8")),
        }
        if error_type is not None:
            attrs["error.type"] = error_type
        if isinstance(result_obj.get("flock_wait_ms"), (int, float)) and not isinstance(result_obj.get("flock_wait_ms"), bool):
            attrs["aristoteles.oikos.flock_wait_ms"] = float(result_obj["flock_wait_ms"])
        if result_obj.get("lane") in ("fast", "heavy"):
            attrs["aristoteles.chora.lane"] = str(result_obj["lane"])

        tracing.exporter.export(
            SpanRecord(
                name=f"http/post chora/{op}",
                trace_id=child.trace_id,
                span_id=child.span_id,
                parent_span_id=parent_span_id,
                trace_flags=child.trace_flags,
                start_time_ns=start_ns,
                end_time_ns=end_ns,
                status="ERROR" if status_code >= 400 else "OK",
                status_message=outcome if status_code >= 400 else "",
                attributes=sanitize_attributes(attrs),
            )
        )
        headers = {"traceparent": child.traceparent}
        if child.tracestate:
            headers["tracestate"] = child.tracestate
        return JSONResponse(result_obj, status_code=status_code, headers=headers)

    @server.custom_route("/v2/model/validate", methods=["POST"])
    async def v2_model_validate(request: Any) -> Any:
        return await _v2_route(request, "/v2/model/validate", "validate_model")

    @server.custom_route("/v2/model/sweep", methods=["POST"])
    async def v2_model_sweep(request: Any) -> Any:
        return await _v2_route(request, "/v2/model/sweep", "run_sweep")

    @server.custom_route("/v2/csr/analyze", methods=["POST"])
    async def v2_csr_analyze(request: Any) -> Any:
        return await _v2_route(request, "/v2/csr/analyze", "analyze_csr")

    @server.custom_route("/v2/logos/boundary-hunt", methods=["POST"])
    async def v2_logos_boundary_hunt(request: Any) -> Any:
        return await _v2_route(request, "/v2/logos/boundary-hunt", "chora_logos_boundary_hunt")

    @server.custom_route("/v2/logos/envelope-sweep", methods=["POST"])
    async def v2_logos_envelope_sweep(request: Any) -> Any:
        return await _v2_route(request, "/v2/logos/envelope-sweep", "chora_sweep_with_logos_envelope")

    @server.custom_route("/v2/laplace/calibrate", methods=["POST"])
    async def v2_laplace_calibrate(request: Any) -> Any:
        return await _v2_route(request, "/v2/laplace/calibrate", "chora_calibrate_from_laplace")

    @server.custom_route("/v2/laplace/des-sweep", methods=["POST"])
    async def v2_laplace_des_sweep(request: Any) -> Any:
        return await _v2_route(request, "/v2/laplace/des-sweep", "chora_des_sweep_for_laplace")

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
                async with slots:
                    return JSONResponse(await gate.answer(ws, bytes(body), trusted, timeout))
            except ChoraError as exc:
                # Praxis may ask again after a 503. A request that asking again cannot repair gets a 422.
                again = exc.code.startswith(("limit.time", "job.", "internal", "key.", "file."))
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


def make_http_app(
    root: Path,
    *,
    host: str = HOST,
    timeout: float = jobs.TIMEOUT_S,
    trusted: Path | None = None,
    tokens: Path | None = None,
    exporter: SpanExporter | None = None,
    custody_class: str | None = None,
) -> Any:
    from chora.mcp.access import Guard

    resolved_exporter = exporter if exporter is not None else build_default_exporter()
    app: Any = make_server(root, timeout, trusted, exporter=resolved_exporter, custody_class=custody_class).streamable_http_app(host=host)
    if tokens:
        app = Guard(app, tokens)
    return HttpMcpTracingMiddleware(app, exporter=resolved_exporter, default_custody=custody_class)


def serve(
    root: Path,
    host: str = HOST,
    port: int = PORT,
    *,
    tokens: Path | None = None,
    tls: Tls | None = None,
    health_port: int | None = None,
    timeout: float = jobs.TIMEOUT_S,
    trusted: Path | None = None,
    exporter: SpanExporter | None = None,
    custody_class: str | None = None,
) -> None:
    import uvicorn
    from starlette.applications import Starlette
    from starlette.responses import PlainTextResponse
    from starlette.routing import Route

    if not _loopback(host) and not (tokens and tls):
        raise ChoraError("serve.open", "beyond localhost the server needs --tokens and the three --tls options")
    if trusted:
        load_trusted(trusted)
    app: Any = make_http_app(root, host=host, timeout=timeout, trusted=trusted, tokens=tokens, exporter=exporter, custody_class=custody_class)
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
