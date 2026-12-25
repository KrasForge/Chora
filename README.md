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
text such as `"0.02[1/s]*upper"`, parsed by a small grammar that checks units. See `examples/models`.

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

`sin` and `cos` take angles up to 1,000,000 radians. Beyond that they give no number, and the run stops as `NOT_FINITE`.

`model.validate` warns before a run when a step is too large for the fastest mode, and when a stock is in no
ledger. The integrators are `rk4`, `symplectic_euler` and `dopri5`, all with a fixed step. Arrivals of
`hawkes` shocks use an intensity that is constant within a tick, so choose a tick short against its decay.

## Sweeps and receipts

```sh
chora keygen key.pem > trusted.json
chora sweep examples/models/lending_cascade.json examples/sweeps/lending_cascade.json --out run --key key.pem
chora verify-receipt run --trusted trusted.json      # checks every file and runs the sweep again
chora rewind run/trace.arrow --tick 40 --window 20 --watch oracle,pool_eth
```

A sweep runs a model for many seeds and parameter values, each up to its first breach. For the first failing
run it goes back some ticks, holds one shock or parameter still at a time and runs on. The receipt names as
cause only what prevented the breach that way; when only several together do, or nothing does, it says so. It
also gives the fewest shocks and the shortest span of ticks that still break the same limit.

One run with untrustworthy numbers is enough to refuse approval. The result does not depend on the number of
threads. `CHORA_THREADS` (3 when unset) and `CHORA_MEMORY_MB` (1024) bound a sweep; one that needs more memory is
refused before it starts. A receipt shows that these runs of this model gave this result, not that the model
describes the world.

| 10,000 runs of 200 ticks, 16 borrowers, signed and saved | Hardware | Limit |
|---|---|---|
| 1.74 s (median of 3) | Xeon W-1370, 3 threads | 5 s |

## Gate and cards

`chora serve --trusted trusted.json` also answers `POST /v1/validate`, the format of Praxis's remote validators
(token scope `chora:validate`). A check names the file under review and what the contract asks of it:

| `kind` | `subject` | Also needed | Passes when |
|---|---|---|---|
| `model` | a model | `run`, `limits`, `least_runs` | the sweep of this model is approved with these limits and at least so many runs |
| `workers` | a worker pool | `run` from `chora check-workers`, `limits` | no run of the fixed sweep runs out of memory, storms or stalls |
| `market` | a lending market | `run` from `chora hunt-econ` | no run of the fixed sweep has more bad debt than tolerated |
| `board` | a board with its STEP file | `limits` for the parts | the gate's own solution keeps every part below its limit |

```json
{"kind": "workers", "subject": "deploy/workers.json", "run": "deploy/run", "limits": {"oom_kills": 2, "retry_share": 0.5, "stall_seconds": 600}}
```

The gate checks the signature and every file and runs the sweep again. A receipt that is missing, forged, for
another file or for a looser sweep fails, and so does a missing answer. The author of a change also writes its
limits, so the contract states them again.

What fails leaves a card, `chora.sim-card-v1`, with the run, a still picture and the reason: the gate below
`.praxis/quarantine/`, the MCP tools below `.chora/cards/`. `chora sim-card run --trusted trusted.json --out card`
makes one from any sweep. Modulo's `tools/modulo_mcp/send_simulation_cards.py` puts them into the inbox, where the
run can be repeated and rewound. Chora itself has no way out to the network.

## Pictures

```sh
chora render examples/models/hares_and_lynxes.json --preset phase:hares,lynxes --out cycle.png
chora render examples/models/logistic_map.json --preset bifurcation:growth=2.8..4,share --out splits.png
chora render "examples/models/lending_cascade.json#seed=12" --preset timeline:oracle,pool_eth --out run.png
```

