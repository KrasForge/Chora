"""Domain I v3.0 MEV-106: Bitemporal CSR Flash-Route Closure & CHORAVP1 Viewport Builder.

Builds a bitemporal Compressed Sparse Row (CSR) liquidity graph over canonical DeFi venues
(Balancer, Morpho Blue, Aave V3, UniV3, UniV4, Curve, Aerodrome, Pendle) and canonical
numeraires (WETH, USDC, USDT, WBTC), emitting a valid 64-byte-aligned ``CHORAVP1`` viewport
buffer alongside deterministic flash-route closure metrics.

Gate G3 contract:
- Confirms at least one solvent flash-liquidity source AND a cycle back to canonical
  numeraire whose bottleneck pool depth strictly exceeds ``min_depth_multiplier`` (default 3x)
  times ``optimal_trade_size_usd``.
- Prunes isolated/stranded non-convertible reward tokens with ``routable = False`` and
  ``prune_reason = "NO_SOLVENT_NUMERAIRE_ROUTE"`` or ``"INSUFFICIENT_BOTTLENECK_DEPTH"``.
"""

from __future__ import annotations

import heapq
import math
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from typing import Any

import numpy as np
import pyarrow as pa

from chora import _engine  # type: ignore[attr-defined]
from chora.canonical import digest, sha256
from chora.errors import ChoraError, engine_errors

CANONICAL_NUMERAIRES: tuple[str, ...] = ("WETH", "USDC", "USDT", "WBTC")
_CANONICAL_NUMERAIRE_SET: frozenset[str] = frozenset(CANONICAL_NUMERAIRES)

CANONICAL_VENUES: tuple[str, ...] = (
    "balancer",
    "morpho_blue",
    "aave_v3",
    "univ3",
    "univ4",
    "curve",
    "aerodrome",
    "pendle",
)
_CANONICAL_VENUE_SET: frozenset[str] = frozenset(CANONICAL_VENUES)

DEFAULT_FLASH_VENUES: frozenset[str] = frozenset(
    {
        "balancer",
        "morpho_blue",
        "aave_v3",
        "univ3",
        "univ4",
    }
)

DEFAULT_FLASH_FEE_BPS: dict[str, float] = {
    "balancer": 0.0,
    "morpho_blue": 0.0,
    "aave_v3": 5.0,
    "univ3": 5.0,
    "univ4": 0.0,
}

_VENUE_ALIASES: dict[str, str] = {
    "balancer": "balancer",
    "balancer_v2": "balancer",
    "balancer_v3": "balancer",
    "morpho": "morpho_blue",
    "morpho_blue": "morpho_blue",
    "morpho_blue_singleton": "morpho_blue",
    "aave": "aave_v3",
    "aave_v3": "aave_v3",
    "aave_v3_pool": "aave_v3",
    "univ3": "univ3",
    "uniswap_v3": "univ3",
    "univ4": "univ4",
    "uniswap_v4": "univ4",
    "curve": "curve",
    "curve_stableswap": "curve",
    "curve_cryptoswap": "curve",
    "curve_metapool": "curve",
    "aerodrome": "aerodrome",
    "aerodrome_cl": "aerodrome",
    "aerodrome_cl_pool": "aerodrome",
    "pendle": "pendle",
    "pendle_market": "pendle",
}

PRUNE_NO_ROUTE = "NO_SOLVENT_NUMERAIRE_ROUTE"
PRUNE_INSUFFICIENT_DEPTH = "INSUFFICIENT_BOTTLENECK_DEPTH"


def normalize_venue(venue: str) -> str:
    """Normalize display or pool-qualified venue labels into one of the eight canonical venues."""
    if not isinstance(venue, str) or not venue.strip():
        raise ChoraError("mev.venue", "venue must be a non-empty string")
    slug = "_".join(venue.strip().lower().replace("-", "_").split())
    if slug in _VENUE_ALIASES:
        return _VENUE_ALIASES[slug]
    for prefix, canonical in (
        ("balancer_", "balancer"),
        ("morpho_", "morpho_blue"),
        ("aave_v3_", "aave_v3"),
        ("univ3_", "univ3"),
        ("uniswap_v3_", "univ3"),
        ("univ4_", "univ4"),
        ("uniswap_v4_", "univ4"),
        ("curve_", "curve"),
        ("aerodrome_", "aerodrome"),
        ("pendle_", "pendle"),
    ):
        if slug.startswith(prefix):
            return canonical
    raise ChoraError(
        "mev.venue",
        f"unsupported venue '{venue[:60]}'; expected one of {', '.join(CANONICAL_VENUES)}",
    )


