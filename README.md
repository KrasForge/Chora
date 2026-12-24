# Chora

Chora simulates dynamical systems so that every result can be repeated bit for bit: the same model, seed
and tick give the same state on every machine.

**Version 2 is being built** ([issues](https://github.com/KrasForge/Chora/issues)). Version 1 checked
building layouts. It is the tag [`v1.0.0`](https://github.com/KrasForge/Chora/tree/v1.0.0) with the image
`ghcr.io/krasforge/chora@sha256:57f464cb9714a7918c02ff94b2fba156be8d3ee3da795276d392b7a70c968c1d`. Modulo,
Oikos and Techne stay on that image until version 2 replaces it, and old `chora.receipt-v1` receipts are
verified and replayed with it:

```sh
docker run --rm --network none -v "$PWD:/work" ghcr.io/krasforge/chora@sha256:57f464cb9714a7918c02ff94b2fba156be8d3ee3da795276d392b7a70c968c1d \
  verify-receipt run --trusted trusted.json --replay
```

## Build

```sh
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
build/chora-cli selftest
```

| Target | What it is |
|---|---|
| `chora_core` | the simulator in C++17; links only the C and C++ runtime |
| `chora-cli` | the simulator as a program |
| `chora_gl` | pictures through surfaceless EGL and Mesa's llvmpipe |

## Models

A model is a JSON document, [`chora.model-v2`](schemas/chora.model-v2.json): stocks that only flows and
transfers change, variables, seeded shocks, policies of agents, ledgers and invariants. Formulas are plain
text such as `"0.02[1/s]*upper"`, parsed by a small grammar that checks units. `examples/models` has two.

```python
from chora import model
run = model.session(document, seed=5)
run.forward(300)                                   # {'status': 'OK', 'tick': 300, ...}
run.rewind(120)                                    # the same bits as at tick 120 before
calm = run.fork(120, seed=5, clamps=[("rain", 120, 600)])
```

A run stops with a status and a reason instead of numbers that nobody should trust:

| Status | Reasons |
|---|---|
| `BREACH` | an invariant does not hold; the numbers are sound |
| `NUMERICAL_INSTABILITY` | `CONSERVATION_RESIDUAL_EXCEEDED`, `STEP_TOO_LARGE`, `NOT_FINITE` |
| `MODEL_ERROR` | `OVERDRAFT`, `NEGATIVE_TRANSFER`: a policy asks for more than a stock holds, or for less than nothing |

`model.validate` warns before a run when a step is too large for the fastest mode, and when a stock is in no
ledger. The integrators are `rk4`, `symplectic_euler` and `dopri5`, all with a fixed step. Arrivals of
`hawkes` shocks use an intensity that is constant within a tick, so choose a tick short against its decay.

## Tables, graphs and buffers

`chora.table.read` opens Parquet and Arrow files and checks them. From there on the engine works in
pyarrow's buffers through the Arrow C Data Interface, and pyarrow, DuckDB and NumPy read the engine's
results in place. `chora_core` itself never sees a file. pyarrow has ended the process on some damaged Parquet
files, so untrusted ones belong in a child process.

`schemas/chora.viewport-v1.json` describes the buffer that a canvas draws from.

```sh
python benchmarks/load_graph.py   # 1M edges from Parquet to CSR
```

| 1M edges, 100,000 nodes, cached file | Hardware | Limit |
|---|---|---|
| 76 to 103 ms (median of 9 runs) | Xeon W-1370, pyarrow with 16 threads, CSR with 1 | 150 ms |

MIT licence. Two headers come from the game engine [Charta](https://github.com/KrasForge/Charta), see
`third_party/charta`.
