#ifndef COLLAB_LAN_H
#define COLLAB_LAN_H
#include <stddef.h>
/* LAN discovery for Jam mode (docs/multiplayer.md §6.6).
   mDNS is the primary transport; a bounded UDP broadcast query on
   COLLAB_LAN_UDP_PORT is the fallback when multicast is unavailable or
   silent. Discovery carries only a node name, endpoint, protocol version and
   a session fingerprint. Room ids, keys, invite secrets and member data stay
   on the HTTP room-list endpoint or out of band. */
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

/* Node-name validation and a best-effort non-loopback IPv4 address. */
int collab_lan_name_ok(const char *name);
int collab_lan_default_address(char *out, size_t cap);

/* One announcer per process (the director). `host` must be a numeric LAN
   address. Returns 0 and fills err when neither mDNS nor the UDP fallback
   can bind; discovery is optional, so callers may continue without it. */
int collab_lan_announce_init(const char *name, const char *host, unsigned port,
    const char *fp, char *err, size_t errlen);
void collab_lan_announce_poll(void);
void collab_lan_announce_close(void);
int collab_lan_announce_active(void);

/* Blocking browser. Tries mDNS first, then the UDP fallback when mDNS
   produced no nodes. Returns the node count (0 when nothing answered) and
   fills err only when both transports are unavailable. */
int collab_lan_scan(CollabLanNode *out, int cap, int timeout_ms,
    char *err, size_t errlen);
#endif
