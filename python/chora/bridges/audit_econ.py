"""Economic risks of lending markets, for audit-core.

A sweep looks for bad debt that builds up over many blocks: the oracle follows the market late, the auction
starts too high, and liquidators wait until it pays. What it finds is a result of the model. It becomes a
finding only when a Foundry test, made from the failing run, shows it on the real contracts.
"""

import json
import os
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pyarrow as pa
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from chora import model as models
from chora import schema
from chora.canonical import digest, dumps
from chora.errors import ChoraError
from chora.sweep import Run, run_sweep

RUNS = 4000
WINDOW = 200
WAD = 10**18
MARKET_TEMPLATE_FILENAME = "chora-market.template.json"


def missing_parameters(market: dict[str, Any]) -> list[str]:
    """Return every required ``chora.market-v1`` parameter path that is absent or null."""
    missing: list[str] = []
    wanted = schema.document("chora.market-v1")

    def walk(rule: dict[str, Any], value: Any, path: str) -> None:
        if not isinstance(value, dict):
            return
        for key in rule.get("required", []):
            if key not in value or value[key] is None:
                missing.append(path + key)
        for key, inner in rule.get("properties", {}).items():
            if key in value and value[key] is not None:
                walk(inner, value[key], f"{path}{key}.")

    walk(wanted, market, "")
    return missing


def template(partial: dict[str, Any] | None = None) -> dict[str, Any]:
    """Emit a ``chora-market.template.json`` skeleton listing missing required keys."""
    from chora.bridges.system_cascade import build_template

    return build_template("chora.market-v1", partial=partial)


def check(market: dict[str, Any]) -> None:
    """Names everything that is missing at once, and never fills it in."""
    missing = missing_parameters(market)
    if missing:
        raise ChoraError("econ.missing", "the market does not say: " + ", ".join(missing))
    schema.check("chora.market-v1", market)


def _each(values: list[float], unit: str) -> str:
    """A formula that gives entity i its own number."""
    out = f"{values[-1]!r}[{unit}]"
    for k in range(len(values) - 2, -1, -1):
        out = f"if(i == {k}, {values[k]!r}[{unit}], {out})"
    return out


