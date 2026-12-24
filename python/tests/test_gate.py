"""The gate for Praxis: only a genuine, approved receipt for this very change passes, and only at the contract's limits."""

import base64
import json
import shutil
from pathlib import Path

import anyio
import pytest

from chora import gate, keys, model, schema, step
from chora.bridges import audit_econ, praxis_queue
from chora.canonical import dumps, sha256
from chora.errors import ChoraError
from chora.sweep import run_sweep
from chora.workspace import Workspace

EXAMPLES = Path(__file__).parents[2] / "examples"
TANK = {
    "schema": "chora.model-v2", "name": "Tank", "dt": 1, "ticks": 60,
    "parameters": {"leak": {"value": 0.1, "unit": "1/s"}},
    "stocks": {"water": {"initial": 10}},
    "flows": {"out": {"from": "water", "to": "outside", "rate": "leak*water"}, "in": {"from": "outside", "to": "water", "rate": "1[1/s]"}},
    "invariants": [{"name": "not full", "value": "water", "max": 11}, {"name": "not empty", "value": "water", "min": 1}],
}
FULL = {**TANK, "parameters": {"leak": {"value": 0.05, "unit": "1/s"}}}
SPEC = {"schema": "chora.sweep-v2", "seeds": {"count": 20}}
MODEL = {"kind": "model", "subject": "design/tank.json", "run": "design/run", "limits": {"not full": {"max": 11}, "not empty": {"min": 1}}, "least_runs": 20}


@pytest.fixture(scope="module")
def signer(tmp_path_factory):
    folder = tmp_path_factory.mktemp("keys")
    entry = keys.new_key(folder / "key.pem")
    (folder / "trusted.json").write_text(json.dumps({"schema": "chora.trusted-keys-v1", "keys": [entry]}))
    return keys.load_key(folder / "key.pem"), folder / "trusted.json"


def files_of(run, folder, subject, at="design/tank.json"):
    shutil.rmtree(folder, ignore_errors=True)
    run.save(folder)
    return {at: dumps(subject).encode()} | {f"design/run/{p.name}": p.read_bytes() for p in folder.iterdir()}


def ask(tmp_path, trusted, contents, parameters=MODEL, **wrong):
    (tmp_path / "ws").mkdir(exist_ok=True)
    listed = [{"path": p, "sha256": sha256(d), "content_base64": base64.b64encode(d).decode()} for p, d in contents.items()]
    request = {"schema": "praxis.validation-request", "schema_version": 1, "process_id": "p", "attempt_id": "a/../1", "snapshot_id": "s", "check": {"check_id": "twin", "parameters": parameters}, "files": listed} | wrong
    out = anyio.run(gate.answer, Workspace(tmp_path / "ws"), json.dumps(request).encode(), trusted)
    assert (out["process_id"], out["attempt_id"], out["snapshot_id"], out["check_id"]) == ("p", "a/../1", "s", "twin")
    return out


def card_in(tmp_path, answer):
    folder = tmp_path / "ws" / json.loads(answer["stdout"])["quarantine"]
    card = json.loads((folder / "card.json").read_text())
    schema.check("chora.sim-card-v1", card)
    for name, ending in ((card["picture"], "png"), (card["frame"], "viewport")):
        assert name is None or sha256((folder / f"{name}.{ending}").read_bytes()) == name
    return card


def test_a_model_passes_or_leaves_a_card_that_can_be_rewound(tmp_path, signer):
    key, trusted = signer
    passed = ask(tmp_path, trusted, files_of(run_sweep(TANK, SPEC, key), tmp_path / "r", TANK))
    assert passed["status"] == "pass" and not (tmp_path / "ws/.praxis").exists()

    failed = ask(tmp_path, trusted, files_of(run_sweep(FULL, SPEC, key), tmp_path / "r", FULL))
    assert (failed["status"], failed["reason"]) == ("fail", "chora.not_approved")
    card = card_in(tmp_path, failed)
    run = card["run"]
    again = model.session(run["model"], seed=run["seed"], parameters=run["parameters"])
    again.forward(run["tick"])
    assert again.state_sha256 == run["state_sha256"] and card["summary"][1]["value"] == "'not full' does not hold"
    again.rewind(run["window_start"])
    assert again.value("water") <= 11


