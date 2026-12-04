#ifndef DIRECTOR_CLIENT_LIMIT_H
#define DIRECTOR_CLIENT_LIMIT_H
#include <stdint.h>
struct lws;
/* Canonical client address: IPv4 is stored IPv4-mapped in 16 bytes. */
typedef struct {
    uint8_t addr[16];
} DirectorClientAddr;
enum {
    DIRECTOR_QUOTA_POW=0,
    DIRECTOR_QUOTA_ROOM_CREATE=1,
    DIRECTOR_QUOTA_CODE_LOOKUP=2
};
/* Resolve the effective client address. Proxy headers are honored only
   for a loopback TCP peer when trust_proxy is nonzero: X-ClientIP first,
   then the last X-Forwarded-For token. Otherwise the peer address wins. */
int director_client_addr_parse(const char *peer, const char *client_ip,
    const char *forwarded_for, int trust_proxy, DirectorClientAddr *out);
int director_client_addr_wsi(struct lws *wsi, int trust_proxy,
    DirectorClientAddr *out);
/* Normalize to the quota prefix: /24 for IPv4, /56 for IPv6. */
void director_client_prefix(const DirectorClientAddr *addr, uint8_t out[16]);
/* Per-prefix token buckets: /24 for IPv4, /56 for IPv6. */
int director_quota_take(const DirectorClientAddr *addr, int kind,
    uint64_t now_us);
void director_quota_reset(void);
#endif
