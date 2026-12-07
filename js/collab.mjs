/* Tompouce Jam Mode shared-document wrapper (docs/multiplayer.md §9).
 *
 * One Y.Doc per slot id, hosted in QuickJS. Offsets are UTF-16 units
 * (native JS string units), matching §9.5; byte<->UTF-16 conversion lives
 * on the C side (collab_doc.c). Updates cross the boundary as Uint8Array
 * (Yjs update v1); awareness updates likewise. Nothing here touches the
 * network, the scheduler or the audio callback.
 *
 * QuickJS prelude (see the esbuild banner in build.mjs): the bundle runs
 * where `crypto.getRandomValues` (client ids only, never key material)
 * and `setInterval` (y-protocols presence housekeeping) may not exist.
 * The shim fakes randomness from Math.random and makes timers inert
 * no-ops, so remote states never age out on their own — the host must
 * drop ghosts explicitly (remove on leave/kick) until collab_doc.c
 * pumps a timer source on the collab thread.
 */
import * as Y from 'yjs';
import * as awareness from 'y-protocols/awareness';
import * as syncProtocol from 'y-protocols/sync';
import * as decoding from 'lib0/decoding';
import * as encoding from 'lib0/encoding';
import { TextEncoder } from './text-encoding.mjs';

const TEXT_KEY = 't';
const AWARENESS_SLOT = 0xffff;
const AWARENESS_STATE_MAX = 16 * 1024;
const utf8 = new TextEncoder();
const docs = new Map();
const undos = new Map();
const aware = new Map();
const deltas = new Map();

function docFor(id, create) {
  let entry = docs.get(id);
  if (!entry && create) {
    const doc = new Y.Doc();
    if (id === AWARENESS_SLOT) {
      entry = { doc };
      aware.set(id, new awareness.Awareness(doc));
    } else {
      const text = doc.getText(TEXT_KEY);
      const pending = [];
      text.observe((event) => {
        pending.push(event.delta);
      });
      entry = { doc, text, pending };
      undos.set(id, new Y.UndoManager(text, { captureTimeout: 0 }));
      aware.set(id, new awareness.Awareness(doc));
      deltas.set(id, pending);
    }
    docs.set(id, entry);
  }
  return entry || null;
}

function dropDoc(id) {
  const entry = docs.get(id);
  if (entry) {
    undos.get(id)?.destroy();
    entry.doc.destroy();
  }
  docs.delete(id);
  undos.delete(id);
  aware.delete(id);
  deltas.delete(id);
}

function boundedJSON(value) {
  const stack = [{ value, depth: 1 }];
  let nodes = 0;
  while (stack.length) {
    const item = stack.pop();
    if (++nodes > 256 || item.depth > 8) return false;
    if (!item.value || typeof item.value !== 'object') continue;
    const children = Array.isArray(item.value) ? item.value : Object.values(item.value);
    for (const child of children) stack.push({ value: child, depth: item.depth + 1 });
  }
  return true;
}

/* --- Flok bridge protocol (docs/multiplayer.md §16.2) -----------------
 * Flok keeps one Y.Doc per session: Y.Map("targets") maps docId to a
 * target name and Y.Text("text:<docId>") holds each document. This layer
 * only validates and maps bytes/JSON; the C bridge owns the WebSockets,
 * the remote-profile switch and the local slot mapping. */
const FLOK_SESSION_MAX = 128;
const FLOK_DOC_MAX = 128;
const FLOK_TARGET_MAX = 32;
const FLOK_TEXT_MAX = 256 * 1024;
const FLOK_MESSAGE_MAX = 300 * 1024;
const FLOK_SYNC_MAX = 1024 * 1024;
const FLOK_TARGETS_MAX = 64;
const FLOK_TOPIC_RE =
  /^session:([A-Za-z0-9][A-Za-z0-9._-]{0,127}):target:([A-Za-z0-9_-]{1,32}):eval$/;
const flokDocs = new Map();

