#define _GNU_SOURCE
#include "collab_lan.h"
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <limits.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LAN_MDNS_PORT 5353
#define LAN_MDNS_GROUP4 "224.0.0.251"
#define LAN_MDNS_GROUP6 "ff02::fb"
#define LAN_UDP_GROUP6 "ff02::746f:6d70"
#define LAN_PACKET_MAX 2048
#define LAN_INSTANCE_MAX 255
#define LAN_RECORDS_MAX 64
#define LAN_PTR_MAX 8
#define LAN_REPLY_LIMIT 20
#define LAN_DRAIN_LIMIT 32
#define LAN_ANNOUNCE_SECONDS 60.0
#define LAN_ZONE_MAX 32
#define LAN_INTERFACES_MAX 16

typedef struct {
    char name[LAN_INSTANCE_MAX+1];
    char target[LAN_INSTANCE_MAX+1];
    char label[COLLAB_LAN_NAME_MAX+1];
    char fp[COLLAB_LAN_FP_MAX+1];
    char addr[64];
    unsigned port;
    int type;
    int has_srv;
    int has_a;
} LanRecord;

static int mdns_fd=-1;
static int udp_fd=-1;
static int ann_active=0;
typedef struct {
    char host[COLLAB_LAN_HOST_MAX+1];
    unsigned ifindex;
    uint8_t packet[LAN_PACKET_MAX];
    size_t len;
    struct sockaddr_storage source;
} LanEndpoint;
static LanEndpoint ann4, ann6;
static char ann_name[COLLAB_LAN_NAME_MAX+1];
static char ann_fp[COLLAB_LAN_FP_MAX+1];
static char ann_host4[COLLAB_LAN_HOST_MAX+1];
static char ann_host6[COLLAB_LAN_HOST_MAX+1];
static unsigned ann_port;
static double next_announce;
static double reply_window;
static unsigned reply_count;

static double mono_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)!=0) return 0.0;
    return (double)ts.tv_sec+(double)ts.tv_nsec/1000000000.0;
}

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0]<<8)|p[1]);
}

static void put16(uint8_t *p, uint16_t v) {
    p[0]=(uint8_t)(v>>8);
    p[1]=(uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)(v>>24);
    p[1]=(uint8_t)(v>>16);
    p[2]=(uint8_t)(v>>8);
    p[3]=(uint8_t)v;
}


int collab_lan_name_ok(const char *name) {
    size_t n, i;
    if (!name || !*name) return 0;
    n=strlen(name);
    if (n>COLLAB_LAN_NAME_MAX) return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)name[i];
        if (c<0x20 || c==0x7f || c=='.' || c=='\\') return 0;
    }
    return 1;
}

static int fingerprint_ok(const char *fp) {
    return fp && strlen(fp)==COLLAB_LAN_FP_MAX &&
        strspn(fp,"abcdefghijklmnopqrstuvwxyz234567")==COLLAB_LAN_FP_MAX;
}

static int zone_ok(const char *zone) {
    size_t i, n;
    if (!zone || !*zone) return 0;
    n=strlen(zone);
    if (n>LAN_ZONE_MAX) return 0;
    for (i=0;i<n;i++) {
        char c=zone[i];
        if (!((c>='a' && c<='z') || (c>='A' && c<='Z') ||
              (c>='0' && c<='9') || c=='.' || c=='_' || c=='-'))
            return 0;
    }
    return 1;
}

/* Split `fe80::1%eth0` into its numeric address and optional zone. */
static int host_split(const char *host, char *base, size_t basecap,
    char *zone, size_t zonecap) {
    const char *pct;
    size_t n;
    if (!host || !base || !basecap) return 0;
    pct=strchr(host,'%');
    n=pct?(size_t)(pct-host):strlen(host);
    if (!n || n>=basecap) return 0;
    memcpy(base,host,n);
    base[n]=0;
    if (zone && zonecap) zone[0]=0;
    if (pct) {
        if (!zone || !zonecap || !zone_ok(pct+1)) return 0;
        snprintf(zone,zonecap,"%s",pct+1);
    }
    return 1;
}

static int resolve_numeric_host(const char *host,
    struct sockaddr_storage *ss, socklen_t *len) {
    char base[INET6_ADDRSTRLEN];
    char zone[LAN_ZONE_MAX+1];
    struct sockaddr_in v4={.sin_family=AF_INET};
    struct sockaddr_in6 v6={.sin6_family=AF_INET6};
    if (!host || !ss || !len ||
        !host_split(host,base,sizeof(base),zone,sizeof(zone)))
        return 0;
    if (zone[0]) {
        unsigned idx=if_nametoindex(zone);
        if (!idx) {
            char *end=NULL;
            unsigned long v=strtoul(zone,&end,10);
            if (*end || !v || v>UINT_MAX ||
                strspn(zone,"0123456789")!=strlen(zone)) return 0;
            idx=(unsigned)v;
        }
        v6.sin6_scope_id=idx;
    }
    memset(ss,0,sizeof(*ss));
    if (!zone[0] && inet_pton(AF_INET,base,&v4.sin_addr)==1) {
        memcpy(ss,&v4,sizeof(v4));
        *len=sizeof(v4);
        return 1;
    }
    if (inet_pton(AF_INET6,base,&v6.sin6_addr)!=1 ||
        (zone[0] && !IN6_IS_ADDR_LINKLOCAL(&v6.sin6_addr))) return 0;
    memcpy(ss,&v6,sizeof(v6));
    *len=sizeof(v6);
    return 1;
}

static int ipv4_lan(uint32_t ip) {
    return (ip>>24)==10 || (ip>>24)==127 || (ip>>20)==0xac1 ||
        (ip>>16)==0xc0a8 || (ip>>16)==0xa9fe;
}

static int ipv6_lan(const struct in6_addr *addr) {
    return IN6_IS_ADDR_LOOPBACK(addr) || IN6_IS_ADDR_LINKLOCAL(addr) ||
        (addr->s6_addr[0]&0xfe)==0xfc;
}

static int sockaddr_is_v4(const struct sockaddr_storage *ss) {
    if (!ss) return 0;
    if (ss->ss_family==AF_INET) return 1;
    if (ss->ss_family==AF_INET6) {
        const struct sockaddr_in6 *sin6=(const struct sockaddr_in6 *)ss;
        return IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr);
    }
    return 0;
}

static int sockaddr_v4_addr(const struct sockaddr_storage *ss,
    struct in_addr *out) {
    if (!ss || !out) return 0;
    if (ss->ss_family==AF_INET) {
        *out=((const struct sockaddr_in *)ss)->sin_addr;
        return 1;
    }
    if (ss->ss_family==AF_INET6) {
        const struct sockaddr_in6 *sin6=(const struct sockaddr_in6 *)ss;
        if (!IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) return 0;
        memcpy(out,&sin6->sin6_addr.s6_addr[12],sizeof(*out));
        return 1;
    }
    return 0;
}

static unsigned sockaddr_port(const struct sockaddr_storage *ss) {
    if (!ss) return 0;
    if (ss->ss_family==AF_INET)
        return ntohs(((const struct sockaddr_in *)ss)->sin_port);
    if (ss->ss_family==AF_INET6)
        return ntohs(((const struct sockaddr_in6 *)ss)->sin6_port);
    return 0;
}

static unsigned sockaddr_scope(const struct sockaddr_storage *ss) {
    if (!ss || ss->ss_family!=AF_INET6 || sockaddr_is_v4(ss)) return 0;
    return ((const struct sockaddr_in6 *)ss)->sin6_scope_id;
}

int collab_lan_host_is_v6(const char *host) {
    struct sockaddr_storage ss;
    socklen_t len=0;
    return resolve_numeric_host(host,&ss,&len) && ss.ss_family==AF_INET6;
}

