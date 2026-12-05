#ifndef COLLAB_LINK_H
#define COLLAB_LINK_H
#include <stddef.h>
#include <stdint.h>
#define CL_LINK_MAX 2048
#define CL_HOST_MAX 255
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
#endif
