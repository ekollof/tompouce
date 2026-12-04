/* Operator-issued single-use creation tokens for room_creation=invite-only.
   A token file is one 64-hex token per line; consumption is in-memory and
   resets with the process (operator infrastructure can rotate the file). */
#include "creation_token.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define CREATION_TOKENS_MAX 256
#define CREATION_TOKEN_FILE_MAX 65536
typedef struct {
    uint8_t bytes[32];
    int used;
} CreationToken;
static CreationToken tokens[CREATION_TOKENS_MAX];
static unsigned token_count;
static int hex_value(unsigned char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}
static int token_decode(const char *text, size_t len, uint8_t out[32]) {
    size_t i;
    if (!text || len!=64) return 0;
    for (i=0;i<32;i++) {
        int hi=hex_value((unsigned char)text[2*i]);
        int lo=hex_value((unsigned char)text[2*i+1]);
        if (hi<0 || lo<0) return 0;
        out[i]=(uint8_t)((hi<<4)|lo);
    }
    return 1;
}
static char *token_trim(char *text) {
    char *end;
    while (isspace((unsigned char)*text)) text++;
    end=text+strlen(text);
    while (end>text && isspace((unsigned char)end[-1])) *--end=0;
    return text;
}
void director_creation_tokens_reset(void) {
    sodium_memzero(tokens,sizeof(tokens));
    token_count=0;
}
unsigned director_creation_tokens_remaining(void) {
    unsigned i, n=0;
    for (i=0;i<token_count;i++) n+=(unsigned)(!tokens[i].used);
    return n;
}
int director_creation_tokens_load(const char *path, char *err, size_t errlen) {
    struct stat st;
    char *text=NULL;
    char *line;
    int fd=-1;
    size_t got=0, length;
    unsigned line_no=0;
    int ok=0;
    director_creation_tokens_reset();
    if (err && errlen>0) err[0]=0;
    if (!path || !*path) {
        if (err && errlen>0)
            snprintf(err,errlen,"creation_tokens_file is empty");
        return 0;
    }
    fd=open(path,O_RDONLY
#ifdef O_CLOEXEC
        |O_CLOEXEC
#endif
        );
    if (fd<0) {
        if (err && errlen>0)
            snprintf(err,errlen,"%s: %s",path,strerror(errno));
        return 0;
    }
    if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_size<0 ||
        (uint64_t)st.st_size>CREATION_TOKEN_FILE_MAX) {
        close(fd);
        if (err && errlen>0)
            snprintf(err,errlen,"%s: token file must be regular and <=64 KiB",
                path);
        return 0;
    }
    length=(size_t)st.st_size;
    text=malloc(length+1);
    if (!text) {
        close(fd);
        if (err && errlen>0) snprintf(err,errlen,"out of memory");
        return 0;
    }
    while (got<length) {
        ssize_t n=read(fd,text+got,length-got);
        if (n<0) {
            if (errno==EINTR) continue;
            if (err && errlen>0)
                snprintf(err,errlen,"%s: %s",path,strerror(errno));
            goto done;
        }
        if (n==0) break;
        got+=(size_t)n;
    }
    if (got!=length) {
        if (err && errlen>0)
            snprintf(err,errlen,"%s: short token file read",path);
        goto done;
    }
    text[got]=0;
    line=text;
    while (line && *line) {
        char *next=strchr(line,'\n');
        char *value;
        uint8_t decoded[32];
        unsigned i;
        if (next) *next=0;
        line_no++;
        value=token_trim(line);
        if (*value && *value!='#') {
            if (!token_decode(value,strlen(value),decoded)) {
                if (err && errlen>0)
                    snprintf(err,errlen,"%s:%u: token must be 64 hex",
                        path,line_no);
                goto done;
            }
            if (token_count>=CREATION_TOKENS_MAX) {
                if (err && errlen>0)
                    snprintf(err,errlen,"%s: too many tokens (max %u)",
                        path,CREATION_TOKENS_MAX);
                goto done;
            }
            for (i=0;i<token_count;i++)
                if (!sodium_memcmp(tokens[i].bytes,decoded,32)) {
                    if (err && errlen>0)
                        snprintf(err,errlen,"%s:%u: duplicate token",
                            path,line_no);
                    goto done;
                }
            memcpy(tokens[token_count].bytes,decoded,32);
            tokens[token_count].used=0;
            token_count++;
            sodium_memzero(decoded,sizeof(decoded));
        }
        if (!next) break;
        line=next+1;
    }
    if (token_count==0) {
        if (err && errlen>0)
            snprintf(err,errlen,"%s: no creation tokens",path);
        goto done;
    }
    ok=1;
done:
    if (fd>=0) close(fd);
    if (text) {
        sodium_memzero(text,length+1);
        free(text);
    }
    if (!ok) director_creation_tokens_reset();
    return ok;
}
int director_creation_token_consume(const char *token) {
    uint8_t decoded[32];
    unsigned i;
    if (!token || !token_decode(token,strlen(token),decoded)) return 0;
    for (i=0;i<token_count;i++) {
        if (sodium_memcmp(tokens[i].bytes,decoded,32)) continue;
        if (tokens[i].used) {
            sodium_memzero(decoded,sizeof(decoded));
            return 0;
        }
        tokens[i].used=1;
        sodium_memzero(decoded,sizeof(decoded));
        return 1;
    }
    sodium_memzero(decoded,sizeof(decoded));
    return 0;
}
