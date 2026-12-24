import { Painter, Stage, THEMES, rgb } from './gl.js';

const CELLS = 128; // the index for finding a node under the pointer has 128 x 128 fields

/** A graph of up to a million nodes. Positions are in any unit; y points up. */
export class GraphView {
  constructor(canvas, shaders, { theme = 'light', label = (node) => String(node) } = {}) {
    this.stage = new Stage(canvas, shaders);
    this.theme = THEMES[theme];
    this.label = label;
    this.view = { x: 0, y: 0, k: 1 };
    this.nodes = 0;
    this.selected = -1;
    this.pointed = -1;
    this.painter = new Painter(() => this.paint());
    this.lost = (event) => event.preventDefault();
    this.restored = () => {
      this.stage = new Stage(canvas, shaders);
      Object.assign(this, { positionTable: undefined, styleTable: undefined, edgeArray: undefined });
      if (this.nodes) this.#upload();
    };
    canvas.addEventListener('webglcontextlost', this.lost);
    canvas.addEventListener('webglcontextrestored', this.restored);
  }

  /** `positions` has two numbers for each node, `edges` two node numbers for each edge. */
  setGraph({ positions, edges = new Uint32Array(0), sizes, clusters }) {
    this.nodes = positions.length >> 1;
    if ((sizes && sizes.length !== this.nodes) || (clusters && clusters.length !== this.nodes)) throw new Error('sizes and clusters have one value for each node');
    Object.assign(this, { positions, edges, sizes, clusters, visible: undefined, selected: -1, pointed: -1, values: undefined, order: undefined });
    // The three largest clusters get a colour. More could not be told apart by everybody.
    const count = new Map();
    clusters?.forEach((c) => count.set(c, (count.get(c) ?? 0) + 1));
    this.clusterSizes = [...count].sort((a, b) => b[1] - a[1] || a[0] - b[0]);
    const slot = new Map(this.clusterSizes.slice(0, 3).map(([c], i) => [c, i]));
    this.styles = new Float32Array(4 * this.nodes);
    for (let i = 0; i < this.nodes; i += 1) {
      this.styles[4 * i] = Math.min(3, Math.max(0.6, Math.sqrt(sizes ? sizes[i] : 1)));
      this.styles[4 * i + 1] = clusters ? (slot.get(clusters[i]) ?? 3) : 0;
      this.styles[4 * i + 2] = 1;
    }
    this.#index();
    this.#upload();
    this.fit();
  }
  /** A number from 0 to 1 for each node: how strongly it is drawn. For values that change with the tick. */
  setValues(values) {
    this.values = values;
    this.#style();
  }
  /** Shows only these nodes, or all again. */
  setVisible(nodes) {
    this.visible = nodes ? new Uint8Array(this.nodes) : undefined;
    nodes?.forEach((n) => (this.visible[n] = 1));
    this.#style();
    this.fit(nodes);
  }
  select(node) {
    this.selected = node ?? -1;
    this.painter.request();
  }
  setTheme(theme) {
    this.theme = THEMES[theme];
    this.painter.request();
  }

