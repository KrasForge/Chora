// Small helpers around WebGL2, shared by the views.

export const COLUMNS = 2048;
export const THEMES = {
  light: { paper: [1, 1, 1], ink: [0.098, 0.098, 0.098], soft: [0.4, 0.4, 0.4], grid: [0.9, 0.9, 0.9], edge: [0.45, 0.49, 0.54], alarm: [0.863, 0.235, 0.239], palette: ['257de0', 'f47230', '00b894', 'a3a8ae'] },
  dark: { paper: [0.098, 0.098, 0.098], ink: [0.937, 0.937, 0.937], soft: [0.612, 0.612, 0.612], grid: [0.2, 0.2, 0.2], edge: [0.55, 0.58, 0.62], alarm: [0.92, 0.39, 0.39], palette: ['338ced', 'e76624', '00a888', '6d7278'] },
};
export const rgb = (hex) => [0, 2, 4].map((i) => parseInt(hex.slice(i, i + 2), 16) / 255);

export class Stage {
  constructor(canvas, shaders) {
    const gl = canvas.getContext('webgl2', { antialias: false, alpha: false, premultipliedAlpha: true, powerPreference: 'high-performance' });
    if (!gl) throw new Error('This browser gives no WebGL2.');
    this.canvas = canvas;
    this.gl = gl;
    this.shaders = shaders;
    this.programs = {};
    this.empty = gl.createVertexArray();
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
  }
  /** Fits the drawing buffer to the element; returns false while the element has no size. */
  resize() {
    const ratio = Math.min(globalThis.devicePixelRatio || 1, 2);
    const width = Math.round(this.canvas.clientWidth * ratio);
    const height = Math.round(this.canvas.clientHeight * ratio);
    if (!width || !height) return false;
    if (this.canvas.width !== width || this.canvas.height !== height) {
      this.canvas.width = width;
      this.canvas.height = height;
    }
    this.ratio = ratio;
    this.gl.viewport(0, 0, width, height);
    return true;
  }
  clear([r, g, b]) {
    this.gl.clearColor(r, g, b, 1);
    this.gl.clear(this.gl.COLOR_BUFFER_BIT);
  }
  use(name) {
    const { gl } = this;
    let entry = this.programs[name];
    if (!entry) {
      const program = gl.createProgram();
      this.shaders[name].forEach((source, i) => {
        const shader = gl.createShader(i ? gl.FRAGMENT_SHADER : gl.VERTEX_SHADER);
        gl.shaderSource(shader, source);
        gl.compileShader(shader);
        gl.attachShader(program, shader);
      });
      if (name === 'flat') {
        gl.bindAttribLocation(program, 0, 'p');
        gl.bindAttribLocation(program, 1, 'c');
      }
      gl.linkProgram(program);
      if (!gl.getProgramParameter(program, gl.LINK_STATUS) && !gl.isContextLost()) throw new Error(`shader ${name}: ${gl.getProgramInfoLog(program)}`);
      entry = { program, places: {} };
      this.programs[name] = entry;
    }
    gl.useProgram(entry.program);
    return (uniform) => (entry.places[uniform] ??= gl.getUniformLocation(entry.program, uniform));
  }
  /** A texture for one value each of `components` numbers, 2,048 to a row. `data` may be longer than needed. */
  table(old, data, components, count) {
    const { gl } = this;
    const rows = Math.max(1, Math.ceil(count / COLUMNS));
    const [inner, format] = [[gl.R32F, gl.RED], [gl.RG32F, gl.RG], null, [gl.RGBA32F, gl.RGBA]][components - 1];
    const texture = old?.rows === rows ? old : { id: gl.createTexture(), rows, count };
    if (old && old !== texture) gl.deleteTexture(old.id);
    gl.bindTexture(gl.TEXTURE_2D, texture.id);
    if (texture !== old) {
      if (rows > gl.getParameter(gl.MAX_TEXTURE_SIZE)) throw new Error('This is too large for the graphics card.');
      gl.texStorage2D(gl.TEXTURE_2D, 1, inner, COLUMNS, rows);
      for (const p of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.texParameteri(gl.TEXTURE_2D, p, gl.NEAREST);
    }
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
    const full = Math.floor(count / COLUMNS);
    const rest = count - full * COLUMNS;
    if (full) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, COLUMNS, full, format, gl.FLOAT, data, 0);
    if (rest) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, full, rest, 1, format, gl.FLOAT, data, full * COLUMNS * components);
    texture.count = count;
    return texture;
  }
  bind(slot, texture) {
    this.gl.activeTexture(this.gl.TEXTURE0 + slot);
    this.gl.bindTexture(this.gl.TEXTURE_2D, texture.id ?? texture);
    this.gl.activeTexture(this.gl.TEXTURE0);
  }
  /** Rectangles [x0, y0, x1, y1, [r, g, b]] in pixels from the upper left. */
  rectangles(list) {
    if (!list.length) return;
    const { gl } = this;
    const data = new ArrayBuffer(list.length * 6 * 16);
    const place = new Float32Array(data);
    const colour = new Uint8Array(data);
    list.forEach(([x0, y0, x1, y1, c], i) => {
      [x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1].forEach((v, k) => {
        const vertex = i * 6 + (k >> 1);
        place[vertex * 4 + (k & 1)] = v;
        if (k & 1) colour.set([c[0] * 255, c[1] * 255, c[2] * 255, 255], vertex * 16 + 12);
      });
    });
    const at = this.use('flat');
    if (!this.flat) {
      this.flat = { array: gl.createVertexArray(), buffer: gl.createBuffer() };
      gl.bindVertexArray(this.flat.array);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.flat.buffer);
      gl.enableVertexAttribArray(0);
      gl.enableVertexAttribArray(1);
      gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 16, 0);
      gl.vertexAttribPointer(1, 4, gl.UNSIGNED_BYTE, true, 16, 12);
    }
    gl.bindVertexArray(this.flat.array);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.flat.buffer);
    gl.bufferData(gl.ARRAY_BUFFER, data, gl.STREAM_DRAW);
    gl.uniform2f(at('s'), 2 / this.canvas.width, 2 / this.canvas.height);
    gl.drawArrays(gl.TRIANGLES, 0, list.length * 6);
  }
  /**
   * Texts {text, x, y, dx, dy}: x and y in the world of `view`, dx and dy in pixels from there, y up.
   * Letters are drawn once into a texture, with a halo so that they stay readable on top of a graph.
   */
  texts(list, view, theme) {
    if (!list.length) return;
    const { gl } = this;
    const size = Math.round(12 * this.ratio);
    if (this.letters?.size !== size) this.#alphabet(size);
    const { cell, slots } = this.letters;
    const data = [];
    for (const { text, x, y, dx, dy } of list) {
      let pen = Math.round(dx);
      for (const letter of text.slice(0, 80)) {
        const slot = this.#letter(letter);
        data.push(x, y, pen, Math.round(dy), slot);
        pen += slots.widths[slot];
      }
    }
    const at = this.use('glyph');
    if (!this.glyphs) {
      this.glyphs = { array: gl.createVertexArray(), buffer: gl.createBuffer() };
      gl.bindVertexArray(this.glyphs.array);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.glyphs.buffer);
      for (const [i, n, offset] of [[0, 4, 0], [1, 1, 16]]) {
        gl.enableVertexAttribArray(i);
        gl.vertexAttribPointer(i, n, gl.FLOAT, false, 20, offset);
        gl.vertexAttribDivisor(i, 1);
      }
    }
    gl.bindVertexArray(this.glyphs.array);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.glyphs.buffer);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(data), gl.STREAM_DRAW);
    this.bind(0, this.letters.texture);
    if (this.letters.stale) {
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, this.letters.canvas);
      this.letters.stale = false;
    }
    gl.uniform1i(at('letters'), 0);
    gl.uniform4f(at('view'), ...view);
    gl.uniform2f(at('half_size'), this.canvas.width / 2, this.canvas.height / 2);
    gl.uniform2f(at('cell'), cell, cell);
    gl.uniform3f(at('ink'), ...theme.ink);
    gl.uniform3f(at('paper'), ...theme.paper);
    for (const halo of [1, 0]) {
      gl.uniform1f(at('halo'), halo);
      gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, data.length / 5);
    }
  }
  width(text) {
    if (!this.letters) this.#alphabet(Math.round(12 * (this.ratio || 1)));
    let sum = 0;
    for (const letter of text.slice(0, 80)) sum += this.letters.slots.widths[this.#letter(letter)];
    return sum;
  }
  #alphabet(size) {
    const { gl } = this;
    if (this.letters) gl.deleteTexture(this.letters.texture);
    const cell = Math.ceil(size * 1.6);
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = cell * 16;
    const pen = canvas.getContext('2d');
    pen.font = `500 ${size}px system-ui, sans-serif`;
    pen.textBaseline = 'middle';
    pen.lineJoin = 'round';
    pen.lineWidth = Math.max(2, size / 4);
    pen.globalCompositeOperation = 'lighter';
    const texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, texture);
    for (const p of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.texParameteri(gl.TEXTURE_2D, p, gl.NEAREST);
    for (const p of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T]) gl.texParameteri(gl.TEXTURE_2D, p, gl.CLAMP_TO_EDGE);
    this.letters = { size, cell, canvas, pen, texture, stale: true, slots: { at: new Map(), widths: [] } };
  }
  #letter(letter) {
    const { slots, cell, pen, size } = this.letters;
    let slot = slots.at.get(letter);
    if (slot !== undefined) return slot;
    if (slots.at.size >= 256) return this.#letter('?'); // more letters than a view of a few names needs
    slot = slots.at.size;
    slots.at.set(letter, slot);
    slots.widths.push(Math.round(pen.measureText(letter).width));
    const x = (slot % 16) * cell + Math.round(size * 0.2);
    const y = Math.floor(slot / 16) * cell + cell / 2;
    pen.strokeStyle = '#0f0';
    pen.strokeText(letter, x, y);
    pen.fillStyle = '#f00';
    pen.fillText(letter, x, y);
    this.letters.stale = true;
    return slot;
  }
  dispose() {
    this.gl.getExtension('WEBGL_lose_context')?.loseContext();
  }
}

/** Draws at most once a frame, and only after something changed. */
export class Painter {
  constructor(paint) {
    this.paint = paint;
  }
  request() {
    this.frame ??= requestAnimationFrame(() => {
      this.frame = undefined;
      this.paint();
    });
  }
  stop() {
    if (this.frame !== undefined) cancelAnimationFrame(this.frame);
    this.frame = undefined;
  }
}
