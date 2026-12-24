"""The gate Praxis asks through its ``RemoteValidator``: may this change pass?

A receipt is believed only after its signature, its files and a second run of the sweep hold, and only if it
belongs to the file under review. The author of the change also chose the sweep, so a genuine receipt can still
prove nothing: the contract states the limits and how many runs it takes, and a looser sweep does not pass.
Worker pools and markets have a fixed sweep. For a board there is no receipt: the gate solves the heat itself.
"""

import base64
import binascii
import shutil
import tempfile
from pathlib import Path, PurePosixPath
from typing import Any

from chora import card, jobs, schema
from chora.bridges import audit_econ, morphe_thermal, praxis_queue
from chora.canonical import digest, dumps, loads, sha256
from chora.errors import ChoraError
from chora.files import read_document, read_json
from chora.keys import load_trusted
from chora.sweep import effective, verify_run
from chora.workspace import Workspace

QUARANTINE = ".praxis/quarantine"
LARGEST_REQUEST = 48 << 20  # Praxis sends at most 32 MiB of files, in base64
_UNSAFE = str.maketrans({c: "_" for c in '/\\:\0'})
# These say that there is no verdict, not that the change is bad.
_NO_VERDICT = ("limit.", "internal", "key.", "step.unavailable")


def _inside(path: str) -> PurePosixPath:
    out = PurePosixPath(path)
    if out.is_absolute() or ".." in out.parts or "\0" in path or out == PurePosixPath("."):
        raise ChoraError("request.invalid", "a file lies outside the change")
    return out


async def answer(ws: Workspace, raw: bytes, trusted: Path, timeout: float = jobs.TIMEOUT_S) -> dict[str, Any]:
    """The ``praxis.validation-result`` for a ``praxis.validation-request``. Raises when there is no verdict."""
    try:
        request = loads(raw)
    except RecursionError:
        raise ChoraError("request.invalid", "nested too deeply") from None
    schema.check("praxis.validation-request", request)
    parameters = request["check"]["parameters"]
    for name in ("subject", "run"):
        _inside(parameters.get(name, "none"))
    with tempfile.TemporaryDirectory(prefix="chora-gate-") as tmp:
        for file in request["files"]:
            target = Path(tmp) / _inside(file["path"])
            try:
                data = base64.b64decode(file["content_base64"], validate=True)
            except binascii.Error:
                raise ChoraError("request.invalid", "a file is not base64") from None
            if sha256(data) != file["sha256"]:
                raise ChoraError("request.invalid", "a file does not match its digest")
            try:
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open("xb") as f:
                    f.write(data)
            except OSError:
                raise ChoraError("request.invalid", "two files have the same path, or one is too long") from None
        attempt = request["attempt_id"].translate(_UNSAFE).lstrip(".")[:128] or "attempt"
        verdict = loads(await jobs.run(ws.root, "judge", {"folder": tmp, "parameters": parameters, "trusted": str(trusted), "attempt": attempt}, timeout))
    same = {k: request[k] for k in ("process_id", "attempt_id", "snapshot_id")} | {"check_id": request["check"]["check_id"]}
    return {"schema": "praxis.validation-result", "schema_version": 1, **same, **verdict}


def _looser(what: str) -> ChoraError:
    return ChoraError("receipt.looser", f"{what}, which is less than the contract asks")


def _within(name: str, side: str, given: float | None, asked: float) -> None:
    if given is None or (given > asked if side == "max" else given < asked):
        raise _looser(f"'{name}' has {side} {'none' if given is None else f'{given:g}'} instead of {asked:g}")


