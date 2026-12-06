#define _GNU_SOURCE
#include "collab.h"
#include "common.h"
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static pid_t local_child=-1;
static unsigned local_port;
static char local_url[512];
static char local_state[1024];
static char local_log[1200];
static int local_atexit;

static void local_fail(char *err, size_t errlen, const char *what) {
    if (err && errlen) {
        snprintf(err,errlen,"%s",what);
        err[errlen-1]=0;
    }
}

static int director_path(char *out, size_t cap) {
    char exe[PATH_MAX];
    char *slash;
    size_t base;
    int n;
#ifdef __linux__
    ssize_t got=readlink("/proc/self/exe",exe,sizeof(exe)-1);
    if (got<=0 || (size_t)got>=sizeof(exe)-1) return 0;
    exe[got]=0;
#elif defined(__OpenBSD__)
    const char *source=getexecname();
    if (!source || !*source || !realpath(source,exe)) return 0;
#else
    return 0;
#endif
    slash=strrchr(exe,'/');
    if (!slash) return 0;
    base=(size_t)(slash-exe);
    n=snprintf(out,cap,"%.*s/tompouce-director",(int)base,exe);
    if (n>0 && (size_t)n<cap && access(out,X_OK)==0) return 1;
    n=snprintf(out,cap,"%.*s/../tompouce-director",(int)base,exe);
    if (n>0 && (size_t)n<cap && access(out,X_OK)==0) return 1;
    n=snprintf(out,cap,"tompouce-director");
    return n>0 && (size_t)n<cap;
}

static int local_state_dir(char *out, size_t cap) {
    struct stat st;
    user_dir(out,cap,"XDG_STATE_HOME","tompouce/local-director",
        ".local/state/tompouce/local-director");
    if (!out[0]) return 0;
    mkdir_p(out);
    if (lstat(out,&st)!=0 || !S_ISDIR(st.st_mode) ||
        st.st_uid!=geteuid() || (st.st_mode&0022))
        return 0;
    return chmod(out,0700)==0;
}

static int local_log_open(char *path, size_t cap, const char *dir) {
    int fd;
    struct stat st;
    int n=snprintf(path,cap,"%s/director.log",dir);
    if (n<0 || (size_t)n>=cap) return -1;
    fd=open(path,O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
    if (fd<0) return -1;
    if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() ||
        fchmod(fd,0600)!=0) {
        close(fd);
        return -1;
    }
    return fd;
}

static unsigned local_free_port(void) {
    struct sockaddr_in addr;
    socklen_t len=sizeof(addr);
    int fd=socket(AF_INET,SOCK_STREAM,0);
    unsigned port=0;
    if (fd<0) return 0;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))==0 &&
        getsockname(fd,(struct sockaddr *)&addr,&len)==0)
        port=ntohs(addr.sin_port);
    close(fd);
    return port;
}

static void local_reap(void) {
    if (local_child<=0) return;
    pid_t got=waitpid(local_child,NULL,WNOHANG);
    if (got==local_child || (got<0 && errno==ECHILD)) {
        local_child=-1;
        local_port=0;
        local_url[0]=0;
        log_console("local director exited");
    }
}

static void local_stop(void) {
    int status;
    pid_t got;
    if (local_child<=0) return;
    kill(local_child,SIGTERM);
    for (int i=0;i<100;i++) {
        got=waitpid(local_child,&status,WNOHANG);
        if (got==local_child || (got<0 && errno==ECHILD)) {
            local_child=-1;
            local_port=0;
            local_url[0]=0;
            return;
        }
        struct timespec pause={0,20000000};
        nanosleep(&pause,NULL);
    }
    kill(local_child,SIGKILL);
    while (waitpid(local_child,NULL,0)<0 && errno==EINTR) {}
    local_child=-1;
    local_port=0;
    local_url[0]=0;
}

static int local_connect_ready(void) {
    struct sockaddr_in addr4;
    struct sockaddr_in6 addr6;
    int fd, ok;
    memset(&addr4,0,sizeof(addr4));
    addr4.sin_family=AF_INET;
    addr4.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr4.sin_port=htons((uint16_t)local_port);
    fd=socket(AF_INET,SOCK_STREAM,0);
    if (fd>=0) {
        ok=connect(fd,(struct sockaddr *)&addr4,sizeof(addr4))==0;
        close(fd);
        if (ok) return 1;
    }
    memset(&addr6,0,sizeof(addr6));
    addr6.sin6_family=AF_INET6;
    addr6.sin6_addr=in6addr_loopback;
    addr6.sin6_port=htons((uint16_t)local_port);
    fd=socket(AF_INET6,SOCK_STREAM,0);
    if (fd>=0) {
        ok=connect(fd,(struct sockaddr *)&addr6,sizeof(addr6))==0;
        close(fd);
        if (ok) return 1;
    }
    return 0;
}

