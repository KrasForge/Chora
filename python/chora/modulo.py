"""Review cards for Modulo. Chora has no way out to the network, so a card is written to a folder:
``card.json`` (chora.review-card-v1), ``card.md`` and the renders. A script of Modulo sends it."""

from decimal import Decimal
from pathlib import Path
from typing import Any

from chora.canonical import digest, dumps
from chora.errors import ChoraError
from chora.receipt import Run
from chora.service import compare
from chora.units import metres

_UNITS = {"ms": (1000, "s"), "ppm": (10000, "%"), "count": (1, "")}


def _show(value: int | None, unit: str) -> str:
    if value is None:
        return "none"
    if unit == "0.1mm":
        return metres(value)
    scale, name = _UNITS[unit]
    return f"{Decimal(value) / scale:f} {name}".strip()


def card(baseline: Run, proposal: Run) -> dict[str, Any]:
    if digest(baseline.scenario) != digest(proposal.scenario):
        raise ChoraError("card.scenario", "both runs must use the same scenario")
    citations = [
        {"check": name, "value": t["value"], "unit": t["unit"], **{k: t["citation"][k] for k in ("document_id", "doc_sha256", "char_start", "char_end", "quote", "jurisdiction", "edition")}}
        for name, t in sorted(proposal.scenario["assertions"].items())
        if t["kind"] == "regulatory"
    ]
    sides = {
        name: {"receipt_sha256": digest(r.receipt), "scene_sha256": r.bundle.sha256, "approved": r.receipt["approved"], "renders": {v["view"]: f"renders/{v['png_sha256']}.png" for v in r.receipt["renders"]}}
        for name, r in (("baseline", baseline), ("proposal", proposal))
    }
    return {"schema": "chora.review-card-v1", **sides, "metrics": compare(baseline, proposal), "citations": citations, "scope": proposal.receipt["scope"]}


def markdown(c: dict[str, Any]) -> str:
    def verdict(side: str) -> str:
        return "approved" if c[side]["approved"] else "not approved"

    lines = ["# Layout review", "", f"| | Baseline ({verdict('baseline')}) | Proposal ({verdict('proposal')}) |", "|---|---|---|"]
    for view in ("plan", "isometric", "heatmap"):
        cells = [f"![{view}]({c[s]['renders'][view]})" if view in c[s]["renders"] else "" for s in ("baseline", "proposal")]
        if any(cells):
            lines.append(f"| {view} | {cells[0]} | {cells[1]} |")
    lines += ["", "| Check | Limit | Baseline | Proposal |", "|---|---|---|---|"]
    for m in c["metrics"]:
        before, after = (f"{_show(m[k], m['unit'])} ({s})" for k, s in zip(("before", "after"), m["status"], strict=True))
        lines.append(f"| {m['name']} | {_show(m['limit'], m['unit'])} | {before} | {after} |")
    if c["citations"]:
        lines += ["", "## Cited limits", ""]
        for q in c["citations"]:
            quote = q["quote"].replace("\n", " ")
            lines.append(f"- **{q['check']}**, {q['value']} {q['unit']}: “{quote}” ({q['document_id']}, {q['jurisdiction']}, {q['edition']}, characters {q['char_start']} to {q['char_end']}, SHA-256 `{q['doc_sha256']}`)")
    return "\n".join([*lines, "", c["scope"], ""])


def write_card(baseline: Run, proposal: Run, folder: Path) -> dict[str, Any]:
    c = card(baseline, proposal)
    (folder / "renders").mkdir(parents=True, exist_ok=True)
    for name, png in {**baseline.images, **proposal.images}.items():
        (folder / "renders" / f"{name}.png").write_bytes(png)
    (folder / "card.json").write_text(dumps(c), encoding="utf-8")
    (folder / "card.md").write_text(markdown(c), encoding="utf-8")
    return c
