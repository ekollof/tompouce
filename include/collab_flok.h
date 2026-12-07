#ifndef COLLAB_FLOK_H
#define COLLAB_FLOK_H
#include <stddef.h>
#include <stdint.h>
/* Client-side Flok bridge (docs/multiplayer.md §16.2). A Flok session is
   one Y.Doc on /doc/<session> plus JSON pub/sub on /pubsub. The bridge
   keeps the Y.Doc in the existing QuickJS adapter, assigns each doc with
   target "strudel" a Tompouce slot (1..15; slot 0 stays local), and
   reports text changes/evals to the host. It is transport- and
   CRDT-scoped: applying a slot to the engine and the public-session
   warning belong to the host.

   Not thread-safe. Call connect/poll/disconnect and the slot/eval APIs
   from the collab poll context. Flok has no auth or ACL; the host must
   compile bridged code under the remote profile. */
#define COLLAB_FLOK_SLOTS 15
#define COLLAB_FLOK_DOC_MAX 128
#define COLLAB_FLOK_TARGET_MAX 32
typedef struct {
    int slot;                         /* 1..15, 0 when unmapped */
    char doc_id[COLLAB_FLOK_DOC_MAX+1];
    char target[COLLAB_FLOK_TARGET_MAX+1];
} CollabFlokDoc;
/* slot is 0 and text NULL when a previously mapped doc disappeared. */
typedef void (*CollabFlokSlotFn)(int slot, const char *doc_id,
    const char *text, size_t len, void *user);
/* An accepted eval on the "strudel" topic whose doc is mapped. */
typedef void (*CollabFlokEvalFn)(int slot, const char *doc_id,
    const char *body, size_t len, int from, int to, void *user);
/* server_url is http(s):// or ws(s):// with no path, for example
   ws://127.0.0.1:3000. session is a Flok session name. Both WebSockets are
   opened here; the document sync starts immediately. Returns nonzero on
   success. */
int collab_flok_connect(const char *server_url, const char *session,
    char *err, size_t errlen);
void collab_flok_disconnect(void);
int collab_flok_connected(void);
/* One non-blocking receive/refresh slice. timeout_ms bounds the /doc
   wait; /pubsub is drained without waiting. Returns the number of
   received messages (0 on idle), or -1 on a fatal transport error. */
int collab_flok_poll(int timeout_ms, char *err, size_t errlen);
void collab_flok_set_callbacks(CollabFlokSlotFn slot_fn,
    CollabFlokEvalFn eval_fn, void *user);
/* Flok's user field for published evals. 1..64 printable bytes. */
int collab_flok_set_user(const char *user);
/* Current mapping, in slot order. */
int collab_flok_docs(CollabFlokDoc *out, int cap);
int collab_flok_slot_for_doc(const char *doc_id);
int collab_flok_doc_for_slot(int slot, char *out, size_t cap);
int collab_flok_text_for_slot(int slot, char **out, size_t *len_out,
    char *err, size_t errlen);
/* Replace a slot's UTF-8 byte range and publish the Yjs update. */
int collab_flok_apply_local(int slot, size_t a_byte, size_t b_byte,
    const char *text_utf8, char *err, size_t errlen);
/* Publish a Flok eval for a mapped slot (mode "web"). */
int collab_flok_publish_eval(int slot, const char *body, int from, int to,
    char *err, size_t errlen);
/* Rebuild the local composite from all mapped strudel docs and stage it
   through collab_room_apply(). Every slot is remote=1, so the remote
   profile and capability gates apply. Refused while joined to a room. */
int collab_flok_engine_apply(char *err, size_t errlen);
#endif
