/* Director blob HTTP endpoint (§11.2, D6): PUT/GET /v1/blob/<id>?room=…
   with the resume token as bearer credential. Spawns a real director on
   loopback (skips when the binary is missing), joins an owner over WS to
   capture auth_ok.resume, then drives the endpoint with plain curl:
   disabled-mode 404s, auth failures, cap rejects, byte-exact round trip
   and proof that HTTP auth never consumes the resume token. */
#include <arpa/inet.h>
#include <assert.h>
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "collab_proto.h"
#define TEST_ROOM "aaaaaaaaaaaaaaaaaaaaaaaaaa"
static pid_t test_child=-1;
static char test_keypath[64]="";
static void test_cleanup(void) {
    if (test_child>0) {
        kill(test_child,15);
        waitpid(test_child,NULL,0);
        test_child=-1;
    }
    if (test_keypath[0]) {
        unlink(test_keypath);
        test_keypath[0]=0;
    }
}
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"blob http FAILED at line %d: %s\n",line,what);
        exit(1);
    }
}
#define CHECK(ok, what) check(!!(ok), what, __LINE__)
/* ---- minimal WS client (connect/send/recv/JSON) ---- */
static CURL *ws_open(const char *url) {
    CURL *handle=curl_easy_init();
    struct curl_slist *headers=NULL;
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
    if (curl_easy_perform(handle)!=CURLE_OK) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(handle);
        return NULL;
    }
    curl_easy_setopt(handle,CURLOPT_TIMEOUT,0L);
    {
        curl_socket_t sock=CURL_SOCKET_BAD;
        struct timeval timeout;
        if (curl_easy_getinfo(handle,CURLINFO_ACTIVESOCKET,&sock)!=
                CURLE_OK || sock==CURL_SOCKET_BAD) {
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
static int ws_send(CURL *handle, const char *text) {
    size_t len=strlen(text), sent=0;
    while (sent<len) {
        size_t chunk=0;
        if (curl_ws_send(handle,text+sent,len-sent,&chunk,0,
                CURLWS_TEXT)!=CURLE_OK || !chunk)
            return 0;
        sent+=chunk;
    }
    return 1;
}
static uint64_t test_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;
}
static cJSON *ws_recv_json(CURL *handle) {
    uint64_t deadline=test_now_ms()+10000u;
    uint8_t *buffer=NULL;
    size_t length=0, capacity=0;
    int binary=0;
    for (;;) {
        char chunk[16384];
        size_t got=0;
        const struct curl_ws_frame *meta=NULL;
        CURLcode code=curl_ws_recv(handle,chunk,sizeof(chunk),&got,
            &meta);
        if (code==CURLE_AGAIN) {
            if (test_now_ms()>=deadline) break;
            usleep(10000);
            continue;
        }
        if (code!=CURLE_OK) break;
        if (meta && (meta->flags&CURLWS_CLOSE)) break;
        if (meta && (meta->flags&CURLWS_BINARY)) binary=1;
        if (got>0) {
            uint8_t *grown;
            if (length+got>capacity) {
                capacity=capacity?capacity*2:4096;
                while (capacity<length+got) capacity*=2;
                grown=realloc(buffer,capacity);
                if (!grown) break;
                buffer=grown;
            }
            memcpy(buffer+length,chunk,got);
            length+=got;
        }
        if (meta && !(meta->flags&CURLWS_CONT) && meta->bytesleft==0)
            break;
    }
    if (binary || !buffer) {
        free(buffer);
        return NULL;
    }
    {
        cJSON *obj=cJSON_ParseWithLength((const char *)buffer,length);
        free(buffer);
        return obj;
    }
}
static cJSON *expect_type(CURL *handle, const char *type) {
    int tries;
    for (tries=0;tries<30;tries++) {
        cJSON *obj=ws_recv_json(handle);
        const cJSON *t;
        if (!obj) continue;
        t=cJSON_GetObjectItemCaseSensitive(obj,"t");
        if (cJSON_IsString(t) && !strcmp(t->valuestring,type))
            return obj;
        cJSON_Delete(obj);
    }
    fprintf(stderr,"never saw %s\n",type);
    exit(1);
}
static void send_json(CURL *handle, cJSON *obj) {
    char *text=cJSON_PrintUnformatted(obj);
    CHECK(text!=NULL,"print");
    CHECK(ws_send(handle,text),"send");
    free(text);
    cJSON_Delete(obj);
}
/* Owner handshake; returns a malloc'd copy of the resume token. */
static char *owner_join(const char *ws_url, const uint8_t admission[32],
    uint8_t pk[32], uint8_t sk[64]) {
    CURL *handle=ws_open(ws_url);
    cJSON *hello, *welcome, *auth, *join, *msg, *proto, *caps;
    const cJSON *ch, *resume;
    uint8_t challenge[32], sig[64], proof[32];
    char pk_b64[64], sig_b64[128], proof_b64[64];
    size_t chlen=0;
    char *out;
    CHECK(handle!=NULL,"connect");
    CHECK(crypto_sign_keypair(pk,sk)==0,"keypair");
    hello=cJSON_CreateObject();
    cJSON_AddStringToObject(hello,"t","hello");
    proto=cJSON_CreateArray();
    cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
    cJSON_AddItemToObject(hello,"proto",proto);
    caps=cJSON_CreateArray();
    cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
    cJSON_AddItemToObject(hello,"caps",caps);
    send_json(handle,hello);
    welcome=expect_type(handle,"welcome");
    ch=cJSON_GetObjectItemCaseSensitive(welcome,"challenge");
    CHECK(cJSON_IsString(ch) && cp_b64_decode(ch->valuestring,challenge,
        sizeof(challenge),&chlen) && chlen==32,"challenge");
    cJSON_Delete(welcome);
    {
        uint8_t m[18+32+26+32], amsg[32+26+32];
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,pk,32);
        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),sk)==0,"sign");
        memcpy(amsg,challenge,32);
        memcpy(amsg+32,TEST_ROOM,26);
        memcpy(amsg+32+26,pk,32);
        CHECK(crypto_generichash(proof,sizeof(proof),amsg,sizeof(amsg),
            admission,32)==0,"proof");
        CHECK(cp_b64_encode(pk,32,pk_b64,sizeof(pk_b64))>0,
            "pk b64");
        CHECK(cp_b64_encode(sig,sizeof(sig),sig_b64,sizeof(sig_b64))>0,
            "sig b64");
        CHECK(cp_b64_encode(proof,sizeof(proof),proof_b64,
            sizeof(proof_b64))>0,"proof b64");
    }
    auth=cJSON_CreateObject();
    cJSON_AddStringToObject(auth,"t","auth");
    cJSON_AddStringToObject(auth,"room",TEST_ROOM);
    cJSON_AddStringToObject(auth,"pk",pk_b64);
    cJSON_AddStringToObject(auth,"sig",sig_b64);
    cJSON_AddStringToObject(auth,"proof",proof_b64);
    cJSON_AddTrueToObject(auth,"owner");
    send_json(handle,auth);
    msg=expect_type(handle,"auth_ok");
    resume=cJSON_GetObjectItemCaseSensitive(msg,"resume");
    CHECK(cJSON_IsString(resume)&&resume->valuestring,"resume token");
    out=strdup(resume->valuestring);
    CHECK(out!=NULL,"oom");
    cJSON_Delete(msg);
    join=cJSON_CreateObject();
    cJSON_AddStringToObject(join,"t","join");
    cJSON_AddStringToObject(join,"room",TEST_ROOM);
    send_json(handle,join);
    msg=expect_type(handle,"joined");
    cJSON_Delete(msg);
    curl_easy_cleanup(handle);
    return out;
}
/* Resume-only re-auth over a fresh socket: proves the HTTP bearer checks
   never consumed the token. Same keypair: the server finds the member by
   pk first, then checks the token read-only. */