def normalize_token(token: str) -> str:
    """Normalize canonical numeraire casing while preserving arbitrary token identifiers."""
    if not isinstance(token, str) or not token.strip():
        raise ChoraError("mev.token", "token must be a non-empty string")
    cleaned = token.strip()
    upper = cleaned.upper()
    return upper if upper in _CANONICAL_NUMERAIRE_SET else cleaned


def _finite_number(value: Any, label: str, *, positive: bool = False, non_negative: bool = False) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ChoraError("mev.routing", f"{label} must be a finite number")
    out = float(value)
    if not math.isfinite(out):
        raise ChoraError("mev.routing", f"{label} must be a finite number")
    if positive and out <= 0.0:
        raise ChoraError("mev.routing", f"{label} must be strictly positive")
    if non_negative and out < 0.0:
        raise ChoraError("mev.routing", f"{label} must be non-negative")
    return out


def _block_number(value: Any, label: str, *, allow_none: bool = False) -> int | None:
    if value is None and allow_none:
        return None
    if isinstance(value, bool) or not isinstance(value, int) or value < 0:
        raise ChoraError("mev.routing", f"{label} must be a non-negative integer")
    return value


@dataclass(frozen=True)
class LiquidityEdge:
    """Single directed bitemporal liquidity edge between two tokens on a venue."""

    source: str
    target: str
    venue: str
    depth_usd: float
    fee_bps: float = 30.0
    pool_id: str = ""
    valid_from_block: int = 0
    valid_to_block: int | None = None
    observed_at_block: int = 0

    def __post_init__(self) -> None:
        src = normalize_token(self.source)
        dst = normalize_token(self.target)
        ven = normalize_venue(self.venue)
        depth = _finite_number(self.depth_usd, "edge.depth_usd", non_negative=True)
        fee = _finite_number(self.fee_bps, "edge.fee_bps", non_negative=True)
        vf = _block_number(self.valid_from_block, "edge.valid_from_block")
        vt = _block_number(self.valid_to_block, "edge.valid_to_block", allow_none=True)
        obs = _block_number(self.observed_at_block, "edge.observed_at_block")
        assert vf is not None and obs is not None
        if vt is not None and vt < vf:
            raise ChoraError("mev.routing", "edge.valid_to_block must be >= valid_from_block")
        pid = self.pool_id.strip() if isinstance(self.pool_id, str) and self.pool_id.strip() else f"{ven}:{src}->{dst}"
        object.__setattr__(self, "source", src)
        object.__setattr__(self, "target", dst)
        object.__setattr__(self, "venue", ven)
        object.__setattr__(self, "depth_usd", depth)
        object.__setattr__(self, "fee_bps", fee)
        object.__setattr__(self, "pool_id", pid)
        object.__setattr__(self, "valid_from_block", vf)
        object.__setattr__(self, "valid_to_block", vt)
        object.__setattr__(self, "observed_at_block", obs)

    def active_at(self, as_of_block: int | None, observed_as_of_block: int | None) -> bool:
        if self.depth_usd <= 0.0:
            return False
        if as_of_block is not None:
            if as_of_block < self.valid_from_block:
                return False
            if self.valid_to_block is not None and as_of_block > self.valid_to_block:
                return False
        return not (observed_as_of_block is not None and self.observed_at_block > observed_as_of_block)

    def to_hop_dict(self) -> dict[str, Any]:
        return {
            "source": self.source,
            "target": self.target,
            "venue": self.venue,
            "pool_id": self.pool_id,
            "depth_usd": self.depth_usd,
            "fee_bps": self.fee_bps,
        }


