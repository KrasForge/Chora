---
type: testing
title: Tests, parity and fuzzing
description: What the C++ tests, the parity digests, the fuzz targets and the Python tests prove, how to run each, and where a new test belongs.
tags: [testing, parity, fuzzing, sanitizers, pytest, ctest]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-f64f0c505afea7c8a8c748a6
    resource: repo://deploy/Dockerfile
  - id: openwiki-source-e57ffe25d8098a66be7ecac3
    resource: repo://deploy/smoke.py
  - id: openwiki-source-6f06eae608790c2b7a2f6096
    resource: repo://python/tests/test_audit_econ.py
  - id: openwiki-source-904b69c2853305a64569cecc
    resource: repo://python/tests/test_field.py
  - id: openwiki-source-fa68239bf614d837d7e5522c
    resource: repo://tests/CMakeLists.txt
  - id: openwiki-source-ce5ffcd72fdc867549fcd4a5
    resource: repo://tests/determinism/test_parity.cpp
  - id: openwiki-source-e4905bc805fe4466c874d499
    resource: repo://tests/fuzz/libfuzzer.cpp
  - id: openwiki-source-5f703d227c87b14a20a32496
    resource: repo://tests/fuzz/targets.cpp
  - id: openwiki-source-ea37567a0e0cd5efd951bfdb
    resource: repo://tests/unit/test_render.cpp
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Tests, parity and fuzzing

| Layer | Proves | Run |
|---|---|---|
| C++ unit tests | parts of the core give right values and refuse bad input | `ctest --test-dir build` |
| Parity test | equal bits on every platform | part of `ctest`, also under WASM |
| Link test | the core needs no display or GPU library | part of `ctest` on Linux |
| Fuzz targets | hostile input ends in an error, not in undefined behaviour | separate build with Clang |
| Browser tests | the WebAssembly module gives the digests of the native engine | `node --test web/test/*.test.js` |
| Image test | the published image works offline within 1.5 GB | `deploy/smoke.sh IMAGE` |
| Python tests | documents, receipts, bridges and commands work as a whole | `pytest` |

## C++ tests

Each file `tests/unit/test_NAME.cpp` is a program of its own, registered with `chora_test(NAME)` in `tests/CMakeLists.txt`.
`tests/unit/check.h` has the few helpers: `CHECK`, `rejection` for the code of an expected error, and `finish`. There is no
test framework.

The numerical tests compare with known answers where they exist: closed-form solutions for heat and sound, error bounds for
the elementary functions.

The render test is skipped where EGL is missing. `CHORA_REQUIRE_EGL=1` turns that skip into a failure; the container sets it.

Run one test with `ctest --test-dir build -R heat --output-on-failure`.

## Parity

`tests/determinism/test_parity.cpp` prints digests of a noisy system, two example models, graph results and field results,
and compares them with `tests/determinism/expected.txt`. See [Determinism](../architecture/determinism.md) for what to do
when they change.

Results from new numerical code belong into this test. A unit test with a tolerance does not notice a last bit that differs
between compilers.

## Fuzzing

| Target | Input |
|---|---|
| `viewport` | bytes of a canvas buffer |
| `arrow` | the structures that a hostile producer could hand over |
| `model` | text of a model, then a few ticks of it |
| `filter` | text of a filter over a small table |
| `graph` | edges of a small graph: layout and all measures |
| `mesh` | triangles for the voxelizer, then heat in the result |
| `sketch` | text of a drawing |

A `chora::Error` is the expected answer to bad input. Anything else is a finding: a crash, a sanitizer report, or one of the
targets' own checks, such as an edge between two components.

```sh
CC=clang CXX=clang++ cmake -S . -B build-fuzz -DCHORA_BUILD_FUZZERS=ON -DCHORA_BUILD_GL=OFF
cmake --build build-fuzz --target fuzz_mesh
mkdir corpus && CHORA_FUZZ_SEEDS=corpus build-fuzz/tests/fuzz_mesh
build-fuzz/tests/fuzz_mesh -runs=1000000 -max_len=4096 corpus
```

The first call with `CHORA_FUZZ_SEEDS` only writes the seeds and exits. The normal test `fuzz_corpus` replays the seeds in
every build, so they never go stale, and accepts `--dump-seeds TARGET DIR` to write a target's canonical seeds for external
fuzzers.

### Laplace-fuzz gate

The binary loader targets (`viewport`, `arrow`, and `mesh`) can also run under `Laplace-fuzz` (`KrasForge/Laplace`,
`fuzz/build` + `tools/laplace-fuzz`) via `tests/fuzz/laplace_gate.py`. It compiles each target with Laplace's coverage
instrumentation and UBSan trap checks, replays the canonical seeds on the host, and executes `tools/laplace-fuzz` in a
pinned Laplace guest (using KVM when `/dev/kvm` is accessible, or Laplace's `tools/qemu-tcg-max` wrapper under TCG):

```sh
# Full 1M-iteration gate over viewport, arrow, and mesh:
python3 tests/fuzz/laplace_gate.py --laplace /path/to/Laplace --execs 1000000 --out /tmp/chora-laplace

# Quick smoke check (2,000 iterations per loader):
python3 tests/fuzz/laplace_gate.py --laplace /path/to/Laplace --execs 2000 --out /tmp/chora-laplace

# Compile and replay canonical seeds on the host without booting QEMU:
python3 tests/fuzz/laplace_gate.py --laplace /path/to/Laplace --build-only --out /tmp/chora-laplace
```

`.github/workflows/laplace-fuzz.yml` provides the matching manual CI workflow (`workflow_dispatch`) with configurable
`targets`, `execs`, `laplace_ref`, and `seed` inputs.

A new target needs a function and seeds in `tests/fuzz/targets.cpp`, its name in `fuzzTargets()` and in
`CHORA_FUZZ_TARGETS`, and an entry in the matrix of the CI. The model target leaves out large models and those with arrival
rates, because they are slow and not wrong.

## Python tests

Install the package with the extra `test`, then run `pytest`. The CI runs them in the pinned container, without a network. Some parts are
skipped when a tool is missing: Foundry for the generated economic tests, and the CAD kernel for the STEP assembly
(set `CHORA_STEP_PYTHON`).

Tests worth reading first, because they state what the system promises:

- `test_sweep.py`: changed files and signed false statements are noticed, and the named cause prevents the breach on replay.
- `test_audit_econ.py`: a seeded bug is found and reproduced, and the repaired vault has no finding.
- `test_gate.py`: forged, foreign and looser receipts do not pass.
- `test_mcp.py`: a real server with cancelled calls, tokens and certificates. Its cancel tests look for Chora's job
  processes on the whole machine, so do not run it beside other tests that start jobs.
- `test_model.py`: schema and engine know the same fields.
- `test_table.py`: buffers are used in place, and damaged files are refused.

## Benchmarks

The scripts in `benchmarks/` measure loading, layout and sweeps against stated limits. They are not part of the CI. The
README names the hardware for its figures.

## Related pages

- [Determinism and state history](../architecture/determinism.md)
- [Build, CI and container](../operations/build-ci-and-deployment.md)
