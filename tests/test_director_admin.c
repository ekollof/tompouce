/* Director operator surface: census shape, the Unix-socket JSON protocol,
   permission-gated socket setup, and the installed client. No TCP admin
   listener exists; the public listener must keep 404ing /debug/. */
#include "../director/admin.c"
#include "../director/census.c"
#include "../director/room.c"
#include "../director/rate_limits.c"
#include "../director/blob_store.c"
#include "../director/store.c"
#include "../src/collab_proto.c"
#include <arpa/inet.h>
#include <assert.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
static const char ROOM[]="mfrggzdfmztwq2lknnwg23tpoa";
static const char ROOM2[]="mfrggzdfmztwq2lknnwg23tpom";
static const char ROOM3[]="mfrggzdfmztwq2lknnwg23tpoq";
static const char ROOM4[]="mfrggzdfmztwq2lknnwg23tpou";
static int is_ok(const cJSON *obj) {
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(obj,"ok"));
}
static const char *error_code(const cJSON *obj) {
    const cJSON *error=cJSON_GetObjectItemCaseSensitive(obj,"error");
    return cJSON_IsString(error)?error->valuestring:"";
}
static cJSON *handle(const char *request) {
    char *text=director_admin_handle(request);
    cJSON *obj=text?cJSON_Parse(text):NULL;
    free(text);
    return obj;
}
static void check_census_empty(void) {
    char *body=director_census_json(1000000u);
    assert(body);
    assert(!strcmp(body,"{\"rooms\":[]}"));
    free(body);
    printf("census empty     ok\n");
}
static void check_census_lobby(void) {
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
    body=director_census_json(1000000u);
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
    body=director_census_json(100u);
    assert(body && strstr(body,"\"last_seen_s\":0"));
    free(body);
    /* Non-lobby rooms report lobby:false (id not in the registry). */
    {
        DirectorRoom *plain;
        static const char PLAIN[]="mfrggzdfmztwq2lknnwg23tpoe";
        plain=director_room_claim(PLAIN);
        assert(plain && plain->used);
        body=director_census_json(1000000u);
        assert(body && strstr(body,"\"lobby\":false"));
        assert(strstr(body,"\"id\":\"mfrggzdfmztwq2lknnwg23tpoe\""));
        free(body);
    }
    printf("census lobby     ok\n");
}
static void check_protocol(void) {
    DirectorRoom *room;
    uint8_t pk[32];
    char b64[64], req[256];
    cJSON *obj;
    obj=handle("{\"op\":\"health\"}");
    assert(obj && is_ok(obj));
    cJSON_Delete(obj);
    obj=handle("{\"op\":\"nope\"}");
    assert(obj && !strcmp(error_code(obj),"unknown_op"));
    cJSON_Delete(obj);
    obj=handle("{");
    assert(obj && !strcmp(error_code(obj),"bad_json"));
    cJSON_Delete(obj);
    obj=handle("{\"op\":\"bans\",\"room\":\"short\"}");
    assert(obj && !strcmp(error_code(obj),"bad_room"));
    cJSON_Delete(obj);
    snprintf(req,sizeof(req),"{\"op\":\"bans\",\"room\":\"%s\"}",
        "mfrggzdfmztwq2lknnwg23tpom");
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"no_room"));
    cJSON_Delete(obj);
    room=director_room_claim(ROOM2);
    assert(room && room->used);
    memset(pk,0x42,sizeof(pk));
    memcpy(room->banned_pk[0],pk,sizeof(pk));
    room->banned_until[0]=0;
    room->banned_n=1;
    assert(cp_b64_encode(pk,sizeof(pk),b64,sizeof(b64))>0);
    snprintf(req,sizeof(req),"{\"op\":\"bans\",\"room\":\"%s\"}",ROOM2);
    obj=handle(req);
    assert(obj && is_ok(obj));
    {
        const cJSON *bans=cJSON_GetObjectItemCaseSensitive(obj,"bans");
        const cJSON *entry;
        assert(cJSON_IsArray(bans) && cJSON_GetArraySize(bans)==1);
        entry=cJSON_GetArrayItem(bans,0);
        assert(entry);
        assert(!strcmp(cJSON_GetObjectItemCaseSensitive(entry,"pk")->
            valuestring,b64));
        assert(cJSON_GetObjectItemCaseSensitive(entry,"until")->valuedouble==0);
    }
    cJSON_Delete(obj);
    snprintf(req,sizeof(req),"{\"op\":\"unban\",\"room\":\"%s\",\"pk\":\"%s\"}",
        ROOM2,b64);
    obj=handle(req);
    assert(obj && is_ok(obj));
    cJSON_Delete(obj);
    assert(room->banned_n==0);
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"not_banned"));
    cJSON_Delete(obj);
    snprintf(req,sizeof(req),"{\"op\":\"unban\",\"room\":\"%s\",\"pk\":\"!!!!\"}",
        ROOM2);
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"bad_pk"));
    cJSON_Delete(obj);
    room->banned_n=1;
    snprintf(req,sizeof(req),"{\"op\":\"unban\",\"room\":\"%s\","
        "\"pk\":\"%s\\u0000suffix\"}",ROOM2,b64);
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"bad_json"));
    cJSON_Delete(obj);
    assert(room->banned_n==1);
    obj=handle("{\"op\":\"rooms\"}");
    assert(obj && is_ok(obj));
    assert(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(obj,"rooms")));
    cJSON_Delete(obj);
    obj=handle("{\"op\":\"node_name\",\"name\":\"stage-left\"}");
    assert(obj && is_ok(obj));
    assert(!strcmp(cJSON_GetObjectItemCaseSensitive(obj,"node")->
        valuestring,"stage-left"));
    cJSON_Delete(obj);
    obj=handle("{\"op\":\"node_name\",\"name\":\"bad.name\"}");
    assert(obj && !strcmp(error_code(obj),"bad_name"));
    cJSON_Delete(obj);
    obj=handle("{\"op\":\"node_name\",\"name\":\"tompouce\"}");
    assert(obj && is_ok(obj));
    cJSON_Delete(obj);
    printf("admin protocol   ok\n");
}
static void check_delete(void) {
    char template[]="/tmp/tompouce-admin-delete-XXXXXX";
    char *dir=mkdtemp(template);
    char path[1200], req[256], b64[64];
    DirectorRoom *room;
    uint8_t pk[32];
    cJSON *obj;
    assert(dir);
    assert(director_store_set_dir(dir));
    room=director_room_create(ROOM3,NULL,1000000u);
    assert(room);
    snprintf(path,sizeof(path),"%s/%s.json",dir,ROOM3);
    memset(pk,3,sizeof(pk));
    memcpy(room->banned_pk[0],pk,sizeof(pk));
    room->banned_n=1;
    room->banned_until[0]=7;
    assert(cp_b64_encode(pk,sizeof(pk),b64,sizeof(b64))>0);
    snprintf(req,sizeof(req),"{\"op\":\"unban\",\"room\":\"%s\",\"pk\":\"%s\"}",
        ROOM3,b64);
    assert(mkdir(path,0700)==0);
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"save_failed"));
    cJSON_Delete(obj);
    assert(room->banned_n==1 && room->banned_until[0]==7);
    assert(!memcmp(room->banned_pk[0],pk,sizeof(pk)));
    assert(rmdir(path)==0);
    assert(director_store_save(room));
    obj=handle(req);
    assert(obj && is_ok(obj) &&
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(obj,"persisted")));
    cJSON_Delete(obj);
    assert(room->banned_n==0);
    assert(access(path,F_OK)==0);
    snprintf(req,sizeof(req),"{\"op\":\"room_delete\",\"room\":\"%s\"}",
        ROOM3);
    obj=handle(req);
    assert(obj && is_ok(obj));
    cJSON_Delete(obj);
    assert(director_room_find(ROOM3)==NULL);
    assert(access(path,F_OK)!=0);
    /* A configured lobby cannot be deleted from the admin socket. */
    snprintf(req,sizeof(req),"{\"op\":\"room_delete\",\"room\":\"%s\"}",
        ROOM);
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"lobby_room"));
    cJSON_Delete(obj);
    /* Never destroy a room with a live member. */
    room=director_room_create(ROOM4,NULL,1000000u);
    assert(room);
    memset(pk,3,sizeof(pk));
    assert(director_member_add(room,pk,0,900000u));
    snprintf(req,sizeof(req),"{\"op\":\"room_delete\",\"room\":\"%s\"}",
        ROOM4);
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"room_not_empty"));
    cJSON_Delete(obj);
    assert(director_room_find(ROOM4)!=NULL);
    /* Missing and malformed room ids fail closed. */
    snprintf(req,sizeof(req),"{\"op\":\"room_delete\",\"room\":\"%s\"}",
        "mfrggzdfmztwq2lknnwg23tpoy");
    obj=handle(req);
    assert(obj && !strcmp(error_code(obj),"no_room"));
    cJSON_Delete(obj);
    obj=handle("{\"op\":\"room_delete\",\"room\":\"short\"}");
    assert(obj && !strcmp(error_code(obj),"bad_room"));
    cJSON_Delete(obj);
    assert(rmdir(dir)==0);
    printf("admin delete     ok\n");
}
static void check_store_accounting(void) {
    char template[]="/tmp/tompouce-account-XXXXXX";
    char *dir=mkdtemp(template);
    char id1[27], id2[27], id3[27], path[1200];
    uint8_t raw[16];
    uint64_t size1=0, size2=0, size3=0, sum;
    DirectorRoom *room;
    struct stat st;
    assert(dir);
    assert(director_store_set_dir(dir));
    director_store_set_total_limit(0);
    memset(raw,0,sizeof(raw));
    raw[0]=0xd0; raw[1]=1;
    assert(cp_b32_encode(raw,sizeof(raw),id1,sizeof(id1))==26);
    raw[1]=2;
    assert(cp_b32_encode(raw,sizeof(raw),id2,sizeof(id2))==26);
    raw[1]=3;
    assert(cp_b32_encode(raw,sizeof(raw),id3,sizeof(id3))==26);
    room=director_room_create(id1,NULL,1000000u);
    assert(room && director_store_save(room));
    snprintf(path,sizeof(path),"%s/%s.json",dir,id1);
    assert(stat(path,&st)==0);
    size1=(uint64_t)st.st_size;
    assert(director_store_total_bytes()==size1);
    director_store_set_total_limit(size1);
    room=director_room_create(id2,NULL,1000001u);
    assert(room && !director_store_save(room));
    assert(director_store_total_bytes()==size1);
    assert(director_store_delete(id1));
    assert(director_store_total_bytes()==0);
    room=director_room_find(id1);
    if (room) director_room_destroy(room);
    room=director_room_find(id2);
    assert(room && director_store_save(room));
    snprintf(path,sizeof(path),"%s/%s.json",dir,id2);
    assert(stat(path,&st)==0);
    size2=(uint64_t)st.st_size;
    assert(director_store_total_bytes()==size2);
    director_store_set_total_limit(0);
    room=director_room_create(id3,NULL,1000002u);
    assert(room && director_store_save(room));
    snprintf(path,sizeof(path),"%s/%s.json",dir,id3);
    assert(stat(path,&st)==0);
    size3=(uint64_t)st.st_size;
    sum=size2+size3;
    assert(director_store_total_bytes()==sum);
    room=director_room_find(id2); assert(room); director_room_destroy(room);
    room=director_room_find(id3); assert(room); director_room_destroy(room);
    director_store_load_all();
    assert(director_store_total_bytes()==sum);
    director_store_set_total_limit(sum);
    room=director_room_create(id1,NULL,1000003u);
    assert(room && !director_store_save(room));
    room=director_room_find(id2); assert(room); director_room_destroy(room);
    assert(director_store_delete(id2));
    assert(director_store_total_bytes()==size3);
    room=director_room_find(id1); assert(room); director_room_destroy(room);
    room=director_room_find(id3); assert(room); director_room_destroy(room);
    director_store_drop(id3);
    director_store_set_total_limit(0);
    assert(rmdir(dir)==0);
    printf("store accounting ok\n");
}
static void check_prefix_count(void) {
    char template[]="/tmp/tompouce-prefix-XXXXXX";
    char *dir=mkdtemp(template);
    char ids[20][27];
    uint8_t prefix[16], other[16], raw[16];
    unsigned i;
    DirectorRoom *room;
    assert(dir);
    assert(director_store_set_dir(dir));
    memset(prefix,0x51,sizeof(prefix));
    memset(other,0x62,sizeof(other));
    for (i=0;i<20;i++) {
        memset(raw,0,sizeof(raw));
        raw[0]=0xa0;
        raw[1]=(uint8_t)i;
        assert(cp_b32_encode(raw,sizeof(raw),ids[i],sizeof(ids[i]))==26);
        room=director_room_create(ids[i],NULL,1000000u+i);
        assert(room);
        memcpy(room->creator_prefix,prefix,sizeof(prefix));
        room->has_creator=1;
        assert(director_store_save(room));
    }
    assert(director_room_count_prefix(prefix)==20);
    assert(director_room_count_prefix(other)==0);
    for (i=0;i<20;i++) {
        room=director_room_find(ids[i]);
        assert(room);
        director_room_destroy(room);
    }
    assert(director_room_count_prefix(prefix)==0);
    director_store_load_all();
    assert(director_room_count_prefix(prefix)==20);
    room=director_room_find(ids[0]);
    assert(room);
    director_room_destroy(room);
    assert(director_room_count_prefix(prefix)==19);
    room=director_room_find(ids[1]);
    assert(room);
    room->active_us=0;
    assert(director_room_expired(room,DIRECTOR_ROOM_IDLE_US+1));
    director_room_destroy(room);
    assert(director_room_count_prefix(prefix)==18);
    for (i=0;i<20;i++) {
        room=director_room_find(ids[i]);
        if (room) director_room_destroy(room);
        director_store_drop(ids[i]);
    }
    assert(rmdir(dir)==0);
    printf("admin prefix cap ok\n");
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
    for (attempt=0;attempt<100;attempt++) {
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
    assert(0 && "public TCP listener");
}
static void wait_socket(const char *path) {
    int attempt;
    for (attempt=0;attempt<200;attempt++) {
        int fd=socket(AF_UNIX,SOCK_STREAM,0);
        struct sockaddr_un addr;
        int ok=0;
        if (fd>=0) {
            memset(&addr,0,sizeof(addr));
            addr.sun_family=AF_UNIX;
            snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",path);
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__APPLE__)
            addr.sun_len=(unsigned char)sizeof(addr);
#endif
            ok=connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0;
            close(fd);
        }
        if (ok) return;
        usleep(20000);
    }
    assert(0 && "admin Unix socket");
}
static int admin_request(const char *path, const char *request,
    char *out, size_t cap) {
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    struct sockaddr_un addr;
    struct timeval timeout={5,0};
    size_t used=0;
    assert(fd>=0);
    (void)setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    memset(&addr,0,sizeof(addr));
    addr.sun_family=AF_UNIX;
    snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",path);
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__APPLE__)
    addr.sun_len=(unsigned char)sizeof(addr);