@dataclass(frozen=True)
class FlashSource:
    """Solvent flash-liquidity venue entry for a numeraire token."""

    venue: str
    token: str
    available_liquidity_usd: float
    fee_bps: float | None = None
    solvent: bool = True
    valid_from_block: int = 0
    valid_to_block: int | None = None
    observed_at_block: int = 0

    def __post_init__(self) -> None:
        ven = normalize_venue(self.venue)
        if ven not in DEFAULT_FLASH_VENUES:
            raise ChoraError(
                "mev.flash_venue",
                f"venue '{ven}' is not a flash-loan source; expected one of {', '.join(sorted(DEFAULT_FLASH_VENUES))}",
            )
        tok = normalize_token(self.token)
        liq = _finite_number(self.available_liquidity_usd, "flash_source.available_liquidity_usd", non_negative=True)
        fee = DEFAULT_FLASH_FEE_BPS[ven] if self.fee_bps is None else _finite_number(self.fee_bps, "flash_source.fee_bps", non_negative=True)
        vf = _block_number(self.valid_from_block, "flash_source.valid_from_block")
        vt = _block_number(self.valid_to_block, "flash_source.valid_to_block", allow_none=True)
        obs = _block_number(self.observed_at_block, "flash_source.observed_at_block")
        assert vf is not None and obs is not None
        if vt is not None and vt < vf:
            raise ChoraError("mev.routing", "flash_source.valid_to_block must be >= valid_from_block")
        object.__setattr__(self, "venue", ven)
        object.__setattr__(self, "token", tok)
        object.__setattr__(self, "available_liquidity_usd", liq)
        object.__setattr__(self, "fee_bps", fee)
        object.__setattr__(self, "solvent", bool(self.solvent))
        object.__setattr__(self, "valid_from_block", vf)
        object.__setattr__(self, "valid_to_block", vt)
        object.__setattr__(self, "observed_at_block", obs)

    def active_at(self, as_of_block: int | None, observed_as_of_block: int | None) -> bool:
        if not self.solvent or self.available_liquidity_usd <= 0.0:
            return False
        if as_of_block is not None:
            if as_of_block < self.valid_from_block:
                return False
            if self.valid_to_block is not None and as_of_block > self.valid_to_block:
                return False
        return not (observed_as_of_block is not None and self.observed_at_block > observed_as_of_block)

    def to_dict(self) -> dict[str, Any]:
        return {
            "venue": self.venue,
            "token": self.token,
            "available_liquidity_usd": self.available_liquidity_usd,
            "fee_bps": float(self.fee_bps if self.fee_bps is not None else 0.0),
        }


@dataclass(frozen=True)
class CsrLiquiditySlice:
    """Materialized read-only CSR snapshot at a bitemporal point."""

    nodes: tuple[str, ...]
    node_index: dict[str, int]
    indptr: np.ndarray
    indices: np.ndarray
    depths: np.ndarray
    fees_bps: np.ndarray
    edges: tuple[LiquidityEdge, ...]
    flash_sources: tuple[FlashSource, ...]
    as_of_block: int | None
    observed_as_of_block: int | None


def assert_zero_source_graph(payload: Any) -> None:
    """Enforce zero-source isolation on a liquidity graph spec while allowing edge endpoint key ``source``."""
    from chora.bridges.mev_sweep import assert_zero_source

    if not isinstance(payload, Mapping):
        assert_zero_source(payload)
        return
    for raw_key, value in payload.items():
        key = str(raw_key)
        if key in ("edges", "pools") and isinstance(value, (list, tuple)):
            for idx, entry in enumerate(value):
                if isinstance(entry, Mapping):
                    for ek, ev in entry.items():
                        if str(ek) == "source":
                            assert_zero_source(ev, _path=f"request.{key}[{idx}].source")
                        else:
                            assert_zero_source({ek: ev}, _path=f"request.{key}[{idx}]")
                else:
                    assert_zero_source(entry, _path=f"request.{key}[{idx}]")
        else:
            assert_zero_source({raw_key: value}, _path="request")


