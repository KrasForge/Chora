"""A twin of a worker pool: slots, memory, retries with backoff, spilling, locks and subtasks.

It shows how settings that look harmless run into a wall together: too many workers for the memory, retries
that come back faster than the pool recovers, or tasks that hold all slots while they wait for one another.
"""

from typing import Any

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from chora import schema
from chora.errors import ChoraError
from chora.sweep import Run, run_sweep

RUNS = 500
CAUSES = {"no OOM cascade": "OOM_CASCADE", "no retry storm": "RETRY_STORM", "progress": "DEADLOCK"}


def to_model(pool: dict[str, Any]) -> dict[str, Any]:
    """Every slot is an entity that holds one whole task, because slots that wait for each other are lost in
    averages. Simplified: the backoff counts attempts for the pool, not for each task."""
    schema.check("chora.workers-v1", pool)
    task, spill, arrivals, retries, limits = pool["task"], pool["spill"], pool["arrivals"], pool["retries"], pool["limits"]
    one = "1[task]"
    return {
        "schema": "chora.model-v2",
        "name": pool["name"],
        "description": "Worker pool, made by chora.bridges.praxis_queue. One tick is a second.",
        "units": ["task", "mb"],
        "dt": 1,
        "ticks": pool["horizon_seconds"],
        "pools": {"slot": {"count": pool["workers"]}},
        "parameters": {
            "workers": {"value": pool["workers"], "safe": 1},
            "memory_limit": {"value": pool["memory_limit_mb"], "unit": "mb"},
            "base_memory": {"value": pool["base_memory_mb"], "unit": "mb"},
            "task_memory": {"value": task["memory_mb"], "unit": "mb/task"},
            "task_seconds": {"value": task["seconds"], "unit": "s"},
            "failure_share": {"value": task["failure_share"], "safe": 0},
            "subtask_share": {"value": task["subtask_share"], "safe": 0},
            "lock_share": {"value": task["lock_share"], "safe": 0},
            "spill_at": {"value": spill["starts_at"]},
            "spill_slowdown": {"value": spill["slowdown"], "safe": 0},
            "most_retries": {"value": retries["most"], "safe": 0},
            "base_delay": {"value": retries["base_delay_seconds"], "unit": "s", "safe": retries["longest_delay_seconds"]},
            "longest_delay": {"value": retries["longest_delay_seconds"], "unit": "s"},
            "restart": {"value": pool["restart_seconds"]},
        },
        "stocks": {
            "held": {"pool": "slot", "unit": "task", "initial": 0, "description": "the task in this slot"},
            **{name: {"unit": "task", "initial": 0} for name in ("queue", "subtasks", "retrying", "retrying_subtasks", "done", "dropped")},
        },
        "variables": {
            "pick": {"pool": "slot", "initial": 0},
            "is_subtask": {"pool": "slot", "initial": 0},
            "fresh": {"pool": "slot", "initial": 0},
            "blocked": {"pool": "slot", "initial": 0, "description": "holds its slot while a subtask is open"},
            "left": {"pool": "slot", "unit": "s", "initial": 0},
            "ready": {"initial": 0, "description": "finished subtasks whose parents have not gone on yet"},
            "back": {"unit": "task", "initial": 0},
            "back_subtasks": {"unit": "task", "initial": 0},
            "killed": {"initial": 0},
            "kills": {"initial": 0},
            "attempt": {"initial": 0},
            "down_until": {"initial": 0},
            "fresh_starts": {"unit": "task", "initial": 0},
            "retry_starts": {"unit": "task", "initial": 0},
            "quiet": {"initial": 0},
        },
        "shocks": {
            "arrivals": {"kind": "poisson", "unit": "task", "rate": f"{arrivals['for_each_second']!r}[1/s]", "size": 1},
            "burst": {"kind": "impulse", "unit": "task", "at": arrivals["burst_at_second"], "size": arrivals["burst_tasks"]},
            "memory_noise": {"kind": "ornstein_uhlenbeck", "mean": 0, "reversion": "0.2[1/s]", "volatility": f"{task['memory_spread'] * 0.4**0.5!r}[s^-0.5]"},
        },
        "formulas": {
            "working": {"unit": "task", "is": "sum(held*(1 - blocked))"},
            "memory": {"unit": "mb", "is": "base_memory + sum(held)*task_memory*max(0.1, 1 + memory_noise)"},
            # A task takes longer when the pool spills, and when others hold the lock that it needs.
            "slower": {"is": f"(1 + spill_slowdown*clamp((memory/memory_limit - spill_at)/max(1 - spill_at, 0.000001), 0, 1))*(1 + lock_share*max(0, working/{one} - 1))"},
            "due": {"is": "min(1, dt/backoff(attempt, base_delay, longest_delay))"},
            "open": {"unit": "task", "is": "queue + subtasks + retrying + retrying_subtasks + sum(held)"},
        },
        "policies": [
            {"name": "arrive", "transfers": [{"from": "outside", "to": "queue", "amount": "arrivals + burst"}], "set": {"fresh_starts": "fresh_starts*0.99 + arrivals + burst"}},
            {
                "name": "retries due",
                "set": {
                    "back": f"min(retrying, floor(retrying/{one}*due + uniform())*{one})",
                    "back_subtasks": f"min(retrying_subtasks, floor(retrying_subtasks/{one}*due + uniform())*{one})",
                },
            },
            {
                "name": "retry",
                "transfers": [{"from": "retrying", "to": "queue", "amount": "back"}, {"from": "retrying_subtasks", "to": "subtasks", "amount": "back_subtasks"}],
                "set": {"retry_starts": "retry_starts*0.99 + back + back_subtasks"},
            },
            {"name": "choose", "pool": "slot", "set": {"pick": "uniform()"}},
            {
                "name": "start a subtask",
                "pool": "slot",
                "when": "i < workers and tick >= down_until and held == 0 and pick*(queue + subtasks) < subtasks",
                "transfers": [{"from": "subtasks", "to": "held", "amount": one}],
                "set": {"is_subtask": 1, "blocked": 0, "left": "task_seconds"},
            },
            {
                "name": "start",
                "pool": "slot",
                "when": "i < workers and tick >= down_until and held == 0 and queue > 0",
                "transfers": [{"from": "queue", "to": "held", "amount": one}],
                "set": {"is_subtask": 0, "blocked": 0, "fresh": 1, "left": "task_seconds"},
            },
            {
                "name": "delegate",
                "pool": "slot",
                "when": "fresh == 1 and uniform() < subtask_share",
                "transfers": [{"from": "outside", "to": "subtasks", "amount": one}],
                "set": {"blocked": 1},
            },
            {"name": "started", "pool": "slot", "when": "fresh == 1", "set": {"fresh": 0}},
            # A killed pool loses its slots. Its tasks are retried; their subtasks go with them.
            {
                "name": "out of memory",
                "when": "memory > memory_limit and sum(held) > 0",
                "transfers": [{"from": "subtasks", "to": "dropped", "amount": "subtasks"}, {"from": "retrying_subtasks", "to": "dropped", "amount": "retrying_subtasks"}],
                "set": {"killed": 1, "kills": "kills + 1", "attempt": "attempt + 1", "down_until": "tick + restart", "ready": 0},
            },
            {
                "name": "killed",
                "pool": "slot",
                "when": "killed == 1 and held > 0",
                "transfers": [{"from": "held", "to": "retrying", "amount": "if(is_subtask == 0, held, 0)"}, {"from": "held", "to": "dropped", "amount": "if(is_subtask == 1, held, 0)"}],
                "set": {"blocked": 0},
            },
            {"name": "killed all", "when": "killed == 1", "set": {"killed": 0}},
            {"name": "go on", "pool": "slot", "when": "held > 0 and blocked == 1 and ready >= 1", "set": {"blocked": 0, "ready": "ready - 1"}},
            {"name": "work", "pool": "slot", "when": "held > 0 and blocked == 0", "set": {"left": "left - dt/slower"}},
            {
                "name": "fail",
                "pool": "slot",
                "when": "held > 0 and blocked == 0 and left <= 0 and uniform() < failure_share",
                "transfers": [{"from": "held", "to": "retrying", "amount": "if(is_subtask == 0, held, 0)"}, {"from": "held", "to": "retrying_subtasks", "amount": "if(is_subtask == 1, held, 0)"}],
            },
            {
                "name": "finish",
                "pool": "slot",
                "when": "held > 0 and blocked == 0 and left <= 0",
                "transfers": [{"from": "held", "to": "done", "amount": "held"}],
                "set": {"ready": "ready + is_subtask", "attempt": "attempt*0.5"},
            },
            {
                "name": "give up",
                "when": "attempt > most_retries",
                "transfers": [{"from": "retrying", "to": "dropped", "amount": "retrying"}, {"from": "retrying_subtasks", "to": "dropped", "amount": "retrying_subtasks"}],
                "set": {"attempt": 0, "ready": f"ready + retrying_subtasks/{one}"},
            },
            {"name": "watch", "set": {"kills": "kills*(1 - 1/600)", "quiet": "if(open > 0 and working == 0, quiet + 1, 0)"}},
        ],
        "ledgers": {"tasks": {"stocks": ["held", "queue", "subtasks", "retrying", "retrying_subtasks", "done", "dropped"]}},
        "invariants": [
            {"name": "no OOM cascade", "value": "kills", "max": limits["oom_kills"]},
            {"name": "no retry storm", "value": "retry_starts/max(20[task], retry_starts + fresh_starts)", "max": limits["retry_share"]},
            {"name": "progress", "value": "quiet", "max": limits["stall_seconds"]},
        ],
    }


def sweep_of(runs: int = RUNS) -> dict[str, Any]:
    return {"schema": "chora.sweep-v2", "seeds": {"first": 0, "count": runs}, "window": 900}


def predict(pool: dict[str, Any], key: Ed25519PrivateKey | None = None, runs: int = RUNS) -> tuple[dict[str, Any], Run]:
    """Whether the settings hold, and if not, what happens first and which setting would prevent it."""
    run = run_sweep(to_model(pool), sweep_of(runs), key)
    finding = run.receipt["finding"]
    if run.receipt["invalid"]:
        raise ChoraError("queue.invalid", f"the twin's numbers cannot be trusted: {finding['reason']} in {finding['where']}")
    verdict = {
        "accepted": run.receipt["approved"],
        "failure": CAUSES[finding["where"]] if finding else None,
        "share_of_runs": run.receipt["breaches"] / run.receipt["runs"],
        "second": finding["tick"] if finding else None,
        "prevented_by": [c[0] if len(c) == 1 else c for c in finding["counterfactual"]["prevented_by"]] if finding else [],
    }
    return verdict, run
