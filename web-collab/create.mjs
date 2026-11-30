/* Create-room page (docs/multiplayer.md §6.4). Generates the owner seed
   locally, derives the Ed25519 public key with WebCrypto and builds the
   owner link. The director never sees the seed or the room key. */
import sodium from 'libsodium-wrappers-sumo';
import { linkParts, encode64url, validRoom,
  validHost, parseLink, fingerprintFromOpk } from './join-lib.mjs';

const host = document.getElementById('host');
const room = document.getElementById('room');
const status = document.getElementById('status');
const open = document.getElementById('open');
const details = document.getElementById('details');

function row(key, value) {
  const dt = document.createElement('dt');
  dt.textContent = key;
  const dd = document.createElement('dd');
  dd.textContent = value;
  details.append(dt, dd);
}
document.getElementById('create').addEventListener('click', async () => {
  details.replaceChildren();
  status.textContent = '';
  try {
    const authority = validHost(host.value);
    if (!validRoom(room.value)) throw new Error('bad room id');
    await sodium.ready;
    const seed = crypto.getRandomValues(new Uint8Array(32));
    const roomKey = crypto.getRandomValues(new Uint8Array(32));
    const opk = sodium.crypto_sign_seed_keypair(seed).publicKey;
    const url = linkParts(authority, room.value, 'o',
      `v=1&s=${encode64url(seed)}&k=${encode64url(roomKey)}&e=1`);
    const fingerprint = await fingerprintFromOpk(opk);
    row('Host', authority);
    row('Room', room.value);
    row('Owner', fingerprint);
    row('Status', 'local only; nothing uploaded');
    window.__create = { url, seed: encode64url(seed), fingerprint };
    open.hidden = false;
    open.href = `/j/owner${url.slice(url.indexOf('#'))}`;
    status.textContent = 'Owner link ready. Save it before closing this page.';
  } catch (error) {
    status.textContent = `Refused: ${error.message}`;
    window.__create = null;
  }
});
window.__createReady = true;