function flokSessionOK(session) {
  return typeof session === 'string' && session.length > 0 &&
    session.length <= FLOK_SESSION_MAX &&
    /^[A-Za-z0-9][A-Za-z0-9._-]*$/.test(session);
}

function flokDocIdOK(docId) {
  return typeof docId === 'string' && docId.length > 0 &&
    docId.length <= FLOK_DOC_MAX &&
    /^[A-Za-z0-9][A-Za-z0-9._:-]*$/.test(docId);
}

function flokTargetOK(target) {
  return typeof target === 'string' && target.length > 0 &&
    target.length <= FLOK_TARGET_MAX && /^[A-Za-z0-9_-]+$/.test(target);
}

function flokDocFor(session, create) {
  if (!flokSessionOK(session)) throw new Error('flok session');
  let entry = flokDocs.get(session);
  if (!entry && create) {
    entry = { doc: new Y.Doc() };
    flokDocs.set(session, entry);
  }
  return entry || null;
}

function flokEvalTopic(session, target) {
  if (!flokSessionOK(session) || !flokTargetOK(target))
    throw new Error('flok topic');
  return `session:${session}:target:${target}:eval`;
}

function flokTextFor(session, docId) {
  const entry = flokDocFor(session, true);
  if (!flokDocIdOK(docId)) throw new Error('flok doc id');
  const text = entry.doc.getText(`text:${docId}`);
  const value = text.toString();
  if (value.includes('\0')) throw new Error('flok text');
  if (utf8.encode(value).length > FLOK_TEXT_MAX)
    throw new Error('flok text limit');
  return text;
}

function flokSyncStep1(session) {
  const entry = flokDocFor(session, true);
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder, 0);
  syncProtocol.writeSyncStep1(encoder, entry.doc);
  return encoding.toUint8Array(encoder);
}

function flokReadSync(session, message) {
  const entry = flokDocFor(session, true);
  const bytes = message instanceof Uint8Array ? message : new Uint8Array(message);
  if (bytes.length > FLOK_SYNC_MAX) throw new Error('flok sync limit');
  let type;
  try {
    type = decoding.readVarUint(decoding.createDecoder(bytes));
  } catch {
    throw new Error('flok sync');
  }
  if (type !== 0) return null;
  const decoder = decoding.createDecoder(bytes);
  decoding.readVarUint(decoder);
  const encoder = encoding.createEncoder();
  encoding.writeVarUint(encoder, 0);
  try {
    syncProtocol.readSyncMessage(decoder, encoder, entry.doc, 'flok');
  } catch {
    throw new Error('flok sync');
  }
  if (decoder.pos !== bytes.length) throw new Error('flok sync');
  if (encoding.length(encoder) <= 1) return null;
  return encoding.toUint8Array(encoder);
}

function flokApplyLocalText(session, docId, a, b, text) {
  const ytext = flokTextFor(session, docId);
  const body = text === undefined || text === null ? '' : String(text);
  if (utf8.encode(body).length > FLOK_TEXT_MAX) throw new Error('flok text limit');
  a = Math.max(0, Math.min(a | 0, ytext.length));
  b = Math.max(a, Math.min(b | 0, ytext.length));
  const before = Y.encodeStateVector(ytext.doc);
  ytext.doc.transact(() => {
    if (b > a) ytext.delete(a, b - a);
    if (body) ytext.insert(a, body);
  });
  const update = Y.encodeStateAsUpdate(ytext.doc, before);
  if (update.length > FLOK_SYNC_MAX) throw new Error('flok sync limit');
  return update;
}

function flokTargetMap(session) {
  const entry = flokDocFor(session, true);
  const targets = entry.doc.getMap('targets');
  const out = {};
  if (targets.size > FLOK_TARGETS_MAX) return out;
  targets.forEach((target, docId) => {
    if (flokDocIdOK(docId) && flokTargetOK(target)) out[docId] = target;
  });
  return out;
}

function flokUserOK(user) {
  if (typeof user !== 'string') return false;
  const bytes = utf8.encode(user);
  return bytes.length > 0 && bytes.length <= 64 &&
    !/[\u0000-\u001f\u007f-\u009f]/.test(user);
}

