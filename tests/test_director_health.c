/* /healthz routing: a constant public response for monitoring. No room
   ids, no keys, no version output; query strings are stripped and never
   reflected. No HTTP or engine. */
#include "../director/web_http.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    const WebAsset *out=NULL;
    static const char body[]="{\"status\":\"ok\"}";
    assert(web_route("/healthz",&out) && out);
    assert(!strcmp(out->path,"/healthz"));
    assert(!strcmp(out->type,"application/json"));
    assert(out->len==sizeof(body)-1 && !memcmp(out->data,body,sizeof(body)-1));
    /* Query strings are ignored, not reflected. */
    out=NULL;
    assert(web_route("/healthz?x=1",&out) && out);
    assert(out->len==sizeof(body)-1 && !memcmp(out->data,body,sizeof(body)-1));
    /* Near misses fail closed. */
    out=NULL;
    assert(!web_route("/healthz/",&out) && !out);
    assert(!web_route("/HEALTHZ",&out) && !out);
    assert(!web_route("/metrics",&out) && !out);
    assert(!web_route("/j/healthz",&out) && !out);
    /* Room pages still route. */
    out=NULL;
    assert(web_route("/j/create",&out) && out);
    printf("health ok\n");
    return 0;
}
