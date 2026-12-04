/* Director event log redaction. Room ids, member ids, roles and counters
   remain readable; credentials, tokens, URLs/fragments and IP literals do
   not reach stderr/syslog. */
#include "log.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
static int append(char *out, size_t cap, size_t *used, const char *text) {
    size_t n=strlen(text);
    if (*used>=cap-1) return 0;
    if (n>=cap-*used) n=cap-*used-1;
    memcpy(out+*used,text,n);
    *used+=n;
    out[*used]=0;
    return 1;
}
static int token_char(unsigned char c) {
    return isalnum(c) || c=='_' || c=='-' || c=='+' || c=='=' || c=='.';
}
static int word_boundary(const char *in, const char *p) {
    return p==in || isspace((unsigned char)p[-1]) ||
        strchr("([{,:;=\"'",p[-1])!=NULL;
}
static size_t secret_label(const char *p) {
    static const char *const labels[]={
        "key","secret","token","password","passphrase","seed","osk","isk",
        "fragment","invite","auth","bearer",NULL
    };
    unsigned i;
    for (i=0;labels[i];i++) {
        size_t n=strlen(labels[i]);
        if (!strncasecmp(p,labels[i],n) && p[n]=='=') return n+1;
    }
    return 0;
}
static size_t secret_phrase(const char *p) {
    static const char *const phrases[]={
        "owner key ","owner seed ","invite isk ","private key ",NULL
    };
    unsigned i;
    for (i=0;phrases[i];i++) {
        size_t n=strlen(phrases[i]);
        if (!strncasecmp(p,phrases[i],n)) return n;
    }
    return 0;
}
static int url_prefix(const char *p) {
    static const char *const schemes[]={
        "http://","https://","ws://","wss://","tompouce://",NULL
    };
    unsigned i;
    for (i=0;schemes[i];i++)
        if (!strncasecmp(p,schemes[i],strlen(schemes[i]))) return 1;
    return 0;
}
static size_t ipv4_len(const char *p) {
    const char *q=p;
    unsigned groups=0, digits=0;
    while (isdigit((unsigned char)*q) || *q=='.') {
        if (*q=='.') {
            if (!digits) return 0;
            groups++;
            digits=0;
        } else digits++;
        q++;
    }
    return groups==3 && digits ? (size_t)(q-p) : 0;
}
static size_t ipv6_len(const char *p) {
    const char *q=p;
    unsigned colons=0;
    while (isxdigit((unsigned char)*q) || *q==':' || *q=='.') {
        if (*q==':') colons++;
        q++;
    }
    return colons>=2 && q-p>=3 ? (size_t)(q-p) : 0;
}
size_t director_log_redact(const char *in, char *out, size_t cap) {
    const char *p;
    size_t used=0;
    if (!out || cap==0) return 0;
    out[0]=0;
    if (!in) return 0;
    if (strstr(in,"PRIVATE KEY") || strstr(in,"BEGIN OPENSSH")) {
        (void)append(out,cap,&used,"[redacted]");
        return used;
    }
    for (p=in;*p;) {
        size_t n;
        if (word_boundary(in,p) && (n=secret_label(p))!=0) {
            (void)append(out,cap,&used,"[redacted]");
            p+=n;
            while (*p && !isspace((unsigned char)*p)) p++;
            continue;
        }
        if (word_boundary(in,p) && (n=secret_phrase(p))!=0) {
            (void)append(out,cap,&used,"[redacted]");
            p+=n;
            while (*p && !isspace((unsigned char)*p)) p++;
            continue;
        }
        if (word_boundary(in,p) && url_prefix(p)) {
            (void)append(out,cap,&used,"[redacted]");
            while (*p && !isspace((unsigned char)*p)) p++;
            continue;
        }
        if (*p=='#') {
            (void)append(out,cap,&used,"[redacted]");
            while (*p && !isspace((unsigned char)*p)) p++;
            continue;
        }
        if (isdigit((unsigned char)*p) && (n=ipv4_len(p))!=0) {
            (void)append(out,cap,&used,"[redacted]");
            p+=n;
            continue;
        }
        if ((isxdigit((unsigned char)*p) || *p==':') &&
            (n=ipv6_len(p))!=0) {
            (void)append(out,cap,&used,"[redacted]");
            p+=n;
            continue;
        }
        if (token_char((unsigned char)*p)) {
            const char *start=p;
            while (token_char((unsigned char)*p)) p++;
            n=(size_t)(p-start);
            if (n>=32) {
                (void)append(out,cap,&used,"[redacted]");
            } else {
                char token[128];
                if (n>=sizeof(token)) n=sizeof(token)-1;
                memcpy(token,start,n);
                token[n]=0;
                (void)append(out,cap,&used,token);
            }
            continue;
        }
        {
            char one[2]={*p,0};
            (void)append(out,cap,&used,one);
            p++;
        }
    }
    return used;
}
void director_log(const char *fmt, ...) {
    char line[1024], clean[1024];
    va_list ap;
    if (!fmt) return;
    va_start(ap,fmt);
    vsnprintf(line,sizeof(line),fmt,ap);
    va_end(ap);
    director_log_redact(line,clean,sizeof(clean));
    fprintf(stderr,"tompouce-director: %s\n",clean);
}
