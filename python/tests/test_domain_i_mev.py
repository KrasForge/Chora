"""Tests for Domain I v3.0 MEV-106 (CHORAVP1 CSR Flash-Route Closure) & MEV-108 (Zero-Source MEV Sweep).

Covers:
1. MEV-106 bitemporal CSR liquidity graph over all 8 canonical venues and 4 canonical numeraires.
2. 64-byte-aligned CHORAVP1 viewport binary header, section offsets, total size, and C++ check_viewport.
3. Strict > 3x bottleneck depth rule (including exact 3.0x rejection) and solvent flash-source check.
4. Stranded / isolated / one-way reward token pruning (NO_SOLVENT_NUMERAIRE_ROUTE, INSUFFICIENT_BOTTLENECK_DEPTH).
5. Bitemporal slicing across valid_from/valid_to and observed_at blocks.
6. MEV-108 chora-mev.template.json canonical template & strict needs-market enforcement (zero silent defaults).
7. Strict zero-source isolation (fail-closed ZeroSourceViolation on Solidity, bytecode, and file paths).
8. Seeded multi-trajectory sweep classification: viable_alpha vs marginal_gas_bound vs dominated_by_competition,
   latency slip (0, 1, 2 blocks), builder tip bounds [0.10, 0.92], and deterministic sha256 witness digest.
9. Python API (chora.sweep), service.py, and live Streamable HTTP chora-mcp exposure with ADR-0014 tracing intact.
"""

from __future__ import annotations

import copy
import json
import socket
import threading
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any, Self, cast

import anyio
import numpy as np
import pytest
import uvicorn
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client
from mcp.types import TextContent
from mcp_types import RequestParamsMeta

from chora import _engine, schema, service, sweep  # type: ignore[attr-defined]
from chora.bridges import mev_routing
from chora.canonical import digest, dumps, loads
from chora.errors import ChoraError, ZeroSourceViolation
from chora.mcp.server import make_http_app
from chora.mcp.tracing import FORBIDDEN_CONTENT_ATTRIBUTES, InMemorySpanExporter
from chora.workspace import ARTIFACTS, LIMIT, Workspace

EXAMPLES = Path(__file__).parents[2] / "examples"
MEV_TEMPLATE_FILE = EXAMPLES / "mev/chora-mev.template.json"

PARENT_TRACE_ID = "7a1f3c9d0e4b28a19c6e5f3a2b1d8c7e"
PARENT_SPAN_ID = "12ab34cd56ef7890"
PARENT_TRACEPARENT = f"00-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01"


def _meta(data: dict[str, Any]) -> RequestParamsMeta:
    return cast(RequestParamsMeta, data)


def _text_of(content: Sequence[Any]) -> str:
    return "".join(block.text for block in content if isinstance(block, TextContent))


def _free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class _LiveHttpServer:
    def __init__(self, app: Any) -> None:
        self.port = _free_port()
        self.url = f"http://127.0.0.1:{self.port}/mcp"
        self._config = uvicorn.Config(app, host="127.0.0.1", port=self.port, log_level="error", lifespan="on")
        self._server = uvicorn.Server(self._config)
        self._thread = threading.Thread(target=self._server.run, daemon=True)

    def __enter__(self) -> Self:
        self._thread.start()
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if self._server.started:
                return self
            time.sleep(0.02)
        raise AssertionError("in-process MCP server did not start")

    def __exit__(self, *_: object) -> None:
        self._server.should_exit = True
        self._thread.join(timeout=10.0)


def _assert_valid_choravp1(vp: bytes) -> dict[str, Any]:
    assert vp[:8] == b"CHORAVP1"
    header_len = int.from_bytes(vp[8:12], "little")
    assert vp[12:16] == b"\x00\x00\x00\x00"
    assert len(vp) % 64 == 0
    header_end = 16 + header_len
    padded_header_end = (header_end + 63) & ~63
    assert vp[header_end:padded_header_end] == b"\x00" * (padded_header_end - header_end)

    header = loads(vp[16:header_end])
    schema.check("chora.viewport-v1", header)
    for section in header["sections"]:
        assert section["offset"] % 64 == 0

    checked = _engine.check_viewport(vp)
    assert [name for name, _ in checked] == [s["name"] for s in header["sections"]]
    arrays = _engine.read_viewport(vp)
    assert np.isfinite(arrays["node.position"]).all()
    assert np.isfinite(arrays["node.size"]).all()
    return header


