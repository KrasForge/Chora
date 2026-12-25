"""Sabotage and rotation tests for multi-key ``chora.trusted-keys-v1`` rings with ``retired_valid_until`` (OIKOS-205)."""

import base64
import json
from datetime import UTC, datetime, timedelta, timezone
from pathlib import Path

import anyio
import pytest

from chora import cli, gate, keys, sweep
from chora.canonical import dumps, sha256
from chora.errors import ChoraError
from chora.workspace import Workspace

TANK = {
    "schema": "chora.model-v2",
    "name": "Tank",
    "dt": 1,
    "ticks": 60,
    "parameters": {"leak": {"value": 0.1, "unit": "1/s"}},
    "stocks": {"water": {"initial": 10}},
    "flows": {
        "out": {"from": "water", "to": "outside", "rate": "leak*water"},
        "in": {"from": "outside", "to": "water", "rate": "1[1/s]"},
    },
    "invariants": [
        {"name": "not full", "value": "water", "max": 11},
        {"name": "not empty", "value": "water", "min": 1},
    ],
}
SPEC = {"schema": "chora.sweep-v2", "seeds": {"count": 10}}
MODEL_CONTRACT = {
    "kind": "model",
    "subject": "design/tank.json",
    "run": "design/run",
    "limits": {"not full": {"max": 11}, "not empty": {"min": 1}},
    "least_runs": 10,
}
CUTOFF = "2026-06-15T12:00:00Z"


def _legacy_sign(body: dict, key: keys.Ed25519PrivateKey) -> dict:
    """Signs a receipt in the pre-OIKOS-205 format (no signature.signed_at)."""
    value = base64.b64encode(key.sign(dumps(body).encode())).decode()
    return body | {"signature": {"alg": "ed25519", "key_id": keys.public_entry(key)["key_id"], "value": value}}


def _write_ring(path: Path, entries: list[dict]) -> Path:
    path.write_text(json.dumps({"schema": "chora.trusted-keys-v1", "keys": entries}), encoding="utf-8")
    return path


def test_backward_compatibility_without_retired_valid_until(tmp_path):
    entry = keys.new_key(tmp_path / "active.pem")
    active = keys.load_key(tmp_path / "active.pem")
    ring_path = _write_ring(tmp_path / "trusted.json", [entry])
    trusted = keys.load_trusted(ring_path)

    # Legacy receipt (no signed_at) verifies cleanly against an active key.
    legacy = _legacy_sign({"schema": "chora.sim-receipt-v1", "approved": True}, active)
    keys.check_signature(legacy, trusted)

    # Timestamped receipt verifies cleanly against an active key without retired_valid_until.
    modern = keys.sign({"schema": "chora.sim-receipt-v1", "approved": True}, active, signed_at="2026-12-25T00:00:00Z")
    keys.check_signature(modern, trusted)

    # Legacy dict[str, Ed25519PublicKey] mapping remains accepted by check_signature.
    bare_map = {entry["key_id"]: active.public_key()}
    keys.check_signature(legacy, bare_map)
    keys.check_signature(modern, bare_map)


def test_key_rotation_ring_boundary_and_nanosecond_precision(tmp_path):
    old_entry = keys.new_key(tmp_path / "old.pem") | {"comment": "rotated out", "retired_valid_until": CUTOFF}
    new_entry = keys.new_key(tmp_path / "new.pem") | {"comment": "active"}
    old_key, new_key = keys.load_key(tmp_path / "old.pem"), keys.load_key(tmp_path / "new.pem")
    trusted = keys.load_trusted(_write_ring(tmp_path / "trusted.json", [old_entry, new_entry]))

    body = {"schema": "chora.sim-receipt-v1", "approved": True}

    # Historical receipts signed before or exactly at retired_valid_until verify cleanly.
    for valid_stamp in (
        "2026-06-15T11:59:59Z",
        "2026-06-15T11:59:59.999999999Z",
        "2026-06-15T12:00:00Z",
        "2026-06-15T12:00:00+00:00",
        "2026-06-15T12:00:00.000000000Z",
    ):
        keys.check_signature(keys.sign(body, old_key, signed_at=valid_stamp), trusted)

    # New receipts signed after retired_valid_until (even by 1 nanosecond) are refused.
    for expired_stamp in (
        "2026-06-15T12:00:00.000000001Z",
        "2026-06-15T12:00:00.000001Z",
        "2026-06-15T12:00:01Z",
        "2026-06-15T12:00:01+00:00",
        "2027-01-01T00:00:00Z",
    ):
        with pytest.raises(ChoraError) as exc:
            keys.check_signature(keys.sign(body, old_key, signed_at=expired_stamp), trusted)
        assert exc.value.code == "receipt.retired"

    # New active key verifies cleanly after the old key's retirement cutoff.
    keys.check_signature(keys.sign(body, new_key, signed_at="2026-06-15T12:00:01Z"), trusted)
    keys.check_signature(keys.sign(body, new_key, signed_at=datetime(2027, 1, 1, tzinfo=UTC)), trusted)


