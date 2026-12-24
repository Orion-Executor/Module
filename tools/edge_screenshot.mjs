// Reliable headless Edge screenshot helper via CDP (CLI --screenshot can silently skip).
// Usage: node tools/edge_screenshot.mjs <file.html> <out.png> <width> <height> [transparent=1]
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';

const [, , pagePath, outPath, wArg, hArg, transparentArg] = process.argv;
const width = parseInt(wArg || '1024', 10);
const height = parseInt(hArg || '768', 10);
const transparent = transparentArg === '1';
const EDGE = 'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe';
const PORT = 9431 + Math.floor(Math.random() * 200);
const tmp = os.tmpdir();
const prof = path.join(tmp, 'orion_edge_shot_' + Date.now());

const proc = spawn(EDGE, ['--headless=new', '--no-sandbox', '--hide-scrollbars', `--remote-debugging-port=${PORT}`, `--user-data-dir=${prof}`, `--window-size=${width},${height}`, 'about:blank'], { stdio: 'ignore' });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

let targets = null;
for (let i = 0; i < 80; i++) {
  try {
    const r = await fetch(`http://127.0.0.1:${PORT}/json/list`);
    targets = await r.json();
    if (targets && targets.length) break;
  } catch {}
  await sleep(150);
}
if (!targets || !targets.length) { console.error('no devtools target'); process.exit(1); }
const page = targets.find((t) => t.type === 'page') || targets[0];
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((res, rej) => { ws.onopen = res; ws.onerror = rej; });
let msgId = 1;
const pending = new Map();
ws.onmessage = (ev) => {
  const m = JSON.parse(ev.data);
  if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); }
};
const send = (method, params = {}) => new Promise((res) => { const id = msgId++; pending.set(id, res); ws.send(JSON.stringify({ id, method, params })); });

await send('Page.enable');
await send('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
if (transparent) {
  await send('Emulation.setDefaultBackgroundColorOverride', { color: { r: 0, g: 0, b: 0, a: 0 } });
}
const url = 'file:///' + pagePath.replace(/\\/g, '/').replace(/^\//, '');
await send('Page.navigate', { url });
await sleep(500);
await send('Runtime.evaluate', { expression: 'new Promise(r => requestAnimationFrame(() => requestAnimationFrame(() => setTimeout(r, 120))))', awaitPromise: true });
const shot = await send('Page.captureScreenshot', { format: 'png', fromSurface: true, omitBackground: transparent, clip: { x: 0, y: 0, width, height, scale: 1 } });
if (!shot.result || !shot.result.data) { console.error('capture failed'); process.exit(1); }
fs.writeFileSync(outPath, Buffer.from(shot.result.data, 'base64'));
ws.close();
proc.kill();
process.exit(0);
