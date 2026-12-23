"""Runs every check on a scene and turns the measurements into predicates.

``judge`` is the only place where a verdict is made. It works on the recorded report alone, so
``verify-receipt`` repeats it and a receipt cannot claim more than its report shows.
"""

import json
from collections.abc import Callable
from typing import Any

from chora import native, schema
from chora.bundle import SceneBundle
from chora.canonical import digest, sha256
from chora.errors import ChoraError
from chora.evidence import EvidenceStore
from chora.units import length, metres, milliseconds, ppm

SCOPE = (
    "Reports simulation checks of the stated scene against the stated limits. "
    "It is not a certification of compliance with any building code."
)
ALWAYS = ("no_stranded_areas", "min_clearance", "max_evacuation", "no_encroachment")
OPTIONAL = ("min_sightline_coverage",)
MAX_IDS = 20


def check_scenario(scenario: dict[str, Any]) -> None:
    schema.check("chora.scenario-v1", scenario)
    a = scenario["assertions"]
    length(a["min_clearance"]["value"], a["min_clearance"]["unit"])
    milliseconds(a["max_evacuation"]["value"], a["max_evacuation"]["unit"])
    if "min_sightline_coverage" in a:
        ppm(a["min_sightline_coverage"]["value"], a["min_sightline_coverage"]["unit"])


def _part(fn: Callable[[], Any]) -> dict[str, Any]:
    try:
        return {"ok": fn()}
    except ChoraError as exc:
        return {"error": {"code": exc.code, "detail": exc.detail[:400]}}


def measure(bundle: SceneBundle, scenario: dict[str, Any], evidence: EvidenceStore | None) -> tuple[dict[str, Any], Any]:
    """The report and the finished simulation, or None when it could not run."""
    limits, report = scenario["assertions"], {}
    required = length(limits["min_clearance"]["value"], limits["min_clearance"]["unit"])
    report["topology"] = _part(lambda: native.analyze(bundle, scenario["body_radius"], required))
    report["encroachments"] = _part(lambda: native.encroachments(bundle))
    session = None

    def simulate() -> Any:
        nonlocal session
        session = native.session(bundle, scenario)
        session.run(scenario["max_ticks"])
        return json.loads(session.report())

    report["evacuation"] = _part(simulate)
    if "sensing" in scenario:
        report["sightlines"] = _part(lambda: native.sightlines(bundle, scenario["sensing"]))

    def cited(threshold: dict[str, Any]) -> bool:
        if threshold["kind"] == "regulatory":
            if evidence is None:
                raise ChoraError("citation.bundle_missing", "no evidence folder was given")
            evidence.verify(threshold)
        return True

    report["citations"] = {name: _part(lambda t=t: cited(t)) for name, t in limits.items()}
    return report, session


def _ok(report: dict[str, Any], part: str) -> Any:
    found = report[part]
    if "error" in found:
        raise ChoraError(found["error"]["code"], found["error"]["detail"])
    return found["ok"]


def _predicate(name: str, unit: str, measured: int | None, limit: int, ok: bool, ids: list[str], reason: str) -> dict[str, Any]:
    out = {"name": name, "status": "pass" if ok else "fail", "measured": measured, "limit": limit, "unit": unit}
    return out | {"ids": list(dict.fromkeys(i for i in ids if i))[:MAX_IDS], "reason": "" if ok else reason}


def _stranded(report: dict[str, Any], limit: int) -> dict[str, Any]:
    topology, run = _ok(report, "topology"), _ok(report, "evacuation")
    if not topology["rooms"]:
        raise ChoraError("scene.no_rooms", "the scene encloses no room, so there is nothing to check")
    trapped = [e["id"] for e in topology["egress"] if e["width"] is None]
    areas = topology["stranded"]
    count = max(len(areas), len(trapped)) + run["stranded"]
    ids = [a["room"] or f"{a['floor']}@{a['at'][0]}_{a['at'][1]}" for a in areas] + trapped
    reason = f"{len(areas)} area(s) and {run['stranded']} person(s) cannot reach an exit"
    return _predicate("no_stranded_areas", "count", count, 0, count == 0, ids, reason)


