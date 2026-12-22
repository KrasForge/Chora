"""Chora as a Praxis validator (protocol version 1).

Praxis has no ``RemoteValidator``, so this implements its ``Validator`` protocol. It never trusts an
``approved`` field on its own: it verifies the signature and every artifact, and requires the scene in
the receipt to be the scene among the files under review. Whatever goes wrong, the check does not pass.
"""

import asyncio
import json
import shutil
import tempfile
from collections.abc import Awaitable, Callable
from pathlib import Path, PurePosixPath
from typing import Any

from praxis.kernel.contracts import Check
from praxis.validators.protocol import CheckResult, CheckStatus, ValidationInput

from chora.canonical import digest, loads
from chora.errors import ChoraError
from chora.receipt import load_trusted, verify_run

QUARANTINE = ".praxis/quarantine"
_UNSAFE = str.maketrans({c: "_" for c in '/\\:\0'})

# Fetches a run for the layout under review: receives the files, returns {relative path: bytes}.
Fetch = Callable[[ValidationInput, dict[str, Any]], Awaitable[dict[str, bytes]]]


class ChoraReceiptValidator:
    """Check parameters: ``scene`` and ``scenario`` (paths in the change), and ``run`` (folder in the
    change that holds the receipt) unless a ``fetch`` function gets the run from elsewhere."""

    protocol_version = 1

    def __init__(self, workspace: Path, trusted_keys: Path, *, fetch: Fetch | None = None, timeout: float = 60.0, replay: bool = True):
        self.workspace, self.trusted_keys = workspace, trusted_keys
        self.fetch, self.timeout, self.replay = fetch, timeout, replay

    async def validate(self, source: ValidationInput, check: Check) -> CheckResult:
        try:
            async with asyncio.timeout(self.timeout):
                return await self._validate(source, check)
        except TimeoutError:
            return CheckResult(check.check_id, CheckStatus.UNAVAILABLE, "chora.timeout")
        except OSError as exc:
            return CheckResult(check.check_id, CheckStatus.UNAVAILABLE, "chora.unreachable", stderr=type(exc).__name__)
        except Exception as exc:
            return CheckResult(check.check_id, CheckStatus.ERROR, "chora.internal", stderr=type(exc).__name__)

    async def _validate(self, source: ValidationInput, check: Check) -> CheckResult:
        files = dict(source.files)
        with tempfile.TemporaryDirectory(prefix="chora-praxis-") as tmp:
            run = Path(tmp) / "run"
            try:
                scene, scenario = (loads(files[check.parameters[k]]) for k in ("scene", "scenario"))
            except (KeyError, TypeError, ChoraError):
                return CheckResult(check.check_id, CheckStatus.ERROR, "chora.layout_missing")
            if self.fetch:
                found = await self.fetch(source, check.parameters)
            else:
                prefix = str(check.parameters.get("run", "")).rstrip("/") + "/"
                found = {p[len(prefix) :]: data for p, data in files.items() if p.startswith(prefix)}
            for name, data in found.items():
                rel = PurePosixPath(name)
                if rel.is_absolute() or ".." in rel.parts:
                    return CheckResult(check.check_id, CheckStatus.ERROR, "chora.run_path")
                (run / rel).parent.mkdir(parents=True, exist_ok=True)
                (run / rel).write_bytes(data)
            if not (run / "receipt.json").is_file():
                return CheckResult(check.check_id, CheckStatus.UNAVAILABLE, "chora.receipt_missing")
            try:
                receipt = await asyncio.to_thread(lambda: verify_run(run, load_trusted(self.trusted_keys), replay=self.replay))
                if receipt["scene_sha256"] != digest(scene) or receipt["scenario_sha256"] != digest(scenario):
                    raise ChoraError("receipt.other_layout", "the receipt is for another scene or scenario")
            except ChoraError as exc:
                self._quarantine(run, source, {"error": exc.code, "detail": exc.detail})
                return CheckResult(check.check_id, CheckStatus.FAIL, exc.code, stderr=exc.detail)
            if not receipt["approved"]:
                failed = [p for p in receipt["predicates"] if p["status"] != "pass"]
                kept = self._quarantine(run, source, {"failed": [p["name"] for p in failed]})
                detail = json.dumps({"failed": [{k: p[k] for k in ("name", "measured", "limit", "unit", "ids", "reason")} for p in failed], "quarantine": kept})
                return CheckResult(check.check_id, CheckStatus.FAIL, "chora.not_approved", stdout=detail)
        return CheckResult(check.check_id, CheckStatus.PASS, "chora.approved", stdout=json.dumps({"scene_sha256": receipt["scene_sha256"]}))

    def _quarantine(self, run: Path, source: ValidationInput, why: dict[str, Any]) -> str:
        """Keeps the receipt and its renders for people to look at."""
        name = f"{QUARANTINE}/{source.attempt_id.translate(_UNSAFE).lstrip('.') or 'attempt'}"
        target = self.workspace / name
        target.mkdir(parents=True, exist_ok=True)
        for path in ("receipt.json", "report.json"):
            if (run / path).is_file():
                shutil.copyfile(run / path, target / path)
        if (run / "renders").is_dir():
            shutil.copytree(run / "renders", target / "renders", dirs_exist_ok=True)
        (target / "reason.json").write_text(json.dumps(why), encoding="utf-8")
        return name
