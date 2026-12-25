"""Domain IV ADR-0018 (MORPHE-110, MORPHE-111, SAB-HW-05): Zero-Source Multi-Physics Sweep.

Executes the Logos <-> Morphe <-> Chora multi-physics co-verification seam:
1. Strict Zero-Source Isolation: rejects raw RTL/Verilog/SystemVerilog/VHDL/SPICE source
   snippets, netlists, or file paths fail-closed with ``ZeroSourceViolation`` (checked before
   parameter completeness).
2. Strict ``needs-parameters`` Enforcement (``SAB-HW-05``): never fabricates missing heatsink
   ``theta_ca_c_per_w``, decoupling capacitance ``on_die_decap_pf``, inductance, sheet
   resistance, clock, or power-density constants; halts immediately with
   ``status = "needs-parameters"`` and emits ``chora-physics.template.json`` listing exact
   missing keys.
3. Seeded Transient L-R-C PDN Droop & Compact RC Thermal + PVT Corner Sweep: evaluates
   coupled thermal-leakage fixed points (detecting thermal runaway), transient RLC PDN
   voltage droop, and closed-loop STA timing guardband derating (``derated_sta_guardband_ns``),
   emitting a schema-validated ``chora.witness-v1`` artifact with deterministic
   ``witness_sha256``.
"""

from __future__ import annotations

import copy
import math
import re
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

from chora import schema
from chora.bridges import system_cascade
from chora.canonical import digest, dumps
from chora.errors import ChoraError, ZeroSourceViolation

PHYSICS_SCHEMA = "chora.physics-v1"
PHYSICS_TEMPLATE_SCHEMA = "aristoteles.chora.physics_template-v1"
WITNESS_SCHEMA = "chora.witness-v1"
PHYSICS_TEMPLATE_FILENAME = "chora-physics.template.json"

DEFAULT_ITERATIONS = 10_000
MIN_ITERATIONS = 60
MAX_ITERATIONS = 100_000

_TEMPLATE_META_KEYS = frozenset({"template_status", "missing_parameters"})

_FORBIDDEN_PHYSICS_KEYS = frozenset(
    {
        "rtl",
        "rtl_source",
        "verilog",
        "verilog_source",
        "systemverilog",
        "sv_source",
        "vhdl",
        "vhdl_source",
        "chisel",
        "netlist",
        "gate_netlist",
        "spice",
        "spice_netlist",
        "spice_deck",
        "ngspice",
        "xyce",
        "subckt",
        "spef",
        "spef_content",
        "lef",
        "def",
        "gds",
        "gdsii",
        "liberty",
        "lib_content",
        "sdc",
        "sdc_content",
        "xdc",
        "systemrdl",
        "rdl_source",
        "waveform",
        "vcd",
        "fst",
        "file_path",
        "filepath",
        "source_path",
        "rtl_path",
        "netlist_path",
        "spice_path",
        "pdk_path",
        "lib_path",
        "spef_path",
        "gds_path",
        "repo_path",
        "local_path",
        "path",
        "paths",
    }
)

_HDL_SPICE_EXT_RE = re.compile(
    r"(?:^|[/\\\s\"'(=])[\w./-]+\.(?:v|sv|svh|vh|vhd|vhdl|sp|spi|cir|ckt|scs|cdl|spef|lef|def|gds|oas|lib|sdc|xdc|rdl|vcd|fst|scala)\b",
    re.IGNORECASE,
)

_PHYSICS_FILE_PATH_RE = re.compile(
    r"(?:^|[\s\"'(=])(?:file://\S+|(?:\.\.?/|/)[A-Za-z0-9._-]+(?:/[A-Za-z0-9._-]+)+|[A-Za-z]:\\[A-Za-z0-9._\\-]+|"
    r"(?:rtl|hdl|verilog|spice|netlist|pdk|gds|layout|src|sim|bench)/[A-Za-z0-9._/-]+|"
    r"[A-Za-z0-9._/-]+\.(?:v|sv|svh|vh|vhd|vhdl|sp|spi|cir|ckt|scs|cdl|spef|lef|def|gds|oas|lib|sdc|xdc|rdl|vcd|fst|json|toml))\b",
    re.IGNORECASE,
)

