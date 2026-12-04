#ifndef COLLAB_CRYPTO_H
#define COLLAB_CRYPTO_H
#include <stddef.h>
#include <stdint.h>
/* E2E crypto for Jam mode (docs/multiplayer.md sections 13.5, 14.1, 14.5).
   libsodium primitives: Ed25519 member keys, XChaCha20-Poly1305-IETF seals,
   crypto_kdf subkeys, keyed BLAKE2b admission proofs. The director never
   decrypts; it checks signatures, proofs and epochs only. Verified against
   the director's checks in the loopback test, and against shared vectors
   (tests/vectors/collab-crypto.json) for the web front end (M6). */
#define CCR_SEED_BYTES 32
#define CCR_PK_BYTES 32
#define CCR_SK_BYTES 64
#define CCR_SIG_BYTES 64
#define CCR_NONCE_BYTES 24
#define CCR_TAG_BYTES 16
#define CCR_KEY_BYTES 32
#define CCR_ROOM_ID_LEN 26
#define CCR_CHALLENGE_BYTES 32
/* KDF contexts (8 bytes each) and subkey ids. Admission uses id 0 under
   "tpcadm01" (pinned by the director); frames/controls/blobs use ids
   1/2/3 under "tpcsub01". Member seeds use "tpcroom1" with the id below. */
#define CCR_KDF_ADMISSION "tpcadm01"
#define CCR_KDF_SUBKEYS "tpcsub01"
#define CCR_KDF_MEMBER "tpcroom1"
/* Control record types (§14.5): 1 eval, 2 profile, 3 slot name, 4 chat,
   5 manifest, 6 slider. */
#define CCR_CTRL_EVAL 1
#define CCR_CTRL_PROFILE 2
#define CCR_CTRL_SLOT_NAME 3
#define CCR_CTRL_CHAT 4
#define CCR_CTRL_MANIFEST 5
#define CCR_CTRL_SLIDER 6
int ccr_init(void);
/* Open the user's collab config directory, optionally its rooms child. */
int ccr_config_open(int rooms);
/* Room id shape: 26 chars [a-z2-7]. */
int ccr_room_ok(const char *room_id);
/* Master seed (section 14.1): load or create
   <config>/tompouce/collab/identity.key (0600, 32 random bytes). */
int ccr_identity_load_or_create(uint8_t seed[CCR_SEED_BYTES], char *err,
    size_t errlen);
/* Per-room member keypair: Ed25519 seed = kdf(master, subkey, "tpcroom1")
   where subkey is LE64(SHA-256(room_id)[0..8]). Returns 0 on bad room id. */
int ccr_room_keypair(const uint8_t master[CCR_SEED_BYTES],
    const char *room_id, uint8_t pk[CCR_PK_BYTES],
    uint8_t sk[CCR_SK_BYTES]);
/* Admission key: kdf(room_key, id 0, "tpcadm01"). */
void ccr_admission_key(const uint8_t room_key[CCR_KEY_BYTES],
    uint8_t out[CCR_KEY_BYTES]);
/* Room content subkeys: kdf(room_key, id, "tpcsub01"), id 1 frames,
   2 control records, 3 blobs. */
void ccr_subkey(const uint8_t room_key[CCR_KEY_BYTES], uint64_t id,
    uint8_t out[CCR_KEY_BYTES]);
/* auth signature: Ed25519(sk, "tompouce-collab-v1" ‖ challenge ‖ room ‖
   pk). room_id is the 26 raw id bytes (no NUL). */
int ccr_auth_sign(const uint8_t sk[CCR_SK_BYTES],
    const uint8_t challenge[CCR_CHALLENGE_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint8_t sig[CCR_SIG_BYTES]);
int ccr_auth_verify(const uint8_t pk[CCR_PK_BYTES],
    const uint8_t challenge[CCR_CHALLENGE_BYTES], const char *room_id,
    const uint8_t sig[CCR_SIG_BYTES]);
/* Phase-1 bootstrap proof: keyed BLAKE2b(admission_key, challenge ‖ room ‖
   pk), 32 bytes. */
int ccr_proof(const uint8_t admission[CCR_KEY_BYTES],
    const uint8_t challenge[CCR_CHALLENGE_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint8_t mac[CCR_KEY_BYTES]);
/* Control records: enc = epoch(u16BE) ‖ nonce ‖ ct ‖ tag ‖ sig with
   AD = "tpc-ctrl-v1" ‖ room ‖ epoch ‖ type ‖ slot ‖ author_pk. seal
   randomizes the nonce; seal_nonce takes an explicit one (vectors).
   Returns 1 on success (malloc'd *out), 0 on bad input/no mem. */
int ccr_seal_ctrl(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint8_t type, uint16_t slot,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES], const uint8_t *msg, size_t msglen,
    uint8_t **out, size_t *outlen);
int ccr_seal_ctrl_nonce(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint8_t type, uint16_t slot,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES],
    const uint8_t nonce[CCR_NONCE_BYTES], const uint8_t *msg, size_t msglen,
    uint8_t **out, size_t *outlen);
