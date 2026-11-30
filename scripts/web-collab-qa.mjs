/* Static web-collab join landing in a disposable Chromium. No engine,
   no director, no user browser profile; the local server records every
   request so the fragment (which holds the secrets) can be proven absent
   from traffic. */
import fs from 'node:fs/promises';
import http from 'node:http';
import path from 'node:path';
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { BrowserClient } from './browser-client.mjs';

const root = path.resolve('web-collab');
const dist = path.join(root, 'dist');
const room = 'aaaaaaaaaaaaaaaaaaaaaaaaaa';
const B32 = 'abcdefghijklmnopqrstuvwxyz234567';
function base32(bytes) {
  let bits = 0, value = 0, out = '';
  for (const byte of bytes) {
    value = (value << 8) | byte;
    bits += 8;
    while (bits >= 5) { out += B32[(value >>> (bits - 5)) & 31]; bits -= 5; }
  }
  if (bits) out += B32[(value << (5 - bits)) & 31];
  return out;
}
const bytes = (seed, n) => Uint8Array.from({ length: n },
  (_, i) => (seed + i) & 255);
const b64 = (data) => Buffer.from(data).toString('base64url');
const opk = bytes(0x40, 32);
const inviteId = base32(bytes(0, 16));
const fragment = `v=1&o=${b64(opk)}&n=${inviteId}&i=${b64(bytes(0x80, 64))}&k=${b64(bytes(0x90, 32))}&e=7`;
const expectedFingerprint = base32(createHash('sha256')
  .update(opk).digest().subarray(0, 10));
const manifest = JSON.parse(await fs.readFile(path.join(dist, 'manifest.json'),
  'utf8'));
const requests = [];
const headers = {
  'Content-Security-Policy': "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; " +
    "style-src 'self'; img-src 'self' data:; connect-src 'self'; " +
    "base-uri 'none'; form-action 'none'; frame-ancestors 'none'",
  'Referrer-Policy': 'no-referrer',
  'Cross-Origin-Opener-Policy': 'same-origin',
  'X-Content-Type-Options': 'nosniff',
  'Cache-Control': 'no-store'
};
const types = { '.html': 'text/html; charset=utf-8', '.css': 'text/css',
  '.mjs': 'text/javascript', '.json': 'application/json' };
const server = http.createServer(async (request, response) => {
  requests.push({ url: request.url, headers: request.headers });
  let file = null;
  if (request.url === `/j/${room}`) file = path.join(dist, 'join.html');
  else if (request.url.startsWith('/j/dist/')) {
    const name = path.basename(request.url);
    if (name in manifest.files && name !== 'join.html')
      file = path.join(dist, name);
  }
  if (!file) {
    response.writeHead(404, headers);
    response.end('{}');
    return;
  }
  const content = await fs.readFile(file);
  const meta = manifest.files[path.basename(file)];
  const digest = `sha384-${createHash('sha384').update(content).digest('base64')}`;
  assert.equal(digest, meta.integrity, `SRI mismatch: ${file}`);
  response.writeHead(200, { ...headers,
    'Content-Type': types[path.extname(file)] ?? 'application/octet-stream' });
  response.end(content);
});
await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
const base = `http://127.0.0.1:${server.address().port}`;
let browser;
try {
  browser = await BrowserClient.create();
  await browser.page(`${base}/j/${room}#${fragment}`);
  await browser.until('Boolean(window.__join)');
  const seen = await browser.evaluate(`({host: window.__join.host,
    port: window.__join.port, room: window.__join.room,
    kind: window.__join.kind, fingerprint: window.__join.fingerprint,
    nativeLink: window.__join.nativeLink,
    enabled: !document.getElementById('copy').disabled,
    csp: document.querySelector('link[rel=stylesheet]').integrity})`);
  assert.equal(seen.host, '127.0.0.1');
  assert.equal(seen.room, room);
  assert.equal(seen.kind, 'invite');
  assert.equal(seen.fingerprint, expectedFingerprint);
  assert.equal(seen.enabled, true);
  assert.equal(seen.nativeLink,
    `tompouce://join/127.0.0.1:${server.address().port}/j/${room}#${fragment}`);
  assert.match(seen.csp, /^sha384-/);
  const text = await browser.evaluate('document.body.innerText');
  assert.ok(!text.includes(fragment.slice(0, 32)), 'secret leaked into page text');
  // Bad fragment is refused without exposing any hand-off.
  await browser.page(`${base}/j/${room}#v=2&o=${b64(opk)}`);
  await browser.until(`document.getElementById('status').textContent.startsWith('Refused:')`);
  assert.equal(await browser.evaluate('typeof window.__join'), 'undefined');
  assert.deepEqual(browser.exceptions, []);
  for (const request of requests) {
    assert.ok(!request.url.includes(fragment), 'fragment sent to server');
    assert.ok(!JSON.stringify(request.headers).includes(fragment.slice(0, 32)),
      'secret sent in headers');
  }
  console.log(`web-collab ok (${requests.length} requests, SRI and CSP verified)`);
} finally {
  if (browser) await browser.close();
  await new Promise((resolve) => server.close(resolve));
}
