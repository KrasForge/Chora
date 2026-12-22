"""The Praxis gate. Needs Praxis on the path: PYTHONPATH=<Praxis>/src."""

import asyncio
import json

import pytest
from conftest import scenario
from test_receipt import build_hall, keys, render  # noqa: F401

pytest.importorskip("praxis.validators.protocol")

from chora.canonical import dumps
from chora.integrations.praxis import ChoraReceiptValidator
from chora.receipt import run_checks
from praxis.kernel.contracts import Check
from praxis.validators.protocol import CheckStatus, ValidationInput, Validator


def attempt(folder, layout, receipt_for, key, render):  # noqa: F811
    run_checks(receipt_for, scenario(), key=key, render=render).save(folder)
    files = {f"run/{p.relative_to(folder).as_posix()}": p.read_bytes() for p in folder.rglob("*") if p.is_file()}
    files |= {"layout/scene.json": layout.scene_json.encode(), "layout/scenario.json": dumps(scenario()).encode()}
    return ValidationInput("p-1", "a/../1", "s-1", tuple(files.items()))


CHECK = Check("spatial", "chora", True, {"scene": "layout/scene.json", "scenario": "layout/scenario.json", "run": "run"})


def outcome(validator, source, check=CHECK):
    return asyncio.run(validator.validate(source, check))


def test_gate(tmp_path, keys, render):  # noqa: F811
    key, trusted = keys
    good, bad = build_hall(), build_hall(3.4)
    gate = ChoraReceiptValidator(tmp_path / "ws", trusted)
    assert isinstance(gate, Validator)
    assert outcome(gate, attempt(tmp_path / "1", good, good, key, render)).status is CheckStatus.PASS
    assert not (tmp_path / "ws/.praxis/quarantine").exists()

    refused = outcome(gate, attempt(tmp_path / "2", bad, bad, key, render))
    assert refused.status is CheckStatus.FAIL and refused.reason == "chora.not_approved"
    (kept,) = (tmp_path / "ws/.praxis/quarantine").iterdir()
    assert json.loads((kept / "receipt.json").read_text())["approved"] is False
    assert json.loads((kept / "reason.json").read_text()) == {"failed": ["min_clearance"]}
    if render:
        assert len(list((kept / "renders").glob("*.png"))) == 3

    borrowed = outcome(gate, attempt(tmp_path / "3", bad, good, key, render))  # a good receipt for another scene
    assert borrowed.status is CheckStatus.FAIL and borrowed.reason == "receipt.other_layout"


def test_faults_never_pass(tmp_path, keys):  # noqa: F811
    key, trusted = keys
    source = attempt(tmp_path / "1", build_hall(), build_hall(), key, False)

    async def slow(*_):
        await asyncio.sleep(5)

    async def refused(*_):
        raise ConnectionRefusedError

    async def odd(*_):
        return {"../escape": b""}

    async def junk(*_):
        return {"receipt.json": b"{"}

    for fetch, status in ((slow, CheckStatus.UNAVAILABLE), (refused, CheckStatus.UNAVAILABLE), (odd, CheckStatus.ERROR), (junk, CheckStatus.FAIL)):
        assert outcome(ChoraReceiptValidator(tmp_path / "ws", trusted, fetch=fetch, timeout=0.2), source).status is status
    gate = ChoraReceiptValidator(tmp_path / "ws", trusted)
    assert outcome(gate, ValidationInput("p", "a", "s", ())).status is CheckStatus.ERROR
    assert outcome(gate, source, Check("spatial", "chora", True, CHECK.parameters | {"run": "elsewhere"})).status is CheckStatus.UNAVAILABLE
