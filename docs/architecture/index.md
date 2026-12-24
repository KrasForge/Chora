# Files

- [Arrow tables and viewport buffers](data-and-buffers.md) - How column data enters the engine without copies through the Arrow C Data Interface, how canvas buffers leave as chora.viewport-v1, and what is checked at each border.
- [Determinism and state history](determinism.md) - The rules that make Chora's results equal bit for bit on every compiler, platform and thread count, and how states are hashed, rewound and forked.
- [Architecture overview](overview.md) - The layers of Chora v2, what each one owns, how a request runs from a document to a verdict, and the rules that hold everywhere.
