#ifndef DIRECTOR_BLOB_STORE_H
#define DIRECTOR_BLOB_STORE_H
#include <stddef.h>
#include <stdint.h>
/* Opt-in shared user-sound blob store (docs/multiplayer.md §11.2, D6).
   Ciphertext only: clients upload sealed bytes and fetch them back by
   id; the director never decrypts, never logs ids or bytes, and holds
   no names, URLs or digests. Off unless enabled (the public instance
   never enables it). Caps: 2 MiB per file, 16 MiB per room. Memory-only:
   a restart drops blobs and clients re-share on demand; misses fall back
   to the local missing-sound path. Single-threaded: called from the lws
   loop (and unit tests). */
#define DIRECTOR_BLOB_FILE_MAX (2u*1024u*1024u)
#define DIRECTOR_BLOB_ROOM_MAX (16u*1024u*1024u)
#define DIRECTOR_BLOB_ID_MAX 64
/* Master switch (wired to --blob-store). When off every put/get reads 0. */
void director_blob_store_enable(int on);
int director_blob_store_enabled(void);
/* Store ciphertext under (room, id). Returns 1 on success, 0 when
   disabled, on bad ids, on over-cap input, or on allocation failure.
   Re-put of a live id replaces it with accounting adjusted. */
int director_blob_put(const char *room_id, const char *blob_id,
    const uint8_t *data, size_t len);
/* Fetch a copy (malloc'd, caller frees). Returns 1 on hit, 0 on miss,
   when disabled, or on bad ids. *data_out is NULL on miss. */
int director_blob_get(const char *room_id, const char *blob_id,
    uint8_t **data_out, size_t *len_out);
/* Live byte total for a room (0 when disabled, unknown or empty). */
size_t director_blob_room_bytes(const char *room_id);
/* Validators shared with the HTTP endpoint (same gates as put/get). */
int director_blob_room_ok(const char *room_id);
int director_blob_id_ok(const char *blob_id);
/* Drop a room's blobs (room deleted or reaped). */
void director_blob_drop_room(const char *room_id);
/* Drop everything (tests; clean shutdown). */
void director_blob_reset(void);
#endif