def _sample_liquidity_graph_spec() -> dict[str, Any]:
    return {
        "tokens": ["WETH", "USDC", "USDT", "WBTC", "COLLAT", "PT_LRT", "STRANDED_REWARD", "ISOLATED_A", "ISOLATED_B", "TRAP_TOKEN"],
        "flash_sources": [
            {"venue": "Morpho Blue", "token": "WETH", "available_liquidity_usd": 5_000_000.0, "fee_bps": 0.0, "valid_from_block": 100, "observed_at_block": 100},
            {"venue": "Balancer", "token": "USDC", "available_liquidity_usd": 4_000_000.0, "fee_bps": 0.0, "valid_from_block": 100, "observed_at_block": 100},
            {"venue": "Aave V3", "token": "USDT", "available_liquidity_usd": 3_000_000.0, "fee_bps": 5.0, "valid_from_block": 100, "observed_at_block": 100},
            {"venue": "UniV3", "token": "WBTC", "available_liquidity_usd": 2_000_000.0, "fee_bps": 5.0, "valid_from_block": 100, "observed_at_block": 100},
            {"venue": "UniV4", "token": "WETH", "available_liquidity_usd": 1_500_000.0, "fee_bps": 0.0, "valid_from_block": 100, "observed_at_block": 100},
        ],
        "pools": [
            # Multi-venue routable path WETH <-> USDC (Aerodrome) <-> COLLAT (UniV3)
            {"source": "WETH", "target": "USDC", "venue": "Aerodrome", "depth_usd": 1_800_000.0, "fee_bps": 4.0, "valid_from_block": 100, "valid_to_block": 200, "observed_at_block": 100},
            {"source": "USDC", "target": "COLLAT", "venue": "UniV3", "depth_usd": 412_000.0, "fee_bps": 5.0, "valid_from_block": 100, "valid_to_block": 200, "observed_at_block": 100},
            # Cross-venue Pendle / Curve / UniV4 path for PT_LRT
            {"source": "WETH", "target": "PT_LRT", "venue": "Pendle", "depth_usd": 650_000.0, "fee_bps": 10.0, "valid_from_block": 100, "observed_at_block": 120},
            {"source": "PT_LRT", "target": "USDT", "venue": "Curve", "depth_usd": 520_000.0, "fee_bps": 4.0, "valid_from_block": 100, "observed_at_block": 120},
            {"source": "USDT", "target": "WETH", "venue": "UniV4", "depth_usd": 2_500_000.0, "fee_bps": 3.0, "valid_from_block": 100, "observed_at_block": 100},
            # Isolated reward token pair with zero connection to any canonical numeraire
            {"source": "ISOLATED_A", "target": "ISOLATED_B", "venue": "Curve", "depth_usd": 900_000.0, "fee_bps": 10.0, "valid_from_block": 100, "observed_at_block": 100},
            # One-way trap token (can buy from WETH, cannot unwind back to numeraire)
            {"source": "WETH", "target": "TRAP_TOKEN", "venue": "UniV3", "depth_usd": 800_000.0, "fee_bps": 30.0, "directed": True, "valid_from_block": 100, "observed_at_block": 100},
        ],
    }


def _viable_mev_snapshot() -> dict[str, Any]:
    return {
        "schema": "chora.mev-v1",
        "name": "base_morpho_epoch_auction_lt03",
        "archetype": "LT-03",
        "chain_id": 8453,
        "snapshot_block": 28_419_200,
        "numeraire": "WETH",
        "numeraire_price_usd": 3200.0,
        "logos_envelope": {
            "schema": "logos.envelope-v1",
            "envelope_sha256": "a" * 64,
            "envelope_bounds_wad": ["5000000000000000000", "45000000000000000000"],
            "gross_edge_bps": 180.0,
        },
        "pool": {
            "reserve_in_usd": 2_500_000.0,
            "reserve_out_usd": 2_500_000.0,
            "swap_fee_bps": 5.0,
            "flash_fee_bps": 0.0,
        },
        "gas": {
            "gas_units": 384_210,
            "basefee_gwei_mean": 4.0,
            "basefee_gwei_volatility": 0.35,
            "eth_price_usd": 3200.0,
        },
        "dynamics": {
            "edge_decay_per_block": 0.04,
            "oracle_lag_blocks": 2,
            "oracle_deviation_bps": 50.0,
            "price_volatility_per_block": 0.0008,
        },
        "competition": {
            "tip_share_min": 0.12,
            "tip_share_max": 0.28,
            "rival_arrival_rate": 0.05,
        },
    }


