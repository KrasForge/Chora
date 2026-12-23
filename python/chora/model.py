"""Models: reading, checking, running."""

from typing import Any

from chora import _engine, schema
from chora.canonical import digest, dumps
from chora.errors import engine_errors


def compile_model(document: dict[str, Any]) -> _engine.Model:
    """Checks the document against the schema, then names, units and cycles in the engine."""
    schema.check("chora.model-v2", document)
    with engine_errors():
        return _engine.Model.parse(dumps(document))


def validate(document: dict[str, Any]) -> dict[str, Any]:
    """What can be said about a model before it runs."""
    model = compile_model(document)
    with engine_errors():
        session = _engine.Session(model)
        warnings = [{"code": c, "detail": d} | ({"times_too_large": v} if v else {}) for c, d, v in session.warnings()]
    return {
        "model_sha256": digest(document),
        "name": model.name,
        "ticks": model.ticks,
        "quantities": len(model.quantities()),
        "invariants": model.invariants(),
        "clampable": model.clampable(),
        "warnings": warnings,
        "start": session.outcome,
    }


def session(document: dict[str, Any], **options: Any) -> _engine.Session:
    """A run that can be rewound. Options: seed, parameters, clamps, history."""
    with engine_errors():
        return _engine.Session(compile_model(document), **options)