static int local_ready(void) {
    for (int i=0;i<100;i++) {
        int status;
        pid_t got=waitpid(local_child,&status,WNOHANG);
        if (got==local_child || (got<0 && errno==ECHILD)) {
            local_child=-1;
            local_port=0;
            local_url[0]=0;
            return 0;
        }
        if (local_connect_ready()) return 1;
        struct timespec pause={0,50000000};
        nanosleep(&pause,NULL);
    }
    return 0;
}

static int local_spawn(char *err, size_t errlen) {
    char program[PATH_MAX], listen[64], host[COLLAB_LAN_HOST_MAX+1];
    char authority[COLLAB_LAN_HOST_MAX+8];
    int have4, have6=0;
    int logfd;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    int error, spawned;
    pid_t pid=0;
    if (!director_path(program,sizeof(program))) {
        local_fail(err,errlen,"local director: cannot locate tompouce-director");
        return 0;
    }
    if (!local_state_dir(local_state,sizeof(local_state))) {
        local_fail(err,errlen,"local director: cannot create private state directory");
        return 0;
    }
    logfd=local_log_open(local_log,sizeof(local_log),local_state);
    if (logfd<0) {
        local_fail(err,errlen,"local director: cannot open log file");
        return 0;
    }
    local_port=local_free_port();
    if (!local_port) {
        close(logfd);
        local_fail(err,errlen,"local director: no free TCP port");
        return 0;
    }
    have4=collab_lan_default_address(host,sizeof(host));
    if (!have4) have6=collab_lan_default_address6(host,sizeof(host));
    if (have4)
        snprintf(listen,sizeof(listen),"0.0.0.0:%u",local_port);
    else if (have6)
        snprintf(listen,sizeof(listen),"[::]:%u",local_port);
    else
        snprintf(listen,sizeof(listen),"127.0.0.1:%u",local_port);
    if ((!have4 && !have6) || !collab_lan_url_host(host,authority,sizeof(authority)))
        snprintf(authority,sizeof(authority),"127.0.0.1");
    snprintf(local_url,sizeof(local_url),"ws://%s:%u/v1",authority,local_port);
    char *argv[]={program,"--listen",listen,"--insecure-lan",
        "--state-dir",local_state,NULL};
    error=posix_spawn_file_actions_init(&actions);
    if (error) {
        close(logfd);
        local_fail(err,errlen,"local director: cannot initialize launch");
        return 0;
    }
    if (!error) error=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,
        "/dev/null",O_RDONLY,0);
    if (!error) error=posix_spawn_file_actions_adddup2(&actions,logfd,STDOUT_FILENO);
    if (!error) error=posix_spawn_file_actions_adddup2(&actions,logfd,STDERR_FILENO);
    if (!error) error=posix_spawn_file_actions_addclose(&actions,logfd);
#ifdef __GLIBC__
    if (!error) error=posix_spawn_file_actions_addclosefrom_np(&actions,3);
#endif
    error=error?error:posix_spawnattr_init(&attr);
    if (!error) error=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP);
    if (!error) error=posix_spawnattr_setpgroup(&attr,0);
    spawned=error?error:posix_spawnp(&pid,program,&actions,&attr,argv,environ);
    if (!error) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(logfd);
    if (spawned) {
        local_port=0;
        local_url[0]=0;
        local_fail(err,errlen,"local director: launch failed");
        return 0;
    }
    local_child=pid;
    if (!local_atexit) {
        atexit(collab_local_shutdown);
        local_atexit=1;
    }
    if (!local_ready()) {
        local_stop();
        local_fail(err,errlen,"local director: startup failed; see director.log in its state directory");
        return 0;
    }
    return 1;
}

