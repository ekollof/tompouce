/* Shared C/web link vectors: the browser-side parser must agree with the
   C codec on canonical links, decoded fields and owner fingerprints. */
import fs from 'node:fs';
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { parseLink, decode64url, fingerprintFromOpk } from '../web-collab/join-lib.mjs';
const require=createRequire(import.meta.url);
const sodium=require('../web-collab/node_modules/libsodium-wrappers-sumo');
await sodium.ready;
const file=new URL('../tests/fixtures/collab-link-vectors.json',import.meta.url);
const vectors=JSON.parse(fs.readFileSync(file,'utf8'));
assert.equal(vectors.version,1);
for (const item of vectors.links) {
  const link=parseLink(item.url);
  assert.equal(link.host,item.host,item.name);
  assert.equal(link.port,item.port,item.name);
  assert.equal(link.room,item.room,item.name);
  assert.equal(link.kind,item.kind,item.name);
  assert.equal(Number(link.params.get('e')),item.epoch,item.name);
  const roomKey=decode64url(link.params.get('k'));
  assert.equal(Buffer.from(roomKey).toString('hex'),item.room_key,item.name);
  if (item.kind==='invite') {
    const opk=decode64url(link.params.get('o'));
    assert.equal(Buffer.from(opk).toString('hex'),item.opk,item.name);
    assert.equal(Buffer.from(decode64url(link.params.get('i'))).toString('hex'),
      item.isk,item.name);
    const B32='abcdefghijklmnopqrstuvwxyz234567';
    const text=link.params.get('n');
    let value=0, bits=0;
    const id=[];
    for (const char of text) {
      value=(value<<5)|B32.indexOf(char);
      bits+=5;
      if (bits>=8) { bits-=8; id.push((value>>>bits)&255); }
    }
    assert.equal(Buffer.from(id).toString('hex'),item.invite_id,item.name);
    assert.equal(await fingerprintFromOpk(opk),item.fingerprint,item.name);
  } else {
    const seed=decode64url(link.params.get('s'));
    assert.equal(Buffer.from(seed).toString('hex'),item.owner_seed,item.name);
    const pair=sodium.crypto_sign_seed_keypair(seed);
    assert.equal(await fingerprintFromOpk(pair.publicKey),item.fingerprint,
      item.name);
  }
}
console.log(`shared link vectors ok (${vectors.links.length} links)`);
