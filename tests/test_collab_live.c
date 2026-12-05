/* Live Jam-mode recovery smoke test against a running director.

   Creates a disposable room with the public PoW endpoint, joins an isolated
   editor through a one-use invite, synchronizes a document larger than the
   live update cap, forces a shared-document deadline on the owner, and
   verifies that the editor's kind 5 snapshot restores the owner. The room is
   deleted on success. The user's config, engine and audio are untouched:
   each child gets its own XDG directories under a temporary state dir.

   Skipped unless TOMPOUCE_LIVE_URL or --url is set. The director must support
   the doc-resync capability and the owner room_delete control. For an
   invite-only instance, set TOMPOUCE_COLLAB_CREATION_TOKEN in the
   environment. */
#include <errno.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "collab.h"
#include "collab_crypto.h"
#include "collab_doc.h"
#include "collab_link.h"
#include "collab_proto.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define LIVE_BASE_BYTES 70000u
#define LIVE_CHUNK_BYTES 16000u
#define LIVE_QUARANTINE_BYTES 150000u
#define LIVE_DEFAULT_TIMEOUT 120

static double mono_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)!=0) return 0.0;
    return (double)ts.tv_sec+(double)ts.tv_nsec/1000000000.0;
}

static int join_path(char *out, size_t cap, const char *dir,
    const char *name) {
    int n;
    if (!out || !cap || !dir || !name) return 0;
    n=snprintf(out,cap,"%s/%s",dir,name);
    return n>0 && (size_t)n<cap;
}

static int make_dir(const char *path) {
    return path && (mkdir(path,0700)==0 || errno==EEXIST);
}