int collab_host_local(char *err, size_t errlen) {
    CollabConfig cfg;
    if (collab_joined()) {
        local_fail(err,errlen,"Leave the current room before hosting");
        return 0;
    }
    (void)collab_local_active();
    if (local_child<=0 && !local_spawn(err,errlen)) return 0;
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"%s",local_url);
    if (collab_state()!=COLLAB_CONNECTED || strcmp(collab_room_tag(),local_url)) {
        if (!collab_connect(&cfg,err,errlen)) {
            local_stop();
            return 0;
        }
    }
    if (!collab_host_room(err,errlen)) {
        collab_disconnect();
        local_stop();
        return 0;
    }
    return 1;
}

void collab_local_shutdown(void) {
    local_stop();
}

int collab_local_active(void) {
    local_reap();
    return local_child>0;
}

static int local_send_all(int fd, const char *buf, size_t len) {
    while (len) {
        ssize_t n;
#ifdef MSG_NOSIGNAL
        n=send(fd,buf,len,MSG_NOSIGNAL);
#else
        n=send(fd,buf,len,0);
#endif
        if (n<0) {
            if (errno==EINTR) continue;
            return 0;
        }
        buf+=n;
        len-=(size_t)n;
    }
    return 1;
}

/* One newline-delimited JSON request to the managed director's private
   admin socket. The socket is 0600 inside the 0700 state directory. */
static int local_admin_call(const char *request, char *err, size_t errlen) {
    char path[1100], buf[4096];
    struct sockaddr_un addr;
    struct timeval timeout={2,0};
    cJSON *resp=NULL;
    size_t used=0;
    int fd, n, ok=0;
    if (!request || strlen(request)>2048) {
        local_fail(err,errlen,"admin request too large");
        return 0;
    }
    if (!local_state[0]) {
        local_fail(err,errlen,"no managed local director");
        return 0;
    }
    n=snprintf(path,sizeof(path),"%s/admin.sock",local_state);
    if (n<0 || (size_t)n>=sizeof(addr.sun_path)) {
        local_fail(err,errlen,"admin socket path too long");
        return 0;
    }
    fd=socket(AF_UNIX,SOCK_STREAM,0);
    if (fd<0) {
        local_fail(err,errlen,"admin socket unavailable");
        return 0;
    }
    (void)setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    (void)setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    memset(&addr,0,sizeof(addr));
    addr.sun_family=AF_UNIX;
    memcpy(addr.sun_path,path,strlen(path)+1);
    if (connect(fd,(struct sockaddr *)&addr,sizeof(addr))!=0) {
        close(fd);
        local_fail(err,errlen,"local director admin socket unavailable");
        return 0;
    }
    if (!local_send_all(fd,request,strlen(request)) ||
        !local_send_all(fd,"\n",1)) {
        close(fd);
        local_fail(err,errlen,"admin request failed");
        return 0;
    }
    while (used+1<sizeof(buf)) {
        n=(int)recv(fd,buf+used,sizeof(buf)-1-used,0);
        if (n<0) {
            if (errno==EINTR) continue;
            break;
        }
        if (!n) break;
        used+=(size_t)n;
        if (memchr(buf+used-(size_t)n,'\n',(size_t)n)) break;
    }
    close(fd);
    buf[used]=0;
    resp=cJSON_Parse(buf);
    if (!resp) {
        local_fail(err,errlen,"malformed admin reply");
        return 0;
    }
    ok=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp,"ok"));
    if (!ok) {
        const cJSON *code=cJSON_GetObjectItemCaseSensitive(resp,"error");
        char message[96]="admin request failed";
        if (cJSON_IsString(code) && code->valuestring)
            snprintf(message,sizeof(message),"admin: %s",
                code->valuestring);
        local_fail(err,errlen,message);
    }
    cJSON_Delete(resp);
    return ok;
}

int collab_local_node_name(const char *name, char *err, size_t errlen) {
    cJSON *request;
    char *text;
    int ok;
    if (!name || !collab_lan_name_ok(name)) {
        local_fail(err,errlen,"invalid node name");
        return 0;
    }
    if (!collab_local_active()) {
        local_fail(err,errlen,"no managed local director");
        return 0;
    }
    request=cJSON_CreateObject();
    if (!request ||
        !cJSON_AddStringToObject(request,"op","node_name") ||
        !cJSON_AddStringToObject(request,"name",name)) {
        cJSON_Delete(request);
        local_fail(err,errlen,"out of memory");
        return 0;
    }
    text=cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
    if (!text) {
        local_fail(err,errlen,"out of memory");
        return 0;
    }
    ok=local_admin_call(text,err,errlen);
    free(text);
    return ok;
}
