/* Shared link primitives for the Jam web pages. Pure functions: no DOM,
   no network, no secrets written to logs. */
export const B32 = 'abcdefghijklmnopqrstuvwxyz234567';
export const ALLOWED = new Set(['v', 'o', 'n', 'i', 'k', 'e', 's']);
export const MAX_FRAGMENT = 1024;

export function base32(bytes) {
  let bits = 0, value = 0, out = '';
  for (const byte of bytes) {
    value = (value << 8) | byte;
    bits += 8;
    while (bits >= 5) { out += B32[(value >>> (bits - 5)) & 31]; bits -= 5; }
  }
  if (bits) out += B32[(value << (5 - bits)) & 31];
  return out;
}
export function decode64url(text) {
  if (!/^[A-Za-z0-9_-]+$/.test(text)) throw new Error('bad base64url');
  const padded = text.replace(/-/g, '+').replace(/_/g, '/') +
    '='.repeat((4 - (text.length % 4)) % 4);
  const binary = atob(padded);
  return Uint8Array.from(binary, (c) => c.charCodeAt(0));
}
export function encode64url(bytes) {
  return btoa(String.fromCharCode(...bytes)).replace(/\+/g, '-')
    .replace(/\//g, '_').replace(/=+$/, '');
}
export function validRoom(room) {
  if (!/^[a-z2-7]{26}$/.test(room)) return false;
  let value = 0, bits = 0;
  const bytes = [];
  for (const char of room) {
    value = (value << 5) | B32.indexOf(char);
    bits += 5;
    if (bits >= 8) { bits -= 8; bytes.push((value >>> bits) & 255); }
  }
  return bits === 2 && (value & 3) === 0 && bytes.length === 16 &&
    base32(Uint8Array.from(bytes)) === room;
}
export function validHost(text) {
  if (!text || text.length > 288) throw new Error('bad host');
  const url = new URL(`https://${text}/`);
  const host = url.hostname, port = url.port ? Number(url.port) : 443;
  if (!host || !/^[a-z0-9._:-]+$/.test(host) ||
      !Number.isInteger(port) || port < 1 || port > 65535)
    throw new Error('bad host');
  return port === 443 ? host : `${host}:${port}`;
}
export function parseLink(href) {
  const url = new URL(href);
  if (url.search) throw new Error('query strings are not allowed');
  if (!['https:', 'http:', 'tompouce:'].includes(url.protocol))
    throw new Error('unsupported scheme');
  const host = url.hostname, port = url.port ? Number(url.port) :
    (url.protocol === 'https:' ? 443 : 80);
  if (!host || host.length > 255 || !/^[a-z0-9._:-]+$/.test(host) ||
      !Number.isInteger(port) || port < 1 || port > 65535)
    throw new Error('bad host');
  const match = /^\/(j|o)\/([^/]+)$/.exec(url.pathname);
  if (!match) throw new Error('expected /j/<room> or /o/<room>');
  if (!validRoom(match[2])) throw new Error('bad room id');
  const raw = decodeURIComponent(url.hash.slice(1));
  if (!raw || raw.length > MAX_FRAGMENT || raw.includes('#'))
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
        !/^[a-z2-7]{25}[aeimquy4]$/.test(params.get('n')))
      throw new Error('bad invite fields');
  }
  const authority = port === 443 ? host : `${host}:${port}`;
  return { host, port, room: match[2], kind, params, raw,
    path: `/${match[1]}/${match[2]}`, authority };
}
export function linkParts(authority, room, kind, fragment) {
  return `https://${authority}/${kind}/${room}#${fragment}`;
}
export async function fingerprintFromOpk(publicKey) {
  const digest = new Uint8Array(await crypto.subtle.digest('SHA-256',
    publicKey));
  return base32(digest.slice(0, 10));
}
export async function ownerFingerprint(link) {
  const o = link.params.get('o');
  if (o) return fingerprintFromOpk(decode64url(o));
  if (!crypto.subtle || !crypto.subtle.importKey) return null;
  try {
    const key = await crypto.subtle.importKey('raw',
      decode64url(link.params.get('s')),
      { name: 'Ed25519' }, true, ['sign', 'verify']);
    return fingerprintFromOpk(new Uint8Array(
      await crypto.subtle.exportKey('raw', key)));
  } catch (error) { return null; }
}
