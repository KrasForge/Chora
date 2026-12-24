---
type: system
title: Graph kernel
description: How Chora loads edge tables into compact graphs, filters and edits them, computes force layouts and structure measures, and moves quantities along edges.
tags: [graphs, csr, layout, barnes-hut, pagerank, communities, contagion]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T00:49:59.503Z
sources:
  - id: openwiki-source-728b44b70af45626740daddb
    resource: repo://include/chora/graph/csr.h
  - id: openwiki-source-9269a5578286e0a157d5b4b6
    resource: repo://include/chora/graph/edit.h
  - id: openwiki-source-6708428b2e1187316435e9da
    resource: repo://include/chora/graph/flow.h
  - id: openwiki-source-53ef54658d38fe4944ea0709
    resource: repo://include/chora/graph/layout.h
  - id: openwiki-source-d8fc878d41783c46b772b2e9
    resource: repo://src/graph/csr.cpp
  - id: openwiki-source-c5525441b8831a2e5dc2f633
    resource: repo://src/graph/edit.cpp
  - id: openwiki-source-a4e79fbc7ba2e8a04b282460
    resource: repo://src/graph/flow.cpp
  - id: openwiki-source-bf4882aac78c0178e628a3e5
    resource: repo://src/graph/layout.cpp
generated: { by: "claude-code", at: "2026-12-24T00:49:59.503Z" }
---

# Graph kernel

The kernel turns a table of edges into a compact graph, places its nodes for a canvas, and measures it. It lives in
`src/graph` and is offered to Python as `_engine.Graph` and `_engine.EditedGraph`. The command is `chora layout-graph`.

## The graph in memory

`Csr` stores the outgoing edges of each node side by side, ordered by target. Each edge keeps the `row` it had in the
table, so further columns can be looked up later. Nodes are numbered in ascending order of their ID. The numbering
therefore does not depend on how the table was sorted.

`buildCsr` takes integer or text IDs, but not a mix of the two. It refuses missing IDs, weights that are not finite and more
than 100 million edges. Integer IDs with a small range use a lookup table, others are sorted; text IDs go through a hash
table and are sorted afterwards. Without a weight column every weight is 1.

`transpose` gives the same edges seen from their targets, `undirected` both directions without self loops.

## Filters

`matching(table, expression)` marks the rows for which a condition such as `time >= 100 and weight > 2` holds. The language
is that of the [models](../simulation/models.md), without units and random draws. It is parsed into fixed instructions and
never run as code. Text columns and columns with missing values cannot be used. `filtered` drops the other edges and
keeps all nodes and their numbers, so results stay comparable.

## Edits

`EditedGraph` collects added and removed edges in a buffer and merges them when `graph()` is called. The result is the same
as if the graph had been built from the changed table. A new edge gets the next free row. The set of nodes is fixed; a
new node needs a new graph.

## Layout

`layoutGraph` computes a force layout in two or three dimensions. Nodes repel each other, edges pull like springs, and a
weak pull to the origin keeps separate parts together.

1. The graph is coarsened by pairing strongly tied neighbours until about 60 nodes remain or it stops shrinking.
   Leftover neighbours of one node are paired with each other, because star graphs would never shrink otherwise.
2. The coarsest graph starts from seeded random positions.
3. Each level is relaxed and then hands its positions to the next finer one.

Within a step, the nodes are sorted along a space-filling key and put into a tree. A far group of nodes acts as one
(Barnes-Hut) when it is smaller than `theta` times its distance. Each node's force is computed alone from a tree that all
threads only read, so the thread count does not change the bits.

The layout stops when nodes move less than the tolerance on average, 0.02 edge lengths by default. When the iterations
run out first, `converged` is false. Weights are strengths relative to the mean, and negative ones are refused.

## Structure

| Function | Gives |
|---|---|
| `components` | the connected part of each node, ignoring directions |
| `cuts` | nodes and edges whose loss alone splits a part |
| `minCut` | the lightest set of edges that separates two nodes, along directions |
| `pagerank` | weighted rank, sums to 1 |
| `betweenness` | share of shortest paths through each node, from up to 256 sampled starts by default |
| `communities` | clusters by modularity (Louvain) |

Numbers of parts follow the lowest node in them, so they do not depend on the order of the work.

## Flows along edges

- `spread` passes a share of what each node holds along its edges. It makes and loses nothing; a relative error above 1e-9
  is refused as `graph.conservation`.
- `contagion` follows defaults. An edge from a to b says that a owes b its weight. A node whose losses reach its capital
  defaults in the next round, until no further node falls.
- `epidemic` infects by chance. The draw of an edge belongs to its table row, so removing other edges does not change
  it. That makes a comparison with and without some edges fair.

Mind the direction of the edges in `contagion`: from debtor to creditor.

## The command

`chora layout-graph edges.parquet --out graph.viewport` also computes clusters, components and PageRank. The canvas file
holds position, size (from PageRank), cluster and edges. With a name that ends in `.arrow` it writes a table of the nodes
instead, and this is the only output for three dimensions. The command ends with status 1 when the layout did not
converge.

## Tests and speed

`tests/unit/test_graph.cpp`, `python/tests/test_graph.py` and `python/tests/test_table.py` cover the kernel; the parity
test hashes layouts and measures of a graph with 5,000 nodes. The fuzz targets `graph` and `filter` run it on arbitrary
input. `benchmarks/load_graph.py` and `benchmarks/layout_graph.py` measure against the limits in the README.

## Related pages

- [Arrow tables and viewport buffers](../architecture/data-and-buffers.md)
- [Determinism and state history](../architecture/determinism.md)
- [Command line](../operations/command-line.md)
