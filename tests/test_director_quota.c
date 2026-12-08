/* Client address resolution behind a trusted loopback proxy and the
   per-prefix PoW/room-creation buckets. The live half starts a director
   and checks 429s per X-ClientIP, plus the default-ignore behavior. */
#include "../director/client_limit.c"
#include "../director/room.c"
#include "../director/rate_limits.c"
#include "../director/blob_store.c"
#include "../director/store.c"
#include "../src/collab_proto.c"
#include <arpa/inet.h>
#include <assert.h>
#include <cjson/cJSON.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
static void expect_addr(const char *peer, const char *client_ip,
    const char *forwarded, int trust, const char *want) {
    DirectorClientAddr got;
    struct in6_addr expected;
    assert(director_client_addr_parse(peer,client_ip,forwarded,trust,&got));
    assert(inet_pton(AF_INET6,want,&expected)==1);
    assert(!memcmp(got.addr,&expected,sizeof(expected)));
}
static void check_address(void) {
    expect_addr("198.51.100.4","203.0.113.7","203.0.113.8, 203.0.113.9",0,
        "::ffff:198.51.100.4");
    expect_addr("127.0.0.1","203.0.113.7",NULL,1,"::ffff:203.0.113.7");
    expect_addr("::1","2001:db8::7",NULL,1,"2001:db8::7");
    expect_addr("127.0.0.1","","198.51.100.1, 203.0.113.9",1,
        "::ffff:203.0.113.9");
    expect_addr("127.0.0.1",NULL,"203.0.113.99, 198.51.100.2",1,
        "::ffff:198.51.100.2");
    expect_addr("192.0.2.10","203.0.113.7","203.0.113.8",1,
        "::ffff:192.0.2.10");
    expect_addr("127.0.0.1","garbage","198.51.100.5",1,
        "::ffff:198.51.100.5");
    expect_addr("127.0.0.1","[2001:db8::9]",NULL,1,"2001:db8::9");
    expect_addr("127.0.0.1","[2001:db8::9]junk","198.51.100.5",1,
        "::ffff:198.51.100.5");
    expect_addr("127.0.0.1","not-an-ip","also-bad",1,"::ffff:127.0.0.1");
    {
        DirectorClientAddr got;
        assert(!director_client_addr_parse(NULL,NULL,NULL,1,&got));
        assert(!director_client_addr_parse("bad","1.2.3.4",NULL,1,&got));
    }
    printf("quota address    ok\n");
}
static DirectorClientAddr addr4(const char *text) {
    DirectorClientAddr addr;
    struct in_addr v4;
    assert(inet_pton(AF_INET,text,&v4)==1);
    memset(&addr,0,sizeof(addr));
    addr.addr[10]=0xff;
    addr.addr[11]=0xff;
    memcpy(addr.addr+12,&v4,sizeof(v4));
    return addr;
}
static DirectorClientAddr addr6(const char *text) {
    DirectorClientAddr addr;
    struct in6_addr v6;
    assert(inet_pton(AF_INET6,text,&v6)==1);
    memcpy(addr.addr,&v6,sizeof(v6));
    return addr;
}
static void check_prefix(void) {
    DirectorClientAddr a=addr4("203.0.113.7");
    DirectorClientAddr p=addr4("203.0.113.0");
    DirectorClientAddr c=addr4("203.0.114.7");
    DirectorClientAddr pc=addr4("203.0.114.0");
    DirectorClientAddr a6=addr6("2001:db8:ab00:1200::1");
    DirectorClientAddr p6=addr6("2001:db8:ab00:1200::");
    DirectorClientAddr c6=addr6("2001:db8:ab00:1300::1");
    DirectorClientAddr pc6=addr6("2001:db8:ab00:1300::");
    uint8_t prefix[16];
    director_client_prefix(&a,prefix);
    assert(!memcmp(prefix,p.addr,sizeof(prefix)));
    director_client_prefix(&c,prefix);
    assert(!memcmp(prefix,pc.addr,sizeof(prefix)));
    director_client_prefix(&a6,prefix);
    assert(!memcmp(prefix,p6.addr,sizeof(prefix)));
    director_client_prefix(&c6,prefix);
    assert(!memcmp(prefix,pc6.addr,sizeof(prefix)));
    printf("quota prefix     ok\n");
}
static void check_quota(void) {
    DirectorClientAddr a=addr4("203.0.113.7");
    DirectorClientAddr b=addr4("203.0.113.99");
    DirectorClientAddr c=addr4("203.0.114.7");
    DirectorClientAddr v6a=addr6("2001:db8:ab00:1200::1");
    DirectorClientAddr v6b=addr6("2001:db8:ab00:12ff::2");
    DirectorClientAddr v6c=addr6("2001:db8:ab00:1300::1");
    uint64_t now=1000000;
    int i;
    director_quota_reset();
    for (i=0;i<30;i++)
        assert(director_quota_take(&a,DIRECTOR_QUOTA_POW,now));
    assert(!director_quota_take(&a,DIRECTOR_QUOTA_POW,now));
    now+=2000000;
    assert(director_quota_take(&a,DIRECTOR_QUOTA_POW,now));
    assert(!director_quota_take(&a,DIRECTOR_QUOTA_POW,now));
    /* The /24 shares the bucket. */
    assert(!director_quota_take(&b,DIRECTOR_QUOTA_POW,now));
    assert(director_quota_take(&c,DIRECTOR_QUOTA_POW,now));
    /* Creation: five immediately, then one per 4.8 h. */
    now=5000000;
    for (i=0;i<5;i++)
        assert(director_quota_take(&a,DIRECTOR_QUOTA_ROOM_CREATE,now));
    assert(!director_quota_take(&a,DIRECTOR_QUOTA_ROOM_CREATE,now));
    assert(!director_quota_take(&b,DIRECTOR_QUOTA_ROOM_CREATE,now));
    assert(director_quota_take(&c,DIRECTOR_QUOTA_ROOM_CREATE,now));
    now+=17280ULL*1000000ULL;
    assert(director_quota_take(&a,DIRECTOR_QUOTA_ROOM_CREATE,now));
    /* IPv6 aggregates at /56. */
    for (i=0;i<5;i++)
        assert(director_quota_take(&v6a,DIRECTOR_QUOTA_ROOM_CREATE,now));
    assert(!director_quota_take(&v6b,DIRECTOR_QUOTA_ROOM_CREATE,now));
    assert(director_quota_take(&v6c,DIRECTOR_QUOTA_ROOM_CREATE,now));
    /* Join-code lookups: five immediately, then one per 12 s. */
    for (i=0;i<5;i++)
        assert(director_quota_take(&a,DIRECTOR_QUOTA_CODE_LOOKUP,now));
    assert(!director_quota_take(&a,DIRECTOR_QUOTA_CODE_LOOKUP,now));
    assert(!director_quota_take(&b,DIRECTOR_QUOTA_CODE_LOOKUP,now));
    now+=12ULL*1000000ULL;
    assert(director_quota_take(&a,DIRECTOR_QUOTA_CODE_LOOKUP,now));
    /* The bounded table evicts rather than failing. */
    for (i=0;i<400;i++) {
        char text[32];
        snprintf(text,sizeof(text),"198.%u.%u.1",i/250,(i%250)+1);
        {
            DirectorClientAddr many=addr4(text);
            (void)director_quota_take(&many,DIRECTOR_QUOTA_POW,
                now+(uint64_t)i*1000);
        }
    }
    assert(director_quota_take(&a,DIRECTOR_QUOTA_POW,now+1000000));
    printf("quota buckets    ok\n");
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
    assert(0 && "director TCP listener");
}
static int http_request(int port, const char *method, const char *path,
    const char *header_name, const char *header_value, const char *body,
    char *out, size_t cap, int *status) {
    int fd=socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in addr;
    char req[2048];
    struct timeval timeout={5,0};
    size_t used=0, body_start=0, body_len=0;
    int have_headers=0;
    ssize_t got;
    int n;
    assert(fd>=0);
    (void)setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons((uint16_t)port);
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    assert(connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0);
    n=snprintf(req,sizeof(req),"%s %s HTTP/1.0\r\n"
        "Host: 127.0.0.1\r\nConnection: close\r\n"
        "%s%s%s%sContent-Length: %zu\r\n\r\n%s",
        method,path,
        header_name && header_value?header_name:"",
        header_name && header_value?": ":"",
        header_name && header_value?header_value:"",
        header_name && header_value?"\r\n":"",
        body?strlen(body):0,body?body:"");
    assert(n>0 && (size_t)n<sizeof(req));
    assert(write(fd,req,(size_t)n)==n);
    for (;;) {
        char chunk[1024];
        got=read(fd,chunk,sizeof(chunk));
        if (got<0) {
            if (errno==EINTR) continue;
            break;
        }
        if (!got) break;
        if (used+(size_t)got<cap) {
            memcpy(out+used,chunk,(size_t)got);
            used+=(size_t)got;
        }
        out[used<cap?used:cap-1]=0;
        if (!have_headers) {
            char *sep=strstr(out,"\r\n\r\n");
            if (sep) {
                const char *length=strstr(out,"content-length:");
                have_headers=1;
                body_start=(size_t)(sep+4-out);
                if (length)
                    body_len=(size_t)strtoul(length+15,NULL,10);
            }
        }
        if (have_headers && used>=body_start+body_len) break;
    }
    close(fd);
    out[used<cap?used:cap-1]=0;
    *status=0;
    if (sscanf(out,"HTTP/1.%*d %d",status)!=1) *status=0;
    return used>0;
}
static int http_get(int port, const char *path, const char *header_name,
    const char *header_value, char *out, size_t cap, int *status) {
    return http_request(port,"GET",path,header_name,header_value,NULL,
        out,cap,status);
}
static int http_post(int port, const char *path, const char *header_name,
    const char *header_value, const char *body, char *out, size_t cap,
    int *status) {
    return http_request(port,"POST",path,header_name,header_value,body,
        out,cap,status);
}
static int http_pow(int port, const char *header_name,
    const char *header_value, char *out, size_t cap, int *status) {
    return http_get(port,"/v1/pow",header_name,header_value,out,cap,status);
}
static pid_t start_director(const char *binary, int port, int trust_proxy) {
    char addr[64];
    pid_t pid;
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        if (trust_proxy)
            execl(binary,binary,"--listen",addr,"--no-admin-socket",
                "--trust-proxy",(char *)NULL);
        else
            execl(binary,binary,"--listen",addr,"--no-admin-socket",
                (char *)NULL);
        _exit(127);
    }
    wait_tcp(port);
    return pid;
}
static pid_t start_director_state(const char *binary, int port,
    const char *state_dir) {
    char addr[64];
    pid_t pid;
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        execl(binary,binary,"--listen",addr,"--no-admin-socket",
            "--trust-proxy","--state-dir",state_dir,(char *)NULL);
        _exit(127);
    }
    wait_tcp(port);
    return pid;
}
static int leading_zero_bits(const uint8_t hash[32], unsigned bits) {
    unsigned zero=0, i;
    for (i=0;i<32;i++) {
        uint8_t v=hash[i];
        if (!v) {
            zero+=8;
            if (zero>=bits) return 1;
            continue;
        }
        while (!(v&0x80)) {
            zero++;
            v<<=1;
            if (zero>=bits) return 1;
        }
        break;
    }
    return zero>=bits;
}
static int create_room(int port, const char *client_ip, const char *token,
    char *out, size_t cap, int *status) {
    char powbuf[4096], body[1024], opk_b64[64];
    uint8_t salt[16], opk[32], sk[64], seed[32], hash[32], msg[56];
    const cJSON *salt_item, *bits_item;
    cJSON *challenge=NULL, *request=NULL, *pow=NULL;
    char *text=NULL;
    size_t salt_len=0;
    unsigned bits, k;
    uint64_t nonce, limit;
    int ok=0;
    assert(http_get(port,"/v1/pow","X-ClientIP",client_ip,powbuf,
        sizeof(powbuf),status));
    assert(*status==200);
    {
        char *sep=strstr(powbuf,"\r\n\r\n");
        assert(sep);
        challenge=cJSON_Parse(sep+4);
    }
    assert(challenge);
    salt_item=cJSON_GetObjectItemCaseSensitive(challenge,"salt");
    bits_item=cJSON_GetObjectItemCaseSensitive(challenge,"bits");
    assert(cJSON_IsString(salt_item) && cJSON_IsNumber(bits_item));
    assert(cp_b64_decode(salt_item->valuestring,salt,sizeof(salt),
        &salt_len) && salt_len==sizeof(salt));
    bits=(unsigned)bits_item->valuedouble;
    assert(bits>=16 && bits<=20);
    randombytes_buf(seed,sizeof(seed));
    assert(crypto_sign_seed_keypair(opk,sk,seed)==0);
    assert(cp_b64_encode(opk,sizeof(opk),opk_b64,sizeof(opk_b64))>0);
    limit=(1ULL<<bits)*32;
    for (nonce=0;nonce<limit;nonce++) {
        memcpy(msg,salt,sizeof(salt));
        for (k=0;k<8;k++) msg[16+k]=(uint8_t)(nonce>>(56-8*k));
        memcpy(msg+24,opk,sizeof(opk));
        crypto_hash_sha256(hash,msg,sizeof(msg));
        if (leading_zero_bits(hash,bits)) break;
    }
    assert(nonce<limit);
    request=cJSON_CreateObject();
    pow=cJSON_CreateObject();
    assert(request && pow);
    assert(cJSON_AddStringToObject(request,"opk",opk_b64));
    if (token) assert(cJSON_AddStringToObject(request,"token",token));
    assert(cJSON_AddStringToObject(pow,"salt",salt_item->valuestring));
    assert(cJSON_AddNumberToObject(pow,"nonce",(double)nonce));
    assert(cJSON_AddItemToObject(request,"pow",pow));
    pow=NULL;
    text=cJSON_PrintUnformatted(request);
    assert(text);
    snprintf(body,sizeof(body),"%s",text);
    free(text);
    cJSON_Delete(request);
    cJSON_Delete(challenge);
    ok=http_post(port,"/v1/rooms","X-ClientIP",client_ip,body,out,cap,
        status);
    sodium_memzero(seed,sizeof(seed));
    sodium_memzero(sk,sizeof(sk));
    return ok;
}
static void make_v4_prefix(const char *text, uint8_t prefix[16]) {
    struct in_addr v4;
    assert(inet_pton(AF_INET,text,&v4)==1);
    memset(prefix,0,sizeof(uint8_t)*16);
    prefix[10]=0xff;
    prefix[11]=0xff;
    memcpy(prefix+12,&v4,sizeof(v4));
}
static void seed_prefix_rooms(const char *dir, const uint8_t prefix[16],
    char ids[20][27]) {
    uint8_t raw[16];
    unsigned i;
    assert(director_store_set_dir(dir));
    for (i=0;i<20;i++) {
        DirectorRoom *room;
        memset(raw,0,sizeof(raw));
        raw[0]=0xb1;
        raw[1]=(uint8_t)i;
        assert(cp_b32_encode(raw,sizeof(raw),ids[i],sizeof(ids[i]))==26);
        room=director_room_create(ids[i],NULL,1000000u+i);
        assert(room);
        memcpy(room->creator_prefix,prefix,sizeof(room->creator_prefix));
        room->has_creator=1;
        assert(director_store_save(room));
    }
}
static void cleanup_prefix_dir(const char *dir, char ids[20][27]) {
    unsigned i;
    DIR *d;
    struct dirent *entry;
    for (i=0;i<20;i++) {
        DirectorRoom *room=director_room_find(ids[i]);
        if (room) director_room_destroy(room);
        director_store_drop(ids[i]);
    }
    d=opendir(dir);
    if (d) {
        while ((entry=readdir(d))!=NULL) {
            char path[1200];
            if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,".."))
                continue;
            snprintf(path,sizeof(path),"%s/%s",dir,entry->d_name);
            unlink(path);
        }
        closedir(d);
    }
    rmdir(dir);
}
static void check_prefix_cap_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char template[]="/tmp/tompouce-prefix-live-XXXXXX";
    char *dir=mkdtemp(template);
    char ids[20][27], out[4096];
    uint8_t prefix_a[16], prefix_b[16];
    int port, status=0;
    pid_t pid;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota prefix live skipped (no director binary)\n");
        return;
    }
    assert(dir);
    make_v4_prefix("203.0.113.0",prefix_a);
    make_v4_prefix("203.0.114.0",prefix_b);
    seed_prefix_rooms(dir,prefix_a,ids);
    port=free_port(17971);
    assert(port>0);
    pid=start_director_state(binary,port,dir);
    assert(create_room(port,"203.0.113.7",NULL,out,sizeof(out),&status));
    assert(status==429 && strstr(out,"quota"));
    printf("quota prefix reject ok\n");
    assert(create_room(port,"203.0.114.7",NULL,out,sizeof(out),&status));
    assert(status==200);
    printf("quota prefix allow ok\n");
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    cleanup_prefix_dir(dir,ids);
    printf("quota prefix live ok\n");
}
static pid_t start_director_config_flags(const char *binary, int port,
    const char *config_path, const char *log_path, int trust_proxy) {
    char addr[64];
    pid_t pid;
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        if (log_path) {
            int fd=open(log_path,O_WRONLY|O_CREAT|O_TRUNC,0600);
            if (fd>=0) {
                dup2(fd,STDERR_FILENO);
                if (fd!=STDERR_FILENO) close(fd);
            }
        }
        if (trust_proxy)
            execl(binary,binary,"--listen",addr,"--no-admin-socket","--no-syslog",
                "--trust-proxy","--config",config_path,(char *)NULL);
        else
            execl(binary,binary,"--listen",addr,"--no-admin-socket","--no-syslog",
                "--config",config_path,(char *)NULL);
        _exit(127);
    }
    wait_tcp(port);
    return pid;
}
static pid_t start_director_config(const char *binary, int port,
    const char *config_path) {
    return start_director_config_flags(binary,port,config_path,NULL,0);
}
static void check_closed_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char path[]="/tmp/tompouce-closed-XXXXXX";
    char out[4096];
    int fd, port, status=0;
    pid_t pid;
    static const char config[]=
        "room_creation = closed\nstore_total_bytes = 0\n";
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota closed live skipped (no director binary)\n");
        return;
    }
    fd=mkstemp(path);
    assert(fd>=0);
    assert(write(fd,config,sizeof(config)-1)==(ssize_t)(sizeof(config)-1));
    close(fd);
    port=free_port(17971);
    assert(port>0);
    pid=start_director_config(binary,port,path);
    assert(http_get(port,"/v1/pow","X-ClientIP","203.0.113.7",out,
        sizeof(out),&status));
    assert(status==403 && strstr(out,"closed"));
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    assert(unlink(path)==0);
    printf("quota closed live ok\n");
}
static int text_occurrences(const char *path, const char *needle) {
    FILE *file=fopen(path,"r");
    char buf[16384];
    size_t got;
    char *at;
    int count=0;
    if (!file) return 0;
    got=fread(buf,1,sizeof(buf)-1,file);
    fclose(file);
    buf[got]=0;
    for (at=buf;(at=strstr(at,needle))!=NULL;at+=strlen(needle)) count++;
    return count;
}
static void wait_text_occurrences(const char *path, const char *needle,
    int want, int timeout_ms) {
    int waited=0;
    while (waited<timeout_ms) {
        if (text_occurrences(path,needle)>=want) return;
        usleep(50000);
        waited+=50;
    }
    fprintf(stderr,"reload log missing: %s\n",needle);
    assert(0);
}
static void rewrite_text(const char *path, const char *text) {
    FILE *file=fopen(path,"w");
    size_t len=strlen(text);
    assert(file);
    assert(fwrite(text,1,len,file)==len);
    assert(fclose(file)==0);
}
static void check_reload_live(void) {
    static const char token_a[]=
        "00112233445566778899aabbccddeeff"
        "00112233445566778899aabbccddeeff";
    static const char token_b[]=
        "ffeeddccbbaa99887766554433221100"
        "ffeeddccbbaa99887766554433221100";
    static const char token_c[]=
        "0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef";
    static const char token_d[]=
        "fedcba9876543210fedcba9876543210"
        "fedcba9876543210fedcba9876543210";
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char config_path[]="/tmp/tompouce-reload-XXXXXX";
    char token_path[]="/tmp/tompouce-reload-token-XXXXXX";
    char log_path[]="/tmp/tompouce-reload-log-XXXXXX";
    char config[1600], tokens[256], out[4096];
    int config_fd, token_fd, log_fd, port, status=0;
    pid_t pid;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota reload live skipped (no director binary)\n");
        return;
    }
    config_fd=mkstemp(config_path);
    token_fd=mkstemp(token_path);
    log_fd=mkstemp(log_path);
    assert(config_fd>=0 && token_fd>=0 && log_fd>=0);
    close(config_fd);
    close(token_fd);
    close(log_fd);
