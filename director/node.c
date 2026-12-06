#include "node.h"
#include "collab_crypto.h"
#include "collab_lan.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sodium.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static char node_name[COLLAB_LAN_NAME_MAX+1]="tompouce";
static char node_fp[COLLAB_LAN_FP_MAX+1];
static char lan_host4[COLLAB_LAN_HOST_MAX+1];
static char lan_host6[COLLAB_LAN_HOST_MAX+1];
static unsigned lan_port;
static int lan_started=0;

static void default_name(char *out, size_t cap) {
    char host[128]="";
    size_t i, n;
    if (gethostname(host,sizeof(host)-1)!=0) host[0]=0;
    host[sizeof(host)-1]=0;
    n=strnlen(host,sizeof(host));
    for (i=0;i<n && i<COLLAB_LAN_NAME_MAX;i++) {
        if (host[i]=='.' || host[i]=='\\' || (unsigned char)host[i]<0x20 ||
            host[i]==0x7f) out[i]='-';
        else out[i]=host[i];
    }
    out[i]=0;
    if (!collab_lan_name_ok(out)) snprintf(out,cap,"tompouce");
}

void director_node_init(const char *name) {
    uint8_t pk[crypto_sign_PUBLICKEYBYTES];
    uint8_t sk[crypto_sign_SECRETKEYBYTES];
    if (name && *name && collab_lan_name_ok(name))
        snprintf(node_name,sizeof(node_name),"%s",name);
    else
        default_name(node_name,sizeof(node_name));
    if (sodium_init()<0) {
        node_fp[0]=0;
        return;
    }
    if (crypto_sign_keypair(pk,sk)!=0)
        randombytes_buf(pk,sizeof(pk));
    ccr_fingerprint(pk,node_fp);
    sodium_memzero(sk,sizeof(sk));
    sodium_memzero(pk,sizeof(pk));
}

const char *director_node_name(void) {
    return node_name;
}

const char *director_node_fp(void) {
    return node_fp;
}

int director_node_rename(const char *name, char *err, size_t errlen) {
    if (!name || !collab_lan_name_ok(name)) {
        if (err && errlen) snprintf(err,errlen,"invalid node name");
        return 0;
    }
    if (lan_started &&
        !collab_lan_announce_rename(name,err,errlen))
        return 0;
    snprintf(node_name,sizeof(node_name),"%s",name);
    return 1;
}

static int lan_loopback(const char *host) {
    struct in_addr addr4;
    struct in6_addr addr6;
    return (inet_pton(AF_INET,host,&addr4)==1 &&
        (ntohl(addr4.s_addr)>>24)==127) ||
        (inet_pton(AF_INET6,host,&addr6)==1 && IN6_IS_ADDR_LOOPBACK(&addr6));
}

int director_lan_start(const char *listen_host, unsigned port) {
    char ipv4[COLLAB_LAN_HOST_MAX+1], ipv6[COLLAB_LAN_HOST_MAX+1];
    const char *host4=NULL, *host6=NULL;
    char err[256]="";
    if (lan_started) return 1;
    if (!port || !node_fp[0]) return 0;
    if (!listen_host) {
        if (collab_lan_default_address(ipv4,sizeof(ipv4))) host4=ipv4;
        if (collab_lan_default_address6(ipv6,sizeof(ipv6))) host6=ipv6;
    } else if (collab_lan_host_ok(listen_host) && !lan_loopback(listen_host)) {
        if (collab_lan_host_is_v6(listen_host)) host6=listen_host;
        else host4=listen_host;
    }
    if (!host4 && !host6) return 0;
    snprintf(lan_host4,sizeof(lan_host4),"%s",host4?host4:"");
    snprintf(lan_host6,sizeof(lan_host6),"%s",host6?host6:"");
    lan_port=port;
    if (!collab_lan_announce_init_dual(node_name,host4,host6,port,node_fp,err,
            sizeof(err))) {
        fprintf(stderr,"tompouce-director: LAN discovery disabled: %s\n",
            err[0]?err:"no reason");
        return 0;
    }
    lan_started=1;
    if (host4)
        fprintf(stderr,"tompouce-director: LAN node %s fp=%s at %s:%u\n",
            node_name,node_fp,host4,port);
    if (host6)
        fprintf(stderr,"tompouce-director: LAN node %s fp=%s at [%s]:%u\n",
            node_name,node_fp,host6,port);
    return 1;
}

void director_lan_poll(void) {
    if (lan_started) collab_lan_announce_poll();
}

void director_lan_stop(void) {
    if (!lan_started) return;
    collab_lan_announce_close();
    lan_started=0;
}
