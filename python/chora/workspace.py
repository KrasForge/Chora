"""Files of one working folder, and the rule that no tool answer reaches 2 KiB.

Tables, pictures and long answers go to ``.praxis/artifacts/<sha256>.<ext>``, the folder that Praxis keeps out
of publication; an answer then carries only an ``artifact://`` URI. A finished sweep is ``run://<digest>``.
"""

import os
import re
import tempfile
from pathlib import Path
from typing import Any
from urllib.parse import parse_qsl

from chora.canonical import digest, dumps, sha256
from chora.errors import ChoraError
from chora.files import read_document, read_json

LIMIT = 2048  # bytes; an answer stays strictly below it
ARTIFACTS, RUNS = ".praxis/artifacts", ".chora/runs"
MAX_FOLDERS = 1000  # that a search for a misnamed file looks into
_ARTIFACT = re.compile(r"[0-9a-f]{64}\.[a-z]{1,8}")
_RUN = re.compile(r"[0-9a-f]{64}")


class Workspace:
    def __init__(self, root: Path):
        self.root = root.resolve(strict=True)

    def path(self, relative: str) -> Path:
        """A path inside the workspace, after following links."""
        try:
            path = (self.root / relative).resolve()
        except (OSError, ValueError, RuntimeError):
            raise ChoraError("workspace.path", "not a usable path") from None
        if not path.is_relative_to(self.root):
            raise ChoraError("workspace.outside", "the path leaves the workspace")
        return path

    def file(self, uri: str) -> Path:
        """An existing file, by path or ``artifact://`` URI. For a wrong path, the error names files of the same name."""
        if uri.startswith("artifact://"):
            name = uri.removeprefix("artifact://")
            if not _ARTIFACT.fullmatch(name):
                raise ChoraError("workspace.uri", "an artifact is named artifact://<sha256>.<ending>")
            path = self.path(f"{ARTIFACTS}/{name}")
            if not path.is_file():
                raise ChoraError("file.missing", "there is no such artifact")
            return path
        if "://" in uri:
            raise ChoraError("workspace.uri", "give a path in the workspace, an artifact:// or a run:// URI")
        path = self.path(uri)
        if path.is_file():
            return path
        found = []
        for n, (folder, folders, names) in enumerate(os.walk(self.root)):
            folders[:] = sorted(f for f in folders if not f.startswith("."))
            if path.name in names:
                found.append((Path(folder) / path.name).relative_to(self.root).as_posix())
            if n >= MAX_FOLDERS or len(found) == 3:
                break
        hint = "; there is " + " and ".join(f"'{f}'" for f in found) if found else ""
        raise ChoraError("file.missing", f"no file '{uri[:200]}' in the workspace{hint}")

    def document(self, source: str | dict[str, Any]) -> dict[str, Any]:
        return read_document(self.file(source)) if isinstance(source, str) else source

    def artifact(self, data: bytes, ending: str) -> str:
        name = f"{sha256(data)}.{ending}"
        target = self.path(ARTIFACTS) / name
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=target.parent)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp, target)
        return f"artifact://{name}"

    def save_run(self, run: Any) -> str:
        name = digest(run.receipt)
        run.save(self.path(f"{RUNS}/{name}"))
        return f"run://{name}"

    def run(self, uri: str) -> tuple[Path, dict[str, Any]]:
        """Folder and receipt of a sweep. The name is the receipt's digest, so an altered one is refused."""
        name = uri.removeprefix("run://")
        if not _RUN.fullmatch(name):
            raise ChoraError("workspace.uri", "a run is named run://<sha256>, as chora_run_sweep returned it")
        folder = self.path(f"{RUNS}/{name}")
        if not (folder / "receipt.json").is_file():
            raise ChoraError("file.missing", "there is no such run")
        receipt = read_json(folder / "receipt.json")
        if digest(receipt) != name:
            raise ChoraError("receipt.artifact", "the stored receipt was altered")
        return folder, receipt

    def fit(self, answer: dict[str, Any], optional: tuple[str, ...] = ()) -> str:
        """The answer as JSON below the limit. A longer one drops ``optional`` keys in order and points to a file with all of it."""
        text = dumps(answer)
        if len(text.encode()) < LIMIT:
            return text
        full = self.artifact(text.encode(), "json")
        short = dict(answer)
        for key in optional:
            short.pop(key, None)
            text = dumps(short | {"full": full})
            if len(text.encode()) < LIMIT:
                return text
        keep = {k: answer[k] for k in ("ok", "approved") if k in answer}
        return dumps(keep | {"full": full, "note": "the answer was too long; read the file"})


def split(uri: str) -> tuple[str, int | None, dict[str, float]]:
    """``model.json#seed=12&leverage=0.8`` as the file, the seed and the parameters."""
    base, _, fragment = uri.partition("#")
    seed, parameters = None, {}
    try:
        for name, value in parse_qsl(fragment, strict_parsing=True, max_num_fields=100) if fragment else []:
            if name == "seed":
                seed = int(value)
                if not 0 <= seed < 1 << 53:
                    raise ValueError
            else:
                parameters[name] = float(value)
    except ValueError:
        raise ChoraError("workspace.uri", "after # come seed=<whole number> and parameters, as in #seed=12&leverage=0.8") from None
    return base, seed, parameters
