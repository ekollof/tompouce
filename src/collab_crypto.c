#include "collab_crypto.h"
#include "collab_proto.h"
#include <cjson/cJSON.h>
#include <sodium.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
/* E2E crypto (docs/multiplayer.md sections 13.5, 14.1, 14.5). Fail closed:
   every entry point validates lengths and room ids before touching sodium,
   and every failure path wipes stack key material it can. */
int ccr_room_ok(const char *room_id) {
    size_t i;
    if (!room_id) return 0;
    for (i=0;i<CCR_ROOM_ID_LEN;i++) {
        unsigned char c=(unsigned char)room_id[i];
        if (!((c>='a' && c<='z') || (c>='2' && c<='7'))) return 0;
    }
    return room_id[CCR_ROOM_ID_LEN]==0;
}
static void put_u16be(uint8_t *out, uint16_t value) {
    out[0]=(uint8_t)(value>>8);
    out[1]=(uint8_t)value;
}
static void put_u32be(uint8_t *out, uint32_t value) {
    out[0]=(uint8_t)(value>>24);
    out[1]=(uint8_t)(value>>16);
    out[2]=(uint8_t)(value>>8);
    out[3]=(uint8_t)value;
}
static uint16_t get_u16be(const uint8_t *in) {
    return (uint16_t)(((uint16_t)in[0]<<8)|in[1]);
}
int ccr_init(void) {
    return sodium_init()>=0;
}
/* --- master seed (section 14.1) --- */
int ccr_config_open(int rooms) {
    char config[1024], prefix[1024];
    const char *base=getenv("XDG_CONFIG_HOME");
    const char *parts[]={"tompouce","collab","rooms"};
    int fd;
    if (!base || base[0]!='/') {
        base=getenv("HOME");
        if (!base || base[0]!='/') return -1;
        int n=snprintf(config,sizeof(config),"%s/.config",base);
        if (n<0 || (size_t)n>=sizeof(config)) return -1;
        base=config;
    }
    size_t length=strnlen(base,sizeof(prefix));
    if (!length || length>=sizeof(prefix)) return -1;
    for (size_t i=1;i<=length;i++) {
        struct stat st;
        if (base[i]!='/' && base[i]!=0) continue;
        memcpy(prefix,base,i);
        prefix[i]=0;
        if (mkdir(prefix,0700)!=0 &&
            (stat(prefix,&st)!=0 || !S_ISDIR(st.st_mode))) return -1;
    }
    fd=open(base,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    for (size_t i=0;fd>=0 && i<(rooms?3u:2u);i++) {
        int next=-1;
        struct stat st;
        if (mkdirat(fd,parts[i],0700)==0 || errno==EEXIST)
            next=openat(fd,parts[i],O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        close(fd);
        fd=next;
        if (fd>=0 && (fstat(fd,&st)!=0 || st.st_uid!=geteuid() ||
                (st.st_mode&0022))) {
            close(fd);
            return -1;
        }
    }
    return fd;
}
int ccr_identity_load_or_create(uint8_t seed[CCR_SEED_BYTES], char *err,
    size_t errlen) {
    uint8_t bytes[CCR_SEED_BYTES+1];
    char tmp[40];
    int dir, fd, ok=0;
    ssize_t got;
    struct stat st;
    if (!seed) return 0;
    dir=ccr_config_open(0);
    if (dir<0 || flock(dir,LOCK_EX|LOCK_NB)!=0) goto done;
    fd=openat(dir,"identity.key",O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if (fd>=0) {
        got=(fstat(fd,&st)==0 && S_ISREG(st.st_mode) &&
            st.st_uid==geteuid() && (st.st_mode&0777)==0600)?
            read(fd,bytes,sizeof(bytes)):-1;
        close(fd);
        if (got<0) goto done;
        if (got==CCR_SEED_BYTES && st.st_size==CCR_SEED_BYTES) {
            ok=1;
            goto done;
        }
        if (st.st_size==CCR_SEED_BYTES) goto done;
    } else if (errno!=ENOENT) goto done;
    randombytes_buf(bytes,CCR_SEED_BYTES);
    snprintf(tmp,sizeof(tmp),".identity-%08x%08x",randombytes_random(),
        randombytes_random());
    fd=openat(dir,tmp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) goto done;
    got=fchmod(fd,0600)==0?write(fd,bytes,CCR_SEED_BYTES):-1;
    if (close(fd)==0 && got==CCR_SEED_BYTES &&
        renameat(dir,tmp,dir,"identity.key")==0)
        ok=1;
    else unlinkat(dir,tmp,0);
done:
    if (dir>=0) close(dir);
    if (ok) memcpy(seed,bytes,CCR_SEED_BYTES);
    else if (err && errlen>0)
        snprintf(err,errlen,"cannot safely load or create identity.key");
    sodium_memzero(bytes,sizeof(bytes));
    return ok;
}
/* --- key derivation (sections 13.5, 14.1) --- */
int ccr_room_keypair(const uint8_t master[CCR_SEED_BYTES],
    const char *room_id, uint8_t pk[CCR_PK_BYTES],
    uint8_t sk[CCR_SK_BYTES]) {
    uint8_t digest[crypto_hash_sha256_BYTES];
    uint8_t seed[crypto_sign_SEEDBYTES];
    uint64_t subkey;
    int i;
    if (!master || !pk || !sk || !ccr_room_ok(room_id)) return 0;
    crypto_hash_sha256(digest,(const uint8_t *)room_id,CCR_ROOM_ID_LEN);
    subkey=0;
    for (i=0;i<8;i++) subkey|=(uint64_t)digest[i]<<(8*i);
    if (crypto_kdf_derive_from_key(seed,sizeof(seed),subkey,CCR_KDF_MEMBER,
            master)!=0) {
        sodium_memzero(seed,sizeof(seed));
        return 0;
    }
    if (crypto_sign_seed_keypair(pk,sk,seed)!=0) {
        sodium_memzero(seed,sizeof(seed));
        return 0;
    }
    sodium_memzero(seed,sizeof(seed));
    return 1;
}
void ccr_admission_key(const uint8_t room_key[CCR_KEY_BYTES],
    uint8_t out[CCR_KEY_BYTES]) {
    crypto_kdf_derive_from_key(out,CCR_KEY_BYTES,0,CCR_KDF_ADMISSION,
        room_key);
}
void ccr_subkey(const uint8_t room_key[CCR_KEY_BYTES], uint64_t id,
    uint8_t out[CCR_KEY_BYTES]) {
    crypto_kdf_derive_from_key(out,CCR_KEY_BYTES,id,CCR_KDF_SUBKEYS,
        room_key);
}
/* --- auth (section 13.5) --- */
static int ccr_auth_msg(const uint8_t challenge[CCR_CHALLENGE_BYTES],
    const char *room_id, const uint8_t pk[CCR_PK_BYTES], uint8_t *msg,
    size_t cap) {
    static const char context[]="tompouce-collab-v1";
    size_t need=sizeof(context)-1+CCR_CHALLENGE_BYTES+CCR_ROOM_ID_LEN+
        CCR_PK_BYTES;
    if (!challenge || !pk || !ccr_room_ok(room_id) || !msg || cap<need)
        return 0;
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,challenge,CCR_CHALLENGE_BYTES);
    memcpy(msg+sizeof(context)-1+CCR_CHALLENGE_BYTES,room_id,
        CCR_ROOM_ID_LEN);
    memcpy(msg+sizeof(context)-1+CCR_CHALLENGE_BYTES+CCR_ROOM_ID_LEN,pk,
        CCR_PK_BYTES);
    return 1;
}
int ccr_auth_sign(const uint8_t sk[CCR_SK_BYTES],
    const uint8_t challenge[CCR_CHALLENGE_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint8_t sig[CCR_SIG_BYTES]) {
    uint8_t msg[18+CCR_CHALLENGE_BYTES+CCR_ROOM_ID_LEN+CCR_PK_BYTES];
    unsigned long long siglen=0;
    if (!sk || !sig || !ccr_auth_msg(challenge,room_id,pk,msg,sizeof(msg)))
        return 0;
    if (crypto_sign_detached(sig,&siglen,msg,sizeof(msg),sk)!=0 ||
        siglen!=CCR_SIG_BYTES) {
        sodium_memzero(msg,sizeof(msg));
        return 0;
    }
    sodium_memzero(msg,sizeof(msg));
    return 1;
}
int ccr_auth_verify(const uint8_t pk[CCR_PK_BYTES],
    const uint8_t challenge[CCR_CHALLENGE_BYTES], const char *room_id,
    const uint8_t sig[CCR_SIG_BYTES]) {
    uint8_t msg[18+CCR_CHALLENGE_BYTES+CCR_ROOM_ID_LEN+CCR_PK_BYTES];
    int ok;
    if (!pk || !sig || !ccr_auth_msg(challenge,room_id,pk,msg,sizeof(msg)))
        return 0;
    ok=crypto_sign_verify_detached(sig,msg,sizeof(msg),pk)==0;
    sodium_memzero(msg,sizeof(msg));
    return ok;
}
int ccr_proof(const uint8_t admission[CCR_KEY_BYTES],
    const uint8_t challenge[CCR_CHALLENGE_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint8_t mac[CCR_KEY_BYTES]) {
    uint8_t material[CCR_CHALLENGE_BYTES+CCR_ROOM_ID_LEN+CCR_PK_BYTES];
    if (!admission || !mac || !ccr_room_ok(room_id) || !challenge || !pk)
        return 0;
    memcpy(material,challenge,CCR_CHALLENGE_BYTES);
    memcpy(material+CCR_CHALLENGE_BYTES,room_id,CCR_ROOM_ID_LEN);
    memcpy(material+CCR_CHALLENGE_BYTES+CCR_ROOM_ID_LEN,pk,CCR_PK_BYTES);
    if (crypto_generichash(mac,CCR_KEY_BYTES,material,sizeof(material),
            admission,CCR_KEY_BYTES)!=0) {
        sodium_memzero(material,sizeof(material));
        return 0;
    }
    sodium_memzero(material,sizeof(material));
    return 1;
}
/* --- sealed records (section 14.5) --- */
#define CCR_CTRL_AD "tpc-ctrl-v1"
#define CCR_FRAME_AD "tpc-frame-v1"
static int ccr_ctrl_ad(const char *room_id, uint16_t epoch, uint8_t type,
    uint16_t slot, const uint8_t author_pk[CCR_PK_BYTES],
    uint8_t *ad, size_t cap) {
    size_t need=11+CCR_ROOM_ID_LEN+2+1+2+CCR_PK_BYTES;
    if (!ccr_room_ok(room_id) || !author_pk || !ad || cap<need) return 0;
    memcpy(ad,CCR_CTRL_AD,11);
    memcpy(ad+11,room_id,CCR_ROOM_ID_LEN);
    put_u16be(ad+11+CCR_ROOM_ID_LEN,epoch);
    ad[11+CCR_ROOM_ID_LEN+2]=type;
    put_u16be(ad+11+CCR_ROOM_ID_LEN+3,slot);
    memcpy(ad+11+CCR_ROOM_ID_LEN+5,author_pk,CCR_PK_BYTES);
    return 1;
}
static int ccr_frame_ad(const char *room_id, uint16_t epoch, uint16_t slot,
    uint8_t kind, uint32_t seq, const uint8_t author_pk[CCR_PK_BYTES],
    uint8_t *ad, size_t cap) {
    size_t need=12+CCR_ROOM_ID_LEN+2+2+1+4+CCR_PK_BYTES;
    if (!ccr_room_ok(room_id) || !author_pk || !ad || cap<need) return 0;
    memcpy(ad,CCR_FRAME_AD,12);
    memcpy(ad+12,room_id,CCR_ROOM_ID_LEN);
    put_u16be(ad+12+CCR_ROOM_ID_LEN,epoch);
    put_u16be(ad+12+CCR_ROOM_ID_LEN+2,slot);
    ad[12+CCR_ROOM_ID_LEN+4]=kind;
    put_u32be(ad+12+CCR_ROOM_ID_LEN+5,seq);
    memcpy(ad+12+CCR_ROOM_ID_LEN+9,author_pk,CCR_PK_BYTES);
    return 1;
}
int ccr_seal_ctrl_nonce(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint8_t type, uint16_t slot,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES],
    const uint8_t nonce[CCR_NONCE_BYTES], const uint8_t *msg, size_t msglen,
    uint8_t **out, size_t *outlen) {
    uint8_t ad[11+CCR_ROOM_ID_LEN+2+1+2+CCR_PK_BYTES];
    uint8_t sig[CCR_SIG_BYTES];
    uint8_t *blob=NULL, *ct, *signed_msg=NULL;
    unsigned long long ctlen=0, siglen=0;
    size_t total, signed_len;
    if (!key || !author_pk || !author_sk || !nonce || !msg || !msglen ||
        !out || !outlen) return 0;
    if (msglen>CP_COMPOSITE_MAX) return 0;
    if (!ccr_ctrl_ad(room_id,epoch,type,slot,author_pk,ad,sizeof(ad)))
        return 0;
    total=2+CCR_NONCE_BYTES+msglen+CCR_TAG_BYTES+CCR_SIG_BYTES;
    blob=malloc(total);
    if (!blob) return 0;
    put_u16be(blob,epoch);
    memcpy(blob+2,nonce,CCR_NONCE_BYTES);
    ct=blob+2+CCR_NONCE_BYTES;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(ct,&ctlen,msg,msglen,ad,
            sizeof(ad),NULL,nonce,key)!=0) {
        sodium_memzero(blob,total);
        free(blob);
        return 0;
    }
    /* Sign AD ‖ nonce ‖ ciphertext ‖ tag, exactly as verifiers rebuild. */
    signed_len=sizeof(ad)+CCR_NONCE_BYTES+(size_t)ctlen;
    signed_msg=malloc(signed_len);
    if (!signed_msg) {
        sodium_memzero(blob,total);
        free(blob);
        return 0;
    }
    memcpy(signed_msg,ad,sizeof(ad));
    memcpy(signed_msg+sizeof(ad),nonce,CCR_NONCE_BYTES);
    memcpy(signed_msg+sizeof(ad)+CCR_NONCE_BYTES,ct,(size_t)ctlen);
    if (crypto_sign_detached(sig,&siglen,signed_msg,signed_len,
            author_sk)!=0 || siglen!=CCR_SIG_BYTES) {
        sodium_memzero(signed_msg,signed_len);
        free(signed_msg);
        sodium_memzero(blob,total);
        free(blob);
        return 0;
    }
    sodium_memzero(signed_msg,signed_len);
    free(signed_msg);
    memcpy(blob+2+CCR_NONCE_BYTES+msglen+CCR_TAG_BYTES,sig,CCR_SIG_BYTES);
    *out=blob;
    *outlen=total;
    return 1;
}
int ccr_seal_ctrl(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint8_t type, uint16_t slot,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES], const uint8_t *msg, size_t msglen,
    uint8_t **out, size_t *outlen) {
    uint8_t nonce[CCR_NONCE_BYTES];
    int ok;
    randombytes_buf(nonce,sizeof(nonce));
    ok=ccr_seal_ctrl_nonce(key,room_id,epoch,type,slot,author_pk,author_sk,
        nonce,msg,msglen,out,outlen);
    sodium_memzero(nonce,sizeof(nonce));
    return ok;
}
/* Typed open: the caller supplies the expected epoch/type/slot (routing
   fields from the director) and they are verified as part of the AD. */
int ccr_open_ctrl_typed(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t exp_epoch, uint8_t exp_type, uint16_t exp_slot,
    const uint8_t author_pk[CCR_PK_BYTES], const uint8_t *in, size_t inlen,
    uint8_t **msg, size_t *msglen, uint16_t *got_epoch, uint8_t *got_type,
    uint16_t *got_slot);
int ccr_open_ctrl_typed(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t exp_epoch, uint8_t exp_type, uint16_t exp_slot,
    const uint8_t author_pk[CCR_PK_BYTES], const uint8_t *in, size_t inlen,
    uint8_t **msg, size_t *msglen, uint16_t *got_epoch, uint8_t *got_type,
    uint16_t *got_slot) {
    uint8_t ad[11+CCR_ROOM_ID_LEN+2+1+2+CCR_PK_BYTES];
    const uint8_t *nonce, *ct, *tag, *sig;
    size_t ctlen;
    uint8_t *signed_msg=NULL, *plain=NULL;
    unsigned long long plainlen=0;
    uint16_t in_epoch;
    size_t signed_len;
    if (!key || !author_pk || !in || !msg || !msglen) return 0;
    if (!ccr_room_ok(room_id)) return 0;
    if (inlen<2+CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES+1) return 0;
    if (inlen>2+CCR_NONCE_BYTES+CP_COMPOSITE_MAX+CCR_TAG_BYTES+
        CCR_SIG_BYTES) return 0;
    in_epoch=get_u16be(in);
    if (in_epoch!=exp_epoch) return 0;
    nonce=in+2;
    ctlen=inlen-(2+CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES);
    ct=nonce+CCR_NONCE_BYTES;
    tag=ct+ctlen;
    sig=tag+CCR_TAG_BYTES;
    if (!ccr_ctrl_ad(room_id,exp_epoch,exp_type,exp_slot,author_pk,ad,
            sizeof(ad))) return 0;
    signed_len=sizeof(ad)+CCR_NONCE_BYTES+ctlen+CCR_TAG_BYTES;
    signed_msg=malloc(signed_len);
    if (!signed_msg) return 0;
    memcpy(signed_msg,ad,sizeof(ad));
    memcpy(signed_msg+sizeof(ad),nonce,CCR_NONCE_BYTES);
    memcpy(signed_msg+sizeof(ad)+CCR_NONCE_BYTES,ct,ctlen+CCR_TAG_BYTES);
    if (crypto_sign_verify_detached(sig,signed_msg,signed_len,
            author_pk)!=0) {
        sodium_memzero(signed_msg,signed_len);
        free(signed_msg);
        return -1;
    }
    sodium_memzero(signed_msg,signed_len);
    free(signed_msg);
    plain=malloc(ctlen+1);
    if (!plain) return 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(plain,&plainlen,NULL,ct,
            ctlen+CCR_TAG_BYTES,ad,sizeof(ad),nonce,key)!=0) {
        sodium_memzero(plain,ctlen+1);
        free(plain);
        return -2;
    }
    plain[plainlen]=0;
    *msg=plain;
    *msglen=(size_t)plainlen;
    if (got_epoch) *got_epoch=in_epoch;
    if (got_type) *got_type=exp_type;
    if (got_slot) *got_slot=exp_slot;
    return 1;
}
int ccr_seal_frame(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES], const uint8_t *payload,
    size_t payloadlen, uint8_t **out, size_t *outlen) {
    uint8_t nonce[CCR_NONCE_BYTES];
    randombytes_buf(nonce,sizeof(nonce));
    {
        int ok;
        uint8_t fixed[CCR_NONCE_BYTES];
        memcpy(fixed,nonce,sizeof(fixed));
        sodium_memzero(nonce,sizeof(nonce));
        ok=ccr_seal_frame_nonce(key,room_id,epoch,slot,kind,seq,author_pk,
            author_sk,fixed,payload,payloadlen,out,outlen);
        sodium_memzero(fixed,sizeof(fixed));
        return ok;
    }
}
int ccr_seal_frame_nonce(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES],
    const uint8_t nonce[CCR_NONCE_BYTES], const uint8_t *payload,
    size_t payloadlen, uint8_t **out, size_t *outlen);
