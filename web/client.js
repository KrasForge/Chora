import { ChoraError } from './kernel.js';

const METHODS = ['version', 'shaders', 'viewport', 'openGraph', 'layout', 'clusters', 'near', 'closeGraph', 'openRun', 'about', 'go', 'oldest', 'digest', 'value', 'past', 'closeRun', 'readSketch'];

/** The kernel in a worker: the methods of `Kernel`, each giving a promise. */
export async function connect(worker, wasmUrl) {
  const waiting = new Map();
  let next = 1;
  const fail = (code, detail) => {
    waiting.forEach(({ reject }) => reject(new ChoraError(code, detail)));
    waiting.clear();
  };
  worker.onmessage = ({ data: { id, value, error } }) => {
    const entry = waiting.get(id);
    waiting.delete(id);
    if (error) entry?.reject(new ChoraError(error.code, error.detail));
    else entry?.resolve(value);
  };
  worker.onerror = (event) => fail('worker', event.message || 'the simulator could not start');
  const call = (method, args) =>
    new Promise((resolve, reject) => {
      waiting.set(next, { resolve, reject });
      worker.postMessage({ id: next, method, args });
      next += 1;
    });
  const client = { isolated: globalThis.crossOriginIsolated === true };
  for (const method of METHODS) client[method] = (...args) => call(method, args);
  client.close = () => {
    worker.terminate();
    fail('closed', 'the simulator was closed');
  };
  try {
    await call('load', [String(wasmUrl)]);
  } catch (error) {
    worker.terminate();
    throw error;
  }
  return client;
}
