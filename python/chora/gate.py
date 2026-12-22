"""The gate Praxis asks through its ``RemoteValidator``: may this layout pass?

It never trusts an ``approved`` field on its own. It verifies the signature and every artifact, runs the
checks again, and requires the scene and scenario in the receipt to be the ones under review.
"""

import base64
import binascii
import shutil
import tempfile
from pathlib import Path, PurePosixPath
from typing import Any

from chora import jobs, schema
from chora.bundle import read_file
from chora.canonical import digest, dumps, loads, sha256
from chora.errors import ChoraError
from chora.receipt import load_trusted, verify_run
from chora.workspace import Workspace

QUARANTINE = ".praxis/quarantine"
LARGEST_REQUEST = 48 << 20  # Praxis sends at most 32 MiB of files, in base64
_UNSAFE = str.maketrans({c: "_" for c in '/\\:\0'})


def answer(ws: Workspace, raw: bytes, trusted: Path, timeout: float = jobs.TIMEOUT_S) -> dict[str, Any]:
    """The ``praxis.validation-result`` for a ``praxis.validation-request``. Raises when there is no verdict."""
    try:
        request = loads(raw)
    except RecursionError:
        raise ChoraError("request.invalid", "nested too deeply") from None
    schema.check("praxis.validation-request", request)
    parameters, folder = request["check"]["parameters"], PurePosixPath(request["check"]["parameters"]["run"])
    wanted = {parameters["scene"]: "scene.json", parameters["scenario"]: "scenario.json"}
    if len(wanted) != 2 or folder.is_absolute() or ".." in folder.parts:
        raise ChoraError("request.invalid", "scene and scenario are two files, run is a folder of the change")
    with tempfile.TemporaryDirectory(prefix="chora-gate-") as tmp:
        for file in request["files"]:
            path = PurePosixPath(file["path"])
            if path.is_absolute() or ".." in path.parts or "\0" in file["path"]:
                raise ChoraError("request.invalid", "a file lies outside the change")
            targets = [wanted[file["path"]]] if file["path"] in wanted else []
            if path.is_relative_to(folder) and path != folder:
                targets.append(str("run" / path.relative_to(folder)))
            if not targets:
                continue
            try:
                data = base64.b64decode(file["content_base64"], validate=True)
            except binascii.Error:
                raise ChoraError("request.invalid", "a file is not base64") from None
            if sha256(data) != file["sha256"]:
                raise ChoraError("request.invalid", "a file does not match its digest")
            for name in targets:
                target = Path(tmp) / name
                try:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with target.open("xb") as f:
                        f.write(data)
                except OSError:
                    raise ChoraError("request.invalid", "two files have the same path, or one is too long") from None
        attempt = request["attempt_id"].translate(_UNSAFE).lstrip(".")[:128] or "attempt"
        verdict = loads(jobs.run(ws.root, "judge", {"folder": tmp, "trusted": str(trusted), "attempt": attempt}, timeout))
    same = {k: request[k] for k in ("process_id", "attempt_id", "snapshot_id")} | {"check_id": request["check"]["check_id"]}
    return {"schema": "praxis.validation-result", "schema_version": 1, **same, **verdict}


def judge(ws: Workspace, folder: str, trusted: str, attempt: str) -> str:
    """Runs in a child process. ``folder`` holds scene.json and scenario.json under review, and run/."""
    root, keys = Path(folder), load_trusted(Path(trusted))
    try:
        if not (root / "run/receipt.json").is_file():
            raise ChoraError("receipt.missing", "the change holds no receipt")
        receipt = verify_run(root / "run", keys, replay=True)
        for name in ("scene", "scenario"):
            path = root / f"{name}.json"
            if not path.is_file() or digest(loads(read_file(path))) != receipt[f"{name}_sha256"]:
                raise ChoraError("receipt.other_layout", f"the receipt is for another {name}")
    except (ChoraError, OSError) as exc:
        code, detail = (exc.code, exc.detail) if isinstance(exc, ChoraError) else ("receipt.artifact", "a file of the run is missing")
        kept = _quarantine(ws, root / "run", attempt, {"error": code, "detail": detail})
        return dumps({"status": "fail", "reason": f"chora.{code}", "stdout": dumps({"detail": detail[:600], "quarantine": kept})})
    if receipt["approved"]:
        return dumps({"status": "pass", "reason": "chora.approved", "stdout": dumps({"scene_sha256": receipt["scene_sha256"]})})
    failed = [{k: p[k] for k in ("name", "measured", "limit", "unit")} | {"ids": p["ids"][:4], "reason": p["reason"][:120]} for p in receipt["predicates"] if p["status"] != "pass"]
    kept = _quarantine(ws, root / "run", attempt, {"failed": [p["name"] for p in failed]})
    return dumps({"status": "fail", "reason": "chora.not_approved", "stdout": dumps({"failed": failed, "quarantine": kept})})


def _quarantine(ws: Workspace, run: Path, attempt: str, why: dict[str, Any]) -> str:
    """Keeps the receipt and its pictures for people to look at. A retry replaces the attempt's older ones."""
    target = ws.path(QUARANTINE) / attempt
    shutil.rmtree(target, ignore_errors=True)
    target.mkdir(parents=True)
    for name in ("receipt.json", "report.json"):
        if (run / name).is_file():
            shutil.copyfile(run / name, target / name)
    if (run / "renders").is_dir():
        shutil.copytree(run / "renders", target / "renders")
    (target / "reason.json").write_text(dumps(why), encoding="utf-8")
    return f"{QUARANTINE}/{attempt}"