int ccr_seal_frame_nonce(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES],
    const uint8_t author_sk[CCR_SK_BYTES],
    const uint8_t nonce[CCR_NONCE_BYTES], const uint8_t *payload,
    size_t payloadlen, uint8_t **out, size_t *outlen) {
    uint8_t ad[12+CCR_ROOM_ID_LEN+2+2+1+4+CCR_PK_BYTES];
    uint8_t sig[CCR_SIG_BYTES];
    uint8_t *blob=NULL, *ct;
    unsigned long long ctlen=0, siglen=0;
    size_t total;
    uint8_t *signed_msg=NULL;
    if (!key || !author_pk || !author_sk || !nonce || !payload ||
        !payloadlen || !out || !outlen) return 0;
    /* Wire caps apply to the sealed blob (nonce+ct+tag+sig), so the
       plaintext must leave room for the 104-byte seal overhead. */
    if (payloadlen>((kind==3 || kind==CP_BIN_RESYNC_SNAPSHOT)?
            CP_SNAPSHOT_MAX:CP_BIN_PAYLOAD_MAX)-
        (CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES)) return 0;
    if (!ccr_frame_ad(room_id,epoch,slot,kind,seq,author_pk,ad,sizeof(ad)))
        return 0;
    total=CCR_NONCE_BYTES+payloadlen+CCR_TAG_BYTES+CCR_SIG_BYTES;
    blob=malloc(total);
    if (!blob) return 0;
    memcpy(blob,nonce,CCR_NONCE_BYTES);
    ct=blob+CCR_NONCE_BYTES;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(ct,&ctlen,payload,
            payloadlen,ad,sizeof(ad),NULL,nonce,key)!=0) {
        sodium_memzero(blob,total);
        free(blob);
        return 0;
    }
    signed_msg=malloc(sizeof(ad)+CCR_NONCE_BYTES+(size_t)ctlen);
    if (!signed_msg) {
        sodium_memzero(blob,total);
        free(blob);
        return 0;
    }
    memcpy(signed_msg,ad,sizeof(ad));
    memcpy(signed_msg+sizeof(ad),nonce,CCR_NONCE_BYTES);
    memcpy(signed_msg+sizeof(ad)+CCR_NONCE_BYTES,ct,(size_t)ctlen);
    if (crypto_sign_detached(sig,&siglen,signed_msg,
            sizeof(ad)+CCR_NONCE_BYTES+(size_t)ctlen,author_sk)!=0 ||
        siglen!=CCR_SIG_BYTES) {
        sodium_memzero(signed_msg,sizeof(ad)+CCR_NONCE_BYTES+(size_t)ctlen);
        free(signed_msg);
        sodium_memzero(blob,total);
        free(blob);
        return 0;
    }
    sodium_memzero(signed_msg,sizeof(ad)+CCR_NONCE_BYTES+(size_t)ctlen);
    free(signed_msg);
    memcpy(blob+CCR_NONCE_BYTES+payloadlen+CCR_TAG_BYTES,sig,CCR_SIG_BYTES);
    *out=blob;
    *outlen=total;
    return 1;
}
int ccr_open_frame(const uint8_t key[CCR_KEY_BYTES], const char *room_id,
    uint16_t epoch, uint16_t slot, uint8_t kind, uint32_t seq,
    const uint8_t author_pk[CCR_PK_BYTES], const uint8_t *in, size_t inlen,
    uint8_t **payload, size_t *payloadlen) {
    uint8_t ad[12+CCR_ROOM_ID_LEN+2+2+1+4+CCR_PK_BYTES];
    const uint8_t *nonce, *ct, *tag, *sig;
    size_t ctlen;
    uint8_t *signed_msg=NULL, *plain=NULL;
    unsigned long long plainlen=0;
    if (!key || !author_pk || !in || !payload || !payloadlen) return 0;
    if (inlen<CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES+1) return 0;
    if (inlen>CCR_NONCE_BYTES+((kind==3 || kind==CP_BIN_RESYNC_SNAPSHOT)?
            CP_SNAPSHOT_MAX:
        CP_BIN_PAYLOAD_MAX)+CCR_TAG_BYTES+CCR_SIG_BYTES) return 0;
    if (!ccr_frame_ad(room_id,epoch,slot,kind,seq,author_pk,ad,sizeof(ad)))
        return 0;
    nonce=in;
    ctlen=inlen-(CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES);
    ct=nonce+CCR_NONCE_BYTES;
    tag=ct+ctlen;
    sig=tag+CCR_TAG_BYTES;
    signed_msg=malloc(sizeof(ad)+CCR_NONCE_BYTES+ctlen+CCR_TAG_BYTES);
    if (!signed_msg) return 0;
    memcpy(signed_msg,ad,sizeof(ad));
    memcpy(signed_msg+sizeof(ad),nonce,CCR_NONCE_BYTES);
    memcpy(signed_msg+sizeof(ad)+CCR_NONCE_BYTES,ct,ctlen+CCR_TAG_BYTES);
    if (crypto_sign_verify_detached(sig,signed_msg,sizeof(ad)+
            CCR_NONCE_BYTES+ctlen+CCR_TAG_BYTES,author_pk)!=0) {
        sodium_memzero(signed_msg,sizeof(ad)+CCR_NONCE_BYTES+ctlen+
            CCR_TAG_BYTES);
        free(signed_msg);
        return -1;
    }
    sodium_memzero(signed_msg,sizeof(ad)+CCR_NONCE_BYTES+ctlen+CCR_TAG_BYTES);
    free(signed_msg);
    plain=malloc(ctlen+1);
    if (!plain) return 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(plain,&plainlen,NULL,ct,
            ctlen+CCR_TAG_BYTES,ad,sizeof(ad),nonce,key)!=0) {
        sodium_memzero(plain,ctlen+1);
        free(plain);
        return -2;
    }
    plain[plainlen]=0;
    *payload=plain;
    *payloadlen=(size_t)plainlen;
    return 1;
}
/* --- eval/profile records --- */
char *ccr_eval_json(int slot, uint64_t seq, const char *body) {
    cJSON *root=NULL;
    char *text=NULL;
    size_t length;
    if (slot<0 || slot>=CP_SLOTS_MAX || !body) return NULL;
    length=strlen(body);
    if (length>CP_EVAL_BODY_MAX || seq>9007199254740992ULL) return NULL;
    root=cJSON_CreateObject();
    if (!root) return NULL;
    if (!cJSON_AddNumberToObject(root,"v",1) ||
        !cJSON_AddNumberToObject(root,"slot",(double)slot) ||
        !cJSON_AddNumberToObject(root,"seq",(double)seq) ||
        !cJSON_AddStringToObject(root,"body",body)) {
        cJSON_Delete(root);
        return NULL;
    }
    text=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return text;
}
int ccr_eval_parse(const char *text, size_t len, int *slot, uint64_t *seq,
    char **body) {
    cJSON *root=NULL;
    const cJSON *version, *slot_item, *seq_item, *body_item;
    double slot_value, seq_value;
    int ok=0;
    if (!text || !len || len>CP_EVAL_BODY_MAX+1024) return 0;
    root=cp_parse_object(text,len);
    if (!root) return 0;
    version=cJSON_GetObjectItemCaseSensitive(root,"v");
    slot_item=cJSON_GetObjectItemCaseSensitive(root,"slot");
    seq_item=cJSON_GetObjectItemCaseSensitive(root,"seq");
    body_item=cJSON_GetObjectItemCaseSensitive(root,"body");
    if (!cJSON_IsNumber(version) || version->valuedouble!=1) goto done;
    if (!cJSON_IsNumber(slot_item)) goto done;
    slot_value=slot_item->valuedouble;
    if (slot_value<0 || slot_value>=CP_SLOTS_MAX ||
        slot_value!=(double)(int)slot_value)
        goto done;
    if (!cJSON_IsNumber(seq_item)) goto done;
    seq_value=seq_item->valuedouble;
    if (!(seq_value>=0) || seq_value>9007199254740992.0 ||
        seq_value!=(double)(uint64_t)seq_value) goto done;
    if (!cJSON_IsString(body_item) || !body_item->valuestring) goto done;
    if (strlen(body_item->valuestring)>CP_EVAL_BODY_MAX) goto done;
    if (body) {
        char *copy=strdup(body_item->valuestring);
        if (!copy) goto done;
        *body=copy;
    }
    if (slot) *slot=(int)slot_value;
    if (seq) *seq=(uint64_t)seq_value;
    ok=1;
done:
    cJSON_Delete(root);
    return ok;
}
char *ccr_profile_json(const char *nick, const char *color_or_null) {
    cJSON *root=NULL;
    char *text=NULL;
    if (!nick || !nick[0] || strlen(nick)>32) return NULL;
    if (color_or_null && strlen(color_or_null)>64) return NULL;
    root=cJSON_CreateObject();
    if (!root) return NULL;
    if (!cJSON_AddNumberToObject(root,"v",1) ||
        !cJSON_AddStringToObject(root,"nick",nick) ||
        (color_or_null && !cJSON_AddStringToObject(root,"color",
            color_or_null))) {
        cJSON_Delete(root);
        return NULL;
    }
    text=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return text;
}
int ccr_profile_parse(const char *text, size_t len, char *nick,
    size_t nickcap, char *color, size_t colorcap) {
    cJSON *root=NULL;
    const cJSON *version, *nick_item, *color_item;
    size_t nick_length;
    int ok=0;
    if (!text || !len || len>2048 || !nick || !nickcap) return 0;
    root=cp_parse_object(text,len);
    if (!root) return 0;
    version=cJSON_GetObjectItemCaseSensitive(root,"v");
    nick_item=cJSON_GetObjectItemCaseSensitive(root,"nick");
    color_item=cJSON_GetObjectItemCaseSensitive(root,"color");
    if (!cJSON_IsNumber(version) || version->valuedouble!=1) goto done;
    if (!cJSON_IsString(nick_item) || !nick_item->valuestring) goto done;
    nick_length=strlen(nick_item->valuestring);
    if (!nick_length || nick_length>32 || nick_length>=nickcap) goto done;
    if (!cJSON_IsString(color_item) && color_item) goto done;
    if (cJSON_IsString(color_item)) {
        if (strlen(color_item->valuestring)>64) goto done;
        if (color && colorcap) {
            snprintf(color,colorcap,"%s",color_item->valuestring);
        }
    } else if (color && colorcap) color[0]=0;
    snprintf(nick,nickcap,"%s",nick_item->valuestring);
    ok=1;
done:
    cJSON_Delete(root);
    return ok;
}
/* --- slider record (type 6) --- */
char *ccr_slider_json(int site, double value, uint64_t num, unsigned den) {
    cJSON *root=NULL, *cycle=NULL;
    char *text=NULL;
    char numerator[24];
    if (site<0 || site>=CP_EVAL_BODY_MAX || !isfinite(value) ||
        num>=9007199254740992ULL ||
        (den!=1 && den!=2 && den!=4 && den!=8 && den!=16 && den!=32 &&
            den!=64)) return NULL;
    root=cJSON_CreateObject();
    cycle=cJSON_CreateArray();
    if (!root || !cycle) goto done;
    if (!cJSON_AddNumberToObject(root,"v",1) ||
        !cJSON_AddNumberToObject(root,"site",site) ||
        !cJSON_AddNumberToObject(root,"value",value)) goto done;
    if (!cJSON_AddItemToObject(root,"at_cycle",cycle)) goto done;
    cycle=NULL;
    {
        cJSON *pair=cJSON_GetObjectItemCaseSensitive(root,"at_cycle");
        int n=snprintf(numerator,sizeof(numerator),"%" PRIu64,num);
        if (n<0 || (size_t)n>=sizeof(numerator)) goto done;
        cJSON *item=cJSON_CreateRaw(numerator);
        if (!item || !cJSON_AddItemToArray(pair,item)) {
            cJSON_Delete(item);
            goto done;
        }
        item=cJSON_CreateNumber(den);
        if (!item || !cJSON_AddItemToArray(pair,item)) {
            cJSON_Delete(item);
            goto done;
        }
    }
    text=cJSON_PrintUnformatted(root);
done:
    if (cycle) cJSON_Delete(cycle);
    cJSON_Delete(root);
    return text;
}

