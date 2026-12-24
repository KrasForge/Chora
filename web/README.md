# Chora in the browser

Plain ES modules without dependencies. `chora.wasm` is the same engine as everywhere else: it gives the same digests.

| File | What it does |
| --- | --- |
| `kernel.js`, `worker.js`, `client.js` | the simulator, layouts and the drawing reader, beside the page in a worker |
| `graph-view.js`, `timeline-view.js`, `field-view.js` | WebGL2 pictures, with the shaders that the module carries |
| `sources.js` | one timeline from a Chora run, writes in a Laplace recording, or events of a Praxis host |

Arrays come from the worker as shared memory when the page is cross-origin isolated. Without isolation the buffers are
moved, which needs no header and copies nothing twice.

Build: `web/build.sh OUT_DIR` in the emsdk image that CI pins. Test: `node --test web/test/*.test.js`.
Measure: `node web/bench/run.mjs`, described at the top of the file.

## Why not sigma

Modulo already has sigma. Both drew the same 100,000 nodes and 199,998 edges while the view moved in every frame:

| | sigma 3.0.2 | Chora |
| --- | --- | --- |
| Moving view | 22 to 32 fps | 60 fps |
| New values for all nodes in each frame | 7 to 10 fps | 60 fps |
| Data to first picture | 1.1 to 1.6 s | 62 to 85 ms |

A timeline of 50,000 ticks with two series was drawn at 60 fps. Going to any tick took 0.4 to
2.3 ms (median) and at most 72 ms. A layout with 300 iterations took 1.7 s. 60 fps is the limit of the display clock. Two runs on 24 December 2026, on a computer in use, with Chromium 156 without a window, 1920 × 1080, NVIDIA
GeForce RTX 3060, driver 610.57.04. sigma is still right for small graphs with rich labels.
