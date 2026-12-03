/* /healthz: aggregate counts only, bounded JSON, static table untouched.
   The counting loop reads live room/session state, so the unit test
   stubs the two state accessors and asserts the formatter, the bounds
   and the routing; a live director proves the counts. */
#include "../director/web_http.c"
#include "../director/rate_limits.c"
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
    /* The static table claims neither status endpoint; the handler
       branches above web_route own them. */
    assert(!web_route("/healthz",&out) && !out);
    assert(!web_route("/healthz?x=1",&out) && !out);
    assert(!web_route("/metrics",&out) && !out);
    /* Room pages still route. */
    assert(web_route("/j/create",&out) && out);
    /* Metrics formatter: exact shape, all six kinds, no ids or names. */
    {
        char mbody[2048];
        uint64_t drops[RL_NKINDS]={0,1,2,3,4,5};
        size_t mn=director_web_metrics(mbody,sizeof(mbody),"0.1.0",
            3600u,2u,3u,1u,drops);
        assert(mn>0 && mn<sizeof(mbody));
        assert(mbody[mn]==0);
        assert(strstr(mbody,"tompouce_uptime_seconds 3600\n"));
        assert(strstr(mbody,"tompouce_rooms 2\n"));
        assert(strstr(mbody,"tompouce_members 3\n"));
        assert(strstr(mbody,"tompouce_connections 1\n"));
        assert(strstr(mbody,"tompouce_build_info{version=\"0.1.0\"} 1\n"));
        assert(strstr(mbody,"tompouce_rate_limit_drops_total{kind=\"eval\"} 0\n"));
        assert(strstr(mbody,"tompouce_rate_limit_drops_total{kind=\"ping\"} 2\n"));
        assert(strstr(mbody,"tompouce_rate_limit_drops_total{kind=\"invite\"} 5\n"));
        /* Bad version tokens and small buffers fail closed. */
        assert(director_web_metrics(mbody,sizeof(mbody),"0.1.0\nINJECT 1\n",
            0u,0u,0u,0u,drops)==0);
        assert(director_web_metrics(mbody,2047,"0.1.0",0u,0u,0u,0u,drops)==0);
        assert(director_web_metrics(NULL,sizeof(mbody),"0.1.0",0u,0u,0u,0u,drops)==0);
        assert(director_web_metrics(mbody,sizeof(mbody),"0.1.0",0u,0u,0u,0u,NULL)==0);
    }
    printf("health ok\n");
    return 0;
}
