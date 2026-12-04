/* Client address resolution behind a trusted loopback proxy and the
   per-prefix PoW/room-creation buckets. The live half starts a director
   and checks 429s per X-ClientIP, plus the default-ignore behavior. */
#include "../director/client_limit.c"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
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
static int http_get(int port, const char *path, const char *header_name,
    const char *header_value, char *out, size_t cap, int *status) {
    int fd=socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in addr;
    char req[512];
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
    if (header_name && header_value)
        n=snprintf(req,sizeof(req),"GET %s HTTP/1.0\r\n"
            "Host: 127.0.0.1\r\nConnection: close\r\n"
            "%s: %s\r\n\r\n",path,header_name,header_value);
    else
        n=snprintf(req,sizeof(req),"GET %s HTTP/1.0\r\n"
            "Host: 127.0.0.1\r\nConnection: close\r\n\r\n",path);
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
    assert(http_get(port,"/v1/rooms","X-ClientIP","203.0.113.7",out,
        sizeof(out),&status));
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
    check_quota();
    check_live();
    printf("director quota ok\n");
    return 0;
}
