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
/* Presence: json_state is a JSON object (cursor/nick/color) or "null" to
   clear; returns the awareness update bytes. */
int cd_awareness_set(int slot, const char *json_state, uint8_t **out,
    size_t *len_out, char *err, size_t errlen);
/* Apply a remote awareness update; returns JSON {added:[ids],
   updated:[ids], removed:[ids]} (malloc'd). */
int cd_awareness_apply(int slot, const uint8_t *update, size_t len,
    char **changes_json_out, char *err, size_t errlen);
/* All known presence states as JSON {clientID: state} (malloc'd, "{}"
   when none). Includes the local state; filter via cd_awareness_client. */
int cd_awareness_states(int slot, char **json_out, char *err,
    size_t errlen);
uint32_t cd_awareness_client(int slot);
#endif
