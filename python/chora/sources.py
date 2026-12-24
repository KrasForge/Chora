"""What a model can come from: the model itself, a drawing, a worker pool or a lending market.

The last two bring a sweep of their own, so that their author cannot choose a weaker one.
"""

from typing import Any

from chora import sketch
from chora.bridges import audit_econ, praxis_queue
from chora.errors import ChoraError


def to_model(document: dict[str, Any]) -> tuple[str, dict[str, Any], dict[str, Any] | None]:
    """The kind of the document, its model, and its sweep if the kind has a fixed one."""
    name = document.get("schema")
    if name == "chora.workers-v1":
        return "workers", praxis_queue.to_model(document), praxis_queue.sweep_of()
    if name == "chora.market-v1":
        return "market", audit_econ.to_model(document), audit_econ.sweep_of(document)
    if name == "chora.sketch-v1":
        document, _ = sketch.document_of(document)
        if document.get("schema") != "chora.model-v2":
            raise ChoraError("sketch.kind", "the drawing holds a field; use chora_solve_field")
    return "model", document, None
