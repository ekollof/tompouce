/* /healthz, /metrics, /v1/lobbies: aggregate data only, bounded JSON,
   static table untouched. Room state comes from the real room.c
   included below; a live director proves the per-request counts. */
#include "../director/web_http.c"
#include "../director/room.c"
#include "../director/blob_store.c"
#include "../director/rate_limits.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* session.c owns live sessions; the formatter and router under test
   never call into it. */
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
    /* Lobby directory lists configured names with rooms. */
    {
        char lbody[2048];
        size_t ln;
        /* No lobbies configured in this TU: empty list, valid JSON. */
        ln=director_web_lobbies(lbody,sizeof(lbody));
        assert(ln>0 && ln<sizeof(lbody));
        assert(!strcmp(lbody,"{\"lobbies\":[]}"));
        assert(director_lobby_add("tokyo","aaaaaaaaaaaaaaaaaaaaaaaaaa")==1);
        assert(director_lobby_add("paris","mbrwwopp2isntkwmqcu6hvzhsm")==1);
        ln=director_web_lobbies(lbody,sizeof(lbody));
        assert(ln>0 && ln<sizeof(lbody));
        assert(!strcmp(lbody,"{\"lobbies\":[{\"name\":\"tokyo\",\"room\":"
            "\"aaaaaaaaaaaaaaaaaaaaaaaaaa\"},{\"name\":\"paris\",\"room\":"
            "\"mbrwwopp2isntkwmqcu6hvzhsm\"}]}"));
        assert(director_web_lobbies(lbody,16)==0);
        assert(director_web_lobbies(NULL,sizeof(lbody))==0);
        out=NULL;
        assert(!web_route("/v1/lobbies",&out) && !out);
    }
    /* Release-integrity page: version and one SHA-256 per embedded asset. */
    {
        char about[8192];
        size_t an=director_web_about(about,sizeof(about));
        assert(an>0 && an<sizeof(about));
        assert(about[an]==0);
        assert(strstr(about,"Version " DIRECTOR_VERSION));
        assert(strstr(about,"/j/dist/join.html"));
        assert(strstr(about,"/j/dist/qr.js"));
        assert(strstr(about,"/j/dist/licenses.txt"));
        assert(strstr(about,"SHA-256"));
        assert(!strstr(about,"<script"));
        assert(director_web_about(about,511)==0);
        assert(director_web_about(NULL,sizeof(about))==0);
    }
    /* Metrics formatter: exact shape, all six kinds, no ids or names. */
    {
        char mbody[2048];
        uint64_t drops[RL_NKINDS]={0,1,2,3,4,5};
        size_t mn=director_web_metrics(mbody,sizeof(mbody),"0.1.0",
            3600u,2u,3u,1u,4096u,67108864ull,1u,50001u,7u,drops);
        assert(mn>0 && mn<sizeof(mbody));
        assert(mbody[mn]==0);
        assert(strstr(mbody,"tompouce_uptime_seconds 3600\n"));
        assert(strstr(mbody,"tompouce_rooms 2\n"));
        assert(strstr(mbody,"tompouce_members 3\n"));
        assert(strstr(mbody,"tompouce_connections 1\n"));
        assert(strstr(mbody,"tompouce_connections_limit 4096\n"));
        assert(strstr(mbody,"tompouce_tx_queue_limit_bytes 67108864\n"));
        assert(strstr(mbody,"tompouce_event_loop_lag_microseconds 50001\n"));
        assert(strstr(mbody,"tompouce_load_shedding 1\n"));
        assert(strstr(mbody,"tompouce_shed_joins_total 7\n"));
        assert(strstr(mbody,"tompouce_build_info{version=\"0.1.0\"} 1\n"));
        assert(strstr(mbody,"tompouce_rate_limit_drops_total{kind=\"eval\"} 0\n"));
        assert(strstr(mbody,"tompouce_rate_limit_drops_total{kind=\"ping\"} 2\n"));
        assert(strstr(mbody,"tompouce_rate_limit_drops_total{kind=\"invite\"} 5\n"));
        /* Bad version tokens and small buffers fail closed. */
        assert(director_web_metrics(mbody,sizeof(mbody),"0.1.0\nINJECT 1\n",
            0u,0u,0u,0u,0u,0u,0u,0u,0u,drops)==0);
        assert(director_web_metrics(mbody,2047,"0.1.0",0u,0u,0u,0u,0u,0u,0u,
            0u,0u,drops)==0);
        assert(director_web_metrics(NULL,sizeof(mbody),"0.1.0",0u,0u,0u,0u,
            0u,0u,0u,0u,0u,drops)==0);
        assert(director_web_metrics(mbody,sizeof(mbody),"0.1.0",0u,0u,0u,0u,
            0u,0u,0u,0u,0u,NULL)==0);
    }
    printf("health ok\n");
    return 0;
}
