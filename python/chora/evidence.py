"""Thresholds cited from Noesis evidence bundles (``noesis-evidence-bundle-v1``).

A citation names a bundle by its content-derived ID, an evidence object in it and a character span of
the source document. It holds only if the bundle is intact, the object says the same thing, the
document has the cited digest, and the quoted span states the threshold's value and unit.
"""

import json
from pathlib import Path
from typing import Any

from chora.bundle import read_file
from chora.canonical import loads, sha256
from chora.errors import ChoraError
from chora.units import mentions

CONTRACT = "noesis-evidence-bundle-v1"
_IDENTITY = ("contract", "created_at_ms", "operation", "roots", "manifest", "external_references", "completeness")
_LOCATOR = ("document_id", "doc_sha256", "char_start", "char_end")


def _tag(value: Any) -> str:  # Noesis' own canonical form, which allows floats
    return "sha256:" + sha256(json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False, allow_nan=False))


def check_bundle(bundle: Any) -> dict[str, dict[str, Any]]:
    """Objects by ID, once every digest in the bundle has been recomputed."""
    try:
        if bundle["contract"] != CONTRACT:
            raise ChoraError("evidence.contract", f"expected {CONTRACT}")
        objects = {o["id"]: o for o in bundle["objects"]}
        for o in objects.values():
            body = {"id": o["id"], "type": o["type"], "payload": o["payload"], "references": o.get("references", [])}
            if o["sha256"] != _tag(body):
                raise ChoraError("evidence.digest", f"object {o['id']} was altered")
        entries = {e["id"]: e["sha256"] for e in bundle["manifest"]["entries"]}
        if entries != {i: o["sha256"] for i, o in objects.items()} or len(objects) != len(bundle["objects"]):
            raise ChoraError("evidence.digest", "the manifest does not match the objects")
        if bundle["bundle_id"] != _tag({k: bundle[k] for k in _IDENTITY}):
            raise ChoraError("evidence.digest", "the bundle ID does not match its content")
    except (KeyError, TypeError, AttributeError) as exc:
        raise ChoraError("evidence.invalid", "the evidence bundle is malformed") from exc
    return objects


class EvidenceStore:
    """``bundles/*.json`` and ``documents/<sha256>.txt`` in one folder, read offline."""

    def __init__(self, folder: Path):
        self.bundles: dict[str, tuple[bytes, dict[str, dict[str, Any]]]] = {}
        self.folder = folder
        for path in sorted((folder / "bundles").glob("*.json")):
            raw = read_file(path)
            bundle = loads(raw, floats=True)
            objects = check_bundle(bundle)
            self.bundles[bundle["bundle_id"]] = (raw, objects)

    def document(self, digest: str) -> str:
        path = self.folder / "documents" / f"{digest}.txt"
        if not path.is_file():
            raise ChoraError("citation.document_missing", f"document {digest[:16]} is not in the evidence folder")
        raw = read_file(path)
        if sha256(raw) != digest:
            raise ChoraError("citation.document_changed", f"document {digest[:16]} does not match its digest")
        try:
            return raw.decode("utf-8")
        except UnicodeDecodeError:
            raise ChoraError("citation.document_changed", "the document is not UTF-8 text") from None

    def verify(self, threshold: dict[str, Any]) -> None:
        c = threshold["citation"]
        if c["bundle_id"] not in self.bundles:
            raise ChoraError("citation.bundle_missing", f"bundle {c['bundle_id'][:23]} is not in the evidence folder")
        obj = self.bundles[c["bundle_id"]][1].get(c["object_id"])
        payload = obj.get("payload") if obj and obj.get("type") == "evidence" else None
        locator = payload.get("locator") if isinstance(payload, dict) else None
        if not isinstance(locator, dict) or locator.get("cited") is not True:
            raise ChoraError("citation.object", f"{c['object_id']} is not a cited evidence object")
        if any(locator.get(k) != c[k] for k in _LOCATOR) or any(payload.get(k) != c[k] for k in ("jurisdiction", "edition")):
            raise ChoraError("citation.mismatch", f"the citation differs from evidence object {c['object_id']}")
        if self.document(c["doc_sha256"])[c["char_start"] : c["char_end"]] != c["quote"]:
            raise ChoraError("citation.span", "the character span does not hold the quoted text")
        if not mentions(c["quote"], threshold["value"], threshold["unit"]):
            raise ChoraError("citation.value", f"the quoted text does not state {threshold['value']} {threshold['unit']}")

    def copy_cited(self, thresholds: list[dict[str, Any]], folder: Path) -> None:
        for t in thresholds:
            c = t.get("citation")
            if not c or c["bundle_id"] not in self.bundles:
                continue
            for sub in ("bundles", "documents"):
                (folder / sub).mkdir(parents=True, exist_ok=True)
            (folder / "bundles" / (c["bundle_id"].removeprefix("sha256:") + ".json")).write_bytes(self.bundles[c["bundle_id"]][0])
            source = self.folder / "documents" / f"{c['doc_sha256']}.txt"
            if source.is_file():
                (folder / "documents" / source.name).write_bytes(read_file(source))


def threshold_from(bundle: dict[str, Any], object_id: str, value: str, unit: str) -> dict[str, Any]:
    """A regulatory threshold citing one evidence object. The value stays in the document's own unit."""
    obj = check_bundle(bundle).get(object_id)
    try:
        payload = obj["payload"]
        citation = {k: payload["locator"][k] for k in _LOCATOR}
        citation |= {"bundle_id": bundle["bundle_id"], "object_id": object_id, "quote": payload["quote"]}
        citation |= {k: payload[k] for k in ("jurisdiction", "edition")}
    except (KeyError, TypeError) as exc:
        raise ChoraError("citation.object", f"{object_id} has no document span, jurisdiction or edition") from exc
    if not mentions(citation["quote"], value, unit):
        raise ChoraError("citation.value", f"{object_id} does not state {value} {unit}")
    return {"value": value, "unit": unit, "kind": "regulatory", "citation": citation}