def test_sabotage_backdating_stripping_and_legacy_replay_fail_closed(tmp_path):
    old_entry = keys.new_key(tmp_path / "old.pem") | {"retired_valid_until": CUTOFF}
    old_key = keys.load_key(tmp_path / "old.pem")
    trusted = keys.load_trusted(_write_ring(tmp_path / "trusted.json", [old_entry]))
    body = {"schema": "chora.sim-receipt-v1", "approved": True}

    # Sabotage 1: Backdate signed_at on a post-retirement receipt without re-signing -> signature mismatch.
    post_retired = keys.sign(body, old_key, signed_at="2026-06-15T12:00:05Z")
    backdated = post_retired | {"signature": post_retired["signature"] | {"signed_at": "2026-06-15T11:59:59Z"}}
    with pytest.raises(ChoraError) as exc:
        keys.check_signature(backdated, trusted)
    assert exc.value.code == "receipt.signature"

    # Sabotage 2: Strip signed_at from a timestamped receipt -> signature mismatch.
    stripped_sig = {k: v for k, v in post_retired["signature"].items() if k != "signed_at"}
    with pytest.raises(ChoraError) as exc:
        keys.check_signature(post_retired | {"signature": stripped_sig}, trusted)
    assert exc.value.code == "receipt.signature"

    # Sabotage 3: Present a legacy receipt (without signed_at) for a retired key -> fail closed.
    legacy = _legacy_sign(body, old_key)
    with pytest.raises(ChoraError) as exc:
        keys.check_signature(legacy, trusted)
    assert exc.value.code == "receipt.retired"

    # Sabotage 4: Attach a forged pre-cutoff signed_at to a legacy receipt -> signature mismatch.
    forged_legacy = legacy | {"signature": legacy["signature"] | {"signed_at": "2026-06-15T11:00:00Z"}}
    with pytest.raises(ChoraError) as exc:
        keys.check_signature(forged_legacy, trusted)
    assert exc.value.code == "receipt.signature"


@pytest.mark.parametrize(
    ("bad_timestamp", "expected_code"),
    [
        ("2026-06-15T12:00:00", "schema.invalid"),  # naive timestamp
        ("2026-06-15T12:00:00+02:00", "schema.invalid"),  # non-UTC offset
        ("2026-06-15 12:00:00Z", "schema.invalid"),  # missing T separator
        ("", "schema.invalid"),
        (12345, "schema.invalid"),
        ("2026-02-30T12:00:00Z", "key.invalid"),  # impossible calendar date
        ("2026-13-01T00:00:00Z", "key.invalid"),  # impossible month
    ],
)
def test_sabotage_invalid_retired_valid_until_in_trusted_keys_refused(tmp_path, bad_timestamp, expected_code):
    entry = keys.new_key(tmp_path / "k.pem") | {"retired_valid_until": bad_timestamp}
    ring_path = _write_ring(tmp_path / "trusted.json", [entry])
    with pytest.raises(ChoraError) as exc:
        keys.load_trusted(ring_path)
    assert exc.value.code == expected_code


def test_sabotage_duplicate_key_id_cannot_unretire_key(tmp_path):
    entry = keys.new_key(tmp_path / "k.pem")
    retired = entry | {"retired_valid_until": CUTOFF}
    # Appending an active copy of the same key_id must fail closed instead of overwriting the retirement cutoff.
    ring_path = _write_ring(tmp_path / "trusted.json", [retired, entry])
    with pytest.raises(ChoraError) as exc:
        keys.load_trusted(ring_path)
    assert exc.value.code == "key.invalid"


