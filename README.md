# Chora

Chora checks building layouts. It imports a floor plan with furniture and surroundings, measures how
wide the ways out are, looks for areas without an exit, simulates an evacuation, and writes a signed
receipt that anybody can verify offline. A few headers come from the game engine
[Charta](https://github.com/KrasForge/Charta), see `third_party/charta`.

**A receipt reports simulation checks of the stated scene against the stated limits. It is not a
certification of compliance with any building code.**

## Install

```sh
pip install '.[step]'      # needs a C++17 compiler and Python 3.12 or later; [step] adds STEP import
```

Renders need Linux with Mesa's EGL and llvmpipe. Without them `--no-render` still gives a verdict.
The container has everything:

```sh
docker build -f deploy/Dockerfile -t chora .
docker run --rm --network none -v "$PWD:/work" --user "$(id -u)" chora import-scene manifest.json
```

## Use

```sh
chora keygen key.pem > trusted.json                       # once; key.pem is not encrypted
chora import-scene hall/manifest.json                     # prints the scene digest
chora simulate 3f2a91c0 scenario.json --key key.pem --out run
chora verify-receipt run --trusted trusted.json           # offline; --replay also repeats the checks
chora review-card <run> <run> card/                       # side by side, for a reviewer
chora serve                                               # MCP on 127.0.0.1:8200/mcp
```

`simulate` and `verify-receipt` exit with 0 when approved, 3 when checked but not approved, and 1 when
something was refused, such as a broken file or a wrong signature.

The formats are in [`schemas/`](schemas): the import manifest (metres, written by hand), the scene
(what it became, integers of 0.1 mm), the scenario, the receipt and the trusted keys. Working examples
of a manifest and a scenario are in [`python/tests/conftest.py`](python/tests/conftest.py).

### Import

| Source | Notes |
|---|---|
| SVG, photo or scan of a plan | needs a scale anchor: two points and the distance between them |
| glTF 2.0 (`.glb`, or JSON with embedded buffers) | metres; no compression, no external buffers |
| STEP | the unit must be stated; tessellated to 0.1 mm in a separate process |
| GeoParquet (buildings, terrain) | needs a CRS and a snapshot ID that matches the manifest |

Every file is pinned by SHA-256. A source without a scale, a unit, a CRS or a snapshot is refused, and
so is one whose coordinates look like degrees where metres are expected. The same manifest gives the
same scene digest on every machine.

### Checks

| Check | Fails when |
|---|---|
| `no_stranded_areas` | a room, an area or a simulated person cannot reach an exit |
| `min_clearance` | a corridor, door or way out is narrower than the limit |
| `max_evacuation` | 99 % of people need longer than the limit, or anybody never gets out |
| `no_encroachment` | solids overlap by more than 1 mm, or people were pushed into them |
| `min_sightline_coverage` | cameras see less of a floor than the limit (only if asked for) |

A check that cannot run has the status `error`, and a receipt with any `fail` or `error` is not
approved. The verdict follows from the recorded report alone; `verify-receipt` works it out again, so a
signature cannot vouch for a verdict that the measurements do not support.

A limit is either `project` (chosen by you) or `regulatory`. A regulatory one must cite a passage in a
Noesis evidence bundle: document digest, character range, quote, jurisdiction and edition. The quote
must be in the document at that place and must contain the value with its unit.

### MCP

Six tools: `import_scene`, `analyze_topology_and_clearance`, `simulate_scenario`, `rewind_and_inspect`,
`render_snapshot` and `diff_scenarios`. `simulate_scenario` takes `edits` too: it moves the obstacles and
checks the result in one step, and always starts from the scene it is given. Responses stay below 2 KiB; longer results and pictures go to
`.praxis/artifacts/` and are named as `artifact://<sha256>.<ext>`. Calls are confined to the workspace
folder and run in their own process with a time and memory limit.

The server listens on localhost. With `--tokens` each request needs a token, and beyond localhost the
server only starts with tokens and mutual TLS (`--tls-cert`, `--tls-key`, `--tls-client-ca`). The token
file must not be readable by everyone:

```json
{"<32 characters or more>": {"client_id": "techne", "scopes": ["chora:use"]},
 "<32 characters or more>": {"client_id": "praxis", "scopes": ["chora:validate"]}}
```

`--health-port` answers `/healthz` without TLS, for probes that have no certificate.

### Praxis and Modulo

With `--trusted <keys file>`, `chora serve` answers Praxis' `RemoteValidator` on `POST /v1/validate`. In
the host's configuration:

```toml
[[validators]]
name = "chora"
base_url = "https://chora.example:8200"
path = "/v1/validate"
token_file = "/run/secrets/chora-token"
ca_file = "/etc/praxis/ca.pem"
client_certfile = "/etc/praxis/tls.crt"
client_keyfile = "/etc/praxis/tls.key"
timeout_seconds = 180
```

A contract names it with `validator = "chora"` and the parameters `scene`, `scenario` (files of the
change) and `run` (the folder made by `chora simulate --out`). The gate verifies the signature and every
file, runs the checks again, and requires the receipt to be for that scene and scenario. Anything else
fails. The receipt, report and pictures of a refused run are kept in `.praxis/quarantine/<attempt>/` of
the server's workspace. Timeouts and crashes give a 503, which Praxis never counts as a pass.

`chora review-card <baseline run> <proposal run> <folder>` writes a card that compares two runs. Modulo's
`tools/modulo_mcp/send_layout_review.py <folder> --title <title>` puts it into the approvals inbox, where a
person accepts or rejects it.

### Cited limits

Noesis exports passages of official rules with their documents:

```sh
python -m src.evidence_bundle.spatial_civic evidence --as-of 2026-12-21      # in Noesis
chora simulate <scene> <scenario> --evidence evidence --key key.pem
```

`chora.evidence.threshold_from(bundle, object_id, value, unit)` makes the limit for the scenario.

### Running the server

`deploy/compose.yml` runs it on one machine. Its network is internal and no port is published, so
the server reaches nothing, and only that machine reaches the server; use an SSH tunnel from elsewhere.
The cluster's manifests are in [Oikos](https://github.com/KrasForge/Oikos), under `apps/chora`. A merge to
`main` publishes the signed image `ghcr.io/krasforge/chora`. `deploy/smoke.sh <image>` tests an image
with the layout in `examples/lobby`.

## Limits of the model

- **Corners are conservative.** Widths around corners can come out up to 2 % too narrow, never too wide.
- **Aisles** between furniture are measured as part of the way out of a room. An aisle that is not on
  any way out must be declared as a corridor to be measured.
- **One clearance limit** covers corridors, doors and ways out. Doors have no limit of their own.
- **People** are circles that walk at a constant preferred speed and take the quickest way. There is no
  smoke, panic, reaction time or assisted evacuation.
- **Projected CRS** coordinates are used as they are, so distances carry the projection's scale error,
  up to about 0.04 % in UTM.
- **Accessibility** is not modelled: no turning circles, door forces, slopes or thresholds.

## Determinism

The scene is on an integer grid, the engine uses its own trigonometry and is compiled without floating
point contraction or fast-math; CMake refuses such flags. Every tick is hashed into a chain. Pictures
come from llvmpipe with fixed vector width, so their pixels do not depend on the machine's GPU.

To accept an intended change of the pictures:

```sh
CHORA_UPDATE_GOLDEN=1 ctest --test-dir build -R chora_golden_render   # then look at tests/golden
```

## Tests

```sh
cmake -S . -B build && cmake --build build --target chora_tests -j && ctest --test-dir build -L chora
docker build -f deploy/Dockerfile --target test -t chora-test . && docker run --rm --network none chora-test
```

The second line runs everything, with the pinned renderer and the Python tests. `ctest -L headless` runs only
the golden pictures. `CHORA_CHECK_TIMING=1` also enforces the time limit of the sightline check: 200 ms for
50,000 triangles over 40 m x 40 m, with four sensors and a grid of 0.25 m, including the time to build
the search tree. Measured on 2026-12-23 on a shared virtual server with 8 x86-64 cores: 166 to 202 ms with
one thread, 72 to 84 ms with four.

## Fuzzing

```sh
cmake -S . -B build-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCHORA_BUILD_FUZZERS=ON -DCHORA_BUILD_TESTS=OFF
cmake --build build-fuzz
mkdir -p corpus && build-fuzz/engine/fuzz_gltf -runs=1000000 corpus engine/fuzz/corpus/gltf
```

`chora_fuzz_guest <target>` is the same code as a guest for Laplace, which records the crashing
iteration so that it can be debugged backwards. Outside Laplace, `chora_fuzz_guest <target> <file>`
replays an input.

What has been run so far, without a crash, an ASan or UBSan report, or a hang on the current SVG reader:

| Run | Inputs | Finds |
|---|---|---|
| libFuzzer with ASan and UBSan, all seven readers, in CI on every change | 1,000,000 per reader; `sketch` stops after five minutes, at about 300,000 | memory errors, undefined behaviour, hangs |
| the same for `sketch`, by hand | 1,000,000 | the same |
| Laplace, every input from a fresh snapshot of the machine | 1,050,034: 150,000 per reader, 150,034 for `svg` | crashes, undefined behaviour (traps), wrong use of the C++ library |
| the 6,224 inputs that Laplace kept, replayed with ASan and UBSan | 6,224 | memory errors that did not crash inside Laplace |

The guest inside Laplace is built without ASan. Laplace was a development version, not a release.
Its runs for the six readers other than `svg` are from before the limit on crossing lines was added.
