#ifndef SOUND_STORE_H
#define SOUND_STORE_H
#include <stddef.h>
#include <stdint.h>
#define USER_SOUND_NAMES 256
typedef struct { char name[64]; int slots; } UserSoundInfo;
int user_sounds_reload(void);
unsigned user_sounds_revision(void);
int user_sounds_list(UserSoundInfo *out, int capacity);
/* -2 = no such imported sound; -1 = known sound failed to load. midi selects
   the nearest pitch region (flat banks behave as before); only non-finite
   midi falls back to 36. */
int user_sounds_acquire(const char *name, int index, double midi);
/* Slots in an imported sound (raw stored order, 0..n-1): -1 for an
   unknown sound (or NULL name), else the slot count. */
/* TOMPOUCE_TEST_SOUND_ROOT is a test-only, runtime env gate that
   redirects the store root; it must never be set in a real session. */
int user_sounds_slot_count(const char *name);
/* Resolve one imported-sound slot to its absolute file path: 1 on
   success (path holds the NUL-terminated file), -2 for an unknown sound
   or out-of-range slot (or NULL name), -1 when the store, path buffer
   or file is unusable. The idx counts stored slots in index order,
   which is the stable identity a sharing manifest uses. Symlinks never
   resolve. */
int user_sounds_slot_file(const char *name, int idx, char *path,
    size_t cap);
/* Import verified bytes from a room member as the next slot of an
   imported-sound group (the group may be absent, in which case idx must
   be 0; an out-of-order idx is ignored so slots are never substituted).
   The bytes are hash-checked again, written hash-addressed and
   confined under the store, and index.json is replaced atomically.
   Returns 1 on success, 0 when the slot is already present or
   out-of-order, -1 on bad input, hash mismatch or I/O failure. */
int user_sounds_import_bytes(const char *name, int idx, const char *ext,
    const uint8_t *data, size_t len, const uint8_t sha256[32]);
#endif
