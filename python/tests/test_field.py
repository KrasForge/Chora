import copy
import importlib.util
import json
import os
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.ipc
import pytest

from chora import _engine, cli, field, step
from chora.bridges import morphe_thermal
from chora.errors import ChoraError
from chora.files import read_document

EXAMPLES = Path(__file__).resolve().parents[2] / "examples"
needs_kernel = pytest.mark.skipif(not os.environ.get("CHORA_STEP_PYTHON") and not importlib.util.find_spec("OCP"), reason="needs the CAD kernel")


def example(name):
    return read_document(EXAMPLES / "fields" / f"{name}.json")


@pytest.fixture(scope="module")
def pipe():
    return field.solve(example("pipe"), threads=3)


def code(call, *arguments):
    with pytest.raises(ChoraError) as e:
        call(*arguments)
    return e.value.code


def test_the_sealed_board_runs_away_and_the_cooled_one_holds():
    sealed, cooled = field.solve(example("sealed_board")), field.solve(example("cooled_board"))
    assert not sealed.accepted and sealed.report["status"] == "THERMAL_RUNAWAY" and not sealed.report["parts"]["U3"]["within"]
    assert cooled.accepted and cooled.report["balance_error"] < 1e-9
    u1 = cooled.report["parts"]["U1"]
    assert u1["measured"] == "junction" and abs(u1["junction_c"] - u1["body_mean_c"] - 3 * u1["watts"]) < 0.02


def test_without_leakage_the_sealed_board_is_only_too_hot():
    d = example("sealed_board")
    del d["parts"]["U1"]["leakage"]
    out = field.solve(d)
    assert out.report["status"] == "OK" and not out.accepted and not out.report["parts"]["U1"]["within"]


def test_time_leads_to_the_steady_state():
    d = example("cooled_board")
    later = field.solve(d | {"time": {"dt": 20, "steps": 200, "start": 30}})
    assert abs(later.report["parts"]["U1"]["body_hottest_c"] - field.solve(d).report["parts"]["U1"]["body_hottest_c"]) < 0.02


def test_the_pipe_sounds_a_quarter_wave(pipe):
    # Open into a room, a pipe acts longer than it is, by 0.6 to 0.82 of its radius.
    radius = 0.04 / np.sqrt(np.pi)
    low, high = (343 / (4 * (0.5 + c * radius)) for c in (0.82, 0.6))
    assert low * 0.99 < pipe.report["receivers"]["closed_end"]["strongest_hz"] < high * 1.01
    short = example("pipe") | {"duration": 0.005}
    assert field.solve(short, threads=4).report == field.solve(short).report


def test_refusals():
    d = example("cooled_board")
    assert code(field.solve, d | {"sources": []}) == "field.unused"
    bad = copy.deepcopy(d)
    bad["shapes"][0]["material"] = "gold"
    assert code(field.solve, bad) == "field.material"
    bad = copy.deepcopy(d)
    bad["shapes"][1]["to"][2] = bad["shapes"][1]["from"][2] + 0.0001
    assert code(field.solve, bad) == "field.thin"
    assert code(field.solve, {k: v for k, v in d.items() if k != "air"}) == "field.closed"
    assert code(field.solve, d | {"size": [4096, 4096, 4096]}) == "field.size"
    p = example("pipe")
    p["receivers"]["closed_end"]["at"] = [5, 0, 0]
    assert code(field.solve, p) == "field.outside"


def box(low, high):
    corners = np.array([[(low, high)[k >> a & 1][a] for a in range(3)] for k in range(8)], float)
    faces = [0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6, 0, 1, 5, 0, 5, 4, 2, 6, 7, 2, 7, 3, 0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5]
    return corners, np.array(faces, np.uint32).reshape(-1, 3)


def solids(gap=0.0):
    return [("PCB", *box((0, 0, 0), (0.06, 0.04, 0.0016))), ("U1/body", *box((0.018, 0.012, 0.0016 + gap), (0.03, 0.024, 0.0032 + gap))), ("U3", *box((0.042, 0.016, 0.0016), (0.05, 0.024, 0.0032)))]


def test_a_board_names_what_is_missing():
    d = read_document(EXAMPLES / "boards" / "two_chips.toml")
    out = morphe_thermal.check(d, solids())
    assert out.accepted and out.report["warnings"] == [] and out.report["parts"]["U1"]["watts"] > 1.25
    lifted = morphe_thermal.check(d, solids(gap=0.001))
    assert [w["code"] for w in lifted.report["warnings"]] == ["NOT_IN_CONTACT"] and not lifted.accepted
    with pytest.raises(ChoraError, match="U9"):
        morphe_thermal.check(d | {"power": d["power"] | {"U9": {"watts": 1}}}, solids())
    with pytest.raises(ChoraError, match="J1"):
        morphe_thermal.check(d, [*solids(), ("J1", *box((0, 0, 0.002), (0.01, 0.01, 0.004)))])
    leaf = morphe_thermal.check(d | {"solids": d["solids"] | {"SHIM": "package"}}, [*solids(), ("SHIM", *box((0, 0, 0.0016), (0.01, 0.01, 0.00161)))])
    assert leaf.report["warnings"][0]["code"] == "SOLID_LOST"


@needs_kernel
def test_a_step_assembly_keeps_its_names():
    out = morphe_thermal.check_file(EXAMPLES / "boards" / "two_chips.toml")
    same = morphe_thermal.check(read_document(EXAMPLES / "boards" / "two_chips.toml"), solids())
    assert out.accepted and out.report["temperature_sha256"] == same.report["temperature_sha256"]


def test_files_that_are_no_step(tmp_path):
    assert code(step.solids, b"\x7fELF") == "step.invalid"
    board = (EXAMPLES / "boards" / "two_chips.toml").read_text().replace('"two_chips.step"', '"../two_chips.step"')
    (tmp_path / "b.toml").write_text(board)
    assert code(morphe_thermal.check_file, tmp_path / "b.toml") == "file.outside"


def test_command_line(tmp_path, capsys):
    source = str(EXAMPLES / "fields" / "cooled_board.json")
    assert cli.main(["solve-field", source, "--out", str(tmp_path / "f.viewport")]) == 0
    assert json.loads(capsys.readouterr().out)["accepted"]
    assert _engine.check_viewport((tmp_path / "f.viewport").read_bytes()) == [("field.value", 32 * 22), ("field.size", 2)]
    assert cli.main(["solve-field", str(EXAMPLES / "fields" / "sealed_board.json")]) == 1
    (tmp_path / "pipe.json").write_text(json.dumps(example("pipe") | {"duration": 0.005}))
    assert cli.main(["solve-field", str(tmp_path / "pipe.json"), "--out", str(tmp_path / "p.arrow")]) == 0
    with pa.ipc.open_file(tmp_path / "p.arrow") as f:
        assert f.read_all().column_names == ["time", "closed_end"]
