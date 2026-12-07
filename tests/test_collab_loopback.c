/* Loopback integration: two scripted clients against a real director.
   The director binary is spawned on an ephemeral loopback port; when it is
   missing the test skips (TOMPOUCE_DIRECTOR_BIN overrides the path). */
#include "../src/collab_proto.c"
#include "../director/rate_limits.c"
#include "../director/blob_store.c"
#include "../director/room.c"
#include <arpa/inet.h>
#include <assert.h>
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define TEST_ROOM "aaaaaaaaaaaaaaaaaaaaaaaaaa"
#define TEST_CPS 0.5
typedef struct {
    CURL *handle;
    struct curl_slist *headers;
    uint8_t pk[32];
    uint8_t sk[64];
    char *resume;
} TestClient;
#include <sys/stat.h>
static pid_t test_child=-1;
static pid_t test_proxy=-1;
static char test_keypath[64]="";
static char test_statedir[64]="";
static void test_statedir_cleanup(void) {
    /* Best effort: remove the files we may have created, then the dir. */
    DIR *dir;
    struct dirent *entry;
    if (!test_statedir[0]) return;
    dir=opendir(test_statedir);
    if (dir) {
        while ((entry=readdir(dir))!=NULL) {
            char path[128];
            size_t n=strlen(entry->d_name);
            if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,".."))
                continue;
            if (n>=sizeof(path)-sizeof(test_statedir)-2) continue;
            snprintf(path,sizeof(path),"%s/%s",test_statedir,
                entry->d_name);
            unlink(path);
        }
        closedir(dir);
        rmdir(test_statedir);
    }
    test_statedir[0]=0;
}
static void test_cleanup(void) {
    if (test_proxy>0) {
        kill(test_proxy,15);
        waitpid(test_proxy,NULL,0);
        test_proxy=-1;
    }
    if (test_child>0) {
        kill(test_child,15);
        waitpid(test_child,NULL,0);
        test_child=-1;
    }
    if (test_keypath[0]) {
        unlink(test_keypath);
        test_keypath[0]=0;
    }
    test_statedir_cleanup();
}
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"collab loopback FAILED at line %d: %s\n",line,what);
        exit(1);
    }
}
#define CHECK(ok, what) check(!!(ok), what, __LINE__)
static void b64e(const uint8_t *in, size_t len, char *out, size_t cap) {
    CHECK(cp_b64_encode(in,len,out,cap)>0 || len==0,"b64 encode");
}
static CURL *ws_open(const char *url) {
    CURL *handle=curl_easy_init();
    struct curl_slist *headers=NULL;
    CURLcode code;
    if (!handle) return NULL;
    headers=curl_slist_append(headers,
        "Sec-WebSocket-Protocol: tompouce.collab.v1");
    if (!headers) {
        curl_easy_cleanup(handle);
        return NULL;
    }
    curl_easy_setopt(handle,CURLOPT_URL,url);
    curl_easy_setopt(handle,CURLOPT_CONNECT_ONLY,2L);
    curl_easy_setopt(handle,CURLOPT_HTTPHEADER,headers);
    curl_easy_setopt(handle,CURLOPT_TIMEOUT,10L);
    code=curl_easy_perform(handle);
    if (code!=CURLE_OK) {
        fprintf(stderr,"connect %s: %s\n",url,curl_easy_strerror(code));
        curl_slist_free_all(headers);
        curl_easy_cleanup(handle);
        return NULL;
    }
    curl_easy_setopt(handle,CURLOPT_TIMEOUT,0L);
    {
        /* Blocking reads with a kernel timeout: libcurl may already hold
           complete frames (coalesced sends), which poll() on the socket
           cannot see. Never pre-poll; just read. */
        curl_socket_t sock=CURL_SOCKET_BAD;
        struct timeval timeout;
        if (curl_easy_getinfo(handle,CURLINFO_ACTIVESOCKET,&sock)!=CURLE_OK ||
            sock==CURL_SOCKET_BAD) {
            curl_easy_cleanup(handle);
            return NULL;
        }
        timeout.tv_sec=10;
        timeout.tv_usec=0;
        setsockopt(sock,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
        setsockopt(sock,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    }
    return handle;
}
static int ws_send(CURL *handle, const void *data, size_t len, int binary) {
    size_t sent=0;
    while (sent<len) {
        size_t chunk=0;
        CURLcode code=curl_ws_send(handle,(const char *)data+sent,len-sent,
            &chunk,0,binary?CURLWS_BINARY:CURLWS_TEXT);
        if (code!=CURLE_OK) return 0;
        if (chunk==0) return 0;
        sent+=chunk;
    }
    return 1;
}
/* One complete incoming frame; binary flag and malloc'd payload out. */
/* One complete incoming frame; binary flag and malloc'd payload out.
   libcurl holds its own readahead, so a poll-then-read scheme misses
   frames that are already buffered: always try reading first and only
   poll when the read would block. Bounded by an overall deadline. */
static uint64_t test_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;
}
static int ws_wait(CURL *handle, int timeout_ms) {
    curl_socket_t sock=CURL_SOCKET_BAD;
    struct pollfd fd;
    int ready;
    if (curl_easy_getinfo(handle,CURLINFO_ACTIVESOCKET,&sock)!=CURLE_OK)
        return 0;
    if (sock==CURL_SOCKET_BAD) return 0;
    fd.fd=sock;
    fd.events=POLLIN;
    fd.revents=0;
    ready=poll(&fd,1,timeout_ms);
    return ready>0 && (fd.revents&POLLIN);
}
static int ws_recv(CURL *handle, int *is_binary, uint8_t **out,
    size_t *outlen, int timeout_ms) {
    uint8_t *buffer=NULL;
    size_t length=0, capacity=0;
    int binary=0;
    uint64_t deadline=test_now_ms()+(uint64_t)(timeout_ms<0?0:timeout_ms);
    for (;;) {
        char chunk[16384];
        size_t got=0;
        const struct curl_ws_frame *meta=NULL;
        CURLcode code=curl_ws_recv(handle,chunk,sizeof(chunk),&got,&meta);
        if (code==CURLE_AGAIN) {
            int64_t left;
            if (test_now_ms()>=deadline) {
                free(buffer);
                return 0;
            }
            left=(int64_t)(deadline-test_now_ms());
            if (!ws_wait(handle,left>60000?60000:(int)left)) continue;
            continue;
        }
        if (code!=CURLE_OK) {
            free(buffer);
            return 0;
        }
        if (meta && (meta->flags&CURLWS_CLOSE)) {
            free(buffer);
            return 0;
        }
        if (meta && (meta->flags&CURLWS_BINARY)) binary=1;
        if (got>0) {
            if (length+got>16u*1024u*1024u) {
                free(buffer);
                return 0;
            }
            if (length+got>capacity) {
                size_t next=capacity?capacity*2:4096;
                uint8_t *grown;
                while (next<length+got) next*=2;
                grown=realloc(buffer,next);
                if (!grown) {
                    free(buffer);
                    return 0;
                }
                buffer=grown;
                capacity=next;
            }
            memcpy(buffer+length,chunk,got);
            length+=got;
        }
        /* libcurl splits oversized frames across calls without the CONT
           bit; bytesleft counts the remainder, so a complete frame needs
           both unset. */
        if (meta && !(meta->flags&CURLWS_CONT) && meta->bytesleft==0)
            break;
        /* No complete frame yet (or another fragment follows): poll again. */
    }
    *is_binary=binary;
    *out=buffer;
    *outlen=length;
    return 1;
}
static cJSON *recv_json(CURL *handle, int *binary_out) {
    uint8_t *payload=NULL;
    size_t length=0;
    cJSON *obj;
    int binary=0;
    if (!ws_recv(handle,&binary,&payload,&length,10000)) return NULL;
    if (binary_out) *binary_out=binary;
    if (binary || !payload) {
        free(payload);
        return NULL;
    }
    obj=cJSON_ParseWithLength((const char *)payload,length);
    free(payload);
    return obj;
}
static const char *require_string(const cJSON *obj, const char *key) {
    const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,key);
    CHECK(cJSON_IsString(item) && item->valuestring,key);
    return item->valuestring;
}
static const char *require_string(const cJSON *obj, const char *key);
static void send_json(CURL *handle, cJSON *obj);
static cJSON *expect_type(CURL *handle, const char *type) {
    cJSON *obj;
    int tries;
    for (tries=0;tries<20;tries++) {
        obj=recv_json(handle,NULL);
        /* A stalled director (or a slow CI box) yields no frame before
           the read deadline; keep waiting instead of failing the first
           quiet socket. Genuine death still fails after all tries. */
        if (!obj) continue;
        if (!strcmp(require_string(obj,"t"),type)) return obj;
        /* Spontaneous director pings are answered like the real client,
           never skipped silently: the echo keeps the director-measured
           delay alive for this member too. */
        {
            const cJSON *d0=cJSON_GetObjectItemCaseSensitive(obj,"d0");
            if (!strcmp(require_string(obj,"t"),"ping_req") &&
                cJSON_IsNumber(d0)) {
                cJSON *rep=cJSON_CreateObject();
                cJSON_AddStringToObject(rep,"t","pong_req");
                cJSON_AddNumberToObject(rep,"d0",d0->valuedouble);
                send_json(handle,rep);
            }
        }
        cJSON_Delete(obj);
    }
    fprintf(stderr,"never saw %s\n",type);
    exit(1);
}
static void client_new(TestClient *client, const char *url) {
    memset(client,0,sizeof(*client));
    memset(client,0,sizeof(*client));
    client->handle=ws_open(url);
    CHECK(client->handle!=NULL,"connect");
    crypto_sign_keypair(client->pk,client->sk);
}
static void client_close(TestClient *client) {
    if (client->handle) curl_easy_cleanup(client->handle);
    if (client->headers) curl_slist_free_all(client->headers);
    free(client->resume);
    memset(client,0,sizeof(*client));
}
static void send_json(CURL *handle, cJSON *obj) {
    char *text=cJSON_PrintUnformatted(obj);
    int ok;
    CHECK(text!=NULL,"print");
    ok=ws_send(handle,text,strlen(text),0);
    free(text);
    CHECK(ok,"send");
    cJSON_Delete(obj);
}

/* True liveness through the path under test: CONNECT_ONLY perform only
   completes the TCP handshake (the WS Upgrade runs lazily inside the
   first curl_ws_* call), so a bare perform succeeds through the proxy
   even with nothing listening behind it. A ping round trip proves the
   director answers: unauthed probes get a perm error, never a pong, and
   any text frame back means the whole path is live. Returns 1 on a
   reply within ~2 s. */
static int probe_ready(const char *url) {
    CURL *handle=ws_open(url);
    cJSON *ping, *obj;
    const cJSON *t;
    uint64_t t0, deadline;
    char *text;
    int ok=0, sent=0;
    if (!handle) return 0;
    t0=test_now_ms();
    ping=cJSON_CreateObject();
    if (!ping) {
        curl_easy_cleanup(handle);
        return 0;
    }
    cJSON_AddStringToObject(ping,"t","ping");
    cJSON_AddNumberToObject(ping,"t0",(double)t0);
    text=cJSON_PrintUnformatted(ping);
    cJSON_Delete(ping);
    if (text) {
        sent=ws_send(handle,text,strlen(text),0);
        free(text);
    }
    if (!sent) {
        curl_easy_cleanup(handle);
        return 0;
    }
    deadline=test_now_ms()+2000u;
    for (;;) {
        int is_binary=0;
        uint8_t *payload=NULL;
        size_t length=0;
        int64_t left=(int64_t)(deadline-test_now_ms());
        if (left<=0) break;
        if (!ws_recv(handle,&is_binary,&payload,&length,
                left>60000?60000:(int)left))
            continue;
        if (is_binary || !payload) {
            free(payload);
            continue;
        }
        obj=cJSON_ParseWithLength((const char *)payload,length);
        free(payload);
        if (!obj) continue;
        t=cJSON_GetObjectItemCaseSensitive(obj,"t");
        cJSON_Delete(obj);
        if (cJSON_IsString(t)) {
            ok=1;
            break;
        }
    }
    curl_easy_cleanup(handle);
    return ok;
}

/* Wait until a director answers on url (for respawns after a kill). */
static void wait_ready(const char *url) {
    int tries, up=0;
    for (tries=0;tries<50 && !up;tries++) {
        if (tries>0) usleep(100000);
        up=probe_ready(url);
    }
    CHECK(up,"director ready");
}
/* Reconnect after a director restart wiped the member table: fresh
   hello/auth/join re-proving admission (resume is dead with the
   members). as_owner adds owner:true. The socket gets kernel timeouts
   like the initial handshake. Returns the joined frame. */
static cJSON *client_rejoin(CURL **handle, const char *url,
    const uint8_t *pk, const uint8_t *sk, int as_owner,
    const uint8_t admission[32]) {
    cJSON *hello, *welcome, *auth, *join, *msg;
    const char *ch;
    uint8_t challenge[32], sig[64], proof[32];
    char pk_b64[64], sig_b64[128], proof_b64[64];
    size_t chlen=0;
    curl_socket_t sock=CURL_SOCKET_BAD;
    struct timeval timeout;
    *handle=ws_open(url);
    CHECK(*handle!=NULL,"rejoin connect");
    CHECK(curl_easy_getinfo(*handle,CURLINFO_ACTIVESOCKET,&sock)==CURLE_OK,
        "activesocket");
    CHECK(sock!=CURL_SOCKET_BAD,"socket");
    timeout.tv_sec=10;
    timeout.tv_usec=0;
    CHECK(setsockopt(sock,SOL_SOCKET,SO_RCVTIMEO,&timeout,
        sizeof(timeout))==0,"rcvtimeo");
    CHECK(setsockopt(sock,SOL_SOCKET,SO_SNDTIMEO,&timeout,
        sizeof(timeout))==0,"sndtimeo");
    {
        cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
        hello=cJSON_CreateObject();
        cJSON_AddStringToObject(hello,"t","hello");
        cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
        cJSON_AddItemToObject(hello,"proto",proto);
        cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
        cJSON_AddItemToObject(hello,"caps",caps);
        send_json(*handle,hello);
    }
    welcome=expect_type(*handle,"welcome");
    ch=require_string(welcome,"challenge");
    CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
        chlen==32,"rejoin challenge");
    cJSON_Delete(welcome);
    {
        uint8_t m[18+32+26+32], amsg[32+26+32];
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,pk,32);
        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),sk)==0,
            "rejoin sign");
        memcpy(amsg,challenge,32);
        memcpy(amsg+32,TEST_ROOM,26);
        memcpy(amsg+32+26,pk,32);
        CHECK(crypto_generichash(proof,sizeof(proof),amsg,sizeof(amsg),
            admission,32)==0,"rejoin proof");
        b64e(pk,32,pk_b64,sizeof(pk_b64));
        b64e(sig,64,sig_b64,sizeof(sig_b64));
        b64e(proof,32,proof_b64,sizeof(proof_b64));
        auth=cJSON_CreateObject();
        cJSON_AddStringToObject(auth,"t","auth");
        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
        cJSON_AddStringToObject(auth,"pk",pk_b64);
        cJSON_AddStringToObject(auth,"sig",sig_b64);
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        if (as_owner) cJSON_AddTrueToObject(auth,"owner");
        send_json(*handle,auth);
    }
    msg=expect_type(*handle,"auth_ok");
    cJSON_Delete(msg);
    join=cJSON_CreateObject();
    cJSON_AddStringToObject(join,"t","join");
    cJSON_AddStringToObject(join,"room",TEST_ROOM);
    send_json(*handle,join);
    msg=expect_type(*handle,"joined");
    return msg;
}
/* Sealed binary frame signed by sk for author pk, section 14.5 AD. The
   director verifies this without decrypting anything. */
