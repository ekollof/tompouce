#ifndef DIRECTOR_BLOB_HTTP_H
#define DIRECTOR_BLOB_HTTP_H
#include <libwebsockets.h>
/* HTTP blob endpoint (§11.2): PUT/GET /v1/blob/<id>?room=<room> with
   `Authorization: Bearer <base64 resume token>`. Ciphertext only; the
   resume check never consumes the token. Disabled store, bad auth and
   misses all read as 404/401 with no distinguishing detail. Returns the
   lws callback value (nonzero closes the connection). Non-blob paths
   return 0 for default handling. */
int director_blob_http(struct lws *wsi, enum lws_callback_reasons reason,
    void *in, size_t len);
#endif