# ---------------------------------------------------------------------------
# MEV-106: CHORAVP1 Bitemporal CSR Flash-Route Closure
# ---------------------------------------------------------------------------


def test_mev106_choravp1_alignment_and_solvent_3x_closure() -> None:
    graph = mev_routing.build_liquidity_graph(_sample_liquidity_graph_spec())
    closure = sweep.chora_mev_route_closure(
        graph,
        "COLLAT",
        optimal_trade_size_usd=100_000.0,
        as_of_block=150,
        observed_as_of_block=150,
    )

    assert closure.routable is True
    assert closure.prune_reason is None
    assert closure["routable"] is True
    assert closure.numeraire in mev_routing.CANONICAL_NUMERAIRES
    assert closure.flash_source is not None
    assert closure.flash_source["venue"] in mev_routing.DEFAULT_FLASH_VENUES
    assert closure.bottleneck_liquidity_usd == pytest.approx(412_000.0)
    assert closure.depth_ratio == pytest.approx(4.12)
    assert closure.bottleneck_liquidity_usd > 3.0 * 100_000.0
    assert closure.hops_to_numeraire is not None and closure.hops_to_numeraire >= 1
    assert closure.cycle_hops is not None and closure.cycle_hops >= 2
    assert closure.distinct_protocol_families >= 2

    header = _assert_valid_choravp1(closure.viewport_bytes)
    assert header["tick"] == 150
    assert header["kind"] == "graph"

    # Deterministic across repeated invocations
    again = sweep.chora_mev_route_closure(
        graph,
        "COLLAT",
        optimal_trade_size_usd=100_000.0,
        as_of_block=150,
        observed_as_of_block=150,
    )
    assert again.viewport_sha256 == closure.viewport_sha256
    assert again.to_dict() == closure.to_dict()


def test_mev106_strict_3x_bottleneck_depth_boundary() -> None:
    spec = _sample_liquidity_graph_spec()
    # Bottleneck pool depth for COLLAT is 412,000 USD.
    # Exact 3x boundary (optimal_trade_size_usd = 412_000 / 3) MUST fail strict inequality (> 3x).
    exact_boundary = sweep.chora_mev_route_closure(
        spec,
        "COLLAT",
        optimal_trade_size_usd=412_000.0 / 3.0,
        min_depth_multiplier=3.0,
        as_of_block=150,
    )
    assert exact_boundary.routable is False
    assert exact_boundary.prune_reason == "INSUFFICIENT_BOTTLENECK_DEPTH"
    assert exact_boundary.bottleneck_liquidity_usd == pytest.approx(412_000.0)
    assert exact_boundary.flash_source is not None
    _assert_valid_choravp1(exact_boundary.viewport_bytes)

    # Clearly below 3x (200k trade needs > 600k depth; pool only has 412k)
    under_depth = sweep.chora_mev_route_closure(
        spec,
        "COLLAT",
        optimal_trade_size_usd=200_000.0,
        as_of_block=150,
    )
    assert under_depth.routable is False
    assert under_depth.prune_reason == "INSUFFICIENT_BOTTLENECK_DEPTH"

    # Just strictly above 3x passes
    just_above = sweep.chora_mev_route_closure(
        spec,
        "COLLAT",
        optimal_trade_size_usd=137_000.0,
        as_of_block=150,
    )
    assert just_above.routable is True
    assert just_above.prune_reason is None