def test_numbers_that_cannot_be_trusted_do_not_pass_either(tmp_path, signer):
    key, trusted = signer
    wild = {**TANK, "stocks": {"water": {"initial": 1e300}}, "flows": {"in": {"from": "outside", "to": "water", "rate": "water*water*1[1/s]"}}, "parameters": {}, "invariants": [{"name": "not empty", "value": "water", "min": 1}]}
    out = ask(tmp_path, trusted, files_of(run_sweep(wild, SPEC, key), tmp_path / "r", wild), MODEL | {"limits": {"not empty": {"min": 1}}})
    assert out["reason"] == "chora.not_approved" and card_in(tmp_path, out)["run"]["tick"] < 5


def test_missing_forged_and_foreign_receipts_fail(tmp_path, signer):
    key, trusted = signer
    good = files_of(run_sweep(TANK, SPEC, key), tmp_path / "r", TANK)

    def reason(files, parameters=MODEL):
        out = ask(tmp_path, trusted, files, parameters)
        assert out["status"] == "fail"
        return out["reason"]

    assert reason({k: v for k, v in good.items() if "receipt" not in k}) == "chora.receipt.missing"
    assert reason({k: v for k, v in good.items() if "results" not in k}).startswith("chora.")
    assert reason({k: v for k, v in good.items() if "run/" in k}).startswith("chora.")
    assert reason(good | {"design/tank.json": dumps(FULL).encode()}) == "chora.receipt.other_subject"
    assert reason(files_of(run_sweep(TANK, SPEC), tmp_path / "r", TANK)) == "chora.receipt.unsigned"
    assert reason(files_of(run_sweep(TANK, SPEC, keys.Ed25519PrivateKey.generate()), tmp_path / "r", TANK)) == "chora.receipt.untrusted"
    bad = files_of(run_sweep(FULL, SPEC, key), tmp_path / "r", FULL)
    receipt = json.loads(bad["design/run/receipt.json"])
    forged = receipt | {"approved": True, "breaches": 0, "finding": None, "trace": None}
    assert reason(bad | {"design/run/receipt.json": dumps(forged).encode()}) == "chora.receipt.signature"
    # Signed by a trusted key, but no engine gives this result.
    lie = keys.sign({k: v for k, v in forged.items() if k != "signature"}, key)
    assert reason(bad | {"design/run/receipt.json": dumps(lie).encode()}) == "chora.replay.differs"


def test_a_genuine_receipt_for_a_looser_sweep_fails(tmp_path, signer):
    key, trusted = signer

    def looser(document, spec, **contract):
        out = ask(tmp_path, trusted, files_of(run_sweep(document, spec, key), tmp_path / "r", document), MODEL | contract)
        return out["status"] == "fail" and out["reason"] == "chora.receipt.looser"

    assert looser(TANK, SPEC, least_runs=21)
    assert looser(FULL, SPEC | {"allowed_breach_share": 1})
    assert looser(FULL, SPEC | {"invariants": {"not empty": {}}})
    assert looser(FULL, SPEC | {"invariants": {"not full": {"max": 99}, "not empty": {}}})
    assert looser(FULL, SPEC | {"grid": {"leak": [0.1, 0.11]}})
    assert looser({**FULL, "invariants": [{"name": "not empty", "value": "water", "min": 1}]}, SPEC)


def test_worker_settings(tmp_path, signer):
    key, trusted = signer
    contract = {"kind": "workers", "subject": "design/workers.json", "run": "design/run", "limits": {"oom_kills": 2, "retry_share": 0.5, "stall_seconds": 600}}
    pool = json.loads((EXAMPLES / "workers/metron_compact.json").read_text())

    def answer(document, asked=contract, runs=praxis_queue.RUNS):
        _, run = praxis_queue.predict(document, key, runs)
        return ask(tmp_path, trusted, files_of(run, tmp_path / "r", document, "design/workers.json"), asked)

    assert answer(pool)["status"] == "pass"
    crowded = answer({**pool, "workers": 2})
    assert crowded["reason"] == "chora.not_approved"
    assert any("no OOM cascade" in s["value"] for s in card_in(tmp_path, crowded)["summary"])
    assert answer({**pool, "workers": 2, "limits": pool["limits"] | {"oom_kills": 10**6}})["reason"] == "chora.receipt.looser"
    assert answer(pool, runs=10)["reason"] == "chora.receipt.looser"