#if defined(__OpenBSD__)
    snprintf(config,sizeof(config),
        "room_creation = closed\nstore_total_bytes = 0\n"
        "creation_tokens_file = %s\n",token_path);
    rewrite_text(config_path,config);
#else
    rewrite_text(config_path,
        "room_creation = closed\nstore_total_bytes = 0\n");
#endif
    port=free_port(17974);
    assert(port>0);
    pid=start_director_config_flags(binary,port,config_path,log_path,1);
    assert(http_get(port,"/v1/pow","X-ClientIP","203.0.113.7",out,
        sizeof(out),&status));
    assert(status==403 && strstr(out,"closed"));

    rewrite_text(config_path,
        "room_creation = open-pow\nstore_total_bytes = 1048576\n"
        "max_connections = 64\nmax_queued_bytes = 65536\n");
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,
        "config reloaded room_creation=open-pow "
        "store_total_bytes=1048576 tokens=0 "
        "max_connections=64 max_queued_bytes=65536",1,5000);
    assert(create_room(port,"203.0.114.7",NULL,out,sizeof(out),&status));
    assert(status==200);

    snprintf(tokens,sizeof(tokens),"%s\n%s\n%s\n",token_a,token_b,token_c);
    rewrite_text(token_path,tokens);
    snprintf(config,sizeof(config),
        "room_creation = invite-only\n"
        "creation_tokens_file = %s\n"
        "store_total_bytes = 2097152\n",token_path);
    rewrite_text(config_path,config);
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,
        "config reloaded room_creation=invite-only "
        "store_total_bytes=2097152 tokens=3",1,5000);
    assert(create_room(port,"203.0.115.7",NULL,out,sizeof(out),&status));
    assert(status==403 && strstr(out,"invite_required"));
    assert(create_room(port,"203.0.116.7",token_a,out,sizeof(out),&status));
    assert(status==200 && strstr(out,"room"));
    assert(create_room(port,"203.0.117.7",token_a,out,sizeof(out),&status));
    assert(status==403 && strstr(out,"invite_required"));

