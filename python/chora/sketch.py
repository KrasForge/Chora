"""Drawings: from ``chora.sketch-v1`` to a model or field. The reader itself is C++, so the browser reads alike."""

import json
from pathlib import Path
from typing import Any

from chora import _engine, schema
from chora.canonical import dumps
from chora.errors import ChoraError, engine_errors
from chora.files import read_json


def read(path: Path) -> dict[str, Any]:
    return reading(read_json(path))


def document_of(sketch: dict[str, Any]) -> tuple[dict[str, Any], dict[str, Any]]:
    """The model or field of a drawing, and its reading: what each element became and what was guessed."""
    out = reading(sketch)
    if not out["document"]:
        raise ChoraError("sketch.empty", "the drawing holds nothing to run")
    return out["document"], out


def reading(sketch: dict[str, Any]) -> dict[str, Any]:
    schema.check("chora.sketch-v1", sketch)
    with engine_errors():
        return json.loads(_engine.read_sketch(dumps(sketch)))