int collab_lan_host_ok(const char *host) {
    struct sockaddr_storage ss;
    socklen_t len=0;
    if (!resolve_numeric_host(host,&ss,&len)) return 0;
    if (ss.ss_family==AF_INET) {
        const struct sockaddr_in *sin=(const struct sockaddr_in *)&ss;
        return ipv4_lan(ntohl(sin->sin_addr.s_addr));
    }
    if (ss.ss_family==AF_INET6) {
        const struct sockaddr_in6 *sin6=(const struct sockaddr_in6 *)&ss;
        return ipv6_lan(&sin6->sin6_addr);
    }
    return 0;
}

int collab_lan_url_host(const char *host, char *out, size_t cap) {
    struct sockaddr_storage ss, plain;
    socklen_t len=0;
    char numeric[NI_MAXHOST]="";
    char zone[LAN_ZONE_MAX+1]="";
    if (!out || !cap || !resolve_numeric_host(host,&ss,&len)) return 0;
    plain=ss;
    if (plain.ss_family==AF_INET6)
        ((struct sockaddr_in6 *)&plain)->sin6_scope_id=0;
    if (getnameinfo((const struct sockaddr *)&plain,len,numeric,
            sizeof(numeric),NULL,0,NI_NUMERICHOST)!=0) return 0;
    if (ss.ss_family==AF_INET) {
        if (snprintf(out,cap,"%s",numeric)>=(int)cap) return 0;
        return 1;
    }
    if (ss.ss_family!=AF_INET6) return 0;
    {
        char base[INET6_ADDRSTRLEN];
        if (host_split(host,base,sizeof(base),zone,sizeof(zone)) && zone[0]) {
            if (snprintf(out,cap,"[%s%%25%s]",numeric,zone)>=(int)cap)
                return 0;
        } else if (snprintf(out,cap,"[%s]",numeric)>=(int)cap) {
            return 0;
        }
    }
    return 1;
}

static int source_matches(const char *host,
    const struct sockaddr_storage *from) {
    char base[INET6_ADDRSTRLEN];
    char zone[LAN_ZONE_MAX+1];
    struct in_addr addr4;
    struct in6_addr addr6;
    if (!from || !host_split(host,base,sizeof(base),zone,sizeof(zone)))
        return 0;
    if (sockaddr_is_v4(from)) {
        struct in_addr from4;
        return !zone[0] && sockaddr_v4_addr(from,&from4) &&
            inet_pton(AF_INET,base,&addr4)==1 && ipv4_lan(ntohl(addr4.s_addr)) &&
            addr4.s_addr==from4.s_addr;
    }
    if (from->ss_family==AF_INET6) {
        const struct sockaddr_in6 *sin6=(const struct sockaddr_in6 *)from;
        return inet_pton(AF_INET6,base,&addr6)==1 && ipv6_lan(&addr6) &&
            (!IN6_IS_ADDR_LINKLOCAL(&addr6)?!zone[0]:sockaddr_scope(from)!=0) &&
            memcmp(&addr6,&sin6->sin6_addr,sizeof(addr6))==0;
    }
    return 0;
}

int collab_lan_default_address(char *out, size_t cap) {
    struct ifaddrs *list=NULL, *it;
    char fallback[INET_ADDRSTRLEN]="";
    if (!out || cap<2) return 0;
    out[0]=0;
    if (getifaddrs(&list)!=0) return 0;
    for (it=list;it;it=it->ifa_next) {
        struct sockaddr_in *sin;
        char text[INET_ADDRSTRLEN];
        unsigned char *b;
        if (!it->ifa_addr || it->ifa_addr->sa_family!=AF_INET) continue;
        if (!(it->ifa_flags&IFF_UP) || (it->ifa_flags&IFF_LOOPBACK)) continue;
        sin=(struct sockaddr_in *)it->ifa_addr;
        if (!inet_ntop(AF_INET,&sin->sin_addr,text,sizeof(text))) continue;
        if (!collab_lan_host_ok(text) || strlen(text)>=cap) continue;
        b=(unsigned char *)&sin->sin_addr.s_addr;
        if ((b[0]==10) || (b[0]==192 && b[1]==168) ||
            (b[0]==172 && b[1]>=16 && b[1]<=31)) {
            snprintf(out,cap,"%s",text);
            freeifaddrs(list);
            return 1;
        }
        if (!fallback[0]) snprintf(fallback,sizeof(fallback),"%s",text);
    }
    freeifaddrs(list);
    if (fallback[0]) {
        snprintf(out,cap,"%s",fallback);
        return 1;
    }
    return 0;
}

/* Prefer a ULA, then a link-local address with its interface zone. A
   global unicast address is deliberately not advertised for plaintext
   LAN mode; it is not in collab_lan_host_ok. */
int collab_lan_default_address6(char *out, size_t cap) {
    struct ifaddrs *list=NULL, *it;
    char ula[INET6_ADDRSTRLEN]="", link[COLLAB_LAN_HOST_MAX+1]="";
    if (!out || cap<2) return 0;
    out[0]=0;
    if (getifaddrs(&list)!=0) return 0;
    for (it=list;it;it=it->ifa_next) {
        struct sockaddr_in6 *sin6;
        struct in6_addr *addr;
        char text[INET6_ADDRSTRLEN];
        if (!it->ifa_addr || it->ifa_addr->sa_family!=AF_INET6) continue;
        if (!(it->ifa_flags&IFF_UP) || (it->ifa_flags&IFF_LOOPBACK)) continue;
        sin6=(struct sockaddr_in6 *)it->ifa_addr;
        addr=&sin6->sin6_addr;
        if (!inet_ntop(AF_INET6,addr,text,sizeof(text))) continue;
        if ((addr->s6_addr[0]&0xfe)==0xfc) {
            if (!ula[0]) snprintf(ula,sizeof(ula),"%s",text);
        } else if (IN6_IS_ADDR_LINKLOCAL(addr) && !link[0]) {
            int n=snprintf(link,sizeof(link),"%s%%%s",text,it->ifa_name);
            if (n<0 || (size_t)n>=sizeof(link)) link[0]=0;
        }
    }
    freeifaddrs(list);
    if (ula[0] && strlen(ula)<cap) {
        snprintf(out,cap,"%s",ula);
        return 1;
    }
    if (link[0] && strlen(link)<cap) {
        snprintf(out,cap,"%s",link);
        return 1;
    }
    return 0;
}

static int dns_name_put(uint8_t *buf, size_t cap, size_t *off,
    const char *name) {
    const char *p=name;
    if (!buf || !off || !name || !*name) return 0;
    while (*p) {
        const char *dot=strchr(p,'.');
        size_t n=dot?(size_t)(dot-p):strlen(p);
        if (!n || n>63 || *off+1+n>=cap) return 0;
        buf[(*off)++]=(uint8_t)n;
        memcpy(buf+*off,p,n);
        *off+=n;
        if (!dot) break;
        p=dot+1;
    }
    if (*off>=cap) return 0;
    buf[(*off)++]=0;
    return 1;
}

/* Read one DNS name, following compression pointers. *off is advanced past
   the name in the original packet, including a pointer's two bytes. */
