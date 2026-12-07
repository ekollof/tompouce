/* Join-with-code landing page (§14.4, §6.4). The director only serves a
   passphrase-wrapped blob and public KDF parameters; unwrapping and Ed25519
   derivation happen here, so no secret is sent to the server. */
import sodium from 'libsodium-wrappers-sumo';
import { base32, encode64url, decode64url, parseLink,
  fingerprintFromOpk } from './join-lib.mjs';

const MEM_MIN=16*1024*1024, MEM_MAX=512*1024*1024;
function bytes(text) { return new TextEncoder().encode(text); }
function add(key, value) {
  const dl=document.getElementById('code-details');
  const dt=document.createElement('dt'); dt.textContent=key;
  const dd=document.createElement('dd'); dd.textContent=value;
  dl.append(dt,dd);
}
async function unwrap(code, passphrase, reply) {
  const kdf=reply?.kdf;
  if (!kdf || kdf.alg!=='argon2id13' || !kdf.salt || !reply.w ||
      !Number.isInteger(kdf.memlimit) || !Number.isInteger(kdf.ops) ||
      kdf.memlimit<MEM_MIN || kdf.memlimit>MEM_MAX ||
      kdf.ops<1 || kdf.ops>10)
    throw new Error('missing KDF fields');
  const salt=decode64url(kdf.salt);
  const wrapped=decode64url(reply.w);
  const v2=wrapped.length===171;
  if (salt.length!==16 || (v2 ?
      (kdf.memlimit!==128*1024*1024 || kdf.ops!==3) :
      (wrapped.length!==155 || !/^[a-z2-7]{25}[aeimquy4]$/.test(reply.room))))
    throw new Error('bad wrapped invite');
  const key=sodium.crypto_pwhash(32,bytes(passphrase),salt,kdf.ops,
    kdf.memlimit,sodium.crypto_pwhash_ALG_ARGON2ID13);
  const ad=bytes(v2 ? `tpc-code-v2${code}` : `tpc-code-v1${reply.room}${code}`);
  let payload;
  try {
    payload=sodium.crypto_aead_xchacha20poly1305_ietf_decrypt(null,
      wrapped.subarray(24),ad,wrapped.subarray(0,24),key);
  } finally {
    sodium.memzero(key);
  }
  if (!payload || payload.length!==(v2?131:115) || payload[0]!==(v2?2:1))
    throw new Error('wrong passphrase or damaged invite');
  const room=v2 ? base32(payload.subarray(115,131)) : reply.room;
  const opk=payload.subarray(1,33);
  const inviteId=base32(payload.subarray(33,49));
  const seed=payload.subarray(49,81);
  const roomKey=payload.subarray(81,113);
  const epoch=(payload[113]<<8)|payload[114];
  const pair=sodium.crypto_sign_seed_keypair(seed);
  const fragment=`v=1&o=${encode64url(opk)}&n=${inviteId}`+
    `&i=${encode64url(pair.privateKey)}&k=${encode64url(roomKey)}`+
    `&e=${epoch}`;
  const url=`https://${location.host}/j/${room}#${fragment}`;
  const link=parseLink(url);
  return { room, fingerprint: await fingerprintFromOpk(opk),
    nativeLink:`tompouce://join/${location.host}${link.path}#${fragment}` };
}
async function render() {
  const status=document.getElementById('code-status');
  const button=document.getElementById('redeem');
  if (!button) return;
  await sodium.ready;
  button.disabled=false;
  window.__codeReady=true;
  button.addEventListener('click',async () => {
    status.textContent='';
    document.getElementById('code-details').replaceChildren();
    const code=document.getElementById('code').value.trim();
    const passphrase=document.getElementById('passphrase').value
      .trim().replace(/-/g,'');
    if (!/^[A-HJ-NP-Z2-9]{4}-[A-HJ-NP-Z2-9]{4}-[A-HJ-NP-Z2-9]{4}$/.test(code)) {
      status.textContent='Refused: bad join code';
      return;
    }
    if (passphrase.length<16) {
      status.textContent='Refused: bad passphrase';
      return;
    }
    try {
      const reply=await fetch(`/v1/codes/${code}`,{headers:{Accept:'application/json'}});
      if (!reply.ok) throw new Error('code lookup failed');
      const result=await unwrap(code,passphrase,await reply.json());
      add('Host',location.host);
      add('Room',result.room);
      add('Owner',result.fingerprint);
      window.__code=result;
      status.textContent='Code redeemed locally; nothing was uploaded.';
    } catch (error) {
      status.textContent=`Refused: ${error.message}`;
      window.__code=null;
    }
  });
}
render();
