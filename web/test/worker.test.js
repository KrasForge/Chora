// The worker's side of the client, with and without shared memory.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';

const wasm = readFileSync(new URL('../chora.wasm', import.meta.url));
globalThis.fetch = async () => new Response(wasm);
const answers = [];
globalThis.self = { crossOriginIsolated: false, postMessage: (message, moved) => answers.push(structuredClone(message, { transfer: moved })) };
await import('../worker.js');
const ask = async (method, ...args) => {
  await self.onmessage({ data: { id: 1, method, args } });
  return answers.pop();
};
await ask('load', 'x');

for (const isolated of [false, true])
  test(`arrays arrive ${isolated ? 'as shared memory' : 'as moved buffers'}`, async () => {
    self.crossOriginIsolated = isolated;
    const { value: graph } = await ask('openGraph', Uint32Array.of(0, 1, 1, 2), 3);
    const { value } = await ask('layout', graph, 3, 50);
    assert.equal(value.positions.length, 6);
    assert.equal(value.positions.buffer instanceof SharedArrayBuffer, isolated);
  });

test('all sections of a frame arrive', async () => {
  self.crossOriginIsolated = false;
  const file = readFileSync(new URL('../../tests/data/graph.viewport', import.meta.url));
  const { value, error } = await ask('viewport', new Uint8Array(file).buffer);
  assert.equal(error, undefined);
  assert.equal(value.kind, 'graph');
  assert.equal(value.sections['node.position'].length, 2 * value.sections['node.cluster'].length);
  assert.equal(value.sections['edge.nodes'].length, 6);
});

test('an error keeps its code', async () => {
  assert.equal((await ask('go', 999, 1)).error.code, 'handle');
});