def to_model(market: dict[str, Any]) -> dict[str, Any]:
    check(market)
    price, amm, lending = market["price"], market["amm"], market["lending"]
    oracle, auction, liquidator = market["oracle"], market["auction"], market["liquidator"]
    positions = lending["positions"]
    # A constant-product pool that arbitrage keeps at the market price: both reserves follow from it.
    base, quote = "depth*sqrt(start_price/spot)", "depth*start_price*sqrt(spot/start_price)"
    offered = "top*(1 - (1 - end_share)*min(1, (tick - started)/duration))"
    sale = f"amm_out(collateral, {base}, {quote}, fee)"
    paid = f"min(debt, collateral*{offered})"
    return {
        "schema": "chora.model-v2",
        "name": market["name"],
        "description": "Lending market with a lagging oracle and Dutch auctions, made by chora.bridges.audit_econ",
        "time_unit": "block",
        "units": ["usd", "eth"],
        "dt": 1,
        "ticks": market["horizon_blocks"],
        "pools": {"position": {"count": len(positions)}},
        "parameters": {
            "start_price": {"value": market["start_price"], "unit": "usd/eth"},
            "depth": {"value": amm["base_reserve"], "unit": "eth"},
            "fee": {"value": amm["fee"]},
            "threshold": {"value": lending["liquidation_threshold"]},
            "heartbeat": {"value": oracle["heartbeat_blocks"], "safe": 1},
            "deviation": {"value": oracle["deviation"], "safe": 0},
            "start_multiplier": {"value": auction["start_multiplier"], "safe": 1},
            "end_share": {"value": auction["end_multiplier"] / auction["start_multiplier"]},
            "duration": {"value": auction["duration_blocks"]},
            "gas_cost": {"value": liquidator["gas_cost"], "unit": "usd"},
            "slippage": {"value": liquidator["slippage"]},
        },
        "stocks": {"collateral": {"pool": "position", "unit": "eth", "initial": _each([p["collateral"] for p in positions], "eth")}, "sold": {"unit": "eth", "initial": 0}},
        "variables": {
            "debt": {"pool": "position", "unit": "usd", "initial": _each([p["debt"] for p in positions], "usd")},
            "spot": {"unit": "usd/eth", "initial": "start_price"},
            "left": {"initial": 1},
            "oracle": {"unit": "usd/eth", "initial": "start_price"},
            "updated": {"initial": 0},
            "started": {"pool": "position", "initial": -1},
            "top": {"pool": "position", "unit": "usd/eth", "initial": 0},
            "bad_debt": {"pool": "position", "unit": "usd", "initial": 0},
        },
        "shocks": {
            "market": {"kind": "gbm", "initial": 1, "drift": f"{price['drift']!r}[1/block]", "volatility": f"{price['volatility']!r}[block^-0.5]"},
            "crash": {"kind": "poisson", "rate": f"{price['jump_rate']!r}[1/block]", "size": 1},
        },
        "policies": [
            {"name": "crash", "when": "crash > 0", "set": {"left": f"left*(1 - {price['jump_size']!r})^crash"}},
            {"name": "market", "set": {"spot": "start_price*market*left"}},
            {"name": "oracle", "when": "tick - updated >= heartbeat or abs(spot - oracle) > deviation*oracle", "set": {"oracle": "spot", "updated": "tick"}},
            {
                "name": "start auction",
                "pool": "position",
                "when": "started < 0 and collateral > 0 and health(collateral, oracle, threshold, debt) < 1",
                "set": {"started": "tick", "top": "oracle*start_multiplier"},
            },
            {
                "name": "take",
                "pool": "position",
                "when": f"started >= 0 and collateral > 0 and {sale}*(1 - slippage) - gas_cost > collateral*{offered}",
                "transfers": [{"from": "collateral", "to": "sold", "amount": "collateral"}],
                "set": {"bad_debt": f"debt - {paid}", "debt": 0},
            },
        ],
        "ledgers": {"base_asset": {"stocks": ["collateral", "sold"]}},
        "invariants": [{"name": "no bad debt", "value": "sum(bad_debt)", "max": market["tolerated_bad_debt"]}],
    }


@dataclass(frozen=True)
class Step:
    block: int  # counted from the start of the test
    call: str
    price: float | None = None
    position: int | None = None
    worth: float | None = None  # what a liquidator would pay at most for one unit of collateral


def _worth(market: dict[str, Any], spot: float, collateral: float) -> float:
    """The highest auction price at which buying still pays, after selling into the pool at ``spot``."""
    depth, start, rest = market["amm"]["base_reserve"], market["start_price"], collateral * (1 - market["amm"]["fee"])
    base, quote = depth * (start / spot) ** 0.5, depth * start * (spot / start) ** 0.5
    proceeds = quote * rest / (base + rest)
    return (proceeds * (1 - market["liquidator"]["slippage"]) - market["liquidator"]["gas_cost"]) / collateral