static size_t build_signed_frame(const uint8_t *pk, const uint8_t *sk,
    uint8_t kind, uint16_t slot, uint32_t member_field, uint32_t seq,
    uint16_t epoch, const uint8_t *ct, size_t ct_len, uint8_t *frame) {
    uint8_t ad[79], nonce[24], tag[16], sig[64], *msg;
    size_t body_len;
    uint32_t total;
    memset(tag,0,sizeof(tag));
    randombytes_buf(nonce,sizeof(nonce));
    memcpy(ad,"tpc-frame-v1",12);
    memcpy(ad+12,TEST_ROOM,26);
    ad[38]=(uint8_t)((epoch>>8)&0xff);
    ad[39]=(uint8_t)(epoch&0xff);
    ad[40]=(uint8_t)((slot>>8)&0xff);
    ad[41]=(uint8_t)(slot&0xff);
    ad[42]=kind;
    ad[43]=(uint8_t)((seq>>24)&0xff);
    ad[44]=(uint8_t)((seq>>16)&0xff);
    ad[45]=(uint8_t)((seq>>8)&0xff);
    ad[46]=(uint8_t)(seq&0xff);
    memcpy(ad+47,pk,32);
    body_len=24+ct_len+16;
    msg=malloc(sizeof(ad)+body_len);
    CHECK(msg!=NULL,"frame malloc");
    memcpy(msg,ad,sizeof(ad));
    memcpy(msg+sizeof(ad),nonce,24);
    memcpy(msg+sizeof(ad)+24,ct,ct_len);
    memcpy(msg+sizeof(ad)+24+ct_len,tag,16);
    CHECK(crypto_sign_detached(sig,NULL,msg,sizeof(ad)+body_len,sk)==0,
        "frame sign");
    free(msg);
    frame[0]=1;
    frame[1]=kind;
    frame[2]=(uint8_t)((slot>>8)&0xff);
    frame[3]=(uint8_t)(slot&0xff);
    frame[4]=(uint8_t)((member_field>>24)&0xff);
    frame[5]=(uint8_t)((member_field>>16)&0xff);
    frame[6]=(uint8_t)((member_field>>8)&0xff);
    frame[7]=(uint8_t)(member_field&0xff);
    frame[8]=(uint8_t)((seq>>24)&0xff);
    frame[9]=(uint8_t)((seq>>16)&0xff);
    frame[10]=(uint8_t)((seq>>8)&0xff);
    frame[11]=(uint8_t)(seq&0xff);
    frame[12]=(uint8_t)((epoch>>8)&0xff);
    frame[13]=(uint8_t)(epoch&0xff);
    frame[14]=0;
    frame[15]=0;
    total=(uint32_t)(body_len+64);
    frame[16]=(uint8_t)((total>>24)&0xff);
    frame[17]=(uint8_t)((total>>16)&0xff);
    frame[18]=(uint8_t)((total>>8)&0xff);
    frame[19]=(uint8_t)(total&0xff);
    memcpy(frame+20,nonce,24);
    memcpy(frame+44,ct,ct_len);
    memcpy(frame+44+ct_len,tag,16);
    memcpy(frame+44+ct_len+16,sig,64);
    return 20+body_len+64;
}
static void send_signed_frame(CURL *handle, const uint8_t *pk,
    const uint8_t *sk, uint8_t kind, uint16_t slot, uint32_t member_field,
    uint32_t seq, uint16_t epoch, const uint8_t *ct, size_t ct_len) {
    static uint8_t frame[20+24+4096+16+64];
    size_t len;
    CHECK(ct_len<=4096,"frame body bound");
    len=build_signed_frame(pk,sk,kind,slot,member_field,seq,epoch,ct,
        ct_len,frame);
    CHECK(ws_send(handle,frame,len,1),"bin send");
}
/* No frame may arrive within timeout_ms: proves nothing was relayed. */
static void expect_quiet(CURL *handle, int timeout_ms) {
    /* Spontaneous director ping_req frames land every ~2 s per member:
       answer the echo (like the real client) and keep waiting instead
       of tripping over them. Anything else breaks the quiet. */
    uint64_t deadline=test_now_ms()+(uint64_t)(timeout_ms<0?0:timeout_ms);
    for (;;) {
        int is_binary=0;
        uint8_t *payload=NULL;
        size_t length=0;
        int64_t left=(int64_t)(deadline-test_now_ms());
        cJSON *obj=NULL;
        const cJSON *t, *d0;
        if (left<=0) return;
        if (ws_recv(handle,&is_binary,&payload,&length,
                left>60000?60000:(int)left)) {
            if (!is_binary && payload)
                obj=cJSON_ParseWithLength((const char *)payload,length);
            free(payload);
            if (!obj) continue;
            t=cJSON_GetObjectItemCaseSensitive(obj,"t");
            d0=cJSON_GetObjectItemCaseSensitive(obj,"d0");
            if (cJSON_IsString(t) && !strcmp(t->valuestring,"ping_req") &&
                cJSON_IsNumber(d0)) {
                cJSON *rep=cJSON_CreateObject();
                cJSON_AddStringToObject(rep,"t","pong_req");
                cJSON_AddNumberToObject(rep,"d0",d0->valuedouble);
                send_json(handle,rep);
                cJSON_Delete(obj);
                continue;
            }
            cJSON_Delete(obj);
            CHECK(0,"quiet");
        } else {
            return;
        }
    }
}
static void expect_error(CURL *handle, const char *code) {
    cJSON *err=expect_type(handle,"error");
    const cJSON *item=cJSON_GetObjectItemCaseSensitive(err,"code");
    CHECK(cJSON_IsString(item) && !strcmp(item->valuestring,code),
        "error code");
    cJSON_Delete(err);
}
/* Drain control frames until an error with the given code arrives,
   discarding broadcasts (flooded evals, clocks, member updates). The
   director answers at most one rate error per second, so exactly one
   arrives no matter how far over the limit the burst went. */
static void expect_rate_limited(CURL *handle) {
    int tries;
    for (tries=0;tries<25;tries++) {
        uint8_t *payload=NULL;
        size_t length=0;
        int is_binary=0;
        cJSON *obj=NULL;
        const cJSON *t, *code;
        if (!ws_recv(handle,&is_binary,&payload,&length,2000)) {
            free(payload);
            continue;
        }
        if (!is_binary && payload)
            obj=cJSON_ParseWithLength((const char *)payload,length);
        free(payload);
        if (!obj) continue;
        t=cJSON_GetObjectItemCaseSensitive(obj,"t");
        code=cJSON_GetObjectItemCaseSensitive(obj,"code");
        if (cJSON_IsString(t) && !strcmp(t->valuestring,"error") &&
            cJSON_IsString(code) && !strcmp(code->valuestring,"rate")) {
            cJSON_Delete(obj);
            return;
        }
        cJSON_Delete(obj);
    }
    fprintf(stderr,"collab loopback FAILED: never saw rate error\n");
    exit(1);
}
/* True when the director closes the connection: the close frame arrives
   as CURLWS_CLOSE metadata (or the transport dies). Data frames received
   meanwhile (a final error before the close) do not count. */
static int ws_closed(CURL *handle, int timeout_ms) {
    uint64_t deadline=test_now_ms()+(uint64_t)(timeout_ms<0?0:timeout_ms);
    for (;;) {
        char chunk[4096];
        size_t got=0;
        const struct curl_ws_frame *meta=NULL;
        CURLcode code=curl_ws_recv(handle,chunk,sizeof(chunk),&got,
            &meta);
        if (code==CURLE_AGAIN) {
            int64_t left;
            if (test_now_ms()>=deadline) return 0;
            left=(int64_t)(deadline-test_now_ms());
            if (!ws_wait(handle,left>1000?1000:(int)left)) continue;
            continue;
        }
        if (code!=CURLE_OK) return 1;
        if (meta && (meta->flags&CURLWS_CLOSE)) return 1;
        if (test_now_ms()>=deadline) return 0;
    }
}
static void expect_close(CURL *handle, const char *what) {
    CHECK(ws_closed(handle,5000),what);
}
/* Fresh throwaway member on the same room: own buckets and error
   throttle, so each rate kind is tested hermetically. Returns with
   joined/synced consumed; the caller owns the client. */