function flokPeerOK(peer) {
  return typeof peer === 'string' &&
    /^[A-Za-z0-9][A-Za-z0-9._:-]{0,63}$/.test(peer);
}

function flokIndexOrNull(value) {
  return value === null || (Number.isInteger(value) && value >= 0 &&
    value <= 0x7fffffff);
}

function flokEvalMessage(session, target, docId, body, user, from, to,
    mode = 'web') {
  if (!flokSessionOK(session) || !flokTargetOK(target) ||
      !flokDocIdOK(docId) || typeof body !== 'string' ||
      body.includes('\0') || utf8.encode(body).length > FLOK_TEXT_MAX ||
      !flokUserOK(user) ||
      !flokIndexOrNull(from) || !flokIndexOrNull(to) ||
      !['default', 'web', 'webLocal'].includes(mode))
    return null;
  return { docId, body, user, mode, from, to };
}

function flokParseEval(session, topic, message) {
  const match = typeof topic === 'string' ? FLOK_TOPIC_RE.exec(topic) : null;
  if (!match || match[1] !== session || !message ||
      typeof message !== 'object' || Array.isArray(message)) return null;
  const msg = flokEvalMessage(session, match[2], message.docId, message.body,
    message.user, message.from, message.to, message.mode);
  return msg ? { target: match[2], ...msg } : null;
}

function flokSubscribe(session, target) {
  return JSON.stringify({ type: 'subscribe',
    payload: { topic: flokEvalTopic(session, target) } });
}

function flokPublishEval(session, target, docId, body, user, from, to,
    mode = 'web') {
  const msg = flokEvalMessage(session, target, docId, body, user, from, to,
    mode);
  if (!msg) throw new Error('flok eval');
  return JSON.stringify({ type: 'publish',
    payload: { topic: flokEvalTopic(session, target), msg } });
}

function flokParseServerMessage(text) {
  if (typeof text !== 'string' ||
      utf8.encode(text).length > FLOK_MESSAGE_MAX) return null;
  let data;
  try { data = JSON.parse(text); }
  catch { return null; }
  if (!data || typeof data !== 'object' || Array.isArray(data)) return null;
  if (data.type === 'id') {
    const id = data.payload && data.payload.id;
    return flokPeerOK(id) ? { type: 'id', id } : null;
  }
  if (data.type !== 'publish') return null;
  const payload = data.payload;
  if (!payload || typeof payload !== 'object' || Array.isArray(payload))
    return null;
  const { topic, message, publisher, fromMe } = payload;
  if (typeof topic !== 'string' || !FLOK_TOPIC_RE.test(topic)) return null;
  if (!message || typeof message !== 'object' || Array.isArray(message) ||
      !boundedJSON(message)) return null;
  if (!flokPeerOK(publisher) || typeof fromMe !== 'boolean') return null;
  let encoded;
  try { encoded = JSON.stringify(message); }
  catch { return null; }
  if (utf8.encode(encoded).length > FLOK_MESSAGE_MAX) return null;
  return { type: 'publish', topic, message, publisher, fromMe };
}

function nickOK(value) {
  if (typeof value !== 'string') return false;
  const bytes = utf8.encode(value);
  if (!bytes.length || bytes.length > 32) return false;
  let cols = 0;
  for (const ch of value) {
    const point = ch.codePointAt(0);
    if (point < 0x20 || (point >= 0x7f && point <= 0x9f) ||
        point === 0x061c || point === 0x200e || point === 0x200f ||
        (point >= 0x202a && point <= 0x202e) ||
        (point >= 0x2066 && point <= 0x2069) || point === 0xfeff ||
        (point >= 0xfff9 && point <= 0xfffb)) return false;
    if ((point >= 0x0300 && point <= 0x036f) ||
        (point >= 0x1ab0 && point <= 0x1aff) ||
        (point >= 0x1dc0 && point <= 0x1dff) ||
        (point >= 0x20d0 && point <= 0x20ff) ||
        (point >= 0xfe20 && point <= 0xfe2f)) continue;
    if ((point >= 0x1100 && point <= 0x115f) ||
        (point >= 0x2e80 && point <= 0xa4cf) ||
        (point >= 0xac00 && point <= 0xd7a3) ||
        (point >= 0xf900 && point <= 0xfaff) ||
        (point >= 0xfe10 && point <= 0xfe19) ||
        (point >= 0xfe30 && point <= 0xfe6f) ||
        (point >= 0xff00 && point <= 0xff60) ||
        (point >= 0xffe0 && point <= 0xffe6) ||
        (point >= 0x1f300 && point <= 0x1faff) ||
        (point >= 0x20000 && point <= 0x3fffd)) cols += 2;
    else cols += 1;
    if (cols > 24) return false;
  }
  return true;
}

