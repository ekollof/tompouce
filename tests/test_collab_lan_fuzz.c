/* Dedicated mDNS/UDP discovery parser fuzz (docs/multiplayer.md §17.4).
   Includes the implementation so the static DNS readers, response parser
   and UDP JSON path are exercised directly with random and mutated
   packets. No network traffic is generated; the announcer is used only to
   obtain one valid mDNS seed packet before it is closed. */
#include "../src/collab_lan.c"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LAN_FUZZ_MAX_FRAMES 200000
static uint64_t fuzz_state=0x243f6a8885a308d3ULL;
static uint32_t fuzz_rnd(void) {
    fuzz_state^=fuzz_state>>12;
    fuzz_state^=fuzz_state<<25;
    fuzz_state^=fuzz_state>>27;
    return (uint32_t)((fuzz_state*2685821657736338717ULL)>>32);
}
static void mutate_seed(const uint8_t *seed, size_t seed_len, uint8_t *out,
    size_t cap, size_t *out_len) {
    size_t len=seed_len<cap?seed_len:cap;
    unsigned changes;
    if (len) memcpy(out,seed,len);
    changes=1+(fuzz_rnd()%12);
    while (changes--) {
        unsigned op=fuzz_rnd()%4;
        if (op==0 && len) {
            out[fuzz_rnd()%len]^=(uint8_t)(1u<<(fuzz_rnd()%8));
        } else if (op==1 && len) {
            out[fuzz_rnd()%len]=(uint8_t)fuzz_rnd();
        } else if (op==2 && len) {
            len=fuzz_rnd()%(len+1);
        } else if (len+1<cap) {
            size_t at=fuzz_rnd()%(len+1);
            memmove(out+at+1,out+at,len-at);
            out[at]=(uint8_t)fuzz_rnd();
            len++;
        }
    }
    *out_len=len;
}
int main(void) {
    static uint8_t seed[LAN_PACKET_MAX];
    uint8_t buf[LAN_PACKET_MAX];
    CollabLanNode nodes[8];
    struct sockaddr_storage from;
    struct sockaddr_in *v4=(struct sockaddr_in *)&from;
    struct sockaddr_in6 *v6=(struct sockaddr_in6 *)&from;
    char err[256]="";
    size_t seed_len=0;
    uint64_t frames=LAN_FUZZ_MAX_FRAMES;
    double seconds=0.0, started;
    unsigned long accepted=0, json_seen=0;
    uint64_t done=0;
    const char *env;
    if (collab_lan_announce_init_dual("fuzz-node","127.0.0.1",NULL,7420,
            "abcdefghijklmnop",err,sizeof(err))) {
        if (ann4.len) {
            seed_len=ann4.len;
            memcpy(seed,ann4.packet,seed_len);
        }
        collab_lan_announce_close();
    }
    memset(&from,0,sizeof(from));
    v4->sin_family=AF_INET;
    v4->sin_port=htons(5353);
    assert(inet_pton(AF_INET,"127.0.0.1",&v4->sin_addr)==1);
    env=getenv("TOMPOUCE_LAN_FUZZ_FRAMES");
    if (env && *env) frames=strtoull(env,NULL,10);
    env=getenv("TOMPOUCE_LAN_FUZZ_SECONDS");
    if (env && *env) seconds=strtod(env,NULL);
    started=mono_now();
    for (uint64_t n=0;seconds>0.0?mono_now()-started<seconds:n<frames;
            n++,done++) {
        size_t len;
        int out_n=0, udp_n=0;
        CollabLanNode udp_nodes[8];
        cJSON *json;
        if (seed_len && (fuzz_rnd()%3)) {
            mutate_seed(seed,seed_len,buf,sizeof(buf),&len);
        } else {
            len=fuzz_rnd()%sizeof(buf);
            for (size_t i=0;i<len;i++) buf[i]=(uint8_t)fuzz_rnd();
        }
        if ((n&1)==0) {
            memset(&from,0,sizeof(from));
            v6->sin6_family=AF_INET6;
            v6->sin6_port=htons(5353);
            v6->sin6_addr=in6addr_loopback;
        } else {
            memset(&from,0,sizeof(from));
            v4->sin_family=AF_INET;
            v4->sin_port=htons(5353);
            v4->sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        }
        if (parse_response(buf,len,&from,nodes,8,&out_n)) accepted++;
        assert(out_n>=0 && out_n<=8);
        (void)is_service_query(buf,len);
        parse_udp_node(buf,len,&from,udp_nodes,8,&udp_n);
        assert(udp_n>=0 && udp_n<=8);
        json=parse_udp_json(buf,len);
        if (json) {
            json_seen++;
            cJSON_Delete(json);
        }
    }
    printf("lan fuzz ok: %llu frames accepted=%lu json=%lu seed=%zu\n",
        (unsigned long long)done,accepted,json_seen,seed_len);
    return 0;
}
