// node web/bench/run.mjs [--sigma BUNDLE] [--nodes 100000] [--seconds 8] [--headed] [--shots DIR]
// Needs playwright-core; NODE_PATH or PLAYWRIGHT_CORE says where it is. Prints one JSON document.
import { createReadStream, existsSync } from 'node:fs';
import { createServer } from 'node:http';
import { createRequire } from 'node:module';
import { extname, join, normalize } from 'node:path';
import { fileURLToPath } from 'node:url';
import { parseArgs } from 'node:util';

const { values: o } = parseArgs({ options: { sigma: { type: 'string' }, nodes: { type: 'string', default: '100000' }, ticks: { type: 'string', default: '50000' }, seconds: { type: 'string', default: '5' }, headed: { type: 'boolean' }, shots: { type: 'string' }, plain: { type: 'boolean' } } });
const { chromium } = createRequire(import.meta.url)(process.env.PLAYWRIGHT_CORE ?? 'playwright-core');
const root = fileURLToPath(new URL('../../', import.meta.url));
const types = { '.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm', '.json': 'application/json' };
const server = createServer((request, response) => {
  const path = normalize(decodeURIComponent(new URL(request.url, 'http://x').pathname));
  const file = path === '/web/bench/sigma.bundle.js' ? o.sigma : join(root, path);
  if (!file || !existsSync(file) || !extname(file)) return void response.writeHead(404).end();
  response.writeHead(200, { 'content-type': types[extname(file)] ?? 'application/octet-stream', ...(o.plain ? {} : { 'cross-origin-opener-policy': 'same-origin', 'cross-origin-embedder-policy': 'require-corp' }) });
  createReadStream(file).pipe(response);
});
await new Promise((done) => server.listen(0, '127.0.0.1', done));
const browser = await chromium.launch({ ...(process.env.CHROMIUM ? { executablePath: process.env.CHROMIUM } : { channel: 'chromium' }), headless: !o.headed, args: ['--ignore-gpu-blocklist', '--enable-gpu', '--use-angle=vulkan', '--enable-features=Vulkan'] });
try {
  const page = await browser.newPage({ viewport: { width: 1920, height: 1080 } });
  page.on('console', (m) => ['error', 'warning'].includes(m.type()) && console.error(m.text()));
  page.on('pageerror', (e) => console.error(String(e)));
  await page.goto(`http://127.0.0.1:${server.address().port}/web/bench/page.html`);
  await page.waitForFunction(() => document.title === 'ready', undefined, { timeout: 30_000 });
  const [nodes, ticks, seconds] = [o.nodes, o.ticks, o.seconds].map(Number);
  const call = (name, ...args) => page.evaluate(([n, a]) => window.bench[n](...a), [name, args]);
  const shot = async (name) => o.shots && page.screenshot({ path: join(o.shots, `${name}.png`) });
  const out = { about: await call('about') };
  out.about.browser_version = browser.version();
  if (o.sigma) out.sigma = await call('sigma', nodes, seconds);
  out.graph = await call('chora', nodes, seconds);
  await page.evaluate(() => window.view.fit());
  await shot('graph');
  out.graph_changing_values = await call('choraValues', nodes, Math.min(3, seconds));
  out.timeline = await call('timeline', ticks, seconds);
  await shot('timeline');
  console.log(JSON.stringify(out, null, 2));
} finally {
  await browser.close();
  server.close();
}