static void resume_join(const char *ws_url, const uint8_t *pk,
    const uint8_t *sk, const char *resume_b64) {
    CURL *handle=ws_open(ws_url);
    cJSON *hello, *welcome, *auth, *join, *msg, *proto, *caps;
    const cJSON *ch;
    uint8_t challenge[32], sig[64];
    uint8_t token[32];
    char pk_b64[64], sig_b64[128];
    size_t chlen=0, outlen=0;
    CHECK(handle!=NULL,"reconnect");
    CHECK(cp_b64_decode(resume_b64,token,sizeof(token),&outlen) &&
        outlen==sizeof(token),"resume b64");
    hello=cJSON_CreateObject();
    cJSON_AddStringToObject(hello,"t","hello");
    proto=cJSON_CreateArray();
    cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
    cJSON_AddItemToObject(hello,"proto",proto);
    caps=cJSON_CreateArray();
    cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
    cJSON_AddItemToObject(hello,"caps",caps);
    send_json(handle,hello);
    welcome=expect_type(handle,"welcome");
    ch=cJSON_GetObjectItemCaseSensitive(welcome,"challenge");
    CHECK(cJSON_IsString(ch) && cp_b64_decode(ch->valuestring,challenge,
        sizeof(challenge),&chlen) && chlen==32,"challenge");
    cJSON_Delete(welcome);
    CHECK(cp_b64_encode(pk,32,pk_b64,sizeof(pk_b64))>0,"pk b64");
    {
        /* Resume still needs a fresh signature: the server verifies the
           challenge first, then matches (pk, token) read-only. */
        uint8_t m[18+32+26+32];
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,pk,32);
        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),sk)==0,
            "rejoin sign");
        CHECK(cp_b64_encode(sig,sizeof(sig),sig_b64,sizeof(sig_b64))>0,
            "sig b64");
    }
    auth=cJSON_CreateObject();
    cJSON_AddStringToObject(auth,"t","auth");
    cJSON_AddStringToObject(auth,"room",TEST_ROOM);
    cJSON_AddStringToObject(auth,"pk",pk_b64);
    cJSON_AddStringToObject(auth,"sig",sig_b64);
    cJSON_AddStringToObject(auth,"resume",resume_b64);
    send_json(handle,auth);
    msg=expect_type(handle,"auth_ok");
    cJSON_Delete(msg);
    join=cJSON_CreateObject();
    cJSON_AddStringToObject(join,"t","join");
    cJSON_AddStringToObject(join,"room",TEST_ROOM);
    send_json(handle,join);
    msg=expect_type(handle,"joined");
    cJSON_Delete(msg);
    curl_easy_cleanup(handle);
}
/* ---- plain HTTP client ---- */
typedef struct {
    uint8_t *data;
    size_t len;
} HttpBody;
static size_t http_write(void *contents, size_t size, size_t nmemb,
    void *userp) {
    size_t n=size*nmemb;
    HttpBody *b=userp;
    uint8_t *grown=realloc(b->data,b->len+n+1);
    if (!grown) return 0;
    b->data=grown;
    memcpy(b->data+b->len,contents,n);
    b->len+=n;
    b->data[b->len]=0;
    return n;
}
/* PUT (body!=NULL) or GET; bearer==NULL sends no Authorization header.
   Returns the HTTP status; *out holds the body (caller frees). */