def test_mev106_prunes_stranded_isolated_oneway_and_insolvent_flash_tokens() -> None:
    spec = _sample_liquidity_graph_spec()

    # 1. Zero-edge isolated reward token
    stranded = sweep.chora_mev_route_closure(spec, "STRANDED_REWARD", optimal_trade_size_usd=50_000.0, as_of_block=150)
    assert stranded.routable is False
    assert stranded.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"
    assert stranded.bottleneck_liquidity_usd == 0.0
    _assert_valid_choravp1(stranded.viewport_bytes)

    # 2. Disconnected non-numeraire component (ISOLATED_A <-> ISOLATED_B)
    isolated = sweep.chora_mev_route_closure(spec, "ISOLATED_A", optimal_trade_size_usd=50_000.0, as_of_block=150)
    assert isolated.routable is False
    assert isolated.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"

    # 3. One-way trap (WETH -> TRAP_TOKEN with no exit cycle back to WETH)
    one_way = sweep.chora_mev_route_closure(spec, "TRAP_TOKEN", optimal_trade_size_usd=50_000.0, as_of_block=150)
    assert one_way.routable is False
    assert one_way.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"

    # 4. Completely unknown token (0 edges in graph) still emits valid CHORAVP1 buffer
    ghost = sweep.chora_mev_route_closure({"pools": [], "flash_sources": []}, "GHOST_REWARD", optimal_trade_size_usd=10_000.0)
    assert ghost.routable is False
    assert ghost.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"
    _assert_valid_choravp1(ghost.viewport_bytes)

    # 5. Pool cycle exists, but all flash sources are insolvent or underfunded
    no_flash = copy.deepcopy(spec)
    for fs in no_flash["flash_sources"]:
        fs["solvent"] = False
    insolvent = sweep.chora_mev_route_closure(no_flash, "COLLAT", optimal_trade_size_usd=50_000.0, as_of_block=150)
    assert insolvent.routable is False
    assert insolvent.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"


def test_mev106_bitemporal_slicing_and_venue_validation() -> None:
    spec = _sample_liquidity_graph_spec()

    # COLLAT pools are valid [100, 200]: active at 150, expired at 250.
    active = sweep.chora_mev_route_closure(spec, "COLLAT", optimal_trade_size_usd=100_000.0, as_of_block=150)
    expired = sweep.chora_mev_route_closure(spec, "COLLAT", optimal_trade_size_usd=100_000.0, as_of_block=250)
    assert active.routable is True
    assert expired.routable is False
    assert expired.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"

    # PT_LRT pools have observed_at_block=120: invisible at observed_as_of_block=110, visible at 120.
    pre_obs = sweep.chora_mev_route_closure(spec, "PT_LRT", optimal_trade_size_usd=100_000.0, as_of_block=150, observed_as_of_block=110)
    post_obs = sweep.chora_mev_route_closure(spec, "PT_LRT", optimal_trade_size_usd=100_000.0, as_of_block=150, observed_as_of_block=120)
    assert pre_obs.routable is False
    assert pre_obs.prune_reason == "NO_SOLVENT_NUMERAIRE_ROUTE"
    assert post_obs.routable is True
    assert post_obs.bottleneck_liquidity_usd == pytest.approx(650_000.0)

    # All 8 canonical venues normalize cleanly; unknown venue fails closed.
    for raw_venue, canonical in (
        ("Balancer", "balancer"),
        ("Morpho Blue", "morpho_blue"),
        ("Aave V3", "aave_v3"),
        ("UniV3", "univ3"),
        ("UniV4", "univ4"),
        ("Curve", "curve"),
        ("Aerodrome", "aerodrome"),
        ("Pendle", "pendle"),
    ):
        assert mev_routing.normalize_venue(raw_venue) == canonical
    with pytest.raises(ChoraError) as exc:
        mev_routing.normalize_venue("UnknownDexV9")
    assert exc.value.code == "mev.venue"


# ---------------------------------------------------------------------------
# MEV-108: Zero-Source chora-mev.template.json -> chora.witness-v1 Sweep
# ---------------------------------------------------------------------------