Presets for solved fields are `slice`, `slice-x`, `slice-z=3`, and for graphs `graph` and `cluster=3`. Pictures
come from Mesa's llvmpipe without a display. The pinned container compares every byte with
[`tests/golden`](tests/golden); another Mesa or driver than llvmpipe is no source of reference pictures.

## Drawings and the browser

`chora read-sketch` turns a drawing of boxes, arrows and texts into a model or a field, and names each thing it had to
guess. A box is a stock (`Water = 20 l`), an ellipse a parameter, an arrow a flow; circles are states, and `width 80 mm`
makes it a field. Freehand strokes are recognized.

```sh
chora read-sketch examples/sketches/epidemic_by_hand.json --out model.json
```

The same engine runs in a browser as a WebAssembly module of 459 kB (158 kB with gzip), with the digests of the native
engine. [web/README.md](web/README.md) describes the module, its pictures and the measurements.

## MCP server

`chora serve --workspace DIR` answers on `127.0.0.1:8200/mcp` with six tools:

| Tool | Answer |
|---|---|
| `chora_validate_model` | units, ledgers and whether the step is small enough |
| `chora_run_sweep` | survival rate, worst margin, failing runs with digests, the cause of the first |
| `chora_rewind_inspect` | values, derivatives and the largest changes before a tick |
| `chora_layout_graph` | positions, clusters, and nodes and edges whose loss splits the graph |
| `chora_solve_field` | heat or sound, with peaks against limits |
| `chora_render_frame` | a PNG |

An answer stays below 2,048 bytes. Tables, pictures and long answers go to `.praxis/artifacts` in the workspace,
and the answer names them as `artifact://`. Every call runs in a process of its own that ends when the client
cancels or after `--timeout` seconds (300). Paths cannot leave the workspace. `CHORA_SIGNING_KEY` names the key
that signs receipts.

Beyond localhost the server needs mutual TLS and a token file, and refuses to start without them:

```sh
chora serve --workspace /work --host 0.0.0.0 --tokens tokens.json --tls-cert server.crt --tls-key server.key --tls-client-ca ca.crt
```

`tokens.json` is `{"<32 characters or more>": {"client_id": "techne", "scopes": ["chora:use"]}}`, readable by its
owner and group only. It is read again for every request, so a rotated token counts at once.

## Container

Each push to `main` publishes `ghcr.io/krasforge/chora`, signed and with an SBOM. The image holds both programs and
Mesa's software renderer. It needs no network, no writable root and no privileges:

```sh
docker build -f deploy/Dockerfile -t chora . && deploy/smoke.sh chora        # everything within 1.5 GB, offline
docker build -f deploy/Dockerfile --target test -t chora-test . && docker run --rm --network none chora-test
CHORA_IMAGE=ghcr.io/krasforge/chora@sha256:... docker compose -f deploy/compose.yml up -d
```

One job runs for each GiB of `CHORA_MEMORY_MB` (1024). A sweep that would need more is refused before it starts; give
the container half a GiB on top.

## Bridges

```sh
chora hunt-econ examples/markets/lagging_vault.json --out run --project path/to/foundry/project
chora check-workers examples/workers/retry_storm.json
```

`hunt-econ` looks for bad debt that builds up over many blocks: a late oracle, an auction that starts too high,
liquidators who wait until it pays. It refuses a market with missing values and names them. After a breach it
writes the failing run as a Foundry test. The test
also checks, block by block, that no liquidator could have bought earlier at a profit. Only when it passes on
the contracts is the result `reproduced`; otherwise it is a `model_result`, which is no finding. The pool that liquidators sell into
is a constant-product pool that arbitrage keeps at the market price.

`check-workers` simulates a pool of workers slot by slot and names the first failure, `OOM_CASCADE`,
`RETRY_STORM` or `DEADLOCK`, with the settings that prevent it. The task sizes, times and arrival rates in
`examples/workers` are assumptions, not measurements. Replace them with your own.

## Fields

