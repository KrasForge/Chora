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





def watched(compiled: _engine.Model, limit: int) -> list[str]:
    """The quantities by name, as many as fit in ``limit`` columns; one with many actors has a column for each."""
    out, columns = [], 0
    for name, (_, count, _) in sorted(compiled.quantities().items()):
        if columns + count <= limit:
            out.append(name)
            columns += count
    return out
