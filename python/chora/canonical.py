"""Canonical JSON: sorted keys, no white space, UTF-8, integers only. Digests are taken over these bytes."""

import hashlib
import json
from typing import Any

from chora.errors import ChoraError

MAX_INT = 2**53 - 1  # the native parser reads numbers as doubles


def _check(value: Any, path: str) -> None:
    if value is None or isinstance(value, (bool, str)):
        return
    if isinstance(value, int):
        if abs(value) > MAX_INT:
            raise ChoraError("json.number", f"{path} is too large")
    elif isinstance(value, list):
        for i, item in enumerate(value):
            _check(item, f"{path}[{i}]")
    elif isinstance(value, dict):
        for key, item in value.items():
            if not isinstance(key, str):
                raise ChoraError("json.key", f"{path} has a key that is not text")
            _check(item, f"{path}.{key}")
    else:  # floats print differently from one library to the next
        raise ChoraError("json.number", f"{path} must not be {type(value).__name__}")


def dumps(value: Any) -> str:
    _check(value, "$")
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False, allow_nan=False)


def sha256(data: bytes | str) -> str:
    return hashlib.sha256(data.encode() if isinstance(data, str) else data).hexdigest()


def digest(value: Any) -> str:
    return sha256(dumps(value))


def _no_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    out = dict(pairs)
    if len(out) != len(pairs):
        raise ChoraError("json.duplicate_key", "an object repeats a key")
    return out


def _constant(name: str) -> Any:
    raise ChoraError("json.number", f"{name} is not JSON")


def loads(raw: bytes | str, *, floats: bool = False) -> Any:
    """Strict parse. ``floats`` is for hand-written manifests; hashed documents never allow them."""
    try:
        value = json.loads(raw, object_pairs_hook=_no_duplicates, parse_constant=_constant)
    except ChoraError:
        raise
    except (ValueError, RecursionError) as exc:
        raise ChoraError("json.invalid", "not valid JSON") from exc
    if not floats:
        _check(value, "$")
    return value