  #style() {
    const { styles, values, visible, sizes } = this;
    for (let i = 0; i < this.nodes; i += 1) {
      styles[4 * i] = visible && !visible[i] ? 0 : Math.min(3, Math.max(0.6, Math.sqrt(sizes ? sizes[i] : 1)));
      styles[4 * i + 2] = values ? 0.12 + 0.88 * Math.min(1, Math.max(0, values[i])) : 1;
    }
    this.styleTable = this.stage.table(this.styleTable, styles, 4, this.nodes);
    this.painter.request();
  }
  #upload() {
    const { gl } = this.stage;
    this.positionTable = this.stage.table(this.positionTable, this.positions, 2, this.nodes);
    this.styleTable = this.stage.table(this.styleTable, this.styles, 4, this.nodes);
    this.edgeArray ??= { array: gl.createVertexArray(), buffer: gl.createBuffer() };
    gl.bindVertexArray(this.edgeArray.array);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.edgeArray.buffer);
    gl.bufferData(gl.ARRAY_BUFFER, this.edges, gl.STATIC_DRAW);
    gl.enableVertexAttribArray(0);
    gl.vertexAttribIPointer(0, 2, gl.UNSIGNED_INT, 8, 0);
    gl.vertexAttribDivisor(0, 1);
    gl.bindVertexArray(null);
    this.painter.request();
  }
  #index() {
    const p = this.positions;
    let [x0, y0, x1, y1] = [Infinity, Infinity, -Infinity, -Infinity];
    for (let i = 0; i < p.length; i += 2) {
      if (p[i] < x0) x0 = p[i];
      if (p[i] > x1) x1 = p[i];
      if (p[i + 1] < y0) y0 = p[i + 1];
      if (p[i + 1] > y1) y1 = p[i + 1];
    }
    const size = Math.max(x1 - x0, y1 - y0, 1e-9) / CELLS;
    const cell = (i) => Math.min(CELLS - 1, Math.floor((p[2 * i] - x0) / size)) + CELLS * Math.min(CELLS - 1, Math.floor((p[2 * i + 1] - y0) / size));
    const start = new Uint32Array(CELLS * CELLS + 1);
    for (let i = 0; i < this.nodes; i += 1) start[cell(i) + 1] += 1;
    for (let c = 0; c < CELLS * CELLS; c += 1) start[c + 1] += start[c];
    const next = start.slice();
    const list = new Uint32Array(this.nodes);
    for (let i = 0; i < this.nodes; i += 1) list[next[cell(i)]++] = i;
    this.index = { x0, y0, size, start, list };
    let radius = 0;
    for (let i = 0; i < this.nodes; i += 1) radius += this.styles[4 * i];
    // Half the usual distance between nodes, for a node of usual size, in the unit of the positions.
    this.room = (0.5 * Math.sqrt((Math.max(x1 - x0, 1e-9) * Math.max(y1 - y0, 1e-9)) / this.nodes)) / (radius / this.nodes);
  }

  /** Moves the view so that these nodes, or all of them, fill the picture. */
  fit(nodes) {
    if (!this.nodes || !this.stage.resize()) return;
    const p = this.positions;
    let [x0, y0, x1, y1] = [Infinity, Infinity, -Infinity, -Infinity];
    const take = (i) => {
      x0 = Math.min(x0, p[2 * i]);
      x1 = Math.max(x1, p[2 * i]);
      y0 = Math.min(y0, p[2 * i + 1]);
      y1 = Math.max(y1, p[2 * i + 1]);
    };
    if (nodes?.length) nodes.forEach(take);
    else for (let i = 0; i < this.nodes; i += 1) take(i);
    const { width, height } = this.stage.canvas;
    const k = 0.9 * Math.min(width / Math.max(x1 - x0, 1e-6), height / Math.max(y1 - y0, 1e-6));
    this.view = { x: (x0 + x1) / 2, y: (y0 + y1) / 2, k: Math.min(k, 60 * this.stage.ratio) };
    this.home = nodes?.length ? (this.home ?? this.view.k) : this.view.k;
    this.painter.request();
  }
  /** By CSS pixels. */
  pan(dx, dy) {
    const r = this.stage.ratio;
    this.view.x -= (dx * r) / this.view.k;
    this.view.y += (dy * r) / this.view.k;
    this.painter.request();
  }
  /** Around a place in CSS pixels from the upper left; the middle when missing. */
  zoom(factor, x = this.stage.canvas.clientWidth / 2, y = this.stage.canvas.clientHeight / 2) {
    const before = this.toWorld(x, y);
    this.view.k = Math.min(1e7, Math.max((this.home ?? 1) / 10, this.view.k * factor));
    const after = this.toWorld(x, y);
    this.view.x += before[0] - after[0];
    this.view.y += before[1] - after[1];
    this.painter.request();
  }
  toWorld(x, y) {
    const { canvas, ratio } = this.stage;
    return [this.view.x + (x * ratio - canvas.width / 2) / this.view.k, this.view.y - (y * ratio - canvas.height / 2) / this.view.k];
  }
  centre(node) {
    this.view.x = this.positions[2 * node];
    this.view.y = this.positions[2 * node + 1];
    this.painter.request();
  }
  /** The node closest to a place, at most `reach` CSS pixels away: more than its picture, so that it is easy to hit. */
  pick(x, y, reach = 22) {
    if (!this.nodes) return -1;
    const [wx, wy] = this.toWorld(x, y);
    const { x0, y0, size, start, list } = this.index;
    const far = (reach * this.stage.ratio) / this.view.k;
    const at = (v, from) => Math.min(CELLS - 1, Math.max(0, Math.floor((v - from) / size)));
    let best = -1;
    let closest = far * far;
    for (let cy = at(wy - far, y0); cy <= at(wy + far, y0); cy += 1)
      for (let k = start[cy * CELLS + at(wx - far, x0)], end = start[cy * CELLS + at(wx + far, x0) + 1]; k < end; k += 1) {
        const i = list[k];
        if (this.visible && !this.visible[i]) continue;
        const d = (this.positions[2 * i] - wx) ** 2 + (this.positions[2 * i + 1] - wy) ** 2;
        if (d < closest || (d === closest && i < best)) [closest, best] = [d, i];
      }
    return best;
  }
  /** The closest visible node in a direction, for the arrow keys. */
  next(node, dx, dy) {
    let best = -1;
    let least = Infinity;
    const [x, y] = [this.positions[2 * node], this.positions[2 * node + 1]];
    for (let i = 0; i < this.nodes; i += 1) {
      if (i === node || (this.visible && !this.visible[i])) continue;
      const along = (this.positions[2 * i] - x) * dx + (this.positions[2 * i + 1] - y) * dy;
      const across = Math.abs((this.positions[2 * i] - x) * dy) + Math.abs((this.positions[2 * i + 1] - y) * dx);
      if (along <= 0 || across > 2 * along) continue;
      const cost = along + 2 * across;
      if (cost < least) [least, best] = [cost, i];
    }
    return best;
  }
  /** The most important nodes inside the picture, largest first. */
  prominent(count) {
    if (!this.sizes) return [];
    this.order ??= Uint32Array.from(this.sizes.keys()).sort((a, b) => this.sizes[b] - this.sizes[a] || a - b);
    const { canvas } = this.stage;
    const [w, h] = [canvas.width / 2 / this.view.k, canvas.height / 2 / this.view.k];
    const out = [];
    for (let k = 0; k < this.order.length && k < 20000 && out.length < count; k += 1) {
      const i = this.order[k];
      if ((!this.visible || this.visible[i]) && Math.abs(this.positions[2 * i] - this.view.x) < w && Math.abs(this.positions[2 * i + 1] - this.view.y) < h) out.push(i);
    }
    return out;
  }

  paint() {
    const { stage, theme } = this;
    const { gl } = stage;
    if (gl.isContextLost() || !stage.resize()) return;
    stage.clear(theme.paper);
    if (!this.nodes) return;
    const { width, height } = stage.canvas;
    const view = [this.view.x, this.view.y, this.view.k, this.view.k];
    // As large as the room between nodes allows, growing slowly when one comes closer.
const home = this.home ?? this.view.k;
    const room = 0.45 * this.room * home * Math.max(0.6, Math.min(8, Math.sqrt(this.view.k / home)));
    const scale = Math.min(9 * stage.ratio, Math.max(0.75, room));
    stage.bind(0, this.positionTable);
    stage.bind(1, this.styleTable);
    if (this.edges.length) {
      const at = stage.use('edge');
      gl.uniform1i(at('positions'), 0);
      gl.uniform1i(at('styles'), 1);
      gl.uniform4f(at('view'), ...view);
      gl.uniform2f(at('half_size'), width / 2, height / 2);
      gl.uniform1f(at('width'), stage.ratio);
      const crowd = this.edges.length / 2 / (width + height);
      gl.uniform4f(at('colour'), ...theme.edge, Math.min(0.6, Math.max(0.05, (0.6 / Math.max(1, crowd / 4)) * Math.max(1, this.view.k / (this.home ?? this.view.k)))));
      gl.bindVertexArray(this.edgeArray.array);
      gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, this.edges.length / 2);
    }
    gl.bindVertexArray(stage.empty);
    const at = stage.use('node');
    gl.uniform1i(at('positions'), 0);
    gl.uniform1i(at('styles'), 1);
    gl.uniform4f(at('view'), ...view);
    gl.uniform2f(at('half_size'), width / 2, height / 2);
    gl.uniform1f(at('scale'), scale);
    gl.uniform3fv(at('palette'), Float32Array.from([...theme.palette, ...theme.palette].flatMap(rgb)));
    gl.uniform3f(at('paper'), ...theme.paper);
    gl.uniform3f(at('ink'), ...theme.ink);
    gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, this.nodes);

    const marked = [this.pointed, this.selected].filter((n) => n >= 0 && (!this.visible || this.visible[n]));
    const boxes = marked.flatMap((n) => {
      const x = width / 2 + (this.positions[2 * n] - this.view.x) * this.view.k;
      const y = height / 2 - (this.positions[2 * n + 1] - this.view.y) * this.view.k;
      const r = this.styles[4 * n] * scale + 5 * stage.ratio;
      const w = 2 * stage.ratio;
      return [[x - r, y - r, x + r, y - r + w], [x - r, y + r - w, x + r, y + r], [x - r, y - r, x - r + w, y + r], [x + r - w, y - r, x + r, y + r]].map((b) => [...b, theme.ink]);
    });
    stage.rectangles(boxes);
    this.#names([...marked.reverse(), ...this.prominent(24)], view, scale);
  }
  #names(nodes, view, scale) {
    const { stage } = this;
    const taken = [];
    const texts = [];
    for (const n of new Set(nodes)) {
      const text = this.label(n);
      if (!text) continue;
      const [x, y] = [this.positions[2 * n], this.positions[2 * n + 1]];
      const left = (x - view[0]) * view[2] + this.styles[4 * n] * scale + 8 * stage.ratio;
      const middle = (y - view[1]) * view[3];
      const box = [left, middle - 9 * stage.ratio, left + stage.width(text), middle + 9 * stage.ratio];
      if (taken.some((t) => box[0] < t[2] && box[2] > t[0] && box[1] < t[3] && box[3] > t[1])) continue; // names never cover each other
      taken.push(box);
      texts.push({ text, x, y, dx: this.styles[4 * n] * scale + 6 * stage.ratio, dy: 9.6 * stage.ratio });
    }
    stage.texts(texts, view, this.theme);
  }
  dispose() {
    this.painter.stop();
    this.stage.canvas.removeEventListener('webglcontextlost', this.lost);
    this.stage.canvas.removeEventListener('webglcontextrestored', this.restored);
    this.stage.dispose();
  }
}
