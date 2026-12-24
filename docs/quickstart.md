---
type: guide
title: Quickstart
description: What Chora is, how to build it and run a first simulation, and which page of this wiki answers which task.
tags: [quickstart, overview, navigation, setup]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-05ccef8d4cf1698187f20464
    resource: repo://pyproject.toml
  - id: openwiki-source-61156e8f009f3e0ee41a611f
    resource: repo://python/chora/cli.py
  - id: openwiki-source-23775c3de52f3ab95a13cb8b
    resource: repo://README.md
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Quickstart

Chora simulates dynamical systems so that every result can be repeated bit for bit. You describe a system, such as a
lending market, a worker pool, a graph or a heated circuit board. Chora runs it, checks its own balances, and answers with a
verdict that others can verify.

This wiki describes version 2. Version 1 checked building layouts. It stays available as tag `v1.0.0` with a pinned image
for the projects that still use it and for old receipts.

## Build

For the C++ part you need CMake, Ninja and a C++17 compiler:

```sh
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
build/chora-cli selftest
```

For the command `chora` you also need Python 3.12 or later:

```sh
python -m venv .venv && . .venv/bin/activate
pip install '.[test]'
pytest
```

## First runs

```sh
chora validate examples/models/coupled_tanks.json
chora check-workers examples/workers/retry_storm.json
chora solve-field examples/fields/sealed_board.json
```

The second and third are meant to fail: a pool that collapses under its retries, and a board that runs away thermally. The
command prints the reason as JSON and ends with status 1. Status 2 would mean that the input was refused.

A signed result that others can check:

```sh
chora keygen key.pem > trusted.json
chora sweep examples/models/lending_cascade.json examples/sweeps/lending_cascade.json --out run --key key.pem
chora verify-receipt run --trusted trusted.json
```

Keep `key.pem` out of the repository.

## Where to read on

| You want to | Read |
|---|---|
| understand the parts and where code belongs | [Architecture overview](architecture/overview.md) |
| know why two machines give equal bits, or change numerical code | [Determinism and state history](architecture/determinism.md) |
| load tables or draw on a canvas | [Arrow tables and viewport buffers](architecture/data-and-buffers.md) |
| write or debug a model | [Models and the tick](simulation/models.md) |
| run many seeds, find a cause, verify a receipt | [Sweeps, causes and signed receipts](simulation/sweeps-and-receipts.md) |
| lay out or measure a graph | [Graph kernel](graphs/graph-kernel.md) |
| solve heat or sound, or check a board | [Heat and sound fields](fields/heat-and-sound.md) |
| connect an audit, a worker pool or a board design | [Bridges to other systems](integrations/bridges.md) |
| let an agent use Chora | [MCP server](integrations/mcp-server.md) |
| stop a change whose simulation fails, or show a failure to a person | [Praxis gate and failure cards](integrations/gate-and-cards.md) |
| run or draw something in a browser, or read a drawing | [Browser module, canvas and drawings](browser/canvas-and-drawings.md) |
| look up a command, exit code or setting | [Command line](operations/command-line.md) |
| build a package or image, or fix the CI | [Build, CI and container](operations/build-ci-and-deployment.md) |
| add a test or a fuzz target | [Tests, parity and fuzzing](testing/tests-and-fuzzing.md) |

## Before you change code

- Results must not change by accident. If a digest in `tests/determinism/expected.txt` differs, find out why first.
- The core opens no files and links no display or GPU library.
- Refuse input that is incomplete, and name what is missing. Do not fill it in.
- Run `ctest` and `pytest`. The CI runs both in the pinned container.
