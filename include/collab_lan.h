#ifndef COLLAB_LAN_H
#define COLLAB_LAN_H
#include <stddef.h>
/* LAN discovery for Jam mode (docs/multiplayer.md §6.6).
   mDNS is the primary transport over IPv4 and IPv6; a bounded UDP query on
   COLLAB_LAN_UDP_PORT is the fallback when multicast is unavailable or
   silent. IPv6 has no broadcast address, so the fallback uses a dedicated
   link-local multicast group. Discovery carries only a node name, endpoint,
   protocol version and a session fingerprint. Room ids, keys, invite secrets
   and member data stay on the HTTP room-list endpoint or out of band. */
#define COLLAB_LAN_SERVICE "_tompouce-collab._tcp.local"
#define COLLAB_LAN_UDP_PORT 5354
#define COLLAB_LAN_NAME_MAX 48
#define COLLAB_LAN_FP_MAX 16
#define COLLAB_LAN_HOST_MAX 255
#define COLLAB_LAN_NODES_MAX 32
#define COLLAB_LAN_SOURCE_MDNS 1
#define COLLAB_LAN_SOURCE_UDP 2

typedef struct {
    char name[COLLAB_LAN_NAME_MAX+1];
    char host[COLLAB_LAN_HOST_MAX+1];
    unsigned port;
    char fp[COLLAB_LAN_FP_MAX+1];
    int source;
} CollabLanNode;

/* Node-name validation and a numeric LAN address check. IPv4 loopback,
   RFC 1918 and link-local; IPv6 loopback, link-local and ULA. Link-local
   hosts may carry a zone suffix (`fe80::1%eth0`). */
int collab_lan_name_ok(const char *name);
int collab_lan_host_ok(const char *host);
int collab_lan_host_is_v6(const char *host);
int collab_lan_url_host(const char *host, char *out, size_t cap);
int collab_lan_default_address(char *out, size_t cap);
int collab_lan_default_address6(char *out, size_t cap);

/* One announcer per process (the director). `host` must be a numeric LAN
   address. Returns 0 and fills err when neither mDNS nor the UDP fallback
   can bind; discovery is optional, so callers may continue without it. */
int collab_lan_announce_init(const char *name, const char *host, unsigned port,
    const char *fp, char *err, size_t errlen);
int collab_lan_announce_init_dual(const char *name, const char *host4,
    const char *host6, unsigned port, const char *fp, char *err, size_t errlen);
/* Change the advertised name without dropping the announcer sockets.
   Rebuilds both mDNS records and announces immediately. */
int collab_lan_announce_rename(const char *name, char *err, size_t errlen);
void collab_lan_announce_poll(void);
/* Borrowed nonblocking discovery descriptors, or -1 when unavailable. */
int collab_lan_announce_fd(int source);
void collab_lan_announce_close(void);
int collab_lan_announce_active(void);

/* Blocking browser. Probes mDNS and UDP concurrently, flattening announcements
   with the same fingerprint and port into one node. mDNS is preferred over
   UDP, then IPv4 over IPv6. Returns the node count (0 when nothing answered)
   and fills err only when both transports are unavailable. */
int collab_lan_scan(CollabLanNode *out, int cap, int timeout_ms,
    char *err, size_t errlen);
#endif
