/* Jam-mode invite/owner link codec, join-handler policy and --join consent. */
#include "collab.h"
#include "collab_proto.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef TOMPOUCE_BIN
#define TOMPOUCE_BIN "./build/tompouce"
#endif
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"collab link FAILED at line %d: %s\n",line,what);
        exit(1);
    }
}
#define CHECK(ok, what) check(!!(ok), what, __LINE__)
static int hex_bytes(const char *text, uint8_t *out, size_t cap) {
    size_t i, n=strlen(text);
    if (n%2 || n/2>cap) return 0;
    for (i=0;i<n/2;i++) {
        int hi=-1, lo=-1;
        char a=text[2*i], b=text[2*i+1];
        hi=(a>='0'&&a<='9')?a-'0':(a>='a'&&a<='f')?a-'a'+10:
            (a>='A'&&a<='F')?a-'A'+10:-1;
        lo=(b>='0'&&b<='9')?b-'0':(b>='a'&&b<='f')?b-'a'+10:
            (b>='A'&&b<='F')?b-'A'+10:-1;
        if (hi<0 || lo<0) return 0;
        out[i]=(uint8_t)((hi<<4)|lo);
    }
    return 1;
}
static void check_vectors(void) {
    const char *path="tests/fixtures/collab-link-vectors.json";
    FILE *file=fopen(path,"rb");
    char buf[32768];
    size_t used;
    cJSON *root, *links, *item;
    CHECK(file!=NULL,"vector file");
    used=fread(buf,1,sizeof(buf)-1,file);
    fclose(file);
    CHECK(used>0 && used<sizeof(buf),"vector size");
    buf[used]=0;
    root=cJSON_Parse(buf);
    CHECK(root!=NULL,"vector json");
    CHECK(cJSON_GetObjectItemCaseSensitive(root,"version")->valuedouble==1.0,
        "vector version");
    links=cJSON_GetObjectItemCaseSensitive(root,"links");
    CHECK(cJSON_IsArray(links),"vector links");
    cJSON_ArrayForEach(item,links) {
        const cJSON *field;
        CollabLink parsed;
        char detail[512];
        uint8_t bytes[64];
        char err[256]="";
        const char *name=cJSON_GetObjectItemCaseSensitive(item,"name")->valuestring;
        const char *url=cJSON_GetObjectItemCaseSensitive(item,"url")->valuestring;
        if (!cl_parse_link(url,&parsed,err,sizeof(err))) {
            fprintf(stderr,"vector %s: %s\n",url,err);
            CHECK(0,"vector link parses");
        }
        field=cJSON_GetObjectItemCaseSensitive(item,"host");
        CHECK(!strcmp(parsed.host,field->valuestring),"vector host");
        field=cJSON_GetObjectItemCaseSensitive(item,"room");
        CHECK(!strcmp(parsed.room,field->valuestring),"vector room");
        field=cJSON_GetObjectItemCaseSensitive(item,"port");
        CHECK(parsed.port==(unsigned)field->valuedouble,"vector port");
        field=cJSON_GetObjectItemCaseSensitive(item,"epoch");
        CHECK(parsed.epoch==(unsigned)field->valuedouble,"vector epoch");
        field=cJSON_GetObjectItemCaseSensitive(item,"kind");
        CHECK(parsed.kind==(field->valuestring[0]=='o'?
            COLLAB_LINK_OWNER:COLLAB_LINK_INVITE),"vector kind");
        field=cJSON_GetObjectItemCaseSensitive(item,"room_key");
        CHECK(hex_bytes(field->valuestring,bytes,32) &&
            !memcmp(bytes,parsed.room_key,32),"vector room key");
        if (parsed.kind==COLLAB_LINK_OWNER) {
            field=cJSON_GetObjectItemCaseSensitive(item,"owner_seed");
            CHECK(hex_bytes(field->valuestring,bytes,32) &&
                !memcmp(bytes,parsed.owner_seed,32),"vector owner seed");
        } else {
            field=cJSON_GetObjectItemCaseSensitive(item,"opk");
            CHECK(hex_bytes(field->valuestring,bytes,32) &&
                !memcmp(bytes,parsed.opk,32),"vector opk");
            field=cJSON_GetObjectItemCaseSensitive(item,"invite_id");
            CHECK(hex_bytes(field->valuestring,bytes,16) &&
                !memcmp(bytes,parsed.invite_id,16),"vector invite id");
            field=cJSON_GetObjectItemCaseSensitive(item,"isk");
            CHECK(hex_bytes(field->valuestring,bytes,64) &&
                !memcmp(bytes,parsed.isk,64),"vector invite secret");
        }
        CHECK(cl_describe_link(&parsed,detail,sizeof(detail)),
            "vector description");
        field=cJSON_GetObjectItemCaseSensitive(item,"fingerprint");
        CHECK(strstr(detail,field->valuestring)!=NULL,"vector fingerprint");
        (void)name;
        cl_link_clear(&parsed);
    }
    cJSON_Delete(root);
    printf("shared link vectors ok\n");
}
static void fixture_link(CollabLink *link) {
    uint8_t seed[32], pk[32];
    size_t i;
    memset(link,0,sizeof(*link));
    link->kind=COLLAB_LINK_INVITE;
    snprintf(link->host,sizeof(link->host),"Example.COM");
    link->port=7443;
    snprintf(link->room,sizeof(link->room),"mfrggzdfmztwq2lknnwg23tpoa");
    for (i=0;i<sizeof(link->opk);i++) link->opk[i]=(uint8_t)(0x40+i);
    for (i=0;i<sizeof(link->invite_id);i++) link->invite_id[i]=(uint8_t)i;
    for (i=0;i<sizeof(link->room_key);i++) link->room_key[i]=(uint8_t)(0x80+i);
    for (i=0;i<sizeof(seed);i++) seed[i]=(uint8_t)(0x20+i);
    CHECK(crypto_sign_seed_keypair(pk,link->isk,seed)==0,"invite keypair");
    link->epoch=7;
    sodium_memzero(seed,sizeof(seed));
    sodium_memzero(pk,sizeof(pk));
}
static void expect_bad(const char *text) {
    CollabLink link;
    char err[256]="";
    CHECK(!cl_parse_link(text,&link,err,sizeof(err)),"bad link refused");
    CHECK(err[0]!=0,"parse error text");
}
static void write_config(const char *dir, const char *json) {
    char path[1024];
    FILE *file;
    snprintf(path,sizeof(path),"%s/tompouce",dir);
    CHECK(mkdir(path,0700)==0 || errno==EEXIST,"config dir");
    snprintf(path,sizeof(path),"%s/tompouce/collab.json",dir);
    file=fopen(path,"w");
    CHECK(file!=NULL,"open config");
    CHECK(fputs(json,file)>=0,"write config");
    CHECK(fclose(file)==0,"close config");
}
static int run_cli(const char *link, const char *input, char *out,
    size_t outcap) {
    int inpipe[2], outpipe[2];
    pid_t pid;
    CHECK(pipe(inpipe)==0 && pipe(outpipe)==0,"cli pipes");
    pid=fork();
    int status=0;
    size_t used=0;
    CHECK(pid>=0,"cli fork");
    if (pid==0) {
        if (setsid()<0) _exit(127);
        close(inpipe[1]);
        close(outpipe[0]);
        dup2(inpipe[0],STDIN_FILENO);
        dup2(outpipe[1],STDOUT_FILENO);
        dup2(outpipe[1],STDERR_FILENO);
        close(inpipe[0]);
        close(outpipe[1]);
        execl(TOMPOUCE_BIN,"tompouce","--join",link,(char *)NULL);
        _exit(127);
    }
    close(inpipe[0]);
    close(outpipe[1]);
    {
        size_t sent=0, len=strlen(input);
        while (sent<len) {
            ssize_t got=write(inpipe[1],input+sent,len-sent);
            if (got>0) sent+=(size_t)got;
            else if (got<0 && errno==EINTR) continue;
            else break;
        }
        CHECK(sent==len,"cli stdin");
    }
    close(inpipe[1]);
    for (;;) {
        char chunk[1024];
        ssize_t got=read(outpipe[0],chunk,sizeof(chunk));
        if (got<0 && errno==EINTR) continue;
        CHECK(got>=0,"cli output read");
        if (!got) break;
        if (used+(size_t)got<outcap) {
            memcpy(out+used,chunk,(size_t)got);
            used+=(size_t)got;
        }
    }
    close(outpipe[0]);
    out[used]=0;
    CHECK(waitpid(pid,&status,0)==pid,"cli wait");
    return WIFEXITED(status)?WEXITSTATUS(status):-1;
}
int main(void) {
    CollabLink link, parsed, owner;
    char text[CL_LINK_MAX+1], custom[CL_LINK_MAX+1], err[256]="";
    char detail[512], output[8192], key_b64[45];
    char template[]="/tmp/tompouce-link-XXXXXX";
    char *dir=mkdtemp(template), path[1024];
    const char *room="mfrggzdfmztwq2lknnwg23tpoa";
    CHECK(sodium_init()>=0,"sodium");
    check_vectors();
    CHECK(dir!=NULL,"mkdtemp");
    CHECK(setenv("XDG_CONFIG_HOME",dir,1)==0,"config env");
    CHECK(setenv("XDG_CACHE_HOME",dir,1)==0,"cache env");

    fixture_link(&link);
    CHECK(cl_build_link(&link,0,text,sizeof(text))>0,"build https invite");
    CHECK(strncmp(text,"https://example.com:7443/j/",
        strlen("https://example.com:7443/j/"))==0,
        "canonical https authority/path");
    CHECK(cl_parse_link(text,&parsed,err,sizeof(err)),"parse https invite");
    CHECK(parsed.kind==COLLAB_LINK_INVITE && parsed.port==7443 &&
        !strcmp(parsed.host,"example.com") && !strcmp(parsed.room,room) &&
        parsed.epoch==7 && !memcmp(parsed.opk,link.opk,32) &&
        !memcmp(parsed.invite_id,link.invite_id,16) &&
        !memcmp(parsed.room_key,link.room_key,32) &&
        !memcmp(parsed.isk,link.isk,64),"invite fields roundtrip");
    {
        char bad[CL_LINK_MAX+1];
        CHECK(snprintf(bad,sizeof(bad),"%s&p=1",text)>0,"https p fixture");
        CHECK(!cl_parse_link(bad,&parsed,err,sizeof(err)),
            "p on https rejected");
    }
    CHECK(cl_build_link(&link,1,custom,sizeof(custom))>0,
        "build custom invite");
    CHECK(!strncmp(custom,"tompouce://join/example.com:7443/",
        strlen("tompouce://join/example.com:7443/")),"custom scheme path");
    CHECK(cl_parse_link(custom,&parsed,err,sizeof(err)),"parse custom invite");
    cl_link_clear(&parsed);

    /* A 32-byte invite seed is accepted and expanded to the same secret key. */
    {
        char *at=strstr(text,"&i="), *end;
        char seed_b64[45];
        uint8_t seed[32];
        memcpy(seed,link.isk,32);
        cp_b64_encode(seed,sizeof(seed),seed_b64,sizeof(seed_b64));
        sodium_memzero(seed,sizeof(seed));
        CHECK(at!=NULL,"find invite secret");
        end=strchr(at+2,'&');
        CHECK(end!=NULL,"find next parameter");
        memmove(at+3+strlen(seed_b64),end,strlen(end)+1);
        memcpy(at+3,seed_b64,strlen(seed_b64));
        CHECK(cl_parse_link(text,&parsed,err,sizeof(err)),"parse seed invite");
        CHECK(!memcmp(parsed.isk,link.isk,64),"seed expands to secret key");
        cl_link_clear(&parsed);
    }

    /* Owner links carry a seed and derive opk locally. */
    owner=link;
    owner.kind=COLLAB_LINK_OWNER;
    memcpy(owner.owner_seed,link.isk,32);
    CHECK(crypto_sign_ed25519_sk_to_pk(owner.opk,link.isk)==0,"owner pk");
    CHECK(cl_build_link(&owner,0,text,sizeof(text))>0,"build owner link");
    CHECK(cl_parse_link(text,&parsed,err,sizeof(err)),"parse owner link");
    CHECK(parsed.kind==COLLAB_LINK_OWNER &&
        !memcmp(parsed.opk,owner.opk,32) &&
        !memcmp(parsed.owner_seed,owner.owner_seed,32),"owner fields roundtrip");
    cl_link_clear(&parsed);
    cl_link_clear(&owner);

    /* LAN plaintext links use http:// or a native p=1 parameter. */
    fixture_link(&link);
    link.plaintext=1;
    link.port=7421;
    CHECK(cl_build_link(&link,0,text,sizeof(text))>0,"build http invite");
    CHECK(!strncmp(text,"http://example.com:7421/j/",
        strlen("http://example.com:7421/j/")),"http authority/path");
    CHECK(cl_parse_link(text,&parsed,err,sizeof(err)),"parse http invite");
    CHECK(parsed.plaintext==1 && parsed.port==7421 &&
        !memcmp(parsed.room_key,link.room_key,32),"http fields roundtrip");
    cl_link_clear(&parsed);
    CHECK(cl_build_link(&link,1,custom,sizeof(custom))>0,
        "build custom plaintext invite");
    CHECK(strstr(custom,"&p=1")!=NULL,"custom plaintext marker");
    CHECK(cl_parse_link(custom,&parsed,err,sizeof(err)),
        "parse custom plaintext invite");
    CHECK(parsed.plaintext==1 && parsed.port==7421,
        "custom plaintext fields");
    cl_link_clear(&parsed);
    {
        char *p=strstr(custom,"&p=1");
        CHECK(p!=NULL,"custom plaintext marker");
        p[3]='0';
        CHECK(!cl_parse_link(custom,&parsed,err,sizeof(err)),
            "p=0 rejected");
        p[3]='1';
    }
    link.kind=COLLAB_LINK_LOBBY;
    CHECK(cl_build_link(&link,0,text,sizeof(text))>0,"build http lobby");
    CHECK(!strncmp(text,"http://example.com:7421/j/",
        strlen("http://example.com:7421/j/")),"http lobby authority");
    CHECK(cl_parse_link(text,&parsed,err,sizeof(err)),"parse http lobby");
    CHECK(parsed.kind==COLLAB_LINK_LOBBY && parsed.plaintext==1 &&
        parsed.port==7421,"http lobby fields");
    cl_link_clear(&parsed);

    /* IPv6 authorities are bracketed and normalized. */
    fixture_link(&link);
    snprintf(link.host,sizeof(link.host),"::1");
    link.port=443;
    CHECK(cl_build_link(&link,0,text,sizeof(text))>0,"build ipv6 link");
    CHECK(!strncmp(text,"https://[::1]/j/",
        strlen("https://[::1]/j/")),"ipv6 authority");
    CHECK(cl_parse_link(text,&parsed,err,sizeof(err)),"parse ipv6 link");
    CHECK(!strcmp(parsed.host,"::1") && parsed.port==443,"ipv6 fields");
    cl_link_clear(&parsed);

    fixture_link(&link);
    CHECK(cl_build_link(&link,0,text,sizeof(text))>0,"valid fixture");
    CHECK(cl_describe_link(&link,detail,sizeof(detail)),"describe link");
    CHECK(strstr(detail,"host=example.com:7443")!=NULL &&
        strstr(detail,room)!=NULL && strstr(detail,"owner=")!=NULL &&
        strstr(detail,"role=invite")!=NULL,"consent detail fields");
    cp_b64_encode(link.room_key,sizeof(link.room_key),key_b64,sizeof(key_b64));
    CHECK(strstr(detail,key_b64)==NULL,"consent detail hides room key");

    expect_bad("http://example.com/j/room#v=1");
    expect_bad("https://example.com/j/room");
    expect_bad("https://example.com/j/room#");
    expect_bad("https://user@example.com/j/room#v=1");
    expect_bad("https://example.com:0/j/room#v=1");
    expect_bad("https://example.com:65536/j/room#v=1");
    expect_bad("https://example.com:x/j/room#v=1");
    expect_bad("https://bad_host/j/room#v=1");
    expect_bad("https://999.1.1.1/j/mfrggzdfmztwq2lknnwg23tpoa#v=1");
    expect_bad("https://example.com/x/mfrggzdfmztwq2lknnwg23tpoa#v=1");
    expect_bad("https://example.com/j/not-a-room#v=1");
    expect_bad("https://example.com/j/mfrggzdfmztwq2lknnwg23tpoa?x=1#v=1");
    snprintf(custom,sizeof(custom),"%s&v=1",text);
    expect_bad(custom);
    snprintf(custom,sizeof(custom),"%s&x=1",text);
    expect_bad(custom);
    snprintf(custom,sizeof(custom),"%s&e=01",text);
    expect_bad(custom);
    snprintf(custom,sizeof(custom),"%s&e=65536",text);
    expect_bad(custom);
    snprintf(custom,sizeof(custom),"%s&e=-1",text);
    expect_bad(custom);
    {
        char *at=strstr(text,"&k="), *end=strchr(at,'&');
        CHECK(at && end,"find room key");
        memmove(end+2,end+1,strlen(end+1)+1);
        end[0]='=';
        end[1]='&';
        expect_bad(text); /* padded base64url is not canonical */
    }
    {
        CollabLink bad=link;
        bad.isk[63]^=1;
        CHECK(cl_build_link(&bad,0,custom,sizeof(custom))>0,"build bad sk");
        expect_bad(custom);
        cl_link_clear(&bad);
    }
    {
        size_t i, len=strlen(text);
        for (i=0;i<len;i++) custom[i]=text[i];
        custom[10]=0;
        CHECK(!cl_parse_link_n(custom,len,&parsed,err,sizeof(err)),
            "embedded NUL refused");
    }
    {
        char long_text[CL_LINK_MAX+2];
        size_t i;
        for (i=0;i<sizeof(long_text)-1;i++) long_text[i]='x';
        long_text[sizeof(long_text)-1]=0;
        expect_bad(long_text);
    }

    /* join_handler defaults to prompt, enforces allowlists, and cannot
       disable confirmation globally with an empty allowlist. */
    CHECK(collab_join_host_allowed("example.com"),"empty allowlist permits");
    CHECK(collab_join_needs_consent("example.com"),"default prompts");
    write_config(dir,"{\"join_handler\":{\"confirm\":false,"
        "\"allowed_hosts\":[\"Example.com\"]}}");
    collab_consent_reload();
    CHECK(collab_join_host_allowed("EXAMPLE.COM"),"allowlist casefold");
    CHECK(!collab_join_needs_consent("example.com"),"allowed host bypass");
    CHECK(!collab_join_host_allowed("other.example"),"other host refused");
    CHECK(collab_join_needs_consent("other.example"),"refused host prompts");
    write_config(dir,"{\"join_handler\":{\"confirm\":false,"
        "\"allowed_hosts\":[]}}");
    collab_consent_reload();
    CHECK(collab_join_needs_consent("example.com"),"empty list forces prompt");
    write_config(dir,"{\"join_handler\":{\"confirm\":true,"
        "\"allowed_hosts\":[\"example.com\"]}}");
    collab_consent_reload();
    CHECK(collab_join_needs_consent("example.com"),"confirm true wins");
    write_config(dir,"{\"join_handler\":{\"confirm\":true,"
        "\"allowed_hosts\":[]}}");
    collab_consent_reload();

    /* Owner-link preflight never replaces a different saved owner key and
       rejects a seed/public-key mismatch before touching the network. */
    {
        const char *owner_room="aaaaaaaaaaaaaaaaaaaaaaaaaa";
        uint8_t saved_sk[64], saved_pk[32], seed[32], pk[32];
        CollabLink owner_link;
        CHECK(collab_owner_keypair(owner_room,saved_sk,saved_pk,err,
            sizeof(err)),"create saved owner key");
        {
            char path[2048], alias[2048];
            uint8_t rejected_sk[64], rejected_pk[32];
            struct stat st;
            const char *alias_room="bbbbbbbbbbbbbbbbbbbbbbbbb4";
            snprintf(path,sizeof(path),"%s/tompouce/collab/rooms/%s.json",
                dir,owner_room);
            snprintf(alias,sizeof(alias),"%s/tompouce/collab/rooms/%s.json",
                dir,alias_room);
            CHECK(symlink(path,alias)==0,"owner alias fixture");
            CHECK(!collab_owner_keypair(alias_room,rejected_sk,rejected_pk,err,
                sizeof(err)),"owner symlink refused");
            CHECK(lstat(alias,&st)==0 && S_ISLNK(st.st_mode),
                "owner symlink preserved");
            CHECK(unlink(alias)==0,"remove owner alias fixture");
            CHECK(chmod(path,0644)==0,"owner permissions fixture");
            CHECK(!collab_owner_keypair(owner_room,rejected_sk,rejected_pk,err,
                sizeof(err)),"exposed owner key refused");
            CHECK(stat(path,&st)==0 && (st.st_mode&0777)==0644,
                "exposed owner key preserved");
            CHECK(chmod(path,0600)==0,"restore fixture permissions");
        }
        fixture_link(&owner_link);
        owner_link.kind=COLLAB_LINK_OWNER;
        snprintf(owner_link.room,sizeof(owner_link.room),"%s",owner_room);
        memset(seed,0x5a,sizeof(seed));
        CHECK(crypto_sign_seed_keypair(pk,owner_link.isk,seed)==0,
            "owner link keypair");
        memcpy(owner_link.owner_seed,seed,sizeof(seed));
        memcpy(owner_link.opk,pk,sizeof(pk));
        CHECK(!collab_join_link(&owner_link,NULL,err,sizeof(err)),
            "conflicting owner link refused");
        CHECK(strstr(err,"conflicts")!=NULL,"owner conflict text");
        {
            uint8_t check_sk[64], check_pk[32];
            CHECK(collab_owner_keypair(owner_room,check_sk,check_pk,err,
                sizeof(err)),"saved owner key readable");
            CHECK(!memcmp(check_sk,saved_sk,64) &&
                !memcmp(check_pk,saved_pk,32),"saved owner key unchanged");
            sodium_memzero(check_sk,sizeof(check_sk));
            sodium_memzero(check_pk,sizeof(check_pk));
        }
        owner_link.opk[0]^=1;
        CHECK(!collab_join_link(&owner_link,NULL,err,sizeof(err)),
            "owner seed mismatch refused");
        CHECK(strstr(err,"does not match")!=NULL,"owner mismatch text");
        cl_link_clear(&owner_link);
        sodium_memzero(saved_sk,sizeof(saved_sk));
        sodium_memzero(saved_pk,sizeof(saved_pk));
        sodium_memzero(seed,sizeof(seed));
        sodium_memzero(pk,sizeof(pk));
    }

    /* With no terminal, accepting still stops at UI initialization. */
    fixture_link(&link);
    snprintf(link.host,sizeof(link.host),"127.0.0.1");
    link.port=1;
    CHECK(cl_build_link(&link,0,text,sizeof(text))>0,"cli fixture");
    CHECK(run_cli(text,"n",output,sizeof(output))==0,"cli decline exit");
    CHECK(strstr(output,"host=127.0.0.1:1")!=NULL &&
        strstr(output,room)!=NULL && strstr(output,"owner=")!=NULL &&
        strstr(output,"join this room?")!=NULL &&
        strstr(output,"join cancelled")!=NULL,"cli decline prompt");
    CHECK(strstr(output,key_b64)==NULL,"decline hides key");
    CHECK(run_cli(text,"y",output,sizeof(output))==1,"cli accept needs a terminal");
    CHECK(strstr(output,"join this room?")!=NULL &&
        strstr(output,"join cancelled")==NULL &&
        strstr(output,"terminal initialization failed")!=NULL,"cli accept prompt");
    CHECK(strstr(output,key_b64)==NULL,"accept hides key");

    /* Bare lobby links carry no fragment: same host/path grammar,
       COLLAB_LINK_LOBBY kind, no secret material to clear. */
    {
        CollabLink lobby;
        char detail[512];
        snprintf(text,sizeof(text),"https://example.com/j/%s",room);
        CHECK(cl_parse_link(text,&lobby,err,sizeof(err)),"bare lobby parses");
        CHECK(lobby.kind==COLLAB_LINK_LOBBY,"bare lobby kind");
        CHECK(!strcmp(lobby.host,"example.com") && lobby.port==443,
            "bare lobby host");
        CHECK(!strcmp(lobby.room,room),"bare lobby room");
        CHECK(cl_describe_link(&lobby,detail,sizeof(detail)),
            "lobby describe ok");
        CHECK(strstr(detail,"public lobby")!=NULL,"lobby warns no E2E");
        CHECK(strstr(detail,"resets when empty")!=NULL,
            "lobby describe mentions reset");
        cl_link_clear(&lobby);
        snprintf(text,sizeof(text),"tompouce://join/example.com/%s",room);
        CHECK(cl_parse_link(text,&lobby,err,sizeof(err)),
            "bare native lobby parses");
        CHECK(lobby.kind==COLLAB_LINK_LOBBY &&
            !strcmp(lobby.host,"example.com") && lobby.port==443,
            "bare native lobby fields");
        /* Lobby links round-trip through the builder as bare links
           (no fragment, no secrets). */
        CHECK(cl_build_link(&lobby,1,custom,sizeof(custom))>0,
            "bare lobby builds");
        CHECK(!strcmp(custom,text),"bare lobby round-trips");
        lobby.plaintext=1;
        lobby.port=80;
        CHECK(cl_build_link(&lobby,1,custom,sizeof(custom))>0,
            "native plaintext lobby builds");
        CHECK(cl_parse_link(custom,&parsed,err,sizeof(err)) &&
            parsed.kind==COLLAB_LINK_LOBBY && parsed.plaintext &&
            parsed.port==80,"native plaintext lobby preserves transport");
        cl_link_clear(&parsed);
        cl_link_clear(&lobby);
        /* IPv6 authorities keep their zone id through the URL encoding. */
        memset(&lobby,0,sizeof(lobby));
        lobby.kind=COLLAB_LINK_LOBBY;
        lobby.plaintext=1;
        lobby.port=80;
        snprintf(lobby.host,sizeof(lobby.host),"fe80::1%%Eth0");
        snprintf(lobby.room,sizeof(lobby.room),"%s",room);
        CHECK(cl_build_link(&lobby,0,custom,sizeof(custom))>0,
            "IPv6 zone lobby builds");
        CHECK(!strncmp(custom,"http://[fe80::1%25Eth0]/j/",
            strlen("http://[fe80::1%25Eth0]/j/")),
            "IPv6 zone is URL-encoded");
        CHECK(cl_parse_link(custom,&parsed,err,sizeof(err)) &&
            parsed.kind==COLLAB_LINK_LOBBY && parsed.plaintext &&
            parsed.port==80 && !strcmp(parsed.host,"fe80::1%Eth0"),
            "IPv6 zone lobby round-trips");
        cl_link_clear(&parsed);
        cl_link_clear(&lobby);
        /* Non-room paths, owner paths and queries still need a fragment. */
        expect_bad("https://example.com/j/room");
        expect_bad("https://example.com/o/mfrggzdfmztwq2lknnwg23tpoa");
        expect_bad("https://example.com/j/mfrggzdfmztwq2lknnwg23tpoa?x=1");
        expect_bad("https://example.com/x/mfrggzdfmztwq2lknnwg23tpoa");
        expect_bad("tompouce://join/example.com");
        expect_bad("https://example.com/j/not-a-room");
        expect_bad("http://[localhost]/j/mfrggzdfmztwq2lknnwg23tpoa");
        expect_bad("http://[fe80::1%lo]/j/mfrggzdfmztwq2lknnwg23tpoa");
        expect_bad("http://[fd00::1%25lo]/j/mfrggzdfmztwq2lknnwg23tpoa");
        expect_bad("http://127.1/j/mfrggzdfmztwq2lknnwg23tpoa");
    }

    /* Roster accessors fail closed with no joined room: unknown member
       gets the "?" role and "member-<id>" nick, both returning 0. */
    {
        char role[16], nick[64];
        snprintf(role,sizeof(role),"x");
        CHECK(!collab_member_role(999,role,sizeof(role)),
            "unknown member role fails");
        CHECK(!strcmp(role,"?"),"unknown member role placeholder");
        CHECK(!collab_member_nick(999,nick,sizeof(nick)),
            "unknown member nick falls back");
        CHECK(!strcmp(nick,"member-999"),"unknown member nick text");
    }

    /* Short join code (§14.4): canonical text, wrong-passphrase and
       tamper rejection, and an exact invite field round-trip. */
    {
        CollabLink code_link, opened;
        CollabCodeBlob blob, bad;
        CollabInviteCode generated;
        uint8_t seed[32], pk[32];
        char canonical[CL_CODE_LEN+1];
        memset(&code_link,0,sizeof(code_link));
        memset(&opened,0,sizeof(opened));
        code_link.kind=COLLAB_LINK_INVITE;
        snprintf(code_link.room,sizeof(code_link.room),"%s",
            "mfrggzdfmztwq2lknnwg23tpoa");
        randombytes_buf(code_link.opk,sizeof(code_link.opk));
        randombytes_buf(code_link.invite_id,
            sizeof(code_link.invite_id));
        randombytes_buf(code_link.room_key,sizeof(code_link.room_key));
        randombytes_buf(seed,sizeof(seed));
        CHECK(crypto_sign_seed_keypair(pk,code_link.isk,seed)==0,
            "invite seed keypair");
        code_link.epoch=7;
        CHECK(cl_code_generate(generated.code,generated.passphrase),
            "code generate");
        CHECK(strlen(generated.code)==CL_CODE_LEN &&
            generated.code[4]=='-' && generated.code[9]=='-',
            "code shape");
        CHECK(strlen(generated.passphrase)==CL_PASS_LEN &&
            generated.passphrase[4]=='-' &&
            generated.passphrase[9]=='-' &&
            generated.passphrase[14]=='-',"passphrase shape");
        CHECK(cl_code_normalize("k7qf92xmpd4t",canonical,
            sizeof(canonical),0),"code normalize");
        CHECK(!strcmp(canonical,"K7QF-92XM-PD4T"),"code canonical text");
        CHECK(cl_code_wrap(&code_link,generated.code,generated.passphrase,
            &blob,NULL,0),"code wrap");
        CHECK(blob.wlen==CL_CODE_W_V2,"code uses private room payload");
        snprintf(opened.host,sizeof(opened.host),"%s","127.0.0.1");
        opened.port=7420;
        opened.plaintext=1;
        CHECK(cl_code_unwrap(&blob,generated.code,generated.passphrase,
            &opened,NULL,0),"code unwrap");
        CHECK(opened.kind==COLLAB_LINK_INVITE &&
            !strcmp(opened.room,code_link.room) &&
            !memcmp(opened.opk,code_link.opk,sizeof(opened.opk)) &&
            !memcmp(opened.invite_id,code_link.invite_id,
                sizeof(opened.invite_id)) &&
            !memcmp(opened.isk,code_link.isk,sizeof(opened.isk)) &&
            !memcmp(opened.room_key,code_link.room_key,
                sizeof(opened.room_key)) && opened.epoch==7,
            "code round-trip fields");
        memset(&bad,0,sizeof(bad));
        snprintf(opened.room,sizeof(opened.room),"%s",code_link.room);
        CHECK(!cl_code_unwrap(&blob,generated.code,
            "AAAA-AAAA-AAAA-AAAA",&opened,NULL,0),
            "wrong passphrase rejected");
        bad=blob;
        bad.w[30]^=1;
        CHECK(!cl_code_unwrap(&bad,generated.code,generated.passphrase,
            &opened,NULL,0),"tampered blob rejected");
        bad=blob;
        bad.memlimit=1;
        CHECK(!cl_code_unwrap(&bad,generated.code,generated.passphrase,
            &opened,NULL,0),"hostile KDF rejected");
        CHECK(!cl_code_unwrap(&blob,generated.code,"",&opened,NULL,0),
            "empty passphrase rejected");
        snprintf(opened.room,sizeof(opened.room),"%s","aaaaaaaaaaaaaaaaaaaaaaaaaa");
        CHECK(strcmp(opened.room,code_link.room),"distinct expected room");
        CHECK(!cl_code_unwrap(&blob,generated.code,generated.passphrase,
            &opened,NULL,0),"wrong expected room rejected");
        cl_link_clear(&code_link);
        cl_link_clear(&opened);
        sodium_memzero(&blob,sizeof(blob));
        sodium_memzero(&bad,sizeof(bad));
        sodium_memzero(&generated,sizeof(generated));
    }
    cl_link_clear(&link);
    snprintf(path,sizeof(path),"%s/tompouce/collab.json",dir);
    unlink(path);
    snprintf(path,sizeof(path),
        "%s/tompouce/collab/rooms/aaaaaaaaaaaaaaaaaaaaaaaaaa.json",dir);
    unlink(path);
    snprintf(path,sizeof(path),"%s/tompouce/collab/rooms",dir);
    rmdir(path);
    snprintf(path,sizeof(path),"%s/tompouce/collab",dir);
    rmdir(path);
    snprintf(path,sizeof(path),"%s/tompouce",dir);
    rmdir(path);
    rmdir(dir);
    puts("collab link ok");
    return 0;
}
