/* End-to-end LAN discovery and public-lobby join against a real director.
   The director binds a non-loopback address in --insecure-lan mode; the
   client finds it over mDNS/UDP, reads /v1/rooms and joins the lobby. */
#include <arpa/inet.h>
#include <curl/curl.h>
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
#include "collab_proto.h"

#ifndef TOMPOUCE_DIRECTOR_BIN
#define TOMPOUCE_DIRECTOR_BIN "build/tompouce-director"
#endif

static pid_t child=-1;
static char state[]="/tmp/tompouce-lan-join-XXXXXX";
static void remove_tree(const char *path);

static void cleanup(void) {
    if (child>0) {
        kill(child,SIGTERM);
        waitpid(child,NULL,0);
        child=-1;
    }
    remove_tree(state);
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

typedef struct {
    char text[8192];
    size_t len;
} RoomListBody;

static size_t read_body(char *data, size_t size, size_t n, void *arg) {
    RoomListBody *body=arg;
    if (size && n>(sizeof(body->text)-1-body->len)/size) return 0;
    memcpy(body->text+body->len,data,size*n);
    body->len+=size*n;
    body->text[body->len]=0;
    return size*n;
}

static void check_room_list(const CollabLanNode *node, const char *private_id) {
    char url[320], origin[320], authority[COLLAB_LAN_HOST_MAX+8];
    RoomListBody body={0};
    long status=0;
    CURL *curl=curl_easy_init();
    struct curl_slist *headers=curl_slist_append(NULL,
        "Origin: http://unrelated.example");
    check(curl && headers,"allocate HTTP check");
    check(collab_lan_url_host(node->host,authority,sizeof(authority)),
        "format discovered authority");
    snprintf(url,sizeof(url),"http://%s:%u/v1/rooms",authority,node->port);
    curl_easy_setopt(curl,CURLOPT_URL,url);
    curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers);
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,read_body);
    curl_easy_setopt(curl,CURLOPT_WRITEDATA,&body);
    curl_easy_setopt(curl,CURLOPT_PROXY,"");
    curl_easy_setopt(curl,CURLOPT_TIMEOUT,3L);
    check(curl_easy_perform(curl)==CURLE_OK,"cross-origin HTTP response");
    curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    check(status==403,"cross-origin LAN room list refused");
    curl_slist_free_all(headers);
    body.len=0;
    snprintf(origin,sizeof(origin),"Origin: http://%s:%u",authority,node->port);
    headers=curl_slist_append(NULL,origin);
    check(headers!=NULL,"allocate same-origin header");
    curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers);
    check(curl_easy_perform(curl)==CURLE_OK,"same-origin HTTP response");
    curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    check(status==200,"same-origin LAN room list allowed");
    check(strstr(body.text,"private room")!=NULL &&
        strstr(body.text,private_id)==NULL,"raw JSON hides private room id");
    curl_slist_free_all(headers);
    headers=curl_slist_append(NULL,"Host: untrusted.example");
    check(headers!=NULL,"allocate unexpected Host header");
    body.len=0;
    curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers);
    check(curl_easy_perform(curl)==CURLE_OK,"unexpected Host HTTP response");
    curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    check(status==403,"LAN room list refuses a DNS Host without Origin");
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    curl=curl_easy_init();
    check(curl!=NULL,"allocate WebSocket client");
    headers=curl_slist_append(NULL,"Origin: http://untrusted.example");
    check(headers!=NULL,"allocate WebSocket Origin");
    {
        struct curl_slist *with_protocol=curl_slist_append(headers,
            "Sec-WebSocket-Protocol: " CP_SUBPROTOCOL);
        check(with_protocol!=NULL,"allocate WebSocket subprotocol");
        headers=with_protocol;
    }
    snprintf(url,sizeof(url),"ws://%s:%u/v1",authority,node->port);
    curl_easy_setopt(curl,CURLOPT_URL,url);
    curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers);
    curl_easy_setopt(curl,CURLOPT_PROXY,"");
    curl_easy_setopt(curl,CURLOPT_TIMEOUT,3L);
    curl_easy_setopt(curl,CURLOPT_CONNECT_ONLY,2L);
    (void)curl_easy_perform(curl);
    status=0;
    curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    check(status==403,"cross-origin WebSocket upgrade refused");
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
}