_HDL_SPICE_SNIPPET_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("Verilog/SystemVerilog module", re.compile(r"\bmodule\s+[A-Za-z_]\w*\s*(?:#\s*\(|\(|;)|\bendmodule\b")),
    ("Verilog/SystemVerilog procedural block", re.compile(r"\balways_(?:ff|comb|latch)\b|\balways\s*@\s*\(|\b(?:posedge|negedge)\s+[A-Za-z_]\w*")),
    ("Verilog/SystemVerilog signal declaration", re.compile(r"\b(?:assign|wire|reg|logic|input|output|inout)\s+(?:\[[^\]]+\]\s*)?[A-Za-z_]\w*\s*(?:=|;|,)")),
    ("SVA assertion", re.compile(r"\b(?:assert|assume|cover)\s+property\b")),
    ("Verilog preprocessor directive", re.compile(r"`(?:timescale|define|include|ifdef|ifndef|endif)\b")),
    ("VHDL entity/architecture", re.compile(r"\bentity\s+[A-Za-z_]\w*\s+is\b|\barchitecture\s+[A-Za-z_]\w*\s+of\b", re.IGNORECASE)),
    ("SPICE control/subckt directive", re.compile(r"(?:^|[\s;])\.(?:subckt|ends|model|tran|ac|dc|include|lib|param|option|end)\b", re.IGNORECASE)),
    ("SPICE element deck", re.compile(r"(?m)^\s*[MXRCLVI][A-Za-z0-9_]+\s+\S+\s+\S+\s+\S+\s+(?:nmos|pmos|sky130|gf180|asap7|vdd|gnd)\b", re.IGNORECASE)),
)

_CORNER_TEMP_RE = re.compile(r"(?:^|_)(n)?(\d{1,3})c(?:_|$)", re.IGNORECASE)
_CORNER_VDD_RE = re.compile(r"(?:^|_)(\d+)v(\d+)(?:_|$)", re.IGNORECASE)


def assert_zero_source_uri(uri: str) -> None:
    """Validate a workspace URI string without blocking normal workspace ``.json`` paths."""
    system_cascade.assert_zero_source(uri, _path="request.uri")
    if _HDL_SPICE_EXT_RE.search(uri):
        raise ZeroSourceViolation(f"RTL/SPICE/EDA source file path forbidden at 'request.uri': {uri[:80]}")
    for label, pattern in _HDL_SPICE_SNIPPET_PATTERNS:
        if pattern.search(uri):
            raise ZeroSourceViolation(f"raw hardware source ({label}) detected at 'request.uri': zero-source isolation violated")


def assert_zero_source(payload: Any, *, _path: str = "request") -> None:
    """Reject raw RTL/Verilog/SystemVerilog/VHDL/SPICE snippets or file paths fail-closed."""
    system_cascade.assert_zero_source(payload, _path=_path)
    _scan_physics_forbidden(payload, _path=_path)


def _scan_physics_forbidden(payload: Any, *, _path: str) -> None:
    if isinstance(payload, Mapping):
        for raw_key, value in payload.items():
            key = str(raw_key)
            key_path = f"{_path}.{key}"
            if key.strip().lower() in _FORBIDDEN_PHYSICS_KEYS:
                raise ZeroSourceViolation(
                    f"forbidden zero-source field '{key_path}': Chora physics sweeps accept numeric electrical/thermal parameters only"
                )
            if _HDL_SPICE_EXT_RE.search(key):
                raise ZeroSourceViolation(
                    f"forbidden hardware source file key '{key_path}': Chora physics sweeps accept numeric electrical/thermal parameters only"
                )
            _scan_physics_forbidden(value, _path=key_path)
    elif isinstance(payload, (list, tuple)):
        for idx, item in enumerate(payload):
            _scan_physics_forbidden(item, _path=f"{_path}[{idx}]")
    elif isinstance(payload, (bytes, bytearray)):
        raise ZeroSourceViolation(f"raw binary/EDA payload forbidden at '{_path}'")
    elif isinstance(payload, str):
        if _HDL_SPICE_EXT_RE.search(payload) or _PHYSICS_FILE_PATH_RE.search(payload):
            raise ZeroSourceViolation(
                f"file path or EDA source reference detected at '{_path}': raw file paths and RTL/SPICE sources are forbidden"
            )
        for label, pattern in _HDL_SPICE_SNIPPET_PATTERNS:
            if pattern.search(payload):
                raise ZeroSourceViolation(
                    f"raw hardware source ({label}) detected at '{_path}': zero-source isolation violated"
                )


