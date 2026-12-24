---
type: concept
title: Determinism and state history
description: The rules that make Chora's results equal bit for bit on every compiler, platform and thread count, and how states are hashed, rewound and forked.
tags: [determinism, reproducibility, floating-point, random-numbers, rewind, hashing]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:49:59.503Z
sources:
  - id: openwiki-source-d44494ef3e497fea81240ef8
    resource: repo://CMakeLists.txt
  - id: openwiki-source-ee0272755f7b937bc0a16b1b
    resource: repo://include/chora/core/math.h
  - id: openwiki-source-9fb71018c5cbadc4aca2418e
    resource: repo://include/chora/core/parallel.h
  - id: openwiki-source-7708d46765db6e2b5bc18b78
    resource: repo://include/chora/core/rewind.h
  - id: openwiki-source-7b215d401c97e4db97fa36f4
    resource: repo://include/chora/core/rng.h
  - id: openwiki-source-d97c99d9046ea3c339950e87
    resource: repo://include/chora/core/state.h
  - id: openwiki-source-ce5ffcd72fdc867549fcd4a5
    resource: repo://tests/determinism/test_parity.cpp
generated: { by: "claude-code", at: "2026-12-24T00:49:59.503Z" }
---

# Determinism and state history

The same model, seed and tick give the same state on every machine (CHORA-INV-01). Receipts, counterfactuals and
rewinding all rest on this. It holds because every known source of difference has its own rule.

| Source of difference | Rule |
|---|---|
| Compilers that merge or reorder arithmetic | no fast-math and no FP contraction |
| Different `exp`, `log`, `sin` in C libraries | own functions in `chora::math` |
| Order in which random numbers are drawn | each draw belongs to a seed, stream, entity and tick |
| Order in which threads finish | threads write only what belongs to their index; sums come afterwards, in order |
| Padding bytes in hashes | padding is always zero |

## Arithmetic

`CMakeLists.txt` stops with an error when the compiler flags contain fast-math or FP contraction, and builds with
`-ffp-contract=off` (`/fp:precise` with MSVC). `math.h` has a second guard that refuses to compile under fast-math.

IEEE 754 fixes the result of `+ - * /` and `sqrt`, but not that of the C library's elementary functions. Code in the
core therefore calls `chora::math::exp`, `log`, `sin`, `cos`, `tanh` and `pow`. They use only the fixed operations and
`floor`. `sin` and `cos` answer NaN for angles beyond 1,000,000 radians, because a larger angle would lose accuracy
and finally depend on the processor. A model that gets there stops as `NOT_FINITE`.

Do not call `std::exp` and its relatives in the core. `std::sqrt`, `std::floor` and `std::fabs` are fine.

## Random numbers

`Rng(seed, stream, entity, tick)` starts its own short PCG32 sequence. A draw depends neither on what was drawn before
nor on the order of the work, so a rewound or forked run draws the same numbers again. `streamId` makes the stream from
a name. The same idea lets an infection in a graph keep its luck when other edges are removed: each draw belongs to the
row of its edge.

New code that needs randomness takes a stream name of its own.

## Threads

`parallel(count, threads, f)` hands out indices to threads in an order that differs from run to run. That is safe
because `f` may write only what belongs to its index. Whoever needs a sum takes it afterwards, in index order. In a
WASM build without thread support the function uses one thread, with the same results.

## State

A `Layout` puts all columns of a world into one buffer of doubles, each column aligned to 64 bytes. The caller adds the
columns in a fixed order, which makes the buffer canonical. Two digests are used:

- `stateXxh64` with the tick as seed: fast, for every tick;
- `stateSha256`: for receipts and comparisons at the end.

Digests are defined over little-endian memory, and a big-endian build is refused.

## Going back and branching

`RingBufferRewind` keeps one full state for each segment, 128 ticks by default, and for the other ticks only the cells
that changed, as the exclusive-or of old and new. Any tick that is still held comes back bit for bit.

- `at(tick)` rebuilds a state; a tick that is gone is refused as `rewind.out_of_range`.
- `truncate(tick)` forgets what came after.
- `fork(tick)` starts a separate history.
- Old history leaves one whole segment at a time.

`dynamics::Session` joins this log with a simulator: `forward`, `rewind` and `fork` with other parameters or clamps. The
[explanation of a failure](../simulation/sweeps-and-receipts.md) uses it.

## How it is checked

`tests/determinism/test_parity.cpp` runs a noisy nonlinear system over 10,000 ticks, jumps back 50 times, runs two
example models with three seeds each, and hashes graph and field results. Its output must equal
`tests/determinism/expected.txt` on every compiler of the CI and on WASM32.

If you change a formula on purpose, the digests change. Update `expected.txt` in the same commit and say why. If you
did not mean to change a result, a different digest is a bug.

## Related pages

- [Architecture overview](overview.md)
- [Models and the tick](../simulation/models.md)
- [Tests, parity and fuzzing](../testing/tests-and-fuzzing.md)
