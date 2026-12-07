/* Static web-collab join landing in a disposable Chromium. No engine,
   no director, no user browser profile; the local server records every
   request so the fragment (which holds the secrets) can be proven absent
   from traffic. */
import fs from 'node:fs/promises';
import http from 'node:http';
import net from 'node:net';
import path from 'node:path';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { createRequire } from 'node:module';
import qrcode from '../web-collab/node_modules/qrcode-generator/dist/qrcode.mjs';
const require = createRequire(import.meta.url);
const sodium = require('../web-collab/node_modules/libsodium-wrappers-sumo');
await sodium.ready;
import { createHash, createPrivateKey, createPublicKey } from 'node:crypto';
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
const unb64 = (text) => new Uint8Array(Buffer.from(text, 'base64url'));
const opk = bytes(0x40, 32);
const inviteId = base32(bytes(0, 16));
const fragment = `v=1&o=${b64(opk)}&n=${inviteId}&i=${b64(bytes(0x80, 64))}&k=${b64(bytes(0x90, 32))}&e=7`;
const expectedFingerprint = base32(createHash('sha256')
  .update(opk).digest().subarray(0, 10));
const manifest = JSON.parse(await fs.readFile(path.join(dist, 'manifest.json'),
  'utf8'));
const requests = [];
const joinCode = 'K7QF-92XM-PD4T';
/* T31 dynamic input: a director-controlled lobby name that would create
   an element and run an event handler if it reached innerHTML. */
const lobbyXss =
  '<img src=x onerror="window.__xss=1"><script>window.__xss=2</script>';
let kdfOverride = {};
let legacyCode = false;
const passphrase = 'TW3K9HDPQMXA7R2E';
const inviteSeed = bytes(0x40, 32);
const ownerKeys = sodium.crypto_sign_seed_keypair(inviteSeed);
const codeRoomKey = bytes(0x90, 32);
const payload = Buffer.concat([Buffer.from([2]),
  Buffer.from(ownerKeys.publicKey), Buffer.from(bytes(0, 16)),
  Buffer.from(inviteSeed), Buffer.from(codeRoomKey),
  Buffer.from([0, 7]), Buffer.alloc(16)]);
const kdfSalt = bytes(0x11, 16);
const kdfKey = sodium.crypto_pwhash(32, Buffer.from(passphrase),
  kdfSalt, 3, 128 * 1024 * 1024, sodium.crypto_pwhash_ALG_ARGON2ID13);
const wrapNonce = bytes(0x22, 24);
const wrapped = Buffer.concat([Buffer.from(wrapNonce),
  Buffer.from(sodium.crypto_aead_xchacha20poly1305_ietf_encrypt(payload,
    Buffer.from(`tpc-code-v2${joinCode}`), null, wrapNonce,
    kdfKey))]);
const legacyPayload=Buffer.from(payload.subarray(0,115));
legacyPayload[0]=1;
const legacyWrapped=Buffer.concat([Buffer.from(wrapNonce),
  Buffer.from(sodium.crypto_aead_xchacha20poly1305_ietf_encrypt(legacyPayload,
    Buffer.from(`tpc-code-v1${room}${joinCode}`), null, wrapNonce,kdfKey))]);
const expectedCodeFingerprint = base32(createHash('sha256')
  .update(ownerKeys.publicKey).digest().subarray(0, 10));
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
  '.mjs': 'text/javascript', '.js': 'text/javascript',
  '.json': 'application/json' };