static int dns_name_read(const uint8_t *buf, size_t len, size_t *off,
    char *out, size_t outcap) {
    size_t pos=*off, next=0, used=0;
    int first=1, jumps=0;
    if (!buf || !off || !out || outcap<2) return 0;
    for (;;) {
        uint8_t l;
        if (pos>=len) return 0;
        l=buf[pos++];
        if (l==0) {
            *off=next?next:pos;
            out[used]=0;
            return used<=253;
        }
        if ((l&0xc0)==0xc0) {
            uint8_t lo;
            if (pos>=len) return 0;
            lo=buf[pos++];
            if (!next) next=pos;
            size_t target=((size_t)(l&0x3f)<<8)|lo;
            if (++jumps>16 || target>=pos-2) return 0;
            pos=target;
            continue;
        }
        if (l>63 || pos+l>len || memchr(buf+pos,0,l) ||
            memchr(buf+pos,'.',l)) return 0;
        if (!first) {
            if (used+1>=outcap) return 0;
            out[used++]='.';
        }
        if (used+l>=outcap) return 0;
        memcpy(out+used,buf+pos,l);
        used+=l;
        pos+=l;
        first=0;
    }
}

static int name_eq(const char *a, const char *b) {
    return a && b && strcasecmp(a,b)==0;
}

static int put_record(uint8_t *buf, size_t cap, size_t *off,
    const char *name, uint16_t type, uint16_t cls, uint32_t ttl,
    const uint8_t *rdata, size_t rdlen) {
    if (!dns_name_put(buf,cap,off,name)) return 0;
    if (*off+10+rdlen>cap) return 0;
    put16(buf+*off,type);
    put16(buf+*off+2,cls);
    put32(buf+*off+4,ttl);
    put16(buf+*off+8,(uint16_t)rdlen);
    *off+=10;
    if (rdlen) memcpy(buf+*off,rdata,rdlen);
    *off+=rdlen;
    return 1;
}

static int build_query(uint8_t *buf, size_t cap, size_t *outlen) {
    size_t off=12;
    if (!buf || !outlen || cap<64) return 0;
    memset(buf,0,12);
    put16(buf+4,1);
    if (!dns_name_put(buf,cap,&off,COLLAB_LAN_SERVICE)) return 0;
    if (off+4>cap) return 0;
    put16(buf+off,12);
    put16(buf+off+2,1);
    off+=4;
    *outlen=off;
    return 1;
}

static void sanitize_label(char *out, size_t cap, const char *name) {
    size_t i, n=0;
    if (!out || !cap) return;
    for (i=0;name && name[i] && n+1<cap && n<40;i++) {
        unsigned char c=(unsigned char)name[i];
        if (isalnum(c) || c=='-' || c=='_') out[n++]=(char)c;
        else if (c==' ') out[n++]='-';
    }
    if (!n) snprintf(out,cap,"tompouce");
    else out[n]=0;
}

static int build_response(const char *name, const char *host, unsigned port,
    const char *fp, uint32_t ttl, uint8_t *buf, size_t cap, size_t *outlen) {
    char label[64], instance[LAN_INSTANCE_MAX+1], target[64];
    char base[INET6_ADDRSTRLEN], zone[LAN_ZONE_MAX+1];
    uint8_t rd[LAN_PACKET_MAX], addr_bin[16];
    size_t off=12, rdoff, addr_len;
    struct in_addr addr4;
    struct in6_addr addr6;
    uint16_t addr_type;
    if (!name || !host || !fp || strlen(fp)!=COLLAB_LAN_FP_MAX ||
        port==0 || port>65535 || !buf || !outlen ||
        !host_split(host,base,sizeof(base),zone,sizeof(zone))) return 0;
    if (inet_pton(AF_INET,base,&addr4)==1) {
        memcpy(addr_bin,&addr4.s_addr,4);
        addr_len=4;
        addr_type=1;
    } else if (inet_pton(AF_INET6,base,&addr6)==1) {
        memcpy(addr_bin,&addr6,16);
        addr_len=16;
        addr_type=28;
    } else {
        return 0;
    }
    sanitize_label(label,sizeof(label),name);
    snprintf(instance,sizeof(instance),"%s-%.4s.%s",label,fp,
        COLLAB_LAN_SERVICE);
    snprintf(target,sizeof(target),"tompouce-%.16s.local",fp);
    memset(buf,0,12);
    put16(buf+2,0x8400);
    put16(buf+6,3);
    put16(buf+10,1);

    rdoff=0;
    if (!dns_name_put(rd,sizeof(rd),&rdoff,instance)) return 0;
    if (!put_record(buf,cap,&off,COLLAB_LAN_SERVICE,12,1,ttl,rd,rdoff))
        return 0;

    memset(rd,0,sizeof(rd));
    put16(rd+0,0);
    put16(rd+2,0);
    put16(rd+4,(uint16_t)port);
    rdoff=6;
    if (!dns_name_put(rd,sizeof(rd),&rdoff,target)) return 0;
    if (!put_record(buf,cap,&off,instance,33,0x8001,ttl,rd,rdoff))
        return 0;

    rdoff=0;
    {
        static const char v[]="v=1";
        static const char namekey[]="name=";
        static const char fpkey[]="fp=";
        size_t nlen=strlen(name), flen=strlen(fp);
        if (rdoff+1+sizeof(v)-1+1+sizeof(namekey)-1+nlen+
            1+sizeof(fpkey)-1+flen>sizeof(rd)) return 0;
        rd[rdoff++]=(uint8_t)(sizeof(v)-1);
        memcpy(rd+rdoff,v,sizeof(v)-1);
        rdoff+=sizeof(v)-1;
        rd[rdoff++]=(uint8_t)(sizeof(namekey)-1+nlen);
        memcpy(rd+rdoff,namekey,sizeof(namekey)-1);
        rdoff+=sizeof(namekey)-1;
        memcpy(rd+rdoff,name,nlen);
        rdoff+=nlen;
        rd[rdoff++]=(uint8_t)(sizeof(fpkey)-1+flen);
        memcpy(rd+rdoff,fpkey,sizeof(fpkey)-1);
        rdoff+=sizeof(fpkey)-1;
        memcpy(rd+rdoff,fp,flen);
        rdoff+=flen;
    }
    if (!put_record(buf,cap,&off,instance,16,0x8001,ttl,rd,rdoff))
        return 0;

    if (!put_record(buf,cap,&off,target,addr_type,0x8001,ttl,addr_bin,
            addr_len)) return 0;
    *outlen=off;
    return 1;
}

static int txt_value(const uint8_t *buf, size_t start,
    size_t rdlen, const char *key, char *out, size_t cap) {
    size_t p=start, end=start+rdlen, klen=strlen(key);
    int found=0;
    while (p<end) {
        size_t n=buf[p++];
        if (p+n>end) return 0;
        if (n>=klen && !memcmp(buf+p,key,klen)) {
            size_t copy=n-klen;
            if (found || !copy || copy>=cap || memchr(buf+p+klen,0,copy))
                return 0;
            memcpy(out,buf+p+klen,copy);
            out[copy]=0;
            found=1;
        }
        p+=n;
    }
    return found;
}

static int node_rank(const CollabLanNode *node) {
    int source=node->source==COLLAB_LAN_SOURCE_MDNS?2:0;
    return source+(collab_lan_host_is_v6(node->host)?0:1);
}

static int add_node(CollabLanNode *out, int cap, int *n,
    const CollabLanNode *node) {
    int i;
    if (!out || !n || !node) return 0;
    for (i=0;i<*n;i++) {
        if (out[i].port==node->port && !strcmp(out[i].fp,node->fp)) {
            /* One director can announce every interface over both mDNS and
               UDP. Keep one result per identity, preferring mDNS and then
               IPv4 so room fetches use a deterministic reachable endpoint. */
            if (node_rank(node)>node_rank(&out[i])) out[i]=*node;
            return 1;
        }
    }
    if (*n>=cap) return 0;
    out[(*n)++]=*node;
    return 1;
}

