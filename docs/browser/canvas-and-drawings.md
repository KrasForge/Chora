---
type: component
title: Browser module, canvas and drawings
description: How the same engine runs in a browser with equal digests, how the WebGL2 views and the worker fit together, and how a drawing becomes a model or a field.
tags: [browser, wasm, webgl2, canvas, sketch, modulo]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-d44494ef3e497fea81240ef8
    resource: repo://CMakeLists.txt
  - id: openwiki-source-052b35bb4fe27150458d86c4
    resource: repo://python/chora/sketch.py
  - id: openwiki-source-4ea4be1e1f5f72a0d674c299
    resource: repo://src/render_gl/egl.cpp
  - id: openwiki-source-c348adff125ea3c015130642
    resource: repo://src/sketch/sketch.cpp
  - id: openwiki-source-11436de4561d293cc34abe69
    resource: repo://src/wasm/module.cpp
  - id: openwiki-source-79247f18545e4091a7cb1aeb
    resource: repo://web/worker.js
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# Browser module, canvas and drawings

`web/` holds plain ES modules and `chora.wasm`, the core compiled for WebAssembly. The module gives the same digests as the
native engine, so a browser can repeat a run from a receipt. Modulo carries a pinned copy.

## Parts

| File | Role |
|---|---|
| `src/wasm/module.cpp` | a C interface over the core: runs, graphs, canvas buffers, drawings |
| `web/kernel.js` | loads the module and copies arrays in and out |
| `web/worker.js`, `web/client.js` | the kernel in a worker; each method gives a promise |
| `web/graph-view.js`, `timeline-view.js`, `field-view.js` | WebGL2 views |
| `web/sources.js` | one timeline from a Chora run, a Laplace recording or Praxis events |

The module is built as standalone WebAssembly without generated JavaScript, with at most 2 GB of memory. Its functions
return a negative number after an error, and `chora_error` gives the code and the text. `kernel.js` throws them as a
`ChoraError`, with the same codes as in Python.

Arrays from the worker are shared memory when the page is cross-origin isolated. Otherwise the buffers are moved. A page
needs `'wasm-unsafe-eval'` in its script policy to compile the module.

The views take their shaders from the module. `src/render_gl/shaders.h` is the one source for them and for the pictures
that `chora_gl` draws on a server.

## Drawings

A drawing (`chora.sketch-v1`) is a list of shapes with points and text. `src/sketch/sketch.cpp` reads it, so Python and
the browser get the same document. The result is a model or a field, together with a reading:

- `elements` says what each shape became, such as stock, flow, parameter or heat source.
- `problems` lists what had to be guessed, such as a missing start value or the direction of a line without an arrow head.

A guess does not stop the reading. Whoever uses the document has to show the guesses: the command `read-sketch` prints
them, and the MCP tool returns them as `guesses`. A drawing has no invariants, so a sweep of it needs `changes` that add
one.

## Build and test

```sh
web/build.sh OUT_DIR            # in the emsdk image that the CI pins
node --test web/test/*.test.js  # digests, layouts and drawings equal to the native engine
```

`chora.wasm` is not in the repository. The CI job "Browser module" builds it, tests it and keeps it as an artifact.
`python/tests/test_browser.py` checks that the expected values are those of the native engine.

## Related pages

- [Determinism and state history](../architecture/determinism.md)
- [Arrow tables and viewport buffers](../architecture/data-and-buffers.md)
- [Praxis gate and failure cards](../integrations/gate-and-cards.md)