static long http_blob(const char *url, const char *bearer,
    const uint8_t *body, size_t bodylen, HttpBody *out) {
    CURL *h=curl_easy_init();
    struct curl_slist *hdrs=NULL;
    char auth[128];
    long code=0;
    CHECK(h!=NULL,"curl");
    curl_easy_setopt(h,CURLOPT_URL,url);
    curl_easy_setopt(h,CURLOPT_TIMEOUT,10L);
    if (bearer) {
        snprintf(auth,sizeof(auth),"Authorization: Bearer %s",bearer);
        hdrs=curl_slist_append(hdrs,auth);
        CHECK(hdrs!=NULL,"oom");
        curl_easy_setopt(h,CURLOPT_HTTPHEADER,hdrs);
    }
    if (body) {
        curl_easy_setopt(h,CURLOPT_CUSTOMREQUEST,"PUT");
        curl_easy_setopt(h,CURLOPT_POSTFIELDS,body);
        curl_easy_setopt(h,CURLOPT_POSTFIELDSIZE,(long)bodylen);
    }
    out->data=NULL;
    out->len=0;
    curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,http_write);
    curl_easy_setopt(h,CURLOPT_WRITEDATA,out);
    {
        CURLcode rc=curl_easy_perform(h);
        if (rc!=CURLE_OK)
            fprintf(stderr,"http perform %s -> %d (%s)\n",url,(int)rc,
                curl_easy_strerror(rc));
        CHECK(rc==CURLE_OK,"http perform");
    }
    curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(h);
    return code;
}
/* ---- spawn ---- */
/* Returns the bound port. */
static int spawn_director(const char *binary, int base,
    const char *keypath, int with_store) {
    int attempt;
    for (attempt=0;attempt<20;attempt++) {
        pid_t pid;
        int probe_fd;
        struct sockaddr_in probe_addr;
        char addr[64], url[128];
        CURL *probe;
        int p=base+attempt;
        probe_fd=socket(AF_INET,SOCK_STREAM,0);
        if (probe_fd<0) continue;
        memset(&probe_addr,0,sizeof(probe_addr));
        probe_addr.sin_family=AF_INET;
        probe_addr.sin_port=htons((uint16_t)p);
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
            snprintf(addr,sizeof(addr),"127.0.0.1:%d",p);
            if (with_store)
                execl(binary,"tompouce-director","--listen",addr,
                    "--admission-key-file",keypath,"--blob-store",
                    (char *)NULL);
            else
                execl(binary,"tompouce-director","--listen",addr,
                    "--admission-key-file",keypath,(char *)NULL);
            _exit(127);
        }
        snprintf(url,sizeof(url),"ws://127.0.0.1:%d/v1",p);
        probe=curl_easy_init();
        if (probe) {
            int tries, up=0;
            curl_easy_setopt(probe,CURLOPT_URL,url);
            curl_easy_setopt(probe,CURLOPT_CONNECT_ONLY,2L);
            for (tries=0;tries<50 && !up;tries++) {
                struct curl_slist *hdrs=NULL;
                hdrs=curl_slist_append(hdrs,
                    "Sec-WebSocket-Protocol: tompouce.collab.v1");
                curl_easy_setopt(probe,CURLOPT_HTTPHEADER,hdrs);
                curl_easy_setopt(probe,CURLOPT_TIMEOUT_MS,200L);
                if (curl_easy_perform(probe)==CURLE_OK) up=1;
                curl_slist_free_all(hdrs);
                curl_easy_setopt(probe,CURLOPT_HTTPHEADER,NULL);
                if (!up) usleep(100000);
            }
            curl_easy_cleanup(probe);
            if (up) {
                test_child=pid;
                return p;
            }
        }
        kill(pid,9);
        waitpid(pid,NULL,0);
    }
    fprintf(stderr,"blob http FAILED: director spawn\n");
    exit(1);
}
int main(void) {
    const char *binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    char keypath[]="/tmp/tompouce-blob-key-XXXXXX";
    char ws_url[128], http_base[128];
    uint8_t admission[32];
    uint8_t roomkey[32];
    uint8_t pk[32], sk[64];
    char *resume=NULL;
    int keyfd, port;
    HttpBody body={0};
    long code;
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        puts("blob http skipped: no director binary");
        return 0;
    }
    CHECK(sodium_init()>=0,"sodium");
    CHECK(curl_global_init(CURL_GLOBAL_DEFAULT)==CURLE_OK,"curl");
    if (atexit(test_cleanup)!=0) return 1;
    keyfd=mkstemp(keypath);
    CHECK(keyfd>=0,"mkstemp");
    memset(roomkey,0x5a,sizeof(roomkey));
    CHECK(crypto_kdf_derive_from_key(admission,sizeof(admission),0,
        "tpcadm01",roomkey)==0,"kdf");
    CHECK(write(keyfd,admission,sizeof(admission))==sizeof(admission),
        "key");
    close(keyfd);
    snprintf(test_keypath,sizeof(test_keypath),"%s",keypath);
    /* Phase A: store disabled. Valid credentials still read 404. */
    port=spawn_director(binary,17531,keypath,0);
    snprintf(ws_url,sizeof(ws_url),"ws://127.0.0.1:%d/v1",port);
    snprintf(http_base,sizeof(http_base),"http://127.0.0.1:%d",port);
    resume=owner_join(ws_url,admission,pk,sk);
    {
        char url[256];
        uint8_t small[64];
        size_t i;
        for (i=0;i<sizeof(small);i++) small[i]=(uint8_t)i;
        snprintf(url,sizeof(url),"%s/v1/blob/b1?room=%s",http_base,
            TEST_ROOM);
        code=http_blob(url,resume,small,sizeof(small),&body);
        CHECK(code==404,"disabled PUT reads 404");
        free(body.data);
        body.data=NULL;
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==404,"disabled GET reads 404");
        free(body.data);
        body.data=NULL;
    }
    free(resume);
    resume=NULL;
    kill(test_child,15);
    waitpid(test_child,NULL,0);
    test_child=-1;
    /* Phase B: store enabled. Full matrix. */
    port=spawn_director(binary,17551,keypath,1);
    snprintf(ws_url,sizeof(ws_url),"ws://127.0.0.1:%d/v1",port);
    snprintf(http_base,sizeof(http_base),"http://127.0.0.1:%d",port);
    resume=owner_join(ws_url,admission,pk,sk);
    {
        char url[256];
        uint8_t small[64], *big;
        size_t i;
        for (i=0;i<sizeof(small);i++) small[i]=(uint8_t)(i+1);
        snprintf(url,sizeof(url),"%s/v1/blob/b1?room=%s",http_base,
            TEST_ROOM);
        /* Round trip, byte-exact. */
        code=http_blob(url,resume,small,sizeof(small),&body);
        CHECK(code==200,"PUT small");
        free(body.data);
        body.data=NULL;
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==200,"GET round trip");
        CHECK(body.len==sizeof(small) &&
            !memcmp(body.data,small,sizeof(small)),"bytes exact");
        free(body.data);
        body.data=NULL;
        /* Replace keeps the id live with new bytes. */
        for (i=0;i<sizeof(small);i++) small[i]=(uint8_t)(0xff-i);
        code=http_blob(url,resume,small,sizeof(small),&body);
        CHECK(code==200,"PUT replace");
        free(body.data);
        body.data=NULL;
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==200 && body.len==sizeof(small) &&
            !memcmp(body.data,small,sizeof(small)),"replace visible");
        free(body.data);
        body.data=NULL;
        /* Misses, bad ids, bad rooms, bad credentials. */
        snprintf(url,sizeof(url),"%s/v1/blob/nope?room=%s",http_base,
            TEST_ROOM);
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==404,"unknown blob reads 404");
        free(body.data);
        body.data=NULL;
        snprintf(url,sizeof(url),"%s/v1/blob/b1?room=%s",http_base,
            TEST_ROOM);
        code=http_blob(url,"AAAA",NULL,0,&body);
        CHECK(code==401,"garbage token reads 401");
        free(body.data);
        body.data=NULL;
        code=http_blob(url,NULL,NULL,0,&body);
        CHECK(code==401,"missing credential reads 401");
        free(body.data);
        body.data=NULL;
        snprintf(url,sizeof(url),"%s/v1/blob/b1?room=%s",http_base,
            "short");
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==401,"unknown room reads 401");
        free(body.data);
        body.data=NULL;
        snprintf(url,sizeof(url),"%s/v1/blob/a/b?room=%s",http_base,
            TEST_ROOM);
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==400,"bad id reads 400");
        free(body.data);
        body.data=NULL;
        snprintf(url,sizeof(url),"%s/v1/blob/b1?room=%s",http_base,
            TEST_ROOM);
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==200,"valid GET after rejects");
        free(body.data);
        body.data=NULL;
        /* Empty uploads are rejected before touching the store. */
        code=http_blob(url,resume,small,0,&body);
        CHECK(code==411,"empty PUT reads 411");
        free(body.data);
        body.data=NULL;
        /* Caps: 2 MiB + 1 byte rejected, empty rejected. */
        big=malloc(2u*1024u*1024u+1u);
        CHECK(big!=NULL,"oom");
        memset(big,0xab,2u*1024u*1024u+1u);
        snprintf(url,sizeof(url),"%s/v1/blob/huge?room=%s",http_base,
            TEST_ROOM);
        code=http_blob(url,resume,big,2u*1024u*1024u+1u,&body);
        CHECK(code==413,"over-cap PUT reads 413");
        free(body.data);
        body.data=NULL;
        code=http_blob(url,resume,NULL,0,&body);
        CHECK(code==404,"rejected upload leaves nothing");
        free(body.data);
        body.data=NULL;
        free(big);
        /* HTTP auth never consumes the token: WS resume still works. */
        resume_join(ws_url,pk,sk,resume);
        printf("blob http ok (resume token survives endpoint use)\n");
    }
    free(resume);
    curl_global_cleanup();
    return 0;
}