static void addr_with_scope(const char *addr,
    const struct sockaddr_storage *from, char *out, size_t cap) {
    char ifname[IF_NAMESIZE]="";
    if (!addr || !out || !cap) return;
    out[0]=0;
    if (from && from->ss_family==AF_INET6) {
        const struct sockaddr_in6 *sin6=(const struct sockaddr_in6 *)from;
        struct in6_addr a6;
        char numeric[INET6_ADDRSTRLEN];
        if (inet_pton(AF_INET6,addr,&a6)==1 &&
            inet_ntop(AF_INET6,&a6,numeric,sizeof(numeric))) {
            if (!IN6_IS_ADDR_LINKLOCAL(&a6) || !sin6->sin6_scope_id) {
                snprintf(out,cap,"%s",numeric);
                return;
            }
            if (if_indextoname(sin6->sin6_scope_id,ifname) &&
                zone_ok(ifname)) {
                snprintf(out,cap,"%s%%%s",numeric,ifname);
            } else {
                snprintf(out,cap,"%s%%%u",numeric,sin6->sin6_scope_id);
            }
            return;
        }
    }
    snprintf(out,cap,"%s",addr);
}

static int parse_response(const uint8_t *buf, size_t len,
    const struct sockaddr_storage *from,
    CollabLanNode *out, int cap, int *n) {
    LanRecord recs[LAN_RECORDS_MAX];
    char ptrs[LAN_PTR_MAX][LAN_INSTANCE_MAX+1];
    int rn=0, pn=0, i, j;
    uint16_t flags, qd, an, ns, ar;
    size_t off=12;
    if (!buf || len<12 || !out || !n) return 0;
    flags=get16(buf+2);
    if ((flags&0xfa0f)!=0x8000) return 0;
    qd=get16(buf+4);
    an=get16(buf+6);
    ns=get16(buf+8);
    ar=get16(buf+10);
    if (qd>8 || (unsigned)an+ns+ar>LAN_RECORDS_MAX) return 0;
    memset(recs,0,sizeof(recs));
    for (i=0;i<qd;i++) {
        char name[LAN_INSTANCE_MAX+1];
        if (!dns_name_read(buf,len,&off,name,sizeof(name)) ||
            off+4>len) return 0;
        off+=4;
    }
    for (i=0;i<an+ns+ar;i++) {
        char owner[LAN_INSTANCE_MAX+1];
        uint16_t type, cls, rdlen;
        size_t rstart;
        if (!dns_name_read(buf,len,&off,owner,sizeof(owner)) ||
            off+10>len) return 0;
        type=get16(buf+off);
        cls=get16(buf+off+2);
        rdlen=get16(buf+off+8);
        off+=10;
        if (off+rdlen>len) return 0;
        rstart=off;
        if ((cls&0x7fff)!=1 || !memcmp(buf+rstart-6,"\0\0\0\0",4)) {
            off+=rdlen;
            continue;
        }
        if (type==12 && name_eq(owner,COLLAB_LAN_SERVICE) &&
            pn<LAN_PTR_MAX) {
            size_t p=rstart;
            char instance[LAN_INSTANCE_MAX+1];
            if (dns_name_read(buf,len,&p,instance,sizeof(instance)) &&
                p==rstart+rdlen)
                snprintf(ptrs[pn++],LAN_INSTANCE_MAX+1,"%s",instance);
        } else if (type==33 && rn<LAN_RECORDS_MAX) {
            LanRecord *r=&recs[rn];
            if (rdlen>=7) {
                size_t p=rstart+6;
                snprintf(r->name,sizeof(r->name),"%s",owner);
                r->port=get16(buf+rstart+4);
                if (r->port && dns_name_read(buf,len,&p,r->target,
                        sizeof(r->target)) && p==rstart+rdlen) {
                    r->type=33;
                    r->has_srv=1;
                    rn++;
                }
            }
        } else if (type==16 && rn<LAN_RECORDS_MAX) {
            LanRecord *r=&recs[rn];
            char version[2];
            if (txt_value(buf,rstart,rdlen,"v=",version,sizeof(version)) &&
                version[0]=='1' &&
                txt_value(buf,rstart,rdlen,"name=",r->label,sizeof(r->label)) &&
                txt_value(buf,rstart,rdlen,"fp=",r->fp,sizeof(r->fp))) {
                snprintf(r->name,sizeof(r->name),"%s",owner);
                r->type=16;
                rn++;
            }
        } else if (type==1 && rdlen==4 && rn<LAN_RECORDS_MAX) {
            LanRecord *r=&recs[rn];
            snprintf(r->name,sizeof(r->name),"%s",owner);
            inet_ntop(AF_INET,buf+rstart,r->addr,sizeof(r->addr));
            if (r->addr[0]) {
                r->type=type;
                r->has_a=1;
                rn++;
            }
        } else if (type==28 && rdlen==16 && rn<LAN_RECORDS_MAX) {
            LanRecord *r=&recs[rn];
            snprintf(r->name,sizeof(r->name),"%s",owner);
            inet_ntop(AF_INET6,buf+rstart,r->addr,sizeof(r->addr));
            if (r->addr[0]) {
                r->type=type;
                r->has_a=1;
                rn++;
            }
        }
        off=rstart+rdlen;
    }
    if (off!=len) return 0;
    for (i=0;i<pn;i++) {
        LanRecord *srv=NULL, *txt=NULL, *addr=NULL;
        CollabLanNode node;
        for (j=0;j<rn;j++) {
            if (recs[j].type==33 && name_eq(recs[j].name,ptrs[i]))
                srv=&recs[j];
            else if (recs[j].type==16 && name_eq(recs[j].name,ptrs[i]))
                txt=&recs[j];
        }
        if (!srv || !txt || !fingerprint_ok(txt->fp) ||
            !collab_lan_name_ok(txt->label))
            continue;
        for (j=0;j<rn;j++)
            if ((recs[j].type==1 || recs[j].type==28) &&
                name_eq(recs[j].name,srv->target) &&
                source_matches(recs[j].addr,from)) {
                addr=&recs[j];
                break;
            }
        if (!addr) continue;
        memset(&node,0,sizeof(node));
        snprintf(node.name,sizeof(node.name),"%.*s",COLLAB_LAN_NAME_MAX,
            txt->label);
        addr_with_scope(addr->addr,from,node.host,sizeof(node.host));
        node.port=srv->port;
        snprintf(node.fp,sizeof(node.fp),"%.*s",COLLAB_LAN_FP_MAX,txt->fp);
        node.source=COLLAB_LAN_SOURCE_MDNS;
        add_node(out,cap,n,&node);
    }
    return 1;
}

static int bind_reuse(int fd) {
    int one=1;
    if (setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one))!=0)
        return 0;
#ifdef SO_REUSEPORT
    setsockopt(fd,SOL_SOCKET,SO_REUSEPORT,&one,sizeof(one));
#endif
    return 1;
}

static unsigned v6_ifindex_for_host(const char *host) {
    char base[INET6_ADDRSTRLEN], zone[LAN_ZONE_MAX+1];
    struct ifaddrs *list=NULL, *it;
    struct in6_addr want;
    unsigned idx=0;
    if (!host_split(host,base,sizeof(base),zone,sizeof(zone))) return 0;
    if (zone[0]) {
        idx=if_nametoindex(zone);
        if (idx) return idx;
        {
            char *end=NULL;
            unsigned long v=strtoul(zone,&end,10);
            if (end && *end==0 && v<=UINT_MAX) return (unsigned)v;
        }
    }
    if (inet_pton(AF_INET6,base,&want)!=1) return 0;
    if (getifaddrs(&list)==0) {
        for (it=list;it;it=it->ifa_next) {
            struct sockaddr_in6 *sin6;
            if (!it->ifa_addr || it->ifa_addr->sa_family!=AF_INET6)
                continue;
            sin6=(struct sockaddr_in6 *)it->ifa_addr;
            if (memcmp(&sin6->sin6_addr,&want,sizeof(want))==0) {
                idx=if_nametoindex(it->ifa_name);
                if (idx) break;
            }
        }
        freeifaddrs(list);
    }
    return idx;
}

