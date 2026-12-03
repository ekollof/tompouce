#ifndef DIRECTOR_WEB_HTTP_H
#define DIRECTOR_WEB_HTTP_H
#include <libwebsockets.h>
/* Static Jam web pages embedded in the director (§6.4). Serves /j/<room>,
   /j/create, /j/owner and the /j/dist/ files with the full CSP header set,
   plus the constant public /healthz response. Returns
   0 when the path is not a web-collab route so the blob endpoint can
   handle its own paths. */
int director_web_http(struct lws *wsi, enum lws_callback_reasons reason,
    void *in, size_t len);
#endif
