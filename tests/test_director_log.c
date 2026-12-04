/* Director event-log redaction: credentials, tokens, URLs/fragments and
   IP literals disappear; room/member ids and counters remain readable. */
#include "../director/log.c"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static void expect(const char *input, const char *want) {
    char out[2048];
    size_t n=director_log_redact(input,out,sizeof(out));
    assert(n==strlen(out));
    assert(!strcmp(out,want));
}
int main(void) {
    expect("join room=abcdefghijklmnopqrstuvwxyz member=1 role=editor",
        "join room=abcdefghijklmnopqrstuvwxyz member=1 role=editor");
    expect("token=shortsecret member=1","[redacted] member=1");
    expect("key_epoch=1","key_epoch=1");
    expect("owner key 0123456789abcdef","[redacted]");
    expect("hex 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "hex [redacted]");
    expect("blob ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-",
        "blob [redacted]");
    expect("peer 203.0.113.7","peer [redacted]");
    expect("peer 2001:db8::1","peer [redacted]");
    expect("link https://host/j/room#v=1&i=secret","link [redacted]");
    expect("invite=ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789","[redacted]");
    expect("cps=0.500000 members=2","cps=0.500000 members=2");
    expect("-----BEGIN OPENSSH PRIVATE KEY-----","[redacted]");
    {
        char out[8];
        size_t n=director_log_redact(
            "0123456789abcdef0123456789abcdef",out,sizeof(out));
        assert(n==7 && out[7]==0);
    }
    {
        char path[]="/tmp/tompouce-log-XXXXXX";
        char buf[512];
        int fd=mkstemp(path);
        int saved=dup(STDERR_FILENO);
        ssize_t got;
        assert(fd>=0 && saved>=0);
        assert(dup2(fd,STDERR_FILENO)>=0);
        director_log("token=abcdef member=1");
        fflush(stderr);
        assert(dup2(saved,STDERR_FILENO)>=0);
        close(saved);
        lseek(fd,0,SEEK_SET);
        got=read(fd,buf,sizeof(buf)-1);
        close(fd);
        assert(got>0);
        buf[got]=0;
        assert(strstr(buf,"tompouce-director: [redacted] member=1"));
        assert(!strstr(buf,"abcdef"));
        assert(unlink(path)==0);
    }
    printf("director log redaction ok\n");
    return 0;
}
