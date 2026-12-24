---
type: integration
title: MCP server
description: The six tools that agents call through chora serve, what they accept, how each call is isolated and limited, and who may call.
tags: [mcp, agents, server, security, workspace, tools]
verified:
  - by: openwiki/0.11.0
    at: 2026-12-24T02:50:59.361Z
sources:
  - id: openwiki-source-201eb5c60be368f57ed25aa3
    resource: repo://python/chora/jobs.py
  - id: openwiki-source-f9b7b004c413d93ba5ef6401
    resource: repo://python/chora/mcp/access.py
  - id: openwiki-source-7486191afdfe8ef1dad0c9ab
    resource: repo://python/chora/mcp/server.py
  - id: openwiki-source-ceca70cadfc0ca523d3cc215
    resource: repo://python/chora/sources.py
  - id: openwiki-source-7eda47313100f0c3283ae1fc
    resource: repo://python/chora/workspace.py
generated: { by: "claude-code", at: "2026-12-24T02:50:59.361Z" }
---

# MCP server

`chora serve --workspace DIR` answers on `127.0.0.1:8200/mcp`. It serves agents, so every answer is short and every
error is explicit.

| Tool | Answer |
|---|---|
| `chora_validate_model` | units, ledgers, whether the step is small enough, and how a drawing was read |
| `chora_run_sweep` | survival rate, worst margin, the first failure with its cause |
| `chora_rewind_inspect` | values, derivatives and the largest changes before a tick |
| `chora_layout_graph` | positions, clusters and cut points |
| `chora_solve_field` | heat or sound against limits |
| `chora_render_frame` | a PNG |

## What a tool accepts

A file is named by its path in the workspace, `artifact://<sha256>.<ending>` or `run://<digest of the receipt>`.
`#seed=12&name=value` after a model or a run picks one run.

`sources.to_model` turns four kinds of document into a model: a model, a drawing, a worker pool and a lending market. The
last two have a fixed sweep, and the tool refuses another one.

`changes` is a JSON merge patch for this call only. An agent can try other settings without a copy of the file. It cannot
change the schema of the file.

## Answers

An answer stays below 2,048 bytes. `Workspace.fit` drops optional parts of a longer one and names a file with all of it.
Tables and pictures go to `.praxis/artifacts`, runs to `.chora/runs`.

Every error says `"approved": false`. Only `"approved": true` is a pass. A sweep or a board that fails also leaves a
[card](gate-and-cards.md) and names its folder.

## Isolation

`jobs.run` starts a new process for each call. The process group is killed when the client cancels or the time is over
(`--timeout`, 300 seconds). The process has limits on memory and processor time. There is one slot for each GiB of
`CHORA_MEMORY_MB`, so a server with 1,024 MB runs one job at a time.

Paths are resolved before use, so a link cannot lead out of the workspace. A run is named by the digest of its receipt;
an altered receipt no longer fits its name.

## Who may call

Beyond localhost the server refuses to start without a token file and mutual TLS. Each token has scopes, and each path
needs one:

| Scope | Path |
|---|---|
| `chora:use` | `/mcp` |
| `chora:validate` | `/v1/validate`, the [gate](gate-and-cards.md) |

The token file is read again for every request, so a changed token counts at once. `/healthz` is open.

## Tests

`python/tests/test_mcp.py` talks to a real server: failures found and inspected, cancelled calls, altered receipts, long
answers, certificates and tokens.

## Related pages

- [Praxis gate and failure cards](gate-and-cards.md)
- [Sweeps, causes and signed receipts](../simulation/sweeps-and-receipts.md)
- [Command line](../operations/command-line.md)