static int v6_ifindices(unsigned *out, int cap) {
    struct ifaddrs *list=NULL, *it;
    int n=0, i;
    if (!out || cap<=0 || getifaddrs(&list)!=0) return 0;
    for (it=list;it;it=it->ifa_next) {
        unsigned idx;
        if (!it->ifa_addr || it->ifa_addr->sa_family!=AF_INET6) continue;
        if (!(it->ifa_flags&IFF_UP)) continue;
        if (!(it->ifa_flags&(IFF_MULTICAST|IFF_LOOPBACK))) continue;
        idx=if_nametoindex(it->ifa_name);
        if (!idx) continue;
        for (i=0;i<n;i++)
            if (out[i]==idx) break;
        if (i==n && n<cap) out[n++]=idx;
    }
    freeifaddrs(list);
    return n;
}

static int v4_addresses(struct in_addr *out, int cap, unsigned flag) {
    struct ifaddrs *list=NULL, *it;
    int n=0;
    if (getifaddrs(&list)!=0) return 0;
    for (it=list;it && n<cap;it=it->ifa_next) {
        const struct sockaddr *addr=flag==IFF_BROADCAST?it->ifa_broadaddr:
            it->ifa_addr;
        if (!addr || addr->sa_family!=AF_INET || !(it->ifa_flags&IFF_UP) ||
            !(it->ifa_flags&flag) || (it->ifa_flags&IFF_LOOPBACK)) continue;
        out[n++]=((const struct sockaddr_in *)addr)->sin_addr;
    }
    freeifaddrs(list);
    return n;
}

static int join_v6_group(int fd, unsigned ifindex) {
    struct ipv6_mreq mreq;
    memset(&mreq,0,sizeof(mreq));
    if (inet_pton(AF_INET6,LAN_MDNS_GROUP6,&mreq.ipv6mr_multiaddr)!=1)
        return 0;
    mreq.ipv6mr_interface=ifindex;
    return setsockopt(fd,IPPROTO_IPV6,IPV6_JOIN_GROUP,&mreq,
        sizeof(mreq))==0;
}

static int join_v4_group(int fd, struct in_addr interface) {
    struct ip_mreq mreq;
    memset(&mreq,0,sizeof(mreq));
    if (inet_pton(AF_INET,LAN_MDNS_GROUP4,&mreq.imr_multiaddr)!=1)
        return 0;
    mreq.imr_interface=interface;
    return setsockopt(fd,IPPROTO_IP,IP_ADD_MEMBERSHIP,&mreq,
        sizeof(mreq))==0;
}

/* One dual-stack socket serves IPv4 and IPv6 mDNS. IPv4 multicast and
   broadcast traffic arrives as v4-mapped AF_INET6 addresses. */
static int discovery_socket(void) {
    int zero=0;
    int fd=socket(AF_INET6,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd>=0) {
        if (setsockopt(fd,IPPROTO_IPV6,IPV6_V6ONLY,&zero,sizeof(zero))==0)
            return fd;
        close(fd);
    }
    return socket(AF_INET,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
}

static int discovery_bind(int fd, unsigned port) {
    struct sockaddr_in6 v6={0};
    struct sockaddr_in v4={.sin_family=AF_INET,.sin_port=htons(port)};
    socklen_t len=sizeof(v6);
    if (getsockname(fd,(struct sockaddr *)&v6,&len)!=0) return 0;
    if (v6.sin6_family==AF_INET)
        return bind(fd,(struct sockaddr *)&v4,sizeof(v4))==0;
    v6.sin6_port=htons(port);
    return bind(fd,(struct sockaddr *)&v6,sizeof(v6))==0;
}

static int mdns_socket(const char *host4, unsigned ifindex, char *err,
    size_t errlen) {
    int fd, joined=0;
    fd=discovery_socket();
    if (fd<0) {
        snprintf(err,errlen,"lan: mdns socket: %s",strerror(errno));
        return -1;
    }
    if (!bind_reuse(fd)) {
        snprintf(err,errlen,"lan: mdns reuse: %s",strerror(errno));
        close(fd);
        return -1;
    }
    if (!discovery_bind(fd,LAN_MDNS_PORT)) {
        snprintf(err,errlen,"lan: mdns bind: %s",strerror(errno));
        close(fd);
        return -1;
    }
    {
        unsigned char ttl=255;
        struct in_addr iface4;
        int hops=255;
        setsockopt(fd,IPPROTO_IP,IP_MULTICAST_TTL,&ttl,sizeof(ttl));
        setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_HOPS,&hops,sizeof(hops));
        if (host4 && inet_pton(AF_INET,host4,&iface4)==1 &&
            setsockopt(fd,IPPROTO_IP,IP_MULTICAST_IF,&iface4,sizeof(iface4))==0)
            joined=join_v4_group(fd,iface4);
        if (ifindex && join_v6_group(fd,ifindex)) joined=1;
        if (!host4 && !ifindex) {
            unsigned indices[LAN_INTERFACES_MAX];
            struct in_addr addresses[LAN_INTERFACES_MAX];
            int n, i;
            n=v4_addresses(addresses,LAN_INTERFACES_MAX,IFF_MULTICAST);
            for (i=0;i<n;i++)
                if (join_v4_group(fd,addresses[i])) joined=1;
            n=v6_ifindices(indices,LAN_INTERFACES_MAX);
            for (i=0;i<n;i++)
                if (join_v6_group(fd,indices[i])) joined=1;
        }
    }
    if (!joined) {
        snprintf(err,errlen,"lan: mdns membership: %s",strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int udp_socket(unsigned ifindex, int responder, char *err,
    size_t errlen) {
    int fd, one=1, hops=255;
    fd=discovery_socket();
    if (fd<0) {
        snprintf(err,errlen,"lan: udp socket: %s",strerror(errno));
        return -1;
    }
    setsockopt(fd,SOL_SOCKET,SO_BROADCAST,&one,sizeof(one));
    if (responder && !bind_reuse(fd)) {
        snprintf(err,errlen,"lan: udp reuse: %s",strerror(errno));
        close(fd);
        return -1;
    }
    if (!discovery_bind(fd,responder?COLLAB_LAN_UDP_PORT:0)) {
        snprintf(err,errlen,"lan: udp bind: %s",strerror(errno));
        close(fd);
        return -1;
    }
    setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_HOPS,&hops,sizeof(hops));
    if (ifindex) {
        struct ipv6_mreq mreq;
        memset(&mreq,0,sizeof(mreq));
        inet_pton(AF_INET6,LAN_UDP_GROUP6,&mreq.ipv6mr_multiaddr);
        mreq.ipv6mr_interface=ifindex;
        setsockopt(fd,IPPROTO_IPV6,IPV6_JOIN_GROUP,&mreq,sizeof(mreq));
    }
    return fd;
}

static int reply_ok(void) {
    double now=mono_now();
    if (now-reply_window>=1.0) {
        reply_window=now;
        reply_count=0;
    }
    if (reply_count>=LAN_REPLY_LIMIT) return 0;
    reply_count++;
    return 1;
}

static void send_reply(int fd, const LanEndpoint *endpoint,
    const void *buf, size_t len, const struct sockaddr *dest, socklen_t destlen) {
    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(struct in6_pktinfo))];
    } control={0};
    struct iovec iov={.iov_base=(void *)buf,.iov_len=len};
    struct msghdr msg={.msg_name=(void *)dest,.msg_namelen=destlen,
        .msg_iov=&iov,.msg_iovlen=1,.msg_control=control.bytes,
        .msg_controllen=sizeof(control.bytes)};
    struct cmsghdr *cmsg=CMSG_FIRSTHDR(&msg);
    if (endpoint==&ann6) {
        const struct sockaddr_in6 *src=(const struct sockaddr_in6 *)&endpoint->source;
        struct in6_pktinfo info={.ipi6_addr=src->sin6_addr,
            .ipi6_ifindex=endpoint->ifindex};
        cmsg->cmsg_level=IPPROTO_IPV6;
        cmsg->cmsg_type=IPV6_PKTINFO;
        cmsg->cmsg_len=CMSG_LEN(sizeof(info));
        memcpy(CMSG_DATA(cmsg),&info,sizeof(info));
#if defined(__linux__) && defined(IP_PKTINFO)
    } else {
        const struct sockaddr_in *src=(const struct sockaddr_in *)&endpoint->source;
        struct in_pktinfo info={.ipi_spec_dst=src->sin_addr};
        cmsg->cmsg_level=IPPROTO_IP;
        cmsg->cmsg_type=IP_PKTINFO;
        cmsg->cmsg_len=CMSG_LEN(sizeof(info));
        msg.msg_controllen=CMSG_SPACE(sizeof(info));
        memcpy(CMSG_DATA(cmsg),&info,sizeof(info));
#else
    } else {
        msg.msg_control=NULL;
        msg.msg_controllen=0;
#endif
    }
    sendmsg(fd,&msg,0);
}

