export class ChoraError extends Error {
  code: string;
  detail: string;
  constructor(code: string, detail: string);
}

export type Shaders = Record<string, [string, string]>;
export interface RunOptions {
  seed?: number;
  parameters?: Record<string, number>;
  /** Bytes kept for going back. */
  history?: number;
}
export interface RunAbout {
  name: string;
  dt: number;
  ticks: number;
  time_unit: string;
  quantities: { name: string; what: 'stock' | 'variable' | 'shock' | 'formula'; count: number; unit: string }[];
  parameters: Record<string, number>;
}
export interface Outcome {
  status: string;
  tick: number;
  [more: string]: unknown;
}
export interface Frame {
  kind: string;
  tick: number;
  digest: string;
  sections: Record<string, Float32Array | Uint32Array | Uint8Array>;
}
export interface SketchReading {
  schema: string;
  kind: 'stocks' | 'states' | 'field';
  document: Record<string, unknown>;
  elements: { id: string; read_as: string; name: string }[];
  problems: { element?: string; code: string; detail: string }[];
}

export class Kernel {
  static load(source: BufferSource | WebAssembly.Module | Response | Promise<Response>): Promise<Kernel>;
  version(): string;
  shaders(): Shaders;
  viewport(buffer: ArrayBuffer): Frame;
  openGraph(pairs: Uint32Array, nodes: number): number;
  layout(graph: number, nodes: number, iterations?: number, seed?: number): { converged: boolean; positions: Float32Array };
  clusters(graph: number, nodes: number): { count: number; of: Uint32Array };
  near(graph: number, node: number, hops?: number, limit?: number): Uint32Array;
  personalizedPageRank(graph: number, seedWeights: ArrayLike<number>, alpha?: number, tol?: number, maxIter?: number): Float64Array;
  extractSubgraph(graph: number, nodes: ArrayLike<number>): { graph: number; nodes: number; edges: number; originalNodes: Uint32Array };
  closeGraph(graph: number): void;
  openRun(model: object | string, options?: RunOptions): number;
  about(run: number): RunAbout;
  go(run: number, tick: number): Outcome;
  oldest(run: number): number;
  digest(run: number): string;
  value(run: number, name: string, entity?: number): number;
  past(run: number, name: string, entity?: number, from?: number, to?: number): Float64Array;
  closeRun(run: number): void;
  readSketch(sketch: object): SketchReading;
}

/** `Kernel` in a worker. */
export type Client = { [K in keyof Kernel]: (...args: Parameters<Kernel[K]>) => Promise<ReturnType<Kernel[K]>> } & {
  /** Whether arrays come as shared memory instead of moved buffers. */
  isolated: boolean;
  close(): void;
};
export function connect(worker: Worker, wasmUrl: string | URL): Promise<Client>;

export type Theme = 'light' | 'dark';
export class GraphView {
  constructor(canvas: HTMLCanvasElement, shaders: Shaders, options?: { theme?: Theme; label?: (node: number) => string });
  view: { x: number; y: number; k: number };
  nodes: number;
  selected: number;
  pointed: number;
  /** Each cluster with its number of nodes, largest first. The first three have a colour. */
  clusterSizes: [number, number][];
  setGraph(graph: { positions: Float32Array; edges?: Uint32Array; sizes?: Float32Array; clusters?: Uint32Array }): void;
  setValues(values?: ArrayLike<number>): void;
  setVisible(nodes?: ArrayLike<number> & Iterable<number>): void;
  setTheme(theme: Theme): void;
  select(node?: number): void;
  fit(nodes?: ArrayLike<number> & Iterable<number>): void;
  pan(dx: number, dy: number): void;
  zoom(factor: number, x?: number, y?: number): void;
  centre(node: number): void;
  pick(x: number, y: number, reach?: number): number;
  next(node: number, dx: number, dy: number): number;
  prominent(count: number): number[];
  painter: { request(): void };
  paint(): void;
  dispose(): void;
}

export interface TimelineEvent {
  at: number;
  lane: string;
  label: string;
  detail: string;
  bad: boolean;
}
export interface Timeline {
  source: 'chora' | 'laplace' | 'praxis';
  length: number;
  series: { name: string; unit: string; values: ArrayLike<number> }[];
  events: TimelineEvent[];
  lanes: string[];
  marks: number[];
  where(position: number): string;
}
export class TimelineView {
  constructor(canvas: HTMLCanvasElement, shaders: Shaders, options?: { theme?: Theme });
  tick: number;
  window: [number, number];
  setTimeline(timeline: Timeline): void;
  setTheme(theme: Theme): void;
  show(from: number, to: number): void;
  zoom(factor: number, x?: number): void;
  pan(dx: number): void;
  setTick(tick: number, follow?: boolean): number;
  toTick(x: number, whole?: boolean): number;
  painter: { request(): void };
  dispose(): void;
}
export class FieldView {
  constructor(canvas: HTMLCanvasElement, shaders: Shaders, options?: { theme?: Theme });
  low: number;
  high: number;
  setField(size: [number, number], values: Float32Array): void;
  setTheme(theme: Theme): void;
  fit(): void;
  pan(dx: number, dy: number): void;
  zoom(factor: number, x?: number, y?: number): void;
  pick(x: number, y: number): { x: number; y: number; value: number } | null;
  painter: { request(): void };
  dispose(): void;
}

export function fromRun(about: Partial<RunAbout> & { dt: number }, values: Record<string, ArrayLike<number>>, options?: { first?: number; outcome?: Outcome }): Timeline;
export function fromViewport(frame: Frame, names?: string[]): Timeline;
export interface LaplaceWrite {
  addr: string | number | bigint;
  len?: number;
  answer: string;
}
export function fromLaplace(writes: LaplaceWrite[]): Timeline;
export interface PraxisEntry {
  cursor: number;
  event: { process_id: string; type: string; timestamp?: string; payload?: Record<string, unknown> };
}
export function fromPraxis(entries: PraxisEntry[]): Timeline;
export function describe(timeline: Timeline, position: number): { where: string; values: { name: string; unit: string; value: number }[]; events: TimelineEvent[] };