int main(void) {
    char address[COLLAB_LAN_HOST_MAX+1]="";
    char room_id[27];
    uint8_t room_key[32];
    char lobby[128], err[512]="";
    char authority[COLLAB_LAN_HOST_MAX+8];
    CollabConfig cfg={0};
    CollabLanNode loop6;
    CollabLanNode nodes[16];
    CollabLanRoom rooms[8];
    int port, n, i, found=-1, found6=-1, room=-1, private_rooms=0;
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
    for (i=0;i<n;i++) {
        if (strcmp(nodes[i].name,"lan-test") || nodes[i].port!=(unsigned)port)
            continue;
        if (collab_lan_host_is_v6(nodes[i].host)) found6=i;
        else found=i;
    }
    check(found>=0,"discovered lan-test over IPv4");
    check(collab_lan_url_host(nodes[found].host,authority,sizeof(authority)),
        "format IPv4 authority");
    snprintf(cfg.url,sizeof(cfg.url),"ws://%s:%u/v1",authority,
        nodes[found].port);
    check(collab_connect(&cfg,err,sizeof(err)),err);
    check(collab_host_room(err,sizeof(err)),err);
    check_room_list(&nodes[found],collab_room_id());
    if (found6>=0) {
        check(!strcmp(nodes[found].fp,nodes[found6].fp),
            "both address families advertise the same director identity");
        check_room_list(&nodes[found6],collab_room_id());
    }
    {
        int probe=socket(AF_INET6,SOCK_STREAM,0);
        if (probe>=0) {
            close(probe);
            loop6=nodes[found];
            snprintf(loop6.host,sizeof(loop6.host),"::1");
            check_room_list(&loop6,collab_room_id());
        } else memset(&loop6,0,sizeof(loop6));
    }
    n=collab_lan_rooms(&nodes[found],rooms,8,err,sizeof(err));
    for (i=0;i<n;i++) {
        if (rooms[i].public_room && !strcmp(rooms[i].label,"testlobby") &&
            !strcmp(rooms[i].room,room_id)) room=i;
        if (!rooms[i].public_room && rooms[i].invite && !rooms[i].room[0])
            private_rooms++;
    }
    check(room>=0,"room list contains the lobby");
    check(private_rooms==1,"private room requires an invite");
    check(collab_room_delete(err,sizeof(err)),err);
    check(collab_join_lan_lobby(nodes[found].host,nodes[found].port,
        rooms[room].room,err,sizeof(err)),err);
    check(collab_joined() && collab_is_lobby(),"joined public lobby");
    {
        char host_err[512]="";
        int before=collab_lan_rooms(&nodes[found],rooms,8,host_err,
            sizeof(host_err));
        int after;
        check(before>0 && !host_err[0],"room list before rejected host");
        check(!collab_host_room(host_err,sizeof(host_err)),
            "host rejects an already joined room");
        check(strstr(host_err,"Leave the current room before hosting")!=NULL,
            "host rejection explains how to proceed");
        check(collab_joined() && collab_is_lobby(),
            "rejected host preserves lobby membership");
        after=collab_lan_rooms(&nodes[found],rooms,8,host_err,
            sizeof(host_err));
        check(after==before,"rejected host creates no room");
    }
    for (i=0;i<20;i++) {
        if (collab_poll(100)<0) break;
    }
    collab_leave_room();
    if (found6>=0) {
        check(collab_join_lan_lobby(nodes[found6].host,nodes[found6].port,
            room_id,err,sizeof(err)),err);
        check(collab_joined() && collab_is_lobby(),"joined the discovered IPv6 lobby");
        collab_leave_room();
        puts("collab lan join: discovered and joined over IPv6");
    }
    if (loop6.host[0]) {
        check(collab_join_lan_lobby(loop6.host,loop6.port,room_id,
            err,sizeof(err)),err);
        check(collab_joined() && collab_is_lobby(),"joined the same lobby over IPv6");
        collab_leave_room();
    }
    puts("collab lan scan + lobby join ok");
    return 0;
}
