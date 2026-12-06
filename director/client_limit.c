/* Client address resolution behind an explicit loopback proxy, plus the
   per-prefix token buckets for room creation and PoW challenges. Single
   threaded: called from the lws loop. */
#include "client_limit.h"
#include <arpa/inet.h>
#include <libwebsockets.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#define QUOTA_CLIENTS_MAX 256
#define QUOTA_POW_BURST 30u
#define QUOTA_POW_INTERVAL_US (2ULL*1000000ULL)
#define QUOTA_CREATE_BURST 5u
#define QUOTA_CREATE_INTERVAL_US (17280ULL*1000000ULL)
#define QUOTA_CODE_BURST 5u
#define QUOTA_CODE_INTERVAL_US (12ULL*1000000ULL)
typedef struct {
    int used;
    uint8_t prefix[16];
    uint64_t last_us;
    uint64_t pow_credit;
    uint64_t create_credit;
    uint64_t code_credit;
} QuotaEntry;
static QuotaEntry quotas[QUOTA_CLIENTS_MAX];
static int addr_is_v4(const uint8_t addr[16]) {
    static const uint8_t mapped[12]={0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    return !memcmp(addr,mapped,sizeof(mapped));
}
static int addr_is_loopback(const uint8_t addr[16]) {
    static const uint8_t loop6[16]={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    if (addr_is_v4(addr)) return addr[12]==127;
    return !memcmp(addr,loop6,sizeof(loop6));
}
static int parse_one(const char *text, size_t len, DirectorClientAddr *out) {
    char buf[INET6_ADDRSTRLEN+8];
    struct in_addr v4;
    struct in6_addr v6;
    if (!text || !out) return 0;
    while (len && (text[0]==' ' || text[0]=='\t')) {
        text++;
        len--;
    }
    while (len && (text[len-1]==' ' || text[len-1]=='\t')) len--;
    if (len>=2 && text[0]=='[') {
        const char *close=memchr(text,']',len);
        if (!close || close!=text+len-1) return 0;
        text++;
        len=(size_t)(close-text);
    }
    if (!len || len>=sizeof(buf)) return 0;
    memcpy(buf,text,len);
    buf[len]=0;
    if (inet_pton(AF_INET6,buf,&v6)==1) {
        memcpy(out->addr,&v6,sizeof(v6));
        return 1;
    }
    if (inet_pton(AF_INET,buf,&v4)==1) {
        memset(out->addr,0,sizeof(out->addr));
        out->addr[10]=0xff;
        out->addr[11]=0xff;
        memcpy(out->addr+12,&v4,sizeof(v4));
        return 1;
    }
    return 0;
}
static int parse_forwarded(const char *forwarded, DirectorClientAddr *out) {
    const char *last, *p;
    if (!forwarded || !*forwarded) return 0;
    last=forwarded;
    for (p=forwarded;*p;p++)
        if (*p==',') last=p+1;
    return parse_one(last,strlen(last),out);
}
int director_client_addr_parse(const char *peer, const char *client_ip,
    const char *forwarded_for, int trust_proxy, DirectorClientAddr *out) {
    DirectorClientAddr peer_addr, candidate;
    if (!out || !peer || !parse_one(peer,strlen(peer),&peer_addr))
        return 0;
    if (trust_proxy && addr_is_loopback(peer_addr.addr)) {
        if (client_ip && *client_ip &&
            parse_one(client_ip,strlen(client_ip),&candidate)) {
            *out=candidate;
            return 1;
        }
        if (forwarded_for && *forwarded_for &&
            parse_forwarded(forwarded_for,&candidate)) {
            *out=candidate;
            return 1;
        }
    }
    *out=peer_addr;
    return 1;
}
int director_client_addr_wsi(struct lws *wsi, int trust_proxy,
    DirectorClientAddr *out) {
    char peer[64]="", client_ip[128]="", forwarded[512]="";
    int n;
    if (!wsi) return 0;
    (void)lws_get_peer_simple(wsi,peer,sizeof(peer));
    peer[sizeof(peer)-1]=0;
    /* A truncated proxy header is not authoritative: the visible tail
       could be attacker-controlled. Drop it and fall back to the peer. */
    n=lws_hdr_custom_copy(wsi,client_ip,sizeof(client_ip),"x-clientip:",
        11);
    if (n<=0 || n>=(int)sizeof(client_ip)) client_ip[0]=0;
    client_ip[sizeof(client_ip)-1]=0;
    n=lws_hdr_copy(wsi,forwarded,sizeof(forwarded),
        WSI_TOKEN_X_FORWARDED_FOR);
    if (n<=0 || n>=(int)sizeof(forwarded)) forwarded[0]=0;
    forwarded[sizeof(forwarded)-1]=0;
    return director_client_addr_parse(peer,client_ip,forwarded,trust_proxy,
        out);
}
void director_client_prefix(const DirectorClientAddr *addr, uint8_t out[16]) {
    if (!addr || !out) return;
    memcpy(out,addr->addr,sizeof(addr->addr));
    if (addr_is_v4(addr->addr))
        out[15]=0;
    else
        memset(out+7,0,9);
}
static uint64_t credit_add(uint64_t credit, uint64_t elapsed,
    uint64_t cap) {
    if (credit>=cap) return cap;
    if (elapsed>=cap-credit) return cap;
    return credit+elapsed;
}
static QuotaEntry *quota_find(const uint8_t prefix[16]) {
    unsigned i;
    for (i=0;i<QUOTA_CLIENTS_MAX;i++)
        if (quotas[i].used && !memcmp(quotas[i].prefix,prefix,16))
            return &quotas[i];
    return NULL;
}
static QuotaEntry *quota_alloc(const uint8_t prefix[16], uint64_t now_us) {
    unsigned i, slot=0;
    for (i=0;i<QUOTA_CLIENTS_MAX;i++) {
        if (!quotas[i].used) {
            slot=i;
            goto init;
        }
        if (quotas[i].last_us<quotas[slot].last_us) slot=i;
    }
init:
    memset(&quotas[slot],0,sizeof(quotas[slot]));
    quotas[slot].used=1;
    memcpy(quotas[slot].prefix,prefix,16);
    quotas[slot].last_us=now_us;
    quotas[slot].pow_credit=QUOTA_POW_BURST*QUOTA_POW_INTERVAL_US;
    quotas[slot].create_credit=QUOTA_CREATE_BURST*QUOTA_CREATE_INTERVAL_US;
    quotas[slot].code_credit=QUOTA_CODE_BURST*QUOTA_CODE_INTERVAL_US;
    return &quotas[slot];
}
static void quota_refill(QuotaEntry *entry, uint64_t now_us) {
    uint64_t elapsed=0;
    if (now_us>entry->last_us) {
        elapsed=now_us-entry->last_us;
        entry->last_us=now_us;
    }
    entry->pow_credit=credit_add(entry->pow_credit,elapsed,
        QUOTA_POW_BURST*QUOTA_POW_INTERVAL_US);
    entry->create_credit=credit_add(entry->create_credit,elapsed,
        QUOTA_CREATE_BURST*QUOTA_CREATE_INTERVAL_US);
    entry->code_credit=credit_add(entry->code_credit,elapsed,
        QUOTA_CODE_BURST*QUOTA_CODE_INTERVAL_US);
}
int director_quota_take(const DirectorClientAddr *addr, int kind,
    uint64_t now_us) {
    uint8_t prefix[16];
    QuotaEntry *entry;
    if (!addr || (kind!=DIRECTOR_QUOTA_POW &&
            kind!=DIRECTOR_QUOTA_ROOM_CREATE &&
            kind!=DIRECTOR_QUOTA_CODE_LOOKUP))
        return 0;
    director_client_prefix(addr,prefix);
    entry=quota_find(prefix);
    if (!entry) entry=quota_alloc(prefix,now_us);
    if (!entry) return 0;
    quota_refill(entry,now_us);
    if (kind==DIRECTOR_QUOTA_POW) {
        if (entry->pow_credit<QUOTA_POW_INTERVAL_US) return 0;
        entry->pow_credit-=QUOTA_POW_INTERVAL_US;
        return 1;
    }
    if (kind==DIRECTOR_QUOTA_CODE_LOOKUP) {
        if (entry->code_credit<QUOTA_CODE_INTERVAL_US) return 0;
        entry->code_credit-=QUOTA_CODE_INTERVAL_US;
        return 1;
    }
    if (entry->create_credit<QUOTA_CREATE_INTERVAL_US) return 0;
    entry->create_credit-=QUOTA_CREATE_INTERVAL_US;
    return 1;
}
void director_quota_reset(void) {
    memset(quotas,0,sizeof(quotas));
}