def _sweep(folder: Path, parameters: dict[str, Any], trusted: Path) -> dict[str, Any]:
    kind, subject, run = parameters["kind"], read_document(folder / parameters["subject"]), folder / parameters["run"]
    if not (run / "receipt.json").is_file():
        raise ChoraError("receipt.missing", "the change holds no receipt")
    expected = None  # the sweep that this kind must have
    if kind == "workers":
        schema.check("chora.workers-v1", subject)
        for name, most in parameters["limits"].items():
            _within(name, "max", subject["limits"].get(name), most)
        document, expected = praxis_queue.to_model(subject), praxis_queue.sweep_of()
    elif kind == "market":
        document, expected = audit_econ.to_model(subject), audit_econ.sweep_of(subject)
    else:
        document = subject
    receipt = read_json(run / "receipt.json")
    schema.check("chora.sim-receipt-v1", receipt)
    if receipt["model_sha256"] != digest(document):
        raise ChoraError("receipt.other_subject", f"the receipt is for another {kind}")
    if expected is not None and receipt["sweep_sha256"] != digest(expected):
        raise _looser("the receipt is for another sweep than the usual one")
    receipt = verify_run(run, load_trusted(trusted), replay=True)
    if expected is None:
        spec = read_json(run / "sweep.json")
        tested = {i["name"]: i for i in effective(document, spec)["invariants"]}
        for name, sides in parameters["limits"].items():
            for side, value in sides.items():
                _within(name, side, tested.get(name, {}).get(side), value)
        if receipt["runs"] < parameters["least_runs"]:
            raise _looser(f"there are {receipt['runs']} runs instead of {parameters['least_runs']}")
        if receipt["allowed_breach_share"] > parameters.get("allowed_breach_share", 0):
            raise _looser(f"a share of {receipt['allowed_breach_share']:g} of the runs may fail")
        for name, values in spec.get("grid", {}).items():
            if document["parameters"][name]["value"] not in values:
                raise _looser(f"no run has the model's own value of '{name}'")
    return receipt


def judge(ws: Workspace, folder: str, parameters: dict[str, Any], trusted: str, attempt: str) -> str:
    """Runs in a child process. ``folder`` holds the files of the change."""
    root, kind = Path(folder), parameters["kind"]
    solved = receipt = None
    try:
        if kind == "board":
            document = read_document(root / parameters["subject"])
            schema.check("chora.board-v1", document)
            for part, most in parameters["limits"].items():
                _within(part, "max", document["power"].get(part, {}).get("limit"), most)
            solved = morphe_thermal.check_file(root / parameters["subject"])
            approved, subject = solved.accepted, solved.report["board_sha256"]
        else:
            receipt = _sweep(root, parameters, Path(trusted))
            approved, subject = receipt["approved"], receipt["model_sha256"]
    except (ChoraError, OSError) as exc:
        if isinstance(exc, ChoraError) and exc.code.startswith(_NO_VERDICT):
            raise
        code, detail = (exc.code, exc.detail) if isinstance(exc, ChoraError) else ("receipt.artifact", "a file of the change is missing")
        kept = _quarantine(ws, attempt, {"error": code, "detail": detail})
        return dumps({"status": "fail", "reason": f"chora.{code}", "stdout": dumps({"detail": detail[:600], "quarantine": kept})})
    if approved:
        return dumps({"status": "pass", "reason": "chora.approved", "stdout": dumps({"subject_sha256": subject})})
    reason = "chora.not_approved"
    made = card.of_board(solved, document["cell"], reason) if solved else card.of_run(root / parameters["run"], kind, reason)
    kept = _quarantine(ws, attempt, {"failed": [s["label"] + ": " + s["value"] for s in made[0]["summary"]]}, made)
    return dumps({"status": "fail", "reason": reason, "stdout": dumps({"summary": made[0]["summary"][:8], "quarantine": kept})})


def _quarantine(ws: Workspace, attempt: str, why: dict[str, Any], made: Any = None) -> str:
    """Keeps the reason and the card for people to look at. A retry replaces the attempt's older ones."""
    target = ws.path(QUARANTINE) / attempt
    shutil.rmtree(target, ignore_errors=True)
    target.mkdir(parents=True)
    if made:
        card.write(made, target)
    (target / "reason.json").write_text(dumps(why), encoding="utf-8")
    return f"{QUARANTINE}/{attempt}"
