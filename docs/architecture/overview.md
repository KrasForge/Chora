---
type: architecture
title: Architecture overview
description: The layers of Chora v2, what each one owns, how a request runs from a document to a verdict, and the rules that hold everywhere.
tags: [architecture, layers, invariants, error-handling]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-d44494ef3e497fea81240ef8
    resource: repo://CMakeLists.txt
  - id: openwiki-source-dc7f837d1622651e6feab9c9
    resource: repo://include/chora/core/error.h
  - id: openwiki-source-a12023166298de5267787066
    resource: repo://python/chora/canonical.py
  - id: openwiki-source-ce40865d76d82bee2c869b27
    resource: repo://python/chora/errors.py
  - id: openwiki-source-2f6cb6313144b658a5bce2d8
    resource: repo://python/chora/files.py
  - id: openwiki-source-f33dc9d9547d72aaff6852ed
    resource: repo://python/chora/model.py
  - id: openwiki-source-23775c3de52f3ab95a13cb8b
    resource: repo://README.md
  - id: openwiki-source-1dd0681f63fc6b1985e68d67
    resource: repo://src/python/module.cpp
  - id: openwiki-source-fa68239bf614d837d7e5522c
    resource: repo://tests/CMakeLists.txt
  - id: openwiki-source-6bfa77a80e9b3d39d6463642
    resource: repo://tests/links.sh
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Architecture overview

Chora takes a description of a system, simulates it, and answers with a verdict that somebody else can check. The
engine is C++17. Python reads files, checks documents, signs receipts and offers the command line.

```text
chora (command line), chora serve (MCP)      python/chora/cli.py, python/chora/mcp/
  gate, card, sources, service, pictures     python/chora/
  bridges: audit_econ, praxis_queue,         python/chora/bridges/
           morphe_thermal
  sweep, field, model, table, keys, schema   python/chora/
  _engine (nanobind)                         src/python/
chora_core (C++17)                           include/chora/, src/
  dynamics   models, sweeps, causes
  graph      layout, structure, flows
  field      heat, sound, voxels
  io         Arrow, viewport
  sketch     drawings into models and fields
  core       numbers, state, rewind, hashes
chora_gl (separate)                          src/render_gl/
chora.wasm and its views (separate)          src/wasm/, web/
```

## Who owns what

| Layer | Owns | Does not do |
|---|---|---|
| `chora_core` | all numerical work and its checks | open files, link display or GPU libraries |
| `chora_gl` | pictures through surfaceless EGL | simulate |
| `chora.wasm`, `web/` | the same core in a browser, and WebGL2 views | anything that needs a server |
| `_engine` | passing data between C++ and Python | decide anything |
| `python/chora` | files, schemas, canonical JSON, signatures, verdicts | numerical simulation |
| MCP server, gate | who may ask, isolation of each call, the limits of a contract | trust a receipt without a second run |
| bridges | translating a problem of another system into a model or field, and its answer back | new solvers |

`chora_core` links only the C and C++ runtime (CHORA-INV-02). `tests/links.sh` checks this with `ldd` on Linux. That is
what lets `chora-cli` run on a bare base image without Mesa and Python.

## From a document to a verdict

`chora sweep model.json sweep.json --out run` shows the usual path:

1. `files.read_document` reads JSON or TOML up to 4 MiB and refuses duplicate keys and numbers that are not finite.
2. `schema.check` compares the document with its JSON Schema in `schemas/`.
3. `_engine.Model.parse` checks what a schema cannot: names, units, cycles.
4. The engine runs and returns numbers with a status.
5. Python builds the verdict, checks it against its own schema, and signs it when a key is given.
6. The command prints JSON and ends with 0, 1 or 2.

Fields and boards take the same path with `field.solve` or `morphe_thermal.check_file` in place of the model. Graphs
An agent asks for the same through the [MCP server](../integrations/mcp-server.md), and Praxis through the
[gate](../integrations/gate-and-cards.md). Both run each question in a process of its own. Graphs
start from a table instead of a document, see [Arrow tables and viewport buffers](data-and-buffers.md).

## Rules that hold everywhere

- **Equal bits.** Results do not depend on the platform or on the number of threads. See
  [Determinism](determinism.md).
- **Balances are checked.** Models with ledgers, heat, sound and graph flows compare what goes in, comes out and stays
  (CHORA-INV-05). A result that does not add up gets an error status and is never approved.
- **Refuse, do not guess.** Missing values are named, not filled in. A bad input raises an error with a stable code
  such as `model.unit` or `field.cfl`, and a text for people.
- **One error type.** `chora::Error` carries code and detail. `_engine` turns it into `EngineError`, and
  `engine_errors()` turns that into `ChoraError` with the same code. The command line prints it and ends with status 2.
- **No code in data.** Formulas and filters are parsed into a fixed list of instructions. Nothing calls `eval`.

A refusal differs from a failed check. A refusal means that the question could not be answered. A status such as `BREACH`
or `THERMAL_RUNAWAY` is an answer.

## Where to add things

| Change | Start in |
|---|---|
| A function in formulas | `src/dynamics/expr.cpp`, `include/chora/dynamics/expr.h` |
| A measure of graphs | `include/chora/graph/structure.h`, `src/python/graphs.cpp` |
| A new kind of document | `schemas/`, a module in `python/chora`, a command in `cli.py` |
| A link to another system | `python/chora/bridges/` |

A new source file of the core must be listed in `CHORA_CORE_SOURCES` in `CMakeLists.txt`. The fuzzers build from that
list too.

## State of version 2

Version 1 checked building layouts and stays available as tag `v1.0.0` with its pinned image. A project that uses it stays
on that image until it moves to version 2, and old receipts are verified with it.

## Related pages

- [Determinism and state history](determinism.md)
- [Arrow tables and viewport buffers](data-and-buffers.md)
- [MCP server](../integrations/mcp-server.md)
- [Praxis gate and failure cards](../integrations/gate-and-cards.md)
- [Browser module, canvas and drawings](../browser/canvas-and-drawings.md)
- [Command line](../operations/command-line.md)
