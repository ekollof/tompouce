#include "collab_link.h"
#include "collab_crypto.h"
#include "collab_proto.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sodium.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#define CL_ZONE_MAX 32

static void cl_fail(char *err, size_t errlen, const char *what) {
    if (err && errlen) {
        snprintf(err,errlen,"collab link: %s",what);
        err[errlen-1]=0;
    }
}
void cl_link_clear(CollabLink *link) {
    if (!link) return;
    sodium_memzero(link,sizeof(*link));
}
static int cl_port(const char *text, size_t len, unsigned *port) {
    unsigned value=0;
    size_t i;
    if (!len) return 0;
    for (i=0;i<len;i++) {
        if (text[i]<'0' || text[i]>'9') return 0;
        value=value*10+(unsigned)(text[i]-'0');
        if (value>65535) return 0;
    }
    if (!value) return 0;
    *port=value;
    return 1;
}
static int cl_dns_label(const char *text, size_t len) {
    size_t i;
    if (!len || len>63) return 0;
    if (!((text[0]>='a' && text[0]<='z') ||
          (text[0]>='A' && text[0]<='Z') ||
          (text[0]>='0' && text[0]<='9'))) return 0;
    if (!((text[len-1]>='a' && text[len-1]<='z') ||
          (text[len-1]>='A' && text[len-1]<='Z') ||
          (text[len-1]>='0' && text[len-1]<='9'))) return 0;
    for (i=1;i+1<len;i++) {
        char c=text[i];
        if (!((c>='a' && c<='z') || (c>='A' && c<='Z') ||
              (c>='0' && c<='9') || c=='-')) return 0;
    }
    return 1;
}
int cl_host_ok(const char *text, size_t len) {
    char copy[CL_HOST_MAX+1];
    char *zone;
    struct in6_addr v6;
    struct in_addr v4;
    size_t start=0, i;
    int numeric=1;
    if (!text || !len || len>CL_HOST_MAX || memchr(text,0,len)) return 0;
    memcpy(copy,text,len);
    copy[len]=0;
    zone=strchr(copy,'%');
    if (zone) {
        size_t zn;
        *zone=0;
        zone++;
        zn=strlen(zone);
        if (!zn || zn>CL_ZONE_MAX) return 0;
        for (i=0;i<zn;i++) {
            char c=zone[i];
            if (!((c>='a' && c<='z') || (c>='A' && c<='Z') ||
                  (c>='0' && c<='9') || c=='.' || c=='_' || c=='-'))
                return 0;
        }
        if (!strchr(copy,':')) return 0;
    }
    len=strlen(copy);
    if (!len) return 0;
    if (memchr(copy,':',len))
        return inet_pton(AF_INET6,copy,&v6)==1 &&
            (!zone || IN6_IS_ADDR_LINKLOCAL(&v6));
    for (i=0;i<len;i++)
        if ((copy[i]<'0' || copy[i]>'9') && copy[i]!='.') numeric=0;
    if (numeric) return inet_pton(AF_INET,copy,&v4)==1;
    for (i=0;i<=len;i++) {
        if (i==len || copy[i]=='.') {
            if (!cl_dns_label(copy+start,i-start)) return 0;
            start=i+1;
        }
    }
    return 1;
}
static int cl_authority(const char *text, size_t len, char *host,
    size_t host_cap, unsigned default_port, unsigned *port,
    int *explicit_port) {
    const char *close=NULL;
    size_t host_len, i;
    unsigned parsed=default_port;
    if (explicit_port) *explicit_port=0;
    if (!text || !host || !port || !len || memchr(text,0,len) ||
        memchr(text,'@',len) || memchr(text,'/',len) ||
        memchr(text,'?',len) || memchr(text,'#',len)) return 0;
    if (text[0]=='[') {
        close=memchr(text,']',len);
        if (!close || close==text+1 || !memchr(text+1,':',
                (size_t)(close-text-1))) return 0;
        host_len=(size_t)(close-text-1);
        if (close+1<text+len) {
            if (close[1]!=':' ||
                !cl_port(close+2,(size_t)(text+len-close-2),&parsed)) return 0;
            if (explicit_port) *explicit_port=1;
        } else if (close+1!=text+len) {
            return 0;
        }
        text++;
    } else {
        const char *colon=memchr(text,':',len);
        if (colon) {
            if (memchr(colon+1,':',(size_t)(text+len-colon-1))) return 0;
            host_len=(size_t)(colon-text);
            if (!cl_port(colon+1,(size_t)(text+len-colon-1),&parsed)) return 0;
            if (explicit_port) *explicit_port=1;
        } else {
            host_len=len;
        }
    }
    if (!host_len || host_len>=host_cap) return 0;
    memcpy(host,text,host_len);
    host[host_len]=0;
    for (i=0;i<host_len;i++) {
        if (host[i]=='%') {
            if (i+3>=host_len || host[i+1]!='2' || host[i+2]!='5')
                return 0;
            memmove(host+i+1,host+i+3,host_len-(i+3)+1);
            host_len-=2;
            break;
        }
        if (host[i]>='A' && host[i]<='Z')
            host[i]=(char)(host[i]-'A'+'a');
    }
    if (!cl_host_ok(host,host_len)) return 0;
    host[host_len]=0;
    *port=parsed;
    return 1;
}
int cl_parse_authority(const char *text, size_t len, char *host,
    size_t host_cap, unsigned default_port, unsigned *port) {
    return cl_authority(text,len,host,host_cap,default_port,port,NULL);
}
static int cl_epoch(const char *text, size_t len, uint16_t *epoch) {
    unsigned value=0;
    size_t i;
    if (!len || (len>1 && text[0]=='0')) return 0;
    for (i=0;i<len;i++) {
        if (text[i]<'0' || text[i]>'9') return 0;
        value=value*10+(unsigned)(text[i]-'0');
        if (value>65535) return 0;
    }
    *epoch=(uint16_t)value;
    return 1;
}
static int cl_secret(const char *text, uint8_t out[64], uint8_t seed[32]) {
    uint8_t decoded[64], pk[32], sk[64];
    size_t decoded_len=0;
    int ok=0;
    if (!cp_b64_decode(text,decoded,sizeof(decoded),&decoded_len) ||
        (decoded_len!=32 && decoded_len!=64)) goto done;
    if (decoded_len==64) {
        if (crypto_sign_seed_keypair(pk,sk,decoded)!=0 ||
            sodium_memcmp(sk,decoded,sizeof(sk))!=0) goto done;
        memcpy(out,decoded,sizeof(sk));
        memcpy(seed,decoded,CCR_SEED_BYTES);
    } else {
        if (crypto_sign_seed_keypair(pk,sk,decoded)!=0) goto done;
        memcpy(out,sk,sizeof(sk));
        memcpy(seed,decoded,CCR_SEED_BYTES);
    }
    ok=1;
done:
    sodium_memzero(decoded,sizeof(decoded));
    sodium_memzero(pk,sizeof(pk));
    sodium_memzero(sk,sizeof(sk));
    return ok;
}
int cl_parse_link_n(const char *text, size_t len, CollabLink *out,
    char *err, size_t errlen) {
    const char *fragment, *path, *part, *end;
    size_t scheme_len, path_len, room_offset=3;
    char host[CL_HOST_MAX+1], room[27], value[128];
    unsigned port=443, seen=0, allowed;
    uint16_t epoch=0;
    uint8_t opk[32], room_key[32], invite_id[16], isk[64], owner_seed[32];
    CollabLinkKind kind=COLLAB_LINK_INVITE;
    int plaintext=0, explicit_port=0, ok=0;
    if (!out) {
        cl_fail(err,errlen,"no output");
        return 0;
    }
    memset(out,0,sizeof(*out));
    if (!text || !len || len>CL_LINK_MAX || memchr(text,0,len)) {
        cl_fail(err,errlen,"bad length or embedded NUL");
        return 0;
    }
    fragment=memchr(text,'#',len);
    if (fragment && fragment==text+len-1) {
        cl_fail(err,errlen,"missing fragment or query rejected");
        return 0;
    }
    if (memchr(text,'?',fragment?(size_t)(fragment-text):len)) {
        cl_fail(err,errlen,"missing fragment or query rejected");
        return 0;
    }
    if (len>=7 && strncmp(text,"http://",7)==0) {
        scheme_len=7;
        port=80;
        plaintext=1;
    } else if (len>=8 && strncmp(text,"https://",8)==0) {
        scheme_len=8;
    } else if (len>=16 && strncmp(text,"tompouce://join/",16)==0) {
        scheme_len=16;
    } else {
        cl_fail(err,errlen,"unsupported scheme");
        return 0;
    }
    path=memchr(text+scheme_len,'/',
        (size_t)((fragment?fragment:text+len)-text-scheme_len));
    if (!path || !cl_authority(text+scheme_len,(size_t)(path-text-scheme_len),
            host,sizeof(host),port,&port,&explicit_port)) {
        cl_fail(err,errlen,"bad authority");
        return 0;
    }
    path_len=(size_t)((fragment?fragment:text+len)-path);
    if (!fragment || (scheme_len==16 && path_len==27 &&
            (size_t)(text+len-fragment)==4 && !memcmp(fragment,"#p=1",4))) {
        /* Bare room link: a public-lobby join carries no secret
           material, so there is no fragment to parse. Anything that is
           not exactly /j/<room> (or the tompouce-native /<room>) is
           still rejected here, and the director admits only actual
           lobbies. */
        if (!((path_len==29 && !memcmp(path,"/j/",3)) ||
                (scheme_len==16 && path_len==27 && path[0]=='/'))) {
            cl_fail(err,errlen,"missing fragment or query rejected");
            return 0;
        }
        kind=COLLAB_LINK_LOBBY;
        room_offset=path_len==27?1:3;
        if (fragment) {
            plaintext=1;
            if (!explicit_port) port=80;
        }
    } else if ((path_len==29 && !memcmp(path,"/j/",3)) ||
        (scheme_len==16 && path_len==27 && path[0]=='/')) {
        kind=COLLAB_LINK_INVITE;
        room_offset=path_len==27?1:3;
        allowed=(1u<<0)|(1u<<1)|(1u<<2)|(1u<<3)|(1u<<4)|(1u<<5)|
            (1u<<7);
    } else if (path_len==29 && !memcmp(path,"/o/",3)) {
        kind=COLLAB_LINK_OWNER;
        allowed=(1u<<0)|(1u<<4)|(1u<<5)|(1u<<6)|(1u<<7);
    } else {
        cl_fail(err,errlen,"bad room path");
        return 0;
    }
    memcpy(room,path+room_offset,26);
    room[26]=0;
    if (!ccr_room_ok(room)) {
        cl_fail(err,errlen,"bad room id");
        return 0;
    }
    if (kind==COLLAB_LINK_LOBBY) {
        out->kind=kind;
        snprintf(out->host,sizeof(out->host),"%s",host);
        out->port=port;
        out->plaintext=plaintext;
        snprintf(out->room,sizeof(out->room),"%s",room);
        ok=1;
        goto done;
    }
    part=fragment+1;
    while (part<text+len) {
        const char *eq;
        size_t key_len, value_len, decoded_len=0;
        unsigned bit=0;
        end=memchr(part,'&',(size_t)(text+len-part));
        if (!end) end=text+len;
        eq=memchr(part,'=',(size_t)(end-part));
        if (!eq || eq==part || eq+1==end) {
            cl_fail(err,errlen,"bad fragment parameter");
            goto done;
        }
        key_len=(size_t)(eq-part);
        value_len=(size_t)(end-eq-1);
        if (value_len>=sizeof(value)) {
            cl_fail(err,errlen,"fragment value too long");
            goto done;
        }
        memcpy(value,eq+1,value_len);
        value[value_len]=0;
        if (key_len==1 && part[0]=='v') bit=1u<<0;
        else if (key_len==1 && part[0]=='o') bit=1u<<1;
        else if (key_len==1 && part[0]=='n') bit=1u<<2;
        else if (key_len==1 && part[0]=='i') bit=1u<<3;
        else if (key_len==1 && part[0]=='k') bit=1u<<4;
        else if (key_len==1 && part[0]=='e') bit=1u<<5;
        else if (key_len==1 && part[0]=='s') bit=1u<<6;
        else if (key_len==1 && part[0]=='p') bit=1u<<7;
        else {
            cl_fail(err,errlen,"unknown fragment parameter");
            goto done;
        }
        if (!(allowed&bit) || (seen&bit)) {
            cl_fail(err,errlen,"duplicate or unexpected parameter");
            goto done;
        }
        seen|=bit;
        if (bit==(1u<<0)) {
            if (strcmp(value,"1")) {
                cl_fail(err,errlen,"unsupported version");
                goto done;
            }
        } else if (bit==(1u<<1)) {
            if (!cp_b64_decode(value,opk,sizeof(opk),&decoded_len) ||
                decoded_len!=sizeof(opk)) {
                cl_fail(err,errlen,"bad owner key");
                goto done;
            }
        } else if (bit==(1u<<2)) {
            if (strlen(value)!=26 ||
                !cp_b32_decode(value,invite_id,sizeof(invite_id),&decoded_len) ||
                decoded_len!=sizeof(invite_id)) {
                cl_fail(err,errlen,"bad invite id");
                goto done;
            }
        } else if (bit==(1u<<3)) {
            if (!cl_secret(value,isk,owner_seed)) {
                cl_fail(err,errlen,"bad invite secret");
                goto done;
            }
        } else if (bit==(1u<<4)) {
            if (!cp_b64_decode(value,room_key,sizeof(room_key),&decoded_len) ||
                decoded_len!=sizeof(room_key)) {
                cl_fail(err,errlen,"bad room key");
                goto done;
            }
        } else if (bit==(1u<<5)) {
            if (!cl_epoch(value,value_len,&epoch)) {
                cl_fail(err,errlen,"bad epoch");
                goto done;
            }
        } else if (bit==(1u<<6)) {
            if (!cl_secret(value,isk,owner_seed)) {
                cl_fail(err,errlen,"bad owner seed");
                goto done;
            }
            if (crypto_sign_ed25519_sk_to_pk(opk,isk)!=0) {
                cl_fail(err,errlen,"bad owner key");
                goto done;
            }
        } else if (bit==(1u<<7)) {
            if (strcmp(value,"1")) {
                cl_fail(err,errlen,"bad transport parameter");
                goto done;
            }
            plaintext=1;
        }
        if (end==text+len-1) {
            cl_fail(err,errlen,"empty fragment parameter");
            goto done;
        }
        part=end<text+len?end+1:text+len;
    }
    if (kind==COLLAB_LINK_INVITE) {
        unsigned required=(1u<<0)|(1u<<1)|(1u<<2)|(1u<<3)|(1u<<4)|(1u<<5);
        if ((seen&required)!=required) {
            cl_fail(err,errlen,"missing invite parameter");
            goto done;
        }
    } else {
        unsigned required=(1u<<0)|(1u<<4)|(1u<<5)|(1u<<6);
        if ((seen&required)!=required) {
            cl_fail(err,errlen,"missing owner parameter");
            goto done;
        }
    }
    if (plaintext && scheme_len==8) {
        cl_fail(err,errlen,"transport parameter not allowed on https");
        goto done;
    }
    if (plaintext && !explicit_port) port=80;
    out->kind=kind;
    snprintf(out->host,sizeof(out->host),"%s",host);
    out->port=port;
    out->plaintext=plaintext;
    snprintf(out->room,sizeof(out->room),"%s",room);
    memcpy(out->opk,opk,sizeof(opk));
    if (kind==COLLAB_LINK_INVITE)
        memcpy(out->invite_id,invite_id,sizeof(invite_id));
    memcpy(out->isk,isk,sizeof(isk));
    memcpy(out->room_key,room_key,sizeof(room_key));
    out->epoch=epoch;
    if (kind==COLLAB_LINK_OWNER)
        memcpy(out->owner_seed,owner_seed,sizeof(owner_seed));
    ok=1;
done:
    sodium_memzero(value,sizeof(value));
    sodium_memzero(opk,sizeof(opk));
    sodium_memzero(room_key,sizeof(room_key));
    sodium_memzero(invite_id,sizeof(invite_id));
    sodium_memzero(isk,sizeof(isk));
    sodium_memzero(owner_seed,sizeof(owner_seed));
    if (!ok) cl_link_clear(out);
    return ok;
}
int cl_parse_link(const char *text, CollabLink *out, char *err, size_t errlen) {
    return cl_parse_link_n(text,text?strnlen(text,CL_LINK_MAX+1):0,out,err,
        errlen);
}
static int cl_build_authority(const CollabLink *link, char *out, size_t cap) {
    char host[CL_HOST_MAX+1], enc[CL_HOST_MAX+8];
    size_t i, e=0, len=strnlen(link->host,sizeof(link->host));
    int n;
    if (!cl_host_ok(link->host,len)) return 0;
    memcpy(host,link->host,len+1);
    for (i=0;i<len && host[i]!='%';i++)
        if (host[i]>='A' && host[i]<='Z')
            host[i]=(char)(host[i]-'A'+'a');
    for (i=0;i<len;i++) {
        if (host[i]=='%') {
            if (e+3>=sizeof(enc)) return 0;
            enc[e++]='%';
            enc[e++]='2';
            enc[e++]='5';
        } else {
            if (e+1>=sizeof(enc)) return 0;
            enc[e++]=host[i];
        }
    }
    enc[e]=0;
    if ((!link->plaintext && link->port==443) ||
        (link->plaintext && link->port==80)) {
        if (strchr(host,':')) n=snprintf(out,cap,"[%s]",enc);
        else n=snprintf(out,cap,"%s",enc);
    } else if (strchr(host,':')) {
        n=snprintf(out,cap,"[%s]:%u",enc,link->port);
    } else {
        n=snprintf(out,cap,"%s:%u",enc,link->port);
    }
    return n>0 && (size_t)n<cap;
}
size_t cl_build_link(const CollabLink *link, int custom_scheme, char *out,
    size_t cap) {
    char authority[CL_HOST_MAX+16], o[45], n[27], i[87], k[45], s[45];
    size_t olen, nlen, ilen, klen, slen, wrote=0;
    int len;
    if (!out || !cap) return 0;
    out[0]=0;
    if (!link ||
        strnlen(link->room,sizeof(link->room))==sizeof(link->room) ||
        !link->port || link->port>65535 || !ccr_room_ok(link->room) ||
        !cl_build_authority(link,authority,sizeof(authority))) return 0;
    olen=cp_b64_encode(link->opk,sizeof(link->opk),o,sizeof(o));
    klen=cp_b64_encode(link->room_key,sizeof(link->room_key),k,sizeof(k));
    if (link->kind==COLLAB_LINK_LOBBY) {
        /* Native plaintext lobbies need a transport marker. */
        if (custom_scheme)
            len=snprintf(out,cap,"tompouce://join/%s/%s%s",
                authority,link->room,link->plaintext?"#p=1":"");
        else
            len=snprintf(out,cap,"%s%s/j/%s",
                link->plaintext?"http://":"https://",authority,link->room);
        if (len<0 || (size_t)len>=cap) goto done;
        wrote=(size_t)len;
        out[wrote]=0;
        goto done;
    }
    if (!olen || !klen) goto done;
    if (link->kind==COLLAB_LINK_INVITE) {
        nlen=cp_b32_encode(link->invite_id,sizeof(link->invite_id),n,sizeof(n));
        ilen=cp_b64_encode(link->isk,sizeof(link->isk),i,sizeof(i));
        if (nlen!=26 || !ilen) goto done;
        if (custom_scheme)
            len=snprintf(out,cap,"tompouce://join/%s/%s"
                "#v=1&o=%s&n=%s&i=%s&k=%s&e=%u%s",
                authority,link->room,o,n,i,k,(unsigned)link->epoch,
                link->plaintext?"&p=1":"");
        else
            len=snprintf(out,cap,"%s%s/j/%s"
                "#v=1&o=%s&n=%s&i=%s&k=%s&e=%u",
                link->plaintext?"http://":"https://",authority,link->room,
                o,n,i,k,(unsigned)link->epoch);
    } else if (link->kind==COLLAB_LINK_OWNER) {
        slen=cp_b64_encode(link->owner_seed,sizeof(link->owner_seed),s,
            sizeof(s));
        if (!slen) goto done;
        if (custom_scheme)
            len=snprintf(out,cap,"tompouce://join/%s/o/%s"
                "#v=1&s=%s&k=%s&e=%u%s",authority,link->room,s,k,
                (unsigned)link->epoch,link->plaintext?"&p=1":"");
        else
            len=snprintf(out,cap,"%s%s/o/%s#v=1&s=%s&k=%s&e=%u",
                link->plaintext?"http://":"https://",authority,link->room,
                s,k,(unsigned)link->epoch);
    } else {
        goto done;
    }
    if (len<0 || (size_t)len>=cap) goto done;
    wrote=(size_t)len;
    out[wrote]=0;
done:
    sodium_memzero(o,sizeof(o));
    sodium_memzero(n,sizeof(n));
    sodium_memzero(i,sizeof(i));
    sodium_memzero(k,sizeof(k));
    sodium_memzero(s,sizeof(s));
    if (!wrote) sodium_memzero(out,cap);
    return wrote;
}
int cl_describe_link(const CollabLink *link, char *out, size_t cap) {
    char authority[CL_HOST_MAX+16], fingerprint[17];
    const char *role;
    int len;
    if (!link || !out || !cap ||
        strnlen(link->room,sizeof(link->room))==sizeof(link->room) ||
        !link->port || link->port>65535 || !ccr_room_ok(link->room) ||
        !cl_build_authority(link,authority,sizeof(authority))) return 0;
    if (link->kind==COLLAB_LINK_LOBBY) {
        len=snprintf(out,cap,"host=%s room=%s transport=%s public lobby "
            "(NOT end-to-end encrypted; resets when empty)",
            authority,link->room,link->plaintext?"plaintext ws":"TLS wss");
        return len>0 && (size_t)len<cap;
    }
    ccr_fingerprint(link->opk,fingerprint);
    role=link->kind==COLLAB_LINK_OWNER?"owner":
        "invite role (verified after admission)";
    len=snprintf(out,cap,"host=%s room=%s transport=%s owner=%s role=%s",
        authority,link->room,link->plaintext?"plaintext ws":"TLS wss",
        fingerprint,role);
    return len>0 && (size_t)len<cap;
}
/* --- short join codes (§14.4) --- */
static const char cl_code_alphabet[]="ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

