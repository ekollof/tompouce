#include "collab_lan.h"
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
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
#define LAN_MDNS_GROUP "224.0.0.251"
#define LAN_PACKET_MAX 2048
#define LAN_INSTANCE_MAX 255
#define LAN_RECORDS_MAX 64
#define LAN_PTR_MAX 8
#define LAN_REPLY_LIMIT 20
#define LAN_ANNOUNCE_SECONDS 60.0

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
static char ann_name[COLLAB_LAN_NAME_MAX+1];
static char ann_host[COLLAB_LAN_HOST_MAX+1];
static char ann_fp[COLLAB_LAN_FP_MAX+1];
static unsigned ann_port;
static uint8_t ann_packet[LAN_PACKET_MAX];
static size_t ann_len;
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

static int set_nonblock(int fd) {
    int flags=fcntl(fd,F_GETFL,0);
    return flags>=0 && fcntl(fd,F_SETFL,flags|O_NONBLOCK)==0;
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
            return used>0;
        }
        if ((l&0xc0)==0xc0) {
            uint8_t lo;
            if (pos>=len) return 0;
            lo=buf[pos++];
            if (!next) next=pos;
            pos=((size_t)(l&0x3f)<<8)|lo;
            if (++jumps>16 || pos>=len) return 0;
            continue;
        }
        if (l>63 || pos+l>len) return 0;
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
    const char *fp, uint8_t *buf, size_t cap, size_t *outlen) {
    char label[64], instance[LAN_INSTANCE_MAX+1], target[64];
    uint8_t rd[LAN_PACKET_MAX], a[4];
    size_t off=12, rdoff;
    struct in_addr addr;
    if (!name || !host || !fp || strlen(fp)!=COLLAB_LAN_FP_MAX ||
        port==0 || port>65535 || !buf || !outlen ||
        inet_pton(AF_INET,host,&addr)!=1) return 0;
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
    if (!put_record(buf,cap,&off,COLLAB_LAN_SERVICE,12,1,120,rd,rdoff))
        return 0;

    memset(rd,0,sizeof(rd));
    put16(rd+0,0);
    put16(rd+2,0);
    put16(rd+4,(uint16_t)port);
    rdoff=6;
    if (!dns_name_put(rd,sizeof(rd),&rdoff,target)) return 0;
    if (!put_record(buf,cap,&off,instance,33,0x8001,120,rd,rdoff))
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
    if (!put_record(buf,cap,&off,instance,16,0x8001,120,rd,rdoff))
        return 0;

    memcpy(a,&addr.s_addr,4);
    if (!put_record(buf,cap,&off,target,1,0x8001,120,a,4)) return 0;
    *outlen=off;
    return 1;
}

static int txt_value(const uint8_t *buf, size_t len, size_t start,
    size_t rdlen, const char *key, char *out, size_t cap) {
    size_t p=start, end=start+rdlen, klen=strlen(key);
    while (p<end) {
        size_t n=buf[p++];
        if (p+n>end) return 0;
        if (n>=klen && !memcmp(buf+p,key,klen) && n>klen) {
            size_t copy=n-klen;
            if (copy>=cap) return 0;
            memcpy(out,buf+p+klen,copy);
            out[copy]=0;
            return 1;
        }
        p+=n;
    }
    (void)len;
    return 0;
}

static int add_node(CollabLanNode *out, int cap, int *n,
    const CollabLanNode *node) {
    int i;
    if (!out || !n || !node || *n>=cap) return 0;
    for (i=0;i<*n;i++) {
        if (out[i].port==node->port && !strcmp(out[i].host,node->host) &&
            !strcmp(out[i].fp,node->fp)) {
            if (out[i].source!=COLLAB_LAN_SOURCE_MDNS &&
                node->source==COLLAB_LAN_SOURCE_MDNS)
                out[i].source=node->source;
            return 1;
        }
    }
    out[(*n)++]=*node;
    return 1;
}