function awarenessStateOK(state) {
  if (state === null) return true;
  if (!state || typeof state !== 'object' || Array.isArray(state)) return false;
  const allowed = new Set(['nick', 'name', 'color', 'slot', 'anchor', 'head', 'cursor']);
  if (Object.keys(state).some((key) => !allowed.has(key))) return false;
  let encoded;
  try { encoded = utf8.encode(JSON.stringify(state)); }
  catch { return false; }
  if (encoded.length > AWARENESS_STATE_MAX || !boundedJSON(state)) return false;
  if (('nick' in state && !nickOK(state.nick)) ||
      ('name' in state && !nickOK(state.name))) return false;
  if ('color' in state) {
    const color = state.color;
    if (typeof color === 'string') {
      const bytes = utf8.encode(color);
      if (!bytes.length || bytes.length > 64 || /[\u0000-\u001f\u007f-\u009f]/.test(color)) return false;
    } else if (!Number.isInteger(color) || color < 0 || color > 255) return false;
  }
  if ('slot' in state && (!Number.isInteger(state.slot) || state.slot < 0 || state.slot > 15)) return false;
  if ('cursor' in state && (!Array.isArray(state.cursor) || state.cursor.length !== 2 ||
      state.cursor.some((n) => !Number.isInteger(n) || n < 0 || n > 0x7fffffff))) return false;
  for (const key of ['anchor', 'head']) {
    if (key in state && state[key] !== null &&
        (!state[key] || typeof state[key] !== 'object' || Array.isArray(state[key]))) return false;
  }
  return true;
}

function decodeAwareness(update) {
  const bytes = update instanceof Uint8Array ? update : new Uint8Array(update);
  const decoder = decoding.createDecoder(bytes);
  const count = decoding.readVarUint(decoder);
  if (count < 1 || count > 64) throw new Error('awareness record count');
  const records = [];
  for (let i = 0; i < count; i++) {
    const clientID = decoding.readVarUint(decoder);
    const clock = decoding.readVarUint(decoder);
    const text = decoding.readVarString(decoder);
    if (!Number.isSafeInteger(clientID) || clientID > 0xffffffff ||
        !Number.isSafeInteger(clock) || utf8.encode(text).length > AWARENESS_STATE_MAX) {
      throw new Error('awareness record bounds');
    }
    const state = JSON.parse(text);
    if (!awarenessStateOK(state)) throw new Error('awareness state schema');
    records.push({ clientID, state });
  }
  if (decoder.pos !== bytes.length) throw new Error('awareness trailing bytes');
  return records;
}

function applyAwareness(id, update, expectedClient, single) {
  const aw = aware.get(id) || (() => { docFor(id, true); return aware.get(id); })();
  const records = decodeAwareness(update);
  if (single && records.length !== 1) throw new Error('one awareness record required');
  const record = records[0];
  if (expectedClient !== null &&
      (!Number.isInteger(expectedClient) || expectedClient < 0 || expectedClient > 0xffffffff)) {
    throw new Error('awareness expected client');
  }
  if (expectedClient !== null && record.clientID !== expectedClient) {
    throw new Error('awareness author mismatch');
  }
  if (record.clientID === aw.clientID) throw new Error('remote local awareness');
  const res = { added: [], updated: [], removed: [] };
  const handler = (changes) => {
    res.added = Array.from(changes.added || []);
    res.updated = Array.from(changes.updated || []);
    res.removed = Array.from(changes.removed || []);
  };
  aw.on('change', handler);
  try {
    awareness.applyAwarenessUpdate(aw, update instanceof Uint8Array ? update : new Uint8Array(update), 'remote');
  } finally {
    aw.off('change', handler);
  }
  res.client = records.length === 1 ? record.clientID : 0;
  res.active = records.length === 1 ? record.state !== null : false;
  return res;
}