static void send_mdns_response(const LanEndpoint *endpoint) {
    if (mdns_fd<0 || !endpoint->len) return;
    if (endpoint==&ann6) {
        struct sockaddr_in6 addr6;
        memset(&addr6,0,sizeof(addr6));
        addr6.sin6_family=AF_INET6;
        addr6.sin6_port=htons(LAN_MDNS_PORT);
        addr6.sin6_scope_id=endpoint->ifindex;
        if (inet_pton(AF_INET6,LAN_MDNS_GROUP6,&addr6.sin6_addr)!=1) return;
        send_reply(mdns_fd,endpoint,endpoint->packet,endpoint->len,
            (struct sockaddr *)&addr6,
            sizeof(addr6));
        return;
    }
    {
        struct sockaddr_in addr;
        memset(&addr,0,sizeof(addr));
        addr.sin_family=AF_INET;
        addr.sin_port=htons(LAN_MDNS_PORT);
        if (inet_pton(AF_INET,LAN_MDNS_GROUP4,&addr.sin_addr)!=1) return;
        send_reply(mdns_fd,endpoint,endpoint->packet,endpoint->len,
            (struct sockaddr *)&addr,
            sizeof(addr));
    }
}

static int is_service_query(const uint8_t *buf, size_t len) {
    uint16_t flags, qd;
    size_t off=12;
    unsigned records;
    int i, match=0;
    if (len<12) return 0;
    flags=get16(buf+2);
    if (flags&0xf80f) return 0;
    qd=get16(buf+4);
    records=(unsigned)get16(buf+6)+get16(buf+8)+get16(buf+10);
    if (!qd || qd>8 || records>LAN_RECORDS_MAX) return 0;
    for (i=0;i<qd;i++) {
        char name[LAN_INSTANCE_MAX+1];
        uint16_t type, cls;
        if (!dns_name_read(buf,len,&off,name,sizeof(name)) ||
            off+4>len) return 0;
        type=get16(buf+off);
        cls=get16(buf+off+2);
        off+=4;
        if (type==12 && (cls&0x7fff)==1 &&
            name_eq(name,COLLAB_LAN_SERVICE)) match=1;
    }
    for (unsigned j=0;j<records;j++) {
        char name[LAN_INSTANCE_MAX+1];
        if (!dns_name_read(buf,len,&off,name,sizeof(name)) || off+10>len)
            return 0;
        off+=10+get16(buf+off+8);
        if (off>len) return 0;
    }
    return match && off==len;
}

static cJSON *parse_udp_json(const uint8_t *buf, size_t len) {
    char text[1025];
    if (!len || len>=sizeof(text) || memchr(buf,0,len)) return NULL;
    memcpy(text,buf,len);
    text[len]=0;
    return cJSON_ParseWithLengthOpts(text,len+1,NULL,1);
}

static void handle_udp_query(const uint8_t *buf, size_t len,
    const struct sockaddr_storage *from, socklen_t fromlen) {
    cJSON *obj, *type, *version;
    cJSON *out;
    char *text;
    int n;
    const LanEndpoint *endpoint;
    if (udp_fd<0 || !from) return;
    endpoint=sockaddr_is_v4(from)?&ann4:&ann6;
    if (!endpoint->len || (sockaddr_scope(from) &&
            sockaddr_scope(from)!=endpoint->ifindex)) return;
    obj=parse_udp_json(buf,len);
    if (!obj) return;
    type=cJSON_GetObjectItemCaseSensitive(obj,"t");
    version=cJSON_GetObjectItemCaseSensitive(obj,"v");
    if (!cJSON_IsString(type) || strcmp(type->valuestring,
            "tompouce-discover") || !cJSON_IsNumber(version) ||
        version->valuedouble!=1) {
        cJSON_Delete(obj);
        return;
    }
    cJSON_Delete(obj);
    if (!reply_ok()) return;
    out=cJSON_CreateObject();
    if (!out) return;
    cJSON_AddStringToObject(out,"t","tompouce-node");
    cJSON_AddNumberToObject(out,"v",1);
    cJSON_AddStringToObject(out,"name",ann_name);
    /* A scope belongs to the receiver's interface namespace. */
    cJSON_AddStringToObject(out,"host",endpoint->host);
    cJSON_AddNumberToObject(out,"port",ann_port);
    cJSON_AddStringToObject(out,"fp",ann_fp);
    text=cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!text) return;
    n=(int)strlen(text);
    send_reply(udp_fd,endpoint,text,(size_t)n,
        (const struct sockaddr *)from,fromlen);
    free(text);
}

static int prepare_endpoint(LanEndpoint *endpoint, const char *name,
    const char *host, unsigned port, const char *fp) {
    socklen_t len;
    char zone[LAN_ZONE_MAX+1];
    if (!host) return 1;
    if (!collab_lan_host_ok(host) ||
        !resolve_numeric_host(host,&endpoint->source,&len) ||
        !host_split(host,endpoint->host,sizeof(endpoint->host),zone,sizeof(zone)))
        return 0;
    if (endpoint==&ann6) {
        endpoint->ifindex=v6_ifindex_for_host(host);
        if (!endpoint->ifindex) return 0;
    }
    return build_response(name,endpoint->host,port,fp,120,endpoint->packet,
        sizeof(endpoint->packet),&endpoint->len);
}

int collab_lan_announce_init_dual(const char *name, const char *host4,
    const char *host6, unsigned port,
    const char *fp, char *err, size_t errlen) {
    char first[256]="", dummy[1];
    if (!err || !errlen) {
        err=dummy;
        errlen=sizeof(dummy);
    }
    if (!collab_lan_name_ok(name) || (!host4 && !host6) || port==0 ||
        port>65535 || !fingerprint_ok(fp) ||
        (host4 && collab_lan_host_is_v6(host4)) ||
        (host6 && !collab_lan_host_is_v6(host6))) {
        snprintf(err,errlen,"lan: invalid announce fields");
        return 0;
    }
    collab_lan_announce_close();
    snprintf(ann_name,sizeof(ann_name),"%s",name);
    snprintf(ann_fp,sizeof(ann_fp),"%s",fp);
    snprintf(ann_host4,sizeof(ann_host4),"%s",host4?host4:"");
    snprintf(ann_host6,sizeof(ann_host6),"%s",host6?host6:"");
    ann_port=port;
    if (!prepare_endpoint(&ann4,name,host4,port,fp) ||
        !prepare_endpoint(&ann6,name,host6,port,fp)) {
        snprintf(err,errlen,"lan: could not build mdns record");
        collab_lan_announce_close();
        return 0;
    }
    mdns_fd=mdns_socket(host4,ann6.ifindex,first,sizeof(first));
    udp_fd=udp_socket(ann6.ifindex,1,first,sizeof(first));
    if (mdns_fd<0 && udp_fd<0) {
        collab_lan_announce_close();
        if (err && errlen) snprintf(err,errlen,"%s",first);
        return 0;
    }
    ann_active=1;
    next_announce=mono_now();
    reply_window=mono_now();
    reply_count=0;
    collab_lan_announce_poll();
    return 1;
}

