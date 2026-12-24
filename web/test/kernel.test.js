// The module under Node: the same bits as the native engine, and plain answers to bad input.
import assert from 'node:assert/strict';
import { readFileSync, readdirSync } from 'node:fs';
import { test } from 'node:test';
import { Kernel } from '../kernel.js';

const root = new URL('../../', import.meta.url);
const read = (path) => readFileSync(new URL(path, root));
const kernel = await Kernel.load(read('web/chora.wasm'));
const expected = JSON.parse(read('tests/determinism/browser.json'));

test('the module is smaller than 1.5 MB before compression', () => assert.ok(read('web/chora.wasm').length < 1.5e6));

test('states have the digests of the native engine, also after going back', () => {
  for (const { model, seed, tick, status, state_sha256: digest } of expected.runs) {
    const run = kernel.openRun(read(`examples/models/${model}.json`).toString(), { seed });
    assert.equal(kernel.go(run, tick).status, status);
    assert.equal(kernel.digest(run), digest, `${model} ${seed}`);
    if (kernel.go(run, Math.floor(tick / 2)).tick >= kernel.oldest(run)) kernel.go(run, tick);
    assert.equal(kernel.digest(run), digest, `${model} ${seed} after going back`);
    kernel.closeRun(run);
  }
});

test('a layout has the bits of the native engine', async () => {
  const { nodes, pairs, position_sha256: digest } = expected.layout;
  const graph = kernel.openGraph(Uint32Array.from(pairs.flat()), nodes);
  const { positions } = kernel.layout(graph, nodes, 1000);
  const hash = await crypto.subtle.digest('SHA-256', positions);
  assert.equal(Buffer.from(hash).toString('hex'), digest);
  assert.equal(kernel.clusters(graph, nodes).count, expected.layout.clusters);
  assert.deepEqual([...kernel.near(graph, 0, 1)].sort((a, b) => a - b), expected.layout.near);
});

test('drawings are read as the native reader does', () => {
  for (const file of readdirSync(new URL('examples/sketches/', root))) {
    const reading = kernel.readSketch(JSON.parse(read(`examples/sketches/${file}`)));
    assert.deepEqual(reading, expected.sketches[file.replace('.json', '')]);
  }
});

test('errors keep their code, and the module goes on', () => {
  assert.throws(() => kernel.openRun('{}'), { name: 'ChoraError' });
  assert.throws(() => kernel.viewport(new ArrayBuffer(64)), { code: 'viewport.magic' });
  assert.throws(() => kernel.openGraph(Uint32Array.of(0, 9), 3), { code: 'graph.node' });
  assert.throws(() => kernel.go(12345, 1), { code: 'handle' });
  assert.throws(() => kernel.readSketch({}), { code: 'sketch.invalid' });
  assert.equal(kernel.version(), expected.engine);
});
