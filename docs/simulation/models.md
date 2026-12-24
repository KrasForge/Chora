---
type: concept
title: Models and the tick
description: What a chora.model-v2 document contains, how its formula language and units work, what happens in one tick, and how and why a run ends.
tags: [models, simulation, stocks-and-flows, units, ledgers, invariants, integrators]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:49:59.503Z
sources:
  - id: openwiki-source-ad545fdf91f8cdfaa489f43d
    resource: repo://include/chora/dynamics/expr.h
  - id: openwiki-source-ee63f36634fda40e0a06b756
    resource: repo://include/chora/dynamics/model.h
  - id: openwiki-source-dda7307465a912fbc84d7cc1
    resource: repo://include/chora/dynamics/simulator.h
  - id: openwiki-source-e36ace677fa108e0c8de2368
    resource: repo://src/dynamics/expr.cpp
  - id: openwiki-source-eeaf9285f727aaf98de08fc9
    resource: repo://src/dynamics/model.cpp
  - id: openwiki-source-190c3bdfb24859e10b1f0daa
    resource: repo://src/dynamics/simulator.cpp
generated: { by: "claude-code", at: "2026-12-24T00:49:59.503Z" }
---

# Models and the tick

A model is a JSON or TOML document of the schema `chora.model-v2`. It describes stocks, what moves them, and rules that must
hold. The engine advances it in ticks of fixed length `dt`. `examples/models/coupled_tanks.json` is the smallest complete one.

## Parts of a model

| Part | Meaning |
|---|---|
| `pools` | sets of equal entities, such as borrowers or worker slots |
| `parameters` | constants; `safe` is the value that a counterfactual sets |
| `stocks` | amounts that only flows and transfers can change; not below zero unless `debt` is true |
| `variables` | values that follow a `rate` or are set by policies |
| `shocks` | seeded randomness: `gbm`, `ornstein_uhlenbeck`, `poisson`, `hawkes`, `impulse` |
| `formulas` | named expressions; they may use one another, but not in a circle |
| `flows` | movement between stocks per time, or from and to `outside` |
| `policies` | what agents do at a tick: transfers and settings, under a condition |
| `ledgers` | groups of stocks of one unit whose sum must be explained by what enters and leaves |
| `invariants` | a value with a `min` or a `max` |

Use a stock for everything that must not appear or vanish, and put it in a ledger. A stock in no ledger causes the warning
`NO_LEDGER`.

## Formulas

A formula is text such as `"0.02[1/s]*upper"`. The parser knows numbers with units, names, `+ - * / ^`, comparisons, `and`,
`or`, `not`, and a fixed list of functions. It turns the text into instructions once. Nothing else can run.

- Units are checked while parsing. Adding USD to ETH is refused as `model.unit`. A model has at most eight base units, time
  included. A bare number as the whole value takes the unit that is expected.
- Inside a pool, a name stands for the value of the same entity and `i` is its number. From outside, use `sum`, `mean`,
  `least` or `most`; `count(pool)` gives the size.
- `uniform()` and `normal()` are allowed only in policies and starting values. For noise, use a shock.
- `amm_out`, `health`, `dutch_price` and `backoff` cover markets and retries.

The [graph filters](../graphs/graph-kernel.md) use the same parser.

## One tick

1. Parameters and clamps take their values for this tick.
2. Shocks are drawn, each from its own random stream.
3. Policies run in their listed order, each for its entities in ascending order. Formulas and sums are as they were before
   the policy; stocks and variables are as they are now. All amounts of one entity are fixed before the first one moves, as
   in a transaction.
4. Flows and rates are integrated over `dt`, in `substeps` if stated.
5. Numbers, step error, ledgers and invariants are checked, in this order.

The order of policies changes the result. That is part of the model.

### Integrators

| Name | Good for |
|---|---|
| `rk4` | the default |
| `symplectic_euler` | oscillations; variables marked `momentum` move first |
| `dopri5` | fifth order with an error estimate; `error_tolerance` stops a run whose step is too coarse |

All use a fixed step. None shortens the step by itself.

## How a run ends

| Status | Reason | Meaning |
|---|---|---|
| `OK` | | reached the last tick |
| `BREACH` | `INVARIANT` | a rule does not hold; the numbers are sound |
| `NUMERICAL_INSTABILITY` | `NOT_FINITE` | a value is infinite or not a number |
| | `STEP_TOO_LARGE` | the step was too large from the start, or its estimated error passes the tolerance |
| | `CONSERVATION_RESIDUAL_EXCEEDED` | a ledger does not add up |
| `MODEL_ERROR` | `OVERDRAFT` | a policy takes more than a stock holds |
| | `NEGATIVE_TRANSFER` | a policy moves less than nothing |

The outcome also names the invariant, ledger, quantity or policy, the measured value and the limit. After any status but
`OK` further steps change nothing. When several invariants break in one tick, the first in the model's order is named.

### Ledgers

A ledger adds up its stocks and compares the sum with the start plus what came in minus what went out. The default
tolerance is 1e-9, relative to the largest of these amounts. A `yield` other than 1 on a flow between two stocks of a
ledger shows up as a leak. The sum is compensated, so that many small stocks do not look like one.

### Warnings before a run

`chora validate` estimates the fastest rate of change at the start and compares it with the limit of the integrator. It
reports `STEP_TOO_LARGE` with the longest step that would do. The estimate looks only at the start; a model can become
faster later.

## Using it from Python

```python
from chora import model
run = model.session(document, seed=5)
run.forward(300)
run.rewind(120)
calm = run.fork(120, seed=5, clamps=[("rain", 120, 600)])
```

A clamp holds a shock still, or sets a parameter to its `safe` value, for a span of ticks.

## Limits

A document has at most 4 MiB, a run 10 million ticks, a pool a million entities. A formula has at most 4096 characters.

Arrivals of `hawkes` shocks use an intensity that is constant within a tick. Choose a tick that is short against its decay.

## Changing the engine

`schemas/chora.model-v2.json` and the builder in `src/dynamics/model.cpp` must know the same fields;
`python/tests/test_model.py` compares them. A new function goes into the table in `src/dynamics/expr.cpp` with its unit rule
and its evaluation. `tests/unit/test_dynamics.cpp` holds the checks of the engine, and the fuzz target `model` parses and
steps arbitrary documents.

## Related pages

- [Sweeps, causes and signed receipts](sweeps-and-receipts.md)
- [Determinism and state history](../architecture/determinism.md)
- [Bridges to other systems](../integrations/bridges.md)
