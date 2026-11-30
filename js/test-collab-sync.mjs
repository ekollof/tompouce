/* Jam Mode shared-document scenario (docs/multiplayer.md §9, §10.4).
 *
 * Runs against globalThis.__collab (js/dist/collab.js loaded first) under
 * node, qjs, or the test_collab_doc C harness (vendored QuickJS). No
 * imports, no test framework: throws on the first mismatch.
 */
(function () {
  'use strict';
  const C = globalThis.__collab;
  if (!C) throw new Error('__collab missing: load dist/collab.js first');

  function assert(cond, what) {
    if (!cond) throw new Error('collab sync FAILED: ' + what);
  }
  function bytesEqual(a, b) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
    return true;
  }
  function throws(fn, pattern, what) {
    try { fn(); }
    catch (error) {
      if (pattern.test(String(error?.message || error))) return;
      throw error;
    }
    throw new Error('collab sync FAILED: ' + what + ' (did not throw)');
  }
  function assertText(id, want, what) {
    const got = C.text(id);
    if (got !== want) {
      throw new Error('collab sync FAILED: ' + what +
        ' want=' + JSON.stringify(want) + ' got=' + JSON.stringify(got));
    }
  }

  /* 1. Basic typing replication: local edit -> update -> remote apply. */
  C.create('a');
  C.create('b');
  const u1 = C.applyLocal('a', 0, 0, 'hello ');
  assert(u1 instanceof Uint8Array && u1.length > 0, 'applyLocal returns update bytes');
  const d1 = C.applyRemote('b', u1);
  assert(Array.isArray(d1) && d1.length === 1, 'remote apply yields one delta batch');
  assertText('b', 'hello ', 'replica follows local insert');
  assertText('a', 'hello ', 'local text readable');

  /* 2. Concurrent edits on both sides converge after exchange. */
  const ua = C.applyLocal('a', 6, 6, 'alice');
  const ub = C.applyLocal('b', 0, 0, 'bob:');
  C.applyRemote('a', ub);
  C.applyRemote('b', ua);
  assertText('a', C.text('b'), 'concurrent edits converge');
  assert(C.text('a').indexOf('alice') >= 0 && C.text('a').indexOf('bob:') >= 0,
    'both inserts survive');

  /* 3. Multi-byte text in UTF-16 units (§9.5): emoji is 2 units. */
  C.create('u');
  C.create('v');
  const ins = C.applyLocal('u', 0, 0, 'a\ud83d\ude00b ing');
  C.applyRemote('v', ins);
  assertText('v', 'a\ud83d\ude00b ing', 'emoji round-trips');
  // Replace just the emoji (units 1..3) with 'o'.
  const rep = C.applyLocal('u', 1, 3, 'o');
  const dv = C.applyRemote('v', rep);
  assertText('v', 'aob ing', 'utf-16 ranged replace converges');
  assert(dv.length === 1 &&
    dv[0].some((op) => op.delete === 2) &&
    dv[0].some((op) => op.insert === 'o'),
    'remote delta describes the replace');

  /* 4. kind=4 primitive (§10.4 step 2): diff against a state vector. */
  C.create('x');
  C.create('y');
  C.applyRemote('y', C.applyLocal('x', 0, 0, 'shared base'));
  // y goes offline: x advances twice.
  C.applyLocal('x', 11, 11, ' one');
  C.applyLocal('x', 15, 15, ' two');
  const svY = C.stateVector('y');
  assert(svY instanceof Uint8Array && svY.length > 0, 'state vector bytes');
  const missing = C.diff('x', svY);
  assert(missing instanceof Uint8Array && missing.length > 0, 'diff is non-empty');
  C.applyRemote('y', missing);
  assertText('y', C.text('x'), 'reconnect diff heals the replica');
  // No-op diff once converged: Yjs encodes an empty update in 2 bytes;
  // check semantically (applying changes nothing, vector is stable).
  const noop = C.diff('x', C.stateVector('y'));
  assert(noop instanceof Uint8Array, 'diff returns bytes');
  const textBefore = C.text('y');
  const svBefore = C.stateVector('y');
  C.applyRemote('y', noop);
  assertText('y', textBefore, 'empty diff is a no-op');
  assert(bytesEqual(C.stateVector('y'), svBefore), 'vector stable');

  /* 4b. svOfUpdate + mergeUpdates path (replay merge before diffing). */
  C.create('m');
  const m1 = C.applyLocal('x', 0, 0, '!');
  const m2 = C.applyLocal('x', 0, 0, '?');
  const merged = C.mergeUpdates([m1, m2]);
  const svM = C.svOfUpdate(merged);
  assert(svM instanceof Uint8Array && svM.length > 0, 'replay state vector');
  const backfill = C.diff('x', svM);
  C.applyRemote('m', backfill);
  C.applyRemote('m', merged);
  assertText('m', C.text('x'), 'merge+diff reconstructs state');

  /* 5. Snapshot restore on a fresh doc. */
  const snap = C.snapshot('x');
  assert(snap instanceof Uint8Array && snap.length > 0, 'snapshot bytes');
  C.create('s');
  C.applyRemote('s', snap);
  assertText('s', C.text('x'), 'snapshot restores text');
  C.applyRemote('s', C.diff('x', C.stateVector('s')));
  assertText('s', C.text('x'), 'snapshot is complete');

  /* 6. Undo/redo round-trip. */
  C.create('z');
  C.applyLocal('z', 0, 0, 'abc');
  const undoUpdate = C.undo('z');
  assert(undoUpdate instanceof Uint8Array, 'undo yields an update');
  assertText('z', '', 'undo removes the insert');
  const redoUpdate = C.redo('z');
  assert(redoUpdate instanceof Uint8Array, 'redo yields an update');
  assertText('z', 'abc', 'redo restores the insert');
  // Undo of nothing is null, not an error.
  C.create('e');
  assert(C.undo('e') === null, 'empty undo is null');

  /* 7. Awareness presence. */
  C.create('p');
  C.create('q');
  const st = { cursor: [3, 5], name: 'ann', color: '#f0f' };
  const aup = C.awarenessSet('p', st);
  assert(aup instanceof Uint8Array && aup.length > 0, 'awareness update bytes');
  const changes = C.awarenessApply('q', aup);
  assert(changes.added.length === 1, 'awareness reports the newcomer');
  const self = String(C.awarenessClient('q'));
  const states = C.awarenessStates('q');
  const remotes = Object.keys(states).filter((k) => k !== self);
  assert(remotes.length === 1, 'one remote presence state');
  assert(states[remotes[0]].name === 'ann' &&
    states[remotes[0]].cursor[0] === 3, 'presence payload survives');
  C.awarenessSet('p', null);
  const aup2 = C.awarenessSet('p', { cursor: [0, 0], name: 'ann', color: '#f0f' });
  C.awarenessApply('q', aup2);
  const remotes2 = Object.keys(C.awarenessStates('q')).filter((k) => k !== self);
  assert(remotes2.length === 1 && C.awarenessStates('q')[remotes2[0]].cursor[0] === 0,
    'presence refreshes');
  const annClient = C.awarenessClient('p');
  const checked = C.awarenessApplyChecked('q', aup2, null);
  assert(checked.client === annClient && checked.active, 'checked presence accepts first sighting');
  assert(C.awarenessApplyChecked('q', aup2, annClient).client === annClient,
    'checked presence binds full-width author');
  throws(() => C.awarenessApplyChecked('q', aup2, annClient + 1),
    /awareness author mismatch/, 'checked presence rejects another client');
  const trailing = new Uint8Array(aup2.length + 1);
  trailing.set(aup2);
  throws(() => C.awarenessApplyChecked('q', trailing, annClient),
    /awareness trailing bytes/, 'checked presence rejects trailing bytes');
  throws(() => C.awarenessApplyChecked('q', aup2, -1),
    /awareness expected client/, 'checked presence rejects signed sentinel');
  function awarenessUpdate(records) {
    const out = [];
    const uint = (value) => {
      do {
        let byte = value & 0x7f;
        value = Math.floor(value / 128);
        if (value) byte |= 0x80;
        out.push(byte);
      } while (value);
    };
    uint(records.length);
    for (const [clientID, state] of records) {
      const text = JSON.stringify(state);
      uint(clientID); uint(1); uint(text.length);
      for (let i = 0; i < text.length; i++) out.push(text.charCodeAt(i));
    }
    return new Uint8Array(out);
  }
  const wideClient = 0xfedcba98;
  const wideUpdate = awarenessUpdate([[wideClient, { name: 'wide' }]]);
  assert(C.awarenessApplyChecked('q', wideUpdate, null).client === wideClient,
    'checked presence accepts a u32 client above INT32_MAX');
  throws(() => C.awarenessApplyChecked('q', wideUpdate, wideClient - 1),
    /awareness author mismatch/, 'checked presence rejects high-id mismatch');
  const beforeWide = JSON.stringify(C.awarenessStates('q'));
  const multiUpdate = awarenessUpdate([
    [wideClient, { name: 'changed' }], [wideClient + 1, { name: 'other' }],
  ]);
  throws(() => C.awarenessApplyChecked('q', multiUpdate, null),
    /one awareness record required/, 'checked presence requires exactly one record');
  assert(JSON.stringify(C.awarenessStates('q')) === beforeWide,
    'multi-record rejection does not mutate presence');
  const invalidState = awarenessUpdate([[wideClient + 2, { bad: 1 }]]);
  throws(() => C.awarenessApplyChecked('q', invalidState, null),
    /awareness state schema/, 'checked presence rejects unknown state fields');
  assert(JSON.stringify(C.awarenessStates('q')) === beforeWide,
    'schema rejection does not mutate presence');
  const tooMany = awarenessUpdate(Array.from({ length: 65 },
    (_, i) => [wideClient + i, { name: 'n' + i }]));
  throws(() => C.awarenessApplyChecked('q', tooMany, null),
    /awareness record count/, 'checked presence bounds record count');
  const tooWide = awarenessUpdate([[0x100000000, { name: 'wide' }]]);
  throws(() => C.awarenessApplyChecked('q', tooWide, null),
    /awareness record bounds/, 'checked presence bounds client id');
  const localUpdate = awarenessUpdate([[C.awarenessClient('q'), { name: 'self' }]]);
  throws(() => C.awarenessApplyChecked('q', localUpdate, null),
    /remote local awareness/, 'checked presence rejects local client injection');
  assert(JSON.stringify(C.awarenessStates('q')) === beforeWide,
    'rejected presence never mutates state');
  C.create(0xffff);
  C.awarenessSet(0xffff, { nick: 'room', color: 3, slot: 0 });
  assert(Object.values(C.awarenessStates(0xffff)).some((s) => s.nick === 'room'),
    'room-wide awareness doc');
  C.create(0xffff);
  assert(!Object.values(C.awarenessStates(0xffff)).some((s) => s.nick === 'room'),
    'room-wide awareness reset');

  /* 8. Slot lifecycle. */
  C.open('a');
  C.drop('a');
  assert(C.text('a') === '', 'dropped slot reads empty');
  C.applyLocal('a', 0, 0, 'fresh');
  assertText('a', 'fresh', 'dropped slot restarts clean');

  globalThis.__collabTestResult = 'collab sync ok';
  if (typeof console !== 'undefined' && console.log) console.log(globalThis.__collabTestResult);
  return globalThis.__collabTestResult;
})();
