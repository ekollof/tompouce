#include "collab_transport.h"
#include "collab_lan.h"
#include "collab_link.h"
#include <curl/curl.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#define CTR_HANDSHAKE_TIMEOUT_S 10L
#define CTR_IO_TIMEOUT_S 10
#define CTR_FRAME_MAX (16u*1024u*1024u)
struct CollabTransport {
    CURL *handle;
    struct curl_slist *headers;
    uint8_t *rx;
    size_t rx_len, rx_cap;
    int rx_binary;
};
static uint64_t ctr_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;
}
static void ctr_fail(char *err, size_t errlen, const char *what) {
    if (!err || errlen==0) return;
    snprintf(err,errlen,"collab: %s",what);
    err[errlen-1]=0;
}
/* ws:// is plaintext: allow it on loopback and LAN (RFC 1918/link-local)
   addresses, or anywhere with the explicit Phase 1/1.5 opt-in
   (section 18.3). wss:// may go anywhere. */
int ctr_ws_policy_ok(const char *url, int *insecure_used, char *err,
    size_t errlen) {
    const char *auth, *end;
    char host[CL_HOST_MAX+1];
    unsigned port;
    if (insecure_used) *insecure_used=0;
    if (!url || !url[0]) {
        ctr_fail(err,errlen,"empty url");
        return 0;
    }
    if (strncmp(url,"wss://",6)==0) {
        return 1;
    }
    if (strncmp(url,"ws://",5)!=0) {
        ctr_fail(err,errlen,"collab url must start with ws:// or wss://");
        return 0;
    }
    auth=url+5;
    end=auth+strcspn(auth,"/?#");
    if (memchr(auth,'@',(size_t)(end-auth))) {
        ctr_fail(err,errlen,"plaintext collab URL cannot carry user info");
        return 0;
    }
    if (!cl_parse_authority(auth,(size_t)(end-auth),host,sizeof(host),80,&port)) {
        ctr_fail(err,errlen,"bad plaintext WebSocket authority");
        return 0;
    }
    if (!strcmp(host,"localhost") || collab_lan_host_ok(host)) return 1;
    {
        const char *flag=getenv("TOMPOUCE_COLLAB_INSECURE");
        if (flag && strcmp(flag,"1")==0) {
            if (insecure_used) *insecure_used=1;
            return 1;
        }
    }
    ctr_fail(err,errlen,"refusing plaintext ws:// to a non-LAN host (use wss://, or TOMPOUCE_COLLAB_INSECURE=1 to override)");
    return 0;
}
int ctr_websocket_supported(char *err, size_t errlen) {
    curl_version_info_data *info=curl_version_info(CURLVERSION_NOW);
    unsigned long version=0;
    int wss=0;
    const char *const *proto;
    if (!info) {
        ctr_fail(err,errlen,"no curl version info");
        return 0;
    }
    version=(unsigned long)info->version_num;
    if (version<0x080b00ul) {
        ctr_fail(err,errlen,"collab needs libcurl 8.11 or newer with WebSocket support");
        return 0;
    }
    for (proto=info->protocols; proto && *proto; proto++) {
        if (strcmp(*proto,"wss")==0) {
            wss=1;
            break;
        }
    }
    if (!wss) {
        ctr_fail(err,errlen,"collab needs libcurl with WebSocket support (wss missing)");
        return 0;
    }
    return 1;
}
CollabTransport *ctr_open(const char *url, const char *subprotocol,
    char *err, size_t errlen) {
    return ctr_open_tls(url,subprotocol,NULL,NULL,NULL,err,errlen);
}
CollabTransport *ctr_open_tls(const char *url, const char *subprotocol,
    const char *ca_file, const char *client_cert, const char *client_key,
    char *err, size_t errlen) {
    CollabTransport *ct=NULL;
    CURL *handle=NULL;
    struct curl_slist *headers=NULL;
    char header[128];
    CURLcode code;
    curl_socket_t sock=CURL_SOCKET_BAD;
    struct timeval timeout;
    if (!url || !url[0]) {
        ctr_fail(err,errlen,"empty url");
        return NULL;
    }
    if (strncmp(url,"ws://",5)!=0 && strncmp(url,"wss://",6)!=0) {
        ctr_fail(err,errlen,"collab url must start with ws:// or wss://");
        return NULL;
    }
    if (ca_file && !*ca_file) ca_file=NULL;
    if (client_cert && !*client_cert) client_cert=NULL;
    if (client_key && !*client_key) client_key=NULL;
    if ((ca_file && strnlen(ca_file,512)==512) ||
        (client_cert && strnlen(client_cert,512)==512) ||
        (client_key && strnlen(client_key,512)==512) ||
        (!!client_cert!=!!client_key)) {
        ctr_fail(err,errlen,"bad TLS CA/client certificate paths");
        return NULL;
    }
    if (strncmp(url,"ws://",5)==0 && (ca_file||client_cert||client_key)) {
        ctr_fail(err,errlen,"TLS CA/client certificates require wss://");
        return NULL;
    }
    {
        int insecure_used=0;
        if (!ctr_ws_policy_ok(url,&insecure_used,err,errlen)) return NULL;
        if (insecure_used)
            fprintf(stderr,"collab: warning: plaintext ws:// to a non-loopback host (TOMPOUCE_COLLAB_INSECURE=1)\n");
    }
    if (subprotocol && strnlen(subprotocol,65)>64) {
        ctr_fail(err,errlen,"subprotocol too long");
        return NULL;
    }
    if (!ctr_websocket_supported(err,errlen)) return NULL;
    handle=curl_easy_init();
    if (!handle) {
        ctr_fail(err,errlen,"curl init failed");
        return NULL;
    }
    if (subprotocol && subprotocol[0]) {
        snprintf(header,sizeof(header),"Sec-WebSocket-Protocol: %s",
            subprotocol);
        headers=curl_slist_append(headers,header);
        if (!headers) {
            curl_easy_cleanup(handle);
            ctr_fail(err,errlen,"header build failed");
            return NULL;
        }
    }
    ct=calloc(1,sizeof(*ct));
    if (!ct) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(handle);
        ctr_fail(err,errlen,"out of memory");
        return NULL;
    }
    ct->handle=handle;
    ct->headers=headers;
    curl_easy_setopt(handle,CURLOPT_URL,url);
    curl_easy_setopt(handle,CURLOPT_CONNECT_ONLY,2L);
    curl_easy_setopt(handle,CURLOPT_HTTPHEADER,headers);
    curl_easy_setopt(handle,CURLOPT_TIMEOUT,CTR_HANDSHAKE_TIMEOUT_S);
    /* RFC 6555: race IPv6 and IPv4 connection attempts instead of
       serializing them behind a failed first family. */
    curl_easy_setopt(handle,CURLOPT_HAPPY_EYEBALLS_TIMEOUT_MS,200L);
    curl_easy_setopt(handle,CURLOPT_FOLLOWLOCATION,0L);
    if (strncmp(url,"ws://",5)==0)
        curl_easy_setopt(handle,CURLOPT_PROXY,"");
    if (strncmp(url,"wss://",6)==0) {
        /* T10: never trade transport identity for convenience. A private
           CA adds trust; it does not replace chain or hostname checks. */
        curl_easy_setopt(handle,CURLOPT_SSL_VERIFYPEER,1L);
        curl_easy_setopt(handle,CURLOPT_SSL_VERIFYHOST,2L);
        if (ca_file) curl_easy_setopt(handle,CURLOPT_CAINFO,ca_file);
        if (client_cert) {
            curl_easy_setopt(handle,CURLOPT_SSLCERT,client_cert);
            curl_easy_setopt(handle,CURLOPT_SSLKEY,client_key);
        }
    }
    code=curl_easy_perform(handle);
    if (code!=CURLE_OK) {
        ctr_fail(err,errlen,curl_easy_strerror(code));
        ctr_close(ct);
        return NULL;
    }
    curl_easy_setopt(handle,CURLOPT_TIMEOUT,0L);
    /* libcurl may already hold complete frames that poll() cannot see.
       Read before waiting for socket readiness. */
    if (curl_easy_getinfo(handle,CURLINFO_ACTIVESOCKET,&sock)!=CURLE_OK ||
        sock==CURL_SOCKET_BAD) {
        ctr_fail(err,errlen,"no active socket after handshake");
        ctr_close(ct);
        return NULL;
    }
    timeout.tv_sec=CTR_IO_TIMEOUT_S;
    timeout.tv_usec=0;
    setsockopt(sock,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    setsockopt(sock,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    return ct;
}
static int ctr_send_all(CollabTransport *ct, const char *data, size_t len,
    int binary) {
    size_t sent=0;
    if (!ct || (!data && len>0)) return 0;
    while (sent<len) {
        size_t chunk=0;
        CURLcode code=curl_ws_send(ct->handle,data+sent,len-sent,&chunk,0,
            binary?CURLWS_BINARY:CURLWS_TEXT);
        if (code!=CURLE_OK || chunk==0) return 0;
        sent+=chunk;
    }
    return 1;
}
int ctr_send_text(CollabTransport *ct, const char *text, size_t len) {
    if (!ct || !text) return 0;
    if (len==0) len=strlen(text);
    if (len>CTR_FRAME_MAX) return 0;
    return ctr_send_all(ct,text,len,0);
}
int ctr_send_binary(CollabTransport *ct, const uint8_t *data, size_t len) {
    if (!ct || !data || len==0 || len>CTR_FRAME_MAX) return 0;
    return ctr_send_all(ct,(const char *)data,len,1);
}
static int ctr_wait(CollabTransport *ct, int timeout_ms) {
    curl_socket_t sock=CURL_SOCKET_BAD;
    struct pollfd fd;
    int ready;
    if (curl_easy_getinfo(ct->handle,CURLINFO_ACTIVESOCKET,&sock)!=CURLE_OK)
        return -1;
    if (sock==CURL_SOCKET_BAD) return -1;
    fd.fd=sock;
    fd.events=POLLIN;
    fd.revents=0;
    ready=poll(&fd,1,timeout_ms);
    if (ready<0) return errno==EINTR?0:-1;
    if (fd.revents&(POLLIN|POLLHUP)) return 1;
    return fd.revents&(POLLERR|POLLNVAL)?-1:0;
}
int ctr_recv(CollabTransport *ct, int *is_binary, uint8_t **out,
    size_t *outlen, int timeout_ms) {
    uint64_t deadline;
    if (!ct || !is_binary || !out || !outlen) return 0;
    if (timeout_ms<0) timeout_ms=CTR_IO_TIMEOUT_S*1000;
    deadline=ctr_now_ms()+(uint64_t)(unsigned)timeout_ms;
    for (;;) {
        char chunk[16384];
        size_t got=0;
        const struct curl_ws_frame *meta=NULL;
        CURLcode code=curl_ws_recv(ct->handle,chunk,sizeof(chunk),&got,&meta);
        if (code==CURLE_AGAIN) {
            uint64_t now=ctr_now_ms(), left;
            if (now>=deadline) return 0;
            left=deadline-now;
            if (ctr_wait(ct,left>60000?60000:(int)left)<0) break;
            continue;
        }
        if (code!=CURLE_OK || !meta || (meta->flags&CURLWS_CLOSE)) break;
        if (meta->flags&(CURLWS_PING|CURLWS_PONG)) continue;
        if (meta->flags&CURLWS_BINARY) ct->rx_binary=1;
        if (got>CTR_FRAME_MAX-ct->rx_len) break;
        if (!ct->rx || ct->rx_len+got>ct->rx_cap) {
            uint8_t *grown;
            size_t next=ct->rx_cap?ct->rx_cap:1024;
            while (next<ct->rx_len+got) next*=2;
            grown=realloc(ct->rx,next+1);
            if (!grown) break;
            ct->rx=grown;
            ct->rx_cap=next;
        }
        memcpy(ct->rx+ct->rx_len,chunk,got);
        ct->rx_len+=got;
        /* libcurl splits oversized frames across calls without the CONT
           bit; bytesleft counts the remainder, so a complete frame needs
           both unset. */
        if (!(meta->flags&CURLWS_CONT) && meta->bytesleft==0) {
            ct->rx[ct->rx_len]=0;
            *is_binary=ct->rx_binary;
            *out=ct->rx;
            *outlen=ct->rx_len;
            ct->rx=NULL;
            ct->rx_len=ct->rx_cap=0;
            ct->rx_binary=0;
            return 1;
        }
        /* No complete frame yet (or another fragment follows): read again. */
    }
    return -1;
}
int ctr_fd(CollabTransport *ct) {
    curl_socket_t sock=CURL_SOCKET_BAD;
    if (!ct) return -1;
    if (curl_easy_getinfo(ct->handle,CURLINFO_ACTIVESOCKET,&sock)!=CURLE_OK)
        return -1;
    if (sock==CURL_SOCKET_BAD) return -1;
    return (int)sock;
}
void ctr_close(CollabTransport *ct) {
    if (!ct) return;
    if (ct->handle) curl_easy_cleanup(ct->handle);
    if (ct->headers) curl_slist_free_all(ct->headers);
    free(ct->rx);
    free(ct);
}
