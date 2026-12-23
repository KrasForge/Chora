"""Canonical JSON: sorted keys, no white space, UTF-8. Digests are taken over these bytes.

A number is written in the shortest form that reads back to the same double, as Python's ``repr`` does on
every platform, and a whole number without ".0", so that 1 and 1.0 have one digest.
"""

import hashlib
import json
import math
from typing import Any

from chora.errors import ChoraError

MAX_INT = 2**53 - 1  # beyond it a double no longer holds every integer


def _plain(value: Any, path: str) -> Any:
    if value is None or isinstance(value, (bool, str)):
        return value
    if isinstance(value, int):
        if abs(value) > MAX_INT:
            raise ChoraError("json.number", f"{path} is too large")
        return value
    if isinstance(value, float):
        if not math.isfinite(value):
            raise ChoraError("json.number", f"{path} is not finite")
        return int(value) if value.is_integer() and abs(value) <= MAX_INT else value
    if isinstance(value, (list, tuple)):
        return [_plain(v, f"{path}[{i}]") for i, v in enumerate(value)]
    if isinstance(value, dict):
        for key in value:
            if not isinstance(key, str):
                raise ChoraError("json.key", f"{path} has a key that is not text")
        return {k: _plain(v, f"{path}.{k}") for k, v in value.items()}
    raise ChoraError("json.type", f"{path} must not be {type(value).__name__}")


def dumps(value: Any) -> str:
    return json.dumps(_plain(value, "$"), sort_keys=True, separators=(",", ":"), ensure_ascii=False, allow_nan=False)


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


def loads(raw: bytes | str) -> Any:
    """Strict parse, in the form that ``dumps`` writes."""
    try:
        return _plain(json.loads(raw, object_pairs_hook=_no_duplicates, parse_constant=_constant), "$")
    except ChoraError:
        raise
    except (ValueError, RecursionError) as exc:
        raise ChoraError("json.invalid", "not valid JSON") from exc