```sh
chora solve-field examples/fields/sealed_board.json        # THERMAL_RUNAWAY
chora solve-field examples/fields/cooled_board.json --out layer.viewport
chora solve-field examples/fields/pipe.json --out sound.arrow
chora solve-field examples/boards/two_chips.toml           # a STEP assembly; needs the CAD kernel, see below
```

[`chora.field-v1`](schemas/chora.field-v1.json) describes heat in solids or sound in fluids on a box of equal cells.

- `pcg_heat` solves conduction with convection or fixed temperatures at the surface, steady or in steps. Parts can have
  leakage power that grows with their temperature. If no stable state exists, the result is `THERMAL_RUNAWAY`.
- `fdtd_wave` steps sound, with rigid or absorbing sides. It refuses steps beyond the stable limit.

Both compare what goes in, comes out and stays, and stop with `CONSERVATION_RESIDUAL_EXCEEDED` when it does not add up.

| Against closed-form solutions | Largest error | Limit |
|---|---|---|
| Rod with heat inside, steady, 32 cells | 0.1% | 0.5% |
| Rod that cools down, 64 cells, 1,500 steps | 0.13% | 0.5% |
| Modes of a rectangular cavity, 40 cells on the long side | 0.06% | 0.5% |

[`chora.board-v1`](schemas/chora.board-v1.json) takes a STEP assembly and the power of each component. STEP files do not
hold the power, so you state it. The grid gives the temperature of a component's *body*. With the thermal resistance
from the data sheet, the report adds the junction temperature and checks the limit against that; without it, the limit applies to
the hottest cell of the body. Radiation, air flow and the resistance of solder joints are not modelled, except as far as you put
them into the film coefficient.

The CAD kernel is optional: `pip install cadquery-ocp-novtk==8.0.1.1.0`, or name a Python that has it in
`CHORA_STEP_PYTHON`. It runs in a process of its own with limits on time and memory.

## Tables, graphs and buffers

`chora.table.read` opens Parquet and Arrow files and checks them. From there on the engine works in
pyarrow's buffers through the Arrow C Data Interface, and pyarrow, DuckDB and NumPy read the engine's
results in place. `chora_core` itself never sees a file. pyarrow has ended the process on some damaged Parquet
files, so untrusted ones belong in a child process.

`schemas/chora.viewport-v1.json` describes the buffer that a canvas draws from.

```sh
chora layout-graph edges.parquet --out graph.viewport                      # for the canvas
chora layout-graph edges.parquet --filter "time >= 100 and weight > 2" --dimensions 3 --out nodes.arrow
python benchmarks/load_graph.py     # 1M edges from Parquet to CSR
python benchmarks/layout_graph.py   # layout of 100,000 nodes and 400,000 edges
```

`layout-graph` places the nodes with a force layout (Barnes-Hut, coarse to fine). The positions have the same bits
on every platform and for any number of threads. It stops when nodes move less than 0.02 edge lengths on average;
when the iterations run out first, it says `"converged": false` and ends with status 1. A filter is a condition on the
numeric columns. It is parsed into a fixed set of operations and never run as code.

From Python, `chora._engine.Graph` also has components, cut nodes and edges, minimum cuts, PageRank, betweenness,
clusters, and flows, defaults and infections along the edges. `EditedGraph` adds and removes edges.

| 1M edges, 100,000 nodes, cached file | Hardware | Limit |
|---|---|---|
| 76 to 103 ms (median of 9 runs) | Xeon W-1370, pyarrow with 16 threads, CSR with 1 | 150 ms |

| Layout of 100,000 nodes, 400,000 edges (synthetic, from a seed) | Hardware | Limit |
|---|---|---|
| 0.71 to 0.90 s (medians of 3), 122 MB for the whole process | Xeon W-1370, 3 threads, no GPU | 1.8 s, 350 MB |

MIT licence. Two headers come from the game engine [Charta](https://github.com/KrasForge/Charta), see
`third_party/charta`.
