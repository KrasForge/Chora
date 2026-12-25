// Chora's simulator in WebAssembly. Every array that a method returns is a copy, so it stays valid.

const encoder = new TextEncoder();
const decoder = new TextDecoder();
const VIEWS = { f32: Float32Array, u32: Uint32Array, u8: Uint8Array };

export class ChoraError extends Error {
  /** @param {string} code @param {string} detail */
  constructor(code, detail) {
    super(`${code}: ${detail}`);
    this.name = 'ChoraError';
    this.code = code;
    this.detail = detail;
  }
}

export class Kernel {
  /** @param {BufferSource | WebAssembly.Module | Response | Promise<Response>} source */
  static async load(source) {
    let kernel;
    const imports = { env: { emscripten_notify_memory_growth() {} } };
    let instance;
    if (source instanceof WebAssembly.Module) instance = await WebAssembly.instantiate(source, imports);
    else if (source instanceof ArrayBuffer || ArrayBuffer.isView(source)) instance = (await WebAssembly.instantiate(source, imports)).instance;
    else {
      const response = await source;
      if (!response.ok) throw new ChoraError('wasm.missing', `the module answered with status ${response.status}`);
      instance = (await WebAssembly.instantiate(await response.arrayBuffer(), imports)).instance;
    }
    instance.exports._initialize?.();
    kernel = new Kernel(instance.exports);
    return kernel;
  }

  constructor(exports) {
    this.x = exports;
  }

  #string(at) {
    const bytes = new Uint8Array(this.x.memory.buffer);
    return decoder.decode(bytes.subarray(at, bytes.indexOf(0, at)));
  }
  #check(result) {
    if (result >= 0) return result;
    const { code, detail } = JSON.parse(this.#string(this.x.chora_error()));
    throw new ChoraError(code, detail);
  }
  // Copies the arguments into the module, calls `use` with their places and frees them.
  #with(buffers, use) {
    const places = [];
    try {
      for (const b of buffers) {
        const bytes = typeof b === 'string' ? encoder.encode(`${b}\0`) : new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
        const at = this.x.chora_alloc(bytes.length);
        if (!at) throw new ChoraError('limit.memory', 'the browser gives no more memory');
        places.push(at);
        new Uint8Array(this.x.memory.buffer).set(bytes, at);
      }
      return use(...places);
    } finally {
      places.forEach((at) => this.x.chora_free(at));
    }
  }
  #text() {
    return this.#string(this.x.chora_text());
  }

  version() {
    this.x.chora_version();
    return this.#text();
  }
  /** GLSL sources, the same that the renderer without a display uses. */
  shaders() {
    const out = {};
    for (const name of ['flat', 'node', 'edge', 'glyph', 'heat', 'series'])
      out[name] = [0, 1].map((fragment) => this.#with([name], (n) => (this.#check(this.x.chora_shader(n, fragment)), this.#text())));
    return out;
  }

  /** Checks a chora.viewport-v1 buffer. The sections are views on the buffer that was given, not copies. */
  viewport(buffer) {
    const bytes = new Uint8Array(buffer);
    const about = this.#with([bytes], (at) => (this.#check(this.x.chora_viewport(at, bytes.length)), JSON.parse(this.#text())));
    const sections = {};
    for (const s of about.sections) sections[s.name] = new VIEWS[s.type](buffer, s.at, s.count * s.components);
    return { kind: about.kind, tick: about.tick, digest: about.digest, sections };
  }

  openGraph(pairs, nodes) {
    return this.#with([pairs], (at) => this.#check(this.x.chora_graph(at, pairs.length >> 1, nodes)));
  }
  layout(graph, nodes, iterations = 300, seed = 0) {
    const converged = this.#check(this.x.chora_graph_layout(graph, iterations, seed)) === 1;
    return { converged, positions: new Float32Array(this.x.memory.buffer, this.x.chora_floats(), 2 * nodes).slice() };
  }
  clusters(graph, nodes) {
    const count = this.#check(this.x.chora_graph_clusters(graph));
    return { count, of: new Uint32Array(this.x.memory.buffer, this.x.chora_numbers(), nodes).slice() };
  }
  /** The node and all within `hops` edges of it, nearest first. */
  near(graph, node, hops = 1, limit = 2000) {
    const n = this.#check(this.x.chora_graph_near(graph, node, hops, limit));
    return new Uint32Array(this.x.memory.buffer, this.x.chora_numbers(), n).slice();
  }
  /** Deterministic Personalized PageRank over the graph. */
  personalizedPageRank(graph, seedWeights, alpha = 0.85, tol = 1e-7, maxIter = 200) {
    const seeds = seedWeights instanceof Float64Array ? seedWeights : Float64Array.from(seedWeights);
    const n = this.#with([seeds], (at) => this.#check(this.x.chora_graph_ppr(graph, at, seeds.length, alpha, tol, maxIter)));
    return new Float64Array(this.x.memory.buffer, this.x.chora_doubles(), n).slice();
  }
  /** Induced subgraph on `nodes`; returns the new graph handle, counts, and original node indices. */
  extractSubgraph(graph, nodes) {
    const keep = nodes instanceof Uint32Array ? nodes : Uint32Array.from(nodes);
    const handle = this.#with([keep], (at) => this.#check(this.x.chora_graph_subgraph(graph, at, keep.length)));
    const { nodes: nodeCount, edges: edgeCount } = JSON.parse(this.#text());
    return {
      graph: handle,
      nodes: nodeCount,
      edges: edgeCount,
      originalNodes: new Uint32Array(this.x.memory.buffer, this.x.chora_numbers(), nodeCount).slice(),
    };
  }
  closeGraph(graph) {
    this.x.chora_graph_close(graph);
  }

  openRun(model, { seed = 1, parameters = {}, history = 1 << 26 } = {}) {
    const text = typeof model === 'string' ? model : JSON.stringify(model);
    return this.#with([text, JSON.stringify(parameters)], (m, p) => this.#check(this.x.chora_run(m, seed, p, history)));
  }
  about(run) {
    this.#check(this.x.chora_run_about(run));
    return JSON.parse(this.#text());
  }
  /** Goes to a tick, forward or back, and says how the run stands there. */
  go(run, tick) {
    this.#check(this.x.chora_run_go(run, tick));
    return JSON.parse(this.#text());
  }
  oldest(run) {
    return this.x.chora_run_oldest(run);
  }
  digest(run) {
    this.#check(this.x.chora_run_digest(run));
    return this.#text();
  }
  value(run, name, entity = 0) {
    return this.#with([name], (n) => (this.#check(this.x.chora_run_value(run, n, entity)), new Float64Array(this.x.memory.buffer, this.x.chora_doubles(), 1)[0]));
  }
  past(run, name, entity = 0, from = 0, to = 2 ** 52) {
    return this.#with([name], (n) => {
      const count = this.#check(this.x.chora_run_past(run, n, entity, from, to));
      return new Float64Array(this.x.memory.buffer, this.x.chora_doubles(), count).slice();
    });
  }
  closeRun(run) {
    this.x.chora_run_close(run);
  }

  /** A chora.sketch-v1 to a model or field, with what had to be guessed. */
  readSketch(sketch) {
    return this.#with([JSON.stringify(sketch)], (s) => (this.#check(this.x.chora_sketch(s)), JSON.parse(this.#text())));
  }
}
