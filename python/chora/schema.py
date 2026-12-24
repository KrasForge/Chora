import json
from functools import lru_cache
from pathlib import Path
from typing import Any

import jsonschema

from chora.errors import ChoraError

_INSTALLED = Path(__file__).parent / "schemas"
_SOURCE = Path(__file__).resolve().parents[2] / "schemas"


@lru_cache
def document(name: str) -> dict[str, Any]:
    folder = _INSTALLED if _INSTALLED.is_dir() else _SOURCE
    return json.loads((folder / f"{name}.json").read_text(encoding="utf-8"))


@lru_cache
def _validator(name: str) -> jsonschema.Draft202012Validator:
    return jsonschema.Draft202012Validator(document(name))


def check(name: str, document: Any) -> None:
    """Raises ``schema.invalid`` with the first problem, chosen independently of dictionary order."""
    errors = sorted(_validator(name).iter_errors(document), key=lambda e: [str(p) for p in e.absolute_path])
    if errors:
        where = "/".join(str(p) for p in errors[0].absolute_path) or "document"
        raise ChoraError("schema.invalid", f"{name}: {where}: {errors[0].message[:300]}")
