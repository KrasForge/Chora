"""Unit tests for the `chora rewind` CLI subcommand."""

import json
import shutil
from pathlib import Path

import pytest

from chora import cli, service, table
from chora.workspace import Workspace

EXAMPLES = Path(__file__).parents[2] / "examples"
SPEC = {"schema": "chora.sweep-v2", "seeds": {"first": 0, "count": 300}, "window": 60}


@pytest.fixture
def workspace(tmp_path):
    shutil.copytree(EXAMPLES / "models", tmp_path / "models")
    (tmp_path / "sweep.json").write_text(json.dumps(SPEC), encoding="utf-8")
    return tmp_path


def test_rewind_help_lists_subcommand(capsys):
    with pytest.raises(SystemExit) as exc:
        cli.main(["--help"])
    assert exc.value.code == 0
    assert "rewind" in capsys.readouterr().out

    with pytest.raises(SystemExit) as exc:
        cli.main(["rewind", "--help"])
    assert exc.value.code == 0
    out = capsys.readouterr().out
    assert "--tick" in out and "--window" in out and "--watch" in out and "--workspace" in out and "--out" in out


def test_rewind_model_with_seed_and_watch_variants(workspace, capsys):
    assert cli.main(["rewind", "models/coupled_tanks.json#seed=5", "--tick", "50", "--window", "10", "--workspace", str(workspace)]) == 0
    default_out = json.loads(capsys.readouterr().out)
    assert default_out["ok"] is True
    assert default_out["tick"] == 50
    assert default_out["from_tick"] == 40
    assert default_out["run_status"] == "OK"
    assert default_out["derivative_per"] == "time unit"
    assert default_out["window"].startswith("artifact://")
    assert len(default_out["state_sha256"]) == 64

    # Comma-separated --watch and repeated --watch produce identical variable order and values.
    out_arrow = workspace / "window.arrow"
    assert cli.main(["rewind", "models/coupled_tanks.json#seed=5", "--tick", "50", "--window", "5", "--watch", "upper,lower", "--workspace", str(workspace), "--out", str(out_arrow)]) == 0
    comma = json.loads(capsys.readouterr().out)
    assert [v["name"] for v in comma["values"]] == ["upper", "lower"]
    assert all("derivative" in v and "largest_step_at" in v for v in comma["values"])

    written = table.read(out_arrow)
    assert written.column_names == ["tick", "upper", "lower"]
    assert written.num_rows == 6
    assert written["tick"][0].as_py() == 45 and written["tick"][-1].as_py() == 50

    assert cli.main(["rewind", "models/coupled_tanks.json#seed=5", "--tick", "50", "--window", "5", "--watch", "upper", "--watch", "lower", "--workspace", str(workspace)]) == 0
    repeated = json.loads(capsys.readouterr().out)
    assert repeated == comma


def test_rewind_run_uri_and_trace_arrow_match(workspace, capsys):
    ws = Workspace(workspace)
    swept = json.loads(service.run_sweep(ws, "models/lending_cascade.json", "sweep.json"))
    assert swept["ok"] and not swept["approved"]
    tick = swept["finding"]["tick"]
    receipt = json.loads((workspace / ".praxis/artifacts" / swept["receipt"].removeprefix("artifact://")).read_text(encoding="utf-8"))

    # Inspect by run:// URI (defaults to failing seed & parameters).
    assert cli.main(["rewind", swept["run"], "--tick", str(tick), "--window", "20", "--watch", "oracle,pool_eth", "--workspace", str(workspace)]) == 0
    from_run = json.loads(capsys.readouterr().out)
    assert from_run["run_status"] == "BREACH"
    assert from_run["state_sha256"] == receipt["finding"]["state_sha256"]
    assert [v["name"] for v in from_run["values"]] == ["oracle", "pool_eth"]

    # Inspect by artifact:// trace Arrow file.
    assert cli.main(["rewind", swept["trace"], "--tick", str(tick), "--window", "20", "--watch", "oracle,pool_eth", "--workspace", str(workspace)]) == 0
    from_trace = json.loads(capsys.readouterr().out)
    assert from_trace["derivative_per"] == "tick"
    assert [(v["value"], v["change"]) for v in from_trace["values"]] == [(v["value"], v["change"]) for v in from_run["values"]]

    # Inspect by explicit #seed URI returned in swept["inspect"].
    assert cli.main(["rewind", swept["inspect"], "--tick", str(tick), "--window", "20", "--watch", "oracle,pool_eth", "--workspace", str(workspace)]) == 0
    from_inspect = json.loads(capsys.readouterr().out)
    assert from_inspect["state_sha256"] == from_run["state_sha256"]

    # Inspect a plain trace.arrow file produced by `chora sweep --out`.
    sweep_out = workspace / "cli_run"
    assert cli.main(["sweep", str(workspace / "models/lending_cascade.json"), str(workspace / "sweep.json"), "--out", str(sweep_out)]) == 1
    capsys.readouterr()
    assert cli.main(["rewind", "cli_run/trace.arrow", "--tick", str(tick), "--window", "15", "--workspace", str(workspace)]) == 0
    from_cli_trace = json.loads(capsys.readouterr().out)
    assert from_cli_trace["ok"] is True and from_cli_trace["tick"] == tick and from_cli_trace["from_tick"] == max(0, tick - 15)


def test_rewind_errors_return_status_2_with_code(workspace, capsys):
    outside = workspace.parent / "outside_model.json"
    outside.write_text("{}", encoding="utf-8")

    cases = [
        (["models/coupled_tanks.json", "--tick", "-1"], "request.invalid"),
        (["models/coupled_tanks.json", "--tick", "10", "--window", "0"], "request.invalid"),
        (["models/coupled_tanks.json", "--tick", "10", "--watch", "no_such_var"], "model.name"),
        (["models/missing.json", "--tick", "10"], "file.missing"),
        (["../outside_model.json", "--tick", "10"], "workspace.outside"),
        (["models/coupled_tanks.json#seed=-1", "--tick", "10"], "workspace.uri"),
    ]
    for args, expected_code in cases:
        rc = cli.main(["rewind", *args, "--workspace", str(workspace)])
        err = json.loads(capsys.readouterr().err)
        assert rc == 2 and err["error"] == expected_code, (args, rc, err)

    # Missing required --tick fails argparse with exit code 2.
    with pytest.raises(SystemExit) as exc:
        cli.main(["rewind", "models/coupled_tanks.json", "--workspace", str(workspace)])
    assert exc.value.code == 2
    capsys.readouterr()
