/* Browser-side Flok peer for the real flok-server acceptance. Connects to
   the same /doc/<session> and /pubsub endpoints as a Flok browser, seeds
   one strudel document and eval, then checks that the C bridge edits the
   document and publishes an eval back. */
import fs from 'node:fs';
import * as Y from '../js/node_modules/yjs/dist/yjs.mjs';
import * as syncProtocol from '../js/node_modules/y-protocols/sync.js';
import * as encoding from '../js/node_modules/lib0/encoding.js';
import * as decoding from '../js/node_modules/lib0/decoding.js';
import ws from '../js/node_modules/ws/index.js';

const { WebSocket } = ws;
const base = process.argv[2];
const readyFile = process.argv[3];
const resultFile = process.argv[4];
if (!base || !readyFile || !resultFile) {
  console.error('usage: flok_browser_peer.mjs WS_BASE READY RESULT');
  process.exit(2);
}
const session = 'flok-bridge-test';
const topic = `session:${session}:target:strudel:eval`;
const evalDelay = Number(process.env.FLOK_PEER_EVAL_DELAY_MS ?? 2500);
const removeFile = process.env.FLOK_PEER_REMOVE_FILE;
const doc = new Y.Doc();
const docSocket = new WebSocket(`${base}/doc/${session}`);
docSocket.binaryType = 'arraybuffer';
const pubSocket = new WebSocket(`${base}/pubsub`);
let docSeeded = false;
let pubReady = false;
let gotEdit = false;
let gotEval = false;
let finished = false;
let publishTimer;
const deadline = setTimeout(() => finish('timeout'), 25_000);

if (removeFile) {
  const timer = setInterval(() => {
    if (!docSeeded || !fs.existsSync(removeFile)) return;
    clearInterval(timer);
    doc.getMap('targets').clear();
  }, 50);
  timer.unref();
}

function finish(status) {
  if (finished) return;
  finished = true;
  clearTimeout(deadline);
  clearTimeout(publishTimer);
  try { fs.writeFileSync(resultFile,status); }
  catch (error) { console.error(error); }
  setTimeout(() => process.exit(status === 'ok' ? 0 : 1),100);
}
function ready() {
  if (!docSeeded || !pubReady || fs.existsSync(readyFile)) return;
  fs.writeFileSync(readyFile,'ok');
  publishTimer = setTimeout(() => {
    if (pubSocket.readyState !== WebSocket.OPEN) return;
    pubSocket.send(JSON.stringify({type:'publish',payload:{topic,msg:{
      docId:'doc-1',body:'note(62)',user:'flok-user',mode:'web',
      from:0,to:4,
    }}}));
  },evalDelay);
}
function sendBinary(socket, encoder) {
  if (socket.readyState === WebSocket.OPEN)
    socket.send(encoding.toUint8Array(encoder));
}
function sendUpdate(update) {
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder,0);
  syncProtocol.writeUpdate(encoder,update);
  sendBinary(docSocket,encoder);
}
function checkEdit() {
  const text = doc.getText('text:doc-1').toString();
  if (text.includes('s("bd") note(60)')) gotEdit = true;
  if (gotEdit && gotEval) finish('ok');
}
doc.on('update',(update,origin) => {
  if (origin !== 'remote') sendUpdate(update);
  checkEdit();
});
docSocket.on('open',() => {
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder,0);
  syncProtocol.writeSyncStep1(encoder,doc);
  sendBinary(docSocket,encoder);
  setTimeout(() => {
    doc.transact(() => {
      doc.getMap('targets').set('doc-1','strudel');
      doc.getText('text:doc-1').insert(0,'note(60)');
      if (process.env.FLOK_PEER_LOCAL_IMPORT === '1') {
        doc.getMap('targets').set('doc-2','strudel');
        doc.getText('text:doc-2').insert(0,
          "import { x } from 'local:evil.js'\nnote(62)");
      }
    });
    docSeeded = true;
    ready();
  },300);
});
docSocket.on('message',(raw) => {
  const bytes = new Uint8Array(raw);
  const decoder = decoding.createDecoder(bytes);
  let type;
  try { type = decoding.readVarUint(decoder); }
  catch { return; }
  if (type !== 0) return;
  const reply = encoding.createEncoder();
  encoding.writeVarUint(reply,0);
  try { syncProtocol.readSyncMessage(decoder,reply,doc,'remote'); }
  catch { return; }
  if (encoding.length(reply) > 1) sendBinary(docSocket,reply);
  checkEdit();
});
pubSocket.on('open',() => {
  pubSocket.send(JSON.stringify({type:'subscribe',payload:{topic}}));
  pubReady = true;
  ready();
});
pubSocket.on('message',(raw) => {
  let message;
  try { message = JSON.parse(raw.toString()); }
  catch { return; }
  if (message?.type !== 'publish' || message.payload?.topic !== topic)
    return;
  if (!message.payload.fromMe && message.payload.message?.body === 'note(64)')
    gotEval = true;
  if (gotEdit && gotEval) finish('ok');
});
docSocket.on('error',(error) => console.error('doc socket',error));
pubSocket.on('error',(error) => console.error('pubsub socket',error));
process.on('SIGTERM',() => process.exit(0));
