---
type: architecture
title: Arrow tables and viewport buffers
description: How column data enters the engine without copies through the Arrow C Data Interface, how canvas buffers leave as chora.viewport-v1, and what is checked at each border.
tags: [arrow, parquet, viewport, buffers, validation, rendering]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:49:59.503Z
sources:
  - id: openwiki-source-2458c852557ebdbbc46ce565
    resource: repo://include/chora/io/arrow.h
  - id: openwiki-source-f923c9ee3cc24ede8af2f966
    resource: repo://include/chora/io/viewport.h
  - id: openwiki-source-b4724f1a0955bb466453c60c
    resource: repo://python/chora/table.py
  - id: openwiki-source-d03a11ad22f479baeb87db11
    resource: repo://src/io/viewport.cpp
  - id: openwiki-source-4ea4be1e1f5f72a0d674c299
    resource: repo://src/render_gl/egl.cpp
  - id: openwiki-source-ab647c2f80ae7689990e81da
    resource: repo://src/render_gl/frame.h
generated: { by: "claude-code", at: "2026-12-24T00:49:59.503Z" }
---

# Arrow tables and viewport buffers

The C++ core never opens a file. Tables reach it as pointers to column buffers, and pictures leave it as one
buffer that a canvas can use in place. The two formats have separate checks, because their data comes from
different places.

```text
Parquet / Arrow file --> chora.table.read (pyarrow, checks) --> ArrowArrayStream --> arrow::importStream --> CSR, filters
engine results --> arrow::exportStream --> pyarrow, DuckDB, NumPy
positions, cells, lines --> viewport::write --> chora.viewport-v1 --> canvas
```

## Tables that come in

`python/chora/table.py` does all file reading. It looks at the first bytes, not at the file name, and accepts only
Parquet (`PAR1`) and Arrow files (`ARROW1`). An Arrow file is mapped into memory; a Parquet file is decoded once.

The limits are 200 million rows and 2 GiB for a decoded table. Parquet is read one row group at a time, and the
size is added up on the way, because the sizes that a file states about itself are not trusted. Then
`table.validate(full=True)` checks offsets, lengths and null bitmaps. This step matters: the C interface does not
carry buffer sizes, so the engine cannot check them itself.

`prepare` casts what the engine does not take as it is: dictionaries, times, booleans, short integers,
half-precision and decimal numbers. The engine knows nine types: 64 and 32 bit floats, signed and unsigned
integers of 32 and 64 bits, unsigned bytes, and text with 32 or 64 bit offsets.

`arrow::importStream` takes over the stream and points into the producer's buffers. Every `Chunk` holds a shared
owner, so the memory lives as long as somebody uses it. The function refuses:

- types it does not know, and dictionary-encoded columns;
- wrong numbers of buffers or children, missing or misaligned buffers;
- negative or impossible lengths, and text offsets that run backwards;
- two columns with one name.

pyarrow itself has ended the process on some damaged Parquet files. Read untrusted files in a child process.

## Tables that go out

`arrow::exportStream` hands out numeric columns of equal length. The exported array keeps the owner alive, so
pyarrow, DuckDB and NumPy can read results without a copy. Text columns are not exported.

## The canvas buffer

`chora.viewport-v1` is one buffer:

| Bytes | Content |
|---|---|
| 0 to 7 | `CHORAVP1` |
| 8 to 11 | length of the header, little-endian |
| 12 to 15 | zero |
| from 16 | JSON header, see `schemas/chora.viewport-v1.json` |
| then | sections, each at a multiple of 64 bytes |

A frame is a `graph`, a `timeline` or a `field`. The set of sections is fixed, and each has one type and shape:

| Kind | Sections |
|---|---|
| graph | `node.position` (2 floats), `node.size`, `node.color`, `node.cluster`, `edge.nodes`, `edge.color` |
| timeline | `line.value`, `line.start` |
| field | `field.value`, `field.size` |

Positions are flat, which is why a three-dimensional graph layout goes to a table instead.

`write` and `read` run the same semantic check: known sections, no duplicates, finite numbers, one entry for each
node, edges that name existing nodes, and field sizes that match the number of cells. `read` also checks the layout
of the buffer. It limits the header to 64 KiB and 32 sections, and wants the sections to follow each other without
gaps beyond the 64-byte rounding.

To add a section, extend `kRules` in `src/io/viewport.cpp`, the check beside it, and the schema. The seeds in
`tests/fuzz/targets.cpp` should then show the new section too.

## Pictures without a display

`chora_gl` is a separate library that fills triangles through surfaceless EGL. All projection and shading happens on
the CPU before that. It accepts only Mesa's `llvmpipe` as renderer. Any other driver, a missing EGL or an empty frame
is an error, so no blank picture can pass as a result. PNG files come from a fixed encoder without metadata. The Python
module links this library but does not offer it to Python yet.

## Tests

`tests/unit/test_arrow.cpp`, `tests/unit/test_viewport.cpp` and `python/tests/test_table.py` cover both borders. The
fuzz targets `arrow` and `viewport` feed them hostile input, see [tests and fuzzing](../testing/tests-and-fuzzing.md).

## Related pages

- [Architecture overview](overview.md)
- [Graph kernel](../graphs/graph-kernel.md), the main user of tables
- [Heat and sound fields](../fields/heat-and-sound.md), which writes `field` frames
