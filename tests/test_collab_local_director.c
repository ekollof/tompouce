/* Managed local director: start, host, invite, and owned-process cleanup. */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "collab.h"
#include "collab_crypto.h"

static char root[]="/tmp/tompouce-local-director-XXXXXX";

static int remove_cb(const char *path, const struct stat *st, int flag,
    struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw;
    return remove(path);
}

static void cleanup(void) {
    collab_local_shutdown();
    collab_disconnect();
    if (root[0]) nftw(root,remove_cb,64,FTW_DEPTH|FTW_PHYS);
}

static unsigned url_port(const char *url) {
    const char *colon=strrchr(url,':');
    char *end=NULL;
    unsigned long value;
    if (!colon) return 0;
    value=strtoul(colon+1,&end,10);
    if (!end || *end!='/' || !value || value>65535) return 0;
    return (unsigned)value;
}

int main(void) {
    char err[512]="", config[1200], state[1200], log_path[1200];
    char invite_id[27], invite_isk[88];
    CollabInviteCode code;
    struct stat st;
    unsigned port;
    int fd;
    if (!mkdtemp(root)) { perror("mkdtemp"); return 1; }
    atexit(cleanup);
    snprintf(config,sizeof(config),"%s/config",root);
    snprintf(state,sizeof(state),"%s/state",root);
    if (setenv("XDG_CONFIG_HOME",config,1)!=0 ||
        setenv("XDG_STATE_HOME",state,1)!=0 ||
        setenv("HOME",root,1)!=0 || unsetenv("TOMPOUCE_COLLAB_CREATION_TOKEN")!=0)
        return 1;
    assert(ccr_init());
    assert(collab_host_local(err,sizeof(err)));
    assert(collab_local_active());
    assert(collab_joined());
    assert(strlen(collab_room_id())==26);
    assert(collab_invite_create(CCR_ROLE_EDITOR,1,3600,invite_id,invite_isk,
        err,sizeof(err)));
    assert(collab_invite_create_code(CCR_ROLE_EDITOR,1,3600,invite_id,
        invite_isk,&code,err,sizeof(err)));
    assert(code.code[0] && code.passphrase[0]);
    for (int i=0;i<50;i++) assert(collab_poll(100)>=0);
    snprintf(config,sizeof(config),"%s/tompouce/local-director",state);
    assert(stat(config,&st)==0 && S_ISDIR(st.st_mode));
    assert((st.st_mode&0777)==0700);
    snprintf(log_path,sizeof(log_path),"%s/director.log",config);
    assert(stat(log_path,&st)==0 && S_ISREG(st.st_mode));
    assert((st.st_mode&0777)==0600);
    port=url_port(collab_room_tag());
    assert(port>0);
    collab_disconnect();
    assert(!collab_join_code("192.0.2.1",port,1,code.code,code.passphrase,
        err,sizeof(err)) && strstr(err,"bad join-code target"));
    snprintf(config,sizeof(config),"%s/config/tompouce/collab.json",root);
    FILE *policy=fopen(config,"w");
    assert(policy);
    assert(fputs("{\"join_handler\":{\"allowed_hosts\":[\"localhost\"]}}",
        policy)>=0 && fclose(policy)==0);
    collab_consent_reload();
    assert(!collab_join_code("127.0.0.1",port,1,code.code,code.passphrase,
        err,sizeof(err)) && strstr(err,"not allowlisted"));
    assert(!collab_joined());
    assert(unlink(config)==0);
    collab_consent_reload();
    if (!collab_join_code("127.0.0.1",port,1,code.code,code.passphrase,
            err,sizeof(err))) {
        fprintf(stderr,"join-code failed: %s\n",err);
        return 1;
    }
    assert(collab_joined());
    collab_disconnect();
    /* The invite is single-use; the same code must now read as the
       indistinguishable decoy and fail to unwrap. */
    assert(!collab_join_code("127.0.0.1",port,1,code.code,code.passphrase,
        err,sizeof(err)));
    collab_local_shutdown();
    assert(!collab_local_active());
    fd=socket(AF_INET,SOCK_STREAM,0);
    assert(fd>=0);
    struct sockaddr_in addr;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=htons((uint16_t)port);
    assert(connect(fd,(struct sockaddr *)&addr,sizeof(addr))!=0);
    close(fd);
    puts("managed local director ok");
    return 0;
}