def test_mev108_canonical_template_matches_example(tmp_path: Path) -> None:
    tpl = sweep.mev_template()
    assert tpl["schema"] == "chora.mev-v1"
    assert tpl["template_status"] == "needs-market"
    assert "logos_envelope.envelope_bounds_wad" in tpl["missing_parameters"]
    assert "pool.reserve_in_usd" in tpl["missing_parameters"]
    assert "pool.flash_fee_bps" in tpl["missing_parameters"]
    assert "gas.basefee_gwei_mean" in tpl["missing_parameters"]
    assert "dynamics.edge_decay_per_block" in tpl["missing_parameters"]
    assert "competition.tip_share_min" in tpl["missing_parameters"]
    assert loads(MEV_TEMPLATE_FILE.read_text(encoding="utf-8")) == tpl

    written = sweep.write_mev_template(tmp_path)
    assert written.name == "chora-mev.template.json"
    assert loads(written.read_text(encoding="utf-8")) == tpl


@pytest.mark.parametrize(
    "missing_path",
    [
        ("logos_envelope", "envelope_bounds_wad"),
        ("pool", "reserve_in_usd"),
        ("pool", "swap_fee_bps"),
        ("pool", "flash_fee_bps"),
        ("gas", "basefee_gwei_mean"),
        ("gas", "basefee_gwei_volatility"),
        ("dynamics", "edge_decay_per_block"),
        ("dynamics", "oracle_lag_blocks"),
        ("competition", "tip_share_min"),
    ],
)
def test_mev108_needs_market_never_guesses_missing_parameters(tmp_path: Path, missing_path: tuple[str, str]) -> None:
    partial = copy.deepcopy(_viable_mev_snapshot())
    section, key = missing_path
    del partial[section][key]
    expected_key = f"{section}.{key}"

    out_dir = tmp_path / f"{section}_{key}"
    witness = sweep.chora_mev_sweep(partial, out=out_dir, seed=7, trajectories=600)
    schema.check("chora.witness-v1", witness)
    assert witness["status"] == "needs-market"
    assert witness["classification"] is None
    assert witness["approved"] is False
    assert witness["missing_parameters"] == [expected_key]
    assert len(witness["witness_sha256"]) == 64

    tpl_path = out_dir / "chora-mev.template.json"
    assert tpl_path.is_file()
    emitted = loads(tpl_path.read_text(encoding="utf-8"))
    assert emitted["template_status"] == "needs-market"
    assert emitted["missing_parameters"] == [expected_key]
    assert emitted[section][key] is None
    # Already-provided values are preserved untouched
    assert emitted["name"] == partial["name"]
    assert emitted["archetype"] == partial["archetype"]

    # Re-submitting emitted template unmodified MUST remain needs-market
    again = sweep.chora_mev_sweep(emitted, out=tmp_path / f"again_{section}_{key}", seed=7, trajectories=600)
    assert again["status"] == "needs-market"
    assert again["missing_parameters"] == [expected_key]


@pytest.mark.parametrize(
    "poisoned_payload",
    [
        {**_viable_mev_snapshot(), "source_code": "pragma solidity ^0.8.24; contract Vault { function skim() external {} }"},
        {**_viable_mev_snapshot(), "bytecode": "0x608060405234801561001057600080fd5b50"},
        {**_viable_mev_snapshot(), "deployed_bytecode": "0x" + "60" * 40},
        {**_viable_mev_snapshot(), "name": "0x6080604052348015600f57600080fd5b50"},
        {**_viable_mev_snapshot(), "name": "0x" + "ab" * 40},
        {**_viable_mev_snapshot(), "name": "contracts/LongTailVault.sol"},
        {**_viable_mev_snapshot(), "name": "/home/searcher/targets/pool.bin"},
        {**_viable_mev_snapshot(), "name": "./src/Hook.sol"},
        {**_viable_mev_snapshot(), "name": "file:///var/lib/oikos/target.abi"},
        {**_viable_mev_snapshot(), "file_path": "/var/lib/oikos/snapshot"},
        {"schema": "chora.mev-v1", "bytecode": "0x6080604052"},  # fails zero-source BEFORE needs-market
    ],
)
def test_mev108_zero_source_isolation_rejects_solidity_bytecode_and_paths(tmp_path: Path, poisoned_payload: dict[str, Any]) -> None:
    out_dir = tmp_path / "rejected"
    with pytest.raises(ZeroSourceViolation) as exc:
        sweep.chora_mev_sweep(poisoned_payload, out=out_dir, seed=0, trajectories=300)
    assert exc.value.code == "zero_source.violation"
    assert not (out_dir / "chora-mev.template.json").exists()
    assert not (out_dir / "witness.json").exists()


