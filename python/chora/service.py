"""The operations behind both the command line and the MCP server."""

import json
from pathlib import Path
from typing import Any

from chora import native, verify
from chora.bundle import SceneBundle
from chora.canonical import digest, dumps
from chora.errors import ChoraError
from chora.evidence import EvidenceStore
from chora.ingest.build import build, edit
from chora.receipt import Run, load_key, run_checks
from chora.workspace import Workspace

# Agents have stopped after moving an obstacle, without checking the new scene. So the answers say what is missing.
UNCHECKED = "Nothing is checked yet. Call simulate_scenario with this scene."
OVERLAPS = "This scene cannot pass: see overlaps; outline:<floor> means outside the floor. Call import_scene again with another move that keeps the obstacle between min and max of its floor and out of everything else."
NOT_APPROVED = "Not solved. Call simulate_scenario with this scene and edits: it moves the obstacles and checks the result."
NOT_APPROVED_EDITS = "Not solved. Call simulate_scenario again with the same scene as before (parent) and other edits. They replace these edits, they do not add up."

MAX_TICKS = 100_000
MAX_AGENTS = 5_000
MAX_SOLIDS = 20_000


def _limits(bundle: SceneBundle, scenario: dict[str, Any] | None = None) -> None:
    if sum(len(bundle.scene.get(k, [])) for k in ("walls", "obstacles", "buildings")) > MAX_SOLIDS:
        raise ChoraError("limit.scene", f"more than {MAX_SOLIDS} walls, obstacles and buildings")
    if scenario:
        verify.check_scenario(scenario)
        if scenario["max_ticks"] > MAX_TICKS:
            raise ChoraError("limit.ticks", f"more than {MAX_TICKS} ticks")
        if sum(g["count"] for g in scenario["groups"]) > MAX_AGENTS:
            raise ChoraError("limit.agents", f"more than {MAX_AGENTS} people")


def _evidence(ws: Workspace, folder: str | None) -> EvidenceStore | None:
    return EvidenceStore(ws.path(folder)) if folder else None


def import_scene(ws: Workspace, manifest: str | None = None, base: str | None = None, edits: list[dict[str, Any]] | None = None) -> str:
    if (manifest is None) == (base is None):
        raise ChoraError("request.invalid", "give either a manifest, or a base scene with edits")
    if manifest is not None:
        bundle = build(ws.file(manifest))
    else:
        bundle = edit(ws.scene(base or ""), _edits(edits))
    _limits(bundle)
    scene = bundle.scene
    answer: dict[str, Any] = {"ok": True, "scene": ws.save_scene(bundle), "next": UNCHECKED}
    if base:
        answer["parent"] = base
    counts = ("floors", "walls", "doors", "stairs", "obstacles", "corridors", "buildings")
    answer["counts"] = {k: len(scene.get(k, [])) for k in counts}
    answer["floors"] = [{"id": f["id"]} | _extent(f["outline"]) for f in scene["floors"]]
    answer["obstacles"] = [{"id": o["id"], "floor": o["floor"]} | _extent(o["footprint"]) for o in scene["obstacles"]]
    answer["doors"] = [{"id": d["id"], "state": d["state"], "exit": d["exit"]} for d in scene["doors"]]
    answer["unit"] = "0.1mm"
    if base:
        moved = {e["id"] for e in edits or []}
        overlaps = [o for o in native.encroachments(bundle) if moved & {o["a"], o["b"]}]
        if overlaps:
            answer |= {"overlaps": overlaps[:3], "next": OVERLAPS}
    return ws.fit(answer, ("doors", "obstacles", "floors"))


def _extent(points: list[list[int]]) -> dict[str, list[int]]:
    return {"min": [min(p[i] for p in points) for i in (0, 1)], "max": [max(p[i] for p in points) for i in (0, 1)]}


def _edits(edits: list[dict[str, Any]] | None) -> list[dict[str, Any]]:
    if not isinstance(edits, list) or not 1 <= len(edits) <= 1000:
        raise ChoraError("request.invalid", "edits must be a list with at least one entry")
    for e in edits:
        by = e.get("by") if isinstance(e, dict) else None
        moves = isinstance(by, list) and len(by) == 2 and all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in by)
        if not isinstance(e, dict) or not isinstance(e.get("id"), str) or not ((e.get("op") == "move" and moves) or e.get("op") == "remove"):
            raise ChoraError("request.invalid", 'an edit is {"op":"move","id":…,"by":[dx,dy] in metres} or {"op":"remove","id":…}')
    return edits


def analyze(ws: Workspace, scene: str, min_clearance_m: float = 1.0, body_radius_m: float = 0.25) -> str:
    bundle = ws.scene(scene)
    _limits(bundle)
    if not (0 < min_clearance_m <= 100 and 0.05 <= body_radius_m <= 5):
        raise ChoraError("request.invalid", "clearance or body radius is out of range")
    limit = round(min_clearance_m * 10000)
    topology = native.analyze(bundle, round(body_radius_m * 10000), limit)
    overlaps = native.encroachments(bundle)
    if not topology["rooms"]:
        raise ChoraError("scene.no_rooms", "the scene encloses no room")
    narrow = []
    for kind in ("corridors", "doors", "egress"):
        narrow += [{"kind": kind.removesuffix("s")} | {k: w[k] for k in ("id", "width", "at", "causes")} for w in topology[kind] if (w["width"] or 0) < limit]
    narrow.sort(key=lambda w: (w["width"] or 0, w["id"]))
    ok = not narrow and not topology["stranded"] and not topology["restricted"] and not overlaps
    full = ws.artifact(dumps({"topology": topology, "encroachments": overlaps}).encode(), "json")
    answer = {
        "ok": True, "clear": ok, "limit": limit, "unit": "0.1mm", "stranded": topology["stranded"][:3], "restricted": topology["restricted"][:3],
        "narrow_count": len(narrow), "narrow": narrow[:5], "overlaps": overlaps[:3], "hash": topology["hash"], "report": full,
    }  # fmt: skip
    return ws.fit(answer, ("overlaps", "restricted", "stranded", "narrow"))