def _strip_template_meta(document: Mapping[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in document.items() if k not in _TEMPLATE_META_KEYS}


def missing_parameters(document: Mapping[str, Any]) -> list[str]:
    """Return every required ``chora.physics-v1`` key that is absent, null, or empty without guessing defaults."""
    rule_root = schema.document(PHYSICS_SCHEMA)
    missing: list[str] = []

    def walk(rule: Mapping[str, Any], value: Any, path: str) -> None:
        if not isinstance(value, Mapping):
            return
        props = rule.get("properties", {})
        for key in rule.get("required", []):
            key_path = f"{path}{key}"
            inner = props.get(key, {})
            if key not in value or value[key] is None:
                if inner.get("type") == "object" and inner.get("required"):
                    for sub_key in inner["required"]:
                        missing.append(f"{key_path}.{sub_key}")
                else:
                    missing.append(key_path)
            else:
                val = value[key]
                if isinstance(inner, Mapping) and inner.get("type") == "object":
                    if not isinstance(val, Mapping):
                        continue
                    walk(inner, val, f"{key_path}.")
                elif isinstance(inner, Mapping) and inner.get("type") == "array" and isinstance(val, list):
                    if len(val) == 0:
                        missing.append(key_path)
                    else:
                        for idx, elem in enumerate(val):
                            if elem is None:
                                missing.append(f"{key_path}[{idx}]")

    walk(rule_root, document, "")
    return missing


def build_template(
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
) -> dict[str, Any]:
    """Build ``chora-physics.template.json`` listing exact missing keys with ``template_status = 'needs-parameters'``."""
    if partial is not None:
        assert_zero_source(partial)
    rule_root = schema.document(PHYSICS_SCHEMA)
    clean_partial: Mapping[str, Any] = _strip_template_meta(partial) if isinstance(partial, Mapping) else {}
    if missing is not None:
        computed_missing = list(missing)
    else:
        seed_partial = dict(clean_partial)
        seed_partial.setdefault("schema", PHYSICS_TEMPLATE_SCHEMA)
        computed_missing = missing_parameters(seed_partial)

    def populate(rule: Mapping[str, Any], existing: Any) -> dict[str, Any]:
        props = rule.get("properties", {})
        out: dict[str, Any] = {}
        existing_map = existing if isinstance(existing, Mapping) else {}
        for key in rule.get("required", []):
            inner = props.get(key, {})
            if key == "schema":
                raw_schema = existing_map.get("schema")
                out[key] = raw_schema if raw_schema in (PHYSICS_TEMPLATE_SCHEMA, PHYSICS_SCHEMA) else PHYSICS_TEMPLATE_SCHEMA
            elif inner.get("type") == "object":
                out[key] = populate(inner, existing_map.get(key))
            elif key in existing_map and existing_map[key] is not None:
                out[key] = copy.deepcopy(existing_map[key])
            else:
                out[key] = None
        return out

    body = populate(rule_root, clean_partial)
    return {
        "schema": body.pop("schema"),
        "template_status": "needs-parameters",
        "missing_parameters": computed_missing,
        **body,
    }


def write_template(
    out_dir: Path,
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
    filename: str = PHYSICS_TEMPLATE_FILENAME,
) -> Path:
    """Write ``chora-physics.template.json`` into ``out_dir``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    template = build_template(partial=partial, missing=missing)
    path = out_dir / filename
    path.write_text(dumps(template), encoding="utf-8")
    return path


def check(physics: Mapping[str, Any]) -> dict[str, Any]:
    """Enforce zero-source isolation, strict parameter completeness, and schema/semantic invariants."""
    assert_zero_source(physics)
    cleaned = _strip_template_meta(physics)
    policy = cleaned.get("sweep_policy")
    if isinstance(policy, Mapping) and policy.get("require_explicit_params") is False:
        raise ChoraError("physics.explicit_params", "sweep_policy.require_explicit_params cannot be false (SAB-HW-05)")
    missing = missing_parameters(cleaned)
    if missing:
        raise ChoraError("physics.missing", "the physics spec does not specify: " + ", ".join(missing))
    schema.check(PHYSICS_SCHEMA, cleaned)
    thermal = cleaned["thermal_rc_model"]
    if float(thermal["max_junction_temp_c"]) <= float(thermal["ambient_temp_c"]):
        raise ChoraError("physics.invalid", "thermal_rc_model.max_junction_temp_c must exceed ambient_temp_c")
    pdn = cleaned["pdn_network"]
    if float(pdn["max_allowable_droop_mv"]) >= float(pdn["vdd_nominal_v"]) * 1000.0:
        raise ChoraError("physics.invalid", "pdn_network.max_allowable_droop_mv must be below vdd_nominal_v * 1000")
    return cleaned


@dataclass(frozen=True)
class _CornerProfile:
    name: str
    process: str
    vdd_v: float
    corner_temp_c: float | None
    dyn_scale: float
    leak_scale: float
    resistance_scale: float
    timing_scale: float
    didt_scale: float


def _parse_corner(corner_name: str, vdd_nominal_v: float) -> _CornerProfile:
    low = corner_name.strip().lower()
    head = low.split("_", 1)[0]
    if head.startswith("ss") or "slow" in low:
        proc = "ss"
        dyn_scale, leak_scale, res_scale, timing_scale, didt_scale = 0.92, 0.72, 1.08, 1.18, 0.92
    elif head.startswith("ff") or "fast" in low:
        proc = "ff"
        dyn_scale, leak_scale, res_scale, timing_scale, didt_scale = 1.10, 1.55, 0.94, 0.86, 1.16
    elif head in ("sf", "fs"):
        proc = head
        dyn_scale, leak_scale, res_scale, timing_scale, didt_scale = 1.03, 1.12, 1.02, 1.05, 1.05
    else:
        proc = "tt"
        dyn_scale, leak_scale, res_scale, timing_scale, didt_scale = 1.00, 1.00, 1.00, 1.00, 1.00

    vdd_v = vdd_nominal_v
    m_vdd = _CORNER_VDD_RE.search(low)
    if m_vdd:
        whole, frac = m_vdd.group(1), m_vdd.group(2)
        parsed_vdd = float(f"{whole}.{frac}")
        if 0.2 <= parsed_vdd <= 20.0:
            vdd_v = parsed_vdd

    corner_temp: float | None = None
    m_temp = _CORNER_TEMP_RE.search(low)
    if m_temp:
        neg, digits = m_temp.group(1), m_temp.group(2)
        corner_temp = -float(digits) if neg else float(digits)

    return _CornerProfile(
        name=corner_name,
        process=proc,
        vdd_v=vdd_v,
        corner_temp_c=corner_temp,
        dyn_scale=dyn_scale,
        leak_scale=leak_scale,
        resistance_scale=res_scale,
        timing_scale=timing_scale,
        didt_scale=didt_scale,
    )


def _round6(value: float) -> float:
    return float(f"{value:.6f}")


def _finalize_witness(body: dict[str, Any]) -> dict[str, Any]:
    witness = body | {"witness_sha256": digest(body)}
    schema.check(WITNESS_SCHEMA, witness)
    return witness


def _resolve_seed_and_iterations(
    cleaned: Mapping[str, Any],
    seed: int | None,
    iterations: int | None,
) -> tuple[int, int]:
    policy = cleaned.get("sweep_policy")
    policy_map = policy if isinstance(policy, Mapping) else {}
    raw_seed = seed if seed is not None else policy_map.get("seed", 0)
    raw_iter = iterations if iterations is not None else policy_map.get("iterations", DEFAULT_ITERATIONS)
    if isinstance(raw_seed, bool) or not isinstance(raw_seed, int) or raw_seed < 0:
        raise ChoraError("physics.seed", "seed must be a non-negative integer")
    if isinstance(raw_iter, bool) or not isinstance(raw_iter, int) or not (MIN_ITERATIONS <= raw_iter <= MAX_ITERATIONS):
        raise ChoraError("physics.iterations", f"iterations must be an integer between {MIN_ITERATIONS} and {MAX_ITERATIONS}")
    return raw_seed, raw_iter


def sweep_physics(
    physics: Mapping[str, Any],
    out: Path | None = None,
    *,
    seed: int | None = None,
    iterations: int | None = None,
    template_filename: str = PHYSICS_TEMPLATE_FILENAME,
) -> dict[str, Any]:
    """Execute a zero-source Domain IV multi-physics thermal + PDN droop sweep -> ``chora.witness-v1``.

    - Rejects raw RTL/Verilog/SystemVerilog/VHDL/SPICE snippets or file paths fail-closed
      (``ZeroSourceViolation``).
    - Enforces ``SAB-HW-05``: if ``theta_ca_c_per_w`` or ANY required physical constant is
      missing or ``null``, halts immediately with ``status = "needs-parameters"`` and emits
      ``chora-physics.template.json`` listing exact missing keys.
    - Runs seeded transient L-R-C PDN droop & coupled RC thermal network + PVT corner Monte Carlo
      sweeps, returning ``worst_droop_mv``, ``peak_junction_c``, ``derated_sta_guardband_ns``,
      ``corner_summary``, ``pass_signoff``, and deterministic ``witness_sha256``.
    """
    assert_zero_source(physics)
    if not isinstance(physics, Mapping):
        raise ChoraError("physics.invalid", "physics specification must be a JSON object")

    cleaned = _strip_template_meta(physics)
    policy = cleaned.get("sweep_policy")
    if isinstance(policy, Mapping) and policy.get("require_explicit_params") is False:
        raise ChoraError("physics.explicit_params", "sweep_policy.require_explicit_params cannot be false (SAB-HW-05)")

    resolved_seed, resolved_iterations = _resolve_seed_and_iterations(cleaned, seed, iterations)
    missing = missing_parameters(cleaned)
    if missing:
        template_path_str: str | None = None
        if out is not None:
            written = write_template(out, partial=cleaned, missing=missing, filename=template_filename)
            template_path_str = str(written)
        body: dict[str, Any] = {
            "schema": WITNESS_SCHEMA,
            "domain": "physics",
            "status": "needs-parameters",
            "approved": False,
            "pass_signoff": False,
            "why": "missing required physical parameters: " + ", ".join(missing),
            "design_id": cleaned.get("design_id") if isinstance(cleaned.get("design_id"), str) else None,
            "logos_envelope_ref": cleaned.get("logos_envelope_ref") if isinstance(cleaned.get("logos_envelope_ref"), str) else None,
            "seed": resolved_seed,
            "iterations": 0,
            "missing_parameters": missing,
            "template_path": template_path_str,
            "worst_droop_mv": None,
            "max_allowable_droop_mv": None,
            "droop_margin_mv": None,
            "peak_junction_c": None,
            "max_junction_temp_c": None,
            "thermal_margin_c": None,
            "derated_sta_guardband_ns": None,
            "thermal_runaway_detected": False,
            "droop_violation_detected": False,
            "corner_summary": {},
        }
        witness = _finalize_witness(body)
        if out is not None:
            out.mkdir(parents=True, exist_ok=True)
            (out / "witness.json").write_text(dumps(witness), encoding="utf-8")
        return witness

    cfg = check(cleaned)
    clk = cfg["clock_domain"]
    pdn = cfg["pdn_network"]
    therm = cfg["thermal_rc_model"]
    corners_raw: list[str] = list(cfg["pdk_corner_set"])

    freq_mhz = float(clk["target_freq_mhz"])
    toggle_alpha = float(clk["max_burst_toggle_alpha"])
    burst_cycles = int(clk["burst_duration_cycles"])
    t_clk_ns = 1000.0 / freq_mhz
    t_burst_s = burst_cycles / (freq_mhz * 1e6)

    vdd_nom = float(pdn["vdd_nominal_v"])
    l_pkg_h = float(pdn["package_inductance_nh"]) * 1e-9
    r_sheet_ohm = float(pdn["grid_sheet_resistance_mohm_sq"]) * 1e-3
    c_decap_f = float(pdn["on_die_decap_pf"]) * 1e-12
    max_droop_mv = float(pdn["max_allowable_droop_mv"])

    t_amb = float(therm["ambient_temp_c"])
    theta_jc = float(therm["theta_jc_c_per_w"])
    theta_ca = float(therm["theta_ca_c_per_w"])
    die_area = float(therm["die_area_mm2"])
    tile_densities = np.asarray([float(x) for x in therm["tile_power_density_map_mw_mm2"]], dtype=np.float64)
    max_tj = float(therm["max_junction_temp_c"])

    n_tiles = len(tile_densities)
    tile_area_mm2 = die_area / n_tiles
    tile_base_w = tile_densities * tile_area_mm2 * 1e-3
    mean_density = float(np.mean(tile_densities))
    hotspot_ratio = float(np.max(tile_densities) / mean_density) if mean_density > 0.0 else 1.0

    rng = np.random.Generator(np.random.PCG64(resolved_seed))
    base_per_corner, rem = divmod(resolved_iterations, len(corners_raw))
    counts = [base_per_corner + (1 if i < rem else 0) for i in range(len(corners_raw))]

    corner_summary: dict[str, dict[str, Any]] = {}
    overall_worst_droop = 0.0
    overall_peak_tj = -math.inf
    overall_guardband_ns = 0.0
    any_runaway = False
    any_droop_violation = False

    burst_heating_factor = 1.0 + 0.50 * toggle_alpha * min(1.0, burst_cycles / 64.0)
    spreading_gamma = 0.65
    v_th_nom = 0.25 * vdd_nom

    for idx, corner_name in enumerate(corners_raw):
        n_k = counts[idx]
        prof = _parse_corner(corner_name, vdd_nom)
        v_ratio = prof.vdd_v / vdd_nom

        # Seeded PVT / parasitic Monte Carlo perturbations (bounded lognormal/normal).
        xi_power = np.clip(rng.normal(1.0, 0.05, size=n_k), 0.80, 1.25)
        xi_leak = np.clip(rng.lognormal(0.0, 0.12, size=n_k), 0.65, 1.85)
        xi_theta = np.clip(rng.normal(1.0, 0.04, size=n_k), 0.85, 1.20)
        xi_r = np.clip(rng.normal(1.0, 0.06, size=n_k), 0.80, 1.25)
        xi_l = np.clip(rng.normal(1.0, 0.05, size=n_k), 0.82, 1.22)
        xi_c = np.clip(rng.normal(1.0, 0.05, size=n_k), 0.80, 1.20)
        xi_burst = np.clip(rng.normal(1.0, 0.08, size=n_k), 0.75, 1.35)

        # Coupled RC thermal network with exponential leakage feedback (fixed-point iteration).
        p_dyn_tiles = (
            0.85
            * tile_base_w[None, :]
            * (v_ratio * v_ratio)
            * prof.dyn_scale
            * burst_heating_factor
            * xi_power[:, None]
        )
        p_leak_base_tiles = 0.15 * tile_base_w[None, :] * v_ratio * prof.leak_scale * xi_leak[:, None]

        tj_tiles = np.full((n_k, n_tiles), t_amb, dtype=np.float64)
        p_total = np.sum(p_dyn_tiles + p_leak_base_tiles, axis=1)
        prev_peak = np.full(n_k, t_amb, dtype=np.float64)
        runaway_mask = np.zeros(n_k, dtype=bool)

        for step_idx in range(8):
            temp_exp = np.exp(0.018 * np.clip(tj_tiles - 25.0, -65.0, 220.0))
            p_tiles = p_dyn_tiles + p_leak_base_tiles * temp_exp
            p_total = np.sum(p_tiles, axis=1)
            t_case = t_amb + p_total * (theta_ca * xi_theta)
            # Multi-tile spreading RC rise from case to each tile junction.
            tile_effective_w = p_total[:, None] + spreading_gamma * (n_tiles * p_tiles - p_total[:, None])
            tj_next = t_case[:, None] + tile_effective_w * (theta_jc * xi_theta[:, None])
            # Damped update for numerical stability while preserving genuine thermal runaway.
            tj_tiles = 0.65 * tj_next + 0.35 * tj_tiles
            cur_peak = np.max(tj_tiles, axis=1)
            if step_idx >= 5:
                # Positive feedback not converging above max_tj signals thermal runaway.
                runaway_mask |= (cur_peak > max_tj) & ((cur_peak - prev_peak) > 0.75)
            runaway_mask |= cur_peak > max(max_tj + 40.0, 200.0)
            prev_peak = cur_peak

        peak_tj_vec = np.max(tj_tiles, axis=1)
        corner_runaway = bool(np.any(runaway_mask))

        # Transient L-R-C PDN droop calculation (separate DC leakage from dynamic switching burst).
        p_dyn_total = np.sum(p_dyn_tiles, axis=1)
        i_dc = p_total / prof.vdd_v
        i_dyn = p_dyn_total / prof.vdd_v
        freq_scale = (freq_mhz / 250.0) ** 0.25
        delta_i = i_dyn * (1.8 * toggle_alpha * math.sqrt(hotspot_ratio)) * freq_scale * prof.didt_scale * xi_burst
        i_peak = i_dc + delta_i

        # Copper/metal sheet resistance with temperature coefficient (~0.0039 / C).
        r_tempco = np.maximum(0.5, 1.0 + 0.0039 * (peak_tj_vec - 25.0))
        r_eff = r_sheet_ohm * r_tempco * prof.resistance_scale * xi_r
        l_eff = l_pkg_h * xi_l
        c_eff = c_decap_f * xi_c

        z0 = np.sqrt(l_eff / c_eff)
        omega0 = 1.0 / np.sqrt(l_eff * c_eff)
        f0_hz = omega0 / (2.0 * math.pi)
        f_ratio = (freq_mhz * 1e6) / f0_hz

        # Intrinsic silicon/routing damping + resistive grid damping.
        zeta_pdn = np.maximum(0.25, r_eff / (2.0 * z0) + 0.25)
        h_res = 1.0 / np.sqrt((1.0 - f_ratio * f_ratio) ** 2 + (2.0 * zeta_pdn * f_ratio) ** 2)

        tau_ramp_s = 4.0 * (t_clk_ns * 1e-9)
        burst_envelope = 1.0 - np.exp(-zeta_pdn * omega0 * t_burst_s)
        z_dyn = (z0 / np.sqrt(1.0 + (omega0 * tau_ramp_s) ** 2)) * h_res * burst_envelope

        ir_drop_v = i_peak * r_eff
        trans_droop_v = delta_i * z_dyn
        total_droop_mv = np.minimum(prof.vdd_v * 1000.0, (ir_drop_v + trans_droop_v) * 1000.0)

        # Closed-loop STA timing guardband derating (MORPHE-111): alpha-power + thermal mobility.
        v_eff = np.maximum(v_th_nom + 0.15 * vdd_nom, prof.vdd_v - total_droop_mv * 1e-3)
        k_v = np.maximum(0.0, ((prof.vdd_v - v_th_nom) / (v_eff - v_th_nom)) ** 1.3 - 1.0)
        k_t = 0.0015 * np.maximum(0.0, peak_tj_vec - 25.0)
        guardband_ns_vec = t_clk_ns * (k_v + 0.35 * k_t) * prof.timing_scale

        c_worst_droop = float(np.max(total_droop_mv))
        c_p95_droop = float(np.percentile(total_droop_mv, 95))
        c_peak_tj = float(np.max(peak_tj_vec))
        c_p95_tj = float(np.percentile(peak_tj_vec, 95))
        c_guardband = float(np.max(guardband_ns_vec))
        c_droop_viol_rate = float(np.mean(total_droop_mv > max_droop_mv))
        c_therm_viol_rate = float(np.mean(peak_tj_vec > max_tj))
        c_pass = (c_worst_droop <= max_droop_mv) and (c_peak_tj <= max_tj) and (not corner_runaway)

        corner_summary[corner_name] = {
            "iterations": n_k,
            "worst_droop_mv": _round6(c_worst_droop),
            "p95_droop_mv": _round6(c_p95_droop),
            "peak_junction_c": _round6(c_peak_tj),
            "p95_junction_c": _round6(c_p95_tj),
            "derated_sta_guardband_ns": _round6(c_guardband),
            "droop_violation_rate": _round6(c_droop_viol_rate),
            "thermal_violation_rate": _round6(c_therm_viol_rate),
            "thermal_runaway_detected": corner_runaway,
            "pass_signoff": c_pass,
        }

        overall_worst_droop = max(overall_worst_droop, c_worst_droop)
        overall_peak_tj = max(overall_peak_tj, c_peak_tj)
        overall_guardband_ns = max(overall_guardband_ns, c_guardband)
        any_runaway = any_runaway or corner_runaway
        any_droop_violation = any_droop_violation or (c_worst_droop > max_droop_mv)

    thermal_violation = overall_peak_tj > max_tj
    pass_signoff = (not any_droop_violation) and (not thermal_violation) and (not any_runaway)
    droop_margin = max_droop_mv - overall_worst_droop
    thermal_margin = max_tj - overall_peak_tj

    if pass_signoff:
        why = (
            f"signoff_pass: worst droop {overall_worst_droop:.2f} mV <= {max_droop_mv:.2f} mV, "
            f"peak junction {overall_peak_tj:.2f} C <= {max_tj:.2f} C across {len(corners_raw)} PVT corners "
            f"(derated STA guardband {overall_guardband_ns:.4f} ns)"
        )
    else:
        reasons: list[str] = []
        if any_droop_violation:
            reasons.append(f"PDN droop {overall_worst_droop:.2f} mV exceeds limit {max_droop_mv:.2f} mV")
        if any_runaway:
            reasons.append(f"thermal runaway detected (peak junction {overall_peak_tj:.2f} C)")
        elif thermal_violation:
            reasons.append(f"peak junction {overall_peak_tj:.2f} C exceeds limit {max_tj:.2f} C")
        why = "signoff_fail: " + "; ".join(reasons)

    body = {
        "schema": WITNESS_SCHEMA,
        "domain": "physics",
        "status": "ok",
        "approved": pass_signoff,
        "pass_signoff": pass_signoff,
        "why": why,
        "design_id": cfg["design_id"],
        "logos_envelope_ref": cfg["logos_envelope_ref"],
        "seed": resolved_seed,
        "iterations": resolved_iterations,
        "input_sha256": digest(cfg),
        "worst_droop_mv": _round6(overall_worst_droop),
        "max_allowable_droop_mv": _round6(max_droop_mv),
        "droop_margin_mv": _round6(droop_margin),
        "peak_junction_c": _round6(overall_peak_tj),
        "max_junction_temp_c": _round6(max_tj),
        "thermal_margin_c": _round6(thermal_margin),
        "derated_sta_guardband_ns": _round6(overall_guardband_ns),
        "thermal_runaway_detected": any_runaway,
        "droop_violation_detected": any_droop_violation,
        "corner_summary": corner_summary,
    }
    witness = _finalize_witness(body)
    if out is not None:
        out.mkdir(parents=True, exist_ok=True)
        (out / "witness.json").write_text(dumps(witness), encoding="utf-8")
    return witness
