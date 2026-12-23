"""Files of one working folder, and the rule that no tool response exceeds 2 KiB.

Pictures and longer results go to ``.praxis/artifacts/<sha256>.<ext>``, the folder Praxis keeps out of
publication; a response then carries only an ``artifact://`` URI.
"""

import os
import tempfile
from pathlib import Path
from typing import Any

from chora.bundle import SceneBundle, read_file
from chora.canonical import digest, dumps, loads, sha256
from chora.errors import ChoraError
from chora.receipt import Run, load_run

LIMIT = 2048  # bytes; a response stays strictly below it
ARTIFACTS = ".praxis/artifacts"
MAX_FOLDERS = 1000  # that a search for a misnamed file looks into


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

    def file(self, relative: str) -> Path:
        """An existing file. For a wrong path, the error names files of the same name."""
        path = self.path(relative)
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
        raise ChoraError("file.missing", f"no file '{relative}' in the workspace{hint}")

    def artifact(self, data: bytes, ext: str) -> str:
        name = f"{sha256(data)}.{ext}"
        target = self.path(ARTIFACTS) / name
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=target.parent)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp, target)
        return f"artifact://{name}"

    def _find(self, kind: str, ident: str) -> Path:
        if not (8 <= len(ident) <= 64 and all(c in "0123456789abcdef" for c in ident)):
            raise ChoraError("workspace.id", f"a {kind} is named by at least 8 hex digits of its SHA-256")
        folder = self.path(f".chora/{kind}s")
        found = sorted(p.name for p in folder.glob(f"{ident}*")) if folder.is_dir() else []
        if not found and kind == "run" and any(self.path(".chora/scenes").glob(f"{ident}*")):
            raise ChoraError("workspace.id", "this is a scene; give the run that simulate_scenario returned for it")
        if len(found) != 1:
            raise ChoraError("workspace.id", f"{'no' if not found else 'more than one'} {kind} matches {ident}")
        return folder / found[0]

    def save_scene(self, bundle: SceneBundle) -> str:
        bundle.save(self.path(f".chora/scenes/{bundle.sha256}"))
        return bundle.sha256

    def scene(self, ident: str) -> SceneBundle:
        folder = self._find("scene", ident)
        bundle = SceneBundle.load(folder)
        if bundle.sha256 != folder.name:
            raise ChoraError("bundle.digest", "the stored scene was altered")
        return bundle

    def scenario(self, source: str | dict[str, Any]) -> dict[str, Any]:
        if isinstance(source, str):
            return loads(read_file(self.file(source)))
        if "schema" not in source:
            raise ChoraError("schema.invalid", 'scenario is the path of a file as plain text, such as "folder/scenario.json", or a complete chora.scenario-v1 object')
        return source

    def save_run(self, run: Run, evidence: Any = None) -> str:
        ident = digest(run.receipt)
        run.save(self.path(f".chora/runs/{ident}"), evidence)
        return ident

    def run(self, ident: str) -> Run:
        folder = self._find("run", ident)
        run = load_run(folder)
        if digest(run.receipt) != folder.name or digest(run.report) != run.receipt["report_sha256"]:
            raise ChoraError("bundle.digest", "the stored run was altered")
        return run

    def fit(self, answer: dict[str, Any], optional: tuple[str, ...] = ()) -> str:
        """The answer as JSON below the limit. Longer ones keep their verdict and point to a file."""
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
        keep = {k: answer[k] for k in ("ok", "approved", "next") if k in answer}
        return dumps(keep | {"full": full, "note": "the result was too long; read the file"})