def _clearance(report: dict[str, Any], limit: int) -> dict[str, Any]:
    topology = _ok(report, "topology")
    if topology["required_clearance"] != limit:
        raise ChoraError("report.mismatch", "the clearance analysis used another limit")
    widths = topology["corridors"] + topology["doors"] + topology["egress"]
    if not widths:
        raise ChoraError("scene.no_rooms", "the scene has no corridor, door or route to measure")
    worst = min(widths, key=lambda w: (-1 if w["width"] is None else w["width"], w["id"]))
    measured = worst["width"] or 0
    if measured >= limit and topology["restricted"]:  # e.g. an undeclared aisle beside a wide route
        ids = [a["room"] or a["floor"] for a in topology["restricted"]]
        return _predicate("min_clearance", "0.1mm", measured, limit, False, ids, "an area can only be left through a gap below the limit")
    return _predicate("min_clearance", "0.1mm", measured, limit, measured >= limit, [worst["id"], *worst["causes"]], f"{worst['id']} is too narrow")


def _evacuation(report: dict[str, Any], limit: int) -> dict[str, Any]:
    run = _ok(report, "evacuation")
    t99, left = run["t99_ms"], run["agents"] - run["out"]
    ok = run["agents"] > 0 and left == 0 and t99 is not None and t99 <= limit
    reason = f"{left} of {run['agents']} people never got out" if left else "99 percent of people took too long to get out"
    ids = [run["bottleneck_door"], run["bottleneck"]]
    return _predicate("max_evacuation", "ms", t99, limit, ok, ids, reason)


def _encroachment(report: dict[str, Any], limit: int) -> dict[str, Any]:
    found, run = _ok(report, "encroachments"), _ok(report, "evacuation")
    count = len(found) + run["agent_encroachments"]
    ids = [i for e in found for i in (e["a"], e["b"])]
    return _predicate("no_encroachment", "count", count, 0, count == 0, ids, f"{len(found)} pair(s) of solids overlap")


def _sightlines(report: dict[str, Any], limit: int) -> dict[str, Any]:
    seen = _ok(report, "sightlines")
    worst = min(seen["floors"], key=lambda f: (f["coverage_ppm"], f["floor"]))
    ok = all(f["cells"] > 0 and f["coverage_ppm"] >= limit for f in seen["floors"])
    return _predicate("min_sightline_coverage", "ppm", worst["coverage_ppm"], limit, ok, [worst["floor"]], f"floor {worst['floor']} has blind spots")


_CHECKS: dict[str, tuple[Callable[..., dict[str, Any]], str, Callable[[str, str], int] | None]] = {
    "no_stranded_areas": (_stranded, "count", None),
    "min_clearance": (_clearance, "0.1mm", length),
    "max_evacuation": (_evacuation, "ms", milliseconds),
    "no_encroachment": (_encroachment, "count", None),
    "min_sightline_coverage": (_sightlines, "ppm", ppm),
}


def judge(scenario: dict[str, Any], report: dict[str, Any]) -> tuple[list[dict[str, Any]], list[str], bool]:
    """Predicates, the names of optional ones that were not asked for, and the verdict."""
    predicates, absent = [], []
    for name in ALWAYS + OPTIONAL:
        check, unit, convert = _CHECKS[name]
        threshold = scenario["assertions"].get(name)
        if name in OPTIONAL and threshold is None:
            absent.append(name)
            continue
        limit = convert(threshold["value"], threshold["unit"]) if convert else 0
        try:
            if threshold and "error" in (citation := report["citations"][name]):
                raise ChoraError(citation["error"]["code"], citation["error"]["detail"])
            p = check(report, limit)
        except (ChoraError, KeyError, TypeError, ValueError) as exc:
            reason = str(exc) if isinstance(exc, ChoraError) else f"the check could not run ({type(exc).__name__})"
            p = {"name": name, "status": "error", "measured": None, "limit": limit, "unit": unit, "ids": [], "reason": reason[:500]}
        if threshold:
            p["threshold"] = threshold
        predicates.append(p)
    approved = [p["name"] for p in predicates[:4]] == list(ALWAYS) and all(p["status"] == "pass" for p in predicates)
    return predicates, absent, approved


