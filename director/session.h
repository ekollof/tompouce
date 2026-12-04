#ifndef DIRECTOR_SESSION_H
#define DIRECTOR_SESSION_H
#include "room.h"
#include <stddef.h>
#include <stdint.h>
/* Single binary version string, reported by --version and /metrics. */
#define DIRECTOR_VERSION "0.1.0"
/* Maximum queued bytes per connection. The sweep also samples event-loop
   lag and refuses new joins when the loop is overloaded. */
#ifndef DIRECTOR_SESSION_TX_MAX
#define DIRECTOR_SESSION_TX_MAX (64u*1024u*1024u)
#endif
/* Hard transport cap; failed creates are closed with 1013 busy. */
#ifndef DIRECTOR_SESSIONS_MAX
#define DIRECTOR_SESSIONS_MAX 4096
#endif
struct lws;
/* Per-connection state. The room layer never sees sockets; this layer
   never interprets sealed payloads. */
typedef struct CpTx CpTx;
struct CpTx {
    uint8_t *data;
    size_t len;
    size_t sent;
    int binary;
    CpTx *next;
};
typedef struct {
    struct lws *wsi;
    int phase;
    int joined;
    int slider_echo;
    int doc_resync;
    uint64_t connected_us;
    uint64_t last_rx_us;
    uint8_t challenge[32];
    DirectorRoom *room;
    DirectorMember *member;
    /* Normalized source prefix captured at the WS upgrade, used only for
       ban policy. Never logged. */
    uint8_t peer_prefix[16];
    int has_peer_prefix;
    uint8_t *rx;
    size_t rx_len;
    size_t rx_cap;
    int rx_binary;
    int rx_oversize;
    DirectorBucket bucket;
    /* Last rate-limit error sent (errors throttled to 1/s, §13.6). */
    uint64_t last_rate_err_us;
    /* close_with() sets this; the lws callback returns -1 once the
       queued frames have flushed, since lws_close_reason() alone only
       sets the reason and never terminates the connection. */
    int close_requested;
    CpTx *tx_head;
    CpTx *tx_tail;
    size_t tx_bytes;
    int tx_failed;
    int close_code;
    const char *close_msg;
} DirectorSession;
typedef struct {
    const char *listen_host;
    int listen_port;
    uint8_t admission_key[32];
    int has_admission_key;
    const char *server_name;
    const char *server_version;
    const char *server_source;
    /* Opt-in user-sound blob store (§11.2, D6). Off unless --blob-store:
       the public instance never enables it. */
    int blob_store;
    /* Match the HTTP quota path: only a loopback peer's X-ClientIP /
       X-Forwarded-For is trusted for WS admission prefixes. */
    int trust_proxy;
} DirectorConfig;
void director_sessions_init(void);
unsigned director_session_count(void);
unsigned director_session_capacity(void);
/* Runtime caps, bounded by the compile-time maxima above. Values outside
   the accepted range leave that limit unchanged. */
void director_session_set_limits(unsigned max_connections,
    size_t max_queued_bytes);
size_t director_session_tx_max(void);
uint64_t director_uptime_s(void);
DirectorSession *director_session_create(struct lws *wsi);
void director_session_free(DirectorSession *session);
DirectorSession *director_session_lookup(struct lws *wsi);
/* Connection lost or explicit leave: broadcast presence, keep or drop the
   member record. */
void director_session_closed(DirectorSession *session, int keep_member);
/* Queue a control frame (text) or binary payload for writing. */
int director_session_send(DirectorSession *session, const char *text,
    size_t len);
int director_session_send_binary(DirectorSession *session, const uint8_t *data,
    size_t len);
/* Drain the TX queue. Returns 1 if more remains. */
int director_session_flush(DirectorSession *session);
/* Inbound bytes from the lws callback. */
void director_session_receive(DirectorSession *session, const uint8_t *data,
    size_t len, int binary, int first, int final,
    const DirectorConfig *config);
/* Periodic sweep: hello timeouts, pending tempo epochs, idle members. */
void director_session_sweep(uint64_t now_us, const DirectorConfig *config);
/* Fan-out helpers used by dispatch. */
void director_broadcast_text(DirectorRoom *room, DirectorSession *except,
    const char *text, size_t len);
void director_broadcast_binary(DirectorRoom *room, DirectorSession *except,
    const uint8_t *frame, size_t len);
#endif
