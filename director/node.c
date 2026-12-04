#include "node.h"
#include "collab_crypto.h"
#include "collab_lan.h"
#include <arpa/inet.h>
#include <sodium.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char node_name[COLLAB_LAN_NAME_MAX+1]="tompouce";
static char node_fp[COLLAB_LAN_FP_MAX+1];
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
        snprintf(node_fp,sizeof(node_fp),"%s","0000000000000000");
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

static int lan_address(const char *listen_host, char *out, size_t cap) {
    struct in_addr addr;
    if (!out || cap<2) return 0;
    out[0]=0;
    if (listen_host && *listen_host && strcmp(listen_host,"0.0.0.0") &&
        strcmp(listen_host,"*")) {
        if (inet_pton(AF_INET,listen_host,&addr)!=1) return 0;
        if (ntohl(addr.s_addr)>>24==127) return 0;
        snprintf(out,cap,"%s",listen_host);
        return 1;
    }
    return collab_lan_default_address(out,cap);
}

int director_lan_start(const char *listen_host, unsigned port) {
    char address[COLLAB_LAN_HOST_MAX+1];
    char err[256]="";
    if (lan_started) return 1;
    if (!port || !lan_address(listen_host,address,sizeof(address)))
        return 0;
    if (!collab_lan_announce_init(node_name,address,port,node_fp,err,
            sizeof(err))) {
        fprintf(stderr,"tompouce-director: LAN discovery disabled: %s\n",
            err[0]?err:"no reason");
        return 0;
    }
    lan_started=1;
    fprintf(stderr,"tompouce-director: LAN node %s fp=%s at %s:%u\n",
        node_name,node_fp,address,port);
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