static int cl_code_bare(const char *in, char *out, int want) {
    int n=0;
    if (!in || !out) return 0;
    while (*in) {
        unsigned char c=(unsigned char)*in++;
        if (c=='-' || c==' ' || c=='\t') continue;
        if (c>='a' && c<='z') c=(unsigned char)(c-'a'+'A');
        if (!strchr(cl_code_alphabet,c) || n>=want) return 0;
        out[n++]=(char)c;
    }
    if (n!=want) return 0;
    out[n]=0;
    return 1;
}

static void cl_code_format(const char *bare, int n, char *out) {
    int i, o=0;
    for (i=0;i<n;i++) {
        if (i && i%4==0) out[o++]='-';
        out[o++]=bare[i];
    }
    out[o]=0;
}

int cl_code_normalize(const char *in, char *out, size_t cap, int passphrase) {
    char bare[17];
    int want=passphrase?16:12;
    size_t need=(size_t)want+(size_t)(want-1)/4+1;
    if (!out || cap<need || !cl_code_bare(in,bare,want)) return 0;
    cl_code_format(bare,want,out);
    return 1;
}

int cl_code_generate(char code[CL_CODE_LEN+1],
    char passphrase[CL_PASS_LEN+1]) {
    unsigned char raw[28];
    char bare[17];
    int i;
    if (!code || !passphrase) return 0;
    randombytes_buf(raw,sizeof(raw));
    for (i=0;i<12;i++) bare[i]=(char)cl_code_alphabet[raw[i]&31];
    cl_code_format(bare,12,code);
    for (i=0;i<16;i++) bare[i]=(char)cl_code_alphabet[raw[12+i]&31];
    cl_code_format(bare,16,passphrase);
    sodium_memzero(raw,sizeof(raw));
    sodium_memzero(bare,sizeof(bare));
    return 1;
}