def test_markets(tmp_path, signer):
    key, trusted = signer
    contract = {"kind": "market", "subject": "design/market.json", "run": "design/run"}
    for name, status in (("fixed_vault", "pass"), ("lagging_vault", "fail")):
        market = json.loads((EXAMPLES / f"markets/{name}.json").read_text())
        audit_econ.hunt(market, tmp_path / name, key=key)
        files = {"design/market.json": dumps(market).encode()} | {f"design/run/{p.name}": p.read_bytes() for p in (tmp_path / name / "run").iterdir()}
        out = ask(tmp_path, trusted, files, contract)
        assert out["status"] == status, out
    assert card_in(tmp_path, out)["kind"] == "market"


def test_a_board_is_solved_by_the_gate(tmp_path, signer):
    try:
        step.solids((EXAMPLES / "boards/two_chips.step").read_bytes())
    except ChoraError as exc:
        pytest.skip(exc.detail)
    board, solid = (EXAMPLES / "boards/two_chips.toml").read_text(), (EXAMPLES / "boards/two_chips.step").read_bytes()
    contract = {"kind": "board", "subject": "pcb/board.toml", "limits": {"U1": 85, "U3": 85}}

    def answer(text):
        return ask(tmp_path, signer[1], {"pcb/board.toml": text.encode(), "pcb/two_chips.step": solid}, contract)

    assert answer(board)["status"] == "pass"
    hot = card_in(tmp_path, answer(board.replace("watts = 1.2", "watts = 1.5")))
    assert hot["frame"] and any("limit 85 °C" in s["value"] for s in hot["summary"])
    runaway = answer(board.replace("watts = 1.2", "watts = 4"))
    assert runaway["reason"] == "chora.not_approved"
    card = card_in(tmp_path, runaway)
    assert card["frame"] is None and card["summary"][0]["value"] == "THERMAL_RUNAWAY" and "no steady temperature" in card["summary"][1]["value"]
    assert answer(board.replace("limit = 85", "limit = 400"))["reason"] == "chora.receipt.looser"


def test_requests_that_are_no_question_get_no_verdict(tmp_path, signer):
    good = {"design/tank.json": dumps(TANK).encode()}
    for files, wrong in (({"../x": b""}, {}), (good, {"schema_version": 2}), (good, {"files": [{"path": "a", "sha256": "0" * 64, "content_base64": ""}]}), (good, {"check": {"check_id": "twin", "parameters": {"kind": "model", "subject": "a", "run": "b"}}})):
        with pytest.raises(ChoraError, match=r"request|schema|document"):
            ask(tmp_path, signer[1], files, **wrong)


def test_the_route_answers_only_the_praxis_host(tmp_path, signer):
    import urllib.error
    import urllib.request

    from test_mcp import start

    key, trusted = signer
    tokens = tmp_path / "tokens.json"
    tokens.write_text(json.dumps({"h" * 32: {"client_id": "praxis", "scopes": ["chora:validate"]}, "u" * 32: {"client_id": "techne", "scopes": ["chora:use"]}}))
    tokens.chmod(0o600)
    (tmp_path / "ws").mkdir()
    process, port = start(tmp_path / "ws", "--tokens", str(tokens), "--trusted", str(trusted))
    files = files_of(run_sweep(TANK, SPEC, key), tmp_path / "r", TANK)
    listed = [{"path": p, "sha256": sha256(d), "content_base64": base64.b64encode(d).decode()} for p, d in files.items()]
    request = {"schema": "praxis.validation-request", "schema_version": 1, "process_id": "p", "attempt_id": "1", "snapshot_id": "s", "check": {"check_id": "twin", "parameters": MODEL}, "files": listed}

    def post(token, body, path="/v1/validate"):
        asked = urllib.request.Request(f"http://127.0.0.1:{port}{path}", dumps(body).encode(), {"Authorization": f"Bearer {token}", "Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(asked, timeout=60) as got:  # noqa: S310
                return got.status, json.load(got)
        except urllib.error.HTTPError as exc:
            return exc.code, None

    try:
        status, answer = post("h" * 32, request)
        assert status == 200 and answer["status"] == "pass"
        assert [post(t, request)[0] for t in ("u" * 32, "x" * 32)] == [403, 401] and post("h" * 32, {}, "/mcp")[0] == 403
        assert post("h" * 32, {"schema": "no"})[0] == 422
    finally:
        process.terminate()
        process.wait(10)