int collab_lan_announce_init(const char *name, const char *host, unsigned port,
    const char *fp, char *err, size_t errlen) {
    int v6=collab_lan_host_is_v6(host);
    return collab_lan_announce_init_dual(name,v6?NULL:host,v6?host:NULL,
        port,fp,err,errlen);
}

void collab_lan_announce_poll(void) {
    uint8_t buf[LAN_PACKET_MAX];
    struct sockaddr_storage from;
    socklen_t fromlen;
    ssize_t n;
    double now;
    if (!ann_active) return;
    if (mdns_fd>=0) {
        for (int i=0;i<LAN_DRAIN_LIMIT;i++) {
            fromlen=sizeof(from);
            n=recvfrom(mdns_fd,buf,sizeof(buf),MSG_TRUNC,
                (struct sockaddr *)&from,&fromlen);
            if (n<=0) break;
            const LanEndpoint *endpoint=sockaddr_is_v4(&from)?&ann4:&ann6;
            if (n<=(ssize_t)sizeof(buf) && endpoint->len &&
                (!sockaddr_scope(&from) || sockaddr_scope(&from)==endpoint->ifindex) &&
                is_service_query(buf,(size_t)n) && reply_ok())
                send_mdns_response(endpoint);
        }
    }
    if (udp_fd>=0) {
        for (int i=0;i<LAN_DRAIN_LIMIT;i++) {
            fromlen=sizeof(from);
            n=recvfrom(udp_fd,buf,sizeof(buf),MSG_TRUNC,
                (struct sockaddr *)&from,&fromlen);
            if (n<=0) break;
            handle_udp_query(buf,(size_t)n,&from,fromlen);
        }
    }
    now=mono_now();
    if (now>=next_announce) {
        send_mdns_response(&ann4);
        send_mdns_response(&ann6);
        next_announce=now+LAN_ANNOUNCE_SECONDS;
    }
}

int collab_lan_announce_rename(const char *name, char *err, size_t errlen) {
    char old[COLLAB_LAN_NAME_MAX+1];
    if (!err || !errlen) return 0;
    if (!ann_active) {
        snprintf(err,errlen,"lan: announce not active");
        return 0;
    }
    if (!collab_lan_name_ok(name)) {
        snprintf(err,errlen,"lan: invalid node name");
        return 0;
    }
    snprintf(old,sizeof(old),"%s",ann_name);
    if (!prepare_endpoint(&ann4,name,ann_host4[0]?ann_host4:NULL,
            ann_port,ann_fp) ||
        !prepare_endpoint(&ann6,name,ann_host6[0]?ann_host6:NULL,
            ann_port,ann_fp)) {
        (void)prepare_endpoint(&ann4,old,ann_host4[0]?ann_host4:NULL,
            ann_port,ann_fp);
        (void)prepare_endpoint(&ann6,old,ann_host6[0]?ann_host6:NULL,
            ann_port,ann_fp);
        snprintf(err,errlen,"lan: could not rebuild mdns record");
        return 0;
    }
    snprintf(ann_name,sizeof(ann_name),"%s",name);
    next_announce=mono_now();
    reply_window=mono_now();
    reply_count=0;
    collab_lan_announce_poll();
    return 1;
}

void collab_lan_announce_close(void) {
    LanEndpoint *endpoints[]={&ann4,&ann6};
    for (size_t i=0;ann_active && mdns_fd>=0 && i<2;i++) {
        LanEndpoint *endpoint=endpoints[i];
        if (endpoint->len && build_response(ann_name,endpoint->host,ann_port,
                ann_fp,0,endpoint->packet,sizeof(endpoint->packet),&endpoint->len))
            send_mdns_response(endpoint);
    }
    if (mdns_fd>=0) close(mdns_fd);
    if (udp_fd>=0) close(udp_fd);
    mdns_fd=-1;
    udp_fd=-1;
    ann_active=0;
    memset(&ann4,0,sizeof(ann4));
    memset(&ann6,0,sizeof(ann6));
    ann_name[0]=0;
    ann_fp[0]=0;
    ann_host4[0]=0;
    ann_host6[0]=0;
    ann_port=0;
    reply_count=0;
    reply_window=0.0;
}

int collab_lan_announce_active(void) {
    return ann_active;
}

int collab_lan_announce_fd(int source) {
    if (source==COLLAB_LAN_SOURCE_MDNS) return mdns_fd;
    if (source==COLLAB_LAN_SOURCE_UDP) return udp_fd;
    return -1;
}

static void parse_udp_node(const uint8_t *buf, size_t len,
    const struct sockaddr_storage *from, CollabLanNode *out, int cap, int *n) {
    cJSON *obj, *type, *version, *name, *host, *port, *fp;
    CollabLanNode node;
    obj=parse_udp_json(buf,len);
    if (!obj) return;
    type=cJSON_GetObjectItemCaseSensitive(obj,"t");
    version=cJSON_GetObjectItemCaseSensitive(obj,"v");
    name=cJSON_GetObjectItemCaseSensitive(obj,"name");
    host=cJSON_GetObjectItemCaseSensitive(obj,"host");
    port=cJSON_GetObjectItemCaseSensitive(obj,"port");
    fp=cJSON_GetObjectItemCaseSensitive(obj,"fp");
    if (cJSON_IsString(type) && !strcmp(type->valuestring,"tompouce-node") &&
        cJSON_IsNumber(version) && version->valuedouble==1 &&
        cJSON_IsString(name) && cJSON_IsString(host) &&
        cJSON_IsNumber(port) && cJSON_IsString(fp) &&
        fingerprint_ok(fp->valuestring) &&
        port->valuedouble>0 && port->valuedouble<=65535 &&
        floor(port->valuedouble)==port->valuedouble &&
        collab_lan_name_ok(name->valuestring) &&
        source_matches(host->valuestring,from)) {
        memset(&node,0,sizeof(node));
        snprintf(node.name,sizeof(node.name),"%s",name->valuestring);
        {
            char base[INET6_ADDRSTRLEN], zone[LAN_ZONE_MAX+1];
            if (!host_split(host->valuestring,base,sizeof(base),zone,sizeof(zone))) {
                cJSON_Delete(obj);
                return;
            }
            addr_with_scope(base,from,node.host,sizeof(node.host));
        }
        node.port=(unsigned)port->valuedouble;
        snprintf(node.fp,sizeof(node.fp),"%s",fp->valuestring);
        node.source=COLLAB_LAN_SOURCE_UDP;
        add_node(out,cap,n,&node);
    }
    cJSON_Delete(obj);
}

static void send_query4(int fd, const uint8_t *query, size_t len) {
    struct sockaddr_in dst;
    struct in_addr addresses[LAN_INTERFACES_MAX];
    if (fd<0) return;
    memset(&dst,0,sizeof(dst));
    dst.sin_family=AF_INET;
    dst.sin_port=htons(LAN_MDNS_PORT);
    if (inet_pton(AF_INET,LAN_MDNS_GROUP4,&dst.sin_addr)!=1) return;
    int n=v4_addresses(addresses,LAN_INTERFACES_MAX,IFF_MULTICAST);
    for (int i=0;i<n;i++)
        if (setsockopt(fd,IPPROTO_IP,IP_MULTICAST_IF,&addresses[i],
                sizeof(addresses[i]))==0)
            sendto(fd,query,len,0,(struct sockaddr *)&dst,sizeof(dst));
}

