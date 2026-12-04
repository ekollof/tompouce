#ifndef DIRECTOR_WEB_HTTP_H
#define DIRECTOR_WEB_HTTP_H
#include <libwebsockets.h>
#include <stddef.h>
/* Static Jam web pages embedded in the director (§6.4). Serves /j/<room>,
   /j/create, /j/owner and the /j/dist/ files with the full CSP header set,
   plus the /healthz aggregate-counts JSON. Returns
   0 when the path is not a web-collab route so the blob endpoint can
   handle its own paths. */
size_t director_web_health(char *out, size_t cap, unsigned rooms,
    unsigned members, unsigned connections);
size_t director_web_metrics(char *out, size_t cap, const char *version,
    uint64_t uptime_s, unsigned rooms, unsigned members,
    unsigned connections, unsigned connections_limit,
    uint64_t queue_limit, int shedding, uint64_t lag_us,
    uint64_t refused_joins, const uint64_t *drops);
/* Public lobby directory: configured names with room ids, for clients
   to offer named joins. Names are operator config from the same strict
   charset as the id grammar, so no escaping is needed. */
size_t director_web_lobbies(char *out, size_t cap);
/* Public release-integrity page: version and SHA-256 of each embedded
   Jam web asset. */
size_t director_web_about(char *out, size_t cap);
int director_web_http(struct lws *wsi, enum lws_callback_reasons reason,
    void *in, size_t len);
#endif
