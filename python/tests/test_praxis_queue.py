import copy
from pathlib import Path

import pytest

from chora import model
from chora.bridges import praxis_queue
from chora.canonical import loads
from chora.errors import ChoraError

ROOT = Path(__file__).parents[2] / "examples/workers"
COMPACT = loads((ROOT / "metron_compact.json").read_text()) | {"horizon_seconds": 1200}
STORM = loads((ROOT / "retry_storm.json").read_text()) | {"horizon_seconds": 1200}


def change(pool, **groups):
    out = copy.deepcopy(pool)
    for name, value in groups.items():
        out[name] = out[name] | value if isinstance(value, dict) else value
    return out


def predict(pool):
    return praxis_queue.predict(pool, runs=40)[0]


def test_the_compact_profile_holds():
    assert predict(COMPACT)["accepted"]


def test_a_retry_storm_is_an_oom_cascade():
    verdict = predict(STORM)
    assert (verdict["failure"], verdict["share_of_runs"]) == ("OOM_CASCADE", 1) and "workers" in verdict["prevented_by"]


def test_retries_that_crowd_out_new_tasks():
    verdict = predict(change(STORM, limits={"oom_kills": 1e9}))
    assert verdict["failure"] == "RETRY_STORM" and "most_retries" in verdict["prevented_by"]


def test_slots_that_wait_for_subtasks_deadlock():
    nested = change(COMPACT, workers=4, memory_limit_mb=64000, task={"subtask_share": 0.9}, arrivals={"for_each_second": 0.3})
    verdict = predict(nested)
    assert verdict["failure"] == "DEADLOCK" and "subtask_share" in verdict["prevented_by"]
    assert predict(change(nested, workers=48, memory_limit_mb=640000))["accepted"]


def test_tasks_stay_whole_and_none_is_lost():
    run = model.session(praxis_queue.to_model(change(COMPACT, task={"failure_share": 0.2})), seed=3)
    assert run.forward(1200)["status"] == "OK"
    values = [run.value(n) for n in ("queue", "retrying", "done", "dropped")]
    assert all(v == int(v) >= 0 for v in values) and run.value("done") > 0


def test_missing_values_are_refused():
    pool = copy.deepcopy(COMPACT)
    del pool["retries"]["most"]
    with pytest.raises(ChoraError):
        praxis_queue.to_model(pool)
