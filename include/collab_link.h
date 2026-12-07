#ifndef COLLAB_LINK_H
#define COLLAB_LINK_H
#include <stddef.h>
#include <stdint.h>
#define CL_LINK_MAX 2048
#define CL_HOST_MAX 255
/* Short join code and passphrase (§14.4): 12 code symbols shown 4-4-4
   and 16 passphrase symbols shown 4-4-4-4, from the 32-symbol alphabet
   without 0/O/1/I. */
#define CL_CODE_LEN 14
#define CL_PASS_LEN 19
#define CL_CODE_W_MAX 512
#define CL_CODE_W_V1 155u
#define CL_CODE_W_V2 171u
#define CL_CODE_MEMLIMIT (128u*1024u*1024u)
#define CL_CODE_OPS 3u
typedef struct {
    uint8_t w[CL_CODE_W_MAX];
    size_t wlen;
    uint8_t salt[16];
    uint32_t memlimit;
    unsigned ops;
    int argon2id;
} CollabCodeBlob;
/* The two pieces the owner shares out of band. */
typedef struct {
    char code[CL_CODE_LEN+1];
    char passphrase[CL_PASS_LEN+1];
} CollabInviteCode;
typedef enum {
    COLLAB_LINK_INVITE=1,
    COLLAB_LINK_OWNER=2,
    COLLAB_LINK_LOBBY=3
} CollabLinkKind;
/* Parsed invite/owner/lobby link. Secrets are binary and must be cleared
   with cl_link_clear(). Invite links always expand i to a 64-byte Ed25519
   secret key; owner links retain the 32-byte owner seed. Lobby links carry
   no secret material at all: anyone may join, nothing is encrypted. */
typedef struct {
    CollabLinkKind kind;
    char host[CL_HOST_MAX+1];
    unsigned port;
    char room[27];
    uint8_t opk[32];
    uint8_t invite_id[16];
    uint8_t isk[64];
    uint8_t room_key[32];
    uint16_t epoch;
    uint8_t owner_seed[32];
    /* 1 for http:// / ws:// LAN links (and native links carrying p=1);
       0 for https:// / wss://. */
    int plaintext;
} CollabLink;
/* Strict parser. The _n form rejects embedded NUL bytes; cl_parse_link is the
   ordinary NUL-terminated wrapper. No I/O and no shell/URL library fallback. */
int cl_parse_link_n(const char *text, size_t len, CollabLink *out,
    char *err, size_t errlen);
int cl_parse_link(const char *text, CollabLink *out, char *err, size_t errlen);
int cl_host_ok(const char *text, size_t len);
int cl_parse_authority(const char *text, size_t len, char *host,
    size_t host_cap, unsigned default_port, unsigned *port);
/* Build a canonical HTTP(S) link, or tompouce://join/ when custom_scheme is
   nonzero. Returns the written length (without NUL), or 0 on error. */
size_t cl_build_link(const CollabLink *link, int custom_scheme, char *out,
    size_t cap);
/* Non-secret consent summary: host/port, room, owner fingerprint and role
   (lobbies instead warn that they are public and reset when empty). */
int cl_describe_link(const CollabLink *link, char *out, size_t cap);
void cl_link_clear(CollabLink *link);
/* Generate a canonical code (4-4-4) and passphrase (4-4-4-4). */
int cl_code_generate(char code[CL_CODE_LEN+1],
    char passphrase[CL_PASS_LEN+1]);
/* Normalize typed input: strip spaces/hyphens, fold to uppercase and
   require exactly 12 (code) or 16 (passphrase) alphabet symbols. Writes
   the canonical 4-4-4 / 4-4-4-4 text. */
int cl_code_normalize(const char *in, char *out, size_t cap, int passphrase);
/* Wrap the invite fields in a passphrase blob. The link must be an
   invite with room, opk, invite_id, isk, room_key and epoch set. */
int cl_code_wrap(const CollabLink *link, const char *code,
    const char *passphrase, CollabCodeBlob *out, char *err, size_t errlen);
/* Unwrap into link; the caller presets room, host, port and plaintext.
   Refuses non-Argon2id13 blobs and KDF parameters outside the brief. */
int cl_code_unwrap(const CollabCodeBlob *blob, const char *code,
    const char *passphrase, CollabLink *link, char *err, size_t errlen);
#endif