/* Typed open: the caller supplies the expected epoch/type/slot from the
   director's plaintext routing fields; they are verified as part of the
   AD. Returns 1 and a malloc'd plaintext; 0 schema, -1 bad signature,
   -2 undecryptable. */
int ccr_open_ctrl_typed(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t exp_epoch, uint8_t exp_type, uint16_t exp_slot,
    const uint8_t author_pk[CCR_PK_BYTES], const uint8_t *in, size_t inlen,
    uint8_t **msg, size_t *msglen, uint16_t *got_epoch, uint8_t *got_type,
    uint16_t *got_slot);
/* Binary frames: payload = nonce ‖ ct ‖ tag ‖ sig with AD =
   "tpc-frame-v1" ‖ room ‖ epoch ‖ slot ‖ kind ‖ seq ‖ author_pk. */
int ccr_seal_frame(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES], const uint8_t *payload,
    size_t payloadlen, uint8_t **out, size_t *outlen);
int ccr_seal_frame_nonce(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES],
    const uint8_t nonce[CCR_NONCE_BYTES], const uint8_t *payload,
    size_t payloadlen, uint8_t **out, size_t *outlen);
int ccr_open_frame(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES], const uint8_t *in, size_t inlen,
    uint8_t **payload, size_t *payloadlen);
/* Eval record JSON: {"v":1,"slot":N,"seq":N,"body":"..."}. Body capped at
   CP_EVAL_BODY_MAX (256 KiB); seq fits in 2^53. Returns malloc'd text. */
char *ccr_eval_json(int slot, uint64_t seq, const char *body);
int ccr_eval_parse(const char *text, size_t len, int *slot, uint64_t *seq,
    char **body);
/* Profile record JSON: {"v":1,"nick":"..."} with optional "color".
   Nick is 1..32 bytes (semantic validation happens at apply time via
   collab_nick_check). */
char *ccr_profile_json(const char *nick, const char *color_or_null);
int ccr_profile_parse(const char *text, size_t len, char *nick,
    size_t nickcap, char *color, size_t colorcap);
/* Slider record JSON: {"v":1,"site":N,"value":V,"at_cycle":[n,d]}.
   Site is a slot-relative byte offset; at_cycle uses the protocol's
   rational-safe cycle pair. */
#define CCR_SLIDER_JSON_MAX 512
#define CCR_SLIDER_SEAL_BYTES (2+CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES)
#define CCR_SLIDER_WIRE_MAX (CCR_SLIDER_JSON_MAX+CCR_SLIDER_SEAL_BYTES)
#define CCR_SLIDER_B64_MAX ((CCR_SLIDER_WIRE_MAX*4+2)/3)
char *ccr_slider_json(int site, double value, uint64_t num, unsigned den);
int ccr_slider_parse(const char *text, size_t len, int *site, double *value,
    uint64_t *num, unsigned *den);
/* Short fingerprint for member lists: first 10 bytes of SHA-256(pk) as
   16 lowercase base32 chars (plus NUL). */
void ccr_fingerprint(const uint8_t pk[CCR_PK_BYTES], char out[17]);
/* Room and invite ids are 26-char base32 for 16 bytes. */
#define CCR_ROOM_ID_BYTES 16
#define CCR_INVITE_ID_BYTES 16
/* Invite certificates (§14.2). icert_body is exactly 90 bytes:
   "tpc-invite-v1" ‖ room(16) ‖ invite_id(16) ‖ ipk(32) ‖ role(1: 1=editor,
   2=listener) ‖ epoch(u16BE) ‖ expires(u64BE, unix s) ‖ max_uses(u16BE).
   msig is over "tpc-member-v1" ‖ room(16) ‖ invite_id(16) ‖ pk(32). */