#if defined(__OpenBSD__)
    {
        char other_path[]="/tmp/tompouce-reload-other-XXXXXX";
        char denied[256];
        int fd=mkstemp(other_path);
        assert(fd>=0);
        close(fd);
        rewrite_text(other_path,token_d);
        snprintf(config,sizeof(config),
            "room_creation = invite-only\ncreation_tokens_file = %s\n",
            other_path);
        rewrite_text(config_path,config);
        kill(pid,SIGHUP);
        wait_text_occurrences(log_path,
            "changing creation_tokens_file requires a restart",1,5000);
        /* Keep the configured name but point it at an unlisted file.
           The process must retain its old tokens after the denied open. */
        assert(unlink(token_path)==0);
        assert(symlink(other_path,token_path)==0);
        snprintf(config,sizeof(config),
            "room_creation = invite-only\ncreation_tokens_file = %s\n",
            token_path);
        rewrite_text(config_path,config);
        kill(pid,SIGHUP);
        snprintf(denied,sizeof(denied),"config reload rejected: %s: %s",
            token_path,strerror(ENOENT));
        wait_text_occurrences(log_path,denied,1,5000);
        assert(create_room(port,"203.0.123.7",token_d,out,sizeof(out),&status));
        assert(status==403 && strstr(out,"invite_required"));
        assert(unlink(token_path)==0);
        assert(unlink(other_path)==0);
    }
