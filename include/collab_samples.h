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
/* Runtime lock-file lookup for installed and dev-tree layouts. The
   installer copies both JSON files under scripts/ (RUNTIME_FILES), so
   an installed tompouce finds them next to its own executable; a dev
   tree has them under the working directory. First complete pair wins;
   0 when neither layout has both files. */
int cs_bank_paths(char *banks, size_t banks_cap, char *gm,
    size_t gm_cap);
/* Sealed sample manifest (§11.2): the slot author maps each reachable
   (name, idx) to the URL it loaded and the SHA-256 of the cached file,
   so peers can verify, warn and prefetch instead of silently diverging.
   Entries sort by (name, idx, url, sha256, size) for determinism. */
#define CS_MANIFEST_MAX_ENTRIES 256
#define CS_MANIFEST_NAME_MAX 64
#define CS_MANIFEST_URL_MAX 512
typedef struct {
    char name[CS_MANIFEST_NAME_MAX];
    int idx;
    char url[CS_MANIFEST_URL_MAX];
    uint8_t sha256[32];
    uint64_t size;
} CsManifestEntry;
/* Build {"v":1,"entries":[...]} (malloc'd, NUL-terminated) or NULL.
   Entries are copied and sorted; n==0 yields an empty entries array. */
char *cs_manifest_build(const CsManifestEntry *entries, size_t n);
/* Strict parse into out[cap]: returns the entry count, or -1 on any
   schema violation (bad version, oversize array, bad types/lengths). */
int cs_manifest_parse(const char *json, size_t len, CsManifestEntry *out,
    size_t cap);
/* Hash a file with libsodium streaming SHA-256. Returns 1 with the
   digest and byte size; 0 when the file cannot be read fully. */
int cs_manifest_hash_file(const char *path, uint8_t out[32],
    uint64_t *size_out);
/* Compare one entry against a local file. Returns 1 on match, 0 on
   content/size mismatch, -1 when the file is missing or unreadable. */
int cs_manifest_check(const CsManifestEntry *entry, const char *path);
/* Sealed blob map (§11.2 user sounds): the sharer maps each shared file's
   SHA-256 to its director blob id, so peers fetch ciphertext by id and
   verify against the manifest hash instead of silently diverging. Blob
   ids are short URL-safe tokens (1..63 chars of [0-9A-Za-z_-]); the
   director mints them at upload. Entries sort by (sha256, blob) for
   determinism. */
#define CS_BLOB_MAX_ENTRIES 256
#define CS_BLOB_ID_MAX 64
/* Largest single blob the director stores (mirrors
   DIRECTOR_BLOB_FILE_MAX in director/blob_store.h; the server enforces
   it, the client fails fast without a round trip). The client seals user
   sounds with a 24-byte nonce and a 16-byte tag, so plaintext is capped
   below the store limit. */
#define CS_BLOB_FILE_MAX (2u*1024u*1024u)
#define CS_BLOB_OVERHEAD 40u
#define CS_BLOB_DATA_MAX (CS_BLOB_FILE_MAX-CS_BLOB_OVERHEAD)
typedef struct {
    uint8_t sha256[32];
    char blob[CS_BLOB_ID_MAX];
} CsBlobEntry;
/* Build {"v":1,"blobs":[...]} (malloc'd, NUL-terminated) or NULL.
   Entries are copied and sorted; n==0 yields an empty blobs array. */
char *cs_blobmap_build(const CsBlobEntry *entries, size_t n);
/* Strict parse into out[cap]: returns the entry count, or -1 on any
   schema violation (bad version, oversize array, bad types/lengths). */
int cs_blobmap_parse(const char *json, size_t len, CsBlobEntry *out,
    size_t cap);
/* Index of the entry for sha256, or -1 when absent (or on NULL input). */
int cs_blobmap_find(const CsBlobEntry *entries, size_t n,
    const uint8_t sha256[32]);
#endif
