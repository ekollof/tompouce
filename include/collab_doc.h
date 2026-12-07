#ifndef COLLAB_DOC_H
#define COLLAB_DOC_H
#include <stddef.h>
#include <stdint.h>
/* Jam Mode shared-document host (docs/multiplayer.md §9, §18).
   Wraps the embedded js/dist/collab.js bundle (a Yjs wrapper) in a
   dedicated long-lived QuickJS realm: one Y.Doc per slot id.
   Offsets crossing this API are BYTE offsets into UTF-8 text; the module
   converts to the UTF-16 units the JS wrapper counts (§9.4), snapping
   mid-code-point positions down to the boundary. Updates cross as
   malloc'd Yjs update-v1 byte strings (caller frees; NULL means none).
   Not thread-safe: call only from the collab poll context. */
int cd_open(char *err, size_t errlen);
void cd_close(void);
int cd_is_open(void);
/* Per-call JS deadline. Default 50 ms; clamps to (0, 10] seconds. */
void cd_set_budget_seconds(double seconds);
/* 1 when a deadline interrupted this slot and it needs a fresh doc from
   the owner's snapshot. */
int cd_slot_quarantined(int slot);
/* Fresh empty doc for slot (drops any existing state). */
int cd_slot_create(int slot, char *err, size_t errlen);
int cd_slot_drop(int slot);
/* Replace UTF-8 byte range [a_byte, b_byte) with text_utf8; returns the
   update encoding the edit. */
int cd_apply_local(int slot, size_t a_byte, size_t b_byte,
    const char *text_utf8, uint8_t **update_out, size_t *update_len_out,
    char *err, size_t errlen);
/* Apply a remote update; returns JSON deltas with BYTE offsets
   ([{"retain":n},{"insert":"s"},{"delete":n},...], malloc'd, "[]"
   when empty) for patching the local buffer. */
int cd_apply_remote(int slot, const uint8_t *update, size_t len,
    char **deltas_json_out, char *err, size_t errlen);
/* Whole current UTF-8 text (malloc'd, never NULL on success). */
char *cd_text(int slot, char *err, size_t errlen);
int cd_snapshot(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen);
int cd_state_vector(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen);
/* State vector of one update's content (§10.4 replay merge). */
int cd_sv_of_update(const uint8_t *update, size_t len, uint8_t **out,
    size_t *len_out, char *err, size_t errlen);
/* Merge several updates into one (§10.4). */
int cd_merge_updates(const uint8_t **updates, const size_t *lens, size_t n,
    uint8_t **out, size_t *len_out, char *err, size_t errlen);
/* Update bytes this doc has that sv lacks (§10.4 kind=4). sv=NULL,len=0
   means the empty vector (diff the whole doc). An empty diff encodes to a
   2-byte no-op update, never to zero bytes. */
int cd_diff(int slot, const uint8_t *sv, size_t svlen, uint8_t **out,
    size_t *len_out, char *err, size_t errlen);
/* Undo/redo one step; *out is NULL with len 0 when there is nothing to
   do. Otherwise returns the update encoding the change. */
int cd_undo(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen);
int cd_redo(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen);
/* Room-wide presence lives on a dedicated awareness-only doc. Ordinary
   document methods still accept only slots 0..15. */
#define CD_AWARENESS_SLOT 0xffff
/* Presence: json_state is a bounded JSON object (nick/name, color, slot,
   anchor/head or cursor) or "null" to clear; returns awareness bytes. */
int cd_awareness_set(int slot, const char *json_state, uint8_t **out,
    size_t *len_out, char *err, size_t errlen);
/* Apply a fully validated remote awareness update; returns change IDs. */
int cd_awareness_apply(int slot, const uint8_t *update, size_t len,
    char **changes_json_out, char *err, size_t errlen);
/* Wire path: exactly one record. expected_client=NULL means first
   sighting; otherwise the full u32 client id must match. *client_out
   receives its id; JSON also reports active. */
int cd_awareness_apply_checked(int slot, const uint8_t *update, size_t len,
    const uint32_t *expected_client, uint32_t *client_out,
    char **changes_json_out, char *err, size_t errlen);
int cd_awareness_remove(uint32_t client, char *err, size_t errlen);
int cd_awareness_reset(char *err, size_t errlen);
/* All known presence states as JSON {clientID: state} (malloc'd, "{}"
   when none). Includes the local state; filter via cd_awareness_client. */
int cd_awareness_states(int slot, char **json_out, char *err,
    size_t errlen);
uint32_t cd_awareness_client(int slot);
/* Flok bridge protocol (docs/multiplayer.md §16.2). One Y.Doc per Flok
   session; the C bridge owns the /doc and /pubsub WebSockets. The JS
   layer validates session/doc/topic bounds before touching Yjs. */
int cd_flok_open(const char *session, char *err, size_t errlen);
int cd_flok_drop(const char *session);
int cd_flok_sync_step1(const char *session, uint8_t **out, size_t *len_out,
    char *err, size_t errlen);
int cd_flok_read_sync(const char *session, const uint8_t *data, size_t len,
    uint8_t **reply_out, size_t *reply_len_out, char *err, size_t errlen);
int cd_flok_snapshot(const char *session, uint8_t **out, size_t *len_out,
    char *err, size_t errlen);
int cd_flok_targets_json(const char *session, char **json_out, char *err,
    size_t errlen);
int cd_flok_text(const char *session, const char *doc_id, char **text_out,
    char *err, size_t errlen);
int cd_flok_apply_local(const char *session, const char *doc_id,
    size_t a_byte, size_t b_byte, const char *text_utf8, uint8_t **out,
    size_t *len_out, char *err, size_t errlen);
#endif
