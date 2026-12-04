/* Lobby visibility end to end: two concurrent bare-link clients must
   see each other's nicks (not member-N fallbacks), exchange a live doc
   edit while both are joined, and a late joiner must still receive that
   edit from the join replay after its author has left. Uses the real
   director binary with --lobby plus throwaway openssl certificates
   (nothing committed); each client runs in its own forked process with
   an isolated config directory, mirroring two machines. */
#include "collab.h"
#include "collab_proto.h"
#include <arpa/inet.h>
#include <errno.h>
#include <sodium.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef TOMPOUCE_OPENSSL_BIN
#define TOMPOUCE_OPENSSL_BIN "openssl"
#endif
static pid_t test_child=-1;
static char fixture_dir[1024]="";
static char ca_key[1024], ca_cert[1024];
static char server_key[1024], server_csr[1024], server_cert[1024];
static char server_ext[1024];
static const char *binary;
static const char ROOM[]="mfrggzdfmztwq2lknnwg23tpoa";
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"director lobby nicks FAILED at line %d: %s\n",line,
            what);
        exit(1);
    }
}
#define CHECK(ok, what) check(!!(ok), what, __LINE__)
static void fixture_path(const char *name, char *out, size_t cap) {
    int n=snprintf(out,cap,"%s/%s",fixture_dir,name);
    CHECK(n>0 && (size_t)n<cap,"fixture path");
}
static void test_cleanup(void) {
    static const char *names[]={
        "ca.key","ca.pem","server.key","server.csr","server.pem",
        "server.ext","openssl.log","homes",NULL
    };
    const char **name;
    if (test_child>0) {
        kill(test_child,SIGTERM);
        waitpid(test_child,NULL,0);
        test_child=-1;
    }
    if (!fixture_dir[0]) return;
    for (name=names; *name; name++) {
        char path[2048];
        snprintf(path,sizeof(path),"%s/%s",fixture_dir,*name);
        unlink(path);
    }
    rmdir(fixture_dir);
    fixture_dir[0]=0;
}
static void run_openssl(char **args) {
    pid_t pid;
    char log[1024];
    FILE *file;
    int status=0;
    snprintf(log,sizeof(log),"%s/openssl.log",fixture_dir);
    pid=fork();
    CHECK(pid>=0,"openssl fork");
    if (pid==0) {
        file=fopen(log,"a");
        if (file) {
            dup2(fileno(file),STDOUT_FILENO);
            dup2(fileno(file),STDERR_FILENO);
        }
        execv(TOMPOUCE_OPENSSL_BIN,args);
        _exit(127);
    }
    CHECK(waitpid(pid,&status,0)==pid,"openssl wait");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status)==0,"openssl command");
}
static void write_ext(const char *path) {
    FILE *file=fopen(path,"w");
    CHECK(file!=NULL,"open certificate extensions");
    CHECK(fprintf(file,"basicConstraints=CA:FALSE\n"
        "keyUsage=digitalSignature,keyEncipherment\n"
        "extendedKeyUsage=serverAuth\n")>0,
        "write certificate extensions");
    CHECK(fputs("subjectAltName=DNS:localhost\n",file)>=0,
        "write server SAN");
    CHECK(fclose(file)==0,"close certificate extensions");
}
static void make_fixture(void) {
    char template[]="/tmp/tompouce-lobby-nick-XXXXXX";
    char *dir=mkdtemp(template);
    char *ca_args[]={TOMPOUCE_OPENSSL_BIN,"req","-x509","-newkey",
        "rsa:2048","-nodes","-sha256","-days","1","-batch","-subj",
        "/CN=Tompouce lobby nick CA","-keyout",ca_key,"-out",ca_cert,
        NULL};
    char *server_args[]={TOMPOUCE_OPENSSL_BIN,"req","-new","-newkey",
        "rsa:2048","-nodes","-sha256","-batch","-subj","/CN=localhost",
        "-keyout",server_key,"-out",server_csr,NULL};
    char *server_sign[]={TOMPOUCE_OPENSSL_BIN,"x509","-req","-in",
        server_csr,"-CA",ca_cert,"-CAkey",ca_key,"-set_serial","2",
        "-days","1","-sha256","-extfile",server_ext,"-out",server_cert,
        NULL};
    CHECK(dir!=NULL,"mkdtemp");
    snprintf(fixture_dir,sizeof(fixture_dir),"%s",dir);
    fixture_path("ca.key",ca_key,sizeof(ca_key));
    fixture_path("ca.pem",ca_cert,sizeof(ca_cert));
    fixture_path("server.key",server_key,sizeof(server_key));
    fixture_path("server.csr",server_csr,sizeof(server_csr));
    fixture_path("server.pem",server_cert,sizeof(server_cert));
    fixture_path("server.ext",server_ext,sizeof(server_ext));
    write_ext(server_ext);
    run_openssl(ca_args);
    run_openssl(server_args);
    run_openssl(server_sign);
}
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
    CHECK(0,"director TCP listener");
}
static void stop_director(void) {
    if (test_child<=0) return;
    kill(test_child,SIGTERM);
    CHECK(waitpid(test_child,NULL,0)==test_child,"director stop");
    test_child=-1;
}
static void start_director(int port) {
    char addr[64], statedir[1096], lobby[128], logpath[1096];
    char *args[16];
    int n=0, logfd;
    pid_t pid=fork();
    CHECK(pid>=0,"director fork");
    if (pid==0) {
        snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
        snprintf(statedir,sizeof(statedir),"%s/state",fixture_dir);
        snprintf(lobby,sizeof(lobby),"tokyo=%s",ROOM);
        snprintf(logpath,sizeof(logpath),"%s/director.log",fixture_dir);
        logfd=open(logpath,O_WRONLY|O_CREAT|O_TRUNC,0600);
        if (logfd>=0) {
            dup2(logfd,STDERR_FILENO);
            if (logfd!=STDERR_FILENO) close(logfd);
        }
        args[n++]=(char *)binary;
        args[n++]="--listen";
        args[n++]=addr;
        args[n++]="--state-dir";
        args[n++]=statedir;
        args[n++]="--lobby";
        args[n++]=lobby;
        args[n++]="--lobby-idle";
        args[n++]="120";
        args[n++]="--cert";
        args[n++]=server_cert;
        args[n++]="--key";
        args[n++]=server_key;
        args[n++]="--no-syslog";
        args[n]=NULL;
        execv(binary,args);
        _exit(127);
    }
    test_child=pid;
    wait_tcp(port);
}
/* Child processes: one lobby client each, forked before any collab use
   so no client thread state crosses the fork. */