#endif
    assert(connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0);
    assert(write(fd,request,strlen(request))==(ssize_t)strlen(request));
    assert(write(fd,"\n",1)==1);
    for (;;) {
        char chunk[1024];
        ssize_t got=read(fd,chunk,sizeof(chunk));
        if (got<0) {
            if (errno==EINTR) continue;
            break;
        }
        if (!got) break;
        if (used+(size_t)got<cap) {
            memcpy(out+used,chunk,(size_t)got);
            used+=(size_t)got;
        }
        if (memchr(chunk,'\n',(size_t)got)) break;
    }
    close(fd);
    out[used<cap?used:cap-1]=0;
    return used>0;
}
static int http_get(int port, const char *path, char *out, size_t cap,
    int *status) {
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
    n=snprintf(req,sizeof(req),"GET %s HTTP/1.0\r\n"
        "Host: 127.0.0.1\r\nConnection: close\r\n\r\n",path);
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
static int run_ctl(const char *binary, const char *sock, const char *command,
    int json, char *out, size_t cap) {
    int pipefd[2];
    pid_t pid;
    size_t used=0;
    int status=0;
    assert(pipe(pipefd)==0);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        close(pipefd[0]);
        assert(dup2(pipefd[1],STDOUT_FILENO)>=0);
        close(pipefd[1]);
        if (json)
            execl(binary,binary,"--socket",sock,command,"--json",
                (char *)NULL);
        else
            execl(binary,binary,"--socket",sock,command,(char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    for (;;) {
        char chunk[1024];
        ssize_t got=read(pipefd[0],chunk,sizeof(chunk));
        if (got<0) {
            if (errno==EINTR) continue;
            break;
        }
        if (!got) break;
        if (used+(size_t)got<cap) {
            memcpy(out+used,chunk,(size_t)got);
            used+=(size_t)got;
        }
    }
    close(pipefd[0]);
    assert(waitpid(pid,&status,0)==pid);
    out[used<cap?used:cap-1]=0;
    return WIFEXITED(status) && WEXITSTATUS(status)==0;
}
static int run_ctl_room(const char *binary, const char *sock,
    const char *command, const char *room, char *out, size_t cap) {
    int pipefd[2];
    pid_t pid;
    size_t used=0;
    int status=0;
    assert(pipe(pipefd)==0);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        close(pipefd[0]);
        assert(dup2(pipefd[1],STDOUT_FILENO)>=0);
        close(pipefd[1]);
        execl(binary,binary,"--socket",sock,command,"--room",room,
            (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    for (;;) {
        char chunk[1024];
        ssize_t got=read(pipefd[0],chunk,sizeof(chunk));
        if (got<0) {
            if (errno==EINTR) continue;
            break;
        }
        if (!got) break;
        if (used+(size_t)got<cap) {
            memcpy(out+used,chunk,(size_t)got);
            used+=(size_t)got;
        }
    }
    close(pipefd[0]);
    assert(waitpid(pid,&status,0)==pid);
    out[used<cap?used:cap-1]=0;
    return WIFEXITED(status) && WEXITSTATUS(status)==0;
}
static void check_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    const char *ctl=getenv("TOMPOUCE_DIRECTORCTL_BIN");
    char template[]="/tmp/tompouce-admin-XXXXXX";
    char *dir=mkdtemp(template);
    char addr[64], statedir[1096], sockpath[1200], out[65536];
    char b64[64], req[512], prefix_b64[32];
    uint8_t seed_pk[32];
    uint8_t seed_prefix[16]={0,0,0,0,0,0,0,0,0,0,0xff,0xff,203,0,113,0};
    char *args[16];
    int n=0, port, status=0;
    pid_t pid;
    struct stat st;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (!ctl || !*ctl) ctl="./build/tompouce-directorctl";
    if (access(binary,X_OK)!=0 || access(ctl,X_OK)!=0) {
        printf("admin live       skipped (no director/ctl binary)\n");
        return;
    }
    assert(dir);
    port=free_port(17831);
    assert(port>0);
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    snprintf(statedir,sizeof(statedir),"%s/state",dir);
    snprintf(sockpath,sizeof(sockpath),"%s/admin.sock",statedir);
    assert(director_store_set_dir(statedir));
    memset(seed_pk,0x42,sizeof(seed_pk));
    {
        DirectorRoom *seed=director_room_find(ROOM2);
        if (!seed) seed=director_room_claim(ROOM2);
        assert(seed);
        seed->epoch_num=0;
        seed->epoch_den=1;
        seed->epoch_cps=0.5;
        seed->quantum_num=0;
        seed->quantum_den=1;
        seed->running=1;
        seed->max_members=DIRECTOR_MEMBERS_MAX;
        memcpy(seed->banned_pk[0],seed_pk,sizeof(seed_pk));
        seed->banned_until[0]=0;
        memcpy(seed->banned_prefix[0],seed_prefix,sizeof(seed_prefix));
        seed->has_banned_prefix[0]=1;
        seed->banned_n=1;
        assert(director_store_save(seed));
    }
    assert(cp_b64_encode(seed_pk,sizeof(seed_pk),b64,sizeof(b64))>0);
    assert(cp_b64_encode(seed_prefix,sizeof(seed_prefix),prefix_b64,
        sizeof(prefix_b64))>0);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        args[n++]=(char *)binary;
        args[n++]="--listen";
        args[n++]=addr;
        args[n++]="--state-dir";
        args[n++]=statedir;
        args[n++]="--lobby";
        args[n++]="tokyo=mfrggzdfmztwq2lknnwg23tpoa";
        args[n++]=NULL;
        execv(binary,args);
        _exit(127);
    }
    wait_tcp(port);
    wait_socket(sockpath);
    assert(stat(sockpath,&st)==0 && S_ISSOCK(st.st_mode));
    assert((st.st_mode&0777)==0600);
    assert(admin_request(sockpath,"{\"op\":\"health\"}",out,sizeof(out)));
    assert(strstr(out,"\"ok\":true"));
    assert(admin_request(sockpath,"{\"op\":\"node_name\",\"name\":"
        "\"renamed-live\"}",out,sizeof(out)));
    assert(strstr(out,"\"ok\":true") &&
        strstr(out,"\"node\":\"renamed-live\""));
    assert(admin_request(sockpath,"{\"op\":\"health\"}",out,sizeof(out)));
    assert(strstr(out,"\"node\":\"renamed-live\""));
    assert(admin_request(sockpath,"{\"op\":\"rooms\"}",out,sizeof(out)));
    assert(strstr(out,"\"ok\":true") && strstr(out,"\"lobby\":\"tokyo\"") &&
        strstr(out,"mfrggzdfmztwq2lknnwg23tpoa"));
    assert(run_ctl(ctl,sockpath,"health",0,out,sizeof(out)));
    assert(!strcmp(out,"ok\n"));
    assert(run_ctl(ctl,sockpath,"rooms",1,out,sizeof(out)));
    {
        cJSON *obj=cJSON_Parse(out);
        assert(obj && is_ok(obj));
        assert(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(obj,"rooms")));
        cJSON_Delete(obj);
    }
    snprintf(req,sizeof(req),"{\"op\":\"bans\",\"room\":\"%s\"}",ROOM2);
    assert(admin_request(sockpath,req,out,sizeof(out)));
    assert(strstr(out,"\"ok\":true") && strstr(out,b64) &&
        strstr(out,prefix_b64));
    snprintf(req,sizeof(req),"{\"op\":\"unban\",\"room\":\"%s\","
        "\"pk\":\"%s\"}",ROOM2,b64);
    assert(admin_request(sockpath,req,out,sizeof(out)));
    assert(strstr(out,"\"ok\":true") && strstr(out,"\"persisted\":true"));
    {
        char path[1200], text[65536];
        cJSON *file;
        const cJSON *bans;
        FILE *fp;
        size_t got;
        snprintf(path,sizeof(path),"%s/%s.json",statedir,ROOM2);
        fp=fopen(path,"rb");
        assert(fp);
        got=fread(text,1,sizeof(text)-1,fp);
        fclose(fp);
        text[got]=0;
        file=cJSON_Parse(text);
        assert(file);
        bans=cJSON_GetObjectItemCaseSensitive(file,"bans");
        assert(cJSON_IsArray(bans) && cJSON_GetArraySize(bans)==0);
        cJSON_Delete(file);
    }
    assert(run_ctl_room(ctl,sockpath,"delete",ROOM2,out,sizeof(out)));
    assert(strstr(out,"deleted "));
    {
        char path[1200];
        snprintf(path,sizeof(path),"%s/%s.json",statedir,ROOM2);
        assert(access(path,F_OK)!=0);
    }
    assert(http_get(port,"/debug/rooms",out,sizeof(out),&status));
    assert(status==404 && !strstr(out,"\"rooms\":["));
    kill(pid,SIGTERM);
    assert(waitpid(pid,&status,0)==pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
    assert(lstat(sockpath,&st)==-1 && errno==ENOENT);
    printf("admin live       ok\n");
}
static void check_path_refusal(void) {
    char template[]="/tmp/tompouce-admin-path-XXXXXX";
    char *dir=mkdtemp(template);
    char path[1200], longpath[1200];
    struct stat st;
    int fd;
    assert(dir);
    snprintf(path,sizeof(path),"%s/admin.sock",dir);
    fd=open(path,O_CREAT|O_WRONLY,0600);
    assert(fd>=0);
    assert(write(fd,"x",1)==1);
    close(fd);
    director_admin_close();
    assert(!director_admin_open(path));
    assert(stat(path,&st)==0 && S_ISREG(st.st_mode));
    assert(unlink(path)==0);
    assert(director_admin_open(path));
    assert(stat(path,&st)==0 && (st.st_mode&0777)==0600);
    assert(!director_admin_open(path));
    assert(unlink(path)==0);
    fd=open(path,O_CREAT|O_EXCL|O_WRONLY,0600);
    assert(fd>=0);
    close(fd);
    director_admin_close();
    assert(stat(path,&st)==0 && S_ISREG(st.st_mode));
    assert(unlink(path)==0);
    assert(rmdir(dir)==0);
    memset(longpath,'a',sizeof(longpath)-1);
    longpath[sizeof(longpath)-1]=0;
    assert(!director_admin_open(longpath));
    printf("admin path       ok\n");
}
static void check_room_limits(void) {
    static const char R1[]="dddddddddddddddddddddddddd";
    static const char R2[]="eeeeeeeeeeeeeeeeeeeeeeeeee";
    static const char R3[]="ffffffffffffffffffffffffff";
    DirectorRoom *room;
    director_room_set_max_rooms(2);
    assert(director_room_claim(R1));
    assert(director_room_claim(R2));
    assert(!director_room_claim(R3));
    director_room_destroy(director_room_find(R1));
    director_room_destroy(director_room_find(R2));
    assert(director_room_claim(R3));
    director_room_destroy(director_room_find(R3));
    director_room_set_max_rooms(DIRECTOR_ROOMS_MAX);
    assert(director_room_max_rooms()==DIRECTOR_ROOMS_MAX);

    director_room_set_idle_us(86400ULL*1000000ULL);
    room=director_room_create(R1,NULL,1000);
    assert(room);
    assert(!director_room_expired(room,1000+86400ULL*1000000ULL));
    assert(director_room_expired(room,1000+86400ULL*1000000ULL+1));
    director_room_destroy(room);
    director_room_set_idle_us(DIRECTOR_ROOM_IDLE_US);
    assert(director_room_idle_us()==DIRECTOR_ROOM_IDLE_US);

    director_room_set_default_members(4);
    director_room_set_invite_limit(2);
    room=director_room_create(R1,NULL,1000);
    assert(room && room->max_members==4);
    assert(director_room_member_limit(room)==4);
    room->max_members=16;
    assert(director_room_member_limit(room)==4);
    room->max_members=2;
    assert(director_room_member_limit(room)==2);
    assert(director_room_invite_count(room)==0);
    assert(director_room_invite_available(room));
    room->invites[0].used=1;
    room->invites[1].used=1;
    assert(director_room_invite_count(room)==2);
    assert(!director_room_invite_available(room));
    director_room_destroy(room);
    director_room_set_default_members(DIRECTOR_MEMBERS_MAX);
    director_room_set_invite_limit(DIRECTOR_INVITES_MAX);
    assert(director_room_default_members()==DIRECTOR_MEMBERS_MAX);
    assert(director_room_invite_limit()==DIRECTOR_INVITES_MAX);
    printf("room limits      ok\n");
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
    check_room_limits();
    check_census_empty();
    check_census_lobby();
    check_protocol();
    check_delete();
    check_store_accounting();
    check_prefix_count();
    check_live();
    check_path_refusal();
    printf("director admin ok\n");
    return 0;
}
