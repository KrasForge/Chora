---
type: workflow
title: Sweeps, causes and signed receipts
description: How Chora runs a model for many seeds and parameters, finds what would have prevented the first failure, and writes a signed receipt that others verify by running the sweep again.
tags: [sweeps, counterfactuals, receipts, signatures, verification, replay]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:59:04.865Z
sources:
  - id: openwiki-source-79424ab2965cf4ff55b7e0ae
    resource: repo://include/chora/dynamics/sweep.h
  - id: openwiki-source-a12023166298de5267787066
    resource: repo://python/chora/canonical.py
  - id: openwiki-source-652e88d5b7e8ac77024aec9a
    resource: repo://python/chora/keys.py
  - id: openwiki-source-4b35f0436fbb2491328c7580
    resource: repo://python/chora/sweep.py
  - id: openwiki-source-563f5f23150d4337885df7e3
    resource: repo://src/dynamics/sweep.cpp
generated: { by: "claude-code", at: "2026-12-24T00:59:04.865Z" }
---

# Sweeps, causes and signed receipts

A sweep asks whether a model keeps its invariants over many seeds and parameter values. The answer is a receipt. It names
the first failure, says what would have prevented it, and can be checked by somebody who does not trust the sender.

## Running a sweep

A `chora.sweep-v2` document gives the seeds, an optional `grid` of parameter values, the `window` for explanations (200
ticks by default) and the `allowed_breach_share` (0 by default). It may choose some of the model's invariants and give
another value for the limit that each already has.

Every grid combination runs with every seed. Each run stops at its first breach. Runs are spread over threads in batches,
but each writes only its own row, so the thread count does not change the result. A digest over all runs, in order, goes
into the receipt.

Before it starts, the sweep estimates its memory and refuses to run above `CHORA_MEMORY_MB`. It also refuses a model without
invariants, because there would be nothing to decide. The engine takes at most 10 million runs and a million grid
combinations.

## Approval

`approved` is true when no run has untrustworthy numbers and the share of breaches is within the allowed one. A single run
with `NUMERICAL_INSTABILITY` or `MODEL_ERROR` is enough to refuse approval, whatever the allowed share. Such a run is also
explained before any breach, because it says that the model or its step is wrong.

## Why did it break?

`explain` repeats the failing run, goes back `window` ticks from the breach and runs on from there several times:

1. **One at a time.** Each shock is held still, and each parameter with a `safe` value is set to it. A cause counts only
   if the run then reaches the last tick without any breach.
2. **Several.** Only when no single one helps, pairs are tried (with up to 24 candidates), then all together.
3. **The smallest case.** Shocks are removed as long as the same invariant still breaks. Then the span of ticks in which the
   others act is shortened from both sides.

The receipt holds this under `finding.counterfactual`: `cause` is `single`, `combination` or `none`, and `prevented_by`
lists what helped. `none` is an honest answer. The failure may begin before the window; a larger window can show it.

For runs with untrustworthy numbers no cause is named.

## The run folder

| File | Content |
|---|---|
| `receipt.json` | the receipt; written last, so its presence means that the folder is complete |
| `model.json`, `sweep.json` | the inputs in canonical JSON |
| `results.arrow` | one row for each run |
| `trace.arrow` | after a failure: all values from the start of the window to the breach; large pools are left out |

## Signatures

Digests and signatures are taken over canonical JSON: sorted keys, no white space, UTF-8, and one way to write each
number, so that 1 and 1.0 have one digest. Signatures are Ed25519. A key is named by the SHA-256 of its public key, and
the verifier keeps the keys it trusts in a `chora.trusted-keys-v1` file.

## Verifying

`verify_run` stops at the first thing that does not hold:

1. The receipt has a valid signature of a trusted key.
2. `model.json`, `sweep.json`, `results.arrow` and `trace.arrow` have the digests that the receipt names.
3. `approved` follows from the counts.
4. The sweep runs again on the same engine version. Its verdict, counts and finding must equal those in the receipt, and the
   rows of `results.arrow` and `trace.arrow` must equal its own.

Step 4 is what catches a false statement that was signed with a trusted key. `--no-replay` leaves it out.

The receipt holds two digests for the results. `results.sha256` covers the bytes of `results.arrow`. `results_sha256` covers
the runs as the engine holds them. The replay compares the rows of the tables and not their bytes, because another version of
pyarrow may write the same table differently.

A receipt shows that these runs of this model gave this result. It does not show that the model describes the world.

## Tests

`tests/unit/test_sweep.cpp` covers the engine side. `python/tests/test_sweep.py` changes files, signatures and signed
statements and expects each to be noticed, and it replays the named cause to see that it really prevents the breach.
`benchmarks/sweep.py` measures 10,000 runs against the limit of 5 seconds.

## Related pages

- [Models and the tick](models.md)
- [Bridges to other systems](../integrations/bridges.md)
- [Command line](../operations/command-line.md)
