/* Operator client for the director's Unix admin socket. There is no TCP
   port, token or HTTP surface: access is the socket file's permissions. */
#include <cjson/cJSON.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#define CTL_REPLY_MAX (4u*1024u*1024u)
static void usage(FILE *out, const char *program) {
    fprintf(out,
        "usage: %s [--socket PATH] <command>\n"
        "\n"
        "  health                              liveness check\n"
        "  node-name --name NAME               rename the LAN node\n"
        "  rooms [--json]                      live room census\n"
        "  bans --room ID [--json]             list bans for one room\n"
        "  unban --room ID --pk BASE64         remove one ban\n"
        "  delete --room ID                    delete an empty non-lobby room\n"
        "\n"
        "The socket defaults to $TOMPOUCE_DIRECTOR_SOCKET, then the\n"
        "platform state directory (%s on this build), then\n"
        "/var/tompouce-director or /var/lib/tompouce-director.\n",
        program,
#if defined(__OpenBSD__) || defined(__FreeBSD__)
        "/var/tompouce-director/admin.sock"
#else
        "/var/lib/tompouce-director/admin.sock"
#endif
        );
}
static const char *default_socket(void) {
    static char path[512];
    const char *env=getenv("TOMPOUCE_DIRECTOR_SOCKET");
    const char *candidates[3];
    const char *xdg, *home;
    unsigned i;
    if (env && *env) return env;
#if defined(__OpenBSD__) || defined(__FreeBSD__)
    candidates[0]="/var/tompouce-director/admin.sock";
    candidates[1]="/usr/local/var/tompouce-director/admin.sock";
#else
    candidates[0]="/var/lib/tompouce-director/admin.sock";
    candidates[1]="/usr/local/var/tompouce-director/admin.sock";
#endif
    candidates[2]=NULL;
    for (i=0;candidates[i];i++)
        if (access(candidates[i],F_OK)==0) return candidates[i];
    xdg=getenv("XDG_STATE_HOME");
    home=getenv("HOME");
    if (xdg && *xdg)
        snprintf(path,sizeof(path),"%s/tompouce-director/admin.sock",xdg);
    else if (home && *home)
        snprintf(path,sizeof(path),
            "%s/.local/state/tompouce-director/admin.sock",home);
    else
        path[0]=0;
    if (path[0] && access(path,F_OK)==0) return path;
    return candidates[0];
}
static void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one=1;
    (void)setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof(one));
#else
    (void)fd;
#endif
}
static int send_all(int fd, const char *buf, size_t len) {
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
        if (n==0) return 0;
        buf+=n;
        len-=(size_t)n;
    }
    return 1;
}
static cJSON *call_socket(const char *socket_path, cJSON *request) {
    struct sockaddr_un addr;
    struct timeval timeout={5,0};
    char *text=NULL, *reply=NULL;
    size_t reply_len=0, reply_cap=0;
    int complete=0;
    cJSON *resp=NULL;
    int fd=-1;
    if (!socket_path || !*socket_path ||
        strlen(socket_path)>=sizeof(addr.sun_path)) {
        fprintf(stderr,"tompouce-directorctl: invalid socket path\n");
        return NULL;
    }
    fd=socket(AF_UNIX,SOCK_STREAM,0);
    if (fd<0) {
        fprintf(stderr,"tompouce-directorctl: socket: %s\n",strerror(errno));
        return NULL;
    }
    no_sigpipe(fd);
    (void)setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    (void)setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    memset(&addr,0,sizeof(addr));
    addr.sun_family=AF_UNIX;
    snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",socket_path);
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__APPLE__)
    addr.sun_len=(unsigned char)sizeof(addr);