class LiquidityGraph:
    """Bitemporal CSR liquidity graph over DeFi venues and canonical numeraires."""

    def __init__(
        self,
        edges: Iterable[LiquidityEdge] = (),
        flash_sources: Iterable[FlashSource] = (),
        tokens: Iterable[str] = (),
    ) -> None:
        self.edges: tuple[LiquidityEdge, ...] = tuple(edges)
        self.flash_sources: tuple[FlashSource, ...] = tuple(flash_sources)
        extra_tokens = {normalize_token(t) for t in tokens}
        for edge in self.edges:
            extra_tokens.add(edge.source)
            extra_tokens.add(edge.target)
        for fs in self.flash_sources:
            extra_tokens.add(fs.token)
        self.tokens: tuple[str, ...] = tuple(sorted(extra_tokens))

    @classmethod
    def from_spec(cls, spec: Mapping[str, Any]) -> LiquidityGraph:
        """Build a ``LiquidityGraph`` from a zero-source dictionary specification."""
        assert_zero_source_graph(spec)
        if not isinstance(spec, Mapping):
            raise ChoraError("mev.routing", "graph spec must be a JSON object")

        raw_tokens = spec.get("tokens", ())
        if not isinstance(raw_tokens, (list, tuple)):
            raise ChoraError("mev.routing", "tokens must be a list of token symbols")
        tokens = [normalize_token(str(t)) for t in raw_tokens]

        edges: list[LiquidityEdge] = []
        raw_edges = list(spec.get("edges", ())) + list(spec.get("pools", ()))
        for entry in raw_edges:
            if not isinstance(entry, Mapping):
                raise ChoraError("mev.routing", "each edge/pool entry must be an object")
            src = entry.get("source", entry.get("token_in", entry.get("token_a")))
            dst = entry.get("target", entry.get("token_out", entry.get("token_b")))
            if src is None or dst is None:
                raise ChoraError("mev.routing", "each edge/pool requires source/target (or token_a/token_b)")
            venue = entry.get("venue")
            if venue is None:
                raise ChoraError("mev.routing", "each edge/pool requires a venue")
            depth = entry.get("depth_usd", entry.get("liquidity_usd"))
            if depth is None:
                raise ChoraError("mev.routing", "each edge/pool requires depth_usd")
            fee_bps = entry.get("fee_bps", 30.0)
            pool_id = str(entry.get("pool_id", ""))
            vf = entry.get("valid_from_block", 0)
            vt = entry.get("valid_to_block")
            obs = entry.get("observed_at_block", entry.get("tx_block", 0))
            directed = bool(entry.get("directed", False))

            fwd = LiquidityEdge(
                source=str(src),
                target=str(dst),
                venue=str(venue),
                depth_usd=depth,
                fee_bps=fee_bps,
                pool_id=pool_id,
                valid_from_block=vf,
                valid_to_block=vt,
                observed_at_block=obs,
            )
            edges.append(fwd)
            if not directed and fwd.source != fwd.target:
                rev_id = f"{fwd.pool_id}:rev" if pool_id else ""
                edges.append(
                    LiquidityEdge(
                        source=fwd.target,
                        target=fwd.source,
                        venue=fwd.venue,
                        depth_usd=fwd.depth_usd,
                        fee_bps=fwd.fee_bps,
                        pool_id=rev_id,
                        valid_from_block=fwd.valid_from_block,
                        valid_to_block=fwd.valid_to_block,
                        observed_at_block=fwd.observed_at_block,
                    )
                )

        flash_sources: list[FlashSource] = []
        for fs_entry in spec.get("flash_sources", ()):
            if not isinstance(fs_entry, Mapping):
                raise ChoraError("mev.routing", "each flash_source entry must be an object")
            if "venue" not in fs_entry or "token" not in fs_entry:
                raise ChoraError("mev.routing", "each flash_source requires venue and token")
            liq = fs_entry.get("available_liquidity_usd", fs_entry.get("liquidity_usd"))
            if liq is None:
                raise ChoraError("mev.routing", "each flash_source requires available_liquidity_usd")
            flash_sources.append(
                FlashSource(
                    venue=str(fs_entry["venue"]),
                    token=str(fs_entry["token"]),
                    available_liquidity_usd=liq,
                    fee_bps=fs_entry.get("fee_bps"),
                    solvent=bool(fs_entry.get("solvent", True)),
                    valid_from_block=fs_entry.get("valid_from_block", 0),
                    valid_to_block=fs_entry.get("valid_to_block"),
                    observed_at_block=fs_entry.get("observed_at_block", fs_entry.get("tx_block", 0)),
                )
            )

        return cls(edges=edges, flash_sources=flash_sources, tokens=tokens)

    def slice(
        self,
        *,
        as_of_block: int | None = None,
        observed_as_of_block: int | None = None,
        include_tokens: Iterable[str] = (),
    ) -> CsrLiquiditySlice:
        """Materialize a deterministic bitemporal CSR snapshot."""
        valid_block = _block_number(as_of_block, "as_of_block", allow_none=True)
        obs_block = _block_number(observed_as_of_block, "observed_as_of_block", allow_none=True)

        active_edges = [e for e in self.edges if e.active_at(valid_block, obs_block)]
        active_flash = tuple(
            sorted(
                (fs for fs in self.flash_sources if fs.active_at(valid_block, obs_block)),
                key=lambda fs: (fs.token, float(fs.fee_bps or 0.0), -fs.available_liquidity_usd, fs.venue),
            )
        )

        node_set = set(self.tokens) | {normalize_token(t) for t in include_tokens}
        for edge in active_edges:
            node_set.add(edge.source)
            node_set.add(edge.target)
        for fs in active_flash:
            node_set.add(fs.token)
        nodes = tuple(sorted(node_set))
        node_index = {tok: idx for idx, tok in enumerate(nodes)}

        sorted_edges = tuple(
            sorted(
                active_edges,
                key=lambda e: (node_index[e.source], node_index[e.target], -e.depth_usd, e.fee_bps, e.venue, e.pool_id),
            )
        )
        n = len(nodes)
        m = len(sorted_edges)
        counts = np.zeros(n, dtype=np.uint32)
        indices = np.empty(m, dtype=np.uint32)
        depths = np.empty(m, dtype=np.float64)
        fees = np.empty(m, dtype=np.float64)
        for i, edge in enumerate(sorted_edges):
            s_idx = node_index[edge.source]
            t_idx = node_index[edge.target]
            counts[s_idx] += 1
            indices[i] = t_idx
            depths[i] = edge.depth_usd
            fees[i] = edge.fee_bps

        indptr = np.zeros(n + 1, dtype=np.uint32)
        if n > 0:
            np.cumsum(counts, out=indptr[1:])

        return CsrLiquiditySlice(
            nodes=nodes,
            node_index=node_index,
            indptr=indptr,
            indices=indices,
            depths=depths,
            fees_bps=fees,
            edges=sorted_edges,
            flash_sources=active_flash,
            as_of_block=valid_block,
            observed_as_of_block=obs_block,
        )


