---
type: integration
title: Bridges to other systems
description: How lending markets, worker pools and circuit boards are translated into Chora models and fields, and when a result counts as a finding.
tags: [integrations, audit, defi, foundry, praxis, worker-pool, morphe, thermal]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-3e9a3fcbcac2a380d12ee4d7
    resource: repo://python/chora/bridges/audit_econ.py
  - id: openwiki-source-07387d98e052a9bfe60cb04b
    resource: repo://python/chora/bridges/praxis_queue.py
  - id: openwiki-source-ceca70cadfc0ca523d3cc215
    resource: repo://python/chora/sources.py
  - id: openwiki-source-9e8cd6036844df5a031024a9
    resource: repo://schemas/chora.econ-finding-v1.json
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Bridges to other systems

A bridge takes the description of a problem in the words of another system, builds a Chora model or field from it, and
translates the answer back. It contains no solver. All three refuse incomplete input and name what is missing, because
an invented value would look like a measured one.

| Bridge | For | Input | Command |
|---|---|---|---|
| `audit_econ` | audit-core, lending markets | `chora.market-v1` | `chora hunt-econ` |
| `praxis_queue` | Praxis, worker pools | `chora.workers-v1` | `chora check-workers` |
| `morphe_thermal` | Morphe and KiCad boards | `chora.board-v1` with a STEP file | `chora solve-field` |

## Lending markets: `audit_econ`

The bridge looks for bad debt that builds up over many blocks. In the model the oracle follows the market late, an
auction starts above the oracle price and falls, and liquidators buy only when it pays after slippage and gas. They
sell into a constant-product pool that arbitrage keeps at the market price. The market itself is a random walk with
jumps. The only invariant is that the bad debt stays within what the market tolerates.

`hunt` sweeps the market with 4,000 seeds by default. Its result is a `chora.econ-finding-v1` with one of three
statuses:

| Status | Meaning |
|---|---|
| `none` | no run went beyond the tolerated bad debt |
| `model_result` | only the model shows it. **This is no finding.** |
| `reproduced` | a Foundry test shows it on the real contracts |

### From a run to a Foundry test

`steps` reads the stored trace of the failing run and lists the calls that led to the bad debt, beginning with the last
oracle update before the auction. `to_test` writes them as a test in Solidity, with the project's own setup and calls from
the `poc` section of the market. The test needs no forge-std.

For each block of the auction, the test also requires that buying would not have paid yet. Without that check every
contract would seem to fail, because the test could simply wait.

### Running code of a project

`reproduce` runs `forge test` on one file with a time limit. Two rules protect the machine:

- It asks Foundry for the project's configuration first. When FFI is on, or the configuration cannot be read, the code is
  not run and the result stays a `model_result`.
- Only a few environment variables are passed on, among them the one that the market names for its RPC address.

Without `--project`, the test is only written to the output folder, for a caller that runs it in its own sandbox.

## Worker pools: `praxis_queue`

The twin simulates each slot of a pool as an entity that holds one whole task, because slots that wait for each other
vanish in averages. One tick is one second. It covers memory with noise, slowdown by spilling, shared locks, subtasks,
retries with backoff, and restarts after running out of memory.

`predict` runs 500 seeds by default and names the first failure:

| Failure | Invariant that broke |
|---|---|
| `OOM_CASCADE` | too many out-of-memory kills |
| `RETRY_STORM` | too large a share of starts are retries |
| `DEADLOCK` | open tasks but no working slot for too long |

`prevented_by` lists the settings that prevent the failure when they are held at their safe value. It comes from the
[counterfactual runs](../simulation/sweeps-and-receipts.md) of the sweep.

`sweep_of` gives the sweep that belongs to a pool. The [MCP server](mcp-server.md) and the
[gate](gate-and-cards.md) use the same one, so nobody can pass with a weaker sweep. The market bridge has its own.

One simplification to know: backoff counts attempts for the pool, not for each task. The numbers in `examples/workers` are
assumptions, not measurements.

## Circuit boards: `morphe_thermal`

This bridge puts the solids of a STEP assembly on a grid and solves the heat problem with the stated power of each
component. [Heat and sound fields](../fields/heat-and-sound.md) describes the steps and the warnings.

## Adding a bridge

1. Write a schema for the input in the words of the other system, with every value that the model needs as required.
2. Build a model or field document from it, and let the normal checks run on that document.
3. Run it through `run_sweep` or `field.heat`, so that receipts, balances and limits apply.
4. Treat untrustworthy numbers as an error, not as a finding. Both sweep bridges do.
5. Test one case that must fail and one that must pass.

## Tests

`python/tests/test_audit_econ.py` runs a vault with a known bug and a repaired one through the whole path; the parts that
need Foundry are skipped without it. `test_praxis_queue.py` has a case for each failure and one that holds.
`test_field.py` covers boards.

## Related pages

- [Praxis gate and failure cards](gate-and-cards.md)
- [Models and the tick](../simulation/models.md)
- [Sweeps, causes and signed receipts](../simulation/sweeps-and-receipts.md)
- [Heat and sound fields](../fields/heat-and-sound.md)
