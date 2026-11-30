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

const TEXT_KEY = 't';
const docs = new Map();
const undos = new Map();
const aware = new Map();
const deltas = new Map();

function docFor(id, create) {
  let entry = docs.get(id);
  if (!entry && create) {
    const doc = new Y.Doc();
    const text = doc.getText(TEXT_KEY);
    const pending = [];
    text.observe((event) => {
      pending.push(event.delta);
    });
    entry = { doc, text, pending };
    docs.set(id, entry);
    undos.set(id, new Y.UndoManager(text, { captureTimeout: 0 }));
    aware.set(id, new awareness.Awareness(doc));
    deltas.set(id, pending);
  }
  return entry || null;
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
    docs.delete(id);
    undos.delete(id);
    aware.delete(id);
    deltas.delete(id);
    docFor(id, true);
    return true;
  },
  /* Forget a slot doc (slot deleted). Missing docs are a no-op. */
  drop(id) {
    docs.delete(id);
    undos.delete(id);
    aware.delete(id);
    deltas.delete(id);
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
    const aw = aware.get(id) || (() => { docFor(id, true); return aware.get(id); })();
    aw.setLocalState(state === undefined ? null : state);
    return awareness.encodeAwarenessUpdate(aw, [aw.clientID]);
  },
  /* Awareness: apply a remote update; returns {added,updated,removed}. */
  awarenessApply(id, update) {
    const aw = aware.get(id) || (() => { docFor(id, true); return aware.get(id); })();
    const res = { added: [], updated: [], removed: [] };
    const handler = (changes) => {
      res.added = Array.from(changes.added || []);
      res.updated = Array.from(changes.updated || []);
      res.removed = Array.from(changes.removed || []);
    };
    aw.once('change', handler);
    awareness.applyAwarenessUpdate(aw, update instanceof Uint8Array ? update : new Uint8Array(update), 'remote');
    return res;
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
  toJSON,
};

export default globalThis.__collab;