def build_liquidity_graph(spec: Mapping[str, Any] | LiquidityGraph) -> LiquidityGraph:
    """Coerce a dictionary specification or ``LiquidityGraph`` into a ``LiquidityGraph``."""
    if isinstance(spec, LiquidityGraph):
        return spec
    return LiquidityGraph.from_spec(spec)


@dataclass(frozen=True)
class FlashRouteClosure:
    """Gate G3 flash-route closure verdict, route metrics, and 64-byte-aligned CHORAVP1 buffer."""

    routable: bool
    prune_reason: str | None
    target_token: str
    optimal_trade_size_usd: float
    min_depth_multiplier: float
    required_bottleneck_usd: float
    numeraire: str | None
    flash_source: dict[str, Any] | None
    bottleneck_liquidity_usd: float
    depth_ratio: float
    hops_to_numeraire: int | None
    cycle_hops: int | None
    entry_path: tuple[dict[str, Any], ...]
    exit_path: tuple[dict[str, Any], ...]
    distinct_protocol_families: int
    total_fee_bps: float
    bitemporal_slice: dict[str, int | None]
    csr_stats: dict[str, int]
    viewport_bytes: bytes
    viewport_sha256: str

    def to_dict(self) -> dict[str, Any]:
        """Return JSON-serializable closure metrics (excluding raw binary viewport bytes)."""
        return {
            "routable": self.routable,
            "prune_reason": self.prune_reason,
            "target_token": self.target_token,
            "optimal_trade_size_usd": self.optimal_trade_size_usd,
            "min_depth_multiplier": self.min_depth_multiplier,
            "required_bottleneck_usd": self.required_bottleneck_usd,
            "numeraire": self.numeraire,
            "flash_source": self.flash_source,
            "bottleneck_liquidity_usd": self.bottleneck_liquidity_usd,
            "depth_ratio": self.depth_ratio,
            "hops_to_numeraire": self.hops_to_numeraire,
            "cycle_hops": self.cycle_hops,
            "entry_path": list(self.entry_path),
            "exit_path": list(self.exit_path),
            "distinct_protocol_families": self.distinct_protocol_families,
            "total_fee_bps": self.total_fee_bps,
            "bitemporal_slice": dict(self.bitemporal_slice),
            "csr_stats": dict(self.csr_stats),
            "viewport_sha256": self.viewport_sha256,
            "viewport_bytes_len": len(self.viewport_bytes),
        }

    def __getitem__(self, key: str) -> Any:
        if key == "viewport_bytes":
            return self.viewport_bytes
        return self.to_dict()[key]


def _widest_simple_path(
    csr: CsrLiquiditySlice,
    start_idx: int,
    end_idx: int,
    max_hops: int,
) -> tuple[float, float, tuple[int, ...]] | None:
    """Find maximum-bottleneck simple path from ``start_idx`` to ``end_idx`` within ``max_hops``.

    Returns ``(bottleneck_depth_usd, total_fee_bps, edge_indices)`` or ``None``.
    """
    if start_idx == end_idx:
        return None
    # Max-heap via negated bottleneck depth; tie-break by fewer hops, lower total fee, deterministic edge sequence.
    heap: list[tuple[float, int, float, tuple[int, ...], int, frozenset[int]]] = [
        (-math.inf, 0, 0.0, (), start_idx, frozenset({start_idx}))
    ]
    # Dominance pruning per (node, hops): keep best (bottleneck, -fee) seen.
    best_seen: dict[tuple[int, int], tuple[float, float]] = {}

    while heap:
        neg_bn, hops, fee_sum, path_edges, node, visited = heapq.heappop(heap)
        bn = -neg_bn
        if node == end_idx and hops > 0:
            return bn, fee_sum, path_edges
        if hops >= max_hops:
            continue
        row_start = int(csr.indptr[node])
        row_end = int(csr.indptr[node + 1])
        for e_idx in range(row_start, row_end):
            nxt = int(csr.indices[e_idx])
            if nxt in visited:
                continue
            next_bn = min(bn, float(csr.depths[e_idx]))
            next_fee = fee_sum + float(csr.fees_bps[e_idx])
            next_hops = hops + 1
            state = (nxt, next_hops)
            prev = best_seen.get(state)
            if prev is not None and (prev[0] > next_bn or (prev[0] == next_bn and prev[1] <= next_fee)):
                continue
            best_seen[state] = (next_bn, next_fee)
            heapq.heappush(
                heap,
                (-next_bn, next_hops, next_fee, (*path_edges, e_idx), nxt, visited | {nxt}),
            )
    return None