/* Phase 1 (nick sighting): wait until a joined peer with the expected
   nick is listed. Returns 1 on sighting. */
static int wait_for_peer(const char *peer) {
    int i;
    for (i=0;i<100;i++) {
        uint32_t ids[16];
        int n=collab_member_ids(ids,16), k;
        for (k=0;k<n;k++) {
            char nick[64]="";
            if (ids[k]==collab_self_id()) continue;
            collab_member_nick(ids[k],nick,sizeof(nick));
            if (!strcmp(nick,peer)) return 1;
        }
        collab_poll(200);
    }
    return 0;
}
/* Phase 2 (live doc): the peer is present, so arrival must come through
   live frames, not the join replay. Returns 1 when seen. */
static int wait_for_text(const char *expect) {
    int i;
    for (i=0;i<100;i++) {
        char *cur=collab_doc_text(0);
        int found=cur && strstr(cur,expect);
        free(cur);
        if (found) return 1;
        collab_poll(200);
    }
    return 0;
}
/* Alice: join, wait for bob, append the probe, hold the room so bob's
   receipt is live, then leave. */
static void client_alice(int port, const char *homedir) {
    CollabLink link;
    char err[256]="";
    char *cur;
    size_t len;
    (void)homedir;
    memset(&link,0,sizeof(link));
    link.kind=COLLAB_LINK_LOBBY;
    snprintf(link.host,sizeof(link.host),"localhost");
    link.port=(unsigned)port;
    snprintf(link.room,sizeof(link.room),"%s",ROOM);
    if (!collab_join_link_tls(&link,"alice",ca_cert,NULL,NULL,err,
            sizeof(err))) {
        fprintf(stderr,"lobby join as alice failed: %s\n",
            err[0]?err:"?");
        _exit(1);
    }
    cl_link_clear(&link);
    if (!wait_for_peer("bob")) {
        fprintf(stderr,"alice never saw bob\n");
        collab_leave_room();
        collab_disconnect();
        _exit(1);
    }
    cur=collab_doc_text(0);
    len=cur?strlen(cur):0;
    free(cur);
    if (!collab_submit_edit(0,len,len,"// lobby-sync-probe\n",err,
            sizeof(err)) ||
        !collab_submit_edit(0,0,0,"// second update\n",err,sizeof(err)) ||
        !collab_eval_send(0,"$: note(\"e4\").s(\"sine\")",err,sizeof(err))) {
        fprintf(stderr,"alice submit failed: %s\n",err[0]?err:"?");
        collab_leave_room();
        collab_disconnect();
        _exit(1);
    }
    sleep(8);
    collab_leave_room();
    collab_disconnect();
    _exit(0);
}
/* Bob: join, wait for alice, then wait for her probe through live
   frames (both joined, so the replay path cannot deliver it). */
