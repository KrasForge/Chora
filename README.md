# Chora

Chora checks building layouts. It imports a floor plan with furniture and surroundings, measures how
wide the ways out are, looks for areas without an exit, simulates an evacuation, and writes a signed
receipt that anybody can verify offline. A few headers come from the game engine
[Charta](https://github.com/KrasForge/Charta), see `third_party/charta`.

> Chora is being added in steps (#1 to #10). This page describes the parts that are in place.

**A receipt reports simulation checks of the stated scene against the stated limits. It is not a
certification of compliance with any building code.**

## Install

```sh
pip install '.[step]'      # needs a C++17 compiler and Python 3.12 or later; [step] adds STEP import
```

Renders need Linux with Mesa's EGL and llvmpipe. Without them the checks still run, without pictures.

## Use

The formats are in [`schemas/`](schemas): the import manifest (metres, written by hand), the scene
(what it became, integers of 0.1 mm), and the scenario. A working example
of a manifest is in [`python/tests/conftest.py`](python/tests/conftest.py).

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