static int cl_code_ad(const char *room, const char *code, char *ad,
    size_t cap) {
    int n;
    n=room?snprintf(ad,cap,"tpc-code-v1%s%s",room,code):
        snprintf(ad,cap,"tpc-code-v2%s",code);
    return n>0 && (size_t)n<cap?n:0;
}

int cl_code_wrap(const CollabLink *link, const char *code,
    const char *passphrase, CollabCodeBlob *out, char *err, size_t errlen) {
    uint8_t p[CL_CODE_W_V2-24-crypto_aead_xchacha20poly1305_ietf_ABYTES];
    uint8_t kw[32], nonce[24];
    char code_text[CL_CODE_LEN+1], pass_bare[17], ad[64];
    unsigned long long clen=0;
    size_t roomlen=0;
    int adlen;
    if (!link || link->kind!=COLLAB_LINK_INVITE || !out ||
        !ccr_room_ok(link->room) ||
        !cl_code_normalize(code,code_text,sizeof(code_text),0) ||
        !cl_code_bare(passphrase,pass_bare,16)) {
        cl_fail(err,errlen,"bad join-code input");
        return 0;
    }
    adlen=cl_code_ad(NULL,code_text,ad,sizeof(ad));
    if (!adlen || !cp_b32_decode(link->room,p+115,16,&roomlen) ||
        roomlen!=16) {
        cl_fail(err,errlen,"bad join-code AD");
        return 0;
    }
    p[0]=2;
    memcpy(p+1,link->opk,sizeof(link->opk));
    memcpy(p+33,link->invite_id,sizeof(link->invite_id));
    memcpy(p+49,link->isk,32); /* Ed25519 seed */
    memcpy(p+81,link->room_key,sizeof(link->room_key));
    p[113]=(uint8_t)(link->epoch>>8);
    p[114]=(uint8_t)link->epoch;
    randombytes_buf(out->salt,sizeof(out->salt));
    if (crypto_pwhash(kw,sizeof(kw),pass_bare,strlen(pass_bare),
            out->salt,CL_CODE_OPS,CL_CODE_MEMLIMIT,
            crypto_pwhash_ALG_ARGON2ID13)!=0) {
        sodium_memzero(p,sizeof(p));
        sodium_memzero(pass_bare,sizeof(pass_bare));
        cl_fail(err,errlen,"join-code KDF failed");
        return 0;
    }
    if (24+sizeof(p)+crypto_aead_xchacha20poly1305_ietf_ABYTES>
            sizeof(out->w)) {
        sodium_memzero(p,sizeof(p));
        sodium_memzero(pass_bare,sizeof(pass_bare));
        sodium_memzero(kw,sizeof(kw));
        cl_fail(err,errlen,"join-code blob too large");
        return 0;
    }
    randombytes_buf(nonce,sizeof(nonce));
    memcpy(out->w,nonce,sizeof(nonce));
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(out->w+24,&clen,p,
            sizeof(p),(const unsigned char *)ad,(unsigned long long)adlen,
            NULL,nonce,kw)!=0) {
        sodium_memzero(p,sizeof(p));
        sodium_memzero(pass_bare,sizeof(pass_bare));
        sodium_memzero(kw,sizeof(kw));
        cl_fail(err,errlen,"join-code wrap failed");
        return 0;
    }
    out->wlen=(size_t)(24+clen);
    out->memlimit=CL_CODE_MEMLIMIT;
    out->ops=CL_CODE_OPS;
    out->argon2id=1;
    sodium_memzero(p,sizeof(p));
    sodium_memzero(pass_bare,sizeof(pass_bare));
    sodium_memzero(kw,sizeof(kw));
    sodium_memzero(ad,sizeof(ad));
    return 1;
}

