// Each source becomes the same timeline: positions 0 to length - 1, series with a value at each, and events.
// `where(position)` says in words what a position is in the source, so that it can be found again there.
import { ChoraError } from './kernel.js';

const bad = (detail) => new ChoraError('timeline.invalid', detail);

function timeline(source, length, { series = [], events = [], marks = [], where }) {
  if (!(length >= 1 && length <= 1e7)) throw bad('a timeline has 1 to 10,000,000 positions');
  const lanes = [...new Set(events.map((e) => e.lane))];
  return { source, length, series, events, lanes, marks, where };
}

/** A run of a model, from the arrays that `past` gave. `outcome` marks where it broke a limit. */
export function fromRun(about, values, { first = 0, outcome } = {}) {
  const names = Object.keys(values);
  if (!names.length) throw bad('there is no value to show');
  const length = values[names[0]].length;
  if (names.some((n) => values[n].length !== length)) throw bad('the values differ in length');
  const units = new Map((about.quantities ?? []).map((q) => [q.name, q.unit === 'no unit' ? '' : q.unit]));
  return timeline('chora', length, {
    series: names.map((name) => ({ name, unit: units.get(name.replace(/\[.*/, '')) ?? '', values: values[name] })),
    marks: outcome && outcome.status !== 'OK' ? [outcome.tick - first] : [],
    where: (i) => `tick ${first + i}, ${+((first + i) * about.dt).toPrecision(6)} ${about.time_unit ?? ''}`.trim(),
  });
}

/** A chora.viewport-v1 buffer of the kind timeline, with one line for each entry of line.start. */
export function fromViewport(frame, names = []) {
  const { 'line.value': all, 'line.start': start } = frame.sections;
  if (!all) throw bad('the buffer holds no lines');
  const starts = start?.length ? [...start] : [0];
  const series = starts.map((from, i) => ({ name: names[i] ?? `line ${i + 1}`, unit: '', values: all.subarray(from, starts[i + 1] ?? all.length) }));
  return timeline('chora', Math.max(...series.map((s) => s.values.length)), { series, where: (i) => `tick ${frame.tick + i}` });
}

const field = (text, name) => {
  const found = new RegExp(`\\b${name}=(0x[0-9a-fA-F]+|\\d+)`).exec(text);
  return found ? BigInt(found[1]) : null;
};
const order = (a, b) => (a < b ? -1 : a > b ? 1 : 0);

/**
 * Writes to memory in a Laplace recording: entries {addr, len, answer}, where `answer` is the text of
 * watch_last_write. A position is one write, in the order of the recording (epoch, offset, instruction).
 */
export function fromLaplace(writes) {
  const found = [];
  for (const w of writes) {
    if (typeof w?.answer !== 'string' || w.addr === undefined) throw bad('a write has addr and the answer of watch_last_write');
    if (!/^last write at /.test(w.answer)) continue; // "unchanged within the retained window"
    const [epoch, offset] = [field(w.answer, 'epoch'), field(w.answer, 'offset')];
    if (epoch === null || offset === null) throw bad('an answer of watch_last_write names epoch and offset');
    found.push({ addr: BigInt(w.addr), len: w.len ?? 4, epoch, offset, insn: field(w.answer, 'insn') ?? 0n, rip: field(w.answer, 'rip'), pid: field(w.answer, 'pid') });
  }
  found.sort((a, b) => order(a.epoch, b.epoch) || order(a.offset, b.offset) || order(a.insn, b.insn) || order(a.addr, b.addr));
  if (!found.length) throw bad('none of the answers names a write');
  const place = (w) => `epoch ${w.epoch}, offset ${w.offset}${w.insn ? `, instruction ${w.insn}` : ''}`;
  return timeline('laplace', found.length, {
    events: found.map((w, at) => ({ at, lane: `0x${w.addr.toString(16)}`, label: `${w.len} bytes written${w.rip === null ? '' : ` by 0x${w.rip.toString(16)}`}`, detail: place(w), bad: false })),
    where: (i) => place(found[i]),
  });
}

const FAILED = /failed|refused|timed_out|cancel|blocked|exhausted|unavailable/;

/** What a Praxis host sent on /v1/events or /v1/processes/<id>/events: entries {cursor, event}. */
export function fromPraxis(entries) {
  const list = [...entries].sort((a, b) => a.cursor - b.cursor);
  if (!list.length) throw bad('there is no event');
  if (list.some(({ cursor, event }) => !Number.isSafeInteger(cursor) || typeof event?.process_id !== 'string' || typeof event.type !== 'string')) throw bad('an entry has a cursor and a Praxis event');
  return timeline('praxis', list.length, {
    events: list.map(({ event }, at) => {
      const state = [event.payload?.state, event.payload?.status, event.payload?.outcome].filter((s) => typeof s === 'string').join(' ');
      return { at, lane: event.process_id, label: `${event.type}${state ? `: ${state}` : ''}`, detail: event.timestamp ?? '', bad: FAILED.test(`${event.type} ${state}`) };
    }),
    where: (i) => [`event ${list[i].cursor}`, list[i].event.timestamp].filter(Boolean).join(', '),
  });
}

/** Events at a position, and the values there: for the text beside the picture. */
export function describe(line, position) {
  const values = line.series.map((s) => ({ name: s.name, unit: s.unit, value: s.values[Math.min(position, s.values.length - 1)] }));
  let [low, high] = [0, line.events.length];
  while (low < high) {
    const middle = (low + high) >> 1;
    if (line.events[middle].at < position) low = middle + 1;
    else high = middle;
  }
  const events = [];
  for (let i = low; i < line.events.length && line.events[i].at === position; i += 1) events.push(line.events[i]);
  return { where: line.where(position), values, events };
}
