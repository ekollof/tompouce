/* /healthz: aggregate counts only, bounded JSON, static table untouched.
   The counting loop reads live room/session state, so the unit test
   stubs the two state accessors and asserts the formatter, the bounds
   and the routing; a live director proves the counts. */
#include "../director/web_http.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* Linker stubs: the formatter and router under test never call these. */
DirectorRoom *director_room_at(unsigned i) {
    (void)i;
    return NULL;
}
unsigned director_session_count(void) {
    return 0;
}
int main(void) {
    const WebAsset *out=NULL;
    char body[128];
    size_t n;
    unsigned rooms,members,conns;
    /* Exact shape for given counts. */
    n=director_web_health(body,sizeof(body),2,3,1);
    assert(n==sizeof("{\"status\":\"ok\",\"rooms\":2,\"members\":3,\"connections\":1}")-1);
    assert(!strcmp(body,"{\"status\":\"ok\",\"rooms\":2,\"members\":3,\"connections\":1}"));
    /* Max uint32 values still fit and parse back. */
    n=director_web_health(body,sizeof(body),4294967295u,4294967295u,4294967295u);
    assert(n>0 && n<sizeof(body));
    assert(body[n]==0);
    assert(sscanf(body,"{\"status\":\"ok\",\"rooms\":%u,\"members\":%u,\"connections\":%u}",
        &rooms,&members,&conns)==3);
    assert(rooms==4294967295u && members==4294967295u && conns==4294967295u);
    /* Undersized or missing buffers fail closed. */
    assert(director_web_health(body,127,1,1,1)==0);
    assert(director_web_health(NULL,sizeof(body),1,1,1)==0);
    /* The static table no longer claims /healthz; the handler branch
       above web_route owns it. */
    assert(!web_route("/healthz",&out) && !out);
    assert(!web_route("/healthz?x=1",&out) && !out);
    /* Room pages still route. */
    assert(web_route("/j/create",&out) && out);
    printf("health ok\n");
    return 0;
}