#endif
    if (connect(fd,(struct sockaddr *)&addr,sizeof(addr))!=0) {
        fprintf(stderr,"tompouce-directorctl: %s: %s\n",socket_path,
            strerror(errno));
        close(fd);
        return NULL;
    }
    text=cJSON_PrintUnformatted(request);
    if (!text) {
        fprintf(stderr,"tompouce-directorctl: out of memory\n");
        close(fd);
        return NULL;
    }
    if (!send_all(fd,text,strlen(text)) || !send_all(fd,"\n",1)) {
        fprintf(stderr,"tompouce-directorctl: %s: send failed\n",
            socket_path);
        free(text);
        close(fd);
        return NULL;
    }
    free(text);
    for (;;) {
        char chunk[8192];
        char *nl;
        ssize_t n;
        if (reply_len>=CTL_REPLY_MAX) {
            fprintf(stderr,"tompouce-directorctl: reply too large\n");
            break;
        }
        n=recv(fd,chunk,sizeof(chunk),0);
        if (n<0) {
            if (errno==EINTR) continue;
            fprintf(stderr,"tompouce-directorctl: %s: %s\n",socket_path,
                strerror(errno));
            break;
        }
        if (n==0) break;
        nl=memchr(chunk,'\n',(size_t)n);
        if (nl) n=(ssize_t)(nl-chunk)+1;
        if ((size_t)n>CTL_REPLY_MAX-reply_len || memchr(chunk,0,(size_t)n))
            break;
        if (reply_len+(size_t)n+1>reply_cap) {
            size_t want=reply_cap?reply_cap:8192;
            char *next;
            while (want<reply_len+(size_t)n+1) want*=2;
            if (want>CTL_REPLY_MAX+1) want=CTL_REPLY_MAX+1;
            next=realloc(reply,want);
            if (!next) {
                fprintf(stderr,"tompouce-directorctl: out of memory\n");
                break;
            }
            reply=next;
            reply_cap=want;
        }
        memcpy(reply+reply_len,chunk,(size_t)n);
        reply_len+=(size_t)n;
        reply[reply_len]=0;
        if (nl) {
            complete=1;
            break;
        }
    }
    close(fd);
    if (complete) {
        reply[reply_len-1]=0;
        resp=cJSON_ParseWithOpts(reply,NULL,1);
    }
    if (!resp) fprintf(stderr,"tompouce-directorctl: malformed reply\n");
    free(reply);
    return resp;
}
static cJSON *call_name(const char *socket_path, const char *name) {
    cJSON *request=cJSON_CreateObject();
    cJSON *resp;
    if (!request) return NULL;
    if (!cJSON_AddStringToObject(request,"op","node_name") ||
        !cJSON_AddStringToObject(request,"name",name)) {
        cJSON_Delete(request);
        fprintf(stderr,"tompouce-directorctl: out of memory\n");
        return NULL;
    }
    resp=call_socket(socket_path,request);
    cJSON_Delete(request);
    if (!resp) return NULL;
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp,"ok"))) {
        const cJSON *error=cJSON_GetObjectItemCaseSensitive(resp,"error");
        fprintf(stderr,"tompouce-directorctl: %s\n",
            cJSON_IsString(error)?error->valuestring:"request failed");
        cJSON_Delete(resp);
        return NULL;
    }
    return resp;
}
static cJSON *call_op(const char *socket_path, const char *op,
    const char *room, const char *pk) {
    cJSON *request=cJSON_CreateObject();
    cJSON *resp;
    if (!request) return NULL;
    if (!cJSON_AddStringToObject(request,"op",op) ||
        (room && !cJSON_AddStringToObject(request,"room",room)) ||
        (pk && !cJSON_AddStringToObject(request,"pk",pk))) {
        cJSON_Delete(request);
        fprintf(stderr,"tompouce-directorctl: out of memory\n");
        return NULL;
    }
    resp=call_socket(socket_path,request);
    cJSON_Delete(request);
    if (!resp) return NULL;
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp,"ok"))) {
        const cJSON *error=cJSON_GetObjectItemCaseSensitive(resp,"error");
        fprintf(stderr,"tompouce-directorctl: %s\n",
            cJSON_IsString(error)?error->valuestring:"request failed");
        cJSON_Delete(resp);
        return NULL;
    }
    return resp;
}
static int print_json(const cJSON *obj) {
    char *text=cJSON_Print(obj);
    if (!text) return 1;
    puts(text);
    free(text);
    return 0;
}
static int cmd_rooms(const char *socket_path, int json) {
    cJSON *resp=call_op(socket_path,"rooms",NULL,NULL);
    const cJSON *rooms;
    const cJSON *room;
    if (!resp) return 1;
    if (json) {
        int rc=print_json(resp);
        cJSON_Delete(resp);
        return rc;
    }
    rooms=cJSON_GetObjectItemCaseSensitive(resp,"rooms");
    if (!cJSON_IsArray(rooms)) {
        cJSON_Delete(resp);
        fprintf(stderr,"tompouce-directorctl: missing rooms\n");
        return 1;
    }
    printf("%-26s %-10s %7s %7s %8s %5s %s\n",
        "ROOM","LOBBY","MEMBERS","SLOTS","INVITES","KEY","LOCKED");
    cJSON_ArrayForEach(room,rooms) {
        const cJSON *id=cJSON_GetObjectItemCaseSensitive(room,"id");
        const cJSON *lobby=cJSON_GetObjectItemCaseSensitive(room,"lobby");
        const cJSON *members=cJSON_GetObjectItemCaseSensitive(room,"members");
        const cJSON *slots=cJSON_GetObjectItemCaseSensitive(room,"slots_used");
        const cJSON *invites=cJSON_GetObjectItemCaseSensitive(room,"invites");
        const cJSON *key=cJSON_GetObjectItemCaseSensitive(room,"key_epoch");
        const cJSON *locked=cJSON_GetObjectItemCaseSensitive(room,"locked");
        printf("%-26s %-10s %7d %7d %8d %5d %s\n",
            cJSON_IsString(id)?id->valuestring:"?",
            cJSON_IsString(lobby)?lobby->valuestring:"-",
            cJSON_IsArray(members)?cJSON_GetArraySize(members):0,
            cJSON_IsNumber(slots)?(int)slots->valuedouble:0,
            cJSON_IsNumber(invites)?(int)invites->valuedouble:0,
            cJSON_IsNumber(key)?(int)key->valuedouble:0,
            cJSON_IsTrue(locked)?"yes":"no");
    }
    cJSON_Delete(resp);
    return 0;
}
static int cmd_bans(const char *socket_path, const char *room, int json) {
    cJSON *resp=call_op(socket_path,"bans",room,NULL);
    const cJSON *bans, *entry;
    if (!resp) return 1;
    if (json) {
        int rc=print_json(resp);
        cJSON_Delete(resp);
        return rc;
    }
    bans=cJSON_GetObjectItemCaseSensitive(resp,"bans");
    if (!cJSON_IsArray(bans)) {
        cJSON_Delete(resp);
        fprintf(stderr,"tompouce-directorctl: missing bans\n");
        return 1;
    }
    if (cJSON_GetArraySize(bans)==0)
        printf("no bans in %s\n",room);
    cJSON_ArrayForEach(entry,bans) {
        const cJSON *pk=cJSON_GetObjectItemCaseSensitive(entry,"pk");
        const cJSON *until=cJSON_GetObjectItemCaseSensitive(entry,"until");
        const cJSON *prefix=cJSON_GetObjectItemCaseSensitive(entry,"prefix");
        if (!cJSON_IsString(pk)) continue;
        if (cJSON_IsString(prefix))
            printf("%s\t%s\tprefix %s\n",pk->valuestring,
                cJSON_IsNumber(until) && until->valuedouble>0?
                    "until epoch":"permanent",prefix->valuestring);
        else if (cJSON_IsNumber(until) && until->valuedouble>0)
            printf("%s\tuntil epoch %d\n",pk->valuestring,
                (int)until->valuedouble);
        else
            printf("%s\tpermanent\n",pk->valuestring);
    }
    cJSON_Delete(resp);
    return 0;
}
static int cmd_unban(const char *socket_path, const char *room,
    const char *pk) {
    cJSON *resp=call_op(socket_path,"unban",room,pk);
    const cJSON *persisted;
    if (!resp) return 1;
    persisted=cJSON_GetObjectItemCaseSensitive(resp,"persisted");
    printf("unbanned %s from %s (%s)\n",pk,room,
        cJSON_IsTrue(persisted)?"persisted":"memory only");
    cJSON_Delete(resp);
    return 0;
}
static int cmd_delete(const char *socket_path, const char *room) {
    cJSON *resp=call_op(socket_path,"room_delete",room,NULL);
    if (!resp) return 1;
    printf("deleted %s\n",room);
    cJSON_Delete(resp);
    return 0;
}
int main(int argc, char **argv) {
    const char *socket_path=NULL;
    const char *command=NULL;
    const char *room=NULL;
    const char *pk=NULL;
    const char *name=NULL;
    int json=0;
    int i;
    for (i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--help") || !strcmp(argv[i],"-h")) {
            usage(stdout,argv[0]);
            return 0;
        }
        if (!strcmp(argv[i],"--socket") && i+1<argc) {
            socket_path=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--json")) {
            json=1;
            continue;
        }
        if (!strcmp(argv[i],"--room") && i+1<argc) {
            room=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--pk") && i+1<argc) {
            pk=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--name") && i+1<argc) {
            name=argv[++i];
            continue;
        }
        if (!command) {
            command=argv[i];
            continue;
        }
        usage(stderr,argv[0]);
        return 2;
    }
    if (!socket_path) socket_path=default_socket();
    if (!command || !*command) {
        usage(stderr,argv[0]);
        return 2;
    }
    if (!strcmp(command,"health")) {
        cJSON *resp=call_op(socket_path,"health",NULL,NULL);
        if (!resp) return 1;
        cJSON_Delete(resp);
        puts("ok");
        return 0;
    }
    if (!strcmp(command,"node-name")) {
        cJSON *resp;
        if (!name) {
            fprintf(stderr,"tompouce-directorctl: node-name needs --name\n");
            return 2;
        }
        resp=call_name(socket_path,name);
        if (!resp) return 1;
        printf("node %s\n",name);
        cJSON_Delete(resp);
        return 0;
    }
    if (!strcmp(command,"rooms"))
        return cmd_rooms(socket_path,json);
    if (!strcmp(command,"bans")) {
        if (!room) {
            fprintf(stderr,"tompouce-directorctl: bans needs --room\n");
            return 2;
        }
        return cmd_bans(socket_path,room,json);
    }
    if (!strcmp(command,"unban")) {
        if (!room || !pk) {
            fprintf(stderr,"tompouce-directorctl: unban needs --room and "
                "--pk\n");
            return 2;
        }
        return cmd_unban(socket_path,room,pk);
    }
    if (!strcmp(command,"delete")) {
        if (!room) {
            fprintf(stderr,"tompouce-directorctl: delete needs --room\n");
            return 2;
        }
        return cmd_delete(socket_path,room);
    }
    usage(stderr,argv[0]);
    return 2;
}