typedef struct {
    uint8_t invite_id[CCR_INVITE_ID_BYTES];
    uint8_t ipk[CCR_PK_BYTES];
    int role;
    uint16_t epoch;
    uint64_t expires;
    uint16_t max_uses;
    uint8_t osig[CCR_SIG_BYTES];
} CollabInvite;
#define CCR_ICERT_BODY_BYTES 90
#define CCR_ROLE_EDITOR 1
#define CCR_ROLE_LISTENER 2
int ccr_owner_generate(uint8_t osk[CCR_SK_BYTES], uint8_t opk[CCR_PK_BYTES]);
int ccr_icert_body(const char *room_id, const uint8_t invite_id[16],
    const uint8_t ipk[CCR_PK_BYTES], int role, uint16_t epoch,
    uint64_t expires, uint16_t max_uses, uint8_t body[CCR_ICERT_BODY_BYTES]);
int ccr_invite_create(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    int role, uint16_t epoch, uint64_t expires, uint16_t max_uses,
    CollabInvite *out, uint8_t isk_out[CCR_SK_BYTES]);
/* Returns 1 when the whole chain holds: osig under opk, msig under ipk,
   role 1/2, epoch match, not expired at now, uses < max_uses. */
int ccr_invite_verify(const uint8_t opk[CCR_PK_BYTES], const char *room_id,
    const CollabInvite *invite, const uint8_t msig[CCR_SIG_BYTES],
    const uint8_t pk[CCR_PK_BYTES], uint64_t now, unsigned uses);
int ccr_invite_member_sign(const uint8_t isk[CCR_SK_BYTES],
    const char *room_id, const uint8_t invite_id[16],
    const uint8_t pk[CCR_PK_BYTES], uint8_t msig[CCR_SIG_BYTES]);
/* Tempo grants (Q2): osig over "tpc-tempo-v1" ‖ room(16) ‖ n(u16BE) ‖
   pk...(32 each). The director replaces the whole holder list. */
#define CCR_TEMPO_GRANT_AD "tpc-tempo-v1"
/* Rekey envelopes (§14.6): one crypto_box_seal copy of the new room key
   per remaining member; Ed25519 owner signature over the sorted entries. */
#define CCR_REKEY_SEALED_BYTES 80 /* 32-byte key + crypto_box_SEALBYTES */
typedef struct {
    uint32_t member;
    uint8_t sealed[CCR_REKEY_SEALED_BYTES];
    size_t len;
} CcrRekeyEntry;
int ccr_rekey_digest(const CcrRekeyEntry *entries, size_t n,
    uint8_t out[32]);
int ccr_rekey_sign(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    uint16_t epoch, const uint8_t digest[32],
    uint8_t sig[CCR_SIG_BYTES]);
int ccr_rekey_verify(const uint8_t opk[CCR_PK_BYTES], const char *room_id,
    uint16_t epoch, const uint8_t digest[32],
    const uint8_t sig[CCR_SIG_BYTES]);
int ccr_rekey_seal(const uint8_t room_key[CCR_KEY_BYTES],
    const uint8_t member_pk[CCR_PK_BYTES],
    uint8_t out[CCR_REKEY_SEALED_BYTES]);
int ccr_rekey_open(const uint8_t sk[CCR_SK_BYTES],
    const uint8_t sealed[CCR_REKEY_SEALED_BYTES],
    uint8_t out[CCR_KEY_BYTES]);
/* Kick certificate (§14.6): Ed25519 signature by the owner over
   "tpc-kick-v2" ‖ room(16 raw bytes) ‖ member_pk ‖ epoch_next(u16 BE) ‖ ban(u8). */
int ccr_kick_sign(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint16_t epoch_next, int ban,
    uint8_t sig[CCR_SIG_BYTES]);
int ccr_kick_verify(const uint8_t opk[CCR_PK_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint16_t epoch_next, int ban,
    const uint8_t sig[CCR_SIG_BYTES]);
int ccr_tempo_grant_sign(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    const uint8_t *pks, size_t n, uint8_t sig[CCR_SIG_BYTES]);
int ccr_tempo_grant_verify(const uint8_t opk[CCR_PK_BYTES],
    const char *room_id, const uint8_t *pks, size_t n,
    const uint8_t sig[CCR_SIG_BYTES]);
#endif
