import json
from pathlib import Path

import pyarrow as pa
import pytest

from chora import cli, keys, sweep
from chora.canonical import dumps, loads, sha256
from chora.errors import ChoraError

ROOT = Path(__file__).parents[2] / "examples"
MODEL = loads((ROOT / "models/lending_cascade.json").read_text())
SPEC = {"schema": "chora.sweep-v2", "seeds": {"first": 0, "count": 300}, "window": 60}


@pytest.fixture(scope="module")
def signed(tmp_path_factory):
    tmp = tmp_path_factory.mktemp("sweep")
    entry = keys.new_key(tmp / "key.pem")
    (tmp / "trusted.json").write_text(dumps({"schema": "chora.trusted-keys-v1", "keys": [entry]}))
    run = sweep.run_sweep(MODEL, SPEC, keys.load_key(tmp / "key.pem"))
    run.save(tmp / "run")
    return tmp, run, keys.load_trusted(tmp / "trusted.json")


def test_the_cascade_is_found_and_explained(signed):
    _, run, _ = signed
    finding, table = run.receipt["finding"], run.results
    assert not run.receipt["approved"] and run.receipt["invalid"] == 0 and 0 < run.receipt["breaches"] < 60
    assert finding["where"] == "solvent" and finding["measured"] > finding["limit"] == 1000
    assert ["news"] in finding["counterfactual"]["prevented_by"] and "news" in finding["minimal"]["shocks"]
    row = finding["seed"]
    assert table["tick"][row].as_py() == finding["tick"] and f"{table['state_xxh64'][row].as_py():016x}" == finding["state_xxh64"]
    assert all(m >= 0 for m, s in zip(table["margin.solvent"].to_pylist(), table["status"].to_pylist(), strict=True) if s == 0)


def test_threads_do_not_matter(signed):
    _, run, _ = signed
    assert dumps(sweep.run_sweep(MODEL, SPEC, workers=1).receipt) == dumps({k: v for k, v in run.receipt.items() if k != "signature"})


def test_a_receipt_replays(signed):
    tmp, _, trusted = signed
    assert sweep.verify_run(tmp / "run", trusted, replay=True)["approved"] is False


def test_the_named_cause_prevents_the_breach_on_replay(signed):
    from chora import model

    finding = signed[1].receipt["finding"]
    same = model.session(MODEL, seed=finding["seed"])
    outcome = same.forward(MODEL["ticks"])
    assert (outcome["status"], outcome["tick"], same.state_sha256) == ("BREACH", finding["tick"], finding["state_sha256"])
    same.rewind(finding["window_start"])
    held = same.fork(finding["window_start"], seed=finding["seed"], clamps=[("news", finding["window_start"] + 1, MODEL["ticks"])])
    assert held.forward(MODEL["ticks"])["status"] == "OK"


@pytest.mark.parametrize(
    ("file", "change", "code"),
    [
        ("receipt.json", lambda d: d | {"approved": True}, "receipt.signature"),
        ("receipt.json", lambda d: {k: v for k, v in d.items() if k != "signature"}, "receipt.unsigned"),
        ("model.json", lambda d: d | {"ticks": 199}, "receipt.artifact"),
        ("sweep.json", lambda d: d | {"allowed_breach_share": 1}, "receipt.artifact"),
        ("trace.arrow", None, "receipt.artifact"),
        ("results.arrow", None, "receipt.artifact"),
    ],
)
def test_changed_files_are_noticed(signed, tmp_path, file, change, code):
    _, run, trusted = signed
    run.save(tmp_path)
    path = tmp_path / file
    path.write_bytes(path.read_bytes() + b"x") if change is None else path.write_text(dumps(change(loads(path.read_text()))))
    with pytest.raises(ChoraError) as e:
        sweep.verify_run(tmp_path, trusted)
    assert e.value.code == code


def test_a_lie_signed_with_a_trusted_key_fails_on_replay(signed, tmp_path):
    tmp, run, trusted = signed
    lie = {k: v for k, v in run.receipt.items() if k != "signature"} | {"breaches": 0, "approved": True}
    run.save(tmp_path)
    (tmp_path / "receipt.json").write_text(dumps(keys.sign(lie, keys.load_key(tmp / "key.pem"))))
    with pytest.raises(ChoraError, match=r"replay\.differs"):
        sweep.verify_run(tmp_path, trusted)


