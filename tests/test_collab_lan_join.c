/* End-to-end LAN discovery and public-lobby join against a real director.
   The director binds a non-loopback address in --insecure-lan mode; the
   client finds it over mDNS/UDP, reads /v1/rooms and joins the lobby. */
#include <arpa/inet.h>
#include <errno.h>
#include <ftw.h>
#include <signal.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "collab.h"
#include "collab_crypto.h"
#include "collab_lan.h"

#ifndef TOMPOUCE_DIRECTOR_BIN
#define TOMPOUCE_DIRECTOR_BIN "build/tompouce-director"
#endif

static pid_t child=-1;

static void cleanup(void) {
    if (child>0) {
        kill(child,SIGTERM);
        waitpid(child,NULL,0);
        child=-1;
    }
}

static int remove_cb(const char *path, const struct stat *st, int flag,
    struct FTW *ftw) {
    (void)st;
    (void)flag;
    (void)ftw;
    return remove(path);
}

static void remove_tree(const char *path) {
    if (path) nftw(path,remove_cb,64,FTW_DEPTH|FTW_PHYS);
}

static int free_port(void) {
    struct sockaddr_in addr;
    socklen_t len=sizeof(addr);
    int fd, port;
    fd=socket(AF_INET,SOCK_STREAM,0);
    if (fd<0) return 0;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=0;
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))!=0 ||
        getsockname(fd,(struct sockaddr *)&addr,&len)!=0) {
        close(fd);
        return 0;
    }
    port=ntohs(addr.sin_port);
    close(fd);
    return port;
}

static int wait_ready(int port) {
    int i;
    struct sockaddr_in addr;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons((uint16_t)port);
    inet_pton(AF_INET,"127.0.0.1",&addr.sin_addr);
    for (i=0;i<100;i++) {
        int fd=socket(AF_INET,SOCK_STREAM,0);
        if (fd>=0) {
            int ok=connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0;
            close(fd);
            if (ok) return 1;
        }
        usleep(50000);
    }
    return 0;
}

static void check(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr,"collab lan join FAILED: %s\n",what);
        exit(1);
    }
}

int main(void) {
    char address[COLLAB_LAN_HOST_MAX+1]="";
    char room_id[27];
    uint8_t room_key[32];
    char port_text[32], lobby[128], err[512]="";
    char state[]="/tmp/tompouce-lan-join-XXXXXX";
    CollabLanNode nodes[16];
    CollabLanRoom rooms[8];
    int port, n, i, found=-1, room=-1;
    if (access(TOMPOUCE_DIRECTOR_BIN,X_OK)!=0) {
        puts("collab lan join skipped: no director binary");
        return 0;
    }
    if (!collab_lan_default_address(address,sizeof(address))) {
        puts("collab lan join skipped: no LAN address");
        return 0;
    }
    if (!mkdtemp(state)) {
        perror("mkdtemp");
        return 1;
    }
    setenv("XDG_CONFIG_HOME",state,1);
    setenv("XDG_CACHE_HOME",state,1);
    atexit(cleanup);
    check(ccr_init(),"sodium init");
    check(collab_generate_room(room_id,room_key),"generate lobby id");
    sodium_memzero(room_key,sizeof(room_key));
    port=free_port();
    check(port>0,"free port");
    snprintf(port_text,sizeof(port_text),"%d",port);
    snprintf(lobby,sizeof(lobby),"testlobby=%s",room_id);
    child=fork();
    check(child>=0,"fork director");
    if (child==0) {
        char listen[64];
        snprintf(listen,sizeof(listen),"0.0.0.0:%d",port);
        execl(TOMPOUCE_DIRECTOR_BIN,"tompouce-director","--listen",listen,
            "--insecure-lan","--node-name","lan-test","--lobby",lobby,
            (char *)NULL);
        _exit(127);
    }
    check(wait_ready(port),"director ready");
    n=collab_lan_scan(nodes,16,2000,err,sizeof(err));
    for (i=0;i<n;i++)
        if (!strcmp(nodes[i].name,"lan-test") && nodes[i].port==(unsigned)port)
            found=i;
    check(found>=0,"discovered lan-test");
    n=collab_lan_rooms(&nodes[found],rooms,8,err,sizeof(err));
    for (i=0;i<n;i++)
        if (rooms[i].public_room && !strcmp(rooms[i].label,"testlobby") &&
            !strcmp(rooms[i].room,room_id)) room=i;
    check(room>=0,"room list contains the lobby");
    check(collab_join_lan_lobby(nodes[found].host,nodes[found].port,
        rooms[room].room,err,sizeof(err)),err);
    check(collab_joined() && collab_is_lobby(),"joined public lobby");
    for (i=0;i<20;i++) {
        if (collab_poll(100)<0) break;
    }
    collab_leave_room();
    cleanup();
    remove_tree(state);
    puts("collab lan scan + lobby join ok");
    return 0;
}