/* Check the numeric spelling before cJSON rounds it to binary64. The
   only fractional field is value. Slider keys are fixed ASCII literals. */
static int slider_json_tokens(const char *p, const char *end) {
    int fractional=0;
    while (p<end) {
        if (*p=='"') {
            const char *key=++p;
            while (p<end && *p!='"') {
                if (*p<'a' || *p>'z') {
                    if (*p!='_') return 0;
                }
                p++;
            }
            if (p==end) return 0;
            fractional=p-key==5 && !memcmp(key,"value",5);
            p++;
        } else if (*p=='-' || (*p>='0' && *p<='9')) {
            if (*p=='-') p++;
            if (p==end || *p<'0' || *p>'9') return 0;
            if (*p++!='0')
                while (p<end && *p>='0' && *p<='9') p++;
            if (fractional && p<end && *p=='.') {
                p++;
                if (p==end || *p<'0' || *p>'9') return 0;
                while (p<end && *p>='0' && *p<='9') p++;
            }
            if (fractional && p<end && (*p=='e' || *p=='E')) {
                p++;
                if (p<end && (*p=='+' || *p=='-')) p++;
                if (p==end || *p<'0' || *p>'9') return 0;
                while (p<end && *p>='0' && *p<='9') p++;
            }
            fractional=0;
            if (p<end && !strchr(",]} \t\r\n",*p)) return 0;
        } else {
            if (!strchr("{}[],: \t\r\n",*p)) return 0;
            p++;
        }
    }
    return 1;
}

