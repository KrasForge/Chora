---
type: integration
title: Praxis gate and failure cards
description: How Chora decides for Praxis whether a change may pass, why the contract states the limits, and what a card holds so that a person can rewind a failure.
tags: [praxis, gate, receipts, security, modulo, cards]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-855840cbf251d8e822618afc
    resource: repo://python/chora/card.py
  - id: openwiki-source-8ff75658691373adaee7ad1b
    resource: repo://python/chora/gate.py
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Praxis gate and failure cards

With `chora serve --trusted trusted.json`, the server also answers `POST /v1/validate`. That is the protocol of Praxis's
remote validators: a request with the files of a change, and an answer that repeats its IDs.

## What is checked

| `kind` | Under review | The contract states |
|---|---|---|
| `model` | a model with the folder of its sweep | limits of invariants, `least_runs`, optionally `allowed_breach_share` |
| `workers` | a worker pool with its run | limits |
| `market` | a lending market with its run | nothing more |
| `board` | a board with its STEP file | the limit of each part |

For the first three kinds `gate._sweep` goes through these steps:

1. The receipt must exist, and must be for the model of the file under review.
2. `verify_run` checks the signature and every file, and runs the sweep again.
3. The sweep must not be looser than the contract.

For a board there is no receipt. The gate solves the heat itself.

## A genuine receipt can prove nothing

The author of a change also writes the limits in the file and chooses the sweep. A signed, repeatable receipt for one run
with a high limit is genuine and worthless. So the contract repeats the limits, and `receipt.looser` refuses less: a
missing or higher limit, fewer runs, a larger share of failures, or a grid without the model's own value of a parameter.
Worker pools and markets have one fixed sweep.

## Answers

| Answer | When |
|---|---|
| `pass` | verified and approved |
| `fail` | not approved, or missing, forged, foreign or looser |
| HTTP 422 | the request itself is wrong |
| HTTP 503 | no verdict: time, a crashed job or a key that cannot be read |

Praxis treats everything but a fitting `pass` as not passed. The gate raises errors about its own limits, keys and the CAD
kernel instead of a `fail`, because they say nothing about the change.

A failure is kept in `.praxis/quarantine/<attempt>` with `reason.json` and, when the numbers were judged, a card.

## Cards

A card (`chora.sim-card-v1`) is a folder with `card.json`, a still picture and, for a board, a canvas file. The files are
named by their digests. The run in it has the model, seed, parameters, tick and state digest. That is enough for the
[browser module](../browser/canvas-and-drawings.md) to repeat the run and compare the state.

Two rules keep cards honest:

- `card.of_run` repeats the run and refuses to write a card when the state differs from the receipt.
- After a thermal runaway the card shows no temperatures. The solver stopped at some number, and that number is no result.

Cards come from the gate, from failed calls of the [MCP tools](mcp-server.md) in `.chora/cards`, and from `chora sim-card`.
Chora has no way out to the network. A script in Modulo, `tools/modulo_mcp/send_simulation_cards.py`, reads the folders and
fills the inbox.

## Tests

`python/tests/test_gate.py` covers approved and failed changes of each kind; receipts that are missing, forged, unsigned,
untrusted or foreign; a false statement signed by a trusted key; and looser sweeps.

## Related pages

- [MCP server](mcp-server.md)
- [Bridges to other systems](bridges.md)
- [Sweeps, causes and signed receipts](../simulation/sweeps-and-receipts.md)
