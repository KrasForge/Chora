---
type: system
title: Heat and sound fields
description: How Chora solves heat in solids and sound in fluids on a box of equal cells, how each solver checks its own balance, and how field documents and STEP assemblies become verdicts.
tags: [fields, heat, thermal, acoustics, fdtd, conjugate-gradients, voxelizer, step]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:49:59.503Z
sources:
  - id: openwiki-source-bed6f37f462678ec343844b3
    resource: repo://include/chora/field/grid.h
  - id: openwiki-source-712f979c4c92b03631981a77
    resource: repo://include/chora/field/heat.h
  - id: openwiki-source-f323e686aebcf830cd9669b1
    resource: repo://python/chora/_step_worker.py
  - id: openwiki-source-7bd9aa07d940c941a10d7874
    resource: repo://python/chora/bridges/morphe_thermal.py
  - id: openwiki-source-ddb34b202b5581c1032dd402
    resource: repo://python/chora/field.py
  - id: openwiki-source-21a3055e5e6d8f223a13b51b
    resource: repo://python/chora/step.py
  - id: openwiki-source-0577012c10b778f9b05c9acb
    resource: repo://src/field/heat.cpp
  - id: openwiki-source-5551dd3d778c3e0ed386dda3
    resource: repo://src/field/voxel.cpp
  - id: openwiki-source-4c0e2d152bb6f62aadf59feb
    resource: repo://src/field/wave.cpp
generated: { by: "claude-code", at: "2026-12-24T00:49:59.503Z" }
---

# Heat and sound fields

A field problem is a box of equal cells with a material number in each cell. Two solvers work on it: `pcg_heat` and
`fdtd_wave`. Both return a status, and a result counts only when that status is `OK`.

A grid has at most 4096 cells along each axis and 2^25 cells in total. x runs fastest. Lengths are in metres and
temperatures in degrees Celsius.

## Heat

Material 0 is open air. It is not simulated; a solid cell beside it loses heat through the `air` surface. Each side of
the box, and the air, is insulated, held at a temperature, or cooled by convection with a film coefficient. A material
can conduct differently along z, for layered plates such as circuit boards.

The method is finite volumes: what leaves one cell enters the next. The equations are solved by conjugate gradients
with a modified incomplete Cholesky preconditioner. Temperatures are counted from the coldest surroundings during the
solution, so that a small rise on a warm background keeps its digits. All loops run in cell order on one thread.

| Function | Answers |
|---|---|
| `steadyHeat` | the state that no longer changes |
| `stepHeat` | backward Euler steps from a uniform start; needs the heat capacity of every material |

A body without any way out for its heat has no steady state and is refused as `field.closed`.

### Leakage and runaway

A part turns power into heat, spread evenly over its cells. Its leakage can double every few degrees. `steadyHeat` then
alternates between temperature and leakage, starting cold. The temperature only rises on the way, so the solver reaches
the lowest stable state if there is one. If there is none, a part passes the ceiling of 1000 °C and the status is
`THERMAL_RUNAWAY`.

### Statuses

| Status | Meaning |
|---|---|
| `OK` | solved, and the balance holds |
| `NOT_CONVERGED` | iterations or leakage rounds ran out |
| `NOT_FINITE` | a number is not finite |
| `CONSERVATION_RESIDUAL_EXCEEDED` | in, out and stored heat differ by more than 1e-6 of what flows |
| `THERMAL_RUNAWAY` | no stable state below the ceiling |

## Sound

`runWave` keeps pressure in the middle of each cell and velocity on the faces, and steps them in turn (FDTD). Material 0
is a rigid body. Each side of the box reflects like a rigid wall or absorbs in a matched layer (PML) of 4 to 100 cells,
which lies inside the grid.

A step longer than the Courant limit is refused as `field.cfl`. Without a stated step the solver takes 0.95 times the
limit. After every step it compares the energy outside the absorbing layers with what sources brought in and what left.
For this scheme the two agree but for rounding, so a relative error above 1e-9 stops the run. Layers of cells can run on
several threads with the same bits as a result.

## From a document to a verdict

`chora.field.solve` takes a `chora.field-v1` document. Shapes are boxes that are painted in order, so a later shape
covers an earlier one. A cell belongs to a shape when its middle does. A shape that covers no cell is refused as
`field.thin`, and a setting that has no meaning for the chosen solver as `field.unused`.

`accepted` is true only when the status is `OK` and every stated limit holds. For heat, each part reports the mean and
hottest temperature of its *body*. With a `junction_resistance`, the report adds the junction temperature, mean body
temperature plus resistance times power, and the limit applies to that. The entry `measured` says which one was used.
For sound, each receiver reports its peak pressure and strongest frequency.

`Solution.frame()` writes the layer with the largest value as a canvas file.

## Boards from STEP files

A `chora.board-v1` document names a STEP file, a material for each solid, and the power of each component, because STEP
files do not hold the power. `morphe_thermal.check_file` then works like this:

1. The STEP file must lie beside the document or below it, and may have at most 64 MiB.
2. `chora.step.solids` starts a separate Python process with the CAD kernel. It has 120 seconds, a limit on memory and
   almost no environment. `CHORA_STEP_PYTHON` names the Python to use when the kernel is not installed in this one.
3. Every solid must match a material, and every powered component must exist. What is missing is listed by name.
4. `voxelize` marks the cells whose middle lies inside each mesh. A mesh with a hole is refused as `voxel.open`.
   Components are placed last and keep their cells where solids overlap.
5. The heat solver runs with one cell of open air around everything.

The report can carry two warnings. `SOLID_LOST` means that a solid without power is thinner than a cell and was left out.
`NOT_IN_CONTACT` means that a component touches no other solid on this grid and cools only through the air. A powered
component thinner than a cell is an error.

## Limits of the model

Radiation, air flow and the resistance of solder joints are not modelled. They count only as far as the film coefficient
includes them. The board document should state where its power figures come from.

## Tests

`tests/unit/test_heat.cpp` and `test_wave.cpp` compare the solvers with closed-form solutions; the README lists the
errors. `test_voxel.cpp` covers the meshes, `python/tests/test_field.py` the documents and the command. The STEP test is
skipped without the CAD kernel. The fuzz target `mesh` feeds damaged meshes to the voxelizer and heats what has an inside.

## Related pages

- [Bridges to other systems](../integrations/bridges.md)
- [Arrow tables and viewport buffers](../architecture/data-and-buffers.md)
- [Command line](../operations/command-line.md), command `solve-field`