int ccr_slider_parse(const char *text, size_t len, int *site, double *value,
    uint64_t *num, unsigned *den) {
    cJSON *root=NULL;
    const cJSON *version, *site_item, *value_item, *cycle, *n, *d;
    double sv, vv, nv, dv;
    const char *end=NULL;
    int ok=0;
    if (!text || !len || len>CCR_SLIDER_JSON_MAX || !site || !value ||
        !num || !den || memchr(text,0,len) ||
        !slider_json_tokens(text,text+len)) return 0;
    root=cJSON_ParseWithLengthOpts(text,len,&end,0);
    if (!root) return 0;
    while (end<text+len && strchr(" \t\r\n",*end)) end++;
    if (end!=text+len || !cJSON_IsObject(root) ||
        cJSON_GetArraySize(root)!=4) goto done;
    version=cJSON_GetObjectItemCaseSensitive(root,"v");
    site_item=cJSON_GetObjectItemCaseSensitive(root,"site");
    value_item=cJSON_GetObjectItemCaseSensitive(root,"value");
    cycle=cJSON_GetObjectItemCaseSensitive(root,"at_cycle");
    if (!cJSON_IsNumber(version) || version->valuedouble!=1) goto done;
    if (!cJSON_IsNumber(site_item)) goto done;
    sv=site_item->valuedouble;
    if (!isfinite(sv) || sv<0 || sv>=CP_EVAL_BODY_MAX ||
        sv!=(double)(int)sv) goto done;
    if (!cJSON_IsNumber(value_item)) goto done;
    vv=value_item->valuedouble;
    if (!isfinite(vv)) goto done;
    if (!cJSON_IsArray(cycle) || cJSON_GetArraySize(cycle)!=2) goto done;
    n=cJSON_GetArrayItem(cycle,0);
    d=cJSON_GetArrayItem(cycle,1);
    if (!cJSON_IsNumber(n) || !cJSON_IsNumber(d)) goto done;
    nv=n->valuedouble; dv=d->valuedouble;
    if (!isfinite(nv) || nv<0 || nv>=9007199254740992.0 ||
        nv!=(double)(uint64_t)nv) goto done;
    if (!(dv==1 || dv==2 || dv==4 || dv==8 || dv==16 || dv==32 || dv==64))
        goto done;
    *site=(int)sv; *value=vv; *num=(uint64_t)nv; *den=(unsigned)dv;
    ok=1;
done:
    cJSON_Delete(root);
    return ok;
}
/* --- fingerprints (section 13.5) --- */
void ccr_fingerprint(const uint8_t pk[CCR_PK_BYTES], char out[17]) {
    static const char alphabet[]="abcdefghijklmnopqrstuvwxyz234567";
    uint8_t digest[crypto_hash_sha256_BYTES];
    uint32_t window=0;
    int have=0, at=0, i;
    if (!pk || !out) return;
    crypto_hash_sha256(digest,pk,CCR_PK_BYTES);
    for (i=0;i<10;i++) {
        window=(window<<8)|digest[i];
        have+=8;
        while (have>=5 && at<16) {
            have-=5;
            out[at++] = alphabet[(window>>have)&31];
        }
    }
    out[at]=0;
    sodium_memzero(digest,sizeof(digest));
}
/* --- owner keys and invite certificates (section 14.2) --- */
int ccr_owner_generate(uint8_t osk[CCR_SK_BYTES], uint8_t opk[CCR_PK_BYTES]) {
    uint8_t seed[CCR_SEED_BYTES];
    int ok;
    if (!osk || !opk) return 0;
    randombytes_buf(seed,sizeof(seed));
    ok=crypto_sign_seed_keypair(opk,osk,seed)==0;
    sodium_memzero(seed,sizeof(seed));
    return ok;
}
static int ccr_room_bytes(const char *room_id, uint8_t out[16]) {
    size_t outlen=0;
    if (!ccr_room_ok(room_id)) return 0;
    return cp_b32_decode(room_id,out,16,&outlen) && outlen==16;
}
int ccr_icert_body(const char *room_id, const uint8_t invite_id[16],
    const uint8_t ipk[CCR_PK_BYTES], int role, uint16_t epoch,
    uint64_t expires, uint16_t max_uses, uint8_t body[CCR_ICERT_BODY_BYTES]) {
    uint8_t room[16];
    static const char context[]="tpc-invite-v1";
    if (!invite_id || !ipk || !body) return 0;
    if (!ccr_room_bytes(room_id,room)) return 0;
    if (role!=CCR_ROLE_EDITOR && role!=CCR_ROLE_LISTENER) return 0;
    if (expires==0 || max_uses==0) return 0;
    memcpy(body,context,sizeof(context)-1);
    memcpy(body+sizeof(context)-1,room,sizeof(room));
    memcpy(body+sizeof(context)-1+sizeof(room),invite_id,
        CCR_INVITE_ID_BYTES);
    memcpy(body+sizeof(context)-1+sizeof(room)+CCR_INVITE_ID_BYTES,ipk,
        CCR_PK_BYTES);
    body[sizeof(context)-1+16+16+32]=(uint8_t)role;
    put_u16be(body+sizeof(context)-1+16+16+32+1,epoch);
    {
        int i;
        for (i=0;i<8;i++)
            body[sizeof(context)-1+16+16+32+1+2+i]=
                (uint8_t)(expires>>(56-8*i));
    }
    put_u16be(body+sizeof(context)-1+16+16+32+1+2+8,max_uses);
    sodium_memzero(room,sizeof(room));
    return 1;
}
int ccr_invite_create(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    int role, uint16_t epoch, uint64_t expires, uint16_t max_uses,
    CollabInvite *out, uint8_t isk_out[CCR_SK_BYTES]) {
    uint8_t body[CCR_ICERT_BODY_BYTES];
    uint8_t new_id[CCR_INVITE_ID_BYTES], new_ipk[CCR_PK_BYTES];
    uint8_t new_isk[CCR_SK_BYTES], new_osig[CCR_SIG_BYTES];
    unsigned long long siglen=0;
    int ok=0;
    if (!osk || !out || !isk_out) return 0;
    randombytes_buf(new_id,sizeof(new_id));
    {
        uint8_t seed[CCR_SEED_BYTES];
        randombytes_buf(seed,sizeof(seed));
        /* The invite secret leaves with the link: the caller embeds it
           and wipes it. The director and the room never see it. */
        if (crypto_sign_seed_keypair(new_ipk,new_isk,seed)!=0) {
            sodium_memzero(seed,sizeof(seed));
            goto done;
        }
        sodium_memzero(seed,sizeof(seed));
    }
    if (!ccr_icert_body(room_id,new_id,new_ipk,role,epoch,expires,
            max_uses,body)) {
        goto done;
    }
    if (crypto_sign_detached(new_osig,&siglen,body,sizeof(body),osk)!=0 ||
        siglen!=CCR_SIG_BYTES) {
        goto done;
    }
    memcpy(out->invite_id,new_id,sizeof(new_id));
    memcpy(out->ipk,new_ipk,sizeof(new_ipk));
    memcpy(out->osig,new_osig,sizeof(new_osig));
    memcpy(isk_out,new_isk,sizeof(new_isk));
    out->role=role;
    out->epoch=epoch;
    out->expires=expires;
    out->max_uses=max_uses;
    ok=1;
done:
    sodium_memzero(body,sizeof(body));
    sodium_memzero(new_id,sizeof(new_id));
    sodium_memzero(new_ipk,sizeof(new_ipk));
    sodium_memzero(new_isk,sizeof(new_isk));
    sodium_memzero(new_osig,sizeof(new_osig));
    return ok;
}
int ccr_invite_member_sign(const uint8_t isk[CCR_SK_BYTES],
    const char *room_id, const uint8_t invite_id[16],
    const uint8_t pk[CCR_PK_BYTES], uint8_t msig[CCR_SIG_BYTES]) {
    static const char context[]="tpc-member-v1";
    uint8_t room[16], msg[13+16+16+CCR_PK_BYTES];
    unsigned long long siglen=0;
    int ok;
    if (!isk || !invite_id || !pk || !msig) return 0;
    if (!ccr_room_bytes(room_id,room)) return 0;
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,room,sizeof(room));
    memcpy(msg+sizeof(context)-1+sizeof(room),invite_id,
        CCR_INVITE_ID_BYTES);
    memcpy(msg+sizeof(context)-1+sizeof(room)+CCR_INVITE_ID_BYTES,pk,
        CCR_PK_BYTES);
    ok=crypto_sign_detached(msig,&siglen,msg,sizeof(msg),isk)==0 &&
        siglen==CCR_SIG_BYTES;
    sodium_memzero(msg,sizeof(msg));
    sodium_memzero(room,sizeof(room));
    return ok;
}
int ccr_invite_verify(const uint8_t opk[CCR_PK_BYTES], const char *room_id,
    const CollabInvite *invite, const uint8_t msig[CCR_SIG_BYTES],
    const uint8_t pk[CCR_PK_BYTES], uint64_t now, unsigned uses) {
    uint8_t body[CCR_ICERT_BODY_BYTES];
    uint8_t room[16], msg[13+16+16+CCR_PK_BYTES];
    static const char mcontext[]="tpc-member-v1";
    int ok=0;
    if (!opk || !invite || !msig || !pk) return 0;
    if (!ccr_room_bytes(room_id,room)) return 0;
    if (!ccr_icert_body(room_id,invite->invite_id,invite->ipk,invite->role,
            invite->epoch,invite->expires,invite->max_uses,body)) {
        sodium_memzero(room,sizeof(room));
        return 0;
    }
    if (crypto_sign_verify_detached(invite->osig,body,sizeof(body),opk)
        !=0) {
        goto done;
    }
    memcpy(msg,mcontext,sizeof(mcontext)-1);
    memcpy(msg+sizeof(mcontext)-1,room,sizeof(room));
    memcpy(msg+sizeof(mcontext)-1+sizeof(room),invite->invite_id,
        CCR_INVITE_ID_BYTES);
    memcpy(msg+sizeof(mcontext)-1+sizeof(room)+CCR_INVITE_ID_BYTES,pk,
        CCR_PK_BYTES);
    if (crypto_sign_verify_detached(msig,msg,sizeof(msg),invite->ipk)!=0)
        goto done;
    if (invite->role!=CCR_ROLE_EDITOR && invite->role!=CCR_ROLE_LISTENER)
        goto done;
    if (now>=invite->expires) goto done;
    if (uses>=invite->max_uses) goto done;
    ok=1;
done:
    sodium_memzero(body,sizeof(body));
    sodium_memzero(msg,sizeof(msg));
    sodium_memzero(room,sizeof(room));
    return ok;
}
/* --- tempo grants (Q2) --- */
int ccr_rekey_digest(const CcrRekeyEntry *entries, size_t n,
    uint8_t out[32]) {
    crypto_generichash_state st;
    unsigned i;
    uint8_t id[4];
    if (!entries || !out || !n || n>16) return 0;
    for (i=0;i<n;i++) {
        if (!entries[i].member || entries[i].len!=CCR_REKEY_SEALED_BYTES)
            return 0;
        for (unsigned j=0;j<i;j++)
            if (entries[j].member==entries[i].member) return 0;
    }
    if (crypto_generichash_init(&st,NULL,0,32)!=0) return 0;
    for (i=0;i<n;i++) {
        id[0]=(uint8_t)(entries[i].member>>24);
        id[1]=(uint8_t)(entries[i].member>>16);
        id[2]=(uint8_t)(entries[i].member>>8);
        id[3]=(uint8_t)entries[i].member;
        if (crypto_generichash_update(&st,id,sizeof(id))!=0 ||
            crypto_generichash_update(&st,entries[i].sealed,entries[i].len)!=0) {
            sodium_memzero(&st,sizeof(st));
            return 0;
        }
    }
    int ok=crypto_generichash_final(&st,out,32)==0;
    sodium_memzero(&st,sizeof(st));
    return ok;
}
static int rekey_message(const char *room_id, uint16_t epoch,
    const uint8_t digest[32], uint8_t **msg_out, size_t *len_out) {
    static const char context[]="tpc-rekey-v1";
    uint8_t room[16];
    uint8_t *msg;
    if (!epoch || !digest || !ccr_room_bytes(room_id,room)) return 0;
    msg=malloc(sizeof(context)-1+sizeof(room)+2+32);
    if (!msg) return 0;
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,room,sizeof(room));
    put_u16be(msg+sizeof(context)-1+sizeof(room),epoch);
    memcpy(msg+sizeof(context)-1+sizeof(room)+2,digest,32);
    *msg_out=msg;
    *len_out=sizeof(context)-1+sizeof(room)+2+32;
    return 1;
}
int ccr_rekey_sign(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    uint16_t epoch, const uint8_t digest[32],
    uint8_t sig[CCR_SIG_BYTES]) {
    uint8_t *msg=NULL;
    size_t len=0;
    int ok;
    if (!osk || !sig || !rekey_message(room_id,epoch,digest,&msg,&len))
        return 0;
    ok=crypto_sign_detached(sig,NULL,msg,len,osk)==0;
    sodium_memzero(msg,len);
    free(msg);
    return ok;
}
int ccr_rekey_verify(const uint8_t opk[CCR_PK_BYTES], const char *room_id,
    uint16_t epoch, const uint8_t digest[32],
    const uint8_t sig[CCR_SIG_BYTES]) {
    uint8_t *msg=NULL;
    size_t len=0;
    int ok;
    if (!opk || !sig || !rekey_message(room_id,epoch,digest,&msg,&len))
        return 0;
    ok=crypto_sign_verify_detached(sig,msg,len,opk)==0;
    sodium_memzero(msg,len);
    free(msg);
    return ok;
}
int ccr_rekey_seal(const uint8_t room_key[CCR_KEY_BYTES],
    const uint8_t member_pk[CCR_PK_BYTES],
    uint8_t out[CCR_REKEY_SEALED_BYTES]) {
    uint8_t curve[crypto_box_PUBLICKEYBYTES];
    if (!room_key || !member_pk || !out) return 0;
    if (crypto_sign_ed25519_pk_to_curve25519(curve,member_pk)!=0)
        return 0;
    int ok=crypto_box_seal(out,room_key,CCR_KEY_BYTES,curve)==0;
    sodium_memzero(curve,sizeof(curve));
    return ok;
}
int ccr_rekey_open(const uint8_t sk[CCR_SK_BYTES],
    const uint8_t sealed[CCR_REKEY_SEALED_BYTES],
    uint8_t out[CCR_KEY_BYTES]) {
    uint8_t curve_pk[crypto_box_PUBLICKEYBYTES];
    uint8_t curve_sk[crypto_box_SECRETKEYBYTES];
    uint8_t pk[CCR_PK_BYTES], key[CCR_KEY_BYTES];
    int ok=0;
    if (!sk || !sealed || !out) return 0;
    if (crypto_sign_ed25519_sk_to_pk(pk,sk)!=0 ||
        crypto_sign_ed25519_pk_to_curve25519(curve_pk,pk)!=0 ||
        crypto_sign_ed25519_sk_to_curve25519(curve_sk,sk)!=0)
        goto done;
    ok=crypto_box_seal_open(key,sealed,CCR_REKEY_SEALED_BYTES,
        curve_pk,curve_sk)==0;
    if (ok) memcpy(out,key,sizeof(key));
done:
    sodium_memzero(key,sizeof(key));
    sodium_memzero(pk,sizeof(pk));
    sodium_memzero(curve_pk,sizeof(curve_pk));
    sodium_memzero(curve_sk,sizeof(curve_sk));
    return ok;
}
static int kick_message(const char *room_id, const uint8_t pk[32],
    uint16_t epoch_next, int ban, uint8_t msg[static 11+16+32+2+1]) {
    static const char context[]="tpc-kick-v2";
    uint8_t room[16];
    if (!pk || !epoch_next || (ban!=0 && ban!=1) ||
        !ccr_room_bytes(room_id,room)) return 0;
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,room,sizeof(room));
    memcpy(msg+sizeof(context)-1+sizeof(room),pk,32);
    put_u16be(msg+sizeof(context)-1+sizeof(room)+32,epoch_next);
    msg[sizeof(context)-1+sizeof(room)+32+2]=(uint8_t)ban;
    sodium_memzero(room,sizeof(room));
    return 1;
}
int ccr_kick_sign(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint16_t epoch_next, int ban,
    uint8_t sig[CCR_SIG_BYTES]) {
    uint8_t msg[11+16+32+2+1], signed_msg[CCR_SIG_BYTES];
    unsigned long long siglen=0;
    if (!osk || !sig ||
        !kick_message(room_id,pk,epoch_next,ban,msg)) return 0;
    int ok=crypto_sign_detached(signed_msg,&siglen,msg,sizeof(msg),osk)==0 &&
        siglen==CCR_SIG_BYTES;
    if (ok) memcpy(sig,signed_msg,sizeof(signed_msg));
    sodium_memzero(signed_msg,sizeof(signed_msg));
    sodium_memzero(msg,sizeof(msg));
    return ok;
}
int ccr_kick_verify(const uint8_t opk[CCR_PK_BYTES], const char *room_id,
    const uint8_t pk[CCR_PK_BYTES], uint16_t epoch_next, int ban,
    const uint8_t sig[CCR_SIG_BYTES]) {
    uint8_t msg[11+16+32+2+1];
    if (!opk || !sig ||
        !kick_message(room_id,pk,epoch_next,ban,msg)) return 0;
    if (crypto_sign_verify_detached(sig,msg,sizeof(msg),opk)!=0) {
        sodium_memzero(msg,sizeof(msg));
        return 0;
    }
    sodium_memzero(msg,sizeof(msg));
    return 1;
}
int ccr_tempo_grant_sign(const uint8_t osk[CCR_SK_BYTES], const char *room_id,
    const uint8_t *pks, size_t n, uint8_t sig[CCR_SIG_BYTES]) {
    static const char context[]=CCR_TEMPO_GRANT_AD;
    uint8_t room[16];
    uint8_t *msg=NULL;
    size_t msglen, i;
    unsigned long long siglen=0;
    int ok=0;
    if (!osk || (!pks && n) || !sig || n>16) return 0;
    if (!ccr_room_bytes(room_id,room)) return 0;
    msglen=sizeof(context)-1+sizeof(room)+2+n*CCR_PK_BYTES;
    msg=malloc(msglen);
    if (!msg) {
        sodium_memzero(room,sizeof(room));
        return 0;
    }
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,room,sizeof(room));
    put_u16be(msg+sizeof(context)-1+sizeof(room),(uint16_t)n);
    for (i=0;i<n;i++)
        memcpy(msg+sizeof(context)-1+sizeof(room)+2+i*CCR_PK_BYTES,
            pks+i*CCR_PK_BYTES,CCR_PK_BYTES);
    ok=crypto_sign_detached(sig,&siglen,msg,msglen,osk)==0 &&
        siglen==CCR_SIG_BYTES;
    sodium_memzero(msg,msglen);
    free(msg);
    sodium_memzero(room,sizeof(room));
    return ok;
}
int ccr_tempo_grant_verify(const uint8_t opk[CCR_PK_BYTES],
    const char *room_id, const uint8_t *pks, size_t n,
    const uint8_t sig[CCR_SIG_BYTES]) {
    static const char context[]=CCR_TEMPO_GRANT_AD;
    uint8_t room[16];
    uint8_t *msg=NULL;
    size_t msglen, i;
    int ok=0;
    if (!opk || (!pks && n) || !sig || n>16) return 0;
    if (!ccr_room_bytes(room_id,room)) return 0;
    msglen=sizeof(context)-1+sizeof(room)+2+n*CCR_PK_BYTES;
    msg=malloc(msglen);
    if (!msg) {
        sodium_memzero(room,sizeof(room));
        return 0;
    }
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,room,sizeof(room));
    put_u16be(msg+sizeof(context)-1+sizeof(room),(uint16_t)n);
    for (i=0;i<n;i++)
        memcpy(msg+sizeof(context)-1+sizeof(room)+2+i*CCR_PK_BYTES,
            pks+i*CCR_PK_BYTES,CCR_PK_BYTES);
    ok=crypto_sign_verify_detached(sig,msg,msglen,opk)==0;
    sodium_memzero(msg,msglen);
    free(msg);
    sodium_memzero(room,sizeof(room));
    return ok;
}
