---
type: operations
title: Build, CI and container
description: How to build the C++ targets, the Python package and the WASM32 version, what each CI job checks, and what the pinned container images contain.
tags: [build, cmake, python, wasm, ci, docker, deployment]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:49:59.503Z
sources:
  - id: openwiki-source-164e2da859b5277df81c7d94
    resource: repo://.github/workflows/ci.yml
  - id: openwiki-source-d44494ef3e497fea81240ef8
    resource: repo://CMakeLists.txt
  - id: openwiki-source-f64f0c505afea7c8a8c748a6
    resource: repo://deploy/Dockerfile
  - id: openwiki-source-05ccef8d4cf1698187f20464
    resource: repo://pyproject.toml
  - id: openwiki-source-4b35f0436fbb2491328c7580
    resource: repo://python/chora/sweep.py
generated: { by: "claude-code", at: "2026-12-24T00:49:59.503Z" }
---

# Build, CI and container

## C++ build

```sh
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
build/chora-cli selftest
```

The build needs CMake 3.22 and a C++17 compiler. Release is the default. Fast-math or FP contraction in the compiler flags
stops the configuration, see [Determinism](../architecture/determinism.md).

| Option | Default | Effect |
|---|---|---|
| `CHORA_BUILD_TESTS` | on | tests |
| `CHORA_BUILD_GL` | on | the EGL renderer `chora_gl`; never built for WASM |
| `CHORA_BUILD_PYTHON` | off | the module `chora._engine`; needs nanobind and Python 3.12 or later |
| `CHORA_BUILD_FUZZERS` | off | libFuzzer targets; needs Clang |

| Target | What it is |
|---|---|
| `chora_core` | the simulator as a shared library (not on Windows and WASM) |
| `chora_core_static` | the same objects as a static library; everything else links this |
| `chora-cli` | small program with `version` and `selftest` |
| `chora_tests` | all tests without the rest |

## Python package

`pip install .` builds the wheel with scikit-build-core and nanobind, both pinned to exact versions in `pyproject.toml`. The
wheel contains the package, the compiled `_engine` and the schemas. The runtime dependencies have only lower bounds, apart from `mcp`,
which stays below 3.

`_engine` links `chora_gl`, so `CHORA_BUILD_GL` must stay on for the Python build.

`schema.py` finds the schemas in the installed package, or in the source folder when the package was not installed.

The extra `test` adds pytest and DuckDB. The CAD kernel for STEP files is a separate, optional install, see
[Heat and sound fields](../fields/heat-and-sound.md).

## WASM32

`sh tests/wasm.sh BUILD_DIR` builds the core with Emscripten and runs its tests under Node. They compare with the same
expected digests as the native builds. The build has no threads, so `parallel` runs everything on one.

## CI

`.github/workflows/ci.yml` runs on pull requests and on pushes to `main`:

| Job | Checks |
|---|---|
| native | gcc and Clang 18 on Linux, Clang on macOS, MSVC on Windows: build and all tests |
| wasm | the core in a pinned Emscripten container without a network |
| fuzz | six targets under the address and undefined-behaviour sanitizers: 1,000,000 inputs each, 100,000 for `graph` |
| container | the pinned image runs the tests offline; the headless image runs read-only without capabilities |

**The Python tests do not run in the CI yet.** Run `pytest` on your machine before you change `python/chora`, the bindings
or a schema.

Pull requests with another base branch than `main` are built as well. A new push cancels the earlier run of a pull request.

## Container

`deploy/Dockerfile` pins the base image by digest and the Debian packages by the date of a snapshot, Mesa among them.

| Stage | Contains |
|---|---|
| `test` | the build and all tests; `CHORA_REQUIRE_EGL=1` turns a missing renderer from a skip into a failure |
| `headless` | `chora-cli` alone on the bare base image |

```sh
docker build -f deploy/Dockerfile --target test -t chora-test . && docker run --rm --network none chora-test
```

## Releases

There is no published image of version 2 yet. Users stay on the image of `v1.0.0`, which the README names by digest. The
version number stands in `CMakeLists.txt`, `pyproject.toml` and `python/chora/__init__.py`; keep the three equal. Receipts
name the engine version, and a replay with another version is refused.

## Related pages

- [Tests, parity and fuzzing](../testing/tests-and-fuzzing.md)
- [Architecture overview](../architecture/overview.md)