def test_mev108_classifications_and_deterministic_witness_digest(tmp_path: Path) -> None:
    # 1. viable_alpha
    viable_doc = _viable_mev_snapshot()
    w_viable = sweep.chora_mev_sweep(viable_doc, out=tmp_path / "viable", seed=42, trajectories=3000)
    schema.check("chora.witness-v1", w_viable)
    assert w_viable["status"] == "ok"
    assert w_viable["classification"] == "viable_alpha"
    assert w_viable["approved"] is True
    assert w_viable["summary"]["mean_net_ev_usd"] > 0.0
    assert w_viable["summary"]["p50_net_ev_usd"] > 0.0
    assert w_viable["summary"]["profitable_share"] >= 0.50
    assert 0.10 <= w_viable["summary"]["mean_tip_share"] <= 0.92
    assert set(w_viable["by_latency_slip"]) == {"0", "1", "2"}
    assert sum(w_viable["by_latency_slip"][k]["trajectories"] for k in ("0", "1", "2")) == 3000

    # Verify canonical witness_sha256 digest matches body exactly and repeats deterministically
    body_without_digest = {k: v for k, v in w_viable.items() if k != "witness_sha256"}
    assert w_viable["witness_sha256"] == digest(body_without_digest)
    w_viable_again = sweep.chora_mev_sweep(viable_doc, out=tmp_path / "viable2", seed=42, trajectories=3000)
    assert w_viable_again["witness_sha256"] == w_viable["witness_sha256"]
    assert w_viable_again == w_viable

    # 2. marginal_gas_bound (thin gross edge overwhelmed by L1 gas cost)
    gas_bound_doc = copy.deepcopy(viable_doc)
    gas_bound_doc["name"] = "l1_thin_crank_lt02"
    gas_bound_doc["archetype"] = "LT-02"
    gas_bound_doc["logos_envelope"]["envelope_bounds_wad"] = ["1000000000000000000", "3000000000000000000"]
    gas_bound_doc["logos_envelope"]["gross_edge_bps"] = 25.0
    gas_bound_doc["gas"]["gas_units"] = 950_000
    gas_bound_doc["gas"]["basefee_gwei_mean"] = 45.0
    gas_bound_doc["gas"]["basefee_gwei_volatility"] = 0.50
    gas_bound_doc["competition"]["tip_share_min"] = 0.10
    gas_bound_doc["competition"]["tip_share_max"] = 0.20
    w_gas = sweep.chora_mev_sweep(gas_bound_doc, out=tmp_path / "gas_bound", seed=42, trajectories=3000)
    schema.check("chora.witness-v1", w_gas)
    assert w_gas["status"] == "ok"
    assert w_gas["classification"] == "marginal_gas_bound"
    assert w_gas["approved"] is False
    assert w_gas["summary"]["mean_gas_cost_usd"] > 0.50 * max(w_gas["summary"]["mean_gross_ev_usd"], 1e-9)

    # 3. dominated_by_competition (strong pre-tip EV clearing gas, crushed by 85-92% builder tips + rival preemption)
    comp_doc = copy.deepcopy(viable_doc)
    comp_doc["name"] = "saturated_shorttail_arb_lt01"
    comp_doc["archetype"] = "LT-01"
    comp_doc["competition"]["tip_share_min"] = 0.85
    comp_doc["competition"]["tip_share_max"] = 0.92
    comp_doc["competition"]["rival_arrival_rate"] = 1.8
    w_comp = sweep.chora_mev_sweep(comp_doc, out=tmp_path / "comp_dom", seed=42, trajectories=3000)
    schema.check("chora.witness-v1", w_comp)
    assert w_comp["status"] == "ok"
    assert w_comp["classification"] == "dominated_by_competition"
    assert w_comp["approved"] is False
    assert w_comp["summary"]["mean_pre_tip_ev_usd"] > 0.0
    assert w_comp["summary"]["mean_tip_share"] >= 0.85
    assert w_comp["summary"]["rival_preemption_rate"] >= 0.65

    # Invalid tip share bounds outside [0.10, 0.92] are rejected
    bad_tip = copy.deepcopy(viable_doc)
    bad_tip["competition"]["tip_share_max"] = 0.98
    with pytest.raises(ChoraError):
        sweep.chora_mev_sweep(bad_tip, seed=0, trajectories=300)