def test_sign_rejects_non_utc_datetime(tmp_path):
    keys.new_key(tmp_path / "k.pem")
    key = keys.load_key(tmp_path / "k.pem")
    with pytest.raises(ChoraError, match=r"receipt\.signature"):
        keys.sign({"a": 1}, key, signed_at=datetime(2026, 6, 15, 12, 0))  # noqa: DTZ001
    with pytest.raises(ChoraError, match=r"receipt\.signature"):
        keys.sign({"a": 1}, key, signed_at=datetime(2026, 6, 15, 12, 0, tzinfo=timezone(timedelta(hours=2))))


def test_end_to_end_key_rotation_through_sweep_gate_and_cli(tmp_path, capsys):
    old_entry = keys.new_key(tmp_path / "old.pem") | {"retired_valid_until": CUTOFF}
    new_entry = keys.new_key(tmp_path / "new.pem")
    old_key, new_key = keys.load_key(tmp_path / "old.pem"), keys.load_key(tmp_path / "new.pem")
    ring_path = _write_ring(tmp_path / "trusted.json", [old_entry, new_entry])
    trusted = keys.load_trusted(ring_path)

    pre_rotation = sweep.run_sweep(TANK, SPEC, old_key, signed_at="2026-06-15T11:59:00Z")
    at_cutoff = sweep.run_sweep(TANK, SPEC, old_key, signed_at=CUTOFF)
    post_retired = sweep.run_sweep(TANK, SPEC, old_key, signed_at="2026-06-15T12:00:01Z")
    post_rotated_new = sweep.run_sweep(TANK, SPEC, new_key, signed_at="2026-06-15T12:00:01Z")

    for name, run in (
        ("pre", pre_rotation),
        ("cutoff", at_cutoff),
        ("post_old", post_retired),
        ("post_new", post_rotated_new),
    ):
        run.save(tmp_path / name)

    # 1. sweep.verify_run (with full deterministic replay)
    assert sweep.verify_run(tmp_path / "pre", trusted, replay=True)["approved"] is True
    assert sweep.verify_run(tmp_path / "cutoff", trusted, replay=True)["approved"] is True
    assert sweep.verify_run(tmp_path / "post_new", trusted, replay=True)["approved"] is True
    with pytest.raises(ChoraError) as exc:
        sweep.verify_run(tmp_path / "post_old", trusted, replay=True)
    assert exc.value.code == "receipt.retired"

    # 2. chora verify-receipt CLI
    assert cli.main(["verify-receipt", str(tmp_path / "pre"), "--trusted", str(ring_path), "--no-replay"]) == 0
    assert json.loads(capsys.readouterr().out)["valid"] is True

    assert cli.main(["verify-receipt", str(tmp_path / "post_old"), "--trusted", str(ring_path), "--no-replay"]) == 2
    assert json.loads(capsys.readouterr().err)["error"] == "receipt.retired"

    assert cli.main(["verify-receipt", str(tmp_path / "post_new"), "--trusted", str(ring_path), "--no-replay"]) == 0
    assert json.loads(capsys.readouterr().out)["valid"] is True

    # 3. Praxis RemoteValidator gate (gate.answer)
    (tmp_path / "ws").mkdir()

    def ask_gate(run_dir: Path) -> dict:
        files = {"design/tank.json": dumps(TANK).encode()} | {f"design/run/{p.name}": p.read_bytes() for p in run_dir.iterdir()}
        listed = [{"path": p, "sha256": sha256(d), "content_base64": base64.b64encode(d).decode()} for p, d in files.items()]
        request = {
            "schema": "praxis.validation-request",
            "schema_version": 1,
            "process_id": "p",
            "attempt_id": "rot-1",
            "snapshot_id": "s",
            "check": {"check_id": "twin", "parameters": MODEL_CONTRACT},
            "files": listed,
        }
        return anyio.run(gate.answer, Workspace(tmp_path / "ws"), json.dumps(request).encode(), ring_path)

    assert ask_gate(tmp_path / "pre")["status"] == "pass"
    assert ask_gate(tmp_path / "cutoff")["status"] == "pass"
    assert ask_gate(tmp_path / "post_new")["status"] == "pass"
    refused = ask_gate(tmp_path / "post_old")
    assert (refused["status"], refused["reason"]) == ("fail", "chora.receipt.retired")
