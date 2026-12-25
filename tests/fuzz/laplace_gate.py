#!/usr/bin/env python3
"""Build and run Chora's fuzz targets under Laplace-fuzz (CHORA-209 / LAPLACE-301).

Builds Chora's LLVMFuzzerTestOneInput targets with Laplace's `fuzz/build`,
verifies each built binary against its canonical seeds on the host, and runs
`tools/laplace-fuzz` over the binary geometry (`mesh`), viewport (`viewport`),
and Arrow (`arrow`) loaders (or any requested subset of Chora's fuzz targets).

Examples:
  # Full 1M-iteration CHORA-209 gate under KVM:
  QEMU_ACCEL=kvm python3 tests/fuzz/laplace_gate.py --laplace /path/to/Laplace --out /tmp/chora-laplace

  # Quick smoke check (build + seed replay + 2,000 iterations per loader):
  QEMU_ACCEL=kvm python3 tests/fuzz/laplace_gate.py --laplace /path/to/Laplace --execs 2000 --out /tmp/chora-laplace

  # Build and replay canonical seeds without booting QEMU:
  python3 tests/fuzz/laplace_gate.py --laplace /path/to/Laplace --build-only --out /tmp/chora-laplace
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
LOADER_TARGETS = ("viewport", "arrow", "mesh")
ALL_TARGETS = ("viewport", "arrow", "mesh", "model", "filter", "graph", "sketch")

# Loader targets only depend on these 5 core files, keeping Laplace coverage builds fast.
LOADER_SOURCES = (
    "src/io/viewport.cpp",
    "src/io/arrow.cpp",
    "src/graph/csr.cpp",
    "src/field/voxel.cpp",
    "src/field/heat.cpp",
)

CORE_SOURCES = (
    "src/core/version.cpp",
    "src/dynamics/expr.cpp",
    "src/dynamics/model.cpp",
    "src/dynamics/simulator.cpp",
    "src/dynamics/sweep.cpp",
    "src/field/heat.cpp",
    "src/field/voxel.cpp",
    "src/field/wave.cpp",
    "src/graph/csr.cpp",
    "src/graph/edit.cpp",
    "src/graph/flow.cpp",
    "src/graph/layout.cpp",
    "src/graph/structure.cpp",
    "src/io/arrow.cpp",
    "src/io/viewport.cpp",
    "src/sketch/sketch.cpp",
)


def sources_for(target: str) -> tuple[list[str], list[str]]:
    """Return (source paths relative to REPO_ROOT, extra compiler defines) for a target."""
    if target not in ALL_TARGETS:
        raise ValueError(f"unknown target {target!r}; choose from {', '.join(ALL_TARGETS)}")
    base = ["tests/fuzz/libfuzzer.cpp", "tests/fuzz/targets.cpp"]
    if target in LOADER_TARGETS:
        return base + list(LOADER_SOURCES), ["-DCHORA_FUZZ_LOADERS_ONLY"]
    return base + list(CORE_SOURCES), []


def resolve_laplace(given: Path | None) -> Path:
    """Locate a Laplace checkout containing `fuzz/build` and `tools/laplace-fuzz`."""
    candidates: list[Path] = []
    if given is not None:
        candidates.append(given)
    elif env := os.environ.get("LAPLACE_DIR"):
        candidates.append(Path(env))
    else:
        candidates.append(REPO_ROOT.parent / "Laplace")

    for candidate in candidates:
        root = candidate.expanduser().resolve()
        if (root / "fuzz/build").is_file() and (root / "tools/laplace-fuzz").is_file():
            return root
    tried = ", ".join(str(c) for c in candidates)
    raise FileNotFoundError(f"Laplace checkout with fuzz/build and tools/laplace-fuzz not found (checked: {tried}); pass --laplace DIR or set LAPLACE_DIR")


def ensure_seed_dumper(out_dir: Path, corpus_bin: Path | None, loaders_only: bool) -> Path:
    """Return an up-to-date binary that supports `--dump-seeds TARGET DIR`."""
    if corpus_bin is not None:
        return corpus_bin
    sources = ["tests/fuzz/corpus.cpp", "tests/fuzz/targets.cpp", *(LOADER_SOURCES if loaders_only else CORE_SOURCES)]
    watch = [*sources, "tests/fuzz/targets.h"]
    newest_src = max((REPO_ROOT / p).stat().st_mtime for p in watch)
    dumper = out_dir / "bin" / "chora_seed_dumper"
    for candidate in (REPO_ROOT / "build/tests/test_fuzz_corpus", REPO_ROOT / "build-clang/tests/test_fuzz_corpus", dumper):
        if candidate.is_file() and candidate.stat().st_mtime >= newest_src:
            return candidate
    dumper.parent.mkdir(parents=True, exist_ok=True)
    cxx = os.environ.get("CXX", "g++")
    defines = ["-DCHORA_FUZZ_LOADERS_ONLY"] if loaders_only else []
    cmd = [
        cxx,
        "-std=c++17",
        "-O2",
        "-ffp-contract=off",
        "-fno-fast-math",
        "-fno-associative-math",
        f"-I{REPO_ROOT / 'include'}",
        f"-I{REPO_ROOT / 'src'}",
        f"-I{REPO_ROOT / 'tests/unit'}",
        "-isystem",
        str(REPO_ROOT / "third_party/charta"),
        *defines,
        '-DCHORA_VERSION="laplace-fuzz"',
        *[str(REPO_ROOT / s) for s in sources],
        "-pthread",
        "-o",
        str(dumper),
    ]
    subprocess.run(cmd, check=True)
    return dumper


def dump_seeds(dumper: Path, target: str, seed_dir: Path) -> list[Path]:
    if seed_dir.exists():
        shutil.rmtree(seed_dir)
    seed_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run([str(dumper), "--dump-seeds", target, str(seed_dir)], check=True)
    seeds = sorted(p for p in seed_dir.iterdir() if p.is_file())
    if not seeds:
        raise RuntimeError(f"no seeds were produced for target {target!r}")
    return seeds


def build_target(laplace_dir: Path, target: str, binary: Path) -> None:
    binary.parent.mkdir(parents=True, exist_ok=True)
    sources, defines = sources_for(target)
    cmd = [
        str(laplace_dir / "fuzz/build"),
        str(binary),
        *[str(REPO_ROOT / s) for s in sources],
        "--",
        f"-I{REPO_ROOT / 'include'}",
        f"-I{REPO_ROOT / 'src'}",
        "-isystem",
        str(REPO_ROOT / "third_party/charta"),
        "-ffp-contract=off",
        "-fno-fast-math",
        "-fno-associative-math",
        *defines,
        f'-DCHORA_FUZZ_TARGET="{target}"',
        '-DCHORA_VERSION="laplace-fuzz"',
    ]
    subprocess.run(cmd, check=True)


def verify_stats(target: str, stats: dict[str, Any], min_execs: int) -> None:
    """Validate Laplace-fuzz campaign stats; raise RuntimeError on any crash or divergence."""
    crashes = int(stats.get("unique_crashes", 0))
    verified = list(stats.get("verified_crashes", []))
    execs = int(stats.get("execs", 0))
    edges = int(stats.get("edges", 0))
    if crashes != 0 or verified:
        raise RuntimeError(f"target {target} reported crashes: unique_crashes={crashes}, verified_crashes={verified}")
    if min_execs and execs < min_execs:
        raise RuntimeError(f"target {target} ended early ({execs} < {min_execs} execs; possible snapshot_reset_divergence)")
    if execs > 0 and edges <= 0:
        raise RuntimeError(f"target {target} recorded 0 coverage edges across {execs} execs")


def run_target(
    laplace_dir: Path,
    target: str,
    binary: Path,
    seed_dir: Path,
    out_dir: Path,
    *,
    execs: int,
    seconds: float,
    seed: int,
    mem: str,
    payload_max: int,
    kernel: Path | None,
) -> dict[str, Any]:
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        sys.executable,
        str(laplace_dir / "tools/laplace-fuzz"),
        "--program",
        str(binary),
        "--seeds",
        str(seed_dir),
        "--mutate",
        "bytes",
        "--mem",
        mem,
        "--payload-max",
        str(payload_max),
        "--seed",
        str(seed),
        "--out",
        str(out_dir),
        "--stop-on-crash",
    ]
    if execs:
        cmd += ["--execs", str(execs)]
    if seconds:
        cmd += ["--time", str(seconds)]
    if kernel is not None:
        cmd += ["--kernel", str(kernel)]

    env = os.environ.copy()
    if "QEMU_ACCEL" not in env and os.access("/dev/kvm", os.R_OK | os.W_OK):
        env["QEMU_ACCEL"] = "kvm"
    tcg_wrapper = laplace_dir / "tools/qemu-tcg-max"
    if "QEMU" not in env and tcg_wrapper.is_file():
        env["QEMU"] = str(tcg_wrapper)

    subprocess.run(cmd, env=env, check=True)
    stats_path = out_dir / "stats.json"
    stats = json.loads(stats_path.read_text(encoding="utf-8"))
    verify_stats(target, stats, execs if not seconds else 0)
    return stats


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description="Build and run Chora binary loader fuzz targets under Laplace-fuzz.")
    ap.add_argument("--laplace", type=Path, help="path to KrasForge/Laplace checkout (default: $LAPLACE_DIR or ../Laplace)")
    ap.add_argument("--targets", default=",".join(LOADER_TARGETS), help=f"comma-separated targets (default: {','.join(LOADER_TARGETS)}; all: {','.join(ALL_TARGETS)})")
    ap.add_argument("--out", type=Path, required=True, help="output directory for binaries, seeds, campaign outputs and summary.json")
    ap.add_argument("--execs", type=int, default=1_000_000, help="iterations per target (default: 1000000; 0 to use --time only)")
    ap.add_argument("--time", type=float, default=0.0, help="wall-clock seconds budget per target (optional)")
    ap.add_argument("--seed", type=int, default=1, help="deterministic mutation RNG seed (default: 1)")
    ap.add_argument("--mem", default="256M", help="Laplace guest memory (default: 256M)")
    ap.add_argument("--payload-max", type=int, default=4096, help="maximum mutated payload length in bytes (default: 4096)")
    ap.add_argument("--kernel", type=Path, help="override Laplace kernel image path passed to tools/laplace-fuzz")
    ap.add_argument("--corpus-bin", type=Path, help="existing test_fuzz_corpus binary used to dump canonical seeds")
    ap.add_argument("--build-only", action="store_true", help="compile targets with Laplace fuzz/build and replay seeds without booting QEMU")
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    targets = [t.strip() for t in args.targets.split(",") if t.strip()]
    if not targets:
        print("laplace_gate: at least one target is required", file=sys.stderr)
        return 2
    for t in targets:
        if t not in ALL_TARGETS:
            print(f"laplace_gate: unknown target '{t}'; choose from {', '.join(ALL_TARGETS)}", file=sys.stderr)
            return 2
    if not args.build_only and args.execs <= 0 and args.time <= 0:
        print("laplace_gate: give --execs > 0 or --time > 0 (or pass --build-only)", file=sys.stderr)
        return 2

    try:
        laplace_dir = resolve_laplace(args.laplace)
    except FileNotFoundError as exc:
        print(f"laplace_gate: {exc}", file=sys.stderr)
        return 2

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    loaders_only = all(t in LOADER_TARGETS for t in targets)
    dumper = ensure_seed_dumper(out_dir, args.corpus_bin, loaders_only)

    summary: dict[str, Any] = {
        "laplace": str(laplace_dir),
        "build_only": args.build_only,
        "execs_budget": args.execs,
        "time_budget": args.time,
        "targets": {},
    }

    for target in targets:
        seed_dir = out_dir / "seeds" / target
        binary = out_dir / "bin" / f"chora_fuzz_{target}"
        print(f"==> [{target}] dumping seeds")
        seeds = dump_seeds(dumper, target, seed_dir)
        print(f"==> [{target}] building with {laplace_dir / 'fuzz/build'}")
        build_target(laplace_dir, target, binary)
        print(f"==> [{target}] replaying {len(seeds)} canonical seed(s) on host")
        subprocess.run([str(binary), *[str(s) for s in seeds]], check=True)
        entry: dict[str, Any] = {"binary": str(binary), "seeds": len(seeds), "host_seed_replay": "ok"}
        if not args.build_only:
            print(f"==> [{target}] running laplace-fuzz (execs={args.execs}, time={args.time})")
            stats = run_target(
                laplace_dir,
                target,
                binary,
                seed_dir,
                out_dir / "runs" / target,
                execs=args.execs,
                seconds=args.time,
                seed=args.seed,
                mem=args.mem,
                payload_max=args.payload_max,
                kernel=args.kernel,
            )
            entry["stats"] = {k: stats[k] for k in ("execs", "wall_s", "edges", "corpus", "unique_crashes", "verified_crashes", "seed") if k in stats}
            print(
                f"==> [{target}] clean: {stats['execs']} execs in {stats['wall_s']} s, "
                f"{stats['edges']} edges, corpus {stats['corpus']}, 0 crashes"
            )
        summary["targets"][target] = entry

    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f"laplace_gate: passed ({', '.join(targets)}) -> {out_dir / 'summary.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
