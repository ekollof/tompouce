#ifndef DIRECTOR_WEB_DEBUG_H
#define DIRECTOR_WEB_DEBUG_H
#include <libwebsockets.h>
#include <stddef.h>
#include <stdint.h>
/* Loopback-only operator introspection (§18.4, hosting.md §9). Served
   from a dedicated loopback-bound listener (--debug-listen), never
   forwarded by the front door, with no CORS and no-store. Read-only:
   room/member census, lobby mapping, epochs and counters. NEVER room
   keys (the director has none), resume tokens, sealed blobs, member
   certificates, nick plaintext or peer addresses. Room ids and lobby
   names are operator config from strict charsets, so no escaping. */
/* 1 when the numeric peer address is loopback (127/8 or ::1, including
   v4-mapped ::ffff:127/8). Anything else, unparseable or missing
   refuses. Fail closed: unknown means not loopback. */
int director_web_rip_loopback(const char *rip);
/* 1 when the peer of wsi is loopback. lws lookup failure refuses. */
int director_web_peer_loopback(struct lws *wsi);
/* malloc'd NUL-terminated room census JSON, or NULL on OOM/bad input.
   now_us anchors last_seen ages (future stamps read 0). */
char *director_web_debug_rooms(uint64_t now_us);
/* Minimal liveness body for the debug port itself. */
size_t director_web_debug_health(char *out, size_t cap);
/* Debug-only HTTP dispatch. Returns -1 when handled (caller closes),
   0 when the path is not a debug route. Non-loopback peers get 404. */
int director_web_debug(struct lws *wsi, const char *path);
#endif