static void client_bob(int port, const char *homedir) {
    CollabLink link;
    char err[256]="";
    int ok;
    (void)homedir;
    memset(&link,0,sizeof(link));
    link.kind=COLLAB_LINK_LOBBY;
    snprintf(link.host,sizeof(link.host),"localhost");
    link.port=(unsigned)port;
    snprintf(link.room,sizeof(link.room),"%s",ROOM);
    if (!collab_join_link_tls(&link,"bob",ca_cert,NULL,NULL,err,
            sizeof(err))) {
        fprintf(stderr,"lobby join as bob failed: %s\n",
            err[0]?err:"?");
        _exit(1);
    }
    cl_link_clear(&link);
    if (!wait_for_peer("alice")) {
        fprintf(stderr,"bob never saw alice\n");
        collab_leave_room();
        collab_disconnect();
        _exit(1);
    }
    ok=wait_for_text("// second update\n// lobby-sync-probe\n");
    if (!ok) fprintf(stderr,"bob never saw the live probe\n");
    if (ok) {
        char *deltas=NULL;
        ok=collab_doc_deltas(0,&deltas) && deltas &&
            strstr(deltas,"}],[{")!=NULL;
        free(deltas);
        if (!ok) fprintf(stderr,"bob did not receive distinct delta batches\n");
    }
    if (ok) {
        for (int attempt=0;attempt<30 && !collab_last_eval_seq();attempt++)
            collab_poll(200);
        ok=collab_last_eval_seq()>0;
        if (!ok) fprintf(stderr,"bob never staged the lobby eval\n");
    }
    collab_leave_room();
    collab_disconnect();
    _exit(ok?0:1);
}
/* Carol: join after everyone left and check the same probe arrives via
   the join replay, whose author has departed. Exercises the
   departed-author replay path (no roster entry for the author). */
static void client_carol(int port, const char *homedir) {
    CollabLink link;
    char err[256]="";
    int ok;
    (void)homedir;
    memset(&link,0,sizeof(link));
    link.kind=COLLAB_LINK_LOBBY;
    snprintf(link.host,sizeof(link.host),"localhost");
    link.port=(unsigned)port;
    snprintf(link.room,sizeof(link.room),"%s",ROOM);
    if (!collab_join_link_tls(&link,"carol",ca_cert,NULL,NULL,err,
            sizeof(err))) {
        fprintf(stderr,"lobby join as carol failed: %s\n",
            err[0]?err:"?");
        _exit(1);
    }
    cl_link_clear(&link);
    ok=wait_for_text("// second update\n// lobby-sync-probe\n");
    if (!ok) fprintf(stderr,"carol never saw the replayed probe\n");
    collab_leave_room();
    collab_disconnect();
    _exit(ok?0:1);
}
/* Child entry: isolated config, then the role main. The fork happens
   before any collab use, so no client thread state crosses it. */