#endif
    rewrite_text(config_path,"unknown_key = 1\n");
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,"unknown key",1,5000);
    assert(create_room(port,"203.0.118.7",token_b,out,sizeof(out),&status));
    assert(status==200 && strstr(out,"room"));

    rewrite_text(token_path,"zz\n");
    snprintf(config,sizeof(config),
        "room_creation = invite-only\n"
        "creation_tokens_file = %s\n"
        "store_total_bytes = 2097152\n",token_path);
    rewrite_text(config_path,config);
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,"token must be 64 hex",1,5000);
    assert(create_room(port,"203.0.119.7",token_c,out,sizeof(out),&status));
    assert(status==200 && strstr(out,"room"));

    rewrite_text(token_path,token_d);
    snprintf(config,sizeof(config),
        "room_creation = invite-only\n"
        "creation_tokens_file = %s\n"
        "store_total_bytes = 3145728\n",token_path);
    rewrite_text(config_path,config);
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,
        "config reloaded room_creation=invite-only "
        "store_total_bytes=3145728 tokens=1",1,5000);
    assert(create_room(port,"203.0.120.7",token_a,out,sizeof(out),&status));
    assert(status==403 && strstr(out,"invite_required"));
    assert(create_room(port,"203.0.121.7",token_d,out,sizeof(out),&status));
    assert(status==200 && strstr(out,"room"));

    rewrite_text(config_path,
        "room_creation = closed\nstore_total_bytes = 0\n");
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,
        "config reloaded room_creation=closed store_total_bytes=0",1,5000);
    assert(http_get(port,"/v1/pow","X-ClientIP","203.0.122.7",out,
        sizeof(out),&status));
    assert(status==403 && strstr(out,"closed"));

    kill(pid,SIGTERM);
    assert(waitpid(pid,&status,0)==pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
    assert(unlink(config_path)==0);
    assert(unlink(token_path)==0);
    assert(unlink(log_path)==0);
    printf("quota reload live ok\n");
}
static pid_t start_director_config_override(const char *binary, int port,
    const char *config_path, const char *log_path) {
    char addr[64];
    pid_t pid;
    snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
    pid=fork();
    assert(pid>=0);
    if (pid==0) {
        int fd=open(log_path,O_WRONLY|O_CREAT|O_TRUNC,0600);
        if (fd>=0) {
            dup2(fd,STDERR_FILENO);
            if (fd!=STDERR_FILENO) close(fd);
        }
        execl(binary,binary,"--listen",addr,"--no-admin-socket","--no-syslog",
            "--trust-proxy","--config",config_path,
            "--room-creation","open-pow",
            "--store-total-bytes","777",
            "--max-connections","32",
            "--max-queued-bytes","32768",(char *)NULL);
        _exit(127);
    }
    wait_tcp(port);
    return pid;
}
static void check_reload_override_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char config_path[]="/tmp/tompouce-reload-cli-XXXXXX";
    char log_path[]="/tmp/tompouce-reload-cli-log-XXXXXX";
    char out[4096];
    int config_fd, log_fd, port, status=0;
    pid_t pid;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota reload cli skipped (no director binary)\n");
        return;
    }
    config_fd=mkstemp(config_path);
    log_fd=mkstemp(log_path);
    assert(config_fd>=0 && log_fd>=0);
    close(config_fd);
    close(log_fd);
    rewrite_text(config_path,
        "room_creation = closed\nstore_total_bytes = 0\n");
    port=free_port(17975);
    assert(port>0);
    pid=start_director_config_override(binary,port,config_path,log_path);
    assert(http_get(port,"/v1/pow","X-ClientIP","203.0.123.7",out,
        sizeof(out),&status));
    assert(status==200);
    rewrite_text(config_path,
        "room_creation = closed\nstore_total_bytes = 0\n");
    kill(pid,SIGHUP);
    wait_text_occurrences(log_path,
        "config reloaded room_creation=open-pow store_total_bytes=777 "
        "tokens=0 max_connections=32 max_queued_bytes=32768",1,5000);
    assert(http_get(port,"/v1/pow","X-ClientIP","203.0.124.7",out,
        sizeof(out),&status));
    assert(status==200);
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    assert(unlink(config_path)==0);
    assert(unlink(log_path)==0);
    printf("quota reload cli ok\n");
}
static void check_code_rate_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char config_path[]="/tmp/tompouce-codes-XXXXXX";
    char out[4096], decoy[4096]="";
    int fd, port, status=0, i;
    pid_t pid;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota codes live skipped (no director binary)\n");
        return;
    }
    fd=mkstemp(config_path);
    assert(fd>=0);
    close(fd);
    rewrite_text(config_path,
        "room_creation = open-pow\nstore_total_bytes = 0\n");
    port=free_port(17978);
    assert(port>0);
    pid=start_director_config_flags(binary,port,config_path,NULL,1);
    for (i=0;i<5;i++) {
        assert(http_get(port,"/v1/codes/K7QF-92XM-PD4T","X-ClientIP",
            "203.0.125.7",out,sizeof(out),&status));
        assert(status==200 && strstr(out,"\"kdf\"") && strstr(out,"\"w\"") &&
            !strstr(out,"\"room\""));
        const char *body=strstr(out,"\r\n\r\n");
        assert(body);
        if (!i) snprintf(decoy,sizeof(decoy),"%s",body);
        else assert(!strcmp(body,decoy));
    }
    assert(http_get(port,"/v1/codes/K7QF-92XM-PD4T","X-ClientIP",
        "203.0.125.7",out,sizeof(out),&status));
    assert(status==429);
    /* Another /24 has its own bucket. */
    assert(http_get(port,"/v1/codes/K7QF-92XM-PD4T","X-ClientIP",
        "203.0.126.7",out,sizeof(out),&status));
    assert(status==200);
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    pid=start_director_config_flags(binary,port,config_path,NULL,0);
    for (i=0;i<6;i++) {
        assert(http_get(port,"/v1/codes/K7QF-92XM-PD4T","X-ClientIP",
            i<5?"203.0.125.7":"203.0.126.7",out,sizeof(out),&status));
        assert(status==(i<5?200:429));
    }
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    assert(unlink(config_path)==0);
    printf("quota codes live ok\n");
}
static void check_invite_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char token_path[]="/tmp/tompouce-token-XXXXXX";
    char config_path[]="/tmp/tompouce-invite-XXXXXX";
    char config_text[1400], out[4096];
    static const char token[]=
        "00112233445566778899aabbccddeeff"
        "00112233445566778899aabbccddeeff";
    int token_fd, config_fd, port, status=0;
    pid_t pid;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota invite live skipped (no director binary)\n");
        return;
    }
    token_fd=mkstemp(token_path);
    config_fd=mkstemp(config_path);
    assert(token_fd>=0 && config_fd>=0);
    assert(write(token_fd,token,sizeof(token)-1)==
        (ssize_t)(sizeof(token)-1));
    assert(write(token_fd,"\n",1)==1);
    close(token_fd);
    snprintf(config_text,sizeof(config_text),
        "room_creation = invite-only\n"
        "creation_tokens_file = %s\n"
        "store_total_bytes = 0\n",token_path);
    assert(write(config_fd,config_text,strlen(config_text))==
        (ssize_t)strlen(config_text));
    close(config_fd);
    port=free_port(17972);
    assert(port>0);
    pid=start_director_config(binary,port,config_path);
    assert(create_room(port,"203.0.113.7",NULL,out,sizeof(out),&status));
    assert(status==403 && strstr(out,"invite_required"));
    printf("quota invite missing ok\n");
    assert(create_room(port,"203.0.113.7",token,out,sizeof(out),&status));
    assert(status==200 && strstr(out,"room"));
    printf("quota invite accept ok\n");
    assert(create_room(port,"203.0.113.7",token,out,sizeof(out),&status));
    assert(status==403 && strstr(out,"invite_required"));
    printf("quota invite reuse ok\n");
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    assert(unlink(token_path)==0);
    assert(unlink(config_path)==0);
    printf("quota invite live ok\n");
}
static void check_live(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char out[4096];
    int port, status=0, i;
    pid_t pid;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        printf("quota live       skipped (no director binary)\n");
        return;
    }
    port=free_port(17951);
    assert(port>0);
    pid=start_director(binary,port,1);
    assert(http_get(port,"/v1/owner-challenge","X-ClientIP","203.0.113.7",
        out,sizeof(out),&status));
    assert(status==403);
    for (i=0;i<30;i++) {
        assert(http_pow(port,"X-ClientIP","203.0.113.7",out,sizeof(out),
            &status));
        if (status!=200)
            fprintf(stderr,"pow i=%d status=%d out=%.200s\n",i,status,out);
        assert(status==200);
    }
    assert(http_pow(port,"X-ClientIP","203.0.113.7",out,sizeof(out),
        &status));
    assert(status==429 && strstr(out,"rate_limited"));
    assert(http_pow(port,"X-ClientIP","203.0.114.8",out,sizeof(out),
        &status));
    assert(status==200);
    /* X-Forwarded-For uses the last token; the first token names the
       exhausted /24, the last names a fresh one. */
    assert(http_pow(port,"X-Forwarded-For",
        "203.0.113.7, 203.0.117.1",out,sizeof(out),&status));
    assert(status==200);
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    /* Without --trust-proxy, proxy headers are not trusted and the
       per-prefix buckets stay off instead of throttling every client
       under loopback. */
    port=free_port(17961);
    assert(port>0);
    pid=start_director(binary,port,0);
    for (i=0;i<31;i++) {
        char ip[32];
        snprintf(ip,sizeof(ip),"203.0.113.%d",(i%200)+1);
        assert(http_pow(port,"X-ClientIP",ip,out,sizeof(out),&status));
        assert(status==200);
    }
    kill(pid,SIGTERM);
    assert(waitpid(pid,NULL,0)==pid);
    printf("quota live       ok\n");
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    check_address();
    check_prefix();
    check_quota();
    check_live();
    check_prefix_cap_live();
    check_closed_live();
    check_code_rate_live();
    check_invite_live();
    check_reload_live();
    check_reload_override_live();
    printf("director quota ok\n");
    return 0;
}
