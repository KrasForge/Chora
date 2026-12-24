"""Drawings: from ``chora.sketch-v1`` to a model or field. The reader itself is C++, so the browser reads alike."""

import json
from pathlib import Path
from typing import Any

from chora import _engine, schema
from chora.canonical import dumps
from chora.errors import engine_errors
from chora.files import read_json


def read(path: Path) -> dict[str, Any]:
    sketch = read_json(path)
    schema.check("chora.sketch-v1", sketch)
    with engine_errors():
        return json.loads(_engine.read_sketch(dumps(sketch)))