def _widest_cycle_from(
    csr: CsrLiquiditySlice,
    start_idx: int,
    max_hops: int,
) -> tuple[float, float, tuple[int, ...]] | None:
    """Find maximum-bottleneck non-trivial cycle ``start_idx -> ... -> start_idx`` (at least 2 hops)."""
    best: tuple[float, float, tuple[int, ...]] | None = None
    row_start = int(csr.indptr[start_idx])
    row_end = int(csr.indptr[start_idx + 1])
    for e_idx in range(row_start, row_end):
        mid = int(csr.indices[e_idx])
        if mid == start_idx:
            continue
        back = _widest_simple_path(csr, mid, start_idx, max(1, max_hops - 1))
        if back is None:
            continue
        back_bn, back_fee, back_edges = back
        bn = min(float(csr.depths[e_idx]), back_bn)
        fee = float(csr.fees_bps[e_idx]) + back_fee
        edges = (e_idx, *back_edges)
        if best is None or (bn, -len(edges), -fee) > (best[0], -len(best[2]), -best[1]):
            best = (bn, fee, edges)
    return best


def build_viewport(
    csr: CsrLiquiditySlice,
    *,
    target_token: str,
    numeraires: Sequence[str] = CANONICAL_NUMERAIRES,
    highlighted_edges: frozenset[int] = frozenset(),
) -> bytes:
    """Emit a valid 64-byte-aligned ``CHORAVP1`` viewport buffer representing the CSR liquidity graph."""
    n = len(csr.nodes)
    m = len(csr.edges)
    if n == 0:
        raise ChoraError("mev.viewport", "cannot build CHORAVP1 viewport for an empty token graph")

    numeraire_set = {normalize_token(tok) for tok in numeraires}
    target_norm = normalize_token(target_token)

    # Deterministic 2D layout: use native C++17 force layout when graph has >= 2 nodes & >= 1 edge,
    # otherwise deterministic radial coordinates.
    position = np.zeros((n, 2), dtype=np.float32)
    if n >= 2 and m > 0:
        src_col = [e.source for e in csr.edges]
        dst_col = [e.target for e in csr.edges]
        w_col = [math.log1p(e.depth_usd) for e in csr.edges]
        tbl = pa.table({"source": src_col, "target": dst_col, "weight": w_col})
        with engine_errors():
            native_graph = _engine.Graph(tbl, weight="weight")
            laid = native_graph.layout(dimensions=2, seed=0, threads=1)
            native_ids = list(native_graph.node_ids())
            native_pos = laid["position"]
            placed: dict[str, tuple[float, float]] = {}
            for idx, nid in enumerate(native_ids):
                px, py = float(native_pos[idx, 0]), float(native_pos[idx, 1])
                if math.isfinite(px) and math.isfinite(py):
                    placed[str(nid)] = (px, py)
        for idx, tok in enumerate(csr.nodes):
            if tok in placed:
                position[idx, 0], position[idx, 1] = placed[tok]
            else:
                angle = 2.0 * math.pi * idx / max(1, n)
                position[idx, 0] = math.cos(angle) * 2.5
                position[idx, 1] = math.sin(angle) * 2.5
    else:
        for idx in range(n):
            angle = 2.0 * math.pi * idx / max(1, n)
            position[idx, 0] = math.cos(angle) if n > 1 else 0.0
            position[idx, 1] = math.sin(angle) if n > 1 else 0.0

    # Cluster assignment: 0 = canonical numeraire, 1 = target token, 2 = routed intermediary, 3 = isolated/other.
    routed_nodes: set[int] = set()
    edge_pairs = np.zeros((m, 2), dtype=np.uint32)
    edge_colors = np.zeros((m, 4), dtype=np.uint8)
    node_depth = np.zeros(n, dtype=np.float64)
    for e_idx, edge in enumerate(csr.edges):
        s_i = csr.node_index[edge.source]
        t_i = csr.node_index[edge.target]
        edge_pairs[e_idx, 0] = s_i
        edge_pairs[e_idx, 1] = t_i
        node_depth[s_i] += edge.depth_usd
        node_depth[t_i] += edge.depth_usd
        if e_idx in highlighted_edges:
            routed_nodes.add(s_i)
            routed_nodes.add(t_i)
            edge_colors[e_idx] = (0, 230, 118, 255)
        else:
            edge_colors[e_idx] = (120, 144, 156, 180)

    clusters = np.empty(n, dtype=np.uint32)
    sizes = np.empty(n, dtype=np.float32)
    for idx, tok in enumerate(csr.nodes):
        if tok == target_norm:
            clusters[idx] = 1
        elif tok in numeraire_set:
            clusters[idx] = 0
        elif idx in routed_nodes:
            clusters[idx] = 2
        else:
            clusters[idx] = 3
        sizes[idx] = float(max(0.5, min(6.0, 0.75 + 0.15 * math.log1p(node_depth[idx]))))

    tick = int(csr.as_of_block or 0)
    state_digest = digest(
        {
            "nodes": list(csr.nodes),
            "edges": [(e.source, e.target, e.venue, e.depth_usd, e.fee_bps) for e in csr.edges],
            "highlighted": sorted(highlighted_edges),
            "tick": tick,
        }
    )[:16]

    sections: list[tuple[str, np.ndarray]] = [
        ("node.position", np.ascontiguousarray(position, dtype=np.float32)),
        ("node.size", np.ascontiguousarray(sizes, dtype=np.float32)),
        ("node.cluster", np.ascontiguousarray(clusters, dtype=np.uint32)),
        ("edge.nodes", np.ascontiguousarray(edge_pairs, dtype=np.uint32)),
        ("edge.color", np.ascontiguousarray(edge_colors, dtype=np.uint8)),
    ]
    with engine_errors():
        return bytes(_engine.write_viewport("graph", tick, state_digest, sections))


