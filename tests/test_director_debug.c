/* Loopback-only operator introspection (debug routes). Unit shape for the
   census builder and the loopback gate, plus a live binary check: the
   debug port serves the census and 404s everything else, and a
   non-loopback debug bind is refused. No network beyond loopback. */
#include "../director/web_debug.c"
#include "../director/room.c"
#include "../director/rate_limits.c"
#include "../director/blob_store.c"
#include "../director/store.c"
#include "../src/collab_proto.c"
#include <assert.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
static const char ROOM[]="mfrggzdfmztwq2lknnwg23tpoa";
static void check_rip(void) {
    /* Numeric loopback only: hostname strings fail closed. */
    assert(director_web_rip_loopback("127.0.0.1")==1);
    assert(director_web_rip_loopback("127.9.9.9")==1);
    assert(director_web_rip_loopback("127.0.0.2")==1);
    assert(director_web_rip_loopback("::1")==1);
    assert(director_web_rip_loopback("::ffff:127.0.0.1")==1);
    assert(director_web_rip_loopback("192.168.1.1")==0);
    assert(director_web_rip_loopback("10.0.0.1")==0);
    assert(director_web_rip_loopback("8.8.8.8")==0);
    assert(director_web_rip_loopback("0.0.0.0")==0);
    assert(director_web_rip_loopback("::")==0);
    assert(director_web_rip_loopback("localhost")==0);
    assert(director_web_rip_loopback("")==0);
    assert(director_web_rip_loopback(NULL)==0);
    assert(director_web_rip_loopback("garbage")==0);
    assert(director_web_rip_loopback("127.0.0.1\nInject: x")==0);
    assert(director_web_peer_loopback(NULL)==0);
    printf("debug rip gate   ok\n");
}
static void check_health(void) {
    char body[64];
    assert(director_web_debug_health(body,sizeof(body))==
        sizeof("{\"status\":\"ok\",\"debug\":1}")-1);
    assert(!strcmp(body,"{\"status\":\"ok\",\"debug\":1}"));
    assert(director_web_debug_health(body,10)==0);
    assert(director_web_debug_health(NULL,sizeof(body))==0);
    printf("debug health     ok\n");
}
static void check_rooms_empty(void) {
    char *body=director_web_debug_rooms(1000000u);
    assert(body);
    assert(!strcmp(body,"{\"rooms\":[]}"));
    free(body);
    printf("debug rooms empty ok\n");
}
static void check_rooms_lobby(void) {
    DirectorRoom *room;
    DirectorMember *member;
    uint8_t pk[32];
    char *body;
    memset(pk,7,sizeof(pk));
    assert(director_lobby_add("tokyo",ROOM)==1);
    room=director_room_claim(ROOM);
    assert(room && room->used);
    assert(!room->is_lobby);
    room->is_lobby=1;
    room->epoch_cps=0.5;
    room->quantum_num=0;
    room->quantum_den=1;
    member=director_member_add(room,pk,0,900000u);
    assert(member && member->id==1);
    member->profile=strdup("fixture-private-profile");
    assert(member->profile);
    body=director_web_debug_rooms(1000000u);
    assert(body);
    assert(strstr(body,"\"id\":\"mfrggzdfmztwq2lknnwg23tpoa\""));
    assert(strstr(body,"\"lobby\":\"tokyo\""));
    assert(strstr(body,"\"id\":1"));
    assert(strstr(body,"\"role\":\"editor\""));
    assert(strstr(body,"\"listener\":false"));
    assert(strstr(body,"\"slots_used\":0"));
    assert(strstr(body,"\"cps\":0.500000"));
    assert(!strstr(body,"fixture-private-profile") &&
        !strstr(body,"\"pk\"") && !strstr(body,"\"resume\""));
    /* last_seen 900000us at now 1000000us: 0.1s, prints 0s. */
    assert(strstr(body,"\"last_seen_s\":0"));
    free(body);
    /* A now before last_seen clamps to 0 instead of wrapping. */
    body=director_web_debug_rooms(100u);
    assert(body && strstr(body,"\"last_seen_s\":0"));
    free(body);
    /* Non-lobby rooms report lobby:false (id not in the registry).
       Last char stays in the zero-pad-bit set so the id validates. */
    {
        DirectorRoom *plain;
        static const char PLAIN[]="mfrggzdfmztwq2lknnwg23tpoe";
        plain=director_room_claim(PLAIN);
        assert(plain && plain->used);
        body=director_web_debug_rooms(1000000u);
        assert(body && strstr(body,"\"lobby\":false"));
        assert(strstr(body,"\"id\":\"mfrggzdfmztwq2lknnwg23tpoe\""));
        free(body);
    }
    printf("debug rooms lobby ok\n");
}
/* Live binary: raw-socket HTTP/1.0 GET (plaintext debug port). */
static int free_port(int base) {
    int attempt;
    for (attempt=0;attempt<20;attempt++) {
        int fd=socket(AF_INET,SOCK_STREAM,0);
        struct sockaddr_in addr;
        if (fd<0) continue;
        memset(&addr,0,sizeof(addr));
        addr.sin_family=AF_INET;
        addr.sin_port=htons((uint16_t)(base+attempt));
        addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))==0) {
            close(fd);
            return base+attempt;
        }
        close(fd);
    }
    return -1;
}
static void wait_tcp(int port) {
    int attempt;
    for (attempt=0;attempt<50;attempt++) {
        int fd=socket(AF_INET,SOCK_STREAM,0);
        struct sockaddr_in addr;
        int ok=0;
        if (fd>=0) {
            memset(&addr,0,sizeof(addr));
            addr.sin_family=AF_INET;
            addr.sin_port=htons((uint16_t)port);
            addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
            ok=connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0;
            close(fd);
        }
        if (ok) return;
        usleep(20000);
    }
    assert(0 && "debug TCP listener");
}
static int http_request(int port, const char *method, const char *path,
    const char *headers, char *out, size_t cap, int *status) {
    int fd=socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in addr;
    char req[256];
    size_t used=0;
    ssize_t got;
    int n;
    assert(fd>=0);
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons((uint16_t)port);
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    assert(connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0);
    n=snprintf(req,sizeof(req),"%s %s HTTP/1.0\r\n%s"
        "Connection: close\r\n\r\n",method,path,headers);
    assert(n>0 && (size_t)n<sizeof(req));
    assert(write(fd,req,(size_t)n)==n);
    for (;;) {
        char chunk[1024];
        got=read(fd,chunk,sizeof(chunk));
        if (got<0) continue;
        if (!got) break;
        if (used+(size_t)got<cap) {
            memcpy(out+used,chunk,(size_t)got);
            used+=(size_t)got;
        }
    }
    close(fd);
    out[used<cap?used:cap-1]=0;
    *status=0;
    if (sscanf(out,"HTTP/1.%*d %d",status)!=1) *status=0;
    return used>0;
}
static int http_get(int port, const char *path, char *out, size_t cap,
    int *status) {
    return http_request(port,"GET",path,"Host: 127.0.0.1\r\n",
        out,cap,status);
}
static void check_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char template[]="/tmp/tompouce-debug-XXXXXX";
    char *dir=mkdtemp(template);
    char addr[64], daddr[64], statedir[1096];
    char *args[16];
    int n=0, port, dport, status=0;
    pid_t pid;
    char out[65536];
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("debug live       skipped (no director binary)\n");
        return;
    }
    assert(dir);
    port=free_port(17831);
    dport=free_port(17871);
    assert(port>0 && dport>0);
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    snprintf(daddr,sizeof(daddr),"127.0.0.1:%d",dport);
    snprintf(statedir,sizeof(statedir),"%s/state",dir);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        args[n++]=(char *)binary;
        args[n++]="--listen";
        args[n++]=addr;
        args[n++]="--debug-listen";
        args[n++]=daddr;
        args[n++]="--state-dir";
        args[n++]=statedir;
        args[n++]="--lobby";
        args[n++]="tokyo=mfrggzdfmztwq2lknnwg23tpoa";
        args[n++]=NULL;
        execv(binary,args);
        _exit(127);
    }
    wait_tcp(dport);
    assert(http_get(dport,"/debug/health",out,sizeof(out),&status));
    assert(status==200 && strstr(out,"\"debug\":1"));
    assert(http_get(dport,"/debug/rooms",out,sizeof(out),&status));
    assert(status==200 && strstr(out,"\"lobby\":\"tokyo\"") &&
        strstr(out,"mfrggzdfmztwq2lknnwg23tpoa") &&
        strstr(out,"\"members\":[]"));
    assert(!strcasestr(out,"access-control-allow-origin:"));
    assert(http_request(dport,"GET","/debug/rooms","Host: external.invalid\r\n",
        out,sizeof(out),&status) && status==404);
    assert(http_request(dport,"GET","/debug/rooms","",
        out,sizeof(out),&status) && status==404);
    assert(http_request(dport,"GET","/debug/rooms",
        "Host: 127.0.0.1\r\nOrigin: https://external.invalid\r\n",
        out,sizeof(out),&status) && status==404);
    assert(http_request(dport,"PUT","/debug/rooms",
        "Host: 127.0.0.1\r\nContent-Length: 0\r\n",
        out,sizeof(out),&status) && status==404);
    (void)http_get(port,"/debug/rooms",out,sizeof(out),&status);
    int public_status=status;
    int public_census=strstr(out,"\"rooms\":[")!=NULL;
    /* The debug listener serves nothing else: main-surface paths 404. */
    assert(http_get(dport,"/",out,sizeof(out),&status));
    assert(status==404);
    assert(http_get(dport,"/healthz",out,sizeof(out),&status));
    assert(status==404);
    assert(http_get(dport,"/metrics",out,sizeof(out),&status));
    assert(status==404);
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    assert(public_status==404 && !public_census);
    printf("debug live       ok\n");
}
static void check_refuse(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char addr[64], daddr[64];
    pid_t pid;
    int status=0, port, dport, done=0, tries=0;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("debug refuse     skipped (no director binary)\n");
        return;
    }
    dport=free_port(17911);
    port=free_port(17831);
    assert(port>0 && dport>0);
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    snprintf(daddr,sizeof(daddr),"0.0.0.0:%d",dport);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        char *args[]={(char *)binary,"--listen",addr,
            "--debug-listen",daddr,NULL};
        execv(binary,args);
        _exit(127);
    }
    while (tries++<100 && !done) {
        pid_t got=waitpid(pid,&status,WNOHANG);
        if (got==pid) done=1;
        else {
            assert(got>=0);
            usleep(20000);
        }
    }
    if (!done) {
        kill(pid,SIGTERM);
        waitpid(pid,NULL,0);
    }
    assert(done && WIFEXITED(status) && WEXITSTATUS(status)!=0);
    printf("debug refuse     ok\n");
}
int main(void) {
    /* Role labels shared with member_joined/member list output. */
    {
        DirectorMember m;
        memset(&m,0,sizeof(m));
        assert(!strcmp(director_member_role_name(NULL),"editor"));
        assert(!strcmp(director_member_role_name(&m),"editor"));
        m.is_listener=1;
        assert(!strcmp(director_member_role_name(&m),"listener"));
        m.is_owner=1;
        m.is_listener=0;
        assert(!strcmp(director_member_role_name(&m),"owner"));
    }
    check_rip();
    check_health();
    check_rooms_empty();
    check_rooms_lobby();
    check_live();
    check_refuse();
    printf("director debug ok\n");
    return 0;
}
