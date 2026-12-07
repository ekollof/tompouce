/* Native director TLS, client chain/hostname verification, optional mTLS,
   and the plaintext non-loopback bind policy. Certificates are generated in
   an isolated temporary directory at test time; no private key is committed. */
#include "collab.h"
#include "collab_crypto.h"
#include "collab_proto.h"
#include "scheduler.h"
#include <arpa/inet.h>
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
static char server2_key[1024], server2_csr[1024], server2_cert[1024];
static char server_ext[1024];
static char client_key[1024], client_csr[1024], client_cert[1024];
static char client_ext[1024];
static char rogue_key[1024], rogue_csr[1024], rogue_cert[1024];
static char rogue_ext[1024], admission_path[1024];
#define OWNER_ROOM "bbbbbbbbbbbbbbbbbbbbbbbbb4"
#define LOBBY_ROOM "aaaaaaaaaaaaaaaaaaaaaaaaaa"
static const char *binary;
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"director tls FAILED at line %d: %s\n",line,what);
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
        "server2.key","server2.csr","server2.pem",
        "server.ext","client.key","client.csr","client.pem","client.ext",
        "rogue.key","rogue.csr","rogue.pem","rogue.ext","openssl.log",
        "admission.key","tompouce/collab.json",
        "tompouce/collab/rooms/" OWNER_ROOM ".json",NULL
    };
    const char **name;
    if (test_child>0) {
        kill(test_child,SIGTERM);
        waitpid(test_child,NULL,0);
        test_child=-1;
    }
    if (!fixture_dir[0]) return;
    for (name=names; *name; name++) {
        char path[1024];
        fixture_path(*name,path,sizeof(path));
        unlink(path);
    }
    {
        char path[1024];
        fixture_path("tompouce/collab/rooms",path,sizeof(path));
        rmdir(path);
        fixture_path("tompouce/collab",path,sizeof(path));
        rmdir(path);
        fixture_path("tompouce",path,sizeof(path));
        rmdir(path);
    }
    rmdir(fixture_dir);
    fixture_dir[0]=0;
}
static void run_openssl(char *const args[]) {
    char log[1024];
    pid_t pid=fork();
    int status=0;
    fixture_path("openssl.log",log,sizeof(log));
    CHECK(pid>=0,"openssl fork");
    if (pid==0) {
        int nullfd=open("/dev/null",O_WRONLY);
        int logfd=open(log,O_WRONLY|O_CREAT|O_TRUNC,0600);
        if (nullfd>=0) {
            dup2(nullfd,STDOUT_FILENO);
            if (nullfd>STDERR_FILENO) close(nullfd);
        }
        if (logfd>=0) {
            dup2(logfd,STDERR_FILENO);
            if (logfd>STDERR_FILENO) close(logfd);
        }
        execv(TOMPOUCE_OPENSSL_BIN,args);
        _exit(127);
    }
    CHECK(waitpid(pid,&status,0)==pid,"openssl wait");
    if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) {
        FILE *file=fopen(log,"r");
        fprintf(stderr,"openssl %s failed (status %d)\n",
            args[1]?args[1]:"?",status);
        if (file) {
            char line[512];
            while (fgets(line,sizeof(line),file)) fputs(line,stderr);
            fclose(file);
        }
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status)==0,"openssl command");
}
static void run_openssl_output(char *const args[], char *out, size_t cap) {
    int fds[2];
    pid_t pid;
    size_t used=0;
    int status=0;
    CHECK(pipe(fds)==0,"openssl output pipe");
    pid=fork();
    CHECK(pid>=0,"openssl output fork");
    if (pid==0) {
        int nullfd;
        close(fds[0]);
        dup2(fds[1],STDOUT_FILENO);
        dup2(fds[1],STDERR_FILENO);
        if (fds[1]>STDERR_FILENO) close(fds[1]);
        nullfd=open("/dev/null",O_RDONLY);
        if (nullfd>=0) {
            dup2(nullfd,STDIN_FILENO);
            if (nullfd>STDERR_FILENO) close(nullfd);
        }
        execv(TOMPOUCE_OPENSSL_BIN,args);
        _exit(127);
    }
    close(fds[1]);
    while (used+1<cap) {
        ssize_t got=read(fds[0],out+used,cap-1-used);
        if (got<=0) break;
        used+=(size_t)got;
    }
    out[used]=0;
    close(fds[0]);
    CHECK(waitpid(pid,&status,0)==pid,"openssl output wait");
    if (!WIFEXITED(status) || WEXITSTATUS(status)!=0)
        fprintf(stderr,"openssl output command failed (status %d): %s\n",
            status,out);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status)==0,
        "openssl output command");
}
static void write_ext(const char *path, int server) {
    FILE *file=fopen(path,"w");
    CHECK(file!=NULL,"open certificate extensions");
    CHECK(fprintf(file,"basicConstraints=CA:FALSE\n"
        "keyUsage=digitalSignature%s\n"
        "extendedKeyUsage=%sAuth\n",
        server?",keyEncipherment":"",server?"server":"client")>0,
        "write certificate extensions");
    if (server) CHECK(fputs("subjectAltName=DNS:localhost\n",file)>=0,
        "write server SAN");
    CHECK(fclose(file)==0,"close certificate extensions");
}
static void make_fixture(void) {
    char template[]="/tmp/tompouce-tls-XXXXXX";
    char *dir=mkdtemp(template);
    char *ca_args[]={TOMPOUCE_OPENSSL_BIN,"req","-x509","-newkey",
        "rsa:2048","-nodes","-sha256","-days","1","-batch","-subj",
        "/CN=Tompouce TLS test CA","-keyout",ca_key,"-out",ca_cert,NULL};
    char *server_args[]={TOMPOUCE_OPENSSL_BIN,"req","-new","-newkey",
        "rsa:2048","-nodes","-sha256","-batch","-subj","/CN=localhost",
        "-keyout",server_key,"-out",server_csr,NULL};
    char *server_sign[]={TOMPOUCE_OPENSSL_BIN,"x509","-req","-in",
        server_csr,"-CA",ca_cert,"-CAkey",ca_key,"-set_serial","2",
        "-days","1","-sha256","-extfile",server_ext,"-out",server_cert,
        NULL};
    char *server2_args[]={TOMPOUCE_OPENSSL_BIN,"req","-new","-newkey",
        "rsa:2048","-nodes","-sha256","-batch","-subj",
        "/CN=localhost-reload","-keyout",server2_key,"-out",server2_csr,
        NULL};
    char *server2_sign[]={TOMPOUCE_OPENSSL_BIN,"x509","-req","-in",
        server2_csr,"-CA",ca_cert,"-CAkey",ca_key,"-set_serial","5",
        "-days","1","-sha256","-extfile",server_ext,"-out",server2_cert,
        NULL};
    char *client_args[]={TOMPOUCE_OPENSSL_BIN,"req","-new","-newkey",
        "rsa:2048","-nodes","-sha256","-batch","-subj",
        "/CN=Tompouce TLS test client","-keyout",client_key,"-out",
        client_csr,NULL};
    char *client_sign[]={TOMPOUCE_OPENSSL_BIN,"x509","-req","-in",
        client_csr,"-CA",ca_cert,"-CAkey",ca_key,"-set_serial","3",
        "-days","1","-sha256","-extfile",client_ext,"-out",client_cert,
        NULL};
    char *rogue_args[]={TOMPOUCE_OPENSSL_BIN,"req","-new","-newkey",
        "rsa:2048","-nodes","-sha256","-batch","-subj",
        "/CN=Tompouce rogue client","-keyout",rogue_key,"-out",rogue_csr,
        NULL};
    char *rogue_sign[]={TOMPOUCE_OPENSSL_BIN,"x509","-req","-in",
        rogue_csr,"-signkey",rogue_key,"-set_serial","4","-days","1",
        "-sha256","-extfile",rogue_ext,"-out",rogue_cert,NULL};
    CHECK(dir!=NULL,"mkdtemp");
    snprintf(fixture_dir,sizeof(fixture_dir),"%s",dir);
    fixture_path("ca.key",ca_key,sizeof(ca_key));
    fixture_path("ca.pem",ca_cert,sizeof(ca_cert));
    fixture_path("server.key",server_key,sizeof(server_key));
    fixture_path("server.csr",server_csr,sizeof(server_csr));
    fixture_path("server.pem",server_cert,sizeof(server_cert));
    fixture_path("server2.key",server2_key,sizeof(server2_key));
    fixture_path("server2.csr",server2_csr,sizeof(server2_csr));
    fixture_path("server2.pem",server2_cert,sizeof(server2_cert));
    fixture_path("server.ext",server_ext,sizeof(server_ext));
    fixture_path("client.key",client_key,sizeof(client_key));
    fixture_path("client.csr",client_csr,sizeof(client_csr));
    fixture_path("client.pem",client_cert,sizeof(client_cert));
    fixture_path("client.ext",client_ext,sizeof(client_ext));
    fixture_path("rogue.key",rogue_key,sizeof(rogue_key));
    fixture_path("rogue.csr",rogue_csr,sizeof(rogue_csr));
    fixture_path("rogue.pem",rogue_cert,sizeof(rogue_cert));
    fixture_path("rogue.ext",rogue_ext,sizeof(rogue_ext));
    fixture_path("admission.key",admission_path,sizeof(admission_path));
    write_ext(server_ext,1);
    write_ext(client_ext,0);
    write_ext(rogue_ext,0);
    run_openssl(ca_args);
    run_openssl(server_args);
    run_openssl(server_sign);
    run_openssl(server2_args);
    run_openssl(server2_sign);
    run_openssl(client_args);
    run_openssl(client_sign);
    run_openssl(rogue_args);
    run_openssl(rogue_sign);
    CHECK(setenv("XDG_CONFIG_HOME",fixture_dir,1)==0,"isolated config");
    CHECK(setenv("XDG_CACHE_HOME",fixture_dir,1)==0,"isolated cache");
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
static void start_director(int port, int require_client_cert,
    const char *admission_key) {
    char addr[64];
    char *args[14];
    int n=0;
    pid_t pid=fork();
    CHECK(pid>=0,"director fork");
    if (pid==0) {
        snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
        args[n++]="tompouce-director";
        args[n++]="--listen";
        args[n++]=addr;
        args[n++]="--cert";
        args[n++]=server_cert;
        args[n++]="--key";
        args[n++]=server_key;
        args[n++]="--lobby";
        args[n++]="slider-test=" LOBBY_ROOM;
        if (require_client_cert) {
            args[n++]="--client-ca";
            args[n++]=ca_cert;
        }
        if (admission_key) {
            args[n++]="--admission-key-file";
            args[n++]=(char *)admission_key;
        }
        args[n]=NULL;
        execv(binary,args);
        _exit(127);
    }
    test_child=pid;
    wait_tcp(port);
}
static void start_director_plain(int port) {
    char addr[64];
    pid_t pid=fork();
    CHECK(pid>=0,"plain director fork");
    if (pid==0) {
        snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
        execl(binary,"tompouce-director","--listen",addr,(char *)NULL);
        _exit(127);
    }
    test_child=pid;
    wait_tcp(port);
}
static void expect_refused(const char *listen) {
    pid_t pid=fork();
    int status=0, tries=0, done=0;
    CHECK(pid>=0,"refusal fork");
    if (pid==0) {
        execl(binary,"tompouce-director","--listen",listen,(char *)NULL);
        _exit(127);
    }
    while (tries++<100 && !done) {
        pid_t got=waitpid(pid,&status,WNOHANG);
        if (got==pid) done=1;
        else {
            CHECK(got>=0,"refusal wait");
            usleep(20000);
        }
    }
    if (!done) {
        kill(pid,SIGTERM);
        waitpid(pid,NULL,0);
    }
    CHECK(done && WIFEXITED(status) && WEXITSTATUS(status)!=0,
        "plaintext non-loopback bind refused");
}
static void config_url(CollabConfig *cfg, const char *host, int port) {
    memset(cfg,0,sizeof(*cfg));
    snprintf(cfg->url,sizeof(cfg->url),"wss://%s:%d/v1",host,port);
    snprintf(cfg->ca_file,sizeof(cfg->ca_file),"%s",ca_cert);
}
int main(void) {
    char err[256]="";
    CollabConfig cfg;
    int port=free_port(17729);
    binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    if (!binary || !*binary) binary="./build/tompouce-director";
    CHECK(access(binary,X_OK)==0,"director binary");
    CHECK(port>0,"free TLS port");
    CHECK(atexit(test_cleanup)==0,"atexit");
    {
        char addr[64];
        snprintf(addr,sizeof(addr),"0.0.0.0:%d",port);
        expect_refused(addr);
        snprintf(addr,sizeof(addr),":%d",port);
        expect_refused(addr);
        snprintf(addr,sizeof(addr),"[::]:%d",port);
        expect_refused(addr);
        snprintf(addr,sizeof(addr),"192.168.1.1:%d",port);
        expect_refused(addr);
    }
    make_fixture();

    /* The client trusts the private CA and verifies the localhost SAN. */
    start_director(port,0,NULL);
    config_url(&cfg,"localhost",port);
    CHECK(collab_connect(&cfg,err,sizeof(err)),err);
    CHECK(collab_state()==COLLAB_CONNECTED,"TLS connected");
    /* V13: replace the certificate/key in place, reload on SIGHUP, keep
       the live session and serve the replacement to new handshakes. */
    CHECK(rename(server2_cert,server_cert)==0,"install reload certificate");
    CHECK(rename(server2_key,server_key)==0,"install reload key");
    CHECK(kill(test_child,SIGHUP)==0,"SIGHUP certificate reload");
    {
        char brief[8192]="";
        char portarg[64];
        char *args[]={TOMPOUCE_OPENSSL_BIN,"s_client","-connect",portarg,
            "-servername","localhost","-CAfile",ca_cert,"-brief",NULL};
        int tries;
        snprintf(portarg,sizeof(portarg),"127.0.0.1:%d",port);
        for (tries=0;tries<30;tries++) {
            usleep(100000);
            run_openssl_output(args,brief,sizeof(brief));
            if (strstr(brief,"localhost-reload")) break;
        }
        CHECK(strstr(brief,"localhost-reload"),
            "reloaded certificate served");
        CHECK(collab_state()==COLLAB_CONNECTED,
            "existing TLS survives certificate reload");
        CHECK(collab_poll(500)>=0,"existing TLS polls after reload");
        CHECK(collab_state()==COLLAB_CONNECTED,
            "existing TLS still connected after reload");
    }
    collab_disconnect();

    /* A public lobby relays unsealed records through the same admission,
       slot write and cycle checks. The sender waits for the relay. */
    {
        CollabLink lobby={.kind=COLLAB_LINK_LOBBY,.host="localhost",
            .port=(unsigned)port,.room=LOBBY_ROOM};
        int tries, slot, site;
        double value;
        CHECK(collab_join_link_tls(&lobby,NULL,ca_cert,NULL,NULL,err,
            sizeof(err)),err);
        CHECK(collab_is_lobby(),"joined the plaintext lobby");
        for (tries=0;tries<60 && !collab_clock_have_fit();tries++)
            CHECK(collab_poll(100)>=0,"lobby clock poll");
        CHECK(collab_clock_have_fit(),"lobby clock fit");
        CHECK(!collab_slider_send(1,0,.625,err,sizeof(err)),
            "lobby rejects writes to an unowned slot");
        CHECK(!scheduler_slider_pending(1,0,NULL,NULL),"no rejected slider");
        CHECK(collab_slider_send(0,0,.625,err,sizeof(err)),err);
        CHECK(!scheduler_slider_pending(0,0,NULL,NULL),"lobby waits for relay");
        for (tries=0;tries<60 && !scheduler_slider_pending(0,0,NULL,NULL);tries++)
            CHECK(collab_poll(100)>=0,"lobby slider poll");
        CHECK(scheduler_slider_pending(0,0,&value,NULL) && value==.625,
            "lobby slider relay queued");
        CHECK(collab_slider_take_local(&slot,&site,&value) &&
            slot==0 && site==0 && value==.625,"lobby slider literal confirmed");
        CHECK(collab_leave_room(),"leave lobby");
        CHECK(!scheduler_slider_pending(0,0,NULL,NULL),"leave clears slider");
    }

    /* An untrusted server chain and a hostname mismatch both fail closed. */
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"wss://localhost:%d/v1",port);
    CHECK(!collab_connect(&cfg,err,sizeof(err)),"untrusted CA refused");
    collab_disconnect();
    config_url(&cfg,"127.0.0.1",port);
    CHECK(!collab_connect(&cfg,err,sizeof(err)),"hostname mismatch refused");
    collab_disconnect();
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"ws://localhost:%d/v1",port);
    CHECK(!collab_connect(&cfg,err,sizeof(err)),"plaintext on TLS port refused");
    collab_disconnect();
    stop_director();

    /* Optional mTLS: no certificate and an untrusted certificate fail;
       a client certificate from the configured CA succeeds. */
    start_director(port,1,NULL);
    config_url(&cfg,"localhost",port);
    CHECK(!collab_connect(&cfg,err,sizeof(err)),"mTLS client cert required");
    collab_disconnect();
    config_url(&cfg,"localhost",port);
    snprintf(cfg.client_cert,sizeof(cfg.client_cert),"%s",client_cert);
    snprintf(cfg.client_key,sizeof(cfg.client_key),"%s",client_key);
    CHECK(collab_connect(&cfg,err,sizeof(err)),err);
    CHECK(collab_state()==COLLAB_CONNECTED,"mTLS connected");
    collab_disconnect();
    config_url(&cfg,"localhost",port);
    snprintf(cfg.client_cert,sizeof(cfg.client_cert),"%s",rogue_cert);
    snprintf(cfg.client_key,sizeof(cfg.client_key),"%s",rogue_key);
    CHECK(!collab_connect(&cfg,err,sizeof(err)),"untrusted client cert refused");
    collab_disconnect();
    stop_director();

    /* Owner-link restore: the seed authenticates an owner session, is saved
       atomically as a 0600 room key, survives explicit leave, and remains
       available for admission fallback after a director restart. */
    {
        static const uint8_t room_key[32]={
            0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,
            0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,
            0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,
            0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d,0x6d
        };
        uint8_t admission[32], seed[32], owner_sk[64], owner_pk[32];
        uint8_t stored_sk[64], stored_pk[32];
        char link_text[CL_LINK_MAX+1], owner_file[1100];
        char invite_id[27], invite_isk[88];
        CollabLink link, parsed;
        struct stat st;
        size_t i;
        int fd;
        CHECK(crypto_kdf_derive_from_key(admission,sizeof(admission),0,
            "tpcadm01",room_key)==0,"owner admission kdf");
        fd=open(admission_path,O_WRONLY|O_CREAT|O_TRUNC,0600);
        CHECK(fd>=0,"owner admission file");
        CHECK(fchmod(fd,0600)==0,"owner admission mode");
        CHECK(write(fd,admission,sizeof(admission))==sizeof(admission),
            "owner admission write");
        close(fd);
        for (i=0;i<sizeof(seed);i++) seed[i]=(uint8_t)(0x30+i);
        CHECK(crypto_sign_seed_keypair(owner_pk,owner_sk,seed)==0,
            "owner link keypair");
        memset(&link,0,sizeof(link));
        link.kind=COLLAB_LINK_OWNER;
        snprintf(link.host,sizeof(link.host),"localhost");
        link.port=(unsigned)port;
        snprintf(link.room,sizeof(link.room),"%s",OWNER_ROOM);
        memcpy(link.opk,owner_pk,sizeof(owner_pk));
        memcpy(link.room_key,room_key,sizeof(room_key));
        memcpy(link.owner_seed,seed,sizeof(seed));
        link.epoch=0;
        CHECK(cl_build_link(&link,1,link_text,sizeof(link_text))>0,
            "build owner link");
        CHECK(cl_parse_link(link_text,&parsed,err,sizeof(err)),
            "parse owner link");
        start_director(port,0,admission_path);
        snprintf(owner_file,sizeof(owner_file),
            "%s/tompouce/collab/rooms/%s.json",fixture_dir,OWNER_ROOM);
        parsed.epoch=1;
        CHECK(!collab_join_link_tls(&parsed,NULL,ca_cert,NULL,NULL,err,
            sizeof(err)) && strstr(err,"epoch"),"reject stale owner link");
        CHECK(!collab_joined() && access(owner_file,F_OK)!=0,
            "stale link neither joins nor stores a key");
        parsed.epoch=0;
        CHECK(collab_join_link_tls(&parsed,NULL,ca_cert,NULL,NULL,err,
            sizeof(err)),err);
        CHECK(collab_joined() && collab_synced(),"owner link joined");
        CHECK(collab_member_verified(collab_self_id()),"owner self verified");
        if (!collab_invite_create(1,1,60,invite_id,invite_isk,err,
                sizeof(err))) {
            fprintf(stderr,"owner invite failed: %s\n",err);
            CHECK(0,"restored owner can invite");
        }
        CHECK(stat(owner_file,&st)==0 && S_ISREG(st.st_mode) &&
            (st.st_mode&0777)==0600,"owner key file mode");
        CHECK(collab_owner_keypair(OWNER_ROOM,stored_sk,stored_pk,err,
            sizeof(err)),"owner key file read");
        CHECK(!memcmp(stored_sk,owner_sk,64) &&
            !memcmp(stored_pk,owner_pk,32),"owner key file contents");
        CHECK(collab_leave_room(),"owner leave");
        CHECK(collab_join_link_tls(&parsed,NULL,ca_cert,NULL,NULL,err,
            sizeof(err)),err);
        CHECK(collab_joined() && collab_synced(),"owner link restores again");
        collab_disconnect();
        CHECK(collab_reconnect(err,sizeof(err)) &&
            collab_member_verified(collab_self_id()),"owner seed resumes");
        stop_director();
        start_director(port,0,admission_path);
        CHECK(collab_reconnect(err,sizeof(err)),err);
        CHECK(collab_joined() && collab_synced(),
            "owner admission fallback after restart");
        CHECK(collab_invite_create(1,1,60,invite_id,invite_isk,err,
            sizeof(err)),"fallback owner can invite");
        {
            uint16_t before=collab_key_epoch();
            int status;
            collab_disconnect();
            pid_t rotator=fork();
            CHECK(rotator>=0,"offline rotation fixture fork");
            if (rotator==0) {
                if (!collab_reconnect(err,sizeof(err)) ||
                    !collab_rotate(err,sizeof(err))) _exit(1);
                for (int tries=0;tries<50 && collab_key_rotation_pending();tries++)
                    if (collab_poll(100)>=0) continue;
                    else _exit(1);
                int ok=collab_key_epoch()==before+1 &&
                    !collab_key_rotation_pending();
                collab_disconnect();
                _exit(ok?0:1);
            }
            CHECK(waitpid(rotator,&status,0)==rotator && WIFEXITED(status) &&
                WEXITSTATUS(status)==0,"director stored signed rotation");
            CHECK(collab_reconnect(err,sizeof(err)) &&
                collab_key_epoch()==before+1,"offline join installs verified envelope");
            collab_disconnect();
            CHECK(collab_reconnect(err,sizeof(err)) &&
                collab_key_epoch()==before+1,"same-epoch join stays current");
        }
        collab_leave_room();
        stop_director();
        /* Public room creation: no admission key, PoW + POST /v1/rooms,
           then owner auth with the generated owner key. */
        start_director_plain(port);
        memset(&cfg,0,sizeof(cfg));
        snprintf(cfg.url,sizeof(cfg.url),"ws://localhost:%d/v1",port);
        CHECK(collab_connect(&cfg,err,sizeof(err)),err);
        CHECK(collab_host_room(err,sizeof(err)),err);
        CHECK(collab_joined() && collab_synced(),"public host joined");
        CHECK(ccr_room_ok(collab_room_id()),"public room id");
        CHECK(collab_invite_create(1,1,60,invite_id,invite_isk,err,
            sizeof(err)),"public host can invite");
        collab_leave_room();
        collab_disconnect();
        stop_director();
        sodium_memzero(admission,sizeof(admission));
        sodium_memzero(seed,sizeof(seed));
        sodium_memzero(owner_sk,sizeof(owner_sk));
        sodium_memzero(owner_pk,sizeof(owner_pk));
        sodium_memzero(stored_sk,sizeof(stored_sk));
        sodium_memzero(stored_pk,sizeof(stored_pk));
        sodium_memzero(invite_isk,sizeof(invite_isk));
        cl_link_clear(&link);
        cl_link_clear(&parsed);
    }
    puts("director tls ok");
    return 0;
}