@pytest.mark.parametrize("name", ["results", "trace"])
def test_a_forged_table_signed_with_a_trusted_key_fails_on_replay(signed, tmp_path, name):
    tmp, run, trusted = signed
    run.save(tmp_path)
    path = tmp_path / f"{name}.arrow"
    table = pa.ipc.open_file(path.read_bytes()).read_all()
    forged = sweep.arrow_bytes(table.set_column(0, table.column_names[0], pa.array([7] * len(table), table.schema[0].type)))
    path.write_bytes(forged)
    lie = {k: v for k, v in run.receipt.items() if k != "signature"} | {name: {"uri": f"artifact://{sha256(forged)}.arrow", "sha256": sha256(forged)}}
    (tmp_path / "receipt.json").write_text(dumps(keys.sign(lie, keys.load_key(tmp / "key.pem"))))
    with pytest.raises(ChoraError, match=rf"replay\.differs.*{name}"):
        sweep.verify_run(tmp_path, trusted)
    assert sweep.verify_run(tmp_path, trusted, replay=False)


def test_grid_limits_and_invariants():
    calm = sweep.run_sweep(MODEL, SPEC | {"seeds": {"count": 20}, "grid": {"leverage": [0.4, 0.5]}, "invariants": {"solvent": {"max": 5000}}})
    assert calm.receipt["approved"] and calm.receipt["finding"] is None and calm.receipt["runs"] == 40
    assert sweep.parameters_of({"seeds": {"count": 10}, "grid": {"b": [1, 2], "a": [5, 6, 7]}}, 57) == {"a": 7, "b": 2}
    for bad, code in [({"invariants": {"x": {}}}, "sweep.invariant"), ({"invariants": {"solvent": {"min": 1}}}, "sweep.invariant"), ({"grid": {"x": [1]}}, "model.name"), ({"seeds": {"count": 9_000_000}}, "limit.memory")]:
        with pytest.raises(ChoraError) as e:
            sweep.run_sweep(MODEL, SPEC | bad)
        assert e.value.code == code


def test_untrustworthy_numbers_are_never_approved():
    stiff = {"schema": "chora.model-v2", "name": "stiff", "dt": 1, "ticks": 2000, "variables": {"x": {"initial": 1, "rate": "-9[1/s]*x"}}, "invariants": [{"name": "any", "value": "x", "min": -1e308}]}
    receipt = sweep.run_sweep(stiff, SPEC | {"seeds": {"count": 3}, "allowed_breach_share": 1}).receipt
    assert not receipt["approved"] and receipt["invalid"] == 3 and receipt["finding"]["reason"] == "STEP_TOO_LARGE"
    assert receipt["finding"]["counterfactual"]["cause"] == "none"


def test_command_line(tmp_path, capsys):
    (tmp_path / "tanks.toml").write_text(
        'schema = "chora.model-v2"\nname = "t"\ndt = 1\nticks = 50\n[variables.x]\ninitial = 0\nrate = "a/1[s]"\n[parameters.a]\nvalue = 1\nsafe = 0.1\n[[invariants]]\nname = "cap"\nvalue = "x"\nmax = 30\n'
    )
    (tmp_path / "s.toml").write_text('schema = "chora.sweep-v2"\n[seeds]\ncount = 2\n')
    assert cli.main(["keygen", str(tmp_path / "k")]) == 0
    (tmp_path / "t.json").write_text(capsys.readouterr().out)
    assert cli.main(["validate", str(tmp_path / "tanks.toml")]) == 0
    assert cli.main(["sweep", str(tmp_path / "tanks.toml"), str(tmp_path / "s.toml"), "--out", str(tmp_path / "run"), "--key", str(tmp_path / "k")]) == 1
    capsys.readouterr()
    assert cli.main(["verify-receipt", str(tmp_path / "run"), "--trusted", str(tmp_path / "t.json")]) == 1
    assert json.loads(capsys.readouterr().out)["valid"]
    assert cli.main(["keygen", str(tmp_path / "k")]) == 2 and "key.exists" in capsys.readouterr().err
