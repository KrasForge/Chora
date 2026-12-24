"""Reading documents with a size limit."""

import tomllib
from pathlib import Path
from typing import Any

from chora.canonical import _plain, loads
from chora.errors import ChoraError

MAX_DOCUMENT = 4 << 20


def read_bytes(path: Path, limit: int = MAX_DOCUMENT) -> bytes:
    try:
        with path.open("rb") as f:
            data = f.read(limit + 1)
    except FileNotFoundError:
        raise ChoraError("file.missing", f"no file {path.name}") from None
    except OSError as exc:
        raise ChoraError("file.unreadable", f"{path.name}: {exc.strerror}") from None
    if len(data) > limit:
        raise ChoraError("file.size", f"{path.name} is larger than {limit} bytes")
    return data


def read_json(path: Path) -> Any:
    return loads(read_bytes(path))


def read_document(path: Path) -> dict[str, Any]:
    """A model or sweep in JSON, or in TOML for those written by hand. Both give the same digest."""
    if path.suffix == ".toml":
        try:
            value = _plain(tomllib.loads(read_bytes(path).decode()), "$")
        except (tomllib.TOMLDecodeError, UnicodeDecodeError, RecursionError) as exc:
            raise ChoraError("toml.invalid", f"{path.name}: {str(exc)[:200]}") from None
    else:
        value = read_json(path)
    if not isinstance(value, dict):
        raise ChoraError("json.type", f"{path.name} does not hold an object")
    return value
