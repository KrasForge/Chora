import { Painter, Stage, THEMES, rgb } from './gl.js';

const LEFT = 8;
const short = (v) => String(+v.toPrecision(4));

/** Lowest and highest value of each pair, then of each four, and so on; so no peak is lost when many ticks share a pixel. */
export function pyramid(values) {
  let level = new Float32Array(2 * values.length);
  let last = 0;
  for (let i = 0; i < values.length; i += 1) {
    if (Number.isFinite(values[i])) last = values[i];
    level[2 * i] = last;
    level[2 * i + 1] = last;
  }
  const out = [level];
  while (level.length > 2 * 1024) {
    const n = Math.ceil(level.length / 4);
    const next = new Float32Array(2 * n);
    for (let i = 0; i < n; i += 1) {
      const b = Math.min(2 * i + 1, level.length / 2 - 1);
      next[2 * i] = Math.min(level[4 * i], level[2 * b]);
      next[2 * i + 1] = Math.max(level[4 * i + 1], level[2 * b + 1]);
    }
    out.push(next);
    level = next;
  }
  return out;
}

/** Values and events over ticks, one lane for each. The cursor is where the reader stands. */
export class TimelineView {
  constructor(canvas, shaders, { theme = 'light' } = {}) {
    this.canvas = canvas;
    this.shaders = shaders;
    this.stage = new Stage(canvas, shaders);
    this.theme = THEMES[theme];
    this.tick = 0;
    this.painter = new Painter(() => this.paint());
    this.lost = (event) => event.preventDefault();
    this.restored = () => {
      this.stage = new Stage(canvas, shaders);
      if (this.timeline) this.setTimeline(this.timeline);
    };
    canvas.addEventListener('webglcontextlost', this.lost);
    canvas.addEventListener('webglcontextrestored', this.restored);
  }
  setTheme(theme) {
    this.theme = THEMES[theme];
    this.painter.request();
  }
  /** A `Timeline` as the functions in sources.js make it. */
  setTimeline(timeline) {
    const same = this.timeline === timeline;
    this.timeline = timeline;
    this.series?.forEach((s) => s.tables.forEach((t) => this.stage.gl.deleteTexture(t.id)));
    this.series = timeline.series.map((s) => {
      const levels = pyramid(s.values);
      const top = levels[levels.length - 1];
      let [low, high] = [Infinity, -Infinity];
      for (let i = 0; i < top.length; i += 2) {
        low = Math.min(low, top[i]);
        high = Math.max(high, top[i + 1]);
      }
      if (!(high > low)) [low, high] = [low - 0.5, high + 0.5];
      return { name: s.name, unit: s.unit, low, high, tables: levels.map((l) => this.stage.table(undefined, l, 2, l.length / 2)) };
    });
    const lane = new Map(timeline.lanes.map((name, i) => [name, i]));
    const n = timeline.events.length;
    const places = new Float32Array(2 * n);
    const styles = new Float32Array(4 * n);
    timeline.events.forEach((e, i) => {
      places.set([e.at, -(lane.get(e.lane) + 0.5)], 2 * i);
      styles.set([1, e.bad ? 1 : 0, 1, 0], 4 * i);
    });
    this.events = n ? { count: n, places: this.stage.table(this.events?.places, places, 2, n), styles: this.stage.table(this.events?.styles, styles, 4, n) } : undefined;
    if (!same) this.show(0, timeline.length - 1);
    this.painter.request();
  }
  show(from, to) {
    const last = Math.max(1, this.timeline.length - 1);
    const span = Math.min(last, Math.max(Math.min(10, last), to - from));
    const start = Math.min(last - span, Math.max(0, from));
    this.window = [start, start + span];
    this.painter.request();
  }
  zoom(factor, x = this.canvas.clientWidth / 2) {
    const [a, b] = this.window;
    const at = this.toTick(x, false);
    this.show(at - (at - a) / factor, at + (b - at) / factor);
  }
  pan(dx) {
    const [a, b] = this.window;
    const by = (-dx * (b - a)) / Math.max(1, this.canvas.clientWidth - 2 * LEFT);
    this.show(a + by, b + by);
  }
  setTick(tick, follow = true) {
    this.tick = Math.min(this.timeline.length - 1, Math.max(0, Math.round(tick)));
    const [a, b] = this.window;
    if (follow && (this.tick < a || this.tick > b)) this.show(this.tick - (b - a) / 2, this.tick + (b - a) / 2);
    this.painter.request();
    return this.tick;
  }
  toTick(x, whole = true) {
    const [a, b] = this.window;
    const t = a + ((x - LEFT) / Math.max(1, this.canvas.clientWidth - 2 * LEFT)) * (b - a);
    return whole ? Math.min(this.timeline.length - 1, Math.max(0, Math.round(t))) : t;
  }