def _verdict(ws: Workspace, run: Run, ident: str) -> dict[str, Any]:
    keep = ("name", "status", "measured", "limit", "unit")
    checks = [{k: p[k] for k in keep} | ({"ids": p["ids"][:4], "reason": p["reason"][:120]} if p["status"] != "pass" else {}) for p in run.receipt["predicates"]]
    for c in checks:
        if c["name"] == "min_clearance" and c["status"] == "fail" and c["measured"] is not None:
            c["missing_m"] = f"{(c['limit'] - max(c['measured'], 0)) / 10000:.4f}"
    out = {"ok": True, "approved": run.receipt["approved"], "run": ident, "checks": checks, "signed": "signature" in run.receipt}
    if not run.receipt["approved"]:
        out["next"] = NOT_APPROVED
    out["report"] = ws.artifact(dumps(run.report).encode(), "json")
    out["renders"] = {r["view"]: ws.artifact(run.images[r["png_sha256"]], "png") for r in run.receipt["renders"]}
    return out


def simulate(ws: Workspace, scene: str, scenario: str | dict[str, Any], evidence: str | None = None, key: str | None = None, render: bool = True, edits: list[dict[str, Any]] | None = None) -> str:
    bundle, doc = ws.scene(scene), ws.scenario(scenario)
    if edits is not None:
        bundle = edit(bundle, _edits(edits))
    _limits(bundle, doc)
    store = _evidence(ws, evidence)
    run = run_checks(bundle, doc, evidence=store, key=load_key(Path(key)) if key else None, render=render)
    ident = ws.save_run(run, store)
    answer = _verdict(ws, run, ident)
    if edits is not None:
        moved = {e["id"] for e in edits}
        answer |= {"scene": ws.save_scene(bundle), "parent": scene, "moved": [{"id": o["id"]} | _extent(o["footprint"]) for o in bundle.scene["obstacles"] if o["id"] in moved][:4]}
        if not answer["approved"]:
            answer["next"] = NOT_APPROVED_EDITS
    return ws.fit(answer, ("renders", "moved", "checks"))


def rewind(ws: Workspace, scene: str, scenario: str | dict[str, Any], tick: int) -> str:
    bundle, doc = ws.scene(scene), ws.scenario(scenario)
    _limits(bundle, doc)
    session = native.session(bundle, doc)
    session.run(doc["max_ticks"])
    end, final = session.tick, session.state_sha256
    if not 0 <= tick <= end:
        raise ChoraError("request.invalid", f"the run has ticks 0 to {end}")
    session.rewind(tick)
    snap = json.loads(session.snapshot())
    session.run(end - tick)  # replaying to the end shows that the restored state is the real one
    if session.state_sha256 != final:
        raise ChoraError("rewind.diverged", "replaying from this tick gives another result")
    counts: dict[str, dict[str, int]] = {}
    for a in snap["agents"]:
        floor = counts.setdefault(a["floor"], {})
        floor[a["status"]] = floor.get(a["status"], 0) + 1
    answer = {"ok": True, "tick": tick, "time_ms": snap["time_ms"], "last_tick": end, "state_sha256": snap["state_sha256"], "people": counts}
    answer["agents"] = ws.artifact(dumps(snap).encode(), "json")
    return ws.fit(answer, ("people",))


def render(ws: Workspace, scene: str, view: str = "plan", floor: str | None = None, width: int = 960, height: int = 600) -> str:
    bundle = ws.scene(scene)
    _limits(bundle)
    if view not in ("plan", "isometric"):
        raise ChoraError("request.invalid", "view must be plan or isometric; simulate_scenario draws heatmaps")
    floor = floor or bundle.scene["floors"][0]["id"]
    png, pixels, renderer = native.render(bundle, {"view": view, "floor": floor, "width": width, "height": height, "title": f"{floor}  scene {bundle.sha256[:12]}"})
    return ws.fit({"ok": True, "image": ws.artifact(png, "png"), "pixel_sha256": pixels, "renderer": renderer, "view": view, "floor": floor})


def compare(baseline: Run, proposal: Run) -> list[dict[str, Any]]:
    before = {p["name"]: p for p in baseline.receipt["predicates"]}
    out = []
    for p in proposal.receipt["predicates"]:
        b = before.get(p["name"], {"status": "absent", "measured": None, "limit": None})
        out.append({"name": p["name"], "unit": p["unit"], "before": b["measured"], "after": p["measured"], "limit": p["limit"], "status": [b["status"], p["status"]]})
    return out


def diff(ws: Workspace, baseline: str, proposal: str) -> str:
    a, b = ws.run(baseline), ws.run(proposal)
    old, new = ({o["id"]: o for o in r.bundle.scene["obstacles"]} for r in (a, b))
    changed = sorted(i for i in old.keys() | new.keys() if old.get(i) != new.get(i))
    answer = {
        "ok": True, "approved": [a.receipt["approved"], b.receipt["approved"]], "same_scene": a.bundle.sha256 == b.bundle.sha256,
        "same_scenario": digest(a.scenario) == digest(b.scenario), "metrics": compare(a, b), "changed_count": len(changed), "changed_obstacles": changed[:8],
    }  # fmt: skip
    return ws.fit(answer, ("changed_obstacles",))


OPERATIONS = {"import_scene": import_scene, "analyze": analyze, "simulate": simulate, "rewind": rewind, "render": render, "diff": diff}