int cl_code_unwrap(const CollabCodeBlob *blob, const char *code,
    const char *passphrase, CollabLink *link, char *err, size_t errlen) {
    uint8_t p[CL_CODE_W_V2-24-crypto_aead_xchacha20poly1305_ietf_ABYTES];
    uint8_t kw[32], pk[32];
    char code_text[CL_CODE_LEN+1], pass_bare[17], ad[64];
    unsigned long long plen=0;
    char room[27];
    int adlen, v2;
    if (!blob || !link || !blob->argon2id ||
        (blob->wlen!=CL_CODE_W_V2 && (blob->wlen!=CL_CODE_W_V1 ||
          !ccr_room_ok(link->room))) ||
        blob->wlen>sizeof(blob->w) ||
        blob->memlimit<(16u*1024u*1024u) ||
        blob->memlimit>(512u*1024u*1024u) || blob->ops<1 || blob->ops>10 ||
        !cl_code_normalize(code,code_text,sizeof(code_text),0) ||
        !cl_code_bare(passphrase,pass_bare,16)) {
        cl_fail(err,errlen,"bad join-code blob");
        return 0;
    }
    v2=blob->wlen==CL_CODE_W_V2;
    adlen=cl_code_ad(v2?NULL:link->room,code_text,ad,sizeof(ad));
    if (!adlen) {
        cl_fail(err,errlen,"bad join-code AD");
        return 0;
    }
    if (crypto_pwhash(kw,sizeof(kw),pass_bare,strlen(pass_bare),
            blob->salt,blob->ops,blob->memlimit,
            crypto_pwhash_ALG_ARGON2ID13)!=0) {
        sodium_memzero(pass_bare,sizeof(pass_bare));
        cl_fail(err,errlen,"join-code KDF failed");
        return 0;
    }
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(p,&plen,NULL,
            blob->w+24,blob->wlen-24,(const unsigned char *)ad,
            (unsigned long long)adlen,blob->w,kw)!=0 ||
        plen!=blob->wlen-24-crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        p[0]!=(v2?2:1) || (v2 &&
          (!cp_b32_encode(p+115,16,room,sizeof(room)) ||
            (link->room[0] && strcmp(link->room,room))))) {
        sodium_memzero(p,sizeof(p));
        sodium_memzero(pass_bare,sizeof(pass_bare));
        sodium_memzero(kw,sizeof(kw));
        cl_fail(err,errlen,"wrong code or passphrase");
        return 0;
    }
    link->kind=COLLAB_LINK_INVITE;
    memcpy(link->opk,p+1,sizeof(link->opk));
    memcpy(link->invite_id,p+33,sizeof(link->invite_id));
    if (crypto_sign_seed_keypair(pk,link->isk,p+49)!=0) {
        sodium_memzero(p,sizeof(p));
        sodium_memzero(pass_bare,sizeof(pass_bare));
        sodium_memzero(kw,sizeof(kw));
        cl_fail(err,errlen,"join-code invite key");
        return 0;
    }
    memcpy(link->room_key,p+81,sizeof(link->room_key));
    if (v2) memcpy(link->room,room,sizeof(room));
    link->epoch=(uint16_t)(((uint16_t)p[113]<<8)|p[114]);
    sodium_memzero(p,sizeof(p));
    sodium_memzero(pk,sizeof(pk));
    sodium_memzero(pass_bare,sizeof(pass_bare));
    sodium_memzero(kw,sizeof(kw));
    sodium_memzero(ad,sizeof(ad));
    return 1;
}
