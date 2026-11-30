/* Owner console (docs/multiplayer.md §6.4). Reads the owner link from the
   fragment only: no secret reaches the server. Invites are minted locally;
   revoke and lock are copyable /collab commands for the native client. */
import sodium from 'libsodium-wrappers-sumo';
import { base32, encode64url, decode64url, parseLink,
  fingerprintFromOpk, linkParts } from './join-lib.mjs';

function add(key, value) {
  const dl = document.getElementById('details');
  const dt = document.createElement('dt');
  dt.textContent = key;
  const dd = document.createElement('dd');
  dd.textContent = value;
  dl.append(dt, dd);
}
async function copy(text, status) {
  try { await navigator.clipboard.writeText(text); status.textContent = 'Copied.'; }
  catch (error) { status.textContent = 'Copy failed; select the text manually.'; }
}
async function render() {
  const status = document.getElementById('invite-status');
  let owner;
  try {
    owner = parseLink(location.href);
    if (owner.kind !== 'owner') throw new Error('owner link required');
  } catch (error) {
    status.textContent = `Refused: ${error.message}`;
    return;
  }
  await sodium.ready;
  const ownerPk = sodium.crypto_sign_seed_keypair(
    decode64url(owner.params.get('s'))).publicKey;
  const fingerprint = await fingerprintFromOpk(ownerPk);
  add('Host', owner.authority);
  add('Room', owner.room);
  add('Owner', fingerprint ?? 'unavailable in this browser');
  const epoch = Number(owner.params.get('e'));
  document.getElementById('invite').disabled = false;
  document.getElementById('revoke').disabled = false;
  document.getElementById('lock').disabled = false;
  window.__owner = { room: owner.room, host: owner.authority, fingerprint,
    epoch };
  document.getElementById('invite').addEventListener('click', async () => {
    try {
      const seed = crypto.getRandomValues(new Uint8Array(32));
      const pair = sodium.crypto_sign_seed_keypair(seed);
      const pk = pair.publicKey;
      const secret = pair.privateKey;
      const id = base32(crypto.getRandomValues(new Uint8Array(16)));
      const url = linkParts(owner.authority, owner.room, 'j',
        `v=1&o=${encode64url(pk)}&n=${id}&i=${encode64url(secret)}` +
        `&k=${owner.params.get('k')}&e=${epoch}`);
      window.__owner.invite = { url, id,
        fingerprint: await fingerprintFromOpk(pk) };
      status.textContent = `Invite ${id} ready (copied to clipboard).`;
      await copy(url, status);
    } catch (error) {
      status.textContent = `Refused: ${error.message}`;
    }
  });
  document.getElementById('revoke').addEventListener('click', async () => {
    const id = window.__owner.invite?.id ?? '<invite-id>';
    await copy(`/collab invite revoke ${id}`, status);
  });
  document.getElementById('lock').addEventListener('click', async () => {
    await copy('/collab lock', status);
  });
}
render();
window.__ownerReady = true;
