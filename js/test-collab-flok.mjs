/* Flok bridge protocol checks (docs/multiplayer.md §16.2). No network:
   the test simulates the /doc sync exchange and the /pubsub JSON framing
   against the same Yjs/y-protocols versions the C realm embeds. */
import assert from 'node:assert/strict';
import * as Y from 'yjs';
import * as syncProtocol from 'y-protocols/sync';
import * as encoding from 'lib0/encoding';
import * as decoding from 'lib0/decoding';
import collab, {
  flokSessionOK, flokDocIdOK, flokTargetOK, flokEvalTopic,
  flokEvalMessage, flokParseEval, flokSubscribe, flokPublishEval,
  flokParseServerMessage,
} from './collab.mjs';

const session = 'flok-test';
const topic = `session:${session}:target:strudel:eval`;
const bytes = (value) => value instanceof Uint8Array ? value : new Uint8Array(value);

assert.equal(flokSessionOK(session), true);
assert.equal(flokSessionOK('../escape'), false);
assert.equal(flokSessionOK(''), false);
assert.equal(flokDocIdOK('doc-1'), true);
assert.equal(flokDocIdOK('../doc'), false);
assert.equal(flokTargetOK('strudel'), true);
assert.equal(flokTargetOK('bad target'), false);
assert.equal(flokEvalTopic(session, 'strudel'), topic);

/* Simulate the Flok /doc server: read the client's sync step 1, reply
   with a step 2, then publish a targets/text update. */
const remote = new Y.Doc();
const step1 = collab.flokSyncStep1(session);
{
  const decoder = decoding.createDecoder(bytes(step1));
  assert.equal(decoding.readVarUint(decoder), 0);
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder, 0);
  syncProtocol.readSyncMessage(decoder, encoder, remote, null);
  assert.ok(encoding.length(encoder) > 1);
  assert.equal(collab.flokReadSync(session, encoding.toUint8Array(encoder)),
    null);
}
remote.getMap('targets').set('doc-1', 'strudel');
remote.getText('text:doc-1').insert(0, 'note(60)');
{
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder, 0);
  syncProtocol.writeUpdate(encoder, Y.encodeStateAsUpdate(remote));
  assert.equal(collab.flokReadSync(session, encoding.toUint8Array(encoder)),
    null);
}
assert.deepEqual(collab.flokTargets(session), { 'doc-1': 'strudel' });
assert.equal(collab.flokText(session, 'doc-1'), 'note(60)');

/* A local slot edit produces an update the bridge can publish back to
   the Flok doc. */
const update = collab.flokApplyLocal(session, 'doc-1', 0, 0, 's("bd") ');
Y.applyUpdate(remote, update);
assert.equal(remote.getText('text:doc-1').toString(), 's("bd") note(60)');
assert.equal(collab.flokText(session, 'doc-1'), 's("bd") note(60)');

/* A full snapshot restores the same session in a fresh process. */
{
  const restored = new Y.Doc();
  Y.applyUpdate(restored, collab.flokSnapshot(session));
  assert.equal(restored.getText('text:doc-1').toString(), 's("bd") note(60)');
  assert.equal(restored.getMap('targets').get('doc-1'), 'strudel');
}

/* /pubsub framing, through both the pure helpers and the __collab API. */
assert.equal(collab.flokEvalTopic(session, 'strudel'), topic);
assert.deepEqual(JSON.parse(collab.flokSubscribe(session, 'strudel')), {
  type: 'subscribe', payload: { topic },
});
assert.equal(JSON.parse(collab.flokPublishEval(session, 'strudel', 'doc-1',
  'note(60)', 'alice', 0, 4, 'web')).payload.topic, topic);
assert.deepEqual(JSON.parse(flokSubscribe(session, 'strudel')), {
  type: 'subscribe', payload: { topic },
});
const published = JSON.parse(flokPublishEval(session, 'strudel', 'doc-1',
  'note(60)', 'alice', 0, 4, 'web'));
assert.deepEqual(published, {
  type: 'publish', payload: { topic, msg: {
    docId: 'doc-1', body: 'note(60)', user: 'alice', mode: 'web',
    from: 0, to: 4,
  } },
});
assert.equal(flokEvalMessage(session, 'strudel', 'doc-1', 'note(60)',
  'alice', 0, 4, 'web').body, 'note(60)');
assert.equal(flokEvalMessage(session, 'strudel', 'doc-1', 'x'.repeat(
  256 * 1024 + 1), 'alice', 0, 4), null);
assert.equal(flokEvalMessage(session, 'strudel', 'doc-1', 'x', '', 0, 4),
  null);
assert.equal(flokEvalMessage(session, 'strudel', 'doc-1', 'x', 'alice',
  -1, 4), null);
const evalFields = { docId: 'doc-1', body: 'note(60)', user: 'alice',
  mode: 'web', from: 0, to: 4 };
assert.deepEqual(flokParseEval(session, topic, evalFields),
  { target: 'strudel', ...evalFields });
assert.equal(collab.flokParseEval(session, topic, evalFields).target,
  'strudel');
assert.equal(flokParseEval('other-session', topic, evalFields), null);
assert.equal(flokParseEval(session, topic,
  { ...evalFields, docId: '../doc' }), null);
assert.throws(() => flokSubscribe('../bad', 'strudel'));
assert.throws(() => flokPublishEval(session, 'strudel', '../doc', 'x',
  'alice', 0, 0));

const publish = flokParseServerMessage(JSON.stringify({
  type: 'publish',
  payload: { topic,
    message: { docId: 'doc-1', body: 'note(60)', user: 'alice',
      mode: 'web', from: 0, to: 4 },
    publisher: 'peer-1', fromMe: false },
}));
assert.equal(publish?.type, 'publish');
assert.equal(publish.message.docId, 'doc-1');
assert.equal(publish.fromMe, false);
assert.deepEqual(flokParseServerMessage(JSON.stringify({
  type: 'id', payload: { id: 'peer-1' },
})), { type: 'id', id: 'peer-1' });
assert.equal(flokParseServerMessage('{bad'), null);
assert.equal(flokParseServerMessage(JSON.stringify({
  type: 'publish',
  payload: { topic: 'other', message: { docId: 'doc-1' },
    publisher: 'peer-1', fromMe: false },
})), null);
assert.equal(flokParseServerMessage(JSON.stringify({
  type: 'publish',
  payload: { topic,
    message: { docId: 'doc-1', body: 'x'.repeat(300 * 1024 + 1) },
    publisher: 'peer-1', fromMe: false },
})), null);

collab.flokDrop(session);
assert.deepEqual(collab.flokTargets(session), {});
collab.flokDrop(session);
console.log('collab flok protocol ok');