static void throwaway_join(TestClient *client, const char *url,
    const uint8_t admission[32], CURL *drain) {
    cJSON *msg;
    memset(client,0,sizeof(*client));
    CHECK(crypto_sign_keypair(client->pk,client->sk)==0,"keypair");
    msg=client_rejoin(&client->handle,url,client->pk,client->sk,0,
        admission);
    cJSON_Delete(msg);
    msg=expect_type(client->handle,"synced");
    cJSON_Delete(msg);
    msg=expect_type(drain,"member_joined");
    cJSON_Delete(msg);
}
static void throwaway_leave(TestClient *client, CURL *drain) {
    cJSON *leave=cJSON_CreateObject(), *left;
    cJSON_AddStringToObject(leave,"t","leave");
    send_json(client->handle,leave);
    left=expect_type(drain,"member_left");
    cJSON_Delete(left);
    client_close(client);
}
int main(void) {
    char url[64], keypath[]="/tmp/tompouce-collab-key-XXXXXX";
    const char *binary;
    int keyfd, port, attempt;
    pid_t child=-1;
    uint8_t room_key[32];
    uint8_t admission_key[32];
    TestClient alice, bob;
    cJSON *msg;
    const char *challenge_b64;
    uint8_t challenge[32];
    size_t challenge_len=0;
    char pk_b64[64], sig_b64[128], proof_b64[64];
    uint8_t sig[64], proof[32], mac_msg[32+26+32];
    uint64_t eval_seq=0;
    int found_sync=0;
    uint64_t welcome_now=0, welcome_ms=0;
    uint64_t clock0_seq=0, clock0_t=0, clock0_num=0, clock0_den=1;
    double clock0_cps=0;
    int proxy_up=0, proxy_port=0;
    if (sodium_init()<0) {
        puts("collab loopback skipped: libsodium unavailable");
        return 0;
    }
    /* Room-level units, no director needed: the lead stays capped even
       with an absurd member delay, and a fresh room separates the key
       epoch from the clock sequence. */
    {
        DirectorRoom *room;
        DirectorMember *member;
        uint8_t zero[32]={0};
        uint64_t num, before, act;
        unsigned den;
        room=director_room_create("aaaaaaaaaaaaaaaaaaaaaaaaaa",zero,
            director_now_us());
        CHECK(room!=NULL,"room create");
        CHECK(room->key_epoch==0 && room->clock_seq==0,"epochs fresh");
        before=director_now_us();
        {
            uint64_t born=room->active_us;
            /* Idle reaper: a fresh memberless room expires only after the
               idle timeout; any member pins it indefinitely. */
            CHECK(!director_room_expired(room,before),"fresh room kept");
            CHECK(director_room_expired(room,
                born+DIRECTOR_ROOM_IDLE_US+1),"idle room reaped");
            CHECK(!director_room_expired(room,
                born+DIRECTOR_ROOM_IDLE_US-1),"grace respected");
        }
        member=director_member_add(room,zero,0,director_now_us());
        CHECK(member!=NULL,"member add");
        CHECK(!director_room_expired(room,
            before+DIRECTOR_ROOM_IDLE_US+1),"member pins room");
        member->delay_us=5000000u;
        member->has_delay=1;
        director_activation_at(room,before,&num,&den,&act);
        CHECK(act>=before && act-before<=1100000u,"lead capped at ~1s");
        director_member_remove(room,member);
        /* Director-measured delay (§8.2 Phase 3): last-32 minimum halved,
           650 ms cap, >5 s garbage discarded, room maximum shared. */
        {
            DirectorMember *m1, *m2;
            unsigned i;
            m1=director_member_add(room,zero,0,director_now_us());
            CHECK(m1!=NULL,"delay member add");
            director_member_note_rtt(m1,6000000u);
            CHECK(!m1->has_delay,"garbage discarded");
            CHECK(!director_room_has_delay(room),"room unmeasured");
            CHECK(director_room_max_delay_us(room)==0,"room max zero");
            director_member_note_rtt(m1,100000u);
            CHECK(m1->has_delay && m1->delay_us==50000u,"half rtt");
            director_member_note_rtt(m1,40000u);
            CHECK(m1->delay_us==20000u,"minimum wins");
            director_member_note_rtt(m1,2000000u);
            CHECK(m1->delay_us==20000u,"spike cannot lodge");
            for (i=0;i<32;i++)
                director_member_note_rtt(m1,200000u);
            CHECK(m1->delay_us==100000u,"window slides");
            director_member_note_rtt(m1,5000000u);
            CHECK(m1->delay_us==100000u,"cap-edge sample kept");
            director_member_note_rtt(m1,5000001u);
            CHECK(m1->delay_us==100000u,"cap-edge garbage dropped");
            for (i=0;i<32;i++)
                director_member_note_rtt(m1,2000000u);
            CHECK(m1->delay_us==650000u,"delay capped");
            m2=director_member_add(room,zero,1,director_now_us());
            CHECK(m2!=NULL,"second member add");
            CHECK(director_room_max_delay_us(room)==650000u,
                "room max is the larger");
            director_member_note_rtt(m2,20000u);
            CHECK(director_room_max_delay_us(room)==650000u,
                "small member ignored");
            director_member_note_rtt(m1,20000u);
            for (i=0;i<32;i++)
                director_member_note_rtt(m1,20000u);
            CHECK(director_room_max_delay_us(room)==10000u,
                "room max tracks drops");
            director_member_remove(room,m1);
            director_member_remove(room,m2);
        }
        {
            uint64_t gone=room->active_us;
            CHECK(!director_room_expired(room,gone),"just emptied kept");
            CHECK(director_room_expired(room,
                gone+DIRECTOR_ROOM_IDLE_US+1),"emptied room reaped");
            CHECK(!director_room_expired(room,
                gone+DIRECTOR_ROOM_IDLE_US-1),"emptied grace respected");
        }
        /* Request-scoped compaction: upto freezes at request time, the
           arrival cutoff protects post-request low-sequence updates, and
           the log hard-caps instead of evicting. */
        {
            uint8_t blob[4]={'k','2','o','k'};
            uint8_t pk1[32], pk2[32], bad[32];
            uint32_t s1=0, s2=0;
            unsigned i;
            memset(pk1,0x11,sizeof(pk1));
            memset(pk2,0x22,sizeof(pk2));
            memset(bad,0x33,sizeof(bad));
            CHECK(!director_store_needs_snapshot(room,0),
                "compaction idle");
            CHECK(director_store_frame(room,0,1,1,0,2,0,blob,sizeof(blob),
                0)==0,"kind2 never stored");
            CHECK(director_store_frame(room,0,1,1,0,9,0,blob,sizeof(blob),
                0)==0,"bad kind rejected");
            CHECK(director_store_frame(room,0,0,1,0,1,0,blob,sizeof(blob),
                0)==0,"member 0 rejected");
            CHECK(director_store_frame(room,0,17,1,0,1,0,blob,sizeof(blob),
                0)==0,"member bound enforced");
            CHECK(director_store_frame(room,0,1,0,0,1,0,blob,sizeof(blob),
                0)==0,"seq 0 rejected");
            CHECK(director_store_frame(room,0,0,0,0,3,0,blob,sizeof(blob),
                1)==0,"snapshot attribution validated");
            for (i=0;i<140;i++) {
                uint32_t member=(i%2)?2u:1u, seq;
                if (member==1) seq=++s1;
                else seq=++s2;
                CHECK(director_store_frame(room,0,member,seq,0,
                    (i%3)==2?4u:1u,0,blob,sizeof(blob),0)==1,
                    "log fill");
            }
            CHECK(s1==70 && s2==70,"interleaved high-water");
            CHECK(director_store_needs_snapshot(room,0),
                "compaction threshold");
            CHECK(!director_store_begin_snapshot(room,0,0,pk1,0,
                director_now_us()),"zero member refused");
            CHECK(!director_store_begin_snapshot(room,0,17,pk1,0,
                director_now_us()),"member bound");
            CHECK(director_store_begin_snapshot(room,0,1,pk1,0,
                director_now_us()),"begin ok");
            CHECK(room->slots[0].snapshot_req_upto[1]==s1 &&
                room->slots[0].snapshot_req_upto[2]==s2,
                "upto frozen");
            CHECK(!director_store_begin_snapshot(room,0,2,pk2,0,
                director_now_us()),"no double request");
            /* Arrives after the request: lower than the frozen high-water
               mark but newer than the cutoff, so it must survive. */
            CHECK(director_store_frame(room,0,1,1,0,1,0,blob,sizeof(blob),
                0)==1,"post-request survivor stored");
            CHECK(director_store_frame(room,0,1,99,0,3,0,blob,sizeof(blob),
                1)==1,"snapshot installed");
            CHECK(!director_store_finish_snapshot(room,0,2,pk2,0),
                "wrong member refused");
            CHECK(!director_store_finish_snapshot(room,0,1,bad,0),
                "wrong key refused");
            CHECK(!director_store_finish_snapshot(room,0,1,pk1,1),
                "wrong epoch refused");
            CHECK(director_store_finish_snapshot(room,0,1,pk1,0),
                "finish compacts");
            CHECK(room->slots[0].log_count==1,"only survivor kept");
            CHECK(room->slots[0].log[0].member==1 &&
                room->slots[0].log[0].seq==1,"low-seq survivor kept");
            CHECK(!room->slots[0].snapshot_req_pending &&
                room->slots[0].snapshot_req_tried==0,"request cleared");
            CHECK(!director_store_needs_snapshot(room,0),
                "compacted below threshold");
            CHECK(!director_store_begin_snapshot(room,0,1,pk1,0,
                director_now_us()),"no rerun below threshold");
            for (i=room->slots[0].log_count;i<DIRECTOR_LOG_CAP;i++)
                CHECK(director_store_frame(room,0,1,1000+i,0,1,0,blob,
                    sizeof(blob),0)==1,"fill to cap");
            CHECK(director_store_frame(room,0,1,9999,0,1,0,blob,
                sizeof(blob),0)==-1,"hard cap refuses");
            /* A snapshot installed before the request cannot satisfy it:
               freshness requires an install after begin. */
            CHECK(director_store_begin_snapshot(room,0,1,pk1,0,
                director_now_us()),"second begin ok");
            CHECK(!director_store_finish_snapshot(room,0,1,pk1,0),
                "stale snapshot refused");
            CHECK(director_store_frame(room,0,1,50000,0,3,0,blob,
                sizeof(blob),1)==1,"fresh snapshot installed");
            CHECK(director_store_finish_snapshot(room,0,1,pk1,0),
                "fresh finish compacts");
            CHECK(room->slots[0].log_count==0,"cap log compacted");
        }
        director_room_destroy(room);
        CHECK(!director_room_expired(room,before+
            DIRECTOR_ROOM_IDLE_US+1),"destroyed room ignored");
    }
    binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        puts("collab loopback skipped: no director binary");
        return 0;
    }
    if (atexit(test_cleanup)!=0) return 1;
    keyfd=mkstemp(keypath);
    CHECK(keyfd>=0,"mkstemp");
    memset(room_key,0x5a,sizeof(room_key));
    /* The director holds only the admission key: crypto_kdf of the room
       key, id 0, context "tpcadm01" (brief section 14.1 pin). Clients
       keep the room key itself. */
    CHECK(crypto_kdf_derive_from_key(admission_key,sizeof(admission_key),0,
        "tpcadm01",room_key)==0,"kdf");
    CHECK(write(keyfd,admission_key,sizeof(admission_key))==sizeof(admission_key),"key");
    close(keyfd);
    /* Opaque store: the director persists rooms under --state-dir.
       Pre-seed a corrupt file: it must be skipped, never fatal. */
    snprintf(test_statedir,sizeof(test_statedir),
        "/tmp/tompouce-collab-state-XXXXXX");
    CHECK(mkdtemp(test_statedir)!=NULL,"mkdtemp");
    {
        char gp[192], junk[]="{corrupt";
        FILE *gf;
        snprintf(gp,sizeof(gp),"%s/%s.json",test_statedir,
            "bbbbbbbbbbbbbbbbbbbbbbbbbb");
        gf=fopen(gp,"w");
        CHECK(gf!=NULL,"garbage seed");
        CHECK(fwrite(junk,1,sizeof(junk)-1,gf)==sizeof(junk)-1,
            "garbage write");
        fclose(gf);
    }
    for (attempt=0;attempt<20;attempt++) {
        pid_t pid;
        CURL *probe;
        int probe_fd;
        struct sockaddr_in probe_addr;
        port=17429+attempt;
        /* Only talk to a director we spawned ourselves: skip ports that
           are already bound (e.g. leftovers from a killed run). */
        probe_fd=socket(AF_INET,SOCK_STREAM,0);
        if (probe_fd<0) continue;
        memset(&probe_addr,0,sizeof(probe_addr));
        probe_addr.sin_family=AF_INET;
        probe_addr.sin_port=htons((uint16_t)port);
        probe_addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        if (bind(probe_fd,(struct sockaddr *)&probe_addr,
            sizeof(probe_addr))!=0) {
            close(probe_fd);
            continue;
        }
        close(probe_fd);
        pid=fork();
        CHECK(pid>=0,"fork");
        if (pid==0) {
            static char addr[64];
            snprintf(addr,sizeof(addr),"127.0.0.1:%d",17429+attempt);
            execl(binary,"tompouce-director","--listen",addr,
                "--admission-key-file",keypath,
                "--state-dir",test_statedir,(char *)NULL);
            _exit(127);
        }
        snprintf(url,sizeof(url),"ws://127.0.0.1:%d/v1",port);
        probe=curl_easy_init();
        if (probe) {
            int tries;
            curl_easy_setopt(probe,CURLOPT_URL,url);
            curl_easy_setopt(probe,CURLOPT_CONNECT_ONLY,2L);
            for (tries=0;tries<50;tries++) {
                struct curl_slist *hdrs=NULL;
                hdrs=curl_slist_append(hdrs,
                    "Sec-WebSocket-Protocol: tompouce.collab.v1");
                curl_easy_setopt(probe,CURLOPT_HTTPHEADER,hdrs);
                curl_easy_setopt(probe,CURLOPT_TIMEOUT_MS,200L);
                if (curl_easy_perform(probe)==CURLE_OK) {
                    curl_slist_free_all(hdrs);
                    curl_easy_cleanup(probe);
                    probe=NULL;
                    break;
                }
                curl_slist_free_all(hdrs);
                curl_easy_setopt(probe,CURLOPT_HTTPHEADER,NULL);
                usleep(100000);
            }
            if (probe) curl_easy_cleanup(probe);
            else {
                child=pid;
                break;
            }
        }
        kill(pid,9);
        waitpid(pid,NULL,0);
    }
    CHECK(child>0,"director spawn");
    test_child=child;
    {
        size_t n=strlen(keypath);
        if (n<sizeof(test_keypath)) {
            memcpy(test_keypath,keypath,n+1);
        }
    }
    /* Impaired path (§17.3 broadband row): route both scripted clients
       through netem_proxy.py so the director-measured delay reflects a
       real 40 ms round trip. Any spawn failure falls back to the direct
       path; the impaired assertions below are conditional on proxy_up. */
    {
        char daddr[64], ready[128], line[64];
        pid_t ppid;
        int tries;
        FILE *rf=NULL;
        snprintf(daddr,sizeof(daddr),"127.0.0.1:%d",port);
        snprintf(ready,sizeof(ready),"%s/proxy.ready",test_statedir);
        ppid=fork();
        CHECK(ppid>=0,"proxy fork");
        if (ppid==0) {
            execl(TOMPOUCE_PYTHON_BIN,"python3",TOMPOUCE_NETEM_PROXY,
                "--target",daddr,"--listen","127.0.0.1:0",
                "--ready-file",ready,
                "--up-delay","20","--down-delay","20",
                "--up-jitter","5","--down-jitter","5",
                "--seed","7","--verbose",(char *)NULL);
            _exit(127);
        }
        for (tries=0;tries<50;tries++) {
            char *nl;
            usleep(100000);
            rf=fopen(ready,"r");
            if (!rf) continue;
            if (!fgets(line,sizeof(line),rf)) {
                fclose(rf);
                rf=NULL;
                continue;
            }
            fclose(rf);
            rf=NULL;
            nl=strchr(line,'\n');
            if (nl) *nl=0;
            if (sscanf(line,"127.0.0.1:%d",&proxy_port)==1 &&
                proxy_port>0) {
                test_proxy=ppid;
                proxy_up=1;
            }
            break;
        }
        if (!proxy_up) {
            kill(ppid,9);
            waitpid(ppid,NULL,0);
            fprintf(stderr,"loopback proxy unavailable, running direct\n");
        }
    }
    /* Alice creates the room as owner. */
    snprintf(url,sizeof(url),"ws://127.0.0.1:%d/v1",
        proxy_up?proxy_port:port);
    /* The spawn probe only completes TCP (CONNECT_ONLY never waits for
       the Upgrade reply), so through the proxy it succeeds while the
       director is still starting. Confirm a real round trip first. */
    wait_ready(url);
    client_new(&alice,url);
    {
        cJSON *hello=cJSON_CreateObject();
        cJSON *proto=cJSON_CreateArray();
        cJSON *caps=cJSON_CreateArray();
        cJSON_AddStringToObject(hello,"t","hello");
        cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
        cJSON_AddItemToObject(hello,"proto",proto);
        cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
        cJSON_AddItemToObject(hello,"caps",caps);
        send_json(alice.handle,hello);
    }
    msg=expect_type(alice.handle,"welcome");
    challenge_b64=require_string(msg,"challenge");
    CHECK(cp_b64_decode(challenge_b64,challenge,sizeof(challenge),
        &challenge_len) && challenge_len==32,"challenge");
    {
        const cJSON *now=cJSON_GetObjectItemCaseSensitive(msg,"now_us");
        CHECK(cJSON_IsNumber(now) && now->valuedouble>0,"welcome now");
        welcome_now=(uint64_t)now->valuedouble;
        welcome_ms=test_now_ms();
    }
    cJSON_Delete(msg);
    {
        uint8_t m[18+32+26+32];
        cJSON *auth=cJSON_CreateObject();
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,alice.pk,32);
        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),alice.sk)==0,
            "sign");
        {
            uint8_t amsg[32+26+32];
            memcpy(amsg,challenge,32);
            memcpy(amsg+32,TEST_ROOM,26);
            memcpy(amsg+32+26,alice.pk,32);
            CHECK(crypto_generichash(proof,sizeof(proof),amsg,sizeof(amsg),
                admission_key,sizeof(admission_key))==0,"alice proof");
            b64e(proof,32,proof_b64,sizeof(proof_b64));
        }
        b64e(alice.pk,32,pk_b64,sizeof(pk_b64));
        b64e(sig,64,sig_b64,sizeof(sig_b64));
        cJSON_AddStringToObject(auth,"t","auth");
        cJSON_AddNumberToObject(auth,"id",1);
        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
        cJSON_AddStringToObject(auth,"pk",pk_b64);
        cJSON_AddStringToObject(auth,"sig",sig_b64);
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        cJSON_AddTrueToObject(auth,"owner");
        send_json(alice.handle,auth);
    }
    msg=expect_type(alice.handle,"auth_ok");
    {
        const char *resume=require_string(msg,"resume");
        alice.resume=malloc(strlen(resume)+1);
        CHECK(alice.resume!=NULL,"resume");
        memcpy(alice.resume,resume,strlen(resume)+1);
    }
    cJSON_Delete(msg);
    {
        cJSON *join=cJSON_CreateObject();
        cJSON_AddStringToObject(join,"t","join");
        cJSON_AddStringToObject(join,"room",TEST_ROOM);
        cJSON_AddStringToObject(join,"profile","e30");
        send_json(alice.handle,join);
    }
    msg=expect_type(alice.handle,"joined");
    {
        const cJSON *you=cJSON_GetObjectItemCaseSensitive(msg,"you");
        const cJSON *member, *role;
        CHECK(cJSON_IsObject(you),"you");
        member=cJSON_GetObjectItemCaseSensitive(you,"member");
        role=cJSON_GetObjectItemCaseSensitive(you,"role");
        CHECK(cJSON_IsNumber(member) && member->valuedouble==1,"you.member");
        CHECK(cJSON_IsString(role) && !strcmp(role->valuestring,"owner"),
            "you.role");
    }
    cJSON_Delete(msg);
    for (int i=0;i<4;i++) {
        cJSON *frame=recv_json(alice.handle,NULL);
        const char *t;
        CHECK(frame!=NULL,"drain");
        t=require_string(frame,"t");
        if (!strcmp(t,"synced")) {
            found_sync=1;
            cJSON_Delete(frame);
            break;
        }
        cJSON_Delete(frame);
    }
    CHECK(found_sync,"synced");
    /* Bob joins with the preshared room key. */
    client_new(&bob,url);
    {
        cJSON *hello=cJSON_CreateObject();
        cJSON *proto=cJSON_CreateArray();
        cJSON *caps=cJSON_CreateArray();
        cJSON_AddStringToObject(hello,"t","hello");
        cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
        cJSON_AddItemToObject(hello,"proto",proto);
        cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
        cJSON_AddItemToObject(hello,"caps",caps);
        send_json(bob.handle,hello);
    }
    msg=expect_type(bob.handle,"welcome");
    challenge_b64=require_string(msg,"challenge");
    CHECK(cp_b64_decode(challenge_b64,challenge,sizeof(challenge),
        &challenge_len) && challenge_len==32,"challenge");
    cJSON_Delete(msg);
    memcpy(mac_msg,challenge,32);
    memcpy(mac_msg+32,TEST_ROOM,26);
    memcpy(mac_msg+32+26,bob.pk,32);
    {
        uint8_t m[18+32+26+32];
        cJSON *auth=cJSON_CreateObject();
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,bob.pk,32);
        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),bob.sk)==0,
            "sign");
        CHECK(crypto_generichash(proof,sizeof(proof),mac_msg,sizeof(mac_msg),
            admission_key,sizeof(admission_key))==0,"proof");
        b64e(bob.pk,32,pk_b64,sizeof(pk_b64));
        b64e(sig,64,sig_b64,sizeof(sig_b64));
        b64e(proof,32,proof_b64,sizeof(proof_b64));
        cJSON_AddStringToObject(auth,"t","auth");
        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
        cJSON_AddStringToObject(auth,"pk",pk_b64);
        cJSON_AddStringToObject(auth,"sig",sig_b64);
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        send_json(bob.handle,auth);
    }
    msg=expect_type(bob.handle,"auth_ok");
    cJSON_Delete(msg);
    {
        cJSON *join=cJSON_CreateObject();
        cJSON_AddStringToObject(join,"t","join");
        cJSON_AddStringToObject(join,"room",TEST_ROOM);
        send_json(bob.handle,join);
    }
    msg=expect_type(bob.handle,"joined");
    /* Fresh room: key epoch 0, clock sequence 0. Save the clock epoch
       for the lead checks below. */
    {
        const cJSON *room=cJSON_GetObjectItemCaseSensitive(msg,"room");
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(msg,"clock");
        const cJSON *epoch=cJSON_GetObjectItemCaseSensitive(clock,"epoch");
        const cJSON *c=cJSON_GetObjectItemCaseSensitive(epoch,"c");
        const cJSON *seq=cJSON_GetObjectItemCaseSensitive(clock,"seq");
        CHECK(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(room,"epoch")) &&
            cJSON_GetObjectItemCaseSensitive(room,"epoch")->valuedouble==0,
            "key epoch fresh");
        CHECK(cJSON_IsNumber(seq),"clock seq");
        clock0_seq=(uint64_t)seq->valuedouble;
        CHECK(cJSON_GetArraySize(c)==2,"clock cycle pair");
        clock0_num=(uint64_t)cJSON_GetArrayItem(c,0)->valuedouble;
        clock0_den=(unsigned)cJSON_GetArrayItem(c,1)->valuedouble;
        clock0_t=(uint64_t)cJSON_GetObjectItemCaseSensitive(epoch,
            "t_us")->valuedouble;
        clock0_cps=cJSON_GetObjectItemCaseSensitive(epoch,
            "cps")->valuedouble;
        CHECK(clock0_den>=1 && clock0_cps>0,"clock epoch sane");
    }
    cJSON_Delete(msg);
    msg=expect_type(bob.handle,"synced");
    cJSON_Delete(msg);
    msg=expect_type(alice.handle,"member_joined");
    cJSON_Delete(msg);
    /* Eval fan-out carries the same instant to both. */
    {
        cJSON *req=cJSON_CreateObject();
        cJSON *a, *b;
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",0);
        cJSON_AddStringToObject(req,"enc","e30");
        send_json(alice.handle,req);
        a=expect_type(alice.handle,"eval");
        b=expect_type(bob.handle,"eval");
        eval_seq=(uint64_t)cJSON_GetObjectItemCaseSensitive(a,
            "eval_seq")->valuedouble;
        CHECK(eval_seq==1,"seq");
        CHECK(cJSON_GetObjectItemCaseSensitive(b,
            "eval_seq")->valuedouble==1,"seq b");
        {
            const cJSON *ca=cJSON_GetObjectItemCaseSensitive(a,"at_cycle");
            const cJSON *cb=cJSON_GetObjectItemCaseSensitive(b,"at_cycle");
            CHECK(cJSON_GetArraySize(ca)==2 && cJSON_GetArraySize(cb)==2,
                "cycle pair");
            CHECK(cJSON_GetArrayItem(ca,1)->valuedouble==64,"grid");
            CHECK(cJSON_GetArrayItem(ca,0)->valuedouble==
                cJSON_GetArrayItem(cb,0)->valuedouble,"same instant");
        }
        cJSON_Delete(a);
        cJSON_Delete(b);
    }
    /* Impaired round trip (§17.3 broadband row): a client ping through
       the proxy carries the added delay, proving the impairment sits in
       the measured path rather than beside it. Direct loopback answers
       in about a millisecond; the proxy adds 40 ms. */
    if (proxy_up) {
        cJSON *ping=cJSON_CreateObject();
        uint64_t t0=test_now_ms(), then, rtt;
        int tries, got=0;
        cJSON_AddStringToObject(ping,"t","ping");
        cJSON_AddNumberToObject(ping,"t0",(double)t0);
        send_json(alice.handle,ping);
        then=test_now_ms();
        for (tries=0;tries<40 && !got;tries++) {
            cJSON *fr=recv_json(alice.handle,NULL);
            const cJSON *t, *e, *d0;
            if (!fr) continue;
            t=cJSON_GetObjectItemCaseSensitive(fr,"t");
            if (cJSON_IsString(t) &&
                !strcmp(t->valuestring,"ping_req")) {
                d0=cJSON_GetObjectItemCaseSensitive(fr,"d0");
                if (cJSON_IsNumber(d0)) {
                    cJSON *rep=cJSON_CreateObject();
                    cJSON_AddStringToObject(rep,"t","pong_req");
                    cJSON_AddNumberToObject(rep,"d0",d0->valuedouble);
                    send_json(alice.handle,rep);
                }
                cJSON_Delete(fr);
                continue;
            }
            e=cJSON_GetObjectItemCaseSensitive(fr,"t0");
            if (cJSON_IsString(t) && !strcmp(t->valuestring,"pong") &&
                cJSON_IsNumber(e) && (uint64_t)e->valuedouble==t0) {
                rtt=test_now_ms()-then;
                CHECK(rtt>=15 && rtt<=200,"impaired ping rtt");
                got=1;
            }
            cJSON_Delete(fr);
        }
        CHECK(got,"impaired pong");
    }
    /* Director-sent delay sampling (§8.2 Phase 3): the director pings
       each joined member on its own clock; the echo feeds the
       min-filtered one-way delay and the next clock broadcast carries
       the room maximum as max_delay_ms. */
    {
        cJSON *ping, *rep, *req, *clock;
        const cJSON *d0, *md;
        ping=expect_type(alice.handle,"ping_req");
        d0=cJSON_GetObjectItemCaseSensitive(ping,"d0");
        CHECK(cJSON_IsNumber(d0),"ping_req d0");
        rep=cJSON_CreateObject();
        cJSON_AddStringToObject(rep,"t","pong_req");
        cJSON_AddNumberToObject(rep,"d0",d0->valuedouble);
        send_json(alice.handle,rep);
        cJSON_Delete(ping);
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","tempo_req");
        cJSON_AddNumberToObject(req,"cps",0.5);
        send_json(alice.handle,req);
        clock=expect_type(alice.handle,"clock");
        md=cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(clock,"clock"),"max_delay_ms");
        if (proxy_up) {
            /* Broadband row through the proxy: ~40 ms round trips halve
               to ~20 ms one-way (ceiling). The min filter only ever
               lowers this, so the band is wide on both sides. */
            CHECK(cJSON_IsNumber(md) && md->valuedouble>=5.0 &&
                md->valuedouble<=60.0,"impaired max_delay_ms");
        } else {
            CHECK(cJSON_IsNumber(md) && md->valuedouble>=0,"max_delay_ms");
        }
        cJSON_Delete(clock);
        clock=expect_type(bob.handle,"clock");
        cJSON_Delete(clock);
        /* The sweep applies the scheduled epoch ~1 s later and broadcasts
           again: consume the applied epoch too, so no stray clock frame
           trips a later quiet assertion, and rebase the saved epoch the
           lead checks below compare against. */
        clock=expect_type(alice.handle,"clock");
        {
            const cJSON *ck=cJSON_GetObjectItemCaseSensitive(clock,
                "clock");
            const cJSON *ep=cJSON_IsObject(ck)?
                cJSON_GetObjectItemCaseSensitive(ck,"epoch"):NULL;
            const cJSON *c=cJSON_IsObject(ep)?
                cJSON_GetObjectItemCaseSensitive(ep,"c"):NULL;
            const cJSON *seq=cJSON_IsObject(ck)?
                cJSON_GetObjectItemCaseSensitive(ck,"seq"):NULL;
            CHECK(cJSON_GetArraySize(c)==2,"applied cycle pair");
            CHECK(cJSON_IsNumber(seq),"applied seq");
            clock0_seq=(uint64_t)seq->valuedouble;
            clock0_num=(uint64_t)cJSON_GetArrayItem(c,0)->valuedouble;
            clock0_den=(unsigned)cJSON_GetArrayItem(c,1)->valuedouble;
            clock0_t=(uint64_t)cJSON_GetObjectItemCaseSensitive(ep,
                "t_us")->valuedouble;
            clock0_cps=cJSON_GetObjectItemCaseSensitive(ep,
                "cps")->valuedouble;
            CHECK(clock0_den>=1 && clock0_cps>0,"applied epoch sane");
        }
        cJSON_Delete(clock);
        clock=expect_type(bob.handle,"clock");
        cJSON_Delete(clock);
    }
    /* Signed binary doc_update from Bob arrives at Alice with the sender
       id rewritten. The header member (99) is untrusted: the relayed id
       is Bob's, and the signature binds his key. */
    {
        uint8_t ct[4]={'a','b','c','d'};
        int is_binary=0;
        uint8_t *payload=NULL;
        size_t length=0;
        int found=0;
        send_signed_frame(bob.handle,bob.pk,bob.sk,1,0,99,9,0,ct,
            sizeof(ct));
        for (int i=0;i<10 && !found;i++) {
            CHECK(ws_recv(alice.handle,&is_binary,&payload,&length,10000),
                "bin recv");
            if (is_binary && length>=20) {
                uint32_t member=((uint32_t)payload[4]<<24)|
                    ((uint32_t)payload[5]<<16)|
                    ((uint32_t)payload[6]<<8)|payload[7];
                CHECK(member==2,"member rewrite");
                CHECK(length==20+24+4+16+64 &&
                    memcmp(payload+20+24,"abcd",4)==0,"payload");
                found=1;
            }
            free(payload);
            payload=NULL;
        }
        CHECK(found,"relay");
    }
    /* Kind=2 awareness is room-wide, ephemeral and relay-only: Bob's
       presence reaches Alice with his id rewritten, and a wrong slot is
       refused without relay. */
    {
        uint8_t ct[4]={'p','r','e','s'};
        int is_binary=0, found=0;
        uint8_t *payload=NULL;
        size_t length=0;
        send_signed_frame(bob.handle,bob.pk,bob.sk,2,0xffffu,99,20,0,ct,
            sizeof(ct));
        for (int i=0;i<10 && !found;i++) {
            CHECK(ws_recv(alice.handle,&is_binary,&payload,&length,10000),
                "presence recv");
            if (is_binary && length>=20 && payload[1]==2) {
                uint32_t member=((uint32_t)payload[4]<<24)|
                    ((uint32_t)payload[5]<<16)|
                    ((uint32_t)payload[6]<<8)|payload[7];
                unsigned slot=((unsigned)payload[2]<<8)|payload[3];
                CHECK(member==2,"presence member rewrite");
                CHECK(slot==0xffffu,"presence room-wide slot");
                CHECK(length==20+24+4+16+64 &&
                    memcmp(payload+20+24,"pres",4)==0,"presence payload");
                found=1;
            }
            free(payload);
            payload=NULL;
        }
        CHECK(found,"presence relay");
    }
    {
        uint8_t ct[4]={'b','a','d','s'};
        send_signed_frame(bob.handle,bob.pk,bob.sk,2,0,99,21,0,ct,
            sizeof(ct));
        expect_error(bob.handle,"schema");
        expect_quiet(alice.handle,500);
    }
    /* A flipped ciphertext byte breaks the signature: rejected with an
       error to the sender, never relayed. */
    {
        uint8_t ct[4]={'a','b','c','d'};
        uint8_t raw[128];
        size_t len=build_signed_frame(bob.pk,bob.sk,1,0,2,11,0,ct,
            sizeof(ct),raw);
        raw[20+24]^=0x01;
        CHECK(ws_send(bob.handle,raw,len,1),"tampered send");
        expect_error(bob.handle,"perm");
        expect_quiet(alice.handle,500);
    }
    /* A frame too short to carry a signature is rejected as schema. */
    {
        uint8_t tiny[30]={1,1,0,0,0,0,0,2,0,0,0,9,0,0,0,0,0,0,0,10,
            'a','b','c','d','e','f','g','h','i','j'};
        CHECK(ws_send(bob.handle,tiny,sizeof(tiny),1),"short send");
        expect_error(bob.handle,"schema");
        expect_quiet(alice.handle,500);
    }
    /* Slot ACLs are enforced on relay: Bob may not write Alice's slot 1,
       but Alice may snapshot it. Shared slot 0 stays open to editors. */
    {
        cJSON *create=cJSON_CreateObject();
        cJSON_AddStringToObject(create,"t","slot_create");
        cJSON_AddNumberToObject(create,"slot",1);
        send_json(alice.handle,create);
        msg=expect_type(alice.handle,"slot_created");
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"slot_created");
        cJSON_Delete(msg);
    }
    {
        uint8_t ct[4]={'e','f','g','h'};
        send_signed_frame(bob.handle,bob.pk,bob.sk,1,1,2,12,0,ct,
            sizeof(ct));
        expect_error(bob.handle,"perm");
        expect_quiet(alice.handle,500);
        send_signed_frame(alice.handle,alice.pk,alice.sk,3,1,1,1,0,ct,
            sizeof(ct));
        {
            int is_binary=0, found=0;
            uint8_t *payload=NULL;
            size_t length=0;
            for (int i=0;i<10 && !found;i++) {
                CHECK(ws_recv(bob.handle,&is_binary,&payload,&length,
                    10000),"snap recv");
                if (is_binary && length>=20 && payload[1]==3) {
                    uint32_t member=((uint32_t)payload[4]<<24)|
                        ((uint32_t)payload[5]<<16)|
                        ((uint32_t)payload[6]<<8)|payload[7];
                    CHECK(member==1,"snapshot author");
                    found=1;
                }
                free(payload);
                payload=NULL;
            }
            CHECK(found,"snapshot relay");
        }
    }
    /* Per-slot write ACLs (§13.5): editors write own slots, slot 0 and
       shared slots; slot_create honors owner?/acl?; locked rooms refuse
       joins except the owner's. Alice (member 1) owns the room and slot
       1; Bob (member 2) is an editor. */
    {
        cJSON *create=cJSON_CreateObject();
        cJSON_AddStringToObject(create,"t","slot_create");
        cJSON_AddNumberToObject(create,"slot",2);
        send_json(bob.handle,create);
        msg=expect_type(bob.handle,"slot_created");
        {
            const cJSON *owner=cJSON_GetObjectItemCaseSensitive(msg,
                "owner");
            const cJSON *acl=cJSON_GetObjectItemCaseSensitive(msg,"acl");
            const cJSON *write=cJSON_IsObject(acl)?
                cJSON_GetObjectItemCaseSensitive(acl,"write"):NULL;
            CHECK(cJSON_IsNumber(owner) && owner->valuedouble==2,
                "creator owns slot");
            CHECK(cJSON_IsArray(write) && cJSON_GetArraySize(write)==1 &&
                cJSON_GetArrayItem(write,0)->valuedouble==2,
                "default acl is owner alone");
        }
        cJSON_Delete(msg);
        msg=expect_type(alice.handle,"slot_created");
        cJSON_Delete(msg);
    }
    {
        /* Control-path writes were unenforced; an editor eval on a
           foreign unshared slot is now refused like the binary path. */
        cJSON *req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc","e30");
        send_json(bob.handle,req);
        expect_error(bob.handle,"perm");
    }
    {
        /* The room owner shares slot 1 with Bob; his eval then lands. */
        cJSON *update=cJSON_CreateObject(), *share=cJSON_CreateObject(),
            *list=cJSON_CreateArray(), *got;
        const cJSON *acl, *write;
        cJSON_AddStringToObject(update,"t","slot_update");
        cJSON_AddNumberToObject(update,"slot",1);
        cJSON_AddItemToArray(list,cJSON_CreateNumber(2));
        cJSON_AddItemToObject(share,"write",list);
        cJSON_AddItemToObject(update,"acl",share);
        send_json(alice.handle,update);
        got=expect_type(alice.handle,"slot_updated");
        acl=cJSON_GetObjectItemCaseSensitive(got,"acl");
        write=cJSON_IsObject(acl)?
            cJSON_GetObjectItemCaseSensitive(acl,"write"):NULL;
        CHECK(cJSON_IsArray(write) && cJSON_GetArraySize(write)==1 &&
            cJSON_GetArrayItem(write,0)->valuedouble==2,"share stored");
        cJSON_Delete(got);
        msg=expect_type(bob.handle,"slot_updated");
        cJSON_Delete(msg);
        {
            cJSON *req=cJSON_CreateObject(), *a, *b;
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",1);
            cJSON_AddStringToObject(req,"enc","e30");
            send_json(bob.handle,req);
            a=expect_type(alice.handle,"eval");
            b=expect_type(bob.handle,"eval");
            CHECK(cJSON_GetObjectItemCaseSensitive(a,
                "slot")->valuedouble==1,"shared slot");
            CHECK(cJSON_GetObjectItemCaseSensitive(a,
                "author")->valuedouble==2,"shared author");
            cJSON_Delete(a);
            cJSON_Delete(b);
        }
        /* Sharing is not ownership: Bob still may not moderate. */
        update=cJSON_CreateObject();
        cJSON_AddStringToObject(update,"t","slot_update");
        cJSON_AddNumberToObject(update,"slot",1);
        cJSON_AddTrueToObject(update,"muted");
        send_json(bob.handle,update);
        expect_error(bob.handle,"perm");
    }
    {
        /* Owner assignment: Alice may give Bob slot 3; Bob may not give
           Alice (or anyone) a slot. */
        cJSON *create=cJSON_CreateObject();
        cJSON_AddStringToObject(create,"t","slot_create");
        cJSON_AddNumberToObject(create,"slot",3);
        cJSON_AddNumberToObject(create,"owner",2);
        send_json(alice.handle,create);
        msg=expect_type(alice.handle,"slot_created");
        CHECK(cJSON_GetObjectItemCaseSensitive(msg,
            "owner")->valuedouble==2,"assigned owner");
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"slot_created");
        cJSON_Delete(msg);
        create=cJSON_CreateObject();
        cJSON_AddStringToObject(create,"t","slot_create");
        cJSON_AddNumberToObject(create,"slot",5);
        cJSON_AddNumberToObject(create,"owner",1);
        send_json(bob.handle,create);
        expect_error(bob.handle,"perm");
    }
    {
        /* Listener role: redeem a listener invite, then every write path
           refuses with perm while reads keep working. */
        TestClient leo;
        uint8_t isk[64], ipk[32], iid[16], osig[64], icert[90];
        uint8_t room_bytes[16], msig[64], mad[13+16+16+32];
        char iid_b32[27], ipk_b64[64], osig_b64[128], msig_b64[128];
        cJSON *hello, *welcome, *auth, *join;
        const char *ch;
        size_t chlen=0, outlen=0;
        CHECK(crypto_sign_keypair(ipk,isk)==0,"leo invite keypair");
        randombytes_buf(iid,sizeof(iid));
        CHECK(cp_b32_decode(TEST_ROOM,room_bytes,sizeof(room_bytes),
            &outlen) && outlen==sizeof(room_bytes),"leo room b32");
        memcpy(icert,"tpc-invite-v1",13);
        memcpy(icert+13,room_bytes,16);
        memcpy(icert+13+16,iid,16);
        memcpy(icert+13+16+16,ipk,32);
        icert[13+16+16+32]=2;
        icert[13+16+16+32+1]=0;
        icert[13+16+16+32+2]=0;
        {
            uint64_t exp=(uint64_t)time(NULL)+3600u;
            int k;
            for (k=0;k<8;k++)
                icert[13+16+16+32+3+k]=(uint8_t)(exp>>(56-8*k));
            icert[13+16+16+32+3+8]=0;
            icert[13+16+16+32+3+8+1]=4;
        }
        CHECK(crypto_sign_detached(osig,NULL,icert,sizeof(icert),
            alice.sk)==0,"leo invite sign");
        CHECK(cp_b32_encode(iid,sizeof(iid),iid_b32,sizeof(iid_b32))==26,
            "leo invite b32");
        b64e(ipk,32,ipk_b64,sizeof(ipk_b64));
        b64e(osig,64,osig_b64,sizeof(osig_b64));
        {
            cJSON *create=cJSON_CreateObject();
            cJSON_AddStringToObject(create,"t","invite_create");
            cJSON_AddStringToObject(create,"invite_id",iid_b32);
            cJSON_AddStringToObject(create,"ipk",ipk_b64);
            cJSON_AddNumberToObject(create,"role",2);
            cJSON_AddNumberToObject(create,"epoch",0);
            cJSON_AddNumberToObject(create,"expires",
                (double)((uint64_t)time(NULL)+3600u));
            cJSON_AddNumberToObject(create,"max_uses",4);
            cJSON_AddStringToObject(create,"osig",osig_b64);
            send_json(alice.handle,create);
        }
        usleep(200000);
        memset(&leo,0,sizeof(leo));
        leo.handle=ws_open(url);
        CHECK(leo.handle!=NULL,"leo connect");
        crypto_sign_keypair(leo.pk,leo.sk);
        hello=cJSON_CreateObject();
        {
            cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
            cJSON_AddStringToObject(hello,"t","hello");
            cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
            cJSON_AddItemToObject(hello,"proto",proto);
            cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
            cJSON_AddItemToObject(hello,"caps",caps);
            send_json(leo.handle,hello);
        }
        welcome=expect_type(leo.handle,"welcome");
        ch=require_string(welcome,"challenge");
        CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
            chlen==32,"leo challenge");
        cJSON_Delete(welcome);
        {
            uint8_t m[18+32+26+32];
            cJSON *invite;
            memcpy(m,"tompouce-collab-v1",18);
            memcpy(m+18,challenge,32);
            memcpy(m+18+32,TEST_ROOM,26);
            memcpy(m+18+32+26,leo.pk,32);
            CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                leo.sk)==0,"leo sign");
            memcpy(mad,"tpc-member-v1",13);
            memcpy(mad+13,room_bytes,16);
            memcpy(mad+13+16,iid,16);
            memcpy(mad+13+16+16,leo.pk,32);
            CHECK(crypto_sign_detached(msig,NULL,mad,sizeof(mad),
                isk)==0,"leo msig");
            b64e(leo.pk,32,pk_b64,sizeof(pk_b64));
            b64e(sig,64,sig_b64,sizeof(sig_b64));
            b64e(msig,64,msig_b64,sizeof(msig_b64));
            auth=cJSON_CreateObject();
            cJSON_AddStringToObject(auth,"t","auth");
            cJSON_AddStringToObject(auth,"room",TEST_ROOM);
            cJSON_AddStringToObject(auth,"pk",pk_b64);
            cJSON_AddStringToObject(auth,"sig",sig_b64);
            invite=cJSON_CreateObject();
            cJSON_AddStringToObject(invite,"id",iid_b32);
            cJSON_AddStringToObject(invite,"ipk",ipk_b64);
            cJSON_AddStringToObject(invite,"msig",msig_b64);
            cJSON_AddItemToObject(auth,"invite",invite);
            send_json(leo.handle,auth);
        }
        msg=expect_type(leo.handle,"auth_ok");
        cJSON_Delete(msg);
        join=cJSON_CreateObject();
        cJSON_AddStringToObject(join,"t","join");
        cJSON_AddStringToObject(join,"room",TEST_ROOM);
        send_json(leo.handle,join);
        msg=expect_type(leo.handle,"joined");
        {
            const cJSON *you=cJSON_GetObjectItemCaseSensitive(msg,"you");
            const cJSON *role=cJSON_IsObject(you)?
                cJSON_GetObjectItemCaseSensitive(you,"role"):NULL;
            CHECK(cJSON_IsString(role) && !strcmp(role->valuestring,
                "listener"),"leo is listener");
        }
        cJSON_Delete(msg);
        msg=expect_type(leo.handle,"synced");
        cJSON_Delete(msg);
        {
            cJSON *create=cJSON_CreateObject();
            cJSON_AddStringToObject(create,"t","slot_create");
            cJSON_AddNumberToObject(create,"slot",6);
            send_json(leo.handle,create);
            expect_error(leo.handle,"perm");
        }
        {
            cJSON *req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",0);
            cJSON_AddStringToObject(req,"enc","e30");
            send_json(leo.handle,req);
            expect_error(leo.handle,"perm");
        }
        {
            uint8_t ct[4]={'l','i','s','n'};
            send_signed_frame(leo.handle,leo.pk,leo.sk,1,0,9,31,0,ct,
                sizeof(ct));
            expect_error(leo.handle,"perm");
        }
        {
            cJSON *slider=cJSON_CreateObject();
            cJSON_AddStringToObject(slider,"t","slider");
            cJSON_AddNumberToObject(slider,"slot",0);
            cJSON_AddStringToObject(slider,"enc","e30");
            send_json(leo.handle,slider);
            expect_error(leo.handle,"perm");
        }
        /* Listeners may still publish presence: it relays without
           touching the document store. */
        {
            uint8_t ct[4]={'l','e','o','!'};
            int is_binary=0, found=0;
            uint8_t *payload=NULL;
            size_t length=0;
            send_signed_frame(leo.handle,leo.pk,leo.sk,2,0xffffu,9,32,0,
                ct,sizeof(ct));
            for (int i=0;i<10 && !found;i++) {
                CHECK(ws_recv(alice.handle,&is_binary,&payload,&length,
                    10000),"leo presence recv");
                if (is_binary && length>=20 && payload[1]==2) {
                    unsigned slot=((unsigned)payload[2]<<8)|payload[3];
                    if (slot==0xffffu && length==20+24+4+16+64 &&
                        memcmp(payload+20+24,"leo!",4)==0)
                        found=1;
                }
                free(payload);
                payload=NULL;
            }
            CHECK(found,"listener presence relay");
        }
        {
            cJSON *leave=cJSON_CreateObject();
            cJSON_AddStringToObject(leave,"t","leave");
            send_json(leo.handle,leave);
        }
        client_close(&leo);
    }
    {
        /* Locked rooms refuse joins except the owner's (§7). Gus proves
           admission but is turned away until Alice unlocks. */
        TestClient gus;
        uint8_t gproof[32], gmac[32+26+32];
        cJSON *hello, *welcome, *auth, *join;
        const char *ch;
        size_t chlen=0;
        cJSON *lock=cJSON_CreateObject();
        cJSON_AddStringToObject(lock,"t","room_update");
        cJSON_AddTrueToObject(lock,"locked");
        send_json(alice.handle,lock);
        msg=expect_type(alice.handle,"room_updated");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(msg,"room"),
            "locked")),"locked on");
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"room_updated");
        cJSON_Delete(msg);
        memset(&gus,0,sizeof(gus));
        gus.handle=ws_open(url);
        CHECK(gus.handle!=NULL,"gus connect");
        crypto_sign_keypair(gus.pk,gus.sk);
        hello=cJSON_CreateObject();
        {
            cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
            cJSON_AddStringToObject(hello,"t","hello");
            cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
            cJSON_AddItemToObject(hello,"proto",proto);
            cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
            cJSON_AddItemToObject(hello,"caps",caps);
            send_json(gus.handle,hello);
        }
        welcome=expect_type(gus.handle,"welcome");
        ch=require_string(welcome,"challenge");
        CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
            chlen==32,"gus challenge");
        cJSON_Delete(welcome);
        {
            uint8_t m[18+32+26+32];
            memcpy(m,"tompouce-collab-v1",18);
            memcpy(m+18,challenge,32);
            memcpy(m+18+32,TEST_ROOM,26);
            memcpy(m+18+32+26,gus.pk,32);
            CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                gus.sk)==0,"gus sign");
            memcpy(gmac,challenge,32);
            memcpy(gmac+32,TEST_ROOM,26);
            memcpy(gmac+32+26,gus.pk,32);
            CHECK(crypto_generichash(gproof,sizeof(gproof),gmac,sizeof(gmac),
                admission_key,sizeof(admission_key))==0,"gus proof");
            b64e(gus.pk,32,pk_b64,sizeof(pk_b64));
            b64e(sig,64,sig_b64,sizeof(sig_b64));
            b64e(gproof,32,proof_b64,sizeof(proof_b64));
            auth=cJSON_CreateObject();
            cJSON_AddStringToObject(auth,"t","auth");
            cJSON_AddStringToObject(auth,"room",TEST_ROOM);
            cJSON_AddStringToObject(auth,"pk",pk_b64);
            cJSON_AddStringToObject(auth,"sig",sig_b64);
            cJSON_AddStringToObject(auth,"proof",proof_b64);
            send_json(gus.handle,auth);
        }
        /* Locked rooms reject a non-owner at admission, before an invite
           or resume token can be mutated (§7, private-room hardening).
           Gus proves the admission key but is turned away until Alice
           unlocks; the same challenge then authenticates normally. */
        expect_error(gus.handle,"locked");
        {
            cJSON *unlock=cJSON_CreateObject();
            cJSON_AddStringToObject(unlock,"t","room_update");
            cJSON_AddFalseToObject(unlock,"locked");
            send_json(alice.handle,unlock);
            msg=expect_type(alice.handle,"room_updated");
            cJSON_Delete(msg);
            msg=expect_type(bob.handle,"room_updated");
            cJSON_Delete(msg);
        }
        auth=cJSON_CreateObject();
        cJSON_AddStringToObject(auth,"t","auth");
        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
        cJSON_AddStringToObject(auth,"pk",pk_b64);
        cJSON_AddStringToObject(auth,"sig",sig_b64);
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        send_json(gus.handle,auth);
        msg=expect_type(gus.handle,"auth_ok");
        cJSON_Delete(msg);
        join=cJSON_CreateObject();
        cJSON_AddStringToObject(join,"t","join");
        cJSON_AddStringToObject(join,"room",TEST_ROOM);
        send_json(gus.handle,join);
        msg=expect_type(gus.handle,"joined");
        cJSON_Delete(msg);
        msg=expect_type(gus.handle,"synced");
        cJSON_Delete(msg);
        {
            cJSON *leave=cJSON_CreateObject();
            cJSON_AddStringToObject(leave,"t","leave");
            send_json(gus.handle,leave);
        }
        client_close(&gus);
    }
    /* Resume (§10.4): a bare TCP drop keeps the member; reconnecting with
       the rotate-on-use token re-admits the same member, replays state
       and re-syncs. A consumed token is rejected. */
    {
        uint8_t alice_pk[32], alice_sk[64];
        char *alice_resume=NULL;
        memcpy(alice_pk,alice.pk,sizeof(alice_pk));
        memcpy(alice_sk,alice.sk,sizeof(alice_sk));
        alice_resume=alice.resume;
        alice.resume=NULL;
        /* Bare drop: no leave frame. Bob sees member_left. */
        curl_easy_cleanup(alice.handle);
        alice.handle=NULL;
        msg=expect_type(bob.handle,"member_left");
        cJSON_Delete(msg);
        /* Reconnect with the saved keys and the resume token. */
        alice.handle=ws_open(url);
        CHECK(alice.handle!=NULL,"alice reconnect");
        memcpy(alice.pk,alice_pk,sizeof(alice.pk));
        memcpy(alice.sk,alice_sk,sizeof(alice.sk));
        {
            cJSON *hello=cJSON_CreateObject();
            cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
            cJSON_AddStringToObject(hello,"t","hello");
            cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
            cJSON_AddItemToObject(hello,"proto",proto);
            cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
            cJSON_AddItemToObject(hello,"caps",caps);
            send_json(alice.handle,hello);
        }
        msg=expect_type(alice.handle,"welcome");
        challenge_b64=require_string(msg,"challenge");
        CHECK(cp_b64_decode(challenge_b64,challenge,sizeof(challenge),
            &challenge_len) && challenge_len==32,"resume challenge");
        cJSON_Delete(msg);
        {
            uint8_t m[18+32+26+32];
            cJSON *auth=cJSON_CreateObject();
            memcpy(m,"tompouce-collab-v1",18);
            memcpy(m+18,challenge,32);
            memcpy(m+18+32,TEST_ROOM,26);
            memcpy(m+18+32+26,alice.pk,32);
            CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),alice.sk)==0,
                "resume sign");
            b64e(alice.pk,32,pk_b64,sizeof(pk_b64));
            b64e(sig,64,sig_b64,sizeof(sig_b64));
            cJSON_AddStringToObject(auth,"t","auth");
            cJSON_AddStringToObject(auth,"room",TEST_ROOM);
            cJSON_AddStringToObject(auth,"pk",pk_b64);
            cJSON_AddStringToObject(auth,"sig",sig_b64);
            cJSON_AddStringToObject(auth,"resume",alice_resume);
            send_json(alice.handle,auth);
        }
        msg=expect_type(alice.handle,"auth_ok");
        {
            const char *fresh=require_string(msg,"resume");
            CHECK(strcmp(fresh,alice_resume),"token rotated");
            free(alice.resume);
            alice.resume=malloc(strlen(fresh)+1);
            CHECK(alice.resume!=NULL,"oom");
            memcpy(alice.resume,fresh,strlen(fresh)+1);
        }
        cJSON_Delete(msg);
        {
            cJSON *join=cJSON_CreateObject();
            cJSON_AddStringToObject(join,"t","join");
            cJSON_AddStringToObject(join,"room",TEST_ROOM);
            send_json(alice.handle,join);
        }
        msg=expect_type(alice.handle,"joined");
        {
            const cJSON *you=cJSON_GetObjectItemCaseSensitive(msg,"you");
            const cJSON *member=cJSON_IsObject(you)?
                cJSON_GetObjectItemCaseSensitive(you,"member"):NULL;
            const cJSON *slots=cJSON_GetObjectItemCaseSensitive(msg,
                "slots");
            const cJSON *entry=NULL;
            int saw_shared=0;
            CHECK(cJSON_IsNumber(member) && member->valuedouble==1,
                "same member after resume");
            CHECK(cJSON_IsArray(slots),"joined slots");
            /* The earlier share survives the drop: slot 1 still lists
               Bob in its write ACL with his eval as last_eval. */
            cJSON_ArrayForEach(entry,slots) {
                const cJSON *slot, *acl, *write, *last, *author;
                if (!cJSON_IsObject(entry)) continue;
                slot=cJSON_GetObjectItemCaseSensitive(entry,"slot");
                if (!cJSON_IsNumber(slot) || slot->valuedouble!=1)
                    continue;
                acl=cJSON_GetObjectItemCaseSensitive(entry,"acl");
                write=cJSON_IsObject(acl)?
                    cJSON_GetObjectItemCaseSensitive(acl,"write"):NULL;
                if (cJSON_IsArray(write) &&
                    cJSON_GetArraySize(write)==1 &&
                    cJSON_GetArrayItem(write,0)->valuedouble==2)
                    saw_shared=1;
                last=cJSON_GetObjectItemCaseSensitive(entry,"last_eval");
                author=cJSON_IsObject(last)?
                    cJSON_GetObjectItemCaseSensitive(last,"author"):NULL;
                CHECK(cJSON_IsNumber(author) &&
                    author->valuedouble==2,"replayed author");
            }
            CHECK(saw_shared,"share survives resume");
        }
        cJSON_Delete(msg);
        msg=expect_type(alice.handle,"synced");
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"member_joined");
        cJSON_Delete(msg);
        /* The consumed token is dead: presenting it again fails. */
        {
            TestClient twin;
            cJSON *hello, *welcome, *auth;
            const char *ch;
            size_t chlen=0;
            memset(&twin,0,sizeof(twin));
            twin.handle=ws_open(url);
            CHECK(twin.handle!=NULL,"twin connect");
            memcpy(twin.pk,alice_pk,sizeof(twin.pk));
            memcpy(twin.sk,alice_sk,sizeof(twin.sk));
            hello=cJSON_CreateObject();
            {
                cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
                cJSON_AddStringToObject(hello,"t","hello");
                cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
                cJSON_AddItemToObject(hello,"proto",proto);
                cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
                cJSON_AddItemToObject(hello,"caps",caps);
                send_json(twin.handle,hello);
            }
            welcome=expect_type(twin.handle,"welcome");
            ch=require_string(welcome,"challenge");
            CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
                chlen==32,"twin challenge");
            cJSON_Delete(welcome);
            {
                uint8_t m[18+32+26+32];
                memcpy(m,"tompouce-collab-v1",18);
                memcpy(m+18,challenge,32);
                memcpy(m+18+32,TEST_ROOM,26);
                memcpy(m+18+32+26,twin.pk,32);
                CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                    twin.sk)==0,"twin sign");
                b64e(twin.pk,32,pk_b64,sizeof(pk_b64));
                b64e(sig,64,sig_b64,sizeof(sig_b64));
                auth=cJSON_CreateObject();
                cJSON_AddStringToObject(auth,"t","auth");
                cJSON_AddStringToObject(auth,"room",TEST_ROOM);
                cJSON_AddStringToObject(auth,"pk",pk_b64);
                cJSON_AddStringToObject(auth,"sig",sig_b64);
                /* The token Alice already consumed at resume. */
                cJSON_AddStringToObject(auth,"resume",alice_resume);
                send_json(twin.handle,auth);
            }
            expect_error(twin.handle,"auth");
            client_close(&twin);
        }
        free(alice_resume);
    }
    /* Ping round trip. */
    {
        cJSON *ping=cJSON_CreateObject(), *pong;
        cJSON_AddStringToObject(ping,"t","ping");
        cJSON_AddNumberToObject(ping,"t0",123456789);
        send_json(alice.handle,ping);
        pong=expect_type(alice.handle,"pong");
        CHECK(cJSON_GetObjectItemCaseSensitive(pong,"t0")->valuedouble==
            123456789,"t0");
        cJSON_Delete(pong);
    }
    /* A ping from a wildly skewed clock must not move the room's lead:
       the sample is clock garbage, not delay. The next eval still lands
       within ~2 s instead of hours out. */
    {
        cJSON *ping=cJSON_CreateObject(), *req, *eval;
        const cJSON *cycle;
        double at, act_us, base_us, elapsed;
        cJSON_AddStringToObject(ping,"t","ping");
        cJSON_AddNumberToObject(ping,"t0",
            (double)(welcome_now-10000000u));
        send_json(alice.handle,ping);
        msg=expect_type(alice.handle,"pong");
        cJSON_Delete(msg);
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",0);
        cJSON_AddStringToObject(req,"enc","e30");
        send_json(alice.handle,req);
        eval=expect_type(alice.handle,"eval");
        cycle=cJSON_GetObjectItemCaseSensitive(eval,"at_cycle");
        CHECK(cJSON_GetArraySize(cycle)==2,"skewed eval pair");
        at=cJSON_GetArrayItem(cycle,0)->valuedouble/64.0;
        act_us=(double)clock0_t+((at-(double)clock0_num/
            (double)clock0_den)/clock0_cps)*1000000.0;
        elapsed=(double)(test_now_ms()-welcome_ms)*1000.0;
        base_us=(double)welcome_now+elapsed;
        CHECK(act_us-base_us<=2000000.0,"lead sane after skewed ping");
        CHECK(act_us-base_us>=-1000000.0,"activation not in the past");
        cJSON_Delete(eval);
        msg=expect_type(bob.handle,"eval");
        cJSON_Delete(msg);
    }
    /* Tempo changes bump the clock sequence but not the key epoch: frames
       sealed under epoch 0 keep flowing afterwards. */
    {
        cJSON *tempo=cJSON_CreateObject(), *clock_msg;
        const cJSON *seq;
        uint64_t seq1, seq2;
        uint8_t ct[4]={'q','w','e','r'};
        int is_binary=0, found=0;
        uint8_t *payload=NULL;
        size_t length=0;
        cJSON_AddStringToObject(tempo,"t","tempo_req");
        cJSON_AddNumberToObject(tempo,"cps",1);
        send_json(alice.handle,tempo);
        clock_msg=expect_type(alice.handle,"clock");
        seq=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(
            clock_msg,"clock"),"seq");
        CHECK(cJSON_IsNumber(seq),"clock seq");
        seq1=(uint64_t)seq->valuedouble;
        CHECK(seq1==clock0_seq,"clock unchanged before apply");
        cJSON_Delete(clock_msg);
        /* The scheduled epoch applies on the next sweep; wait it out. */
        usleep(2500000);
        clock_msg=expect_type(alice.handle,"clock");
        seq=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(
            clock_msg,"clock"),"seq");
        seq2=(uint64_t)seq->valuedouble;
        CHECK(seq2==seq1+1,"clock seq bumped once");
        cJSON_Delete(clock_msg);
        msg=expect_type(bob.handle,"clock");
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"clock");
        cJSON_Delete(msg);
        send_signed_frame(bob.handle,bob.pk,bob.sk,1,0,2,13,0,ct,
            sizeof(ct));
        for (int i=0;i<10 && !found;i++) {
            CHECK(ws_recv(alice.handle,&is_binary,&payload,&length,10000),
                "post-tempo recv");
            if (is_binary && length>=20) {
                uint32_t member=((uint32_t)payload[4]<<24)|
                    ((uint32_t)payload[5]<<16)|
                    ((uint32_t)payload[6]<<8)|payload[7];
                CHECK(member==2,"post-tempo author");
                CHECK(length==20+24+4+16+64,"post-tempo payload");
                found=1;
            }
            free(payload);
            payload=NULL;
        }
        CHECK(found,"epoch-0 frame after tempo");
    }
    /* Room policy broadcast: the owner flips the solo override and both
       members see the same room_updated. */
    {
        cJSON *req=cJSON_CreateObject(), *denied=cJSON_CreateObject();
        cJSON *ru;
        const cJSON *room, *off;
        cJSON_AddStringToObject(denied,"t","room_update");
        cJSON_AddBoolToObject(denied,"solos_off",1);
        send_json(bob.handle,denied);
        expect_error(bob.handle,"perm");
        cJSON_AddStringToObject(req,"t","room_update");
        cJSON_AddBoolToObject(req,"solos_off",1);
        send_json(alice.handle,req);
        ru=expect_type(alice.handle,"room_updated");
        room=cJSON_GetObjectItemCaseSensitive(ru,"room");
        off=cJSON_GetObjectItemCaseSensitive(room,"solos_off");
        CHECK(cJSON_IsTrue(off),"solos_off on");
        cJSON_Delete(ru);
        ru=expect_type(bob.handle,"room_updated");
        room=cJSON_GetObjectItemCaseSensitive(ru,"room");
        off=cJSON_GetObjectItemCaseSensitive(room,"solos_off");
        CHECK(cJSON_IsTrue(off),"solos_off on b");
        cJSON_Delete(ru);
    }
    /* The admission proof binds the member key: a proof computed the old
       way (challenge and room only) is rejected, so a challenge relayed
       on plaintext LAN cannot mint membership for another key. */
    {
        TestClient mallory;
        uint8_t m[18+32+26+32], msig[64], mproof[32], mac2[32+26];
        cJSON *auth, *welcome;
        const char *ch;
        size_t chlen=0;
        memset(&mallory,0,sizeof(mallory));
        mallory.handle=ws_open(url);
        CHECK(mallory.handle!=NULL,"mallory connect");
        crypto_sign_keypair(mallory.pk,mallory.sk);
        {
            cJSON *hello=cJSON_CreateObject();
            cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
            cJSON_AddStringToObject(hello,"t","hello");
            cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
            cJSON_AddItemToObject(hello,"proto",proto);
            cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
            cJSON_AddItemToObject(hello,"caps",caps);
            send_json(mallory.handle,hello);
        }
        welcome=expect_type(mallory.handle,"welcome");
        ch=require_string(welcome,"challenge");
        CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
            chlen==32,"mallory challenge");
        cJSON_Delete(welcome);
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,mallory.pk,32);
        CHECK(crypto_sign_detached(msig,NULL,m,sizeof(m),mallory.sk)==0,
            "mallory sign");
        memcpy(mac2,challenge,32);
        memcpy(mac2+32,TEST_ROOM,26);
        CHECK(crypto_generichash(mproof,sizeof(mproof),mac2,sizeof(mac2),
            admission_key,sizeof(admission_key))==0,"mallory old proof");
        b64e(mallory.pk,32,pk_b64,sizeof(pk_b64));
        b64e(msig,64,sig_b64,sizeof(sig_b64));
        b64e(mproof,32,proof_b64,sizeof(proof_b64));
        auth=cJSON_CreateObject();
        cJSON_AddStringToObject(auth,"t","auth");
        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
        cJSON_AddStringToObject(auth,"pk",pk_b64);
        cJSON_AddStringToObject(auth,"sig",sig_b64);
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        send_json(mallory.handle,auth);
        expect_error(mallory.handle,"auth");
        /* Same handshake with the key bound in: admitted. */
        {
            uint8_t mac3[32+26+32];
            memcpy(mac3,challenge,32);
            memcpy(mac3+32,TEST_ROOM,26);
            memcpy(mac3+32+26,mallory.pk,32);
            CHECK(crypto_generichash(mproof,sizeof(mproof),mac3,
                sizeof(mac3),admission_key,sizeof(admission_key))==0,
                "mallory proof");
            b64e(mproof,32,proof_b64,sizeof(proof_b64));
            auth=cJSON_CreateObject();
            cJSON_AddStringToObject(auth,"t","auth");
            cJSON_AddStringToObject(auth,"room",TEST_ROOM);
            cJSON_AddStringToObject(auth,"pk",pk_b64);
            cJSON_AddStringToObject(auth,"sig",sig_b64);
            cJSON_AddStringToObject(auth,"proof",proof_b64);
            send_json(mallory.handle,auth);
        }
        msg=expect_type(mallory.handle,"auth_ok");
        cJSON_Delete(msg);
        {
            cJSON *leave=cJSON_CreateObject();
            cJSON_AddStringToObject(leave,"t","leave");
            send_json(mallory.handle,leave);
        }
        client_close(&mallory);
    }
    /* Owner-managed invites: create, list, redeem, single-use, revoke,
       expiry and listener write bans (§14.2). Alice is the bootstrap
       owner, so her member key signs the certificates. */
    {
        uint8_t isk[64], ipk[32], iid[16], osig[64], icert[90];
        uint8_t room_bytes[16];
        char iid_b32[27], ipk_b64[64], osig_b64[128];
        size_t outlen=0;
        cJSON *create, *list, *invites;
        /* Invite 1: editor, single use. */
        CHECK(crypto_sign_keypair(ipk,isk)==0,"invite keypair");
        randombytes_buf(iid,sizeof(iid));
        CHECK(cp_b32_decode(TEST_ROOM,room_bytes,sizeof(room_bytes),
            &outlen) && outlen==sizeof(room_bytes),"room b32");
        memcpy(icert,"tpc-invite-v1",13);
        memcpy(icert+13,room_bytes,16);
        memcpy(icert+13+16,iid,16);
        memcpy(icert+13+16+16,ipk,32);
        icert[13+16+16+32]=1;
        icert[13+16+16+32+1]=0;
        icert[13+16+16+32+2]=0;
        {
            uint64_t exp=(uint64_t)time(NULL)+3600u;
            int k;
            for (k=0;k<8;k++)
                icert[13+16+16+32+3+k]=(uint8_t)(exp>>(56-8*k));
            icert[13+16+16+32+3+8]=0;
            icert[13+16+16+32+3+8+1]=1;
        }
        CHECK(crypto_sign_detached(osig,NULL,icert,sizeof(icert),
            alice.sk)==0,"invite sign");
        CHECK(cp_b32_encode(iid,sizeof(iid),iid_b32,sizeof(iid_b32))==26,
            "invite b32");
        b64e(ipk,32,ipk_b64,sizeof(ipk_b64));
        b64e(osig,64,osig_b64,sizeof(osig_b64));
        create=cJSON_CreateObject();
        cJSON_AddStringToObject(create,"t","invite_create");
        cJSON_AddStringToObject(create,"invite_id",iid_b32);
        cJSON_AddStringToObject(create,"ipk",ipk_b64);
        cJSON_AddNumberToObject(create,"role",1);
        cJSON_AddNumberToObject(create,"epoch",0);
        cJSON_AddNumberToObject(create,"expires",
            (double)((uint64_t)time(NULL)+3600u));
        cJSON_AddNumberToObject(create,"max_uses",1);
        cJSON_AddStringToObject(create,"osig",osig_b64);
        send_json(alice.handle,create);
        /* Non-owners cannot mint invites. */
        {
            cJSON *denied=cJSON_CreateObject();
            cJSON_AddStringToObject(denied,"t","invite_create");
            cJSON_AddStringToObject(denied,"invite_id",iid_b32);
            cJSON_AddStringToObject(denied,"ipk",ipk_b64);
            cJSON_AddNumberToObject(denied,"role",1);
            cJSON_AddNumberToObject(denied,"epoch",0);
            cJSON_AddNumberToObject(denied,"expires",
                (double)((uint64_t)time(NULL)+3600u));
            cJSON_AddNumberToObject(denied,"max_uses",1);
            cJSON_AddStringToObject(denied,"osig",osig_b64);
            send_json(bob.handle,denied);
            expect_error(bob.handle,"perm");
        }
        list=cJSON_CreateObject();
        cJSON_AddStringToObject(list,"t","invite_list");
        send_json(alice.handle,list);
        {
            cJSON *got=expect_type(alice.handle,"invites");
            cJSON *item=NULL;
            int found=0;
            invites=cJSON_GetObjectItemCaseSensitive(got,"invites");
            CHECK(cJSON_IsArray(invites) &&
                cJSON_GetArraySize(invites)>=1,"invite listed");
            cJSON_ArrayForEach(item,invites) {
                if (cJSON_IsObject(item) &&
                    !strcmp(require_string(item,"id"),iid_b32)) {
                    found=1;
                    break;
                }
            }
            CHECK(found,"invite id listed");
            cJSON_Delete(got);
        }
        /* Carol redeems the invite: auth carries invite{ipk,msig}, no
           preshared proof. The joined frame echoes her certificate. */
        {
            TestClient carol;
            uint8_t msig[64], mad[13+16+16+32];
            char msig_b64[128];
            cJSON *hello, *welcome, *auth, *join;
            const char *ch;
            size_t chlen=0;
            memset(&carol,0,sizeof(carol));
            carol.handle=ws_open(url);
            CHECK(carol.handle!=NULL,"carol connect");
            crypto_sign_keypair(carol.pk,carol.sk);
            hello=cJSON_CreateObject();
            {
                cJSON *proto=cJSON_CreateArray(),
                    *caps=cJSON_CreateArray();
                cJSON_AddStringToObject(hello,"t","hello");
                cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
                cJSON_AddItemToObject(hello,"proto",proto);
                cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
                cJSON_AddItemToObject(hello,"caps",caps);
                send_json(carol.handle,hello);
            }
            welcome=expect_type(carol.handle,"welcome");
            ch=require_string(welcome,"challenge");
            CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
                chlen==32,"carol challenge");
            cJSON_Delete(welcome);
            {
                uint8_t m[18+32+26+32];
                cJSON *invite;
                memcpy(m,"tompouce-collab-v1",18);
                memcpy(m+18,challenge,32);
                memcpy(m+18+32,TEST_ROOM,26);
                memcpy(m+18+32+26,carol.pk,32);
                CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                    carol.sk)==0,"carol sign");
                memcpy(mad,"tpc-member-v1",13);
                memcpy(mad+13,room_bytes,16);
                memcpy(mad+13+16,iid,16);
                memcpy(mad+13+16+16,carol.pk,32);
                CHECK(crypto_sign_detached(msig,NULL,mad,sizeof(mad),
                    isk)==0,"carol msig");
                b64e(carol.pk,32,pk_b64,sizeof(pk_b64));
                b64e(sig,64,sig_b64,sizeof(sig_b64));
                b64e(msig,64,msig_b64,sizeof(msig_b64));
                auth=cJSON_CreateObject();
                cJSON_AddStringToObject(auth,"t","auth");
                cJSON_AddStringToObject(auth,"room",TEST_ROOM);
                cJSON_AddStringToObject(auth,"pk",pk_b64);
                cJSON_AddStringToObject(auth,"sig",sig_b64);
                invite=cJSON_CreateObject();
                cJSON_AddStringToObject(invite,"id",iid_b32);
                cJSON_AddStringToObject(invite,"ipk",ipk_b64);
                cJSON_AddStringToObject(invite,"msig",msig_b64);
                cJSON_AddItemToObject(auth,"invite",invite);
                send_json(carol.handle,auth);
            }
            msg=expect_type(carol.handle,"auth_ok");
            cJSON_Delete(msg);
            join=cJSON_CreateObject();
            cJSON_AddStringToObject(join,"t","join");
            cJSON_AddStringToObject(join,"room",TEST_ROOM);
            send_json(carol.handle,join);
            msg=expect_type(carol.handle,"joined");
            {
                const cJSON *members=cJSON_GetObjectItemCaseSensitive(msg,
                    "members");
                int found=0;
                if (cJSON_IsArray(members)) {
                    const cJSON *e=NULL;
                    cJSON_ArrayForEach(e,members) {
                        const cJSON *cert=cJSON_GetObjectItemCaseSensitive(
                            e,"cert");
                        if (cJSON_IsObject(cert) &&
                            !strcmp(require_string(cert,"id"),iid_b32))
                            found=1;
                    }
                }
                CHECK(found,"carol cert echoed");
            }
            cJSON_Delete(msg);
            msg=expect_type(carol.handle,"synced");
            cJSON_Delete(msg);
            /* Single use: a second redemption of the same invite fails. */
            {
                TestClient dave;
                uint8_t dmsig[64], dmad[13+16+16+32];
                char dmsig_b64[128];
                cJSON *hello, *welcome, *auth;
                const char *ch;
                size_t chlen=0;
                memset(&dave,0,sizeof(dave));
                dave.handle=ws_open(url);
                CHECK(dave.handle!=NULL,"dave connect");
                crypto_sign_keypair(dave.pk,dave.sk);
                hello=cJSON_CreateObject();
                {
                    cJSON *proto=cJSON_CreateArray(),
                        *caps=cJSON_CreateArray();
                    cJSON_AddStringToObject(hello,"t","hello");
                    cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
                    cJSON_AddItemToObject(hello,"proto",proto);
                    cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
                    cJSON_AddItemToObject(hello,"caps",caps);
                    send_json(dave.handle,hello);
                }
                welcome=expect_type(dave.handle,"welcome");
                ch=require_string(welcome,"challenge");
                CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),
                    &chlen) && chlen==32,"dave challenge");
                cJSON_Delete(welcome);
                {
                    uint8_t m[18+32+26+32];
                    cJSON *invite;
                    memcpy(m,"tompouce-collab-v1",18);
                    memcpy(m+18,challenge,32);
                    memcpy(m+18+32,TEST_ROOM,26);
                    memcpy(m+18+32+26,dave.pk,32);
                    CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                        dave.sk)==0,"dave sign");
                    memcpy(dmad,"tpc-member-v1",13);
                    memcpy(dmad+13,room_bytes,16);
                    memcpy(dmad+13+16,iid,16);
                    memcpy(dmad+13+16+16,dave.pk,32);
                    CHECK(crypto_sign_detached(dmsig,NULL,dmad,
                        sizeof(dmad),isk)==0,"dave msig");
                    b64e(dave.pk,32,pk_b64,sizeof(pk_b64));
                    b64e(sig,64,sig_b64,sizeof(sig_b64));
                    b64e(dmsig,64,dmsig_b64,sizeof(dmsig_b64));
                    auth=cJSON_CreateObject();
                    cJSON_AddStringToObject(auth,"t","auth");
                    cJSON_AddStringToObject(auth,"room",TEST_ROOM);
                    cJSON_AddStringToObject(auth,"pk",pk_b64);
                    cJSON_AddStringToObject(auth,"sig",sig_b64);
                    invite=cJSON_CreateObject();
                    cJSON_AddStringToObject(invite,"id",iid_b32);
                    cJSON_AddStringToObject(invite,"ipk",ipk_b64);
                    cJSON_AddStringToObject(invite,"msig",dmsig_b64);
                    cJSON_AddItemToObject(auth,"invite",invite);
                    send_json(dave.handle,auth);
                }
                expect_error(dave.handle,"invite_invalid");
                client_close(&dave);
            }
            /* Revoked invites fail even with fresh uses left: create a
               second invite, revoke it, then redeem. */
            {
                uint8_t isk2[64], ipk2[32], iid2[16], osig2[64],
                    icert2[90];
                char iid2_b32[27], ipk2_b64[64], osig2_b64[128];
                cJSON *create2, *revoke;
                CHECK(crypto_sign_keypair(ipk2,isk2)==0,"invite2 keypair");
                randombytes_buf(iid2,sizeof(iid2));
                memcpy(icert2,"tpc-invite-v1",13);
                memcpy(icert2+13,room_bytes,16);
                memcpy(icert2+13+16,iid2,16);
                memcpy(icert2+13+16+16,ipk2,32);
                icert2[13+16+16+32]=1;
                icert2[13+16+16+32+1]=0;
                icert2[13+16+16+32+2]=0;
                {
                    uint64_t exp=(uint64_t)time(NULL)+3600u;
                    int k;
                    for (k=0;k<8;k++)
                        icert2[13+16+16+32+3+k]=
                            (uint8_t)(exp>>(56-8*k));
                    icert2[13+16+16+32+3+8]=0;
                    icert2[13+16+16+32+3+8+1]=4;
                }
                CHECK(crypto_sign_detached(osig2,NULL,icert2,
                    sizeof(icert2),alice.sk)==0,"invite2 sign");
                CHECK(cp_b32_encode(iid2,sizeof(iid2),iid2_b32,
                    sizeof(iid2_b32))==26,"invite2 b32");
                b64e(ipk2,32,ipk2_b64,sizeof(ipk2_b64));
                b64e(osig2,64,osig2_b64,sizeof(osig2_b64));
                create2=cJSON_CreateObject();
                cJSON_AddStringToObject(create2,"t","invite_create");
                cJSON_AddStringToObject(create2,"invite_id",iid2_b32);
                cJSON_AddStringToObject(create2,"ipk",ipk2_b64);
                cJSON_AddNumberToObject(create2,"role",1);
                cJSON_AddNumberToObject(create2,"epoch",0);
                cJSON_AddNumberToObject(create2,"expires",
                    (double)((uint64_t)time(NULL)+3600u));
                cJSON_AddNumberToObject(create2,"max_uses",4);
                cJSON_AddStringToObject(create2,"osig",osig2_b64);
                send_json(alice.handle,create2);
                usleep(200000);
                revoke=cJSON_CreateObject();
                cJSON_AddStringToObject(revoke,"t","invite_revoke");
                cJSON_AddStringToObject(revoke,"invite_id",iid2_b32);
                send_json(alice.handle,revoke);
                usleep(200000);
                {
                    TestClient erin;
                    uint8_t emsig[64], emad[13+16+16+32];
                    char emsig_b64[128];
                    cJSON *hello, *welcome, *auth;
                    const char *ch;
                    size_t chlen=0;
                    memset(&erin,0,sizeof(erin));
                    erin.handle=ws_open(url);
                    CHECK(erin.handle!=NULL,"erin connect");
                    crypto_sign_keypair(erin.pk,erin.sk);
                    hello=cJSON_CreateObject();
                    {
                        cJSON *proto=cJSON_CreateArray(),
                            *caps=cJSON_CreateArray();
                        cJSON_AddStringToObject(hello,"t","hello");
                        cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
                        cJSON_AddItemToObject(hello,"proto",proto);
                        cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
                        cJSON_AddItemToObject(hello,"caps",caps);
                        send_json(erin.handle,hello);
                    }
                    welcome=expect_type(erin.handle,"welcome");
                    ch=require_string(welcome,"challenge");
                    CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),
                        &chlen) && chlen==32,"erin challenge");
                    cJSON_Delete(welcome);
                    {
                        uint8_t m[18+32+26+32];
                        cJSON *invite;
                        memcpy(m,"tompouce-collab-v1",18);
                        memcpy(m+18,challenge,32);
                        memcpy(m+18+32,TEST_ROOM,26);
                        memcpy(m+18+32+26,erin.pk,32);
                        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                            erin.sk)==0,"erin sign");
                        memcpy(emad,"tpc-member-v1",13);
                        memcpy(emad+13,room_bytes,16);
                        memcpy(emad+13+16,iid2,16);
                        memcpy(emad+13+16+16,erin.pk,32);
                        CHECK(crypto_sign_detached(emsig,NULL,emad,
                            sizeof(emad),isk2)==0,"erin msig");
                        b64e(erin.pk,32,pk_b64,sizeof(pk_b64));
                        b64e(sig,64,sig_b64,sizeof(sig_b64));
                        b64e(emsig,64,emsig_b64,sizeof(emsig_b64));
                        auth=cJSON_CreateObject();
                        cJSON_AddStringToObject(auth,"t","auth");
                        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
                        cJSON_AddStringToObject(auth,"pk",pk_b64);
                        cJSON_AddStringToObject(auth,"sig",sig_b64);
                        invite=cJSON_CreateObject();
                        cJSON_AddStringToObject(invite,"id",iid2_b32);
                        cJSON_AddStringToObject(invite,"ipk",ipk2_b64);
                        cJSON_AddStringToObject(invite,"msig",emsig_b64);
                        cJSON_AddItemToObject(auth,"invite",invite);
                        send_json(erin.handle,auth);
                    }
                    expect_error(erin.handle,"invite_invalid");
                    client_close(&erin);
                }
            }
            /* Listener invites redeem but may not write: eval_req and
               binary frames are both refused with perm. */
            {
                uint8_t isk3[64], ipk3[32], iid3[16], osig3[64],
                    icert3[90];
                char iid3_b32[27], ipk3_b64[64], osig3_b64[128];
                cJSON *create3;
                TestClient fred;
                uint8_t fmsig[64], fmad[13+16+16+32];
                char fmsig_b64[128];
                CHECK(crypto_sign_keypair(ipk3,isk3)==0,"invite3 keypair");
                randombytes_buf(iid3,sizeof(iid3));
                memcpy(icert3,"tpc-invite-v1",13);
                memcpy(icert3+13,room_bytes,16);
                memcpy(icert3+13+16,iid3,16);
                memcpy(icert3+13+16+16,ipk3,32);
                icert3[13+16+16+32]=2;
                icert3[13+16+16+32+1]=0;
                icert3[13+16+16+32+2]=0;
                {
                    uint64_t exp=(uint64_t)time(NULL)+3600u;
                    int k;
                    for (k=0;k<8;k++)
                        icert3[13+16+16+32+3+k]=
                            (uint8_t)(exp>>(56-8*k));
                    icert3[13+16+16+32+3+8]=0;
                    icert3[13+16+16+32+3+8+1]=4;
                }
                CHECK(crypto_sign_detached(osig3,NULL,icert3,
                    sizeof(icert3),alice.sk)==0,"invite3 sign");
                CHECK(cp_b32_encode(iid3,sizeof(iid3),iid3_b32,
                    sizeof(iid3_b32))==26,"invite3 b32");
                b64e(ipk3,32,ipk3_b64,sizeof(ipk3_b64));
                b64e(osig3,64,osig3_b64,sizeof(osig3_b64));
                create3=cJSON_CreateObject();
                cJSON_AddStringToObject(create3,"t","invite_create");
                cJSON_AddStringToObject(create3,"invite_id",iid3_b32);
                cJSON_AddStringToObject(create3,"ipk",ipk3_b64);
                cJSON_AddNumberToObject(create3,"role",2);
                cJSON_AddNumberToObject(create3,"epoch",0);
                cJSON_AddNumberToObject(create3,"expires",
                    (double)((uint64_t)time(NULL)+3600u));
                cJSON_AddNumberToObject(create3,"max_uses",4);
                cJSON_AddStringToObject(create3,"osig",osig3_b64);
                send_json(alice.handle,create3);
                usleep(200000);
                memset(&fred,0,sizeof(fred));
                fred.handle=ws_open(url);
                CHECK(fred.handle!=NULL,"fred connect");
                crypto_sign_keypair(fred.pk,fred.sk);
                {
                    cJSON *hello=cJSON_CreateObject(),
                        *welcome, *auth, *join;
                    const char *ch;
                    size_t chlen=0;
                    cJSON *proto=cJSON_CreateArray(),
                        *caps=cJSON_CreateArray();
                    cJSON_AddStringToObject(hello,"t","hello");
                    cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
                    cJSON_AddItemToObject(hello,"proto",proto);
                    cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
                    cJSON_AddItemToObject(hello,"caps",caps);
                    send_json(fred.handle,hello);
                    welcome=expect_type(fred.handle,"welcome");
                    ch=require_string(welcome,"challenge");
                    CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),
                        &chlen) && chlen==32,"fred challenge");
                    cJSON_Delete(welcome);
                    {
                        uint8_t m[18+32+26+32];
                        cJSON *invite;
                        memcpy(m,"tompouce-collab-v1",18);
                        memcpy(m+18,challenge,32);
                        memcpy(m+18+32,TEST_ROOM,26);
                        memcpy(m+18+32+26,fred.pk,32);
                        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                            fred.sk)==0,"fred sign");
                        memcpy(fmad,"tpc-member-v1",13);
                        memcpy(fmad+13,room_bytes,16);
                        memcpy(fmad+13+16,iid3,16);
                        memcpy(fmad+13+16+16,fred.pk,32);
                        CHECK(crypto_sign_detached(fmsig,NULL,fmad,
                            sizeof(fmad),isk3)==0,"fred msig");
                        b64e(fred.pk,32,pk_b64,sizeof(pk_b64));
                        b64e(sig,64,sig_b64,sizeof(sig_b64));
                        b64e(fmsig,64,fmsig_b64,sizeof(fmsig_b64));
                        auth=cJSON_CreateObject();
                        cJSON_AddStringToObject(auth,"t","auth");
                        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
                        cJSON_AddStringToObject(auth,"pk",pk_b64);
                        cJSON_AddStringToObject(auth,"sig",sig_b64);
                        invite=cJSON_CreateObject();
                        cJSON_AddStringToObject(invite,"id",iid3_b32);
                        cJSON_AddStringToObject(invite,"ipk",ipk3_b64);
                        cJSON_AddStringToObject(invite,"msig",fmsig_b64);
                        cJSON_AddItemToObject(auth,"invite",invite);
                        send_json(fred.handle,auth);
                    }
                    msg=expect_type(fred.handle,"auth_ok");
                    cJSON_Delete(msg);
                    join=cJSON_CreateObject();
                    cJSON_AddStringToObject(join,"t","join");
                    cJSON_AddStringToObject(join,"room",TEST_ROOM);
                    send_json(fred.handle,join);
                    msg=expect_type(fred.handle,"joined");
                    cJSON_Delete(msg);
                    msg=expect_type(fred.handle,"synced");
                    cJSON_Delete(msg);
                    {
                        cJSON *req=cJSON_CreateObject();
                        cJSON_AddStringToObject(req,"t","eval_req");
                        cJSON_AddNumberToObject(req,"slot",0);
                        cJSON_AddStringToObject(req,"enc","e30");
                        send_json(fred.handle,req);
                        expect_error(fred.handle,"perm");
                    }
                    {
                        uint8_t ct[4]={'x','y','z','w'};
                        send_signed_frame(fred.handle,fred.pk,fred.sk,
                            1,0,3,21,0,ct,sizeof(ct));
                        expect_error(fred.handle,"perm");
                    }
                    {
                        cJSON *leave=cJSON_CreateObject();
                        cJSON_AddStringToObject(leave,"t","leave");
                        send_json(fred.handle,leave);
                    }
                    client_close(&fred);
                }
            }
            {
                cJSON *leave=cJSON_CreateObject();
                cJSON_AddStringToObject(leave,"t","leave");
                send_json(carol.handle,leave);
            }
            client_close(&carol);
        }
    }
    /* Opaque store (§10, --state-dir): the room survives a director
       restart. Mutate, wait out the 1 Hz flush, crash (SIGKILL: no clean
       shutdown), respawn, and verify the room, ACLs, last_evals, invites
       and policy all come back; a single-use invite stays redeemable.
       Then mutate again, SIGTERM at once (proving the shutdown flush),
       and verify that too. */
    {
        uint8_t isk[64], ipk[32], iid[16], osig[64], icert[90];
        uint8_t room_bytes[16];
        char iid_b32[27], ipk_b64[64], osig_b64[128];
        size_t outlen=0;
        char statepath[192], key_b64[64], key_raw[32];
        struct stat st;
        /* Bob evals the shared slot: refreshes last_eval. */
        {
            cJSON *req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",1);
            cJSON_AddStringToObject(req,"enc","e30");
            send_json(bob.handle,req);
            msg=expect_type(alice.handle,"eval");
            cJSON_Delete(msg);
            msg=expect_type(bob.handle,"eval");
            cJSON_Delete(msg);
        }
        /* Alice stores a snapshot plus a log frame on slot 1. */
        {
            uint8_t ct[4]={'s','n','a','p'};
            send_signed_frame(alice.handle,alice.pk,alice.sk,3,1,1,41,
                0,ct,sizeof(ct));
            usleep(200000);
            ct[0]='l'; ct[1]='o'; ct[2]='g'; ct[3]='1';
            send_signed_frame(alice.handle,alice.pk,alice.sk,1,1,1,42,
                0,ct,sizeof(ct));
            usleep(200000);
        }
        /* Policy: quantum [1,4], smaller cap, solos off. */
        {
            cJSON *req=cJSON_CreateObject(), *quantum=cJSON_CreateArray();
            cJSON_AddStringToObject(req,"t","room_update");
            cJSON_AddItemToArray(quantum,cJSON_CreateNumber(1));
            cJSON_AddItemToArray(quantum,cJSON_CreateNumber(4));
            cJSON_AddItemToObject(req,"quantum",quantum);
            cJSON_AddNumberToObject(req,"max_members",8);
            cJSON_AddTrueToObject(req,"solos_off");
            send_json(alice.handle,req);
            msg=expect_type(alice.handle,"room_updated");
            cJSON_Delete(msg);
            msg=expect_type(bob.handle,"room_updated");
            cJSON_Delete(msg);
        }
        /* A fresh single-use editor invite, confirmed via the list. */
        CHECK(crypto_sign_keypair(ipk,isk)==0,"store invite keypair");
        randombytes_buf(iid,sizeof(iid));
        CHECK(cp_b32_decode(TEST_ROOM,room_bytes,sizeof(room_bytes),
            &outlen) && outlen==sizeof(room_bytes),"store room b32");
        memcpy(icert,"tpc-invite-v1",13);
        memcpy(icert+13,room_bytes,16);
        memcpy(icert+13+16,iid,16);
        memcpy(icert+13+16+16,ipk,32);
        icert[13+16+16+32]=1;
        icert[13+16+16+32+1]=0;
        icert[13+16+16+32+2]=0;
        {
            uint64_t exp=(uint64_t)time(NULL)+3600u;
            int k;
            for (k=0;k<8;k++)
                icert[13+16+16+32+3+k]=(uint8_t)(exp>>(56-8*k));
            icert[13+16+16+32+3+8]=0;
            icert[13+16+16+32+3+8+1]=1;
        }
        CHECK(crypto_sign_detached(osig,NULL,icert,sizeof(icert),
            alice.sk)==0,"store invite sign");
        CHECK(cp_b32_encode(iid,sizeof(iid),iid_b32,sizeof(iid_b32))==26,
            "store invite b32");
        b64e(ipk,32,ipk_b64,sizeof(ipk_b64));
        b64e(osig,64,osig_b64,sizeof(osig_b64));
        {
            cJSON *create=cJSON_CreateObject();
            cJSON_AddStringToObject(create,"t","invite_create");
            cJSON_AddStringToObject(create,"invite_id",iid_b32);
            cJSON_AddStringToObject(create,"ipk",ipk_b64);
            cJSON_AddNumberToObject(create,"role",1);
            cJSON_AddNumberToObject(create,"epoch",0);
            cJSON_AddNumberToObject(create,"expires",
                (double)((uint64_t)time(NULL)+3600u));
            cJSON_AddNumberToObject(create,"max_uses",1);
            cJSON_AddStringToObject(create,"osig",osig_b64);
            send_json(alice.handle,create);
        }
        {
            cJSON *list=cJSON_CreateObject(), *got;
            const cJSON *invs, *e=NULL;
            int found=0;
            cJSON_AddStringToObject(list,"t","invite_list");
            send_json(alice.handle,list);
            got=expect_type(alice.handle,"invites");
            invs=cJSON_GetObjectItemCaseSensitive(got,"invites");
            CHECK(cJSON_IsArray(invs),"invites array");
            cJSON_ArrayForEach(e,invs) {
                if (cJSON_IsObject(e) &&
                    !strcmp(require_string(e,"id"),iid_b32)) {
                    const cJSON *uses=cJSON_GetObjectItemCaseSensitive(e,
                        "uses");
                    CHECK(cJSON_IsNumber(uses) && uses->valuedouble==0,
                        "uses preserved at 0");
                    found=1;
                    break;
                }
            }
            CHECK(found,"store invite listed");
            cJSON_Delete(got);
        }
        /* Let the 1 Hz sweep flush, then crash (no clean shutdown).
           Poll the file itself so the test does not depend on sweep
           phase: the invite id must be on disk before the kill. */
        {
            char fpath[192];
            int tries, flushed=0;
            snprintf(fpath,sizeof(fpath),"%s/%s.json",test_statedir,
                TEST_ROOM);
            for (tries=0;tries<150 && !flushed;tries++) {
                FILE *f=fopen(fpath,"rb");
                if (f) {
                    long n=0;
                    char *buf=NULL;
                    if (fseek(f,0,SEEK_END)==0 &&
                        (n=ftell(f))>0 && n<4*1024*1024 &&
                        fseek(f,0,SEEK_SET)==0) {
                        buf=malloc((size_t)n+1);
                        if (buf && fread(buf,1,(size_t)n,f)==(size_t)n) {
                            buf[n]=0;
                            if (strstr(buf,iid_b32)) flushed=1;
                        }
                        free(buf);
                    }
                    fclose(f);
                }
                if (!flushed) usleep(100000);
            }
            if (!flushed) {
                struct stat st;
                fprintf(stderr,"invite not flushed: file %s: %s\n",
                    fpath, stat(fpath,&st)==0 ? "present (stale?)" :
                    "missing");
                if (kill(test_child,0)!=0)
                    fprintf(stderr,"invite not flushed: director gone\n");
            }
            CHECK(flushed,"invite flushed before crash");
        }
        CHECK(test_child>0,"director child");
        kill(test_child,SIGKILL);
        waitpid(test_child,NULL,0);
        test_child=-1;
        {
            pid_t pid=fork();
            CHECK(pid>=0,"respawn fork");
            if (pid==0) {
                char addr[64];
                snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
                execl(binary,"tompouce-director","--listen",addr,
                    "--admission-key-file",keypath,
                    "--state-dir",test_statedir,(char *)NULL);
                _exit(127);
            }
            test_child=pid;
        }
        wait_ready(url);
        /* The store file exists, is locked down, and never holds the
           room key (only sealed blobs and public keys). */
        snprintf(statepath,sizeof(statepath),"%s/%s.json",test_statedir,
            TEST_ROOM);
        CHECK(stat(statepath,&st)==0,"state file exists");
        CHECK((st.st_mode&0777)==0600,"state file 0600");
        {
            FILE *f=fopen(statepath,"rb");
            char *text;
            long n;
            CHECK(f!=NULL,"state readable");
            CHECK(fseek(f,0,SEEK_END)==0,"state seek");
            n=ftell(f);
            CHECK(n>100 && n<64*1024*1024,"state sane size");
            CHECK(fseek(f,0,SEEK_SET)==0,"state rewind");
            text=malloc((size_t)n+1);
            CHECK(text!=NULL,"oom");
            CHECK(fread(text,1,(size_t)n,f)==(size_t)n,"state read");
            fclose(f);
            text[n]=0;
            memset(key_raw,0x5a,sizeof(key_raw));
            {
                /* The raw room key must appear nowhere in the file. */
                size_t k;
                int found=0;
                for (k=0;k+sizeof(key_raw)<=(size_t)n;k++) {
                    if (!memcmp(text+k,key_raw,sizeof(key_raw))) {
                        found=1;
                        break;
                    }
                }
                CHECK(!found,"no raw room key");
            }
            b64e((uint8_t *)key_raw,sizeof(key_raw),key_b64,
                sizeof(key_b64));
            CHECK(strstr(text,key_b64)==NULL,"no b64 room key");
            free(text);
        }
        /* Both connections died with the process. Alice reclaims her
           room as owner; the opk is unchanged so pins still match. */
        curl_easy_cleanup(alice.handle);
        alice.handle=NULL;
        curl_easy_cleanup(bob.handle);
        bob.handle=NULL;
        msg=client_rejoin(&alice.handle,url,alice.pk,alice.sk,1,
            admission_key);
        {
            const cJSON *room=cJSON_GetObjectItemCaseSensitive(msg,"room");
            const cJSON *opk=cJSON_IsObject(room)?
                cJSON_GetObjectItemCaseSensitive(room,"opk"):NULL;
            const cJSON *you=cJSON_GetObjectItemCaseSensitive(msg,"you");
            const cJSON *member=cJSON_IsObject(you)?
                cJSON_GetObjectItemCaseSensitive(you,"member"):NULL;
            const cJSON *slots=cJSON_GetObjectItemCaseSensitive(msg,
                "slots");
            const cJSON *e=NULL;
            char opk_b64[64];
            int saw1=0, saw2=0, saw3=0;
            b64e(alice.pk,32,opk_b64,sizeof(opk_b64));
            CHECK(cJSON_IsString(opk) && !strcmp(opk->valuestring,
                opk_b64),"opk survives restart");
            CHECK(cJSON_IsNumber(member) && member->valuedouble==1,
                "owner is member 1");
            CHECK(cJSON_IsArray(slots),"slots replayed");
            cJSON_ArrayForEach(e,slots) {
                const cJSON *slot, *owner, *acl, *wlist, *last, *author,
                    *name;
                if (!cJSON_IsObject(e)) continue;
                slot=cJSON_GetObjectItemCaseSensitive(e,"slot");
                if (!cJSON_IsNumber(slot)) continue;
                if (slot->valuedouble==1) {
                    saw1=1;
                    owner=cJSON_GetObjectItemCaseSensitive(e,"owner");
                    CHECK(cJSON_IsNumber(owner) &&
                        owner->valuedouble==1,"slot 1 owner kept");
                    acl=cJSON_GetObjectItemCaseSensitive(e,"acl");
                    wlist=cJSON_IsObject(acl)?
                        cJSON_GetObjectItemCaseSensitive(acl,"write"):NULL;
                    CHECK(cJSON_IsArray(wlist) &&
                        cJSON_GetArraySize(wlist)==1 &&
                        cJSON_GetArrayItem(wlist,0)->valuedouble==2,
                        "slot 1 share kept");
                    last=cJSON_GetObjectItemCaseSensitive(e,"last_eval");
                    author=cJSON_IsObject(last)?
                        cJSON_GetObjectItemCaseSensitive(last,"author"):
                        NULL;
                    CHECK(cJSON_IsNumber(author) &&
                        author->valuedouble==2,"slot 1 last author kept");
                }
                if (slot->valuedouble==2) {
                    owner=cJSON_GetObjectItemCaseSensitive(e,"owner");
                    name=cJSON_GetObjectItemCaseSensitive(e,"slot_name");
                    CHECK(cJSON_IsNumber(owner) &&
                        owner->valuedouble==2,"slot 2 owner kept");
                    CHECK(!cJSON_IsString(name),"slot 2 still unnamed");
                    saw2=1;
                }
                if (slot->valuedouble==3) saw3=1;
            }
            if (!(saw1 && saw2 && saw3)) {
                char *dump=cJSON_PrintUnformatted(msg);
                fprintf(stderr,"joined after restart: %s\n",
                    dump?dump:"null");
                free(dump);
            }
            CHECK(saw1 && saw2 && saw3,"all slots replayed");
            {
                const cJSON *room2=cJSON_GetObjectItemCaseSensitive(msg,
                    "room");
                const cJSON *quantum=cJSON_IsObject(room2)?
                    cJSON_GetObjectItemCaseSensitive(room2,"quantum"):NULL;
                const cJSON *maxm=cJSON_IsObject(room2)?
                    cJSON_GetObjectItemCaseSensitive(room2,"max_members"):
                    NULL;
                const cJSON *solos=cJSON_IsObject(room2)?
                    cJSON_GetObjectItemCaseSensitive(room2,"solos_off"):
                    NULL;
                const cJSON *locked=cJSON_IsObject(room2)?
                    cJSON_GetObjectItemCaseSensitive(room2,"locked"):NULL;
                CHECK(cJSON_IsArray(quantum) &&
                    cJSON_GetArraySize(quantum)==2 &&
                    cJSON_GetArrayItem(quantum,0)->valuedouble==1 &&
                    cJSON_GetArrayItem(quantum,1)->valuedouble==4,
                    "quantum kept");
                CHECK(cJSON_IsNumber(maxm) && maxm->valuedouble==8,
                    "max_members kept");
                CHECK(cJSON_IsTrue(solos),"solos_off kept");
                CHECK(!cJSON_IsTrue(locked),"unlocked kept");
            }
        }
        cJSON_Delete(msg);
        /* Binary replay streams the stored snapshot and log first. */
        {
            int is_binary=0, found_snap=0, found_log=0, guard=0;
            uint8_t *payload=NULL;
            size_t length=0;
            while (guard++<30 && (!found_snap || !found_log)) {
                CHECK(ws_recv(alice.handle,&is_binary,&payload,&length,
                    10000),"replay recv");
                if (is_binary && length>=20) {
                    unsigned slot=((unsigned)payload[2]<<8)|payload[3];
                    if (slot==1 && payload[1]==3) found_snap=1;
                    if (slot==1 && payload[1]==1) found_log=1;
                } else if (!is_binary && payload) {
                    cJSON *frame=cJSON_ParseWithLength(
                        (const char *)payload,length);
                    const cJSON *t=frame?
                        cJSON_GetObjectItemCaseSensitive(frame,"t"):NULL;
                    if (cJSON_IsString(t) &&
                        !strcmp(t->valuestring,"synced")) {
                        cJSON_Delete(frame);
                        free(payload);
                        payload=NULL;
                        break;
                    }
                    cJSON_Delete(frame);
                }
                free(payload);
                payload=NULL;
            }
            CHECK(found_snap,"snapshot replayed");
            CHECK(found_log,"log tail replayed");
            msg=expect_type(alice.handle,"synced");
            cJSON_Delete(msg);
        }
        /* The persisted invite list round-trips (uses still 0). */
        {
            cJSON *list=cJSON_CreateObject(), *got;
            const cJSON *invs, *e;
            int found=0;
            cJSON_AddStringToObject(list,"t","invite_list");
            send_json(alice.handle,list);
            got=expect_type(alice.handle,"invites");
            invs=cJSON_GetObjectItemCaseSensitive(got,"invites");
            CHECK(cJSON_IsArray(invs),"invites array post-restart");
            cJSON_ArrayForEach(e,invs) {
                const cJSON *uses;
                if (!cJSON_IsObject(e) ||
                    strcmp(require_string(e,"id"),iid_b32))
                    continue;
                uses=cJSON_GetObjectItemCaseSensitive(e,"uses");
                CHECK(cJSON_IsNumber(uses) && uses->valuedouble==0,
                    "uses preserved at 0");
                found=1;
                break;
            }
            if (!found) {
                char *dump=cJSON_PrintUnformatted(got);
                fprintf(stderr,"invites post-restart: %s\n",
                    dump?dump:"null");
                free(dump);
            }
            CHECK(found,"invite survives restart");
            cJSON_Delete(got);
        }
        /* The pre-crash invite still redeems exactly once. */
        {
            TestClient gary;
            uint8_t msig[64], mad[13+16+16+32];
            char msig_b64[128];
            cJSON *hello, *welcome, *auth, *join;
            const char *ch;
            size_t chlen=0;
            memset(&gary,0,sizeof(gary));
            gary.handle=ws_open(url);
            CHECK(gary.handle!=NULL,"gary connect");
            crypto_sign_keypair(gary.pk,gary.sk);
            hello=cJSON_CreateObject();
            {
                cJSON *proto=cJSON_CreateArray(), *caps=cJSON_CreateArray();
                cJSON_AddStringToObject(hello,"t","hello");
                cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
                cJSON_AddItemToObject(hello,"proto",proto);
                cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
                cJSON_AddItemToObject(hello,"caps",caps);
                send_json(gary.handle,hello);
            }
            welcome=expect_type(gary.handle,"welcome");
            ch=require_string(welcome,"challenge");
            CHECK(cp_b64_decode(ch,challenge,sizeof(challenge),&chlen) &&
                chlen==32,"gary challenge");
            cJSON_Delete(welcome);
            {
                uint8_t m[18+32+26+32];
                cJSON *invite;
                memcpy(m,"tompouce-collab-v1",18);
                memcpy(m+18,challenge,32);
                memcpy(m+18+32,TEST_ROOM,26);
                memcpy(m+18+32+26,gary.pk,32);
                CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),
                    gary.sk)==0,"gary sign");
                memcpy(mad,"tpc-member-v1",13);
                memcpy(mad+13,room_bytes,16);
                memcpy(mad+13+16,iid,16);
                memcpy(mad+13+16+16,gary.pk,32);
                CHECK(crypto_sign_detached(msig,NULL,mad,sizeof(mad),
                    isk)==0,"gary msig");
                b64e(gary.pk,32,pk_b64,sizeof(pk_b64));
                b64e(sig,64,sig_b64,sizeof(sig_b64));
                b64e(msig,64,msig_b64,sizeof(msig_b64));
                auth=cJSON_CreateObject();
                cJSON_AddStringToObject(auth,"t","auth");
                cJSON_AddStringToObject(auth,"room",TEST_ROOM);
                cJSON_AddStringToObject(auth,"pk",pk_b64);
                cJSON_AddStringToObject(auth,"sig",sig_b64);
                invite=cJSON_CreateObject();
                cJSON_AddStringToObject(invite,"id",iid_b32);
                cJSON_AddStringToObject(invite,"ipk",ipk_b64);
                cJSON_AddStringToObject(invite,"msig",msig_b64);
                cJSON_AddItemToObject(auth,"invite",invite);
                send_json(gary.handle,auth);
            }
            msg=expect_type(gary.handle,"auth_ok");
            cJSON_Delete(msg);
            join=cJSON_CreateObject();
            cJSON_AddStringToObject(join,"t","join");
            cJSON_AddStringToObject(join,"room",TEST_ROOM);
            send_json(gary.handle,join);
            msg=expect_type(gary.handle,"joined");
            cJSON_Delete(msg);
            msg=expect_type(gary.handle,"synced");
            cJSON_Delete(msg);
            {
                cJSON *leave=cJSON_CreateObject();
                cJSON_AddStringToObject(leave,"t","leave");
                send_json(gary.handle,leave);
            }
            client_close(&gary);
        }
        /* Bob rejoins the restored room. */
        msg=client_rejoin(&bob.handle,url,bob.pk,bob.sk,0,admission_key);
        {
            const cJSON *you=cJSON_GetObjectItemCaseSensitive(msg,"you");
            const cJSON *member=cJSON_IsObject(you)?
                cJSON_GetObjectItemCaseSensitive(you,"member"):NULL;
            CHECK(cJSON_IsNumber(member) && member->valuedouble==2,
                "bob is member 2");
        }
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"synced");
        cJSON_Delete(msg);
        msg=expect_type(alice.handle,"member_joined");
        cJSON_Delete(msg);
        /* Clean shutdown flushes even sub-second mutations: rename a slot,
           wait only for the broadcast echo, then SIGTERM at once. */
        {
            cJSON *update=cJSON_CreateObject();
            cJSON_AddStringToObject(update,"t","slot_update");
            cJSON_AddNumberToObject(update,"slot",2);
            cJSON_AddStringToObject(update,"slot_name","e30");
            send_json(alice.handle,update);
            msg=expect_type(alice.handle,"slot_updated");
            cJSON_Delete(msg);
            msg=expect_type(bob.handle,"slot_updated");
            cJSON_Delete(msg);
        }
        kill(test_child,SIGTERM);
        waitpid(test_child,NULL,0);
        test_child=-1;
        {
            pid_t pid=fork();
            CHECK(pid>=0,"respawn fork 2");
            if (pid==0) {
                char addr[64];
                snprintf(addr,sizeof(addr),"127.0.0.1:%d",port);
                execl(binary,"tompouce-director","--listen",addr,
                    "--admission-key-file",keypath,
                    "--state-dir",test_statedir,(char *)NULL);
                _exit(127);
            }
            test_child=pid;
        }
        wait_ready(url);
        curl_easy_cleanup(alice.handle);
        alice.handle=NULL;
        curl_easy_cleanup(bob.handle);
        bob.handle=NULL;
        msg=client_rejoin(&alice.handle,url,alice.pk,alice.sk,1,
            admission_key);
        {
            const cJSON *slots=cJSON_GetObjectItemCaseSensitive(msg,
                "slots");
            const cJSON *e=NULL;
            int named=0;
            CHECK(cJSON_IsArray(slots),"slots replayed again");
            cJSON_ArrayForEach(e,slots) {
                const cJSON *slot, *name;
                if (!cJSON_IsObject(e)) continue;
                slot=cJSON_GetObjectItemCaseSensitive(e,"slot");
                name=cJSON_GetObjectItemCaseSensitive(e,"slot_name");
                if (cJSON_IsNumber(slot) && slot->valuedouble==2 &&
                    cJSON_IsString(name) && !strcmp(name->valuestring,
                        "e30"))
                    named=1;
            }
            CHECK(named,"shutdown flush kept the rename");
        }
        cJSON_Delete(msg);
        msg=expect_type(alice.handle,"synced");
        cJSON_Delete(msg);
        msg=client_rejoin(&bob.handle,url,bob.pk,bob.sk,0,admission_key);
        cJSON_Delete(msg);
        msg=expect_type(bob.handle,"synced");
        cJSON_Delete(msg);
    }
    /* Per-kind rate limits (§13.6): each kind trips independently with a
       single throttled "rate" error while the connection survives, and
       the bucket refills over time. One throwaway per kind keeps the
       buckets and the 1/s error throttle hermetic. */
    {
        TestClient carol;
        int i;
        throwaway_join(&carol,url,admission_key,alice.handle);
        for (i=0;i<10;i++) {
            cJSON *req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",0);
            cJSON_AddStringToObject(req,"enc","e30");
            send_json(carol.handle,req);
        }
        expect_rate_limited(carol.handle);
        /* Eval refills at 2/s: after 3.5 s the bucket is full again and
           one eval applies instead of rate-limiting. */
        usleep(3500000);
        {
            cJSON *req=cJSON_CreateObject();
            int tries, applied=0;
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",0);
            cJSON_AddStringToObject(req,"enc","e30");
            cJSON_AddNumberToObject(req,"id",4242);
            send_json(carol.handle,req);
            for (tries=0;tries<10 && !applied;tries++) {
                cJSON *got=recv_json(carol.handle,NULL);
                const cJSON *t, *code;
                if (!got) continue;
                t=cJSON_GetObjectItemCaseSensitive(got,"t");
                code=cJSON_GetObjectItemCaseSensitive(got,"code");
                if (cJSON_IsString(t) && !strcmp(t->valuestring,"eval"))
                    applied=1;
                else if (cJSON_IsString(t) &&
                    !strcmp(t->valuestring,"error") &&
                    cJSON_IsString(code) &&
                    !strcmp(code->valuestring,"rate")) {
                    cJSON_Delete(got);
                    CHECK(0,"eval bucket refilled");
                }
                cJSON_Delete(got);
            }
            CHECK(applied,"eval applied after refill");
        }
        throwaway_leave(&carol,alice.handle);
    }
    {
        TestClient carol;
        int i;
        throwaway_join(&carol,url,admission_key,alice.handle);
        for (i=0;i<20;i++) {
            cJSON *ping=cJSON_CreateObject();
            cJSON_AddStringToObject(ping,"t","ping");
            cJSON_AddNumberToObject(ping,"t0",1);
            send_json(carol.handle,ping);
        }
        expect_rate_limited(carol.handle);
        throwaway_leave(&carol,alice.handle);
    }
    {
        /* Bob has no tempo grant: the first twelve are perm-denied (still
           consuming tokens), then the limiter answers. */
        TestClient carol;
        int i;
        throwaway_join(&carol,url,admission_key,alice.handle);
        for (i=0;i<16;i++) {
            cJSON *tempo=cJSON_CreateObject();
            cJSON_AddStringToObject(tempo,"t","tempo_req");
            cJSON_AddNumberToObject(tempo,"cps",1);
            send_json(carol.handle,tempo);
        }
        expect_rate_limited(carol.handle);
        throwaway_leave(&carol,alice.handle);
    }
    {
        TestClient carol;
        int i;
        throwaway_join(&carol,url,admission_key,alice.handle);
        for (i=0;i<6;i++) {
            cJSON *profile=cJSON_CreateObject();
            cJSON_AddStringToObject(profile,"t","profile_update");
            cJSON_AddStringToObject(profile,"enc","e30");
            send_json(carol.handle,profile);
        }
        expect_rate_limited(carol.handle);
        throwaway_leave(&carol,alice.handle);
    }
    {
        TestClient carol;
        int i;
        throwaway_join(&carol,url,admission_key,alice.handle);
        for (i=0;i<9;i++) {
            cJSON *slider=cJSON_CreateObject();
            cJSON_AddStringToObject(slider,"t","slider");
            cJSON_AddNumberToObject(slider,"slot",0);
            cJSON_AddStringToObject(slider,"enc","e30");
            send_json(carol.handle,slider);
        }
        expect_rate_limited(carol.handle);
        throwaway_leave(&carol,alice.handle);
    }
    {
        /* invite_list is owner-only: perm-denied frames still consume
           invite tokens until the limiter answers. */
        TestClient carol;
        int i;
        throwaway_join(&carol,url,admission_key,alice.handle);
        for (i=0;i<14;i++) {
            cJSON *list=cJSON_CreateObject();
            cJSON_AddStringToObject(list,"t","invite_list");
            send_json(carol.handle,list);
        }
        expect_rate_limited(carol.handle);
        throwaway_leave(&carol,alice.handle);
    }
    /* Size caps (§7.1): oversize control and oversize binary frames
       close the connection, a large-but-valid eval proves the
       eval-specific composite cap end to end, and a small signed
       snapshot still relays. A >1 MiB eval would trip the RX hard cap,
       but no scripted client can single-send that much in one frame
       (libcurl stalls past ~128-260 KiB per call and continuations go
       out as new messages), so the composite boundary is pinned at
       unit level in test_collab_proto instead. */
    {
        TestClient carol;
        cJSON *ping=cJSON_CreateObject();
        char *pad=malloc(20481);
        CHECK(pad!=NULL,"pad malloc");
        memset(pad,'p',20480);
        pad[20480]=0;
        throwaway_join(&carol,url,admission_key,alice.handle);
        cJSON_AddStringToObject(ping,"t","ping");
        cJSON_AddNumberToObject(ping,"t0",1);
        cJSON_AddStringToObject(ping,"pad",pad);
        free(pad);
        send_json(carol.handle,ping);
        expect_close(carol.handle,"oversize control closes");
        curl_easy_cleanup(carol.handle);
        memset(&carol,0,sizeof(carol));
    }
    {
        /* A 100 KiB eval fits the eval_req composite cap (1 MiB) while a
           flat 16 KiB control cap would refuse it: it applies and the
           sender sees its own relay with the full body. */
        TestClient dave;
        cJSON *req=cJSON_CreateObject();
        char *enc=malloc(100u*1024u+1u);
        cJSON *got=NULL;
        int found=0;
        CHECK(enc!=NULL,"enc malloc");
        memset(enc,'y',100u*1024u);
        enc[100u*1024u]=0;
        throwaway_join(&dave,url,admission_key,alice.handle);
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",0);
        cJSON_AddStringToObject(req,"enc",enc);
        free(enc);
        send_json(dave.handle,req);
        /* Join replays stored snapshot/log binaries first; drain with a
           wall-clock deadline instead of a frame budget. */
        {
            uint64_t end=test_now_ms()+30000u;
            while (!found && test_now_ms()<end) {
                const cJSON *t, *body;
                got=recv_json(dave.handle,NULL);
                if (!got) continue;
                t=cJSON_GetObjectItemCaseSensitive(got,"t");
                body=cJSON_GetObjectItemCaseSensitive(got,"enc");
                if (cJSON_IsString(t) && !strcmp(t->valuestring,"eval") &&
                    cJSON_IsString(body) && strlen(body->valuestring)==
                    100u*1024u)
                    found=1;
                cJSON_Delete(got);
                got=NULL;
            }
        }
        CHECK(found,"large eval relayed whole");
        /* The same relay must reach the other members: proves the
           director flushed the whole 100 KiB, not just queued it. */
        {
            uint64_t end2=test_now_ms()+15000u;
            int found2=0;
            while (!found2 && test_now_ms()<end2) {
                const cJSON *t2, *b2;
                cJSON *g2=recv_json(alice.handle,NULL);
                if (!g2) continue;
                t2=cJSON_GetObjectItemCaseSensitive(g2,"t");
                b2=cJSON_GetObjectItemCaseSensitive(g2,"enc");
                if (cJSON_IsString(t2) &&
                    !strcmp(t2->valuestring,"eval") &&
                    cJSON_IsString(b2) && strlen(b2->valuestring)==
                    100u*1024u)
                    found2=1;
                cJSON_Delete(g2);
            }
            CHECK(found2,"large eval reached alice");
        }
        throwaway_leave(&dave,alice.handle);
    }
    {
        TestClient erin;
        uint8_t *raw=malloc(20+100u*1024u);
        CHECK(raw!=NULL,"raw malloc");
        memset(raw,0,20+100u*1024u);
        raw[0]=1;
        raw[1]=1;
        throwaway_join(&erin,url,admission_key,alice.handle);
        CHECK(ws_send(erin.handle,raw,20+100u*1024u,1),"big bin send");
        free(raw);
        expect_close(erin.handle,"oversize binary closes");
        curl_easy_cleanup(erin.handle);
        memset(&erin,0,sizeof(erin));
    }
    {
        /* A small signed snapshot on the shared slot still relays with
           the sender id rewritten, after all the closes above. */
        uint8_t ct[4]={'s','n','a','p'};
        int is_binary=0, found=0;
        uint8_t *payload=NULL;
        size_t length=0;
        int i;
        send_signed_frame(bob.handle,bob.pk,bob.sk,3,0,99,500,0,ct,
            sizeof(ct));
        for (i=0;i<10 && !found;i++) {
            uint32_t member;
            CHECK(ws_recv(alice.handle,&is_binary,&payload,&length,
                10000),"snap recv");
            if (is_binary && length>=20 && payload[1]==3) {
                member=((uint32_t)payload[4]<<24)|
                    ((uint32_t)payload[5]<<16)|
                    ((uint32_t)payload[6]<<8)|payload[7];
                CHECK(member==2,"snapshot member rewrite");
                CHECK(length==20+24+4+16+64 &&
                    memcmp(payload+20+24,"snap",4)==0,
                    "snapshot payload");
                found=1;
            }
            free(payload);
            payload=NULL;
        }
        CHECK(found,"snapshot relay");
    }
    /* Bob leaves; Alice sees member_left. */
    {
        cJSON *leave=cJSON_CreateObject(), *left;
        cJSON_AddStringToObject(leave,"t","leave");
        send_json(bob.handle,leave);
        left=expect_type(alice.handle,"member_left");
        cJSON_Delete(left);
    }
    client_close(&alice);
    client_close(&bob);
    printf("collab loopback hello/auth/join/eval/binary/leave ok\n");
    return 0;
}