static void child_main(int port, const char *homedir,
    void (*role)(int, const char *)) {
    CHECK(sodium_init()>=0,"sodium");
    CHECK(setenv("XDG_CONFIG_HOME",homedir,1)==0,"config env");
    CHECK(setenv("XDG_CACHE_HOME",homedir,1)==0,"cache env");
    CHECK(mkdir(homedir,0700)==0,"child home");
    role(port,homedir);
    _exit(1);
}
int main(void) {
    int port, status=0;
    pid_t alice, bob;
    char ha[1096], hb[1096];
    binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    if (!binary || !*binary) binary="./build/tompouce-director";
    CHECK(access(binary,X_OK)==0,"director binary");
    port=free_port(17931);
    CHECK(port>0,"free lobby port");
    CHECK(atexit(test_cleanup)==0,"atexit");
    make_fixture();
    snprintf(ha,sizeof(ha),"%s/homes",fixture_dir);
    snprintf(hb,sizeof(hb),"%s/homes",fixture_dir);
    CHECK(mkdir(ha,0700)==0 || errno==EEXIST,"homes dir");
    start_director(port);
    alice=fork();
    CHECK(alice>=0,"alice fork");
    if (alice==0) {
        char home[1256];
        snprintf(home,sizeof(home),"%s/alice",ha);
        child_main(port,home,client_alice);
    }
    bob=fork();
    CHECK(bob>=0,"bob fork");
    if (bob==0) {
        char home[1256];
        snprintf(home,sizeof(home),"%s/bob",hb);
        child_main(port,home,client_bob);
    }
    CHECK(waitpid(alice,&status,0)==alice,"alice wait");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status)==0,
        "alice shared nick and edit");
    CHECK(waitpid(bob,&status,0)==bob,"bob wait");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status)==0,
        "bob saw nick and live edit");
    {
        pid_t carol;
        char home[1256];
        snprintf(home,sizeof(home),"%s/carol",ha);
        /* Both members have left by now; carol's only path to the probe
           is the join replay from its departed author. */
        carol=fork();
        CHECK(carol>=0,"carol fork");
        if (carol==0) child_main(port,home,client_carol);
        CHECK(waitpid(carol,&status,0)==carol,"carol wait");
        CHECK(WIFEXITED(status) && WEXITSTATUS(status)==0,
            "carol saw replayed edit");
    }
    /* The director logged both joins (room, lobby, member, role) to
       stderr: operator visibility for exactly this scenario. */
    {
        char logpath[1096], buf[8192], want1[128], want2[128];
        FILE *file;
        size_t got;
        snprintf(logpath,sizeof(logpath),"%s/director.log",fixture_dir);
        snprintf(want1,sizeof(want1),"join room=%s lobby=tokyo member=1 ",
            ROOM);
        snprintf(want2,sizeof(want2),"join room=%s lobby=tokyo member=2 ",
            ROOM);
        file=fopen(logpath,"r");
        CHECK(file!=NULL,"director log readable");
        got=fread(buf,1,sizeof(buf)-1,file);
        fclose(file);
        buf[got]=0;
        CHECK(strstr(buf,want1)!=NULL,"director logged join 1");
        CHECK(strstr(buf,want2)!=NULL,"director logged join 2");
        CHECK(strstr(buf,"role=editor")!=NULL,"director logged roles");
        CHECK(strstr(buf,"members=1")!=NULL &&
            strstr(buf,"members=2")!=NULL,
            "director logged live member counts");
    }
    stop_director();
    printf("director lobby nicks+sync ok\n");
    return 0;
}
