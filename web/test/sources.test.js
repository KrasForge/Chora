import assert from 'node:assert/strict';
import { test } from 'node:test';
import { describe, fromLaplace, fromPraxis, fromRun } from '../sources.js';
import { pyramid } from '../timeline-view.js';

test('a run', () => {
  const line = fromRun({ dt: 0.5, time_unit: 's', quantities: [{ name: 'a', unit: 'm' }] }, { a: Float64Array.of(1, 2, 3) }, { first: 10, outcome: { status: 'BREACH', tick: 12 } });
  assert.deepEqual(line.marks, [2]);
  assert.deepEqual(describe(line, 1), { where: 'tick 11, 5.5 s', values: [{ name: 'a', unit: 'm', value: 2 }], events: [] });
});

test('writes in a Laplace recording come in the order of the recording', () => {
  const answer = (e, o, i) => `last write at epoch=${e} offset=${o} insn=${i} pid=1 rip=0x401000`;
  const line = fromLaplace([
    { addr: '0x7ffe0010', len: 4, answer: answer(3, 7, 90) },
    { addr: 4096, len: 8, answer: answer(3, 2, 99) },
    { addr: 1, answer: 'unchanged within the retained window; now at epoch=1 offset=0' },
  ]);
  assert.equal(line.length, 2);
  assert.deepEqual(line.lanes, ['0x1000', '0x7ffe0010']);
  assert.equal(describe(line, 1).events[0].label, '4 bytes written by 0x401000');
  assert.equal(line.where(0), 'epoch 3, offset 2, instruction 99');
  assert.throws(() => fromLaplace([{ addr: 1, answer: 'no write found' }]), { code: 'timeline.invalid' });
});

test('events of a Praxis host', () => {
  const entry = (cursor, type, payload, process = 'p1') => ({ cursor, event: { process_id: process, type, payload, parent_id: null, event_id: `e${cursor}`, timestamp: '2026-01-01T00:00:00Z', schema_version: 1 } });
  const line = fromPraxis([entry(9, 'process.outcome', { status: 'failed' }), entry(4, 'process.created', {}), entry(6, 'process.state', { state: 'running' }, 'p2')]);
  assert.deepEqual(line.events.map((e) => [e.lane, e.label, e.bad]), [['p1', 'process.created', false], ['p2', 'process.state: running', false], ['p1', 'process.outcome: failed', true]]);
  assert.throws(() => fromPraxis([{ cursor: 'x' }]), { code: 'timeline.invalid' });
});

test('no peak is lost when a series is made smaller', () => {
  const values = new Float32Array(50001);
  values[33333] = 7;
  values[100] = -3;
  for (const level of pyramid(values)) {
    assert.equal(Math.max(...level.filter((_, i) => i % 2)), 7);
    assert.equal(Math.min(...level.filter((_, i) => !(i % 2))), -3);
  }
});