const apiChallenge = bytes(0x77, 32);
let expectedOwnerPk = null;
const apiEvents = [];
function apiMessage(kind, fields) {
  const domain = Buffer.from(kind);
  const room = Buffer.from(fields.room);
  if (kind === 'tpc-web-invite-v1') {
    const out = Buffer.alloc(16+32+26+26+32+1+8+4+2);
    domain.copy(out,0); Buffer.from(apiChallenge).copy(out,16);
    room.copy(out,48); Buffer.from(fields.id).copy(out,74);
    Buffer.from(unb64(fields.ipk)).copy(out,100);
    out[132]=fields.role;
    out.writeBigUInt64BE(BigInt(fields.ttl_s),133);
    out.writeUInt32BE(fields.max_uses,141);
    out.writeUInt16BE(fields.epoch,145);
    return out;
  }
  if (kind === 'tpc-web-revoke-v1') {
    const out = Buffer.alloc(16+32+26+26);
    domain.copy(out,0); Buffer.from(apiChallenge).copy(out,16);
    room.copy(out,48); Buffer.from(fields.id).copy(out,74);
    return out;
  }
  const out = Buffer.alloc(16+32+26+1);
  domain.copy(out,0); Buffer.from(apiChallenge).copy(out,16);
  room.copy(out,48); out[74]=fields.locked?1:0;
  return out;
}
function apiVerify(body, kind) {
  if (!expectedOwnerPk || !body || body.challenge!==b64(apiChallenge) ||
      !body.sig || !body.room) return false;
  return sodium.crypto_sign_verify_detached(
    Buffer.from(unb64(body.sig)), apiMessage(kind,body),
    expectedOwnerPk);
}
async function readBody(request) {
  const parts=[];
  for await (const chunk of request) parts.push(chunk);
  return JSON.parse(Buffer.concat(parts).toString('utf8'));
}
function json(response, code, value) {
  response.writeHead(code, { ...headers,
    'Content-Type': 'application/json' });
  response.end(JSON.stringify(value));
}
const server = http.createServer(async (request, response) => {
  requests.push({ url: request.url, headers: request.headers, method: request.method });
  if (request.url === '/v1/lobbies') {
    json(response,200,{lobbies:[{room,name:lobbyXss,members:1,
      max_members:16}]});
    return;
  }
  if (request.url === `/v1/codes/${joinCode}`) {
    json(response,200,{...(legacyCode?{w:b64(legacyWrapped),room}:{w:b64(wrapped)}),
      kdf:{alg:'argon2id13',salt:b64(kdfSalt),
        memlimit:128*1024*1024,ops:3,...kdfOverride}});
    return;
  }
  if (request.url.startsWith('/v1/owner-challenge?')) {
    json(response,200,{challenge:b64(apiChallenge)});
    return;
  }
  try {
    if (request.method === 'POST' && request.url === '/v1/invites') {
      const body=await readBody(request);
      if (!apiVerify(body,'tpc-web-invite-v1'))
        return json(response,403,{error:'refused'});
      apiEvents.push({kind:'invite',id:body.id});
      return json(response,200,{ok:true,id:body.id});
    }
    const revoke=/^\/v1\/invites\/([A-Za-z0-9]+)\/revoke$/.exec(request.url);
    if (request.method === 'POST' && revoke) {
      const body=await readBody(request);
      if (!apiVerify(body,'tpc-web-revoke-v1') || revoke[1]!==body.id)
        return json(response,403,{error:'refused'});
      apiEvents.push({kind:'revoke',id:body.id});
      return json(response,200,{ok:true});
    }
    if (request.method === 'POST' &&
        request.url === `/v1/rooms/${room}/lock`) {
      const body=await readBody(request);
      if (!apiVerify(body,'tpc-web-lock-v1') || body.room!==room)
        return json(response,403,{error:'refused'});
      apiEvents.push({kind:'lock',locked:body.locked});
      return json(response,200,{ok:true});
    }
  } catch (error) {
    return json(response,403,{error:'refused'});
  }
  let file = null;
  if (request.url === `/j/${room}` || request.url === '/j/create' ||
      request.url === `/o/${room}`) {
    const page=request.url.startsWith('/j/create')?'create.html':
      request.url.startsWith('/o/')?'owner.html':'join.html';
    file=path.join(dist,page);
  }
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
let browser, director;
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
  // Show QR renders the same hand-off link into a bounded canvas; compare
  // its module matrix with the pinned encoder used in Node.
  await browser.until('Boolean(window.__jamQrRender)');
  await browser.evaluate("document.getElementById('show-qr').click()");
  await browser.until('Boolean(window.__qr)');
  const qr = await browser.evaluate(`({modules: window.__qr.moduleCount,
    size: window.__qr.size, matrix: window.__qr.matrix,
    visible: !document.getElementById('qr').hidden})`);
  assert.equal(qr.visible, true);
  assert.ok(qr.modules >= 21 && qr.modules <= 177);
  assert.ok(qr.size > 0 && qr.size <= 512);
  const expected = qrcode(0, 'M');
  expected.addData(seen.nativeLink);
  expected.make();
  const matrix = [];
  for (let row = 0; row < expected.getModuleCount(); row++) {
    const line = [];
    for (let column = 0; column < expected.getModuleCount(); column++)
      line.push(expected.isDark(row, column) ? 1 : 0);
    matrix.push(line);
  }
  assert.deepEqual(qr.matrix, matrix);
  const text = await browser.evaluate('document.body.innerText');
  assert.ok(!text.includes(fragment.slice(0, 32)), 'secret leaked into page text');
  // Join-with-code: the director serves only the wrapped blob; the page
  // derives the key and unwraps locally.
  await browser.page(`${base}/j/${room}`);
  await browser.until('Boolean(window.__codeReady)');
  await browser.evaluate(`(()=>{
    document.getElementById('code').value=${JSON.stringify(joinCode)};
    document.getElementById('passphrase').value=${JSON.stringify(passphrase)};
    document.getElementById('redeem').click();
  })()`);
  await browser.until(`Boolean(window.__code) ||
    document.getElementById("code-status").textContent.startsWith("Refused:")`);
  const redeemed = await browser.evaluate(`window.__code && {
    room: window.__code.room, fingerprint: window.__code.fingerprint,
    nativeLink: window.__code.nativeLink }`);
  assert.ok(redeemed, 'join code redeemed');
  assert.equal(redeemed.room, room);
  assert.equal(redeemed.fingerprint, expectedCodeFingerprint);
  assert.match(redeemed.nativeLink, /^tompouce:\/\/join\//);
  legacyCode=true;
  await browser.evaluate(`(()=>{
    window.__code=null;
    document.getElementById('redeem').click();
  })()`);
  await browser.until(`Boolean(window.__code) ||
    document.getElementById("code-status").textContent.startsWith("Refused:")`);
  assert.equal(await browser.evaluate('window.__code?.nativeLink'),redeemed.nativeLink,
    'legacy join code still redeems');
  legacyCode=false;
  for (const override of [{ alg: 'argon2i13' }, { memlimit: 1 },
      { memlimit: 512 * 1024 * 1024 + 1 }, { ops: 0 }, { ops: 11 },
      { ops: 3.5 }]) {
    kdfOverride = override;
    await browser.evaluate("document.getElementById('redeem').click()");
    await browser.until(`document.getElementById('code-status')
      .textContent.startsWith('Refused:')`);
    assert.equal(await browser.evaluate("document.getElementById('code-status').textContent"),
      'Refused: missing KDF fields', JSON.stringify(override));
    assert.equal(await browser.evaluate('window.__code'), null);
    assert.equal(await browser.evaluate("document.getElementById('code-details').childElementCount"), 0);
  }
  kdfOverride = {};
  // Bad fragment is refused without exposing any hand-off.
  await browser.page(`${base}/j/${room}#v=2&o=${b64(opk)}`);
  await browser.until(`document.getElementById('status').textContent.startsWith('Refused:')`);
  assert.equal(await browser.evaluate('typeof window.__join'), 'undefined');
  // T31 dynamic input: the lobby name comes from the director. It must be
  // rendered with textContent, never parsed into elements or handlers.
  await browser.page(`${base}/j/${room}`);
  await browser.until('Boolean(window.__joinLobby)');
  const lobby = await browser.evaluate(`({
    name: window.__joinLobby.name,
    text: document.getElementById('details').textContent,
    images: document.querySelectorAll('#details img').length,
    scripts: document.querySelectorAll('#details script').length,
    xss: typeof window.__xss,
    status: document.getElementById('status').textContent
  })`);
  assert.equal(lobby.name, lobbyXss);
  assert.ok(lobby.text.includes(lobbyXss), 'lobby name must stay literal text');
  assert.equal(lobby.images, 0, 'lobby name created an image element');
  assert.equal(lobby.scripts, 0, 'lobby name created a script element');
  assert.equal(lobby.xss, 'undefined', 'lobby name executed script');
  assert.ok(lobby.status.startsWith('Public lobby'), lobby.status);
  assert.deepEqual(browser.exceptions, []);
  for (const request of requests) {
    assert.ok(!request.url.includes(fragment), 'fragment sent to server');
    assert.ok(!JSON.stringify(request.headers).includes(fragment.slice(0, 32)),
      'secret sent in headers');
    assert.ok(!request.url.includes(passphrase), 'passphrase sent in URL');
  }
  // The director serves the same committed assets from a single binary.
  const directorPort = await new Promise((resolve, reject) => {
    const probe = net.createServer();
    probe.on('error', reject);
    probe.listen(0, '127.0.0.1', () => {
      const port = probe.address().port;
      probe.close(() => resolve(port));
    });
  });
  director = spawn(process.env.TOMPOUCE_DIRECTOR_BIN ??
    'build/tompouce-director', ['--listen', `127.0.0.1:${directorPort}`],
    { stdio: 'ignore' });
  let directorReady = false;
  for (let i = 0; i < 50 && !directorReady; i++) {
    await new Promise((resolve) => setTimeout(resolve, 100));
    try {
      const reply = await fetch(`http://127.0.0.1:${directorPort}/j/create`);
      directorReady = reply.status === 200;
    } catch (error) { /* not yet listening */ }
  }
  assert.ok(directorReady, 'director web route ready');
  for (const url of ['/j/create', `/o/${room}`, `/j/${room}`,
      '/j/dist/join.js', '/j/dist/qr.js', '/j/dist/manifest.json']) {
    const reply = await fetch(`http://127.0.0.1:${directorPort}${url}`);
    assert.equal(reply.status, 200, url);
    assert.match(reply.headers.get('content-security-policy'),
      /default-src 'none'/, url);
    assert.equal(reply.headers.get('referrer-policy'), 'no-referrer');
    assert.equal(reply.headers.get('cache-control'), 'no-store');
  }
  const missing = await fetch(`http://127.0.0.1:${directorPort}/j/unknown`);
  assert.equal(missing.status, 404);
  const decoy = await (await fetch(
    `http://127.0.0.1:${directorPort}/v1/codes/${joinCode}`)).json();
  assert.equal(decoy.kdf.alg, 'argon2id13');
  assert.ok(decoy.kdf.memlimit >= 16 * 1024 * 1024 &&
    decoy.kdf.memlimit <= 512 * 1024 * 1024);
  assert.ok(decoy.kdf.ops >= 1 && decoy.kdf.ops <= 10);
  assert.equal(Buffer.from(decoy.w,'base64url').length,171);
  assert.equal(decoy.room,undefined);
  await browser.page(`http://127.0.0.1:${directorPort}/j/${room}#${fragment}`);
  await browser.until('Boolean(window.__join)');
  assert.equal(await browser.evaluate('window.__join.fingerprint'),
    expectedFingerprint);
  const policy = await browser.evaluate(`new Promise(resolve => {
    document.addEventListener('securitypolicyviolation', event => {
      if (event.blockedURI === 'inline') resolve({
        directive: event.effectiveDirective, ran: Boolean(window.__inlineProbe)
      });
    });
    const script = document.createElement('script');
    script.textContent = 'window.__inlineProbe = true';
    document.head.append(script);
    setTimeout(() => resolve({ ran: Boolean(window.__inlineProbe) }), 1000);
  })`);
  assert.deepEqual(policy, { directive: 'script-src-elem', ran: false });
  const probePath = '/j/dist/join.js?integrity-probe';
  const probeResponse = await fetch(`http://127.0.0.1:${directorPort}${probePath}`);
  assert.equal(probeResponse.status, 200);
  assert.ok((await probeResponse.arrayBuffer()).byteLength > 0);
  const sri = await browser.evaluate(`new Promise(resolve => {
    const script = document.createElement('script');
    script.type = 'module';
    script.src = ${JSON.stringify(probePath)};
    script.integrity = 'sha384-' + 'A'.repeat(64);
    script.onload = () => resolve('loaded');
    script.onerror = () => resolve('blocked');
    document.head.append(script);
    setTimeout(() => resolve('timeout'), 3000);
  })`);
  assert.equal(sri, 'blocked');
  // Create-room mints an owner link locally; the owner console then
  // mints an invite from it, with no network request carrying a secret.
  await browser.page(`${base}/j/create`);
  await browser.until("Boolean(window.__createReady)");
  await browser.evaluate("document.getElementById('create').click()");
  const created = await browser.evaluate(`window.__create && {
    url: window.__create.url, seed: window.__create.seed,
    fingerprint: window.__create.fingerprint }`);
  assert.ok(created, 'owner link created in browser');
  const seed = Buffer.from(created.seed, 'base64url');
  const privateKey = createPrivateKey({ key: Buffer.concat([
    Buffer.from('302e020100300506032b657004220420', 'hex'), seed]),
    format: 'der', type: 'pkcs8' });
  const rawOpk = createPublicKey(privateKey)
    .export({ format: 'der', type: 'spki' }).subarray(-32);
  const expectedOwnerFingerprint = base32(createHash('sha256')
    .update(rawOpk).digest().subarray(0, 10));
  expectedOwnerPk=rawOpk;
  assert.equal(created.fingerprint, expectedOwnerFingerprint);
  await browser.page(`${base}/o/${room}` +
    created.url.slice(created.url.indexOf('#')));
  await browser.until("Boolean(window.__ownerReady && document.getElementById('invite-status'))");
  assert.equal(await browser.evaluate("document.getElementById('invite').disabled"),
    false);
  await browser.evaluate("document.getElementById('invite').click()");
  await browser.until('Boolean(window.__owner.invite)');
  const inviteUrl = await browser.evaluate('window.__owner.invite.url');
  assert.match(inviteUrl, /#v=1&o=[A-Za-z0-9_-]+&n=[a-z2-7]{26}&i=/);
  await browser.evaluate("document.getElementById('revoke').click()");
  await browser.until('Boolean(window.__owner.revoked)');
  await browser.evaluate("document.getElementById('lock').click()");
  await browser.until('Boolean(window.__owner.locked)');
  assert.deepEqual(apiEvents.map((event) => event.kind),
    ['invite','revoke','lock']);
  assert.deepEqual(browser.exceptions, []);
  console.log(`web-collab ok (${requests.length} static requests, director embed, create + owner API + join-code verified)`);
} finally {
  if (director) director.kill('SIGTERM');
  if (browser) await browser.close();
  await new Promise((resolve) => server.close(resolve));
}