function takeDeltas(id) {
  const pending = deltas.get(id) || [];
  const out = [];
  for (const delta of pending) {
    const clean = [];
    for (const op of delta) {
      if (typeof op.retain === 'number') clean.push({ retain: op.retain });
      else if (typeof op.insert !== 'undefined') {
        clean.push({ insert: typeof op.insert === 'string' ? op.insert : '[object]' });
      } else if (typeof op.delete === 'number') clean.push({ delete: op.delete });
    }
    out.push(clean);
  }
  pending.length = 0;
  return out;
}

function captureUpdate(id, fn) {
  const entry = docFor(id, true);
  const before = Y.encodeStateVector(entry.doc);
  entry.doc.transact(fn);
  return Y.encodeStateAsUpdate(entry.doc, before);
}

function toJSON(v) {
  if (v instanceof Uint8Array) return Array.from(v);
  return v;
}

globalThis.__collab = {
  /* Ensure a doc exists for slot id (idempotent). */
  open(id) {
    docFor(id, true);
    return true;
  },
  /* Drop any state and start a fresh doc for slot id. */
  create(id) {
    dropDoc(id);
    docFor(id, true);
    return true;
  },
  /* Forget a slot doc (slot deleted). Missing docs are a no-op. */
  drop(id) {
    dropDoc(id);
    return true;
  },
  /* Replace [a,b) with text; returns the update bytes for this edit. */
  applyLocal(id, a, b, text) {
    const entry = docFor(id, true);
    a = Math.max(0, Math.min(a|0, entry.text.length));
    b = Math.max(a, Math.min(b|0, entry.text.length));
    takeDeltas(id);
    const update = captureUpdate(id, () => {
      if (b > a) entry.text.delete(a, b - a);
      if (text) entry.text.insert(a, String(text));
    });
    takeDeltas(id);
    return update;
  },
  /* Apply a remote update; returns the Yjs text deltas it produced. */
  applyRemote(id, update) {
    const entry = docFor(id, true);
    takeDeltas(id);
    Y.applyUpdate(entry.doc, update instanceof Uint8Array ? update : new Uint8Array(update));
    return takeDeltas(id);
  },
  /* Full-state update (kind=3 snapshot payload). */
  snapshot(id) {
    const entry = docFor(id, true);
    return Y.encodeStateAsUpdate(entry.doc);
  },
  /* Current plain text. */
  text(id) {
    const entry = docFor(id, true);
    return entry.text.toString();
  },
  /* Current state vector. */
  stateVector(id) {
    const entry = docFor(id, true);
    return Y.encodeStateVector(entry.doc);
  },
  /* State vector of a single update's content (for the §10.4 merge). */
  svOfUpdate(update) {
    return Y.encodeStateVectorFromUpdate(update instanceof Uint8Array ? update : new Uint8Array(update));
  },
  /* Merge several updates into one (for the §10.4 replay merge). */
  mergeUpdates(list) {
    const parts = list.map((u) => (u instanceof Uint8Array ? u : new Uint8Array(u)));
    return Y.mergeUpdates(parts);
  },
  /* Update bytes this doc has that state vector sv lacks (§10.4 kind=4). */
  diff(id, sv) {
    const entry = docFor(id, true);
    return Y.encodeStateAsUpdate(entry.doc, sv instanceof Uint8Array ? sv : new Uint8Array(sv));
  },
  /* Undo/redo one local step; returns its update bytes, or null. */
  undo(id) {
    const entry = docFor(id, true);
    const um = undos.get(id);
    const depth = um.undoStack.length;
    takeDeltas(id);
    const before = Y.encodeStateVector(entry.doc);
    um.undo();
    takeDeltas(id);
    if (um.undoStack.length === depth) return null;
    return Y.encodeStateAsUpdate(entry.doc, before);
  },
  redo(id) {
    const entry = docFor(id, true);
    const um = undos.get(id);
    const depth = um.redoStack.length;
    takeDeltas(id);
    const before = Y.encodeStateVector(entry.doc);
    um.redo();
    takeDeltas(id);
    if (um.redoStack.length === depth) return null;
    return Y.encodeStateAsUpdate(entry.doc, before);
  },
  /* Awareness: set local presence; returns the awareness update bytes. */
  awarenessSet(id, state) {
    if (!awarenessStateOK(state === undefined ? null : state)) {
      throw new Error('awareness state schema');
    }
    const aw = aware.get(id) || (() => { docFor(id, true); return aware.get(id); })();
    aw.setLocalState(state === undefined ? null : state);
    return awareness.encodeAwarenessUpdate(aw, [aw.clientID]);
  },
  /* Awareness: fully validate before applying; returns change IDs. */
  awarenessApply(id, update) {
    return applyAwareness(id, update, null, false);
  },
  /* Wire path: exactly one record, bound to the authenticated member. */
  awarenessApplyChecked(id, update, expectedClient) {
    return applyAwareness(id, update, expectedClient, true);
  },
  awarenessRemove(id, clientID) {
    const aw = aware.get(id);
    if (!aw || clientID === aw.clientID) return false;
    awareness.removeAwarenessStates(aw, [clientID], 'member-left');
    return true;
  },
  /* Awareness: current remote presence states as {clientID: state}. */
  awarenessStates(id) {
    const aw = aware.get(id);
    const out = {};
    if (!aw) return out;
    aw.getStates().forEach((state, clientID) => {
      out[String(clientID)] = state;
    });
    return out;
  },
  /* Awareness: this doc's own clientID (lets the host filter self out). */
  awarenessClient(id) {
    const entry = docFor(id, true);
    return entry.doc.clientID;
  },
  /* Flok bridge (docs/multiplayer.md §16.2): one Y.Doc per session. The
     C side owns the /doc and /pubsub WebSockets and the remote profile. */
  flokOpen(session) {
    flokDocFor(session, true);
    return true;
  },
  flokDrop(session) {
    const entry = flokDocs.get(session);
    if (entry) {
      entry.doc.destroy();
      flokDocs.delete(session);
    }
    return true;
  },
  flokSyncStep1(session) {
    return flokSyncStep1(session);
  },
  flokReadSync(session, message) {
    return flokReadSync(session, message);
  },
  flokSnapshot(session) {
    const snapshot = Y.encodeStateAsUpdate(flokDocFor(session, true).doc);
    if (snapshot.length > FLOK_SYNC_MAX) throw new Error('flok sync limit');
    return snapshot;
  },
  flokTargets(session) {
    return flokTargetMap(session);
  },
  flokText(session, docId) {
    return flokTextFor(session, docId).toString();
  },
  flokApplyLocal(session, docId, a, b, text) {
    return flokApplyLocalText(session, docId, a, b, text);
  },
  flokEvalTopic(session, target) {
    return flokEvalTopic(session, target);
  },
  flokSubscribe(session, target) {
    return flokSubscribe(session, target);
  },
  flokPublishEval(session, target, docId, body, user, from, to, mode) {
    return flokPublishEval(session, target, docId, body, user, from, to, mode);
  },
  flokParseEval(session, topic, message) {
    return flokParseEval(session, topic, message);
  },
  flokParseServerMessage(text) {
    return flokParseServerMessage(text);
  },
  toJSON,
};

export { flokSessionOK, flokDocIdOK, flokTargetOK, flokEvalTopic,
  flokEvalMessage, flokParseEval, flokSubscribe, flokPublishEval,
  flokParseServerMessage };
export default globalThis.__collab;