# ---------------------------------------------------------------------------
# Service & MCP Integration with ADR-0014 Tracing Intact
# ---------------------------------------------------------------------------


def test_service_and_mcp_mev_tools_with_adr_0014_tracing(tmp_path: Path) -> None:
    ws_dir = tmp_path / "ws"
    ws_dir.mkdir()
    (ws_dir / "mev").mkdir()
    (ws_dir / "mev" / "liquidity.json").write_text(dumps(_sample_liquidity_graph_spec()), encoding="utf-8")
    (ws_dir / "mev" / "viable.json").write_text(dumps(_viable_mev_snapshot()), encoding="utf-8")
    missing_gas = copy.deepcopy(_viable_mev_snapshot())
    del missing_gas["gas"]["basefee_gwei_mean"]
    (ws_dir / "mev" / "missing_gas.json").write_text(dumps(missing_gas), encoding="utf-8")

    # Direct service.py checks
    ws = Workspace(ws_dir)
    svc_route = json.loads(
        service.chora_mev_route_closure(
            ws,
            "mev/liquidity.json",
            "COLLAT",
            100_000.0,
            as_of_block=150,
            observed_as_of_block=150,
        )
    )
    assert svc_route["ok"] is True and svc_route["routable"] is True and svc_route["approved"] is True
    vp_file = ws_dir / ARTIFACTS / svc_route["viewport"].removeprefix("artifact://")
    _assert_valid_choravp1(vp_file.read_bytes())

    svc_sweep = json.loads(service.chora_mev_sweep(ws, "mev/viable.json", seed=11, trajectories=600))
    assert svc_sweep["ok"] is True and svc_sweep["classification"] == "viable_alpha" and svc_sweep["approved"] is True

    # Live MCP server over Streamable HTTP with ADR-0014 tracing
    exporter = InMemorySpanExporter()
    app = make_http_app(ws_dir, exporter=exporter, custody_class="engagement_airgap")

    async def script(url: str) -> None:
        async with streamable_http_client(url) as streams, ClientSession(streams[0], streams[1]) as session:
            await session.initialize()
            tool_names = [t.name for t in (await session.list_tools()).tools]
            assert "chora_mev_route_closure" in tool_names
            assert "chora_mev_sweep" in tool_names

            # 1. Routable MEV-106 closure via MCP
            res_route = await session.call_tool(
                "chora_mev_route_closure",
                {
                    "graph_uri": "mev/liquidity.json",
                    "target_token": "COLLAT",
                    "optimal_trade_size_usd": 100_000.0,
                    "as_of_block": 150,
                },
                meta=_meta({"traceparent": PARENT_TRACEPARENT, "tracestate": "domain_i=g3"}),
            )
            assert not res_route.is_error
            text_route = _text_of(res_route.content)
            assert len(text_route.encode()) < LIMIT
            data_route = json.loads(text_route)
            assert data_route["ok"] is True
            assert data_route["routable"] is True
            assert data_route["approved"] is True
            assert data_route["prune_reason"] is None
            assert data_route["viewport"].startswith("artifact://")
            vp_bytes = (ws_dir / ARTIFACTS / data_route["viewport"].removeprefix("artifact://")).read_bytes()
            _assert_valid_choravp1(vp_bytes)
            assert res_route.meta is not None
            assert str(res_route.meta.get("traceparent", "")).startswith(f"00-{PARENT_TRACE_ID}-")

            # 2. Stranded token pruned via MCP
            res_stranded = await session.call_tool(
                "chora_mev_route_closure",
                {
                    "graph_uri": "mev/liquidity.json",
                    "target_token": "STRANDED_REWARD",
                    "optimal_trade_size_usd": 50_000.0,
                    "as_of_block": 150,
                },
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_stranded.is_error
            data_stranded = json.loads(_text_of(res_stranded.content))
            assert data_stranded["ok"] is True
            assert data_stranded["routable"] is False
            assert data_stranded["approved"] is False
            assert data_stranded["prune_reason"] == "NO_SOLVENT_NUMERAIRE_ROUTE"

            # 3. MEV-108 needs-market emits chora-mev.template.json into workspace
            res_missing = await session.call_tool(
                "chora_mev_sweep",
                {"mev_uri": "mev/missing_gas.json", "seed": 5, "trajectories": 600},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_missing.is_error
            text_missing = _text_of(res_missing.content)
            assert len(text_missing.encode()) < LIMIT
            data_missing = json.loads(text_missing)
            assert data_missing["status"] == "needs-market"
            assert data_missing["approved"] is False
            assert data_missing["missing_parameters"] == ["gas.basefee_gwei_mean"]
            assert data_missing["template"] == "chora-mev.template.json"
            tpl_disk = loads((ws_dir / "chora-mev.template.json").read_text(encoding="utf-8"))
            assert tpl_disk["template_status"] == "needs-market"
            assert tpl_disk["missing_parameters"] == ["gas.basefee_gwei_mean"]

            # 4. MEV-108 ZeroSourceViolation (bytecode + canary string) -> isError=True, zero span leak
            res_poison = await session.call_tool(
                "chora_mev_sweep",
                {
                    "mev_uri": {
                        **_viable_mev_snapshot(),
                        "bytecode": "0x608060405234801561001057600080fd5b50",
                        "source_code": "pragma solidity ^0.8.24; contract CANARY_MEV_SECRET_777 {}",
                    },
                    "seed": 0,
                    "trajectories": 300,
                },
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert res_poison.is_error
            data_poison = json.loads(_text_of(res_poison.content))
            assert data_poison["ok"] is False
            assert data_poison["approved"] is False
            assert data_poison["error"] == "zero_source.violation"

            # 5. MEV-108 viable_alpha witness via MCP
            res_viable = await session.call_tool(
                "chora_mev_sweep",
                {"mev_uri": "mev/viable.json", "seed": 42, "trajectories": 1200},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_viable.is_error
            text_viable = _text_of(res_viable.content)
            assert len(text_viable.encode()) < LIMIT
            data_viable = json.loads(text_viable)
            assert data_viable["status"] == "ok"
            assert data_viable["classification"] == "viable_alpha"
            assert data_viable["approved"] is True
            assert len(data_viable["witness_sha256"]) == 64
            witness_disk = loads((ws_dir / ARTIFACTS / data_viable["witness"].removeprefix("artifact://")).read_text(encoding="utf-8"))
            schema.check("chora.witness-v1", witness_disk)
            assert witness_disk["witness_sha256"] == data_viable["witness_sha256"]

            # 6. MEV-108 dominated_by_competition via MCP changes override
            res_comp = await session.call_tool(
                "chora_mev_sweep",
                {
                    "mev_uri": "mev/viable.json",
                    "changes": {"competition": {"tip_share_min": 0.85, "tip_share_max": 0.92, "rival_arrival_rate": 2.0}},
                    "seed": 42,
                    "trajectories": 1200,
                },
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_comp.is_error
            data_comp = json.loads(_text_of(res_comp.content))
            assert data_comp["status"] == "ok"
            assert data_comp["classification"] == "dominated_by_competition"
            assert data_comp["approved"] is False

    with _LiveHttpServer(app) as srv:
        anyio.run(script, srv.url)

    # Verify ADR-0014 zero-content tracing & custody invariants on both new tools
    route_spans = [s for s in exporter.spans if s.name == "tools/call chora/chora_mev_route_closure"]
    sweep_spans = [s for s in exporter.spans if s.name == "tools/call chora/chora_mev_sweep"]
    assert len(route_spans) == 2
    assert len(sweep_spans) == 4
    assert [s.attributes["mcp.tool.outcome"] for s in route_spans] == ["ok", "ok"]
    assert [s.attributes["mcp.tool.outcome"] for s in sweep_spans] == ["ok", "tool_error", "ok", "ok"]

    for span in (*route_spans, *sweep_spans):
        assert span.trace_id == PARENT_TRACE_ID
        assert span.parent_span_id == PARENT_SPAN_ID
        assert span.custody_class == "engagement_airgap"
        assert span.is_local_only is True
        assert not (set(span.attributes) & FORBIDDEN_CONTENT_ATTRIBUTES)
        serialized = json.dumps(span.to_dict())
        assert "CANARY_MEV_SECRET_777" not in serialized
        assert "0x6080604052" not in serialized
