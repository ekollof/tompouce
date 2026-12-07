/* Minimal Flok-compatible server/browser for tests/test_collab_flok.py.
   It implements the two Flok WebSocket endpoints the bridge uses:
     /doc/<session>  y-websocket sync for one Y.Doc
     /pubsub         Flok's JSON subscribe/publish protocol
   After the client syncs it seeds one target:"strudel" doc and publishes
   one eval. It succeeds when the client edits that doc and publishes its
   own eval back. Not a full flok-server; no UI, auth, awareness or
   persistence. */
import fs from 'node:fs';
import http from 'node:http';
import * as Y from '../js/node_modules/yjs/dist/yjs.mjs';
import * as syncProtocol from '../js/node_modules/y-protocols/sync.js';
import * as encoding from '../js/node_modules/lib0/encoding.js';
import * as decoding from '../js/node_modules/lib0/decoding.js';
import ws from '../js/node_modules/ws/index.js';

const { WebSocketServer, WebSocket } = ws;
const portFile = process.argv[2];
const resultFile = process.argv[3];
if (!portFile || !resultFile) {
  console.error('usage: flok_test_server.mjs PORT_FILE RESULT_FILE');
  process.exit(2);
}
const session = 'flok-bridge-test';
const topic = `session:${session}:target:strudel:eval`;
const doc = new Y.Doc();
const docConns = new Set();
let seeded = false;
let gotEdit = false;
let gotEval = false;
let finished = false;
let evalTimer;
const deadline = setTimeout(() => finish('timeout'), 20_000);

function finish(status) {
  if (finished) return;
  finished = true;
  clearTimeout(deadline);
  clearTimeout(evalTimer);
  try { fs.writeFileSync(resultFile,status); }
  catch (error) { console.error(error); }
  setTimeout(() => process.exit(status === 'ok' ? 0 : 1),100);
}
function sendSync(socket, encoder) {
  if (socket.readyState === WebSocket.OPEN)
    socket.send(encoding.toUint8Array(encoder));
}
function broadcast(update) {
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder,0);
  syncProtocol.writeUpdate(encoder,update);
  const frame = encoding.toUint8Array(encoder);
  for (const socket of docConns)
    if (socket.readyState === WebSocket.OPEN) socket.send(frame);
}
function checkEdit() {
  const text = doc.getText('text:doc-1').toString();
  if (text.includes('s("bd") note(60)')) gotEdit = true;
  maybeDone();
}
function maybeDone() {
  if (gotEdit && gotEval) finish('ok');
}
doc.on('update',(update) => {
  checkEdit();
  broadcast(update);
});
const server = http.createServer((request,response) => {
  response.writeHead(404,{'content-type':'text/plain'});
  response.end('not found');
});
const docWss = new WebSocketServer({ noServer: true });
const pubWss = new WebSocketServer({ noServer: true });
server.on('upgrade',(request,socket,head) => {
  const path = new URL(request.url,'http://localhost').pathname;
  if (path === `/doc/${session}`) {
    docWss.handleUpgrade(request,socket,head,(client) => {
      docConns.add(client);
      client.on('close',() => docConns.delete(client));
      const encoder = encoding.createEncoder();
      encoding.writeVarUint(encoder,0);
      syncProtocol.writeSyncStep1(encoder,doc);
      sendSync(client,encoder);
      client.on('message',(raw) => {
        const bytes = new Uint8Array(raw);
        const decoder = decoding.createDecoder(bytes);
        let type;
        try { type = decoding.readVarUint(decoder); }
        catch { return; }
        if (type !== 0) return;
        const reply = encoding.createEncoder();
        encoding.writeVarUint(reply,0);
        try { syncProtocol.readSyncMessage(decoder,reply,doc,null); }
        catch { return; }
        if (encoding.length(reply) > 1) sendSync(client,reply);
        checkEdit();
        if (!seeded) {
          seeded = true;
          setTimeout(() => {
            doc.transact(() => {
              doc.getMap('targets').set('doc-1','strudel');
              doc.getText('text:doc-1').insert(0,'note(60)');
            });
          },300);
        }
      });
    });
    return;
  }
  if (path === '/pubsub') {
    pubWss.handleUpgrade(request,socket,head,(client) => {
      client.send(JSON.stringify({type:'id',payload:{id:'server-peer'}}));
      client.on('message',(raw) => {
        let message;
        try { message = JSON.parse(raw.toString()); }
        catch { return; }
        if (message?.type === 'subscribe') {
          if (message.payload?.topic !== topic || evalTimer) return;
          evalTimer = setTimeout(() => {
            if (client.readyState !== WebSocket.OPEN) return;
            client.send(JSON.stringify({
              type:'publish',
              payload:{topic,
                message:{docId:'doc-1',body:'note(62)',user:'flok-user',
                  mode:'web',from:0,to:4},
                publisher:'server-peer',fromMe:false},
            }));
          },1200);
        } else if (message?.type === 'publish') {
          if (message.payload?.topic !== topic) return;
          if (message.payload?.msg?.body === 'note(64)') gotEval = true;
          maybeDone();
        }
      });
    });
    return;
  }
  socket.destroy();
});
server.listen(0,'127.0.0.1',() => {
  fs.writeFileSync(portFile,String(server.address().port));
});
process.on('SIGTERM',() => process.exit(0));