static int write_bytes(const char *path, const void *data, size_t len,
    mode_t mode) {
    char tmp[PATH_MAX];
    const char *bytes=data;
    int fd;
    int n;
    size_t done=0;
    if (!path || (!data && len)) return 0;
    n=snprintf(tmp,sizeof(tmp),"%s.tmp",path);
    if (n<0 || (size_t)n>=sizeof(tmp)) return 0;
    fd=open(tmp,O_WRONLY|O_CREAT|O_TRUNC,mode);
    if (fd<0) return 0;
    while (done<len) {
        ssize_t n=write(fd,bytes+done,len-done);
        if (n<=0) {
            if (errno==EINTR) continue;
            break;
        }
        done+=(size_t)n;
    }
    if (done!=len) {
        close(fd);
        unlink(tmp);
        return 0;
    }
    if (fsync(fd)!=0) {
        close(fd);
        unlink(tmp);
        return 0;
    }
    if (close(fd)!=0) {
        unlink(tmp);
        return 0;
    }
    if (rename(tmp,path)!=0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

static int write_string(const char *path, const char *text, mode_t mode) {
    return text && write_bytes(path,text,strlen(text),mode);
}

static int read_string(const char *path, char *out, size_t cap) {
    int fd;
    ssize_t n;
    if (!path || !out || !cap) return 0;
    fd=open(path,O_RDONLY);
    if (fd<0) return 0;
    n=read(fd,out,cap-1);
    close(fd);
    if (n<=0) return 0;
    out[n]=0;
    return 1;
}

static int wait_file_until(const char *path, double end) {
    if (!path) return 0;
    for (;;) {
        if (access(path,F_OK)==0) return 1;
        if (mono_now()>=end) return 0;
        usleep(50000);
    }
}

static int remove_cb(const char *path, const struct stat *st, int flag,
    struct FTW *ftw) {
    (void)st;
    (void)flag;
    (void)ftw;
    return remove(path);
}

static int remove_tree(const char *path) {
    return path && nftw(path,remove_cb,64,FTW_DEPTH|FTW_PHYS)==0;
}

static void fill_base(char *out, size_t len) {
    static const char pattern[]="live-recovery-";
    size_t i;
    for (i=0;i<len;i++) out[i]=pattern[i%(sizeof(pattern)-1)];
    out[len]=0;
}

static void role_fail(const char *role, const char *what) {
    fprintf(stderr,"live %s FAILED: %s\n",role,what?what:"unknown error");
}

static size_t discard_body(char *data, size_t size, size_t n, void *arg) {
    (void)data;
    (void)arg;
    return size*n;
}

static long room_status(const char *ws, const char *room) {
    const char *authority=strstr(ws,"://");
    const char *scheme=!strncmp(ws,"wss://",6)?"https":"http";
    char url[512];
    long status=0;
    CURL *curl;
    int n;
    if (!authority || !ccr_room_ok(room)) return 0;
    authority+=3;
    n=snprintf(url,sizeof(url),"%s://%.*s/v1/owner-challenge?room=%s",
        scheme,(int)strcspn(authority,"/?#"),authority,room);
    if (n<0 || (size_t)n>=sizeof(url)) return 0;
    curl=curl_easy_init();
    if (!curl) return 0;
    curl_easy_setopt(curl,CURLOPT_URL,url);
    curl_easy_setopt(curl,CURLOPT_TIMEOUT,3L);
    curl_easy_setopt(curl,CURLOPT_FOLLOWLOCATION,0L);
    curl_easy_setopt(curl,CURLOPT_PROXY,"");
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,discard_body);
    if (curl_easy_perform(curl)==CURLE_OK)
        curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    curl_easy_cleanup(curl);
    return status;
}

static int run_owner(const char *url, const char *coord, int timeout_s) {
    char err[512]="";
    char path[PATH_MAX], id[27], isk[88], link[CL_LINK_MAX+1], room[27];
    char chunk[LIVE_CHUNK_BYTES+1];
    char *base=NULL, *blob=NULL, *text=NULL;
    CollabConfig cfg;
    double end;
    size_t off;
    int i, recovered=0, owner_done=0, ok=0;
    memset(&cfg,0,sizeof(cfg));
    memset(id,0,sizeof(id));
    memset(isk,0,sizeof(isk));
    memset(link,0,sizeof(link));
    end=mono_now()+(double)timeout_s;
    if (strlen(url)>=sizeof(cfg.url)) {
        role_fail("owner","URL too long");
        return 1;
    }
    snprintf(cfg.url,sizeof(cfg.url),"%s",url);
    snprintf(cfg.nick_override,sizeof(cfg.nick_override),"live-owner-%ld",
        (long)getpid());
    if (!collab_connect(&cfg,err,sizeof(err))) {
        role_fail("owner",err);
        return 1;
    }
    if (!collab_host_room(err,sizeof(err))) {
        role_fail("owner",err);
        collab_disconnect();
        return 1;
    }
    fprintf(stderr,"live owner: room %s\n",collab_room_id());
    snprintf(room,sizeof(room),"%s",collab_room_id());
    if (!join_path(path,sizeof(path),coord,"room.txt") ||
        !write_string(path,collab_room_id(),0600)) {
        role_fail("owner","could not record room id");
        goto done;
    }
    if (!collab_invite_create(CCR_ROLE_EDITOR,1,600,id,isk,err,
            sizeof(err))) {
        role_fail("owner",err);
        goto done;
    }
    if (!collab_invite_link(id,isk,link,sizeof(link))) {
        role_fail("owner","could not build invite link");
        goto done;
    }
    if (!join_path(path,sizeof(path),coord,"invite.txt") ||
        !write_string(path,link,0600)) {
        role_fail("owner","could not write invite link");
        goto done;
    }
    if (!join_path(path,sizeof(path),coord,"owner_ready") ||
        !write_string(path,"1",0600)) {
        role_fail("owner","could not signal owner ready");
        goto done;
    }
    if (!join_path(path,sizeof(path),coord,"editor_ready") ||
        !wait_file_until(path,end)) {
        role_fail("owner","editor did not join");
        goto done;
    }
    fprintf(stderr,"live owner: editor joined\n");
    base=malloc(LIVE_BASE_BYTES+1);
    if (!base) {
        role_fail("owner","out of memory");
        goto done;
    }
    fill_base(base,LIVE_BASE_BYTES);
    for (off=0;off<LIVE_BASE_BYTES;off+=LIVE_CHUNK_BYTES) {
        size_t n=LIVE_BASE_BYTES-off;
        if (n>LIVE_CHUNK_BYTES) n=LIVE_CHUNK_BYTES;
        memcpy(chunk,base+off,n);
        chunk[n]=0;
        if (!collab_submit_edit(0,off,off,chunk,err,sizeof(err))) {
            role_fail("owner",err);
            goto done;
        }
        for (i=0;i<4;i++)
            if (collab_poll(50)<0) {
                role_fail("owner","transport dropped while syncing");
                goto done;
            }
    }
    text=collab_doc_text(0);
    if (!text || strcmp(text,base)) {
        role_fail("owner","local base document did not match");
        goto done;
    }
    free(text);
    text=NULL;
    if (!join_path(path,sizeof(path),coord,"editor_base_ok") ||
        !wait_file_until(path,end)) {
        role_fail("owner","editor did not synchronize the base document");
        goto done;
    }
    fprintf(stderr,"live owner: editor has the %u-byte base\n",
        (unsigned)LIVE_BASE_BYTES);
    blob=malloc(LIVE_QUARANTINE_BYTES+1);
    if (!blob) {
        role_fail("owner","out of memory");
        goto done;
    }
    memset(blob,'q',LIVE_QUARANTINE_BYTES);
    blob[LIVE_QUARANTINE_BYTES]=0;
    cd_set_budget_seconds(0.000000001);
    i=collab_submit_edit(0,LIVE_BASE_BYTES,LIVE_BASE_BYTES,blob,err,
        sizeof(err));
    cd_set_budget_seconds(0.05);
    free(blob);
    blob=NULL;
    if (i) {
        role_fail("owner","deadline insert unexpectedly succeeded");
        goto done;
    }
    if (!collab_slot_resyncing(0)) {
        role_fail("owner","slot 0 was not quarantined");
        goto done;
    }
    fprintf(stderr,"live owner: slot 0 quarantined; waiting for kind 5\n");
    for (;;) {
        if (mono_now()>=end) break;
        if (collab_poll(200)<0) {
            role_fail("owner","transport dropped during recovery");
            goto done;
        }
        if (collab_slot_resyncing(0)) continue;
        text=collab_doc_text(0);
        if (text && !strcmp(text,base)) recovered=1;
        free(text);
        text=NULL;
        if (recovered) break;
    }
    if (!recovered) {
        role_fail("owner","kind 5 recovery timed out (doc-resync?)");
        goto done;
    }
    if (!collab_doc_take_reload(0)) {
        role_fail("owner","recovery did not request an editor reload");
        goto done;
    }
    if (!collab_editor_can_write(0)) {
        role_fail("owner","recovered slot is still read-only");
        goto done;
    }
    fprintf(stderr,"live owner: slot 0 recovered from the peer snapshot\n");
    if (!join_path(path,sizeof(path),coord,"owner_recovered") ||
        !write_string(path,"1",0600)) {
        role_fail("owner","could not signal recovery");
        goto done;
    }
    if (!join_path(path,sizeof(path),coord,"editor_left") ||
        !wait_file_until(path,end)) {
        role_fail("owner","editor did not leave");
        goto done;
    }
    if (room_status(url,room)!=200) {
        role_fail("owner","room challenge unavailable before deletion");
        goto done;
    }
    if (!collab_room_delete(err,sizeof(err))) {
        role_fail("owner",err);
        goto done;
    }
    owner_done=1;
    do {
        if (room_status(url,room)==403) {
            ok=1;
            break;
        }
        usleep(50000);
    } while (mono_now()<end);
    if (!ok) role_fail("owner","room still discoverable after deletion request");
done:
    sodium_memzero(isk,sizeof(isk));
    sodium_memzero(link,sizeof(link));
    free(base);
    free(blob);
    free(text);
    if (!owner_done && collab_joined()) {
        char cleanup[256]="";
        if (collab_room_delete(cleanup,sizeof(cleanup))) owner_done=1;
    }
    if (!owner_done) collab_leave_room();
    return ok?0:1;
}

static int run_editor(const char *url, const char *coord, int timeout_s) {
    char err[512]="";
    char path[PATH_MAX], link[CL_LINK_MAX+1], nick[64];
    char *base=NULL, *text=NULL;
    CollabLink parsed;
    double end;
    int have=0, owner_done=0, ok=0;
    memset(&parsed,0,sizeof(parsed));
    memset(link,0,sizeof(link));
    end=mono_now()+(double)timeout_s;
    if (!join_path(path,sizeof(path),coord,"invite.txt") ||
        !wait_file_until(path,end)) {
        role_fail("editor","invite did not appear");
        return 1;
    }
    if (!read_string(path,link,sizeof(link))) {
        role_fail("editor","could not read invite");
        return 1;
    }
    unlink(path);
    if (!cl_parse_link(link,&parsed,err,sizeof(err))) {
        role_fail("editor",err);
        goto done;
    }
    if (parsed.kind!=COLLAB_LINK_INVITE) {
        role_fail("editor","link is not an editor invite");
        goto done;
    }
    snprintf(nick,sizeof(nick),"live-editor-%ld",(long)getpid());
    (void)url;
    if (!collab_join_link(&parsed,nick,err,sizeof(err))) {
        role_fail("editor",err);
        goto done;
    }
    fprintf(stderr,"live editor: joined\n");
    if (!join_path(path,sizeof(path),coord,"editor_ready") ||
        !write_string(path,"1",0600)) {
        role_fail("editor","could not signal join");
        goto done;
    }
    base=malloc(LIVE_BASE_BYTES+1);
    if (!base) {
        role_fail("editor","out of memory");
        goto done;
    }
    fill_base(base,LIVE_BASE_BYTES);
    while (mono_now()<end) {
        if (collab_poll(200)<0) {
            role_fail("editor","transport dropped while syncing");
            goto done;
        }
        text=collab_doc_text(0);
        if (text && !strcmp(text,base)) have=1;
        free(text);
        text=NULL;
        if (have) break;
    }
    if (!have) {
        role_fail("editor","base document did not synchronize");
        goto done;
    }
    fprintf(stderr,"live editor: base synchronized\n");
    if (!join_path(path,sizeof(path),coord,"editor_base_ok") ||
        !write_string(path,"1",0600)) {
        role_fail("editor","could not signal base sync");
        goto done;
    }
    if (!join_path(path,sizeof(path),coord,"owner_recovered")) {
        role_fail("editor","bad coordination path");
        goto done;
    }
    /* Keep polling: the client answers the director's snapshot_req with a
       kind 5 frame while the owner is quarantined. */
    while (mono_now()<end) {
        if (access(path,F_OK)==0) {
            owner_done=1;
            break;
        }
        if (collab_poll(200)<0) {
            role_fail("editor","transport dropped during recovery");
            goto done;
        }
    }
    if (!owner_done) {
        role_fail("editor","owner recovery did not finish");
        goto done;
    }
    text=collab_doc_text(0);
    if (!text || strcmp(text,base)) {
        role_fail("editor","editor document changed during recovery");
        goto done;
    }
    free(text);
    text=NULL;
    collab_leave_room();
    if (!join_path(path,sizeof(path),coord,"editor_left") ||
        !write_string(path,"1",0600)) {
        role_fail("editor","could not signal leave");
        goto done;
    }
    ok=1;
done:
    cl_link_clear(&parsed);
    sodium_memzero(link,sizeof(link));
    free(base);
    free(text);
    if (!ok) collab_leave_room();
    return ok?0:1;
}

static int spawn_role(const char *exe, const char *role, const char *url,
    const char *coord, int timeout_s, const char *config,
    const char *cache) {
    char timeout_text[32];
    pid_t pid;
    snprintf(timeout_text,sizeof(timeout_text),"%d",timeout_s);
    pid=fork();
    if (pid<0) return -1;
    if (pid>0) return (int)pid;
    if (setenv("XDG_CONFIG_HOME",config,1)!=0 ||
        setenv("XDG_CACHE_HOME",cache,1)!=0) _exit(127);
    execl(exe,exe,"--role",role,"--url",url,"--coord",coord,"--timeout",
        timeout_text,(char *)NULL);
    _exit(127);
}

int main(int argc, char **argv) {
    const char *role=NULL, *url=getenv("TOMPOUCE_LIVE_URL");
    const char *coord=NULL, *exe=argv[0];
    int timeout_s=LIVE_DEFAULT_TIMEOUT, keep_state=0;
    int i, owner=-1, editor=-1, owner_done=0, editor_done=0, status=0;
    int failed=0;
    char state[PATH_MAX], cdir[PATH_MAX], ocfg[PATH_MAX], ocache[PATH_MAX];
    char ecfg[PATH_MAX], ecache[PATH_MAX], room[64]="";
    char room_path[PATH_MAX];
    double end;
    for (i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--role") && i+1<argc) role=argv[++i];
        else if (!strcmp(argv[i],"--url") && i+1<argc) url=argv[++i];
        else if (!strcmp(argv[i],"--coord") && i+1<argc) coord=argv[++i];
        else if (!strcmp(argv[i],"--timeout") && i+1<argc) {
            timeout_s=atoi(argv[++i]);
            if (timeout_s<5 || timeout_s>3600) timeout_s=LIVE_DEFAULT_TIMEOUT;
        } else if (!strcmp(argv[i],"--keep-state")) keep_state=1;
        else {
            fprintf(stderr,"usage: %s [--url wss://host/v1] [--timeout s] "
                "[--keep-state]\n",argv[0]);
            return 2;
        }
    }
    if (role) {
        if (!url || !*url || !coord) {
            role_fail(role,"missing --url or --coord");
            return 2;
        }
        if (!strcmp(role,"owner")) return run_owner(url,coord,timeout_s);
        if (!strcmp(role,"editor")) return run_editor(url,coord,timeout_s);
        role_fail(role,"unknown role");
        return 2;
    }
    if (!url || !*url) {
        printf("live collab skipped: set TOMPOUCE_LIVE_URL=wss://host/v1 "
            "or pass --url\n");
        return 0;
    }
    {
        const char *tmpdir=getenv("TOMPOUCE_LIVE_TMPDIR");
        int n;
        if (!tmpdir || !*tmpdir) tmpdir="/tmp";
        n=snprintf(state,sizeof(state),"%s/tompouce-live-XXXXXX",tmpdir);
        if (n<0 || (size_t)n>=sizeof(state)) {
            fprintf(stderr,"live collab: state path too long\n");
            return 1;
        }
    }
    if (!mkdtemp(state)) {
        perror("mkdtemp");
        return 1;
    }
    if (!join_path(cdir,sizeof(cdir),state,"coord") ||
        !join_path(ocfg,sizeof(ocfg),state,"owner-config") ||
        !join_path(ocache,sizeof(ocache),state,"owner-cache") ||
        !join_path(ecfg,sizeof(ecfg),state,"editor-config") ||
        !join_path(ecache,sizeof(ecache),state,"editor-cache") ||
        !make_dir(cdir) || !make_dir(ocfg) || !make_dir(ocache) ||
        !make_dir(ecfg) || !make_dir(ecache)) {
        fprintf(stderr,"live collab: could not prepare state under %s\n",
            state);
        remove_tree(state);
        return 1;
    }
    if (access("/proc/self/exe",X_OK)==0) exe="/proc/self/exe";
    fprintf(stderr,"live collab: state %s\n",state);
    owner=spawn_role(exe,"owner",url,cdir,timeout_s,ocfg,ocache);
    editor=spawn_role(exe,"editor",url,cdir,timeout_s,ecfg,ecache);
    if (owner<0 || editor<0) {
        fprintf(stderr,"live collab: could not spawn clients\n");
        if (owner>0) kill(owner,SIGTERM);
        if (editor>0) kill(editor,SIGTERM);
        if (owner>0) waitpid(owner,NULL,0);
        if (editor>0) waitpid(editor,NULL,0);
        if (!keep_state) remove_tree(state);
        return 1;
    }
    end=mono_now()+(double)timeout_s+30.0;
    while ((!owner_done || !editor_done) && mono_now()<end) {
        if (!owner_done) {
            pid_t r=waitpid(owner,&status,WNOHANG);
            if (r==owner) {
                owner_done=1;
                if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) failed=1;
            }
        }
        if (!editor_done) {
            pid_t r=waitpid(editor,&status,WNOHANG);
            if (r==editor) {
                editor_done=1;
                if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) failed=1;
            }
        }
        if (!owner_done || !editor_done) usleep(100000);
    }
    if (!owner_done) {
        fprintf(stderr,"live collab: owner timed out\n");
        kill(owner,SIGTERM);
        waitpid(owner,NULL,0);
        failed=1;
    }
    if (!editor_done) {
        fprintf(stderr,"live collab: editor timed out\n");
        kill(editor,SIGTERM);
        waitpid(editor,NULL,0);
        failed=1;
    }
    if (!join_path(room_path,sizeof(room_path),cdir,"room.txt") ||
        !read_string(room_path,room,sizeof(room))) room[0]=0;
    {
        char *nl=strchr(room,'\n');
        if (nl) *nl=0;
    }
    if (failed) {
        printf("live collab FAILED: room=%s\n",room[0]?room:"?");
        if (!keep_state) remove_tree(state);
        return 1;
    }
    printf("live collab ok: room=%s base=%u kind5-recovery=ok "
        "room-delete=ok\n",room[0]?room:"?",(unsigned)LIVE_BASE_BYTES);
    if (keep_state) printf("live collab state kept: %s\n",state);
    else remove_tree(state);
    return 0;
}
