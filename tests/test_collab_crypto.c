/* Jam-mode E2E crypto (sections 13.5, 14.1, 14.5): master seed, member
   keys, admission, auth signatures, sealed control/frame records, eval and
   profile JSON, fingerprints. No network, no engine. Known-answer checks
   recompute with raw libsodium calls instead of the helpers under test.
   With TOMPOUCE_CRYPTO_VECTORS=1 the fixed vectors are also written to
   tests/vectors/collab-crypto.json for the web front end (M6). */
#include "collab_crypto.h"
#include "collab_proto.h"
#include <assert.h>
#include <math.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static const char room_id[]="mfrggzdfmztwq2lknnwg23tpoa";
static const uint8_t room_key[32]={
    0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
    0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,
    0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
    0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f};
static const uint8_t master_seed[32]={
    0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,
    0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f,
    0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,
    0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f};
static const uint8_t fixed_nonce[24]={
    0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,
    0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7};
static void to_hex(const uint8_t *in, size_t len, char *out) {
    static const char digits[]="0123456789abcdef";
    size_t i;
    for (i=0;i<len;i++) {
        out[2*i]=digits[in[i]>>4];
        out[2*i+1]=digits[in[i]&15];
    }
    out[2*len]=0;
}
static void test_identity(void) {
    char template[]="/tmp/tompouce-crypto-id-XXXXXX";
    char *tmpdir=mkdtemp(template);
    char path[1024], saved[1024], err[128]="";
    struct stat st;
    uint8_t first[32], second[32];
    FILE *file;
    assert(tmpdir && setenv("XDG_CONFIG_HOME",tmpdir,1)==0);
    assert(!getenv("HOME") || setenv("HOME","/nonexistent-test-home",1)==0);
    assert(ccr_identity_load_or_create(first,err,sizeof(err)));
    snprintf(path,sizeof(path),"%s/tompouce/collab/identity.key",tmpdir);
    assert(stat(path,&st)==0 && (st.st_mode&0777)==0600);
    assert(ccr_identity_load_or_create(second,err,sizeof(err)));
    assert(!memcmp(first,second,sizeof(first)));
    snprintf(saved,sizeof(saved),"%s/tompouce/collab/identity.saved",tmpdir);
    assert(rename(path,saved)==0 && symlink(saved,path)==0);
    assert(!ccr_identity_load_or_create(second,err,sizeof(err)));
    assert(!memcmp(first,second,sizeof(first)));
    assert(lstat(path,&st)==0 && S_ISLNK(st.st_mode));
    assert(unlink(path)==0 && rename(saved,path)==0);
    file=fopen(path,"wb");
    assert(file);
    assert(fwrite("short",1,5,file)==5);
    fclose(file);
    assert(ccr_identity_load_or_create(second,err,sizeof(err)));
    assert(memcmp(first,second,sizeof(first)));
    /* Corrupt files never read as keys: a fresh seed replaces garbage. */
    sodium_memzero(first,sizeof(first));
    sodium_memzero(second,sizeof(second));
    puts("crypto identity ok");
}
static void test_member_keys(void) {
    uint8_t pk[32], sk[64], pk2[32], sk2[64];
    uint8_t digest[crypto_hash_sha256_BYTES], seed[32];
    uint64_t subkey=0;
    int i;
    assert(ccr_room_keypair(master_seed,room_id,pk,sk));
    assert(ccr_room_keypair(master_seed,room_id,pk2,sk2));
    assert(!memcmp(pk,pk2,sizeof(pk)) && !memcmp(sk,sk2,sizeof(sk)));
    /* Independent derivation: LE64(SHA-256(room)[0..8]), ctx tpcroom1. */
    crypto_hash_sha256(digest,(const uint8_t *)room_id,26);
    for (i=0;i<8;i++) subkey|=(uint64_t)digest[i]<<(8*i);
    assert(crypto_kdf_derive_from_key(seed,sizeof(seed),subkey,"tpcroom1",
        master_seed)==0);
    assert(crypto_sign_seed_keypair(pk2,sk2,seed)==0);
    assert(!memcmp(pk,pk2,sizeof(pk)));
    sodium_memzero(seed,sizeof(seed));
    /* Different rooms and seeds unlink keys. */
    assert(ccr_room_keypair(master_seed,"mfrggzdfmztwq2lknnwg23tpoo",pk2,sk2));
    assert(memcmp(pk,pk2,sizeof(pk)));
    assert(!ccr_room_keypair(master_seed,"short",pk2,sk2));
    assert(!ccr_room_keypair(master_seed,NULL,pk2,sk2));
    assert(!ccr_room_keypair(NULL,room_id,pk2,sk2));
    sodium_memzero(sk,sizeof(sk));
    sodium_memzero(sk2,sizeof(sk2));
    puts("crypto member keys ok");
}
static void test_kdf(void) {
    uint8_t admission[32], expect[32], f1[32], f2[32], c2[32], b3[32];
    assert(crypto_kdf_derive_from_key(expect,sizeof(expect),0,"tpcadm01",
        room_key)==0);
    ccr_admission_key(room_key,admission);
    assert(!memcmp(admission,expect,sizeof(admission)));
    ccr_subkey(room_key,1,f1);
    ccr_subkey(room_key,2,c2);
    ccr_subkey(room_key,3,b3);
    ccr_subkey(room_key,1,f2);
    assert(!memcmp(f1,f2,sizeof(f1)));
    assert(memcmp(f1,c2,sizeof(f1)) && memcmp(c2,b3,sizeof(c2)) &&
        memcmp(f1,b3,sizeof(f1)));
    assert(crypto_kdf_derive_from_key(expect,sizeof(expect),2,"tpcsub01",
        room_key)==0);
    assert(!memcmp(c2,expect,sizeof(c2)));
    sodium_memzero(admission,sizeof(admission));
    puts("crypto kdf ok");
}
static void test_auth(void) {
    uint8_t pk[32], sk[64], challenge[32], sig[64], bad[64], mac[32], mac2[32];
    uint8_t admission[32], msg[18+32+26+32];
    int i;
    assert(sodium_init()>=0);
    for (i=0;i<32;i++) challenge[i]=(uint8_t)i;
    assert(ccr_room_keypair(master_seed,room_id,pk,sk));
    assert(ccr_auth_sign(sk,challenge,room_id,pk,sig));
    assert(ccr_auth_verify(pk,challenge,room_id,sig));
    /* Independent recomputation with raw sodium. */
    memcpy(msg,"tompouce-collab-v1",18);
    memcpy(msg+18,challenge,32);
    memcpy(msg+18+32,room_id,26);
    memcpy(msg+18+32+26,pk,32);
    assert(crypto_sign_verify_detached(sig,msg,sizeof(msg),pk)==0);
    memcpy(bad,sig,sizeof(bad));
    bad[0]^=1;
    assert(!ccr_auth_verify(pk,challenge,room_id,bad));
    challenge[0]^=1;
    assert(!ccr_auth_verify(pk,challenge,room_id,sig));
    challenge[0]^=1;
    {
        uint8_t wrong_challenge[32];
        memset(wrong_challenge,0x5a,sizeof(wrong_challenge));
        assert(!ccr_auth_verify(pk,wrong_challenge,room_id,sig));
    }
    assert(!ccr_auth_verify(NULL,challenge,room_id,sig));
    assert(!ccr_auth_verify(pk,challenge,"short",sig));
    /* Bootstrap proof matches an independent keyed hash. */
    ccr_admission_key(room_key,admission);
    assert(ccr_proof(admission,challenge,room_id,pk,mac));
    {
        uint8_t material[32+26+32];
        memcpy(material,challenge,32);
        memcpy(material+32,room_id,26);
        memcpy(material+32+26,pk,32);
        assert(crypto_generichash(mac2,sizeof(mac2),material,sizeof(material),
            admission,sizeof(admission))==0);
    }
    assert(sodium_memcmp(mac,mac2,sizeof(mac))==0);
    admission[0]^=1;
    assert(ccr_proof(admission,challenge,room_id,pk,mac2));
    assert(sodium_memcmp(mac,mac2,sizeof(mac))!=0);
    assert(!ccr_proof(admission,challenge,"short",pk,mac2));
    sodium_memzero(sk,sizeof(sk));
    puts("crypto auth ok");
}
static void test_ctrl_roundtrip(void) {
    uint8_t pk[32], sk[64], sub[32];
    const char body[]="$: note(\"c2 [~ c2] eb2 g1\")";
    uint8_t *enc=NULL, *plain=NULL;
    size_t enclen=0, plainlen=0;
    uint16_t epoch=0;
    uint8_t type=0;
    uint16_t slot=0;
    int rc;
    assert(ccr_room_keypair(master_seed,room_id,pk,sk));
    ccr_subkey(room_key,2,sub);
    assert(ccr_seal_ctrl_nonce(sub,room_id,7,CCR_CTRL_EVAL,3,pk,sk,
        fixed_nonce,(const uint8_t *)body,strlen(body),&enc,&enclen));
    assert(enclen==2+24+strlen(body)+16+64);
    rc=ccr_open_ctrl_typed(sub,room_id,7,CCR_CTRL_EVAL,3,pk,enc,enclen,
        &plain,&plainlen,&epoch,&type,&slot);
    assert(rc==1 && plainlen==strlen(body) && !memcmp(plain,body,plainlen));
    assert(epoch==7 && type==CCR_CTRL_EVAL && slot==3);
    free(plain);
    /* Wrong routing fields, room, key, epoch and any tampering fail. */
    assert(ccr_open_ctrl_typed(sub,room_id,7,CCR_CTRL_EVAL,4,pk,enc,enclen,
        &plain,&plainlen,NULL,NULL,NULL)==-1);
    assert(ccr_open_ctrl_typed(sub,room_id,8,CCR_CTRL_EVAL,3,pk,enc,enclen,
        &plain,&plainlen,NULL,NULL,NULL)==0);
    assert(ccr_open_ctrl_typed(sub,room_id,7,CCR_CTRL_PROFILE,3,pk,enc,enclen,
        &plain,&plainlen,NULL,NULL,NULL)==-1);
    {
        uint8_t wrong[32];
        memcpy(wrong,sub,sizeof(wrong));
        wrong[0]^=1;
        /* The signature does not involve the key, so a wrong key passes
           it and fails at decrypt instead. */
        assert(ccr_open_ctrl_typed(wrong,room_id,7,CCR_CTRL_EVAL,3,pk,enc,
            enclen,&plain,&plainlen,NULL,NULL,NULL)==-2);
        assert(ccr_open_ctrl_typed(sub,"mfrggzdfmztwq2lknnwg23tpoo",7,
            CCR_CTRL_EVAL,3,pk,enc,enclen,&plain,&plainlen,NULL,NULL,
            NULL)==-1);
    }
    {
        size_t i;
        /* Flip one byte in each region: epoch, nonce, ct, tag, sig. */
        size_t spots[]={0,2,10,2+24,2+24+strlen(body)-1,
            2+24+strlen(body),enclen-1,enclen-65};
        for (i=0;i<sizeof(spots)/sizeof(spots[0]);i++) {
            int got;
            enc[spots[i]]^=0x40;
            got=ccr_open_ctrl_typed(sub,room_id,7,CCR_CTRL_EVAL,3,pk,enc,
                enclen,&plain,&plainlen,NULL,NULL,NULL);
            if (spots[i]==0) assert(got==0);
            else assert(got==-1);
            enc[spots[i]]^=0x40;
        }
        /* A one-byte truncation shifts every offset, so the signature
           (not the length gate) rejects it. */
        assert(ccr_open_ctrl_typed(sub,room_id,7,CCR_CTRL_EVAL,3,pk,enc,
            enclen-1,&plain,&plainlen,NULL,NULL,NULL)==-1);
    }
    free(enc);
    /* Random-nonce seals open too. */
    assert(ccr_seal_ctrl(sub,room_id,0,CCR_CTRL_PROFILE,0,pk,sk,
        (const uint8_t *)"x",1,&enc,&enclen));
    assert(ccr_open_ctrl_typed(sub,room_id,0,CCR_CTRL_PROFILE,0,pk,enc,enclen,
        &plain,&plainlen,NULL,NULL,NULL)==1);
    assert(plainlen==1 && plain[0]=='x');
    free(enc);
    free(plain);
    assert(!ccr_seal_ctrl(sub,"short",0,1,0,pk,sk,(const uint8_t *)"x",1,
        &enc,&enclen));
    assert(!ccr_seal_ctrl(sub,room_id,0,1,0,pk,sk,NULL,0,&enc,&enclen));
    sodium_memzero(sk,sizeof(sk));
    sodium_memzero(sub,sizeof(sub));
    puts("crypto control records ok");
}
static void test_frame_roundtrip(void) {
    uint8_t pk[32], sk[64], sub[32];
    const uint8_t payload[]={0x01,0xc8,0xa1,0x00,0x5a};
    uint8_t *enc=NULL, *plain=NULL;
    size_t enclen=0, plainlen=0;
    assert(ccr_room_keypair(master_seed,room_id,pk,sk));
    ccr_subkey(room_key,1,sub);
    assert(ccr_seal_frame_nonce(sub,room_id,3,2,1,42,pk,sk,fixed_nonce,
        payload,sizeof(payload),&enc,&enclen));
    assert(enclen==24+sizeof(payload)+16+64);
    assert(ccr_open_frame(sub,room_id,3,2,1,42,pk,enc,enclen,&plain,
        &plainlen)==1);
    assert(plainlen==sizeof(payload) && !memcmp(plain,payload,plainlen));
    free(plain);
    /* Header fields are bound: any mismatch fails the signature first. */
    assert(ccr_open_frame(sub,room_id,3,2,1,43,pk,enc,enclen,&plain,
        &plainlen)==-1);
    assert(ccr_open_frame(sub,room_id,3,9,1,42,pk,enc,enclen,&plain,
        &plainlen)==-1);
    assert(ccr_open_frame(sub,room_id,4,2,1,42,pk,enc,enclen,&plain,
        &plainlen)==-1);
    enc[30]^=0x01;
    assert(ccr_open_frame(sub,room_id,3,2,1,42,pk,enc,enclen,&plain,
        &plainlen)==-1);
    enc[30]^=0x01;
    enc[0]^=0x80;
    assert(ccr_open_frame(sub,room_id,3,2,1,42,pk,enc,enclen,&plain,
        &plainlen)==-1);
    enc[0]^=0x80;
    assert(ccr_open_frame(sub,room_id,3,2,1,42,pk,enc,enclen-1,&plain,
        &plainlen)==-1);
    free(enc);
    /* Awareness uses the reserved slot in its authenticated header. */
    assert(ccr_seal_frame_nonce(sub,room_id,3,CP_AWARENESS_SLOT,2,42,pk,sk,
        fixed_nonce,payload,sizeof(payload),&enc,&enclen));
    assert(ccr_open_frame(sub,room_id,3,CP_AWARENESS_SLOT,2,42,pk,enc,
        enclen,&plain,&plainlen)==1);
    assert(plainlen==sizeof(payload) && !memcmp(plain,payload,plainlen));
    assert(ccr_open_frame(sub,room_id,3,0,2,42,pk,enc,enclen,&plain,
        &plainlen)==-1);
    free(plain);
    free(enc);
    /* Only kind=3 may exceed the ordinary 64 KiB sealed-payload cap.
       Wire caps cover the sealed blob, so plaintext leaves 104 bytes for
       nonce+tag+signature. */
    {
        uint8_t *big=malloc(CP_BIN_PAYLOAD_MAX+1);
        size_t ok1=CP_BIN_PAYLOAD_MAX-(24+16+64);
        size_t ok3=CP_SNAPSHOT_MAX-(24+16+64);
        uint8_t *edge=NULL;
        assert(big);
        memset(big,0x5a,CP_BIN_PAYLOAD_MAX+1);
        assert(!ccr_seal_frame_nonce(sub,room_id,3,CP_AWARENESS_SLOT,2,42,
            pk,sk,fixed_nonce,big,CP_BIN_PAYLOAD_MAX+1,&enc,&enclen));
        assert(!ccr_seal_frame_nonce(sub,room_id,3,0,1,42,pk,sk,
            fixed_nonce,big,CP_BIN_PAYLOAD_MAX+1,&enc,&enclen));
        assert(ccr_seal_frame_nonce(sub,room_id,3,0,3,42,pk,sk,
            fixed_nonce,big,CP_BIN_PAYLOAD_MAX+1,&enc,&enclen));
        assert(ccr_open_frame(sub,room_id,3,0,3,42,pk,enc,enclen,&plain,
            &plainlen)==1);
        assert(plainlen==CP_BIN_PAYLOAD_MAX+1);
        assert(ccr_open_frame(sub,room_id,3,0,1,42,pk,enc,enclen,&plain,
            &plainlen)==0);
        assert(!ccr_seal_frame_nonce(sub,room_id,3,0,3,42,pk,sk,
            fixed_nonce,big,CP_SNAPSHOT_MAX+1,&enc,&enclen));
        free(plain);
        free(enc);
        free(big);
        edge=malloc(ok1+1);
        assert(edge);
        memset(edge,0x5a,ok1+1);
        assert(ccr_seal_frame_nonce(sub,room_id,3,0,1,42,pk,sk,
            fixed_nonce,edge,ok1,&enc,&enclen));
        assert(enclen==24+ok1+16+64 && enclen<=CP_BIN_PAYLOAD_MAX);
        free(enc);
        assert(!ccr_seal_frame_nonce(sub,room_id,3,0,1,42,pk,sk,
            fixed_nonce,edge,ok1+1,&enc,&enclen));
        free(edge);
        edge=malloc(ok3+1);
        assert(edge);
        memset(edge,0x5a,ok3+1);
        assert(ccr_seal_frame_nonce(sub,room_id,3,0,3,42,pk,sk,
            fixed_nonce,edge,ok3,&enc,&enclen));
        assert(enclen==24+ok3+16+64 && enclen<=CP_SNAPSHOT_MAX);
        free(enc);
        assert(!ccr_seal_frame_nonce(sub,room_id,3,0,3,42,pk,sk,
            fixed_nonce,edge,ok3+1,&enc,&enclen));
        free(edge);
    }
    sodium_memzero(sk,sizeof(sk));
    sodium_memzero(sub,sizeof(sub));
    puts("crypto frames ok");
}
static void test_records(void) {
    char *json=NULL, *body=NULL, nick[64]="", color[64]="";
    int slot=-1;
    uint64_t seq=0;
    assert(sodium_init()>=0);
    json=ccr_eval_json(3,41,"$: note(60)");
    assert(json);
    assert(ccr_eval_parse(json,strlen(json),&slot,&seq,&body));
    assert(slot==3 && seq==41 && !strcmp(body,"$: note(60)"));
    free(json);
    free(body);
    body=NULL;
    assert(!ccr_eval_parse("{\"v\":2,\"slot\":1,\"seq\":1,\"body\":\"x\"}",38,
        &slot,&seq,&body));
    /* Room slots are 0..15 on the wire (CP_SLOTS_MAX), matching the
       director's cap. */
    {
        int parsed_slot=-1;
        assert(!ccr_eval_parse("{\"v\":1,\"slot\":16,\"seq\":1,\"body\":\"x\"}",
            41,&parsed_slot,&seq,&body));
    }
    {
        /* Eval bodies cap at 256 KiB (CP_EVAL_BODY_MAX); one byte over
           rejects. */
        char big[262150];
        memset(big,'x',sizeof(big)-1);
        big[sizeof(big)-1]=0;
        assert(!ccr_eval_json(0,1,big));
        assert(!ccr_eval_json(-1,1,"x"));
        assert(!ccr_eval_json(0,9007199254740993ULL,"x"));
    }
    assert(!ccr_eval_parse("not json",8,&slot,&seq,&body));
    {
        const char *invalid[]={
            "{\"v\":1,\"slot\":0,\"seq\":1,\"body\":\"x\\u0000y\"}",
            "{\"v\":1,\"slot\":0,\"seq\":1,\"body\":\"x\",\"body\":\"y\"}",
            "{\"v\":1,\"slot\":0,\"seq\":1,\"body\":\"x\"}{}",
        };
        int checked_slot=-1;
        uint64_t checked_seq=0;
        char *checked_body=NULL;
        for (size_t i=0;i<sizeof(invalid)/sizeof(*invalid);i++) {
            assert(!ccr_eval_parse(invalid[i],strlen(invalid[i]),&checked_slot,
                &checked_seq,&checked_body));
            assert(checked_slot==-1 && !checked_seq && !checked_body);
        }
        json=ccr_eval_json(0,1,"note('\\u0000')");
        assert(json && ccr_eval_parse(json,strlen(json),&checked_slot,
            &checked_seq,&checked_body));
        assert(!strcmp(checked_body,"note('\\u0000')"));
        free(checked_body);
        free(json);
    }
    json=ccr_profile_json("andrath",NULL);
    assert(json);
    assert(ccr_profile_parse(json,strlen(json),nick,sizeof(nick),color,
        sizeof(color)));
    assert(!strcmp(nick,"andrath") && !color[0]);
    free(json);
    json=ccr_profile_json("mira","#80ff20");
    assert(json);
    assert(ccr_profile_parse(json,strlen(json),nick,sizeof(nick),color,
        sizeof(color)));
    assert(!strcmp(nick,"mira") && !strcmp(color,"#80ff20"));
    free(json);
    assert(!ccr_profile_json("",NULL));
    assert(!ccr_profile_json("012345678901234567890123456789012",NULL));
    assert(!ccr_profile_parse("{\"v\":1,\"nick\":\"\"}",17,nick,sizeof(nick),
        color,sizeof(color)));
    assert(!ccr_profile_parse("{\"v\":1}",9,nick,sizeof(nick),color,
        sizeof(color)));
    {
        int site=-1;
        double value=0;
        uint64_t num=0;
        unsigned den=0;
        json=ccr_slider_json(12,0.75,513,8);
        assert(json);
        assert(ccr_slider_parse(json,strlen(json),&site,&value,&num,&den));
        assert(site==12 && value==0.75 && num==513 && den==8);
        free(json);
        assert(!ccr_slider_json(-1,1,1,8));
        assert(!ccr_slider_json(0,NAN,1,8));
        assert(!ccr_slider_json(CP_EVAL_BODY_MAX,1,1,8));
        assert(!ccr_slider_json(0,1,1,3));
        assert(!ccr_slider_json(0,1,9007199254740992ULL,8));
        const char *bad[]={
            "{\"v\":2,\"site\":0,\"value\":1,\"at_cycle\":[1,8]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1.5,8]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1.00000000000000001,8]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1,0]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1,8.5]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1,128]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1,8,2]}",
            "{\"v\":1,\"site\":0,\"value\":1}",
            "{\"v\":1,\"site\":-1,\"value\":1,\"at_cycle\":[1,8]}",
            "{\"v\":1,\"site\":262144,\"value\":1,\"at_cycle\":[1,8]}",
            "{\"v\":1,\"site\":0,\"value\":1e999,\"at_cycle\":[1,8]}",
            "{\"v\":1,\"site\":0,\"value\":\"1\",\"at_cycle\":[1,8]}",
            "{\"v\":1,\"site\":0,\"site\":1,\"value\":1,\"at_cycle\":[1,8]}",
            "{\"v\":1,\"site\":0,\"value\":1,\"at_cycle\":[1,8]}{}",
        };
        for (size_t i=0;i<sizeof(bad)/sizeof(*bad);i++) {
            assert(!ccr_slider_parse(bad[i],strlen(bad[i]),
                &site,&value,&num,&den));
            assert(site==12 && value==0.75 && num==513 && den==8);
        }
        json=ccr_slider_json(0,1e-100,9007199254740991ULL,64);
        assert(json && !ccr_slider_parse(json,strlen(json)+1,&site,&value,
            &num,&den));
        assert(ccr_slider_parse(json,strlen(json),&site,&value,&num,&den));
        assert(site==0 && value==1e-100 && num==9007199254740991ULL && den==64);
        free(json);
    }
    puts("crypto records ok");
}
static void test_fingerprint(void) {
    uint8_t pk[32], sk[64], pk2[32], sk2[64];
    char fp[17], fp2[17];
    size_t i;
    assert(ccr_room_keypair(master_seed,room_id,pk,sk));
    ccr_fingerprint(pk,fp);
    assert(strlen(fp)==16);
    for (i=0;i<16;i++) assert((fp[i]>='a' && fp[i]<='z') ||
        (fp[i]>='2' && fp[i]<='7'));
    ccr_fingerprint(pk,fp2);
    assert(!strcmp(fp,fp2));
    assert(ccr_room_keypair(master_seed,"mfrggzdfmztwq2lknnwg23tpoo",pk2,sk2));
    ccr_fingerprint(pk2,fp2);
    assert(strcmp(fp,fp2));
    sodium_memzero(sk,sizeof(sk));
    sodium_memzero(sk2,sizeof(sk2));
    printf("crypto fingerprint ok (%s)\n",fp);
}
static void test_b32(void) {
    /* Room ids are 26-char base32 for 16 bytes (pinned vectors). */
    uint8_t raw[16], back[16];
    char text[32];
    size_t outlen=0;
    int i;
    for (i=0;i<16;i++) raw[i]=(uint8_t)(0x40+i);
    assert(cp_b32_encode(raw,sizeof(raw),text,sizeof(text))==26);
    assert(cp_b32_decode(text,back,sizeof(back),&outlen) && outlen==16);
    assert(!memcmp(raw,back,sizeof(raw)));
    assert(cp_b32_decode(room_id,back,sizeof(back),&outlen) &&
        outlen==16);
    /* Invalid alphabet, bad lengths and non-canonical pad bits fail. */
    assert(!cp_b32_decode("mfrggzdfmztwq2lknnwg23tpo!",back,sizeof(back),
        &outlen));
    assert(!cp_b32_decode("abc",back,sizeof(back),&outlen));
    assert(!cp_b32_decode("mfrggzdfmztwq2lknnwg23tpoB",back,sizeof(back),
        &outlen));
    {
        /* Flip only the pad bits of the last char: non-canonical. */
        static const char alphabet[]="abcdefghijklmnopqrstuvwxyz234567";
        const char *found=strchr(alphabet,text[25]);
        char bad[32];
        unsigned v, flipped;
        assert(found!=NULL);
        v=(unsigned)(found-alphabet);
        flipped=(v&0x1c)|((v+1)&3);
        assert(flipped!=v);
        strcpy(bad,text);
        bad[25]=alphabet[flipped];
        assert(!cp_b32_decode(bad,back,sizeof(back),&outlen));
    }
    {
        /* A encoding that decodes must re-encode identically. */
        char again[32];
        assert(cp_b32_decode(room_id,back,sizeof(back),&outlen));
        assert(cp_b32_encode(back,outlen,again,sizeof(again))==26);
        assert(!strcmp(again,room_id));
    }
    puts("crypto base32 ok");
}
static void test_owner_keys(void) {
    uint8_t osk[64], opk[32], osk2[64], opk2[32];
    assert(ccr_owner_generate(osk,opk));
    assert(ccr_owner_generate(osk2,opk2));
    assert(memcmp(osk,osk2,sizeof(osk)) && memcmp(opk,opk2,sizeof(opk)));
    {
        /* Signatures verify under the matching key only. */
        uint8_t sig[64], msg[16];
        unsigned long long siglen=0;
        memset(msg,0xab,sizeof(msg));
        assert(crypto_sign_detached(sig,&siglen,msg,sizeof(msg),osk)==0);
        assert(crypto_sign_verify_detached(sig,msg,sizeof(msg),opk)==0);
        assert(crypto_sign_verify_detached(sig,msg,sizeof(msg),opk2)!=0);
    }
    sodium_memzero(osk,sizeof(osk));
    sodium_memzero(osk2,sizeof(osk2));
    assert(!ccr_owner_generate(NULL,opk));
    assert(!ccr_owner_generate(osk,NULL));
    puts("crypto owner keys ok");
}
static void test_invites(void) {
    uint8_t osk[64], opk[32], isk[64], pk[32], sk[64];
    uint8_t msig[64], bad[64];
    CollabInvite invite;
    int i;
    assert(ccr_owner_generate(osk,opk));
    assert(crypto_sign_seed_keypair(pk,sk,master_seed)==0);
    assert(ccr_invite_create(osk,room_id,CCR_ROLE_EDITOR,3,2000000000u,5,
        &invite,isk));
    assert(invite.role==CCR_ROLE_EDITOR && invite.epoch==3);
    assert(invite.expires==2000000000u && invite.max_uses==5);
    assert(!ccr_invite_create(osk,room_id,0,3,2000000000u,5,&invite,isk));
    assert(!ccr_invite_create(osk,"short",1,3,2000000000u,5,&invite,isk));
    assert(!ccr_invite_create(osk,room_id,1,3,2000000000u,5,NULL,isk));
    assert(!ccr_invite_create(osk,room_id,1,3,2000000000u,5,&invite,NULL));
    assert(!ccr_invite_create(NULL,room_id,1,3,2000000000u,5,&invite,isk));
    {
        /* Rejected creates must not disturb a good certificate. */
        CollabInvite junk;
        uint8_t junk_sk[64];
        assert(!ccr_invite_create(osk,room_id,0,0,0,0,&junk,junk_sk));
        assert(!ccr_invite_create(osk,"!!!bad room id.................",
            9,9,9,9,&junk,junk_sk));
        sodium_memzero(&junk,sizeof(junk));
        sodium_memzero(junk_sk,sizeof(junk_sk));
    }
    /* Member key signs the join proof; the bundle verifies end to end. */
    assert(ccr_invite_member_sign(isk,room_id,invite.invite_id,pk,msig));
    assert(ccr_invite_verify(opk,room_id,&invite,msig,pk,1999999999u,0));
    assert(ccr_invite_verify(opk,room_id,&invite,msig,pk,1999999999u,4));
    /* Expired, overused, wrong role count, bad room, bad keys all fail. */
    assert(!ccr_invite_verify(opk,room_id,&invite,msig,pk,2000000001u,0));
    assert(!ccr_invite_verify(opk,room_id,&invite,msig,pk,1999999999u,5));
    memcpy(bad,msig,sizeof(bad));
    bad[0]^=0x40;
    assert(!ccr_invite_verify(opk,room_id,&invite,bad,pk,1999999999u,0));
    {
        uint8_t other_pk[32], other_sk[64], other_seed[32];
        memset(other_seed,0x99,sizeof(other_seed));
        assert(crypto_sign_seed_keypair(other_pk,other_sk,other_seed)==0);
        assert(!ccr_invite_verify(opk,room_id,&invite,msig,other_pk,
            1999999999u,0));
        sodium_memzero(other_sk,sizeof(other_sk));
        sodium_memzero(other_seed,sizeof(other_seed));
    }
    {
        /* Tampered role or epoch in the stored cert fails osig. */
        CollabInvite forged=invite;
        forged.role=CCR_ROLE_LISTENER;
        assert(!ccr_invite_verify(opk,room_id,&forged,msig,pk,
            1999999999u,0));
        forged=invite;
        forged.epoch=4;
        assert(!ccr_invite_verify(opk,room_id,&forged,msig,pk,
            1999999999u,0));
    }
    for (i=0;i<16;i++) invite.invite_id[i]=(uint8_t)(0x80+i);
    assert(!ccr_invite_verify(opk,room_id,&invite,msig,pk,1999999999u,0));
    sodium_memzero(osk,sizeof(osk));
    sodium_memzero(isk,sizeof(isk));
    sodium_memzero(sk,sizeof(sk));
    puts("crypto invites ok");
}
static void test_rekey(void) {
    uint8_t osk[64], opk[32], other_opk[32], other_osk[64];
    uint8_t sig[64], digest[32], opened[32], wrong[CCR_REKEY_SEALED_BYTES];
    uint8_t pk[32], sk[64], k1[32], k2[32];
    CcrRekeyEntry entries[2];
    memset(k1,0x11,sizeof(k1));
    memset(k2,0x22,sizeof(k2));
    assert(ccr_owner_generate(osk,opk));
    assert(ccr_owner_generate(other_osk,other_opk));
    assert(crypto_sign_seed_keypair(pk,sk,master_seed)==0);
    memset(entries,0,sizeof(entries));
    entries[0].member=1;
    entries[1].member=2;
    assert(ccr_rekey_seal(k1,pk,entries[0].sealed));
    assert(ccr_rekey_seal(k2,pk,entries[1].sealed));
    entries[0].len=entries[1].len=CCR_REKEY_SEALED_BYTES;
    assert(ccr_rekey_digest(entries,2,digest));
    CcrRekeyEntry duplicate[2]={entries[0],entries[0]};
    assert(!ccr_rekey_digest(duplicate,2,digest));
    assert(!ccr_rekey_digest(entries,0,digest));
    assert(ccr_rekey_sign(osk,room_id,8,digest,sig));
    assert(ccr_rekey_verify(opk,room_id,8,digest,sig));
    assert(!ccr_rekey_verify(other_opk,room_id,8,digest,sig));
    assert(!ccr_rekey_verify(opk,room_id,9,digest,sig));
    digest[0]^=1;
    assert(!ccr_rekey_verify(opk,room_id,8,digest,sig));
    assert(ccr_rekey_digest(entries,2,digest));
    assert(ccr_rekey_open(sk,entries[0].sealed,opened));
    assert(!memcmp(opened,k1,32));
    memcpy(wrong,entries[0].sealed,CCR_REKEY_SEALED_BYTES);
    wrong[10]^=1;
    assert(!ccr_rekey_open(sk,wrong,opened));
    assert(!memcmp(opened,k1,32));
    puts("crypto rekey ok");
}
static void test_kick_cert(void) {
    uint8_t osk[64], opk[32], other_opk[32], other_osk[64];
    uint8_t pk[32], sk[64], sig[64];
    assert(ccr_owner_generate(osk,opk));
    assert(ccr_owner_generate(other_osk,other_opk));
    assert(crypto_sign_seed_keypair(pk,sk,master_seed)==0);
    assert(ccr_kick_sign(osk,room_id,pk,9,0,sig));
    assert(ccr_kick_verify(opk,room_id,pk,9,0,sig));
    assert(!ccr_kick_verify(other_opk,room_id,pk,9,0,sig));
    assert(!ccr_kick_verify(opk,room_id,pk,8,0,sig));
    assert(!ccr_kick_verify(opk,room_id,pk,9,1,sig));
    assert(!ccr_kick_verify(opk,"aaaaaaaaaaaaaaaaaaaaaaaaaa",pk,9,0,sig));
    assert(!ccr_kick_sign(osk,room_id,pk,0,0,sig));
    assert(!ccr_kick_sign(osk,room_id,pk,9,2,sig));
    assert(!ccr_kick_sign(osk,"short",pk,9,0,sig));
    assert(ccr_kick_verify(opk,room_id,pk,9,0,sig));
    pk[0]^=1;
    assert(!ccr_kick_verify(opk,room_id,pk,9,0,sig));
    puts("crypto kick ok");
}
static void test_tempo_grants(void) {
    uint8_t osk[64], opk[32], sig[64], bad[64];
    uint8_t pks[2][32], sk2[64];
    assert(ccr_owner_generate(osk,opk));
    assert(crypto_sign_seed_keypair(pks[0],sk2,master_seed)==0);
    assert(ccr_tempo_grant_sign(osk,room_id,(const uint8_t *)pks,1,sig));
    assert(ccr_tempo_grant_verify(opk,room_id,(const uint8_t *)pks,1,sig));
    memcpy(bad,sig,sizeof(bad));
    bad[10]^=0x01;
    assert(!ccr_tempo_grant_verify(opk,room_id,(const uint8_t *)pks,1,
        bad));
    /* Empty holder list revokes everyone: still a signed statement. */
    assert(ccr_tempo_grant_sign(osk,room_id,NULL,0,sig));
    assert(ccr_tempo_grant_verify(opk,room_id,NULL,0,sig));
    /* Wrong room, wrong key or truncated set fail. */
    assert(!ccr_tempo_grant_verify(opk,"mfrggzdfmztwq2lknnwg23tpoo",
        (const uint8_t *)pks,1,sig));
    assert(ccr_tempo_grant_sign(osk,room_id,(const uint8_t *)pks,2,sig));
    assert(!ccr_tempo_grant_verify(opk,room_id,(const uint8_t *)pks,1,
        sig));
    sodium_memzero(osk,sizeof(osk));
    sodium_memzero(sk2,sizeof(sk2));
    puts("crypto tempo grants ok");
}
static void dump_vectors(void) {
    /* Deterministic vectors for the web front end (M6): fixed keys and
       nonces, so the file is byte-stable. Only written on demand. */
    uint8_t pk[32], sk[64], sub2[32], sub1[32], admission[32], mac[32];
    uint8_t challenge[32], sig[64];
    const char eval_body[]="$: note(60)";
    char *eval_text=NULL, hex[2200];
    uint8_t *enc=NULL, *plain=NULL;
    size_t enclen=0, plainlen=0;
    uint16_t epoch=0;
    uint8_t type=0;
    uint16_t slot=0;
    FILE *file;
    int i;
    for (i=0;i<32;i++) challenge[i]=(uint8_t)(0x40+i);
    assert(ccr_room_keypair(master_seed,room_id,pk,sk));
    ccr_subkey(room_key,2,sub2);
    ccr_subkey(room_key,1,sub1);
    ccr_admission_key(room_key,admission);
    assert(ccr_auth_sign(sk,challenge,room_id,pk,sig));
    assert(ccr_proof(admission,challenge,room_id,pk,mac));
    eval_text=ccr_eval_json(3,41,eval_body);
    assert(eval_text);
    assert(ccr_seal_ctrl_nonce(sub2,room_id,7,CCR_CTRL_EVAL,3,pk,sk,
        fixed_nonce,(const uint8_t *)eval_text,strlen(eval_text),&enc,
        &enclen));
    assert(ccr_open_ctrl_typed(sub2,room_id,7,CCR_CTRL_EVAL,3,pk,enc,enclen,
        &plain,&plainlen,&epoch,&type,&slot)==1);
    free(plain);
    file=fopen("tests/vectors/collab-crypto.json","w");
    assert(file);
    fprintf(file,"{\n");
    fprintf(file,"  \"room_id\": \"%s\",\n",room_id);
    to_hex(master_seed,sizeof(master_seed),hex);
    fprintf(file,"  \"master_seed_hex\": \"%s\",\n",hex);
    to_hex(room_key,sizeof(room_key),hex);
    fprintf(file,"  \"room_key_hex\": \"%s\",\n",hex);
    to_hex(pk,sizeof(pk),hex);
    fprintf(file,"  \"member_pk_hex\": \"%s\",\n",hex);
    to_hex(sk,sizeof(sk),hex);
    fprintf(file,"  \"member_sk_hex\": \"%s\",\n",hex);
    to_hex(challenge,sizeof(challenge),hex);
    fprintf(file,"  \"challenge_hex\": \"%s\",\n",hex);
    to_hex(sig,sizeof(sig),hex);
    fprintf(file,"  \"auth_sig_hex\": \"%s\",\n",hex);
    to_hex(admission,sizeof(admission),hex);
    fprintf(file,"  \"admission_key_hex\": \"%s\",\n",hex);
    to_hex(mac,sizeof(mac),hex);
    fprintf(file,"  \"proof_mac_hex\": \"%s\",\n",hex);
    to_hex(fixed_nonce,sizeof(fixed_nonce),hex);
    fprintf(file,"  \"nonce_hex\": \"%s\",\n",hex);
    fprintf(file,"  \"eval_record\": %s,\n",eval_text);
    to_hex(enc,enclen,hex);
    fprintf(file,"  \"eval_enc_hex\": \"%s\",\n",hex);
    to_hex(sub2,sizeof(sub2),hex);
    fprintf(file,"  \"ctrl_subkey_hex\": \"%s\",\n",hex);
    to_hex(sub1,sizeof(sub1),hex);
    fprintf(file,"  \"frame_subkey_hex\": \"%s\",\n",hex);
    {
        /* Deterministic invite + grant vectors: fixed keys, no randomness
           except the room id, so the file stays byte-stable. */
        static const uint8_t fixed_osk[64]={
            0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,
            0x78,0x79,0x7a,0x7b,0x7c,0x7d,0x7e,0x7f,
            0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,
            0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
            0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,
            0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,
            0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
            0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf};
        static const uint8_t fixed_isk[64]={
            0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,
            0xb8,0xb9,0xba,0xbb,0xbc,0xbd,0xbe,0xbf,
            0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,
            0xc8,0xc9,0xca,0xcb,0xcc,0xcd,0xce,0xcf,
            0xd0,0xd1,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,
            0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,
            0xe0,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,
            0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef};
        static const uint8_t fixed_invite_id[16]={
            0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,
            0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10};
        uint8_t fixed_opk[32], fixed_ipk[32];
        uint8_t ibody[90], isig[64], imsig[64], gsigs[64];
        unsigned long long ilen=0;
        char b32[32];
        assert(crypto_sign_ed25519_sk_to_pk(fixed_opk,fixed_osk)==0);
        assert(crypto_sign_ed25519_sk_to_pk(fixed_ipk,fixed_isk)==0);
        assert(ccr_icert_body(room_id,fixed_invite_id,fixed_ipk,
            CCR_ROLE_EDITOR,3,2000000000u,5,ibody));
        assert(crypto_sign_detached(isig,&ilen,ibody,sizeof(ibody),
            fixed_osk)==0 && ilen==64);
        assert(ccr_invite_member_sign(fixed_isk,room_id,fixed_invite_id,
            pk,imsig));
        assert(ccr_tempo_grant_sign(fixed_osk,room_id,pk,1,gsigs));
        to_hex(fixed_opk,sizeof(fixed_opk),hex);
        fprintf(file,"  \"invite_opk_hex\": \"%s\",\n",hex);
        assert(cp_b32_encode(fixed_invite_id,sizeof(fixed_invite_id),b32,
            sizeof(b32))==26);
        fprintf(file,"  \"invite_id_b32\": \"%s\",\n",b32);
        to_hex(fixed_ipk,sizeof(fixed_ipk),hex);
        fprintf(file,"  \"invite_ipk_hex\": \"%s\",\n",hex);
        to_hex(ibody,sizeof(ibody),hex);
        fprintf(file,"  \"icert_body_hex\": \"%s\",\n",hex);
        to_hex(isig,sizeof(isig),hex);
        fprintf(file,"  \"invite_osig_hex\": \"%s\",\n",hex);
        to_hex(imsig,sizeof(imsig),hex);
        fprintf(file,"  \"invite_msig_hex\": \"%s\",\n",hex);
        to_hex(gsigs,sizeof(gsigs),hex);
        fprintf(file,"  \"grant_sig_hex\": \"%s\"\n",hex);
    }
    fprintf(file,"}\n");
    fclose(file);
    free(eval_text);
    free(enc);
    sodium_memzero(sk,sizeof(sk));
    printf("vectors written to tests/vectors/collab-crypto.json\n");
}
int main(void) {
    assert(ccr_init());
    test_identity();
    test_member_keys();
    test_kdf();
    test_auth();
    test_ctrl_roundtrip();
    test_frame_roundtrip();
    test_records();
    test_fingerprint();
    test_b32();
    test_owner_keys();
    test_invites();
    test_rekey();
    test_kick_cert();
    test_tempo_grants();
    if (getenv("TOMPOUCE_CRYPTO_VECTORS")) dump_vectors();
    puts("collab crypto ok");
    return 0;
}
