#ifndef DIRECTOR_WEB_API_H
#define DIRECTOR_WEB_API_H
#include <libwebsockets.h>
/* Owner-authenticated web console API (§6.4, §7): challenge, invite
   create/revoke and room lock. The director verifies an Ed25519 signature
   from the room owner key; the browser never sends the owner seed. */
#define DIRECTOR_API_CHALLENGE_BYTES 32
/* GET /v1/owner-challenge?room=<id> -> {challenge:<base64url>} */
int director_web_api(struct lws *wsi, enum lws_callback_reasons reason,
    const char *uri, const void *in, size_t len);
void director_web_api_reset(void);
/* Honor X-ClientIP / X-Forwarded-For only from a loopback TCP peer and
   apply per-prefix PoW/creation quotas. Off unless --trust-proxy. */
void director_web_api_set_trust_proxy(int on);
/* 0 open-pow, 1 closed; closed refuses /v1/pow and /v1/rooms. */
void director_web_api_set_room_creation(int mode);
void director_web_api_set_lan(int on);
int director_lan_request_ok(struct lws *wsi);
int director_web_api_verify_invite(const uint8_t opk[32],
    const uint8_t challenge[32], const char *room, const char *id,
    const uint8_t ipk[32], int role, uint64_t ttl, uint32_t uses,
    uint16_t epoch, const uint8_t sig[64]);
int director_web_api_verify_revoke(const uint8_t opk[32],
    const uint8_t challenge[32], const char *room, const char *id,
    const uint8_t sig[64]);
int director_web_api_verify_lock(const uint8_t opk[32],
    const uint8_t challenge[32], const char *room, int locked,
    const uint8_t sig[64]);
#endif
