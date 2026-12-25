"""Unit and stub-integration tests for `tests/fuzz/laplace_gate.py` (CHORA-209)."""

from __future__ import annotations

import importlib.util
import json
import stat
import subprocess
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
GATE_PATH = REPO_ROOT / "tests/fuzz/laplace_gate.py"


def _load_gate():
    spec = importlib.util.spec_from_file_location("chora_laplace_gate", GATE_PATH)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gate = _load_gate()


def _make_executable(path: Path, body: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return path


def _make_fake_laplace(root: Path, *, stats_override: dict | None = None) -> Path:
    """Create a stub Laplace checkout with `fuzz/build`, `tools/laplace-fuzz`, and `tools/qemu-tcg-max`."""
    _make_executable(
        root / "fuzz/build",
        "#!/usr/bin/env python3\n"
        "import os, stat, sys\n"
        "from pathlib import Path\n"
        "out = Path(sys.argv[1])\n"
        "out.parent.mkdir(parents=True, exist_ok=True)\n"
        "out.write_text(\n"
        "    '#!/usr/bin/env python3\\n'\n"
        "    'import sys\\n'\n"
        "    'assert len(sys.argv) > 1\\n'\n"
        "    'for p in sys.argv[1:]:\\n'\n"
        "    '    with open(p, \"rb\") as f: f.read()\\n',\n"
        "    encoding='utf-8',\n"
        ")\n"
        "out.chmod(out.stat().st_mode | stat.S_IXUSR)\n",
    )
    override_json = json.dumps(stats_override or {})
    _make_executable(
        root / "tools/laplace-fuzz",
        "#!/usr/bin/env python3\n"
        "import argparse, json, os\n"
        "from pathlib import Path\n"
        "ap = argparse.ArgumentParser()\n"
        "ap.add_argument('--program', required=True)\n"
        "ap.add_argument('--seeds', required=True)\n"
        "ap.add_argument('--mutate', required=True)\n"
        "ap.add_argument('--mem', required=True)\n"
        "ap.add_argument('--payload-max', type=int, required=True)\n"
        "ap.add_argument('--seed', type=int, required=True)\n"
        "ap.add_argument('--out', required=True)\n"
        "ap.add_argument('--execs', type=int, default=0)\n"
        "ap.add_argument('--time', type=float, default=0.0)\n"
        "ap.add_argument('--kernel')\n"
        "ap.add_argument('--stop-on-crash', action='store_true')\n"
        "a = ap.parse_args()\n"
        "assert Path(a.program).is_file()\n"
        "assert list(Path(a.seeds).iterdir())\n"
        "out = Path(a.out)\n"
        "out.mkdir(parents=True, exist_ok=True)\n"
        "stats = {\n"
        "    'execs': a.execs or 10,\n"
        "    'wall_s': 0.12,\n"
        "    'edges': 42,\n"
        "    'corpus': 7,\n"
        "    'unique_crashes': 0,\n"
        "    'verified_crashes': [],\n"
        "    'seed': a.seed,\n"
        "}\n"
        f"stats.update({override_json})\n"
        "(out / 'stats.json').write_text(json.dumps(stats), encoding='utf-8')\n"
        "(out / 'env.json').write_text(json.dumps({'QEMU': os.environ.get('QEMU', '')}), encoding='utf-8')\n",
    )
    _make_executable(root / "tools/qemu-tcg-max", "#!/bin/sh\nexit 0\n")
    return root


def _make_fake_dumper(path: Path) -> Path:
    return _make_executable(
        path,
        "#!/usr/bin/env python3\n"
        "import sys\n"
        "from pathlib import Path\n"
        "assert len(sys.argv) == 4 and sys.argv[1] == '--dump-seeds'\n"
        "target, out = sys.argv[2], Path(sys.argv[3])\n"
        "out.mkdir(parents=True, exist_ok=True)\n"
        "(out / 'seed0').write_bytes(f'seed-{target}'.encode())\n",
    )


def test_sources_for_loader_vs_full_targets():
    for target in ("viewport", "arrow", "mesh"):
        sources, defines = gate.sources_for(target)
        assert defines == ["-DCHORA_FUZZ_LOADERS_ONLY"]
        assert "tests/fuzz/libfuzzer.cpp" in sources and "tests/fuzz/targets.cpp" in sources
        assert all((REPO_ROOT / s).is_file() for s in sources)

    for target in ("model", "filter", "graph", "sketch"):
        sources, defines = gate.sources_for(target)
        assert defines == []
        assert all((REPO_ROOT / s).is_file() for s in sources)

    with pytest.raises(ValueError, match="unknown target"):
        gate.sources_for("bogus")


def test_resolve_laplace_explicit_env_and_missing(tmp_path, monkeypatch):
    laplace = _make_fake_laplace(tmp_path / "Laplace")
    assert gate.resolve_laplace(laplace) == laplace.resolve()

    monkeypatch.setenv("LAPLACE_DIR", str(laplace))
    assert gate.resolve_laplace(None) == laplace.resolve()

    monkeypatch.setenv("LAPLACE_DIR", str(tmp_path / "missing"))
    with pytest.raises(FileNotFoundError, match="Laplace checkout"):
        gate.resolve_laplace(None)


def test_verify_stats_accepts_clean_and_rejects_failures():
    gate.verify_stats("viewport", {"execs": 1_000_000, "edges": 1200, "unique_crashes": 0, "verified_crashes": []}, 1_000_000)

    with pytest.raises(RuntimeError, match="reported crashes"):
        gate.verify_stats("viewport", {"execs": 50, "edges": 100, "unique_crashes": 1, "verified_crashes": []}, 50)

    with pytest.raises(RuntimeError, match="reported crashes"):
        gate.verify_stats("arrow", {"execs": 50, "edges": 100, "unique_crashes": 0, "verified_crashes": ["crash-1"]}, 50)

    with pytest.raises(RuntimeError, match="ended early"):
        gate.verify_stats("mesh", {"execs": 100, "edges": 100, "unique_crashes": 0, "verified_crashes": []}, 1000)

    with pytest.raises(RuntimeError, match="0 coverage edges"):
        gate.verify_stats("mesh", {"execs": 100, "edges": 0, "unique_crashes": 0, "verified_crashes": []}, 100)


def test_cli_validation_errors(tmp_path, capsys):
    assert gate.main(["--targets", "nope", "--out", str(tmp_path / "out")]) == 2
    assert "unknown target" in capsys.readouterr().err

    assert gate.main(["--execs", "0", "--time", "0", "--out", str(tmp_path / "out")]) == 2
    assert "give --execs > 0" in capsys.readouterr().err

    assert gate.main(["--laplace", str(tmp_path / "absent"), "--out", str(tmp_path / "out")]) == 2
    assert "Laplace checkout" in capsys.readouterr().err


def test_end_to_end_with_stub_laplace_build_only_and_campaign(tmp_path, monkeypatch):
    laplace = _make_fake_laplace(tmp_path / "Laplace")
    dumper = _make_fake_dumper(tmp_path / "dumper")
    monkeypatch.delenv("QEMU", raising=False)

    out_build = tmp_path / "out-build"
    rc = gate.main(["--laplace", str(laplace), "--corpus-bin", str(dumper), "--build-only", "--out", str(out_build)])
    assert rc == 0
    summary_build = json.loads((out_build / "summary.json").read_text(encoding="utf-8"))
    assert summary_build["build_only"] is True
    assert list(summary_build["targets"].keys()) == ["viewport", "arrow", "mesh"]
    assert all(entry["host_seed_replay"] == "ok" and "stats" not in entry for entry in summary_build["targets"].values())

    out_run = tmp_path / "out-run"
    rc = gate.main(["--laplace", str(laplace), "--corpus-bin", str(dumper), "--execs", "500", "--seed", "7", "--out", str(out_run)])
    assert rc == 0
    summary_run = json.loads((out_run / "summary.json").read_text(encoding="utf-8"))
    assert summary_run["build_only"] is False
    for target in ("viewport", "arrow", "mesh"):
        stats = summary_run["targets"][target]["stats"]
        assert stats["execs"] == 500
        assert stats["edges"] == 42
        assert stats["unique_crashes"] == 0
        assert stats["seed"] == 7
        env_seen = json.loads((out_run / "runs" / target / "env.json").read_text(encoding="utf-8"))
        assert env_seen["QEMU"] == str(laplace / "tools/qemu-tcg-max")


def test_crash_from_laplace_fuzz_fails_gate(tmp_path):
    laplace = _make_fake_laplace(tmp_path / "Laplace", stats_override={"unique_crashes": 1, "verified_crashes": ["crash-deadbeef"]})
    dumper = _make_fake_dumper(tmp_path / "dumper")
    with pytest.raises(RuntimeError, match="reported crashes"):
        gate.main(["--laplace", str(laplace), "--corpus-bin", str(dumper), "--targets", "viewport", "--execs", "100", "--out", str(tmp_path / "out")])


def test_corpus_binary_dump_seeds_if_built(tmp_path):
    corpus_bin = REPO_ROOT / "build/tests/test_fuzz_corpus"
    if not corpus_bin.is_file():
        pytest.skip("C++ test_fuzz_corpus not built")
    for target in ("viewport", "arrow", "mesh"):
        seed_dir = tmp_path / target
        seeds = gate.dump_seeds(corpus_bin, target, seed_dir)
        assert len(seeds) >= 1
        assert all(p.stat().st_size > 0 for p in seeds)
    bad = subprocess.run([str(corpus_bin), "--dump-seeds", "not_a_target", str(tmp_path)], capture_output=True, text=True, check=False)
    assert bad.returncode == 2
    assert "unknown fuzz target" in bad.stderr
