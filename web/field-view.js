import { Painter, Stage, THEMES } from './gl.js';

/** A layer of a field: `size` cells across and up, `values` row by row from the bottom. */
export class FieldView {
  constructor(canvas, shaders, { theme = 'light' } = {}) {
    this.stage = new Stage(canvas, shaders);
    this.theme = THEMES[theme];
    this.painter = new Painter(() => this.paint());
  }
  setTheme(theme) {
    this.theme = THEMES[theme];
    this.painter.request();
  }
  setField(size, values) {
    const { gl } = this.stage;
    const [width, height] = size;
    if (width * height !== values.length || !values.length) throw new Error('size does not fit the values');
    Object.assign(this, { width, height, values });
    let [low, high] = [Infinity, -Infinity];
    for (const v of values) {
      if (v < low) low = v;
      if (v > high) high = v;
    }
    this.centred = low < 0 && high > 0;
    if (this.centred) [low, high] = [-Math.max(-low, high), Math.max(-low, high)];
    Object.assign(this, { low, high: high > low ? high : low + 1 });
    if (this.texture) gl.deleteTexture(this.texture);
    this.texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, this.texture);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.R32F, width, height, 0, gl.RED, gl.FLOAT, values);
    for (const p of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.texParameteri(gl.TEXTURE_2D, p, gl.NEAREST);
    this.fit();
  }
  fit() {
    if (!this.texture || !this.stage.resize()) return;
    const { canvas } = this.stage;
    this.view = { x: this.width / 2, y: this.height / 2, k: 0.95 * Math.min(canvas.width / this.width, canvas.height / this.height) };
    this.home = this.view.k;
    this.painter.request();
  }
  pan(dx, dy) {
    this.view.x -= (dx * this.stage.ratio) / this.view.k;
    this.view.y += (dy * this.stage.ratio) / this.view.k;
    this.painter.request();
  }
  zoom(factor, x = this.stage.canvas.clientWidth / 2, y = this.stage.canvas.clientHeight / 2) {
    const { canvas, ratio } = this.stage;
    const [px, py] = [x * ratio - canvas.width / 2, canvas.height / 2 - y * ratio];
    const k = Math.min(this.home * 200, Math.max(this.home / 4, this.view.k * factor));
    this.view = { x: this.view.x + px / this.view.k - px / k, y: this.view.y + py / this.view.k - py / k, k };
    this.painter.request();
  }
  /** The cell under a place and its value, or null. */
  pick(x, y) {
    const { canvas, ratio } = this.stage;
    const cx = Math.floor(this.view.x + (x * ratio - canvas.width / 2) / this.view.k);
    const cy = Math.floor(this.view.y - (y * ratio - canvas.height / 2) / this.view.k);
    return cx >= 0 && cy >= 0 && cx < this.width && cy < this.height ? { x: cx, y: cy, value: this.values[cy * this.width + cx] } : null;
  }
  paint() {
    const { stage } = this;
    const { gl } = stage;
    if (gl.isContextLost() || !stage.resize()) return;
    stage.clear(this.theme.paper);
    if (!this.texture) return;
    const at = stage.use('heat');
    gl.bindVertexArray(stage.empty);
    stage.bind(0, this.texture);
    gl.uniform1i(at('cells'), 0);
    gl.uniform4f(at('view'), this.view.x, this.view.y, this.view.k, this.view.k);
    gl.uniform2f(at('half_size'), stage.canvas.width / 2, stage.canvas.height / 2);
    gl.uniform2f(at('extent'), this.width, this.height);
    gl.uniform2f(at('range'), this.low, 1 / (this.high - this.low));
    gl.uniform1i(at('centred'), this.centred ? 1 : 0);
    gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
  }
  dispose() {
    this.painter.stop();
    this.stage.dispose();
  }
}