def steps(market: dict[str, Any], run: Run) -> list[Step]:
    """The calls that lead to the bad debt, and for each block of the auction what buying was worth. They begin at the last oracle update before the auction: until
    then the contracts only hold open positions, and the oracle and the market agree."""
    finding = run.receipt["finding"]
    assert run.trace is not None
    table = pa.ipc.open_file(run.trace).read_all()
    t = {name: table[name].to_pylist() for name in table.column_names}
    count = sum(1 for n in t if n.startswith("bad_debt["))
    ticks, limit = t["tick"], len(t["tick"]) - 1
    guilty = max(range(count), key=lambda k: t[f"bad_debt[{k}]"][-1])
    began = t[f"started[{guilty}]"][-1]
    row = next((i for i, tick in enumerate(ticks) if tick == began), None)
    if row is None:
        raise ChoraError("econ.window", "the auction began before the stored window; use a larger window")
    last = max(row - 1, 0)  # the update before the one that showed the position to be unhealthy
    updated = t["updated"][last]
    first = next((i for i, tick in enumerate(ticks) if tick == updated), None)
    if first is None:
        raise ChoraError("econ.window", "the oracle's last update lies before the stored window; use a larger window")
    out: list[Step] = []
    shown = None
    worths: dict[int, float] = {}
    for i in range(first, limit + 1):
        block = int(ticks[i] - ticks[first])
        calls: list[tuple[str, int | None]] = []
        if t["updated"][i] == ticks[i] and (i == first or t["updated"][i] != t["updated"][i - 1]) and ticks[i] > 0:
            calls.append(("update_oracle", None))
        for k in range(count):
            if t[f"started[{k}]"][i] == ticks[i]:
                calls.append(("start_auction", k))
            if i > first and t[f"debt[{k}]"][i] == 0 and t[f"debt[{k}]"][i - 1] > 0:
                calls.append(("take", k))
        if ticks[i] >= began:
            worth = _worth(market, t["spot"][i], market["lending"]["positions"][guilty]["collateral"])
            taken = t[f"debt[{guilty}]"][i] == 0
            calls.insert(calls.index(("take", guilty)) if taken else len(calls), ("pays" if taken else "does_not_pay", guilty))
            worths[i] = worth
        if calls and t["spot"][i] != shown:
            shown = t["spot"][i]
            out.append(Step(block, "set_price", price=shown))
        out += [Step(block, call, position=k, worth=worths.get(i)) for call, k in calls]
    if not out or out[-1].call != "take" or finding["tick"] != ticks[-1]:
        raise ChoraError("econ.window", "the run does not end with a purchase that leaves bad debt")
    return out


def to_test(market: dict[str, Any], run: Run) -> str:
    """A Foundry test that passes when the contracts show the bad debt although everybody acts in their own
    interest: in each block of the auction until the purchase, buying must not have paid. Without that check
    any contract would "fail" as long as the test simply waits. It needs no forge-std."""
    poc, finding = market.get("poc"), run.receipt["finding"]
    if not poc:
        raise ChoraError("econ.no_poc", "the market has no section 'poc', so no test can be made")
    lines = ["// SPDX-License-Identifier: UNLICENSED", "pragma solidity >=0.8.0;", "", *poc.get("imports", []), "", "interface ChoraVm {", "    function roll(uint256) external;"]
    lines += ["    function createSelectFork(string calldata, uint256) external returns (uint256);", "    function envString(string calldata) external returns (string memory);", "}", ""]
    lines += [f"// Made by chora from seed {finding['seed']} of model {run.receipt['model_sha256']}.", "// It passes when the contracts end up with bad debt although nobody could have bought earlier at a profit.", "contract ChoraEconomicTest {"]
    lines += ["    ChoraVm constant vm = ChoraVm(address(uint160(uint256(keccak256(\"hevm cheat code\")))));", *[f"    {s}" for s in poc.get("state", [])], "", "    function setUp() public {"]
    if fork := poc.get("fork"):
        lines.append(f'        vm.createSelectFork(vm.envString("{fork["rpc_env"]}"), {fork["block"]});')
    lines += [f"        {s}" for s in poc["setup"]]
    lines += ["    }", "", "    function test_badDebtBuildsUp() public {", "        uint256 start = block.number;"]
    block = 0
    for step in steps(market, run):
        if step.block != block:
            block = step.block
            lines.append(f"        vm.roll(start + {block});")
        if step.call in ("pays", "does_not_pay"):
            price = poc["auction_price"].replace("{position}", str(step.position))
            limit = max(0, int((step.worth or 0) * WAD))
            lines.append(f'        require({price} < {limit}, "buying does not pay now");' if step.call == "pays" else f'        require({price} >= {limit}, "a liquidator would have bought earlier");')
            continue
        text = poc["calls"][step.call]
        if step.price is not None:
            text = text.replace("{price}", str(int(step.price * WAD)))
        lines.append("        " + text.replace("{position}", str(step.position)))
    limit = int(market["tolerated_bad_debt"] * WAD)
    lines += [f'        require({poc["bad_debt"]} > {limit}, "no bad debt");', "    }", "}", ""]
    return "\n".join(lines)


