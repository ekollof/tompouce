/* Invite landing page (docs/multiplayer.md §6.4). No crypto library, no
   network requests: parse the fragment, show a non-secret summary, and
   build the tompouce:// hand-off. Secrets are never written into page
   text and never sent to a server. */
const B32 = 'abcdefghijklmnopqrstuvwxyz234567';
const ALLOWED = new Set(['v', 'o', 'n', 'i', 'k', 'e', 's']);
const MAX_FRAGMENT = 1024;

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
function decode64url(text) {
  if (!/^[A-Za-z0-9_-]+$/.test(text)) throw new Error('bad base64url');
  const padded = text.replace(/-/g, '+').replace(/_/g, '/') +
    '='.repeat((4 - (text.length % 4)) % 4);
  const binary = atob(padded);
  return Uint8Array.from(binary, (c) => c.charCodeAt(0));
}
function validRoom(room) {
  if (!/^[a-z2-7]{26}$/.test(room)) return false;
  let value = 0, bits = 0;
  const bytes = [];
  for (const char of room) {
    value = (value << 5) | B32.indexOf(char);
    bits += 5;
    if (bits >= 8) { bits -= 8; bytes.push((value >>> bits) & 255); }
  }
  // 26 chars carry 130 bits: 16 whole bytes plus a zero 2-bit tail.
  return bits === 2 && (value & 3) === 0 && bytes.length === 16 &&
    base32(Uint8Array.from(bytes)) === room;
}
function parseLocation(href) {
  const url = new URL(href);
  if (url.search) throw new Error('query strings are not allowed');
  if (!['https:', 'http:', 'tompouce:'].includes(url.protocol))
    throw new Error('unsupported scheme');
  let host = url.hostname, port = url.port ? Number(url.port) :
    (url.protocol === 'https:' ? 443 : 80);
  if (!host || host.length > 255 ||
      !/^[a-z0-9._:-]+$/.test(host)) throw new Error('bad host');
  if (!Number.isInteger(port) || port < 1 || port > 65535)
    throw new Error('bad port');
  const match = /^\/(j|o)\/([^/]+)$/.exec(url.pathname);
  if (!match) throw new Error('expected /j/<room> or /o/<room>');
  if (!validRoom(match[2])) throw new Error('bad room id');
  const raw = decodeURIComponent(url.hash.slice(1));
  if (raw.length > MAX_FRAGMENT || !raw || raw.includes('#'))
    throw new Error('bad fragment');
  const params = new Map();
  for (const part of raw.split('&')) {
    const eq = part.indexOf('=');
    if (eq < 1 || eq === part.length - 1) throw new Error('bad parameter');
    const key = part.slice(0, eq), value = part.slice(eq + 1);
    if (!ALLOWED.has(key) || params.has(key) || value.length > 128 ||
        value.includes('&') || value.includes('='))
      throw new Error('unexpected parameter');
    params.set(key, value);
  }
  const kind = match[1] === 'o' ? 'owner' : 'invite';
  const expected = kind === 'owner' ? ['v', 's', 'k', 'e'] :
    ['v', 'o', 'n', 'i', 'k', 'e'];
  if ([...params.keys()].some((key) => !expected.includes(key)) ||
      expected.some((key) => !params.has(key)))
    throw new Error('wrong parameters for link type');
  if (params.get('v') !== '1') throw new Error('unsupported version');
  if (!/^\d{1,5}$/.test(params.get('e')) ||
      Number(params.get('e')) > 65535) throw new Error('bad epoch');
  if (decode64url(params.get('k')).length !== 32)
    throw new Error('bad room key');
  if (kind === 'owner') {
    if (decode64url(params.get('s')).length !== 32)
      throw new Error('bad owner seed');
  } else {
    if (decode64url(params.get('o')).length !== 32 ||
        decode64url(params.get('i')).length !== 64 ||
        !/^[a-z2-7]{26}$/.test(params.get('n')))
      throw new Error('bad invite fields');
  }
  const authority = port === 443 ? host : `${host}:${port}`;
  return { host, port, room: match[2], kind, params, raw,
    path: `/${match[1]}/${match[2]}`, authority };
}
async function ownerFingerprint(link) {
  const o = link.params.get('o');
  let publicKey;
  if (o) publicKey = decode64url(o);
  else {
    // Owner links carry only the seed. Ed25519 derivation uses WebCrypto,
    // not a third-party library; older browsers show an honest fallback.
    if (!crypto.subtle || !crypto.subtle.importKey) return null;
    try {
      const key = await crypto.subtle.importKey('raw',
        decode64url(link.params.get('s')),
        { name: 'Ed25519' }, false, ['sign']);
      const exported = await crypto.subtle.exportKey('raw', key);
      publicKey = new Uint8Array(exported);
    } catch (error) { return null; }
  }
  const digest = new Uint8Array(await crypto.subtle.digest('SHA-256',
    publicKey));
  return base32(digest.slice(0, 10));
}
function add(dl, key, value) {
  const dt = document.createElement('dt');
  dt.textContent = key;
  const dd = document.createElement('dd');
  dd.textContent = value;
  dl.append(dt, dd);
}
async function render() {
  const dl = document.getElementById('details');
  const status = document.getElementById('status');
  const button = document.getElementById('copy');
  let link;
  try { link = parseLocation(location.href); }
  catch (error) {
    status.textContent = `Refused: ${error.message}`;
    return;
  }
  const fingerprint = await ownerFingerprint(link);
  add(dl, 'Host', link.authority);
  add(dl, 'Room', link.room);
  add(dl, 'Owner', fingerprint ?? 'fingerprint unavailable in this browser');
  add(dl, 'Link', link.kind === 'owner' ? 'owner link' :
    'invite (role verified after admission)');
  const native = `tompouce://join/${link.authority}${link.path}#${link.raw}`;
  window.__join = { host: link.host, port: link.port, room: link.room,
    kind: link.kind, fingerprint, nativeLink: native };
  button.disabled = false;
  button.addEventListener('click', async () => {
    try { await navigator.clipboard.writeText(native);
      status.textContent = 'Native link copied.';
    } catch (error) { status.textContent = 'Copy failed; select the link manually.'; }
  });
}
render();