def _callouts(report: dict[str, Any], predicates: list[dict[str, Any]], floor: str) -> tuple[list[dict[str, Any]], list[str]]:
    topology = report["topology"].get("ok")
    if not topology:
        return [], []
    limit = next(p["limit"] for p in predicates if p["name"] == "min_clearance")
    marks = []
    seen = set()
    for w in topology["corridors"] + topology["doors"] + topology["egress"]:
        if w["floor"] != floor or w["width"] is None or w["width"] >= limit or tuple(w["at"]) in seen:
            continue
        seen.add(tuple(w["at"]))
        marks.append({"at": w["at"], "label": f"{metres(w['width'] // 100 * 100)} < {metres(limit)}", "failed": True})
    for a in topology["stranded"]:
        if a["floor"] == floor:
            marks.append({"at": a["at"], "label": "NO WAY OUT", "failed": True})
    rooms = {a["room"] for a in topology["stranded"]} | {e["id"] for e in topology["egress"] if e["width"] is None}
    return marks[:12], sorted(r for r in rooms if r)


def pictures(bundle: SceneBundle, report: dict[str, Any], predicates: list[dict[str, Any]], session: Any) -> list[tuple[dict[str, Any], bytes]]:
    """Plan, cutaway and heatmap of the floor that failed worst. A renderer fault is raised, not skipped."""
    floors = [f["id"] for f in bundle.scene["floors"]]
    marks = {f: _callouts(report, predicates, f) for f in floors}
    shown = max(floors, key=lambda f: (len(marks[f][0]) + len(marks[f][1]), -floors.index(f)))
    door = (report["evacuation"].get("ok") or {}).get("bottleneck_door")
    walls = {w["id"]: w["floor"] for w in bundle.scene["walls"]}
    hot = next((walls[d["wall"]] for d in bundle.scene["doors"] if d["id"] == door), floors[0])
    failed = [p["name"] for p in predicates if p["status"] != "pass"]
    verdict = "FAILED: " + ", ".join(failed) if failed else "all checks passed"
    views = [("plan", shown), ("isometric", shown)] + ([("heatmap", hot)] if session is not None else [])
    out = []
    for view, floor in views:
        request: dict[str, Any] = {"view": view, "floor": floor, "width": 960, "height": 600, "title": f"{floor}  {verdict}"[:110]}
        if view == "heatmap":
            request["heat"] = json.loads(session.heat(floors.index(floor)))
            request["title"] = f"{floor}  time spent per 0.5 m cell"
        else:
            request["callouts"], request["failed_rooms"] = marks[floor]
        png, pixels, renderer = native.render(bundle, request)
        out.append(({"view": view, "floor": floor, "png_sha256": sha256(png), "pixel_sha256": pixels, "renderer": renderer}, png))
    return out


def body(bundle: SceneBundle, scenario: dict[str, Any], report: dict[str, Any], renders: list[dict[str, Any]]) -> dict[str, Any]:
    """The unsigned receipt."""
    predicates, absent, approved = judge(scenario, report)
    run = report["evacuation"].get("ok")
    return {
        "schema": "chora.receipt-v1",
        "engine": native.version(),
        "scene_sha256": bundle.sha256,
        "scenario_sha256": digest(scenario),
        "sim_seed": scenario["seed"],
        "simulation": {k: run[k] for k in ("ticks", "state_sha256", "chain_sha256")} if run else None,
        "report_sha256": digest(report),
        "predicates": predicates,
        "not_configured": absent,
        "renders": renders,
        "approved": approved,
        "scope": SCOPE,
    }