def reproduce(project: Path, test: Path, timeout: float = 300, rpc_env: str | None = None) -> tuple[bool, str]:
    """Runs one test file with Foundry. Returns whether it passed, and why not."""
    forge = shutil.which("forge") or shutil.which("forge", path=str(Path.home() / ".foundry/bin"))
    if not forge:
        raise ChoraError("econ.foundry", "Foundry is not installed")
    kept = {k: v for k, v in os.environ.items() if k in {"PATH", "HOME", "TMPDIR", "FOUNDRY_OFFLINE", rpc_env}}
    # A project may turn FFI on for itself, and its tests would then run commands on this machine.
    try:
        config = json.loads(subprocess.run([forge, "config", "--root", str(project), "--json"], capture_output=True, text=True, timeout=60, check=False, env=kept).stdout)
        safe = config["ffi"] is False
    except (ValueError, KeyError, TypeError, subprocess.TimeoutExpired):
        safe = False
    if not safe:
        return False, "the project turns FFI on, or its foundry.toml cannot be read, so its code was not run"
    try:
        done = subprocess.run([forge, "test", "--root", str(project), "--match-path", str(test.relative_to(project)), "--json"], capture_output=True, text=True, timeout=timeout, check=False, env=kept)
    except subprocess.TimeoutExpired:
        return False, f"the test was stopped after {timeout:g} s"
    try:
        suites = json.loads(done.stdout.strip().splitlines()[-1])
        results = [r for s in suites.values() for r in s["test_results"].values()]
    except (ValueError, IndexError, KeyError, AttributeError):
        return False, "the test did not compile or start: " + (done.stderr or done.stdout).strip()[-400:]
    if results and all(r["status"] == "Success" for r in results):
        return True, "the Foundry test passed"
    return False, "the Foundry test failed: " + str(next((r.get("reason") for r in results if r["status"] != "Success"), "no test ran"))


def sweep_of(market: dict[str, Any], runs: int = RUNS) -> dict[str, Any]:
    return {"schema": "chora.sweep-v2", "seeds": {"first": 0, "count": runs}, "window": max(WINDOW, 4 * market["oracle"]["heartbeat_blocks"] + 2 * market["auction"]["duration_blocks"])}


def hunt(market: dict[str, Any], out: Path, project: Path | None = None, key: Ed25519PrivateKey | None = None, runs: int = RUNS) -> dict[str, Any]:
    """Sweeps the market and, after a breach, tries to reproduce it. Writes ``run/`` and ``finding.json``.
    Without a project the test is only written to ``out``, for a caller that runs it confined."""
    model = to_model(market)
    models.compile_model(model)
    spec = sweep_of(market, runs)
    run = run_sweep(model, spec, key)
    run.save(out / "run")
    finding: dict[str, Any] = {"schema": "chora.econ-finding-v1", "status": "none", "market_sha256": digest(market), "model_sha256": digest(model), "receipt_sha256": digest(run.receipt), "why": f"no bad debt in {runs} runs", "test": None}
    if (found := run.receipt["finding"]) is not None:
        if run.receipt["invalid"]:
            raise ChoraError("econ.invalid", f"the model's numbers cannot be trusted: {found['reason']}")
        finding |= {"status": "model_result", "seed": found["seed"], "block": found["tick"], "bad_debt": found["measured"], "why": "no Foundry project was given, so nothing was reproduced"}
        if market.get("poc") and project is None:
            test = out / f"Chora_{digest(run.receipt)[:12]}.t.sol"
            test.write_text(to_test(market, run), encoding="utf-8")
            finding["test"] = str(test)
        elif market.get("poc") and project is not None:
            test = project.resolve() / "test" / f"Chora_{digest(run.receipt)[:12]}.t.sol"
            test.parent.mkdir(parents=True, exist_ok=True)
            test.write_text(to_test(market, run), encoding="utf-8")
            passed, why = reproduce(project.resolve(), test, rpc_env=market["poc"].get("fork", {}).get("rpc_env"))
            finding |= {"status": "reproduced" if passed else "model_result", "why": why, "test": str(test)}
    schema.check("chora.econ-finding-v1", finding)
    (out / "finding.json").write_text(dumps(finding), encoding="utf-8")
    return finding