  paint() {
    const { stage, theme, timeline } = this;
    const { gl } = stage;
    if (gl.isContextLost() || !stage.resize()) return;
    stage.clear(theme.paper);
    if (!timeline) return;
    const r = stage.ratio;
    const { width, height } = stage.canvas;
    const [a, b] = this.window;
    const lanes = this.series.length + (this.events ? 1 : 0);
    const each = height / lanes;
    const inner = width - 2 * LEFT * r;
    const x = (tick) => LEFT * r + ((tick - a) / (b - a)) * inner;
    const texts = [];
    const name = (text, top) => texts.push({ text, x: 0, y: 0, dx: -width / 2 + LEFT * r, dy: height / 2 - top - 1 * r });
    stage.rectangles(Array.from({ length: lanes }, (_, i) => [0, (i + 1) * each - r, width, (i + 1) * each, theme.grid]));

    const at = stage.use('series');
    gl.bindVertexArray(stage.empty);
    gl.uniform2f(at('half_size'), width / 2, height / 2);
    gl.uniform1i(at('points'), 0);
    gl.uniform1f(at('width'), 1.5 * r);
    gl.uniform4f(at('colour'), ...rgb(theme.palette[0]), 1);
    this.series.forEach((s, i) => {
      let level = 0;
      while (level + 1 < s.tables.length && (b - a) / 2 ** level > inner) level += 1;
      const every = 2 ** level;
      const table = s.tables[level];
      const first = Math.max(0, Math.floor(a / every) - 1);
      const last = Math.min(table.count - 1, Math.ceil(b / every) + 1);
      gl.uniform1i(at('first'), first);
      gl.uniform1f(at('every'), every);
      gl.uniform4f(at('window'), a, 1 / (b - a), s.low, 1 / (s.high - s.low));
      gl.uniform4f(at('box'), LEFT * r, height - (i + 1) * each + 6 * r, inner, each - 28 * r);
      stage.bind(0, table);
      if (last > first) gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, last - first);
      name(`${s.name}: ${short(s.low)} to ${short(s.high)}${s.unit ? ` ${s.unit}` : ''}`, i * each);
    });
    if (this.events) {
      const top = this.series.length * each + 18 * r;
      const row = (height - top) / timeline.lanes.length;
      const node = stage.use('node');
      gl.bindVertexArray(stage.empty);
      stage.bind(0, this.events.places);
      stage.bind(1, this.events.styles);
      gl.uniform1i(node('positions'), 0);
      gl.uniform1i(node('styles'), 1);
      const k = inner / (b - a);
      gl.uniform4f(node('view'), a + (width / 2 - LEFT * r) / k, -(height / 2 - top) / row, k, row);
      gl.uniform2f(node('half_size'), width / 2, height / 2);
      gl.uniform1f(node('scale'), Math.min(4 * r, Math.max(1.5, row / 3)));
      gl.uniform3fv(node('palette'), Float32Array.from([rgb(theme.palette[0]), theme.alarm, ...Array(6).fill(theme.soft)].flat()));
      gl.uniform3f(node('paper'), ...theme.paper);
      gl.uniform3f(node('ink'), ...theme.ink);
      gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, this.events.count);
      if (row > 13 * r) timeline.lanes.forEach((lane, i) => name(lane.length > 40 ? `${lane.slice(0, 38)}…` : lane, top + (i + 0.5) * row - 9.6 * r));
      else name(`${timeline.lanes.length} lanes`, top - 18 * r);
    }
    const marks = timeline.marks.filter((t) => t >= a && t <= b).map((t) => [x(t) - r, 0, x(t) + r, height, theme.alarm]);
    if (this.tick >= a && this.tick <= b) marks.push([x(this.tick) - r, 0, x(this.tick) + r, height, theme.ink], [x(this.tick) - 5 * r, 0, x(this.tick) + 5 * r, 6 * r, theme.ink]);
    stage.rectangles(marks);
    stage.texts(texts, [0, 0, 1, 1], theme);
  }
  dispose() {
    this.painter.stop();
    this.canvas.removeEventListener('webglcontextlost', this.lost);
    this.canvas.removeEventListener('webglcontextrestored', this.restored);
    this.stage.dispose();
  }
}