static void send_query6(int fd, const uint8_t *query, size_t len) {
    unsigned indices[LAN_INTERFACES_MAX];
    int n, i;
    if (fd<0) return;
    n=v6_ifindices(indices,LAN_INTERFACES_MAX);
    if (!n) {
        struct sockaddr_in6 dst;
        memset(&dst,0,sizeof(dst));
        dst.sin6_family=AF_INET6;
        dst.sin6_port=htons(LAN_MDNS_PORT);
        if (inet_pton(AF_INET6,LAN_MDNS_GROUP6,&dst.sin6_addr)==1)
            sendto(fd,query,len,0,(struct sockaddr *)&dst,sizeof(dst));
        return;
    }
    for (i=0;i<n;i++) {
        struct sockaddr_in6 dst;
        setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_IF,&indices[i],
            sizeof(indices[i]));
        memset(&dst,0,sizeof(dst));
        dst.sin6_family=AF_INET6;
        dst.sin6_port=htons(LAN_MDNS_PORT);
        dst.sin6_scope_id=indices[i];
        if (inet_pton(AF_INET6,LAN_MDNS_GROUP6,&dst.sin6_addr)==1)
            sendto(fd,query,len,0,(struct sockaddr *)&dst,sizeof(dst));
    }
}

static void send_udp_query4(int fd, const char *query, size_t len) {
    struct sockaddr_in dst;
    struct in_addr addresses[LAN_INTERFACES_MAX];
    if (fd<0) return;
    memset(&dst,0,sizeof(dst));
    dst.sin_family=AF_INET;
    dst.sin_port=htons(COLLAB_LAN_UDP_PORT);
    int n=v4_addresses(addresses,LAN_INTERFACES_MAX,IFF_BROADCAST);
    if (!n) addresses[n++]=(struct in_addr){.s_addr=htonl(INADDR_BROADCAST)};
    for (int i=0;i<n;i++) {
        dst.sin_addr=addresses[i];
        sendto(fd,query,len,0,(struct sockaddr *)&dst,sizeof(dst));
    }
    inet_pton(AF_INET,"127.0.0.1",&dst.sin_addr);
    sendto(fd,query,len,0,(struct sockaddr *)&dst,sizeof(dst));
}

static void send_udp_query6(int fd, const char *query, size_t len) {
    unsigned indices[LAN_INTERFACES_MAX];
    int n, i;
    if (fd<0) return;
    struct sockaddr_in6 loop={.sin6_family=AF_INET6,
        .sin6_addr=IN6ADDR_LOOPBACK_INIT,.sin6_port=htons(COLLAB_LAN_UDP_PORT)};
    sendto(fd,query,len,0,(struct sockaddr *)&loop,sizeof(loop));
    n=v6_ifindices(indices,LAN_INTERFACES_MAX);
    for (i=0;i<n;i++) {
        struct sockaddr_in6 dst;
        setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_IF,&indices[i],
            sizeof(indices[i]));
        memset(&dst,0,sizeof(dst));
        dst.sin6_family=AF_INET6;
        dst.sin6_port=htons(COLLAB_LAN_UDP_PORT);
        dst.sin6_scope_id=indices[i];
        if (inet_pton(AF_INET6,LAN_UDP_GROUP6,&dst.sin6_addr)==1)
            sendto(fd,query,len,0,(struct sockaddr *)&dst,sizeof(dst));
    }
}

static void drain_mdns(int fd, CollabLanNode *out, int cap, int *n) {
    uint8_t buf[LAN_PACKET_MAX];
    for (int k=0;k<LAN_DRAIN_LIMIT && *n<cap;k++) {
        struct sockaddr_storage from;
        socklen_t fromlen=sizeof(from);
        ssize_t got=recvfrom(fd,buf,sizeof(buf),MSG_TRUNC,
            (struct sockaddr *)&from,&fromlen);
        if (got<=0) break;
        if (got>(ssize_t)sizeof(buf)) continue;
        if (sockaddr_port(&from)!=LAN_MDNS_PORT) continue;
        parse_response(buf,(size_t)got,&from,out,cap,n);
    }
}

static void drain_udp(int fd, CollabLanNode *out, int cap, int *n) {
    uint8_t buf[LAN_PACKET_MAX];
    for (int k=0;k<LAN_DRAIN_LIMIT && *n<cap;k++) {
        struct sockaddr_storage from;
        socklen_t fromlen=sizeof(from);
        ssize_t got=recvfrom(fd,buf,sizeof(buf),MSG_TRUNC,
            (struct sockaddr *)&from,&fromlen);
        if (got<=0) break;
        if (got>(ssize_t)sizeof(buf)) continue;
        if (sockaddr_port(&from)!=COLLAB_LAN_UDP_PORT) continue;
        parse_udp_node(buf,(size_t)got,&from,out,cap,n);
    }
}

int collab_lan_scan(CollabLanNode *out, int cap, int timeout_ms,
    char *err, size_t errlen) {
    static const char q[]="{\"t\":\"tompouce-discover\",\"v\":1}";
    int n=0, i, probes=0;
    double end, retry;
    struct pollfd fds[2]={{.events=POLLIN},{.events=POLLIN}};
    uint8_t query[128];
    size_t query_len=0;
    char first[256]="", dummy[1];
    if (!err || !errlen) {
        err=dummy;
        errlen=sizeof(dummy);
    }
    err[0]=0;
    if (!out || cap<=0) return 0;
    if (timeout_ms<200) timeout_ms=200;
    if (!build_query(query,sizeof(query),&query_len)) {
        snprintf(err,errlen,"lan: query build failed");
        return 0;
    }
    fds[0].fd=mdns_socket(NULL,0,first,sizeof(first));
    fds[1].fd=udp_socket(0,0,first,sizeof(first));
    if (fds[0].fd<0 && fds[1].fd<0) {
        snprintf(err,errlen,"%s",first[0]?first:
            "lan: discovery sockets unavailable");
        return 0;
    }
    retry=mono_now();
    end=retry+(double)timeout_ms/1000.0;
    while (n<cap) {
        double now=mono_now(), wake;
        int rc;
        if (now>=end || (fds[0].fd<0 && fds[1].fd<0)) break;
        if (now>=retry) {
            send_query4(fds[0].fd,query,query_len);
            send_query6(fds[0].fd,query,query_len);
            send_udp_query4(fds[1].fd,q,sizeof(q)-1);
            send_udp_query6(fds[1].fd,q,sizeof(q)-1);
            retry=++probes==1?now+.25:end;
        }
        collab_lan_announce_poll();
        wake=retry<end?retry:end;
        rc=poll(fds,2,(int)fmin(INT_MAX,ceil((wake-now)*1000.0)));
        if (rc<0 && errno==EINTR) continue;
        if (rc<0) break;
        if (fds[0].revents&POLLIN) drain_mdns(fds[0].fd,out,cap,&n);
        if (fds[1].revents&POLLIN) drain_udp(fds[1].fd,out,cap,&n);
        for (i=0;i<2;i++) {
            if (fds[i].revents&(POLLERR|POLLHUP|POLLNVAL)) {
                close(fds[i].fd);
                fds[i].fd=-1;
            }
        }
    }
    for (i=0;i<2;i++) if (fds[i].fd>=0) close(fds[i].fd);
    for (i=0;i<n;i++) {
        if (!out[i].name[0])
            snprintf(out[i].name,sizeof(out[i].name),"node-%d",i+1);
    }
    return n;
}