def query_flash_route_closure(
    graph: LiquidityGraph | Mapping[str, Any],
    target_token: str,
    *,
    optimal_trade_size_usd: float,
    numeraires: Sequence[str] = CANONICAL_NUMERAIRES,
    min_depth_multiplier: float = 3.0,
    as_of_block: int | None = None,
    observed_as_of_block: int | None = None,
    max_hops: int = 5,
) -> FlashRouteClosure:
    """Gate G3 bitemporal CSR flash-route closure query.

    Confirms:
    1. At least one solvent flash-liquidity source (Balancer, Morpho Blue, Aave V3, UniV3, UniV4)
       providing a canonical numeraire with ``available_liquidity_usd >= optimal_trade_size_usd``.
    2. A closed liquidity cycle ``numeraire -> ... -> target_token -> ... -> numeraire`` whose
       bottleneck pool depth strictly exceeds ``min_depth_multiplier * optimal_trade_size_usd``.

    Prunes isolated or stranded non-convertible reward tokens with ``routable = False`` and
    ``prune_reason = "NO_SOLVENT_NUMERAIRE_ROUTE"`` or ``"INSUFFICIENT_BOTTLENECK_DEPTH"``.
    """
    lg = build_liquidity_graph(graph)
    target = normalize_token(target_token)
    trade_size = _finite_number(optimal_trade_size_usd, "optimal_trade_size_usd", positive=True)
    multiplier = _finite_number(min_depth_multiplier, "min_depth_multiplier", positive=True)
    if isinstance(max_hops, bool) or not isinstance(max_hops, int) or not (1 <= max_hops <= 12):
        raise ChoraError("mev.routing", "max_hops must be an integer between 1 and 12")
    num_list = tuple(dict.fromkeys(normalize_token(tok) for tok in numeraires))
    if not num_list:
        raise ChoraError("mev.routing", "numeraires must contain at least one canonical numeraire")

    required_depth = trade_size * multiplier
    csr = lg.slice(as_of_block=as_of_block, observed_as_of_block=observed_as_of_block, include_tokens=(target,))
    target_idx = csr.node_index[target]

    # Group solvent flash sources capable of funding optimal_trade_size_usd by canonical numeraire.
    best_flash_by_numeraire: dict[str, FlashSource] = {}
    for fs in csr.flash_sources:
        if fs.token not in num_list:
            continue
        if fs.available_liquidity_usd < trade_size:
            continue
        prev = best_flash_by_numeraire.get(fs.token)
        if prev is None or (
            float(fs.fee_bps or 0.0),
            -fs.available_liquidity_usd,
            fs.venue,
        ) < (
            float(prev.fee_bps or 0.0),
            -prev.available_liquidity_usd,
            prev.venue,
        ):
            best_flash_by_numeraire[fs.token] = fs

    best_candidate: tuple[
        tuple[float, int, float, float, str],
        str,
        FlashSource,
        tuple[int, ...],
        tuple[int, ...],
        float,
        float,
    ] | None = None

    for num in num_list:
        flash = best_flash_by_numeraire.get(num)
        if flash is None or num not in csr.node_index:
            continue
        num_idx = csr.node_index[num]
        if num_idx == target_idx:
            cyc = _widest_cycle_from(csr, num_idx, max_hops * 2)
            if cyc is None:
                continue
            bn_depth, swap_fee_bps, cyc_edges = cyc
            split_at = max(1, len(cyc_edges) // 2)
            entry_edges = cyc_edges[:split_at]
            exit_edges = cyc_edges[split_at:]
        else:
            entry = _widest_simple_path(csr, num_idx, target_idx, max_hops)
            if entry is None:
                continue
            exit_res = _widest_simple_path(csr, target_idx, num_idx, max_hops)
            if exit_res is None:
                continue
            entry_bn, entry_fee, entry_edges = entry
            exit_bn, exit_fee, exit_edges = exit_res
            bn_depth = min(entry_bn, exit_bn)
            swap_fee_bps = entry_fee + exit_fee

        total_fee = float(flash.fee_bps or 0.0) + swap_fee_bps
        total_hops = len(entry_edges) + len(exit_edges)
        rank = (bn_depth, -total_hops, -total_fee, flash.available_liquidity_usd, num)
        if best_candidate is None or rank > best_candidate[0]:
            best_candidate = (rank, num, flash, entry_edges, exit_edges, bn_depth, total_fee)

    active_venues = len({e.venue for e in csr.edges})
    csr_stats = {
        "nodes": len(csr.nodes),
        "edges": len(csr.edges),
        "active_venues": active_venues,
        "flash_sources": len(csr.flash_sources),
    }
    bitemporal = {"as_of_block": csr.as_of_block, "observed_as_of_block": csr.observed_as_of_block}

    if best_candidate is None:
        vp = build_viewport(csr, target_token=target, numeraires=num_list, highlighted_edges=frozenset())
        return FlashRouteClosure(
            routable=False,
            prune_reason=PRUNE_NO_ROUTE,
            target_token=target,
            optimal_trade_size_usd=trade_size,
            min_depth_multiplier=multiplier,
            required_bottleneck_usd=required_depth,
            numeraire=None,
            flash_source=None,
            bottleneck_liquidity_usd=0.0,
            depth_ratio=0.0,
            hops_to_numeraire=None,
            cycle_hops=None,
            entry_path=(),
            exit_path=(),
            distinct_protocol_families=0,
            total_fee_bps=0.0,
            bitemporal_slice=bitemporal,
            csr_stats=csr_stats,
            viewport_bytes=vp,
            viewport_sha256=sha256(vp),
        )

    _, chosen_num, chosen_flash, entry_idxs, exit_idxs, bn_depth, total_fee = best_candidate
    highlighted = frozenset(entry_idxs) | frozenset(exit_idxs)
    vp = build_viewport(csr, target_token=target, numeraires=num_list, highlighted_edges=highlighted)
    routable = bn_depth > required_depth
    prune_reason = None if routable else PRUNE_INSUFFICIENT_DEPTH
    families = {chosen_flash.venue} | {csr.edges[i].venue for i in highlighted}

    return FlashRouteClosure(
        routable=routable,
        prune_reason=prune_reason,
        target_token=target,
        optimal_trade_size_usd=trade_size,
        min_depth_multiplier=multiplier,
        required_bottleneck_usd=required_depth,
        numeraire=chosen_num,
        flash_source=chosen_flash.to_dict(),
        bottleneck_liquidity_usd=bn_depth,
        depth_ratio=bn_depth / trade_size,
        hops_to_numeraire=len(exit_idxs),
        cycle_hops=len(entry_idxs) + len(exit_idxs),
        entry_path=tuple(csr.edges[i].to_hop_dict() for i in entry_idxs),
        exit_path=tuple(csr.edges[i].to_hop_dict() for i in exit_idxs),
        distinct_protocol_families=len(families),
        total_fee_bps=total_fee,
        bitemporal_slice=bitemporal,
        csr_stats=csr_stats,
        viewport_bytes=vp,
        viewport_sha256=sha256(vp),
    )
