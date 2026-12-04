#ifndef DIRECTOR_STORE_H
#define DIRECTOR_STORE_H
#include <stddef.h>
#include <stdint.h>
#include "room.h"
/* Opaque per-room store (§10, --state-dir): sealed snapshots, logs,
   roster and policy blobs as one JSON file per room, mode 0600,
   write-to-temp plus rename. Always ciphertext; the director never
   decrypts. Members and resume tokens are session state and are never
   persisted: after a restart every client re-authenticates. */
/* Configure the state directory (created 0700 when missing). Returns
   nonzero on success; without it all calls below are inert. */
int director_store_set_dir(const char *path);
/* Total bytes of all <room>.json files, including skipped/corrupt files. */
uint64_t director_store_total_bytes(void);
/* Backstop in bytes across all room files; 0 disables it. A save that
   would exceed it fails without replacing the previous file. */
void director_store_set_total_limit(uint64_t limit);
/* Current backstop value (0 disabled), for diagnostics and reload tests. */
uint64_t director_store_total_limit(void);
/* Nonzero when a state directory is configured. */
int director_store_active(void);
/* Load every valid <room>.json: skips corrupt files and already-expired
   rooms with a warning, never aborts the server. */
void director_store_load_all(void);
/* Write one room now. Clears dirty on success. */
int director_store_save(const DirectorRoom *room);
/* Delete one room file, returning nonzero when it is gone (including a
   missing file). Without a state directory this is a successful no-op. */
int director_store_delete(const char *room_id);
/* Drop one room file (room deleted or reaped). */
void director_store_drop(const char *room_id);
/* Sweep hook (1 Hz): flush dirty rooms. */
void director_store_sweep(void);
/* Shutdown hook: flush every used room. */
void director_store_flush_all(void);
#endif
