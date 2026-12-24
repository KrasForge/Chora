import copy
import shutil
import subprocess
from pathlib import Path

import pytest

from chora import cli
from chora.bridges import audit_econ
from chora.canonical import loads
from chora.errors import ChoraError

ROOT = Path(__file__).parents[2] / "examples/markets"
FIXTURE = Path(__file__).parent / "fixtures/vault"
BROKEN = loads((ROOT / "lagging_vault.json").read_text())
FIXED = loads((ROOT / "fixed_vault.json").read_text())
FORGE = shutil.which("forge") or shutil.which("forge", path=str(Path.home() / ".foundry/bin"))
foundry = pytest.mark.skipif(not FORGE, reason="Foundry is not installed")


@pytest.fixture
def project(tmp_path):
    return Path(shutil.copytree(FIXTURE, tmp_path / "vault"))


@foundry
def test_the_seeded_bug_is_found_and_reproduced(project, tmp_path):
    finding = audit_econ.hunt(BROKEN, tmp_path / "out", project)
    assert finding["status"] == "reproduced" and finding["bad_debt"] > 1
    assert loads((tmp_path / "out/finding.json").read_text()) == finding
    # On the fixed contracts somebody would have bought before the debt went bad.
    test = Path(finding["test"])
    test.write_text(test.read_text().replace("LaggingVault", "FixedVault"))
    passed, why = audit_econ.reproduce(project, test)
    assert not passed and "a liquidator would have bought earlier" in why


def test_the_fixed_vault_has_no_finding(project, tmp_path):
    finding = audit_econ.hunt(FIXED, tmp_path / "out", project)
    assert (finding["status"], finding["test"]) == ("none", None) and not list((project / "test").glob("Chora_*"))


@foundry
def test_three_fuzzed_calls_miss_it(project):
    done = subprocess.run([FORGE, "test", "--root", str(project), "--match-contract", "ThreeCallsTest"], capture_output=True, text=True, check=False)
    assert done.returncode == 0 and "runs: 5000" in done.stdout


@foundry
def test_what_the_contracts_do_not_show_is_no_finding(project, tmp_path):
    other = copy.deepcopy(BROKEN)
    other["poc"] = FIXED["poc"]  # the model describes other contracts than the test runs
    assert audit_econ.hunt(other, tmp_path / "out", project)["status"] == "model_result"


def test_without_a_project_it_stays_a_model_result(tmp_path):
    finding = audit_econ.hunt(BROKEN, tmp_path / "out")
    assert finding["status"] == "model_result" and "function test_badDebtBuildsUp" in Path(finding["test"]).read_text()


@foundry
def test_a_project_cannot_run_commands(project, tmp_path):
    (project / "foundry.toml").write_text((project / "foundry.toml").read_text().replace("[fuzz]", "ffi = true\n\n[fuzz]", 1))
    test = project / "test/Ffi.t.sol"
    test.write_text(
        'pragma solidity 0.8.28; interface Vm { function ffi(string[] calldata) external returns (bytes memory); }'
        'contract T { function test_ffi() public { string[] memory c = new string[](2); c[0] = "touch"; c[1] = "ran"; Vm(address(uint160(uint256(keccak256("hevm cheat code"))))).ffi(c); } }'
    )
    assert audit_econ.reproduce(project, test)[0] is False and not (project / "ran").exists()


def test_missing_values_are_named_and_not_filled_in():
    market = copy.deepcopy(BROKEN)
    del market["oracle"]["heartbeat_blocks"], market["liquidator"]["gas_cost"], market["auction"]
    with pytest.raises(ChoraError) as e:
        audit_econ.to_model(market)
    assert e.value.code == "econ.missing" and all(n in e.value.detail for n in ("oracle.heartbeat_blocks", "liquidator.gas_cost", "auction"))


def test_a_pinned_fork_is_written_into_the_test(tmp_path):
    market = copy.deepcopy(BROKEN)
    market["poc"]["fork"] = {"rpc_env": "MAINNET_RPC_URL", "block": 19000000}
    from chora.sweep import run_sweep

    run = run_sweep(audit_econ.to_model(market), {"schema": "chora.sweep-v2", "seeds": {"count": 1000}, "window": 320})
    assert 'vm.createSelectFork(vm.envString("MAINNET_RPC_URL"), 19000000);' in audit_econ.to_test(market, run)


def test_command_line(tmp_path, capsys):
    assert cli.main(["hunt-econ", str(ROOT / "lagging_vault.json"), "--out", str(tmp_path), "--runs", "1000"]) == 1
    assert '"model_result"' in capsys.readouterr().out
