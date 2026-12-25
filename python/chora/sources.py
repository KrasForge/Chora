"""What a model can come from: the model itself, a drawing, a worker pool or a lending market.

The last two bring a sweep of their own, so that their author cannot choose a weaker one.
"""

from typing import Any

from chora import sketch
from chora.bridges import audit_econ, praxis_queue, system_cascade
from chora.errors import ChoraError


def merge(document: Any, changes: Any) -> Any:
    """A JSON merge patch (RFC 7396): objects are merged, null removes a key, everything else replaces."""
    if not isinstance(changes, dict):
        return changes
    out = dict(document) if isinstance(document, dict) else {}
    for key, value in changes.items():
        if value is None:
            out.pop(key, None)
        else:
            out[key] = merge(out.get(key), value)
    return out


def to_model(document: dict[str, Any], changes: dict[str, Any] | None = None) -> tuple[str, dict[str, Any], dict[str, Any] | None]:
    """The kind of the document, its model, and its sweep if the kind has a fixed one. Changes to a drawing are
    made in the model it becomes."""
    if "schema" in (changes or {}):
        raise ChoraError("request.invalid", "changes cannot change what kind of file it is")
    name = document.get("schema")
    if changes and name != "chora.sketch-v1":
        document = merge(document, changes)
    if name == "chora.workers-v1":
        return "workers", praxis_queue.to_model(document), praxis_queue.sweep_of()
    if name == "chora.market-v1":
        return "market", audit_econ.to_model(document), audit_econ.sweep_of(document)
    if name == "chora.system-v1":
        return "system", system_cascade.to_model(document), system_cascade.sweep_of(document)
    if name == "chora.sketch-v1":
        document, _ = sketch.document_of(document)
        if document.get("schema") != "chora.model-v2":
            raise ChoraError("sketch.kind", "the drawing holds a field; use chora_solve_field")
        document = merge(document, changes or {})
    return "model", document, None
