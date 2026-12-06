#ifndef DIRECTOR_CODES_H
#define DIRECTOR_CODES_H
#include <stddef.h>
#include <stdint.h>
#include <libwebsockets.h>
/* Join-code wrapped invite store (§14.4). The director holds only the
   passphrase-wrapped blob, its KDF parameters and the room; it never sees
   the passphrase, derived key or invite payload. Memory-only, bounded,
   single-threaded (lws loop). */
#define DIRECTOR_CODE_LEN 14
#define DIRECTOR_CODE_W_MAX 512
#define DIRECTOR_CODE_MAX 256
typedef struct {
    int used;
    char code[DIRECTOR_CODE_LEN+1];
    char room[27];
    char invite_id[27];
    uint8_t w[DIRECTOR_CODE_W_MAX];
    size_t wlen;
    uint8_t salt[16];
    uint32_t memlimit;
    unsigned ops;
} DirectorCode;
/* Add or replace one code. Returns 0 on bad code/room/invite/w/salt,
   overly large input or no slot; 1 on success. The client supplies the
   salt used to wrap the blob. */
int director_code_add(const char *room, const char *invite_id,
    const char *code, const uint8_t *w, size_t wlen,
    const uint8_t salt[16], uint32_t memlimit, unsigned ops);
/* Lookup by validated code. Returns NULL for unknown codes. */
const DirectorCode *director_code_find(const char *code);
/* Valid code alphabet: 32 chars, no 0/O/1/I, 4-4-4 presentation. */
int director_code_valid(const char *code);
/* Serve GET /v1/codes/<code> as JSON; unknown codes get an
   indistinguishable decoy. Returns nonzero when the path was handled. */
int director_codes_http(struct lws *wsi, enum lws_callback_reasons reason,
    const char *uri);
/* Match the HTTP quota path: honor X-ClientIP/X-Forwarded-For only when
   the TCP peer is a trusted loopback proxy. */
void director_codes_set_trust_proxy(int on);
void director_codes_reset(void);
#endif
