// Draws one scene while the view moves in every frame, and measures the time between frames.
import { connect } from '../client.js';
import { GraphView } from '../graph-view.js';
import { TimelineView } from '../timeline-view.js';
import { fromRun } from '../sources.js';

const stage = document.getElementById('stage');
const canvas = () => stage.appendChild(document.createElement('canvas'));

// The same graph for both: each node is tied to an earlier one near it, and to a second one further away.
function graph(nodes) {
  let state = 7;
  const random = () => ((state = (Math.imul(state, 1664525) + 1013904223) >>> 0) / 2 ** 32);
  const pairs = new Uint32Array(4 * (nodes - 1));
  for (let i = 1; i < nodes; i += 1) pairs.set([i, Math.floor(i * random()), i, Math.max(0, i - 1 - Math.floor(50 * random()))], 4 * (i - 1));
  return pairs;
}

async function frames(seconds, move) {
  const times = [];
  const start = performance.now();
  let last = 0;
  await new Promise((done) => {
    const step = (now) => {
      if (last) times.push(now - last);
      last = now;
      move((now - start) / 1000);
      if (now - start < seconds * 1000) requestAnimationFrame(step);
      else done();
    };
    requestAnimationFrame(step);
  });
  times.splice(0, 10);
  const sorted = [...times].sort((a, b) => a - b);
  return {
    fps: +((1000 * times.length) / times.reduce((a, b) => a + b, 0)).toFixed(1),
    median_ms: +sorted[sorted.length >> 1].toFixed(2),
    p99_ms: +sorted[Math.floor(sorted.length * 0.99)].toFixed(2),
    frames: times.length,
  };
}

const kernel = await connect(new Worker(new URL('../worker.js', import.meta.url), { type: 'module' }), new URL('../chora.wasm', import.meta.url));
const shaders = await kernel.shaders();
const cache = {};
async function laidOut(nodes) {
  if (cache.nodes !== nodes) {
    const pairs = graph(nodes);
    const id = await kernel.openGraph(pairs, nodes);
    const start = performance.now();
    const { positions } = await kernel.layout(id, nodes, 300);
    Object.assign(cache, { nodes, pairs, positions, layout_300_iterations_ms: Math.round(performance.now() - start), clusters: (await kernel.clusters(id, nodes)).of });
    cache.sizes = new Float32Array(nodes).fill(0.5);
    pairs.forEach((n) => (cache.sizes[n] += 0.25));
  }
  return cache;
}
const gpu = () => {
  const gl = document.createElement('canvas').getContext('webgl2');
  const info = gl.getExtension('WEBGL_debug_renderer_info');
  return gl.getParameter(info ? info.UNMASKED_RENDERER_WEBGL : gl.RENDERER);
};

window.bench = {
  about: async () => ({ engine: await kernel.version(), browser: navigator.userAgent, gpu: gpu(), pixels: [innerWidth * devicePixelRatio, innerHeight * devicePixelRatio], isolated: crossOriginIsolated }),
  async chora(nodes, seconds) {
    const { pairs, positions, clusters, sizes, layout_300_iterations_ms } = await laidOut(nodes);
    const start = performance.now();
    const view = new GraphView(canvas(), shaders);
    view.setGraph({ positions, edges: pairs, clusters, sizes });
    view.paint();
    const first_ms = Math.round(performance.now() - start);
    const home = view.view.k;
    const result = await frames(seconds, (t) => {
      view.view.k = home * (1 + 2 * (1 - Math.cos(t)));
      view.pan(3 * Math.sin(t), 3 * Math.cos(t));
    });
    const picks = performance.now();
    for (let i = 0; i < 1000; i += 1) view.pick((i * 37) % innerWidth, (i * 91) % innerHeight);
    const pick_ms = +((performance.now() - picks) / 1000).toFixed(4);
    window.view = view;
    return { nodes, edges: pairs.length / 2, layout_300_iterations_ms, first_ms, pick_ms, ...result };
  },
  async sigma(nodes, seconds) {
    const { pairs, positions, clusters, sizes } = await laidOut(nodes);
    const { Sigma, Graph } = await import('./sigma.bundle.js');
    const start = performance.now();
    const g = new Graph({ multi: true });
    const palette = ['#257de0', '#f47230', '#00b894'];
    for (let i = 0; i < nodes; i += 1) g.addNode(i, { x: positions[2 * i], y: positions[2 * i + 1], size: Math.sqrt(sizes[i]), color: palette[clusters[i]] ?? '#a3a8ae', label: String(i) });
    for (let i = 0; i < pairs.length; i += 2) g.addEdge(pairs[i], pairs[i + 1], { size: 0.5, color: '#d5d8db' });
    const sigma = new Sigma(g, stage);
    const first_ms = Math.round(performance.now() - start);
    const camera = sigma.getCamera();
    const result = await frames(seconds, (t) => camera.setState({ x: 0.5 + 0.1 * Math.sin(t), y: 0.5 + 0.1 * Math.cos(t), ratio: 1 / (1 + 2 * (1 - Math.cos(t))) }));
    // Values that change with each tick: every node gets a new colour.
    let tick = 0;
    const recolour = await frames(Math.min(seconds, 3), () => {
      tick += 1;
      g.updateEachNodeAttributes((n, a) => ({ ...a, color: palette[(Number(n) + tick) % 3] }), { attributes: ['color'] });
    });
    sigma.kill();
    return { nodes, edges: pairs.length / 2, first_ms, ...result, changing_values_fps: recolour.fps };
  },
  async choraValues(nodes, seconds) {
    const values = new Float32Array(nodes);
    let tick = 0;
    return frames(seconds, () => {
      tick += 1;
      for (let i = 0; i < nodes; i += 1) values[i] = ((i + tick) % 100) / 100;
      window.view.setValues(values);
    });
  },
  async timeline(ticks, seconds) {
    window.view?.dispose();
    stage.replaceChildren();
    const model = await (await fetch('../../examples/models/hares_and_lynxes.json')).json();
    const run = await kernel.openRun({ ...model, ticks, invariants: [] });
    let start = performance.now();
    await kernel.go(run, ticks);
    const run_ms = Math.round(performance.now() - start);
    const about = await kernel.about(run);
    const values = {};
    start = performance.now();
    for (const name of about.quantities.map((q) => q.name)) values[name] = await kernel.past(run, name);
    const past_ms = Math.round(performance.now() - start);
    const line = fromRun(about, values, { first: await kernel.oldest(run) });
    const view = new TimelineView(canvas(), shaders);
    view.setTimeline(line);
    start = performance.now();
    const result = await frames(seconds, (t) => {
      const middle = (ticks / 2) * (1 + 0.8 * Math.sin(t));
      const half = (ticks / 2) * (0.51 + 0.49 * Math.cos(t / 2));
      view.show(middle - half, middle + half);
      view.setTick(middle, false);
    });
    // Scrubbing: the simulator goes back and forth, and each answer is awaited.
    const steps = [];
    for (let i = 0; i < 100; i += 1) {
      start = performance.now();
      await kernel.go(run, Math.max(await kernel.oldest(run), Math.round((ticks / 2) * (1 + Math.sin(i)))));
      steps.push(performance.now() - start);
    }
    steps.sort((a, b) => a - b);
    window.view = view;
    return { ticks, series: line.series.length, positions: line.length, run_ms, past_ms, ...result, scrub_median_ms: +steps[50].toFixed(2), scrub_max_ms: +steps[99].toFixed(2) };
  },
};
document.title = 'ready';
