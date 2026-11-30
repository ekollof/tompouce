#ifndef COLLAB_SAMPLES_H
#define COLLAB_SAMPLES_H
#include <stddef.h>
#include <stdint.h>
/* Jam-mode bank-set digest and sealed sample manifests
   (docs/multiplayer.md §11 Phase 4). The digest is the SHA-256
   (libsodium crypto_hash_sha256) of the canonical form of the two bank
   lock files: canonical JSON (object keys sorted, no whitespace, arrays
   in order) joined by a single NUL byte, banks lock first. Whole files:
   any lock change means a different set. Malformed or missing files fail
   closed (return 0, out untouched); formatting-only differences never
   change the digest. */
int cs_bank_digest(const char *banks_lock_path, const char *gm_lock_path,
    uint8_t out[32]);
/* Lowercase hex of a digest (65 bytes with the NUL). */
void cs_bank_digest_hex(const uint8_t in[32], char out[65]);
#endif
