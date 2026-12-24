---
type: reference
title: Command line
description: The commands of chora and chora-cli with their exit codes, environment settings, input files and output files.
tags: [cli, commands, exit-codes, configuration, environment]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-61156e8f009f3e0ee41a611f
    resource: repo://python/chora/cli.py
  - id: openwiki-source-2f6cb6313144b658a5bce2d8
    resource: repo://python/chora/files.py
  - id: openwiki-source-652e88d5b7e8ac77024aec9a
    resource: repo://python/chora/keys.py
  - id: openwiki-source-4b35f0436fbb2491328c7580
    resource: repo://python/chora/sweep.py
  - id: openwiki-source-b20912e761ca974562bc4505
    resource: repo://src/cli/main.cpp
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Command line

There are two programs. `chora` comes with the Python package and does the work. `chora-cli` is a small C++ program that
needs neither Python nor a display; it knows only `version` and `selftest`.

## Output and exit codes of `chora`

Results go to standard output as JSON. Refusals go to standard error as `{"error": code, "detail": text}`.

| Code | Meaning |
|---|---|
| 0 | done and approved |
| 1 | done, but not approved: a breach, a limit passed, a layout that did not converge, a finding |
| 2 | refused: bad input, a check that could not run, or wrong use of the command |

Scripts should tell 1 and 2 apart. Code 1 is an answer; with code 2 there is none.

## Commands

| Command | Does | Code 1 when |
|---|---|---|
| `validate MODEL` | checks units, names, ledgers and step size | the step is too large or the start already breaks a rule |
| `sweep MODEL SWEEP --out DIR` | runs many seeds and explains the first failure | the receipt is not approved |
| `verify-receipt DIR --trusted FILE` | checks signature and files, and runs the sweep again | the receipt is genuine but not approved |
| `keygen PATH` | writes a private key and prints its entry for the trusted keys | never |
| `layout-graph EDGES` | places the nodes of a graph | the layout did not converge |
| `solve-field FIELD` | heat, sound, or a board with a STEP file | the status is not `OK` or a limit is passed |
| `hunt-econ MARKET --out DIR` | looks for bad debt in a lending market | there is bad debt, reproduced or only in the model |
| `check-workers WORKERS` | predicts failures of a worker pool | the pool fails in some run |
| `read-sketch DRAWING` | turns a drawing into a model or field and lists the guesses | something had to be guessed |
| `render SOURCE` | draws a run, model, field or graph as PNG | never |
| `sim-card DIR --trusted FILE --out DIR` | verifies a sweep and writes a card for Modulo's inbox | never |
| `serve` | starts the [MCP server](../integrations/mcp-server.md); with `--trusted` also the [gate](../integrations/gate-and-cards.md) | never |

`chora COMMAND --help` lists the options. Some that matter:

- `--key` signs the receipt of `sweep`, `hunt-econ` and `check-workers`. An unsigned receipt cannot be verified later.
- `--no-replay` makes `verify-receipt` check only signature and files. It is faster and proves less.
- `--out` of `layout-graph` and `solve-field` writes a canvas file, or an Arrow table when the name ends in `.arrow`.
  `solve-field` writes it only when the status is `OK`.
- `--project` lets `hunt-econ` write its test into a Foundry project and run it. That runs the project's code; see
  [Bridges](../integrations/bridges.md) for the limits.

## Settings

| Variable | Default | Effect |
|---|---|---|
| `CHORA_THREADS` | 3, or fewer on a smaller machine | threads, 1 to 256; `--threads` goes first |
| `CHORA_MEMORY_MB` | 1024 | a sweep that would need more is refused before it starts |
| `CHORA_SIGNING_KEY` | none | key with which `serve` signs receipts |
| `CHORA_STEP_PYTHON` | this Python | interpreter that has the CAD kernel |

The number of threads changes the time, never the result.

## Input files

Models, sweeps, markets, worker pools, fields and boards can be JSON or TOML; both give the same digest. A document has at
most 4 MiB. Each names its schema, for example `"schema": "chora.model-v2"`. Edge tables are Parquet or Arrow files.

Examples of every kind are in `examples/`.

## Example

```sh
chora keygen key.pem > trusted.json
chora sweep examples/models/lending_cascade.json examples/sweeps/lending_cascade.json --out run --key key.pem
chora verify-receipt run --trusted trusted.json
```

`keygen` refuses to overwrite an existing file and makes the key readable by its owner only. The key is not encrypted, so
keep it out of repositories.

## Adding a command

Write a function that takes the parsed arguments and returns 0 or 1, and register it in `parser()` in
`python/chora/cli.py`. Raise `ChoraError` for a refusal; `main` turns it into code 2. Import heavy modules inside the
function, as the others do, so that the other commands start fast.

## Related pages

- [Sweeps, causes and signed receipts](../simulation/sweeps-and-receipts.md)
- [MCP server](../integrations/mcp-server.md)
- [Graph kernel](../graphs/graph-kernel.md)
- [Heat and sound fields](../fields/heat-and-sound.md)
