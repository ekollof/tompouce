/* Owner console (docs/multiplayer.md §6.4). Reads the owner link from the
   fragment only. The seed never leaves the page: each API call includes a
   short-lived server challenge and an Ed25519 signature made with the
   owner key derived locally from that seed. */
import sodium from 'libsodium-wrappers-sumo';
import { base32, encode64url, decode64url, parseLink,
  fingerprintFromOpk, linkParts } from './join-lib.mjs';

const enc=new TextEncoder();
function add(key, value) {
  const dl=document.getElementById('details');
  const dt=document.createElement('dt'); dt.textContent=key;
  const dd=document.createElement('dd'); dd.textContent=value;
  dl.append(dt,dd);
}
function be(value, bytes) {
  const out=new Uint8Array(bytes);
  for (let k=bytes-1;k>=0;k--) { out[k]=value&255; value=Math.floor(value/256); }
  return out;
}
function message(kind, challenge, fields) {
  const domain=enc.encode(kind);
  const room=enc.encode(fields.room);
  if (room.length!==26) throw new Error('bad room id');
  if (kind==='tpc-web-invite-v1') {
    const id=enc.encode(fields.id);
    if (id.length!==26) throw new Error('bad invite id');
    const out=new Uint8Array(16+32+26+26+32+1+8+4+2);
    out.set(domain,0); out.set(challenge,16); out.set(room,48);
    out.set(id,74); out.set(decode64url(fields.ipk),100);
    out[132]=fields.role;
    out.set(be(fields.ttl_s,8),133);
    out.set(be(fields.max_uses,4),141);
    out.set(be(fields.epoch,2),145);
    return out;
  }
  if (kind==='tpc-web-revoke-v1') {
    const out=new Uint8Array(16+32+26+26);
    out.set(domain,0); out.set(challenge,16); out.set(room,48);
    out.set(enc.encode(fields.id),74);
    return out;
  }
  const out=new Uint8Array(16+32+26+1);
  out.set(domain,0); out.set(challenge,16); out.set(room,48);
  out[74]=fields.locked?1:0;
  return out;
}
async function call(path, kind, fields, pair, room) {
  const reply=await fetch(`/v1/owner-challenge?room=${encodeURIComponent(room)}`);
  if (!reply.ok) throw new Error('challenge unavailable');
  const {challenge}=await reply.json();
  const nonce=decode64url(challenge);
  if (nonce.length!==32) throw new Error('bad challenge');
  const body={...fields, room, challenge};
  body.sig=encode64url(sodium.crypto_sign_detached(
    message(kind,nonce,body),pair.privateKey));
  const result=await fetch(path,{method:'POST',
    headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
  if (!result.ok) throw new Error('owner action refused');
  return result.json();
}
async function render() {
  const status=document.getElementById('invite-status');
  let owner;
  try {
    owner=parseLink(location.href);
    if (owner.kind!=='owner') throw new Error('owner link required');
  } catch (error) {
    status.textContent=`Refused: ${error.message}`;
    return;
  }
  await sodium.ready;
  const seed=decode64url(owner.params.get('s'));
  const pair=sodium.crypto_sign_seed_keypair(seed);
  const fingerprint=await fingerprintFromOpk(pair.publicKey);
  add('Host',owner.authority);
  add('Room',owner.room);
  add('Owner',fingerprint ?? 'unavailable in this browser');
  const epoch=Number(owner.params.get('e'));
  window.__owner={room:owner.room,host:owner.authority,fingerprint,epoch};
  for (const id of ['invite','revoke','lock'])
    document.getElementById(id).disabled=false;
  document.getElementById('invite').addEventListener('click',async () => {
    try {
      const inviteSeed=crypto.getRandomValues(new Uint8Array(32));
      const invitePair=sodium.crypto_sign_seed_keypair(inviteSeed);
      const id=base32(crypto.getRandomValues(new Uint8Array(16)));
      await call('/v1/invites','tpc-web-invite-v1',{
        id, ipk:encode64url(invitePair.publicKey), role:1,
        ttl_s:86400, max_uses:1, epoch},pair,owner.room);
      const url=linkParts(owner.authority,owner.room,'j',
        `v=1&o=${encode64url(invitePair.publicKey)}&n=${id}`+
        `&i=${encode64url(invitePair.privateKey)}`+
        `&k=${owner.params.get('k')}&e=${epoch}`);
      window.__owner.invite={id,url,
        fingerprint:await fingerprintFromOpk(invitePair.publicKey)};
      status.textContent=`Invite ${id} created (copied to clipboard).`;
      try { await navigator.clipboard.writeText(url); } catch (error) { /* optional */ }
    } catch (error) { status.textContent=`Refused: ${error.message}`; }
  });
  document.getElementById('revoke').addEventListener('click',async () => {
    try {
      const id=window.__owner.invite?.id;
      if (!id) throw new Error('create an invite first');
      await call(`/v1/invites/${id}/revoke`,'tpc-web-revoke-v1',{id},
        pair,owner.room);
      window.__owner.revoked=id;
      status.textContent=`Invite ${id} revoked.`;
    } catch (error) { status.textContent=`Refused: ${error.message}`; }
  });
  document.getElementById('lock').addEventListener('click',async () => {
    try {
      const locked=!window.__owner.locked;
      await call(`/v1/rooms/${owner.room}/lock`,'tpc-web-lock-v1',
        {locked},pair,owner.room);
      window.__owner.locked=locked;
      status.textContent=locked?'Room locked.':'Room unlocked.';
    } catch (error) { status.textContent=`Refused: ${error.message}`; }
  });
  window.__ownerReady=true;
}
render();
