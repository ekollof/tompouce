/* LAN discovery: name validation, mDNS/UDP announcement and browsing. */
#include <assert.h>
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "collab_lan.h"

static void malformed_probe(void) {
    struct sockaddr_in addr;
    uint8_t buf[512];
    int fd=socket(AF_INET,SOCK_DGRAM,0);
    int i, j;
    assert(fd>=0);
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=htons(5353);
    for (i=0;i<64;i++) {
        for (j=0;j<(int)sizeof(buf);j++) buf[j]=(uint8_t)rand();
        sendto(fd,buf,sizeof(buf),0,(struct sockaddr *)&addr,sizeof(addr));
        addr.sin_port=htons(COLLAB_LAN_UDP_PORT);
        sendto(fd,buf,(size_t)((i*37)%sizeof(buf)),0,
            (struct sockaddr *)&addr,sizeof(addr));
        addr.sin_port=htons(5353);
        collab_lan_announce_poll();
    }
    close(fd);
}

static void udp_fallback_probe(void) {
    static const char query[]="{\"t\":\"tompouce-discover\",\"v\":1}";
    static const char malformed[]="{\"t\":\"tompouce-discover\",\"v\":1}junk";
    struct sockaddr_in addr;
    struct timeval tv={.tv_sec=2,.tv_usec=0};
    char buf[2048];
    cJSON *obj, *name, *host, *port, *fp, *type;
    ssize_t n=-1;
    int fd=socket(AF_INET,SOCK_DGRAM,0);
    int i;
    assert(fd>=0);
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons(COLLAB_LAN_UDP_PORT);
    assert(inet_pton(AF_INET,"127.0.0.1",&addr.sin_addr)==1);
    assert(sendto(fd,malformed,sizeof(malformed)-1,0,
        (struct sockaddr *)&addr,sizeof(addr))==(ssize_t)(sizeof(malformed)-1));
    collab_lan_announce_poll();
    assert(recv(fd,buf,sizeof(buf),MSG_DONTWAIT)<0);
    assert(sendto(fd,query,sizeof(query)-1,0,(struct sockaddr *)&addr,
        sizeof(addr))==(ssize_t)(sizeof(query)-1));
    int found=0;
    for (i=0;i<40 && !found;i++) {
        collab_lan_announce_poll();
        n=recv(fd,buf,sizeof(buf)-1,MSG_DONTWAIT);
        if (n<=0) {
            usleep(50000);
            continue;
        }
        buf[n]=0;
        obj=cJSON_ParseWithLength(buf,(size_t)n);
        if (!obj) continue;
        type=cJSON_GetObjectItemCaseSensitive(obj,"t");
        name=cJSON_GetObjectItemCaseSensitive(obj,"name");
        host=cJSON_GetObjectItemCaseSensitive(obj,"host");
        port=cJSON_GetObjectItemCaseSensitive(obj,"port");
        fp=cJSON_GetObjectItemCaseSensitive(obj,"fp");
        if (cJSON_IsString(type) && !strcmp(type->valuestring,
                "tompouce-node") &&
            cJSON_IsString(name) && !strcmp(name->valuestring,"test-node") &&
            cJSON_IsString(host) && !strcmp(host->valuestring,"127.0.0.1") &&
            cJSON_IsNumber(port) && port->valueint==7420 &&
            cJSON_IsString(fp) &&
            !strcmp(fp->valuestring,"abcdefghijklmnop"))
            found=1;
        cJSON_Delete(obj);
    }
    close(fd);
    assert(found);
}

int main(void) {
    CollabLanNode nodes[8];
    char err[256]="";
    int n, i, found=0;
    int probe6=socket(AF_INET6,SOCK_DGRAM,0);
    assert(collab_lan_name_ok("living-room"));
    assert(!collab_lan_name_ok("bad.name"));
    assert(!collab_lan_name_ok(""));
    assert(!collab_lan_host_ok("127.0.0.1@other.example"));
    assert(!collab_lan_host_ok("224.0.0.251"));
    assert(collab_lan_host_ok("fd00::1"));
    assert(collab_lan_host_ok("fe80::1%lo"));
    assert(!collab_lan_host_ok("fe80::1%"));
    assert(!collab_lan_host_ok("2001:db8::1"));
    {
        char url[64];
        assert(collab_lan_url_host("fd00::1",url,sizeof(url)) &&
            !strcmp(url,"[fd00::1]"));
        assert(collab_lan_url_host("fe80::1%lo",url,sizeof(url)) &&
            !strcmp(url,"[fe80::1%25lo]"));
    }
    assert(collab_lan_announce_init_dual("test-node","127.0.0.1",
        probe6>=0?"::1":NULL,7420,
        "abcdefghijklmnop",err,sizeof(err)));
    if (probe6>=0) close(probe6);
    assert(collab_lan_announce_active());
    malformed_probe();
    udp_fallback_probe();
    n=collab_lan_scan(nodes,8,1500,err,sizeof(err));
    for (i=0;i<n;i++) {
        if (strcmp(nodes[i].name,"test-node") || nodes[i].port!=7420 ||
            strcmp(nodes[i].fp,"abcdefghijklmnop")) continue;
        found++;
        assert(!strcmp(nodes[i].host,"127.0.0.1"));
    }
    assert(found==1);
    collab_lan_announce_close();
    assert(!collab_lan_announce_active());
    puts("collab lan discovery ok");
    return 0;
}