static int parse_response(const uint8_t *buf, size_t len,
    CollabLanNode *out, int cap, int *n) {
    LanRecord recs[LAN_RECORDS_MAX];
    char ptrs[LAN_PTR_MAX][LAN_INSTANCE_MAX+1];
    int rn=0, pn=0, i, j;
    uint16_t flags, qd, an, ns, ar;
    size_t off=12;
    if (!buf || len<12 || !out || !n) return 0;
    flags=get16(buf+2);
    if (!(flags&0x8000)) return 0;
    qd=get16(buf+4);
    an=get16(buf+6);
    ns=get16(buf+8);
    ar=get16(buf+10);
    if ((unsigned)an+ns+ar>LAN_RECORDS_MAX) return 0;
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
            off+10>len) break;
        type=get16(buf+off);
        cls=get16(buf+off+2);
        rdlen=get16(buf+off+8);
        off+=10;
        if (off+rdlen>len) break;
        rstart=off;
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
            snprintf(r->name,sizeof(r->name),"%s",owner);
            txt_value(buf,len,rstart,rdlen,"name=",r->label,
                sizeof(r->label));
            txt_value(buf,len,rstart,rdlen,"fp=",r->fp,sizeof(r->fp));
            r->type=16;
            rn++;
        } else if ((type==1 || type==28) && rn<LAN_RECORDS_MAX) {
            LanRecord *r=&recs[rn];
            snprintf(r->name,sizeof(r->name),"%s",owner);
            if (type==1 && rdlen==4)
                inet_ntop(AF_INET,buf+rstart,r->addr,sizeof(r->addr));
            else if (type==28 && rdlen==16)
                inet_ntop(AF_INET6,buf+rstart,r->addr,sizeof(r->addr));
            if (r->addr[0]) {
                r->type=type;
                r->has_a=1;
                rn++;
            }
        }
        off=rstart+rdlen;
        (void)cls;
    }
    for (i=0;i<pn;i++) {
        LanRecord *srv=NULL, *txt=NULL, *addr=NULL;
        CollabLanNode node;
        for (j=0;j<rn;j++) {
            if (recs[j].type==33 && name_eq(recs[j].name,ptrs[i]))
                srv=&recs[j];
            else if (recs[j].type==16 && name_eq(recs[j].name,ptrs[i]))
                txt=&recs[j];
        }
        if (!srv || !txt || !txt->fp[0] || strlen(txt->fp)!=COLLAB_LAN_FP_MAX)
            continue;
        for (j=0;j<rn;j++)
            if ((recs[j].type==1 || recs[j].type==28) &&
                name_eq(recs[j].name,srv->target)) {
                addr=&recs[j];
                break;
            }
        if (!addr) continue;
        memset(&node,0,sizeof(node));
        snprintf(node.name,sizeof(node.name),"%.*s",COLLAB_LAN_NAME_MAX,
            txt->label[0]?txt->label:ptrs[i]);
        snprintf(node.host,sizeof(node.host),"%.*s",COLLAB_LAN_HOST_MAX,
            addr->addr);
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

static int mdns_socket(int port, int join, char *err, size_t errlen) {
    int fd;
    struct sockaddr_in addr;
    struct ip_mreq mreq;
    fd=socket(AF_INET,SOCK_DGRAM,0);
    if (fd<0) {
        snprintf(err,errlen,"lan: mdns socket: %s",strerror(errno));
        return -1;
    }
    if (!bind_reuse(fd)) {
        snprintf(err,errlen,"lan: mdns reuse: %s",strerror(errno));
        close(fd);
        return -1;
    }
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_ANY);
    addr.sin_port=htons((uint16_t)port);
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))!=0) {
        snprintf(err,errlen,"lan: mdns bind: %s",strerror(errno));
        close(fd);
        return -1;
    }
    if (join) {
        memset(&mreq,0,sizeof(mreq));
        if (inet_pton(AF_INET,LAN_MDNS_GROUP,&mreq.imr_multiaddr)!=1) {
            close(fd);
            return -1;
        }
        mreq.imr_interface.s_addr=htonl(INADDR_ANY);
        if (setsockopt(fd,IPPROTO_IP,IP_ADD_MEMBERSHIP,&mreq,
                sizeof(mreq))!=0) {
            snprintf(err,errlen,"lan: mdns membership: %s",strerror(errno));
            close(fd);
            return -1;
        }
    }
    if (!set_nonblock(fd)) {
        snprintf(err,errlen,"lan: mdns nonblock: %s",strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int udp_socket(char *err, size_t errlen) {
    int fd, one=1;
    struct sockaddr_in addr;
    fd=socket(AF_INET,SOCK_DGRAM,0);
    if (fd<0) {
        snprintf(err,errlen,"lan: udp socket: %s",strerror(errno));
        return -1;
    }
    setsockopt(fd,SOL_SOCKET,SO_BROADCAST,&one,sizeof(one));
    if (!bind_reuse(fd)) {
        snprintf(err,errlen,"lan: udp reuse: %s",strerror(errno));
        close(fd);
        return -1;
    }
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_ANY);
    addr.sin_port=htons(COLLAB_LAN_UDP_PORT);
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))!=0) {
        snprintf(err,errlen,"lan: udp bind: %s",strerror(errno));
        close(fd);
        return -1;
    }
    if (!set_nonblock(fd)) {
        snprintf(err,errlen,"lan: udp nonblock: %s",strerror(errno));
        close(fd);
        return -1;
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

static void send_mdns_response(void) {
    struct sockaddr_in addr;
    if (mdns_fd<0 || !ann_len) return;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons(LAN_MDNS_PORT);
    inet_pton(AF_INET,LAN_MDNS_GROUP,&addr.sin_addr);
    sendto(mdns_fd,ann_packet,ann_len,0,(struct sockaddr *)&addr,
        sizeof(addr));
}

static int is_service_query(const uint8_t *buf, size_t len) {
    uint16_t flags, qd;
    size_t off=12;
    int i;
    if (len<12) return 0;
    flags=get16(buf+2);
    if (flags&0x8000) return 0;
    qd=get16(buf+4);
    if (!qd || qd>8) return 0;
    for (i=0;i<qd;i++) {
        char name[LAN_INSTANCE_MAX+1];
        uint16_t type;
        if (!dns_name_read(buf,len,&off,name,sizeof(name)) ||
            off+4>len) return 0;
        type=get16(buf+off);
        off+=4;
        if (type==12 && name_eq(name,COLLAB_LAN_SERVICE)) return 1;
    }
    return 0;
}

static void handle_udp_query(const uint8_t *buf, size_t len,
    const struct sockaddr_in *from) {
    cJSON *obj, *type, *version;
    cJSON *out;
    char *text;
    int n;
    if (udp_fd<0 || !from || len>1024) return;
    obj=cJSON_ParseWithLength((const char *)buf,len);
    if (!obj) return;
    type=cJSON_GetObjectItemCaseSensitive(obj,"t");
    version=cJSON_GetObjectItemCaseSensitive(obj,"v");
    if (!cJSON_IsString(type) || strcmp(type->valuestring,
            "tompouce-discover") || !cJSON_IsNumber(version) ||
        version->valueint!=1) {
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
    cJSON_AddStringToObject(out,"host",ann_host);
    cJSON_AddNumberToObject(out,"port",ann_port);
    cJSON_AddStringToObject(out,"fp",ann_fp);
    text=cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!text) return;
    n=(int)strlen(text);
    sendto(udp_fd,text,(size_t)n,0,(const struct sockaddr *)from,
        sizeof(*from));
    free(text);
}

int collab_lan_announce_init(const char *name, const char *host, unsigned port,
    const char *fp, char *err, size_t errlen) {
    char first[256]="", dummy[1];
    if (!err || !errlen) {
        err=dummy;
        errlen=sizeof(dummy);
    }
    if (!collab_lan_name_ok(name) || !host || !*host || port==0 ||
        port>65535 || !fp || strlen(fp)!=COLLAB_LAN_FP_MAX) {
        snprintf(err,errlen,"lan: invalid announce fields");
        return 0;
    }
    collab_lan_announce_close();
    snprintf(ann_name,sizeof(ann_name),"%s",name);
    snprintf(ann_host,sizeof(ann_host),"%s",host);
    snprintf(ann_fp,sizeof(ann_fp),"%s",fp);
    ann_port=port;
    if (!build_response(name,host,port,fp,ann_packet,sizeof(ann_packet),
            &ann_len)) {
        snprintf(err,errlen,"lan: could not build mdns record");
        return 0;
    }
    mdns_fd=mdns_socket(LAN_MDNS_PORT,1,first,sizeof(first));
    if (mdns_fd<0) {
        snprintf(err,errlen,"%s",first);
    }
    udp_fd=udp_socket(first,sizeof(first));
    if (udp_fd<0 && mdns_fd<0) {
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

void collab_lan_announce_poll(void) {
    uint8_t buf[LAN_PACKET_MAX];
    struct sockaddr_in from;
    socklen_t fromlen;
    ssize_t n;
    double now;
    if (!ann_active) return;
    if (mdns_fd>=0) {
        for (;;) {
            fromlen=sizeof(from);
            n=recvfrom(mdns_fd,buf,sizeof(buf),0,(struct sockaddr *)&from,
                &fromlen);
            if (n<=0) break;
            if (is_service_query(buf,(size_t)n) && reply_ok())
                send_mdns_response();
        }
    }
    if (udp_fd>=0) {
        for (;;) {
            fromlen=sizeof(from);
            n=recvfrom(udp_fd,buf,sizeof(buf),0,(struct sockaddr *)&from,
                &fromlen);
            if (n<=0) break;
            handle_udp_query(buf,(size_t)n,&from);
        }
    }
    now=mono_now();
    if (now>=next_announce) {
        send_mdns_response();
        next_announce=now+LAN_ANNOUNCE_SECONDS;
    }
}

void collab_lan_announce_close(void) {
    if (mdns_fd>=0) close(mdns_fd);
    if (udp_fd>=0) close(udp_fd);
    mdns_fd=-1;
    udp_fd=-1;
    ann_active=0;
    ann_len=0;
    ann_name[0]=0;
    ann_host[0]=0;
    ann_fp[0]=0;
    ann_port=0;
    reply_count=0;
    reply_window=0.0;
}

int collab_lan_announce_active(void) {
    return ann_active;
}

static void parse_udp_node(const uint8_t *buf, size_t len,
    CollabLanNode *out, int cap, int *n) {
    cJSON *obj, *type, *version, *name, *host, *port, *fp;
    CollabLanNode node;
    if (len>1024) return;
    obj=cJSON_ParseWithLength((const char *)buf,len);
    if (!obj) return;
    type=cJSON_GetObjectItemCaseSensitive(obj,"t");
    version=cJSON_GetObjectItemCaseSensitive(obj,"v");
    name=cJSON_GetObjectItemCaseSensitive(obj,"name");
    host=cJSON_GetObjectItemCaseSensitive(obj,"host");
    port=cJSON_GetObjectItemCaseSensitive(obj,"port");
    fp=cJSON_GetObjectItemCaseSensitive(obj,"fp");
    if (cJSON_IsString(type) && !strcmp(type->valuestring,"tompouce-node") &&
        cJSON_IsNumber(version) && version->valueint==1 &&
        cJSON_IsString(name) && cJSON_IsString(host) &&
        cJSON_IsNumber(port) && cJSON_IsString(fp) &&
        strlen(fp->valuestring)==COLLAB_LAN_FP_MAX &&
        port->valuedouble>0 && port->valuedouble<=65535 &&
        floor(port->valuedouble)==port->valuedouble &&
        strlen(name->valuestring)<=COLLAB_LAN_NAME_MAX &&
        strlen(host->valuestring)<=COLLAB_LAN_HOST_MAX) {
        memset(&node,0,sizeof(node));
        snprintf(node.name,sizeof(node.name),"%s",name->valuestring);
        snprintf(node.host,sizeof(node.host),"%s",host->valuestring);
        node.port=(unsigned)port->valuedouble;
        snprintf(node.fp,sizeof(node.fp),"%s",fp->valuestring);
        node.source=COLLAB_LAN_SOURCE_UDP;
        add_node(out,cap,n,&node);
    }
    cJSON_Delete(obj);
}

int collab_lan_scan(CollabLanNode *out, int cap, int timeout_ms,
    char *err, size_t errlen) {
    int n=0, mdns=-1, udp=-1;
    int mdns_ms, udp_ms, i;
    double end;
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
    mdns_ms=timeout_ms*2/3;
    udp_ms=timeout_ms-mdns_ms;
    if (!build_query(query,sizeof(query),&query_len)) {
        snprintf(err,errlen,"lan: query build failed");
        return 0;
    }
    mdns=mdns_socket(LAN_MDNS_PORT,1,first,sizeof(first));
    if (mdns>=0) {
        struct sockaddr_in dst;
        double requery;
        memset(&dst,0,sizeof(dst));
        dst.sin_family=AF_INET;
        dst.sin_port=htons(LAN_MDNS_PORT);
        inet_pton(AF_INET,LAN_MDNS_GROUP,&dst.sin_addr);
        sendto(mdns,query,query_len,0,(struct sockaddr *)&dst,sizeof(dst));
        requery=mono_now()+0.25;
        end=mono_now()+(double)mdns_ms/1000.0;
        while (mono_now()<end) {
            if (mono_now()>=requery) {
                sendto(mdns,query,query_len,0,(struct sockaddr *)&dst,
                    sizeof(dst));
                requery=mono_now()+10.0;
            }
            struct pollfd pfd={.fd=mdns,.events=POLLIN};
            int rc=poll(&pfd,1,100);
            if (rc<0 && errno==EINTR) continue;
            if (rc>0) {
                uint8_t buf[LAN_PACKET_MAX];
                struct sockaddr_in from;
                socklen_t fromlen;
                ssize_t got;
                for (;;) {
                    fromlen=sizeof(from);
                    got=recvfrom(mdns,buf,sizeof(buf),0,
                        (struct sockaddr *)&from,&fromlen);
                    if (got<=0) break;
                    parse_response(buf,(size_t)got,out,cap,&n);
                }
            }
            collab_lan_announce_poll();
            if (n>=cap) break;
        }
    }
    if (n==0) {
        struct sockaddr_in dst;
        uint8_t buf[LAN_PACKET_MAX];
        static const char q[]="{\"t\":\"tompouce-discover\",\"v\":1}";
        udp=socket(AF_INET,SOCK_DGRAM,0);
        if (udp>=0) {
            int one=1;
            setsockopt(udp,SOL_SOCKET,SO_BROADCAST,&one,sizeof(one));
            memset(&dst,0,sizeof(dst));
            dst.sin_family=AF_INET;
            dst.sin_port=htons(COLLAB_LAN_UDP_PORT);
            inet_pton(AF_INET,"255.255.255.255",&dst.sin_addr);
            sendto(udp,q,sizeof(q)-1,0,(struct sockaddr *)&dst,
                sizeof(dst));
            inet_pton(AF_INET,"127.0.0.1",&dst.sin_addr);
            sendto(udp,q,sizeof(q)-1,0,(struct sockaddr *)&dst,
                sizeof(dst));
            end=mono_now()+(double)udp_ms/1000.0;
            while (mono_now()<end) {
                struct pollfd pfd={.fd=udp,.events=POLLIN};
                int rc=poll(&pfd,1,100);
                if (rc<0 && errno==EINTR) continue;
                if (rc>0) {
                    struct sockaddr_in from;
                    socklen_t fromlen;
                    ssize_t got;
                    for (;;) {
                        fromlen=sizeof(from);
                        got=recvfrom(udp,buf,sizeof(buf),0,
                            (struct sockaddr *)&from,&fromlen);
                        if (got<=0) break;
                        parse_udp_node(buf,(size_t)got,out,cap,&n);
                    }
                }
                collab_lan_announce_poll();
                if (n>=cap) break;
            }
        }
    }
    if (mdns>=0) close(mdns);
    if (udp>=0) close(udp);
    if (n==0 && mdns<0 && udp<0) {
        snprintf(err,errlen,"%s",first[0]?first:
            "lan: discovery sockets unavailable");
        return 0;
    }
    for (i=0;i<n;i++) {
        if (!out[i].name[0])
            snprintf(out[i].name,sizeof(out[i].name),"node-%d",i+1);
    }
    return n;
}
