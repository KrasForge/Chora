// Runs the kernel beside the page, so that a long layout or run does not stop the picture.
import { Kernel } from './kernel.js';

let kernel;

// Arrays go back as shared memory where the page is isolated, and as moved buffers elsewhere. Neither is copied twice.
function packed(value, shared, moved) {
  if (ArrayBuffer.isView(value)) {
    if (shared) {
      const out = new value.constructor(new SharedArrayBuffer(value.byteLength));
      out.set(value);
      return out;
    }
    moved.add(value.buffer); // sections of one buffer move together
    return value;
  }
  if (value && typeof value === 'object' && !Array.isArray(value)) return Object.fromEntries(Object.entries(value).map(([k, v]) => [k, packed(v, shared, moved)]));
  return value;
}

self.onmessage = async ({ data: { id, method, args } }) => {
  try {
    if (method === 'load') {
      kernel = await Kernel.load(fetch(args[0]));
      self.postMessage({ id, value: kernel.version() });
      return;
    }
    const moved = new Set();
    const value = packed(kernel[method](...args), self.crossOriginIsolated === true, moved);
    self.postMessage({ id, value }, [...moved]);
  } catch (error) {
    self.postMessage({ id, error: { code: error.code ?? 'internal', detail: error.detail ?? String(error.message ?? error) } });
  }
};
