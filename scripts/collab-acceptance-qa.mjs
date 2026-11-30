/* M6 acceptance: a disposable Chromium opens a canonical Jam invite
   through a recording proxy in front of a real director. The proxy and
   director log are inspected for fragment secrets; the page must still
   show the non-secret consent summary and native hand-off. */
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { BrowserClient } from './browser-client.mjs';

const ROOT=path.resolve('.');
const vectors=JSON.parse(fs.readFileSync(
  path.join(ROOT,'tests/fixtures/collab-link-vectors.json'),'utf8'));
const invite=vectors.links.find((item)=>item.name==='invite');
assert.ok(invite);
const fragment=invite.url.slice(invite.url.indexOf('#')+1);
const secretKeys=new Set(['o','n','i','k']);
const secrets=fragment.split('&').filter((item)=>
  secretKeys.has(item.split('=')[0])).map((item)=>item.split('=')[1]);
const room=invite.room;
const freePort=()=>new Promise((resolve,reject)=>{
  const probe=http.createServer();
  probe.on('error',reject);
  probe.listen(0,'127.0.0.1',()=>{
    const port=probe.address().port;
    probe.close(()=>resolve(port));
  });
});
const directorPort=await freePort();
const director=spawn(process.env.TOMPOUCE_DIRECTOR_BIN ??
  'build/tompouce-director',['--listen',`127.0.0.1:${directorPort}`],
  {stdio:['ignore','ignore','pipe']});
let directorLog='';
director.stderr.on('data',(chunk)=>{directorLog+=chunk;});
let ready=false;
for (let i=0;i<60 && !ready;i++) {
  await new Promise((resolve)=>setTimeout(resolve,100));
  try {
    const reply=await fetch(`http://127.0.0.1:${directorPort}/j/${room}`);
    ready=reply.status===200;
  } catch (error) { /* not listening yet */ }
}
assert.ok(ready,'director web route ready');
const traffic=[];
const proxy=http.createServer((request,response)=>{
  traffic.push({url:request.url,headers:{...request.headers}});
  const forwarded=http.request({host:'127.0.0.1',port:directorPort,
    method:request.method,path:request.url,headers:request.headers},
    (reply)=>{
      response.writeHead(reply.statusCode,reply.headers);
      reply.pipe(response);
    });
  forwarded.on('error',()=>{
    if (!response.headersSent) response.writeHead(502);
    response.end();
  });
  request.pipe(forwarded);
});
await new Promise((resolve)=>proxy.listen(0,'127.0.0.1',resolve));
const browser=await BrowserClient.create();
try {
  await browser.page(`http://127.0.0.1:${proxy.address().port}/j/${room}#${fragment}`);
  await browser.until('Boolean(window.__join)');
  const seen=await browser.evaluate(`({host: window.__join.host,
    room: window.__join.room, fingerprint: window.__join.fingerprint,
    nativeLink: window.__join.nativeLink})`);
  assert.equal(seen.room,room);
  assert.equal(seen.fingerprint,invite.fingerprint);
  assert.match(seen.nativeLink,/^tompouce:\/\/join\//);
  assert.deepEqual(browser.exceptions,[]);
  assert.ok(traffic.length>0,'proxy recorded requests');
  for (const entry of traffic) {
    assert.ok(!entry.url.includes('#'),'fragment never sent');
    for (const secret of secrets) {
      assert.ok(!entry.url.includes(secret),'secret in request path');
      assert.ok(!JSON.stringify(entry.headers).includes(secret),
        'secret in request headers');
    }
  }
  for (const secret of secrets)
    assert.ok(!directorLog.includes(secret),'secret in director log');
  console.log(`collab acceptance ok (${traffic.length} requests, no fragment traffic)`);
} finally {
  await browser.close();
  await new Promise((resolve)=>proxy.close(resolve));
  director.kill('SIGTERM');
  await new Promise((resolve)=>director.on('close',resolve));
}
