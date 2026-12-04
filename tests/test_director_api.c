/* Owner web API signature contract (§6.4): domain-separated, bound to a
   live challenge, room and action fields. Pure verification only. */
#include "../director/web_api.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
static const char room[]="aaaaaaaaaaaaaaaaaaaaaaaaaa";
/* The pure web-api fixture does not link director/room.c. */
uint64_t director_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec*1000000u+(uint64_t)ts.tv_nsec/1000u;
}
static const char id[]="bbbbbbbbbbbbbbbbbbbbbbbbbb";
int main(void) {
    uint8_t seed[32], pk[32], sk[64], challenge[32], ipk[32], sig[64];
    unsigned i;
    assert(sodium_init()>=0);
    director_web_api_reset();
    {
        uint64_t t0=1000000;
        assert(pow_bits_at(t0)==API_POW_BITS_MIN);
        for (i=0;i<3;i++) pow_record_creation_at(t0);
        assert(pow_bits_at(t0)==API_POW_BITS_MIN);
        pow_record_creation_at(t0);
        assert(pow_bits_at(t0)==API_POW_BITS_MIN+2);
        for (i=0;i<4;i++) pow_record_creation_at(t0);
        assert(pow_bits_at(t0)==API_POW_BITS_MAX);
        assert(pow_bits_at(t0+API_POW_WINDOW_US+1)==API_POW_BITS_MIN);
    }
    for (i=0;i<sizeof(seed);i++) seed[i]=(uint8_t)(0x10+i);
    assert(crypto_sign_seed_keypair(pk,sk,seed)==0);
    memset(challenge,0x22,sizeof(challenge));
    memset(ipk,0x33,sizeof(ipk));
    /* Invite create: valid signature accepted. */
    {
        uint8_t msg[16+32+26+26+32+1+8+4+2];
        static const char domain[]="tpc-web-invite-v1";
        size_t at=0;
        memcpy(msg,domain,16); at+=16;
        memcpy(msg+at,challenge,32); at+=32;
        memcpy(msg+at,room,26); at+=26;
        memcpy(msg+at,id,26); at+=26;
        memcpy(msg+at,ipk,32); at+=32;
        msg[at++]=1;
        for (int k=7;k>=0;k--) msg[at++]=(uint8_t)(86400ull>>(8*k));
        for (int k=3;k>=0;k--) msg[at++]=(uint8_t)(1u>>(8*k));
        msg[at++]=(uint8_t)(7>>8);
        msg[at++]=(uint8_t)7;
        assert(at==sizeof(msg));
        assert(crypto_sign_detached(sig,NULL,msg,sizeof(msg),sk)==0);
        assert(director_web_api_verify_invite(pk,challenge,room,id,ipk,
            1,86400,1,7,sig));
        sig[0]^=1;
        assert(!director_web_api_verify_invite(pk,challenge,room,id,ipk,
            1,86400,1,7,sig));
        assert(crypto_sign_detached(sig,NULL,msg,sizeof(msg),sk)==0);
        ipk[0]^=1;
        assert(!director_web_api_verify_invite(pk,challenge,room,id,ipk,
            1,86400,1,7,sig));
        ipk[0]^=1;
        assert(!director_web_api_verify_invite(pk,challenge,room,id,ipk,
            2,86400,1,7,sig));
        assert(!director_web_api_verify_invite(pk,challenge,room,id,ipk,
            1,0,1,7,sig));
        assert(!director_web_api_verify_invite(pk,challenge,room,id,ipk,
            1,8u*24u*3600u,1,7,sig));
        assert(!director_web_api_verify_invite(NULL,challenge,room,id,ipk,
            1,86400,1,7,sig));
    }
    /* Revoke and lock use their own domains. */
    {
        uint8_t msg[16+32+26+26];
        static const char domain[]="tpc-web-revoke-v1";
        memcpy(msg,domain,16);
        memcpy(msg+16,challenge,32);
        memcpy(msg+48,room,26);
        memcpy(msg+74,id,26);
        assert(crypto_sign_detached(sig,NULL,msg,sizeof(msg),sk)==0);
        assert(director_web_api_verify_revoke(pk,challenge,room,id,sig));
        assert(!director_web_api_verify_lock(pk,challenge,room,1,sig));
    }
    {
        uint8_t msg[16+32+26+1];
        static const char domain[]="tpc-web-lock-v1";
        memcpy(msg,domain,16);
        memcpy(msg+16,challenge,32);
        memcpy(msg+48,room,26);
        msg[74]=1;
        assert(crypto_sign_detached(sig,NULL,msg,sizeof(msg),sk)==0);
        assert(director_web_api_verify_lock(pk,challenge,room,1,sig));
        assert(!director_web_api_verify_lock(pk,challenge,room,0,sig));
        challenge[0]^=1;
        assert(!director_web_api_verify_lock(pk,challenge,room,1,sig));
    }
    /* Challenge-specific PoW difficulty: an 18-bit solution must pass on
       an 18-bit challenge and fail if the same hash only reaches 18/20. */
    {
        uint8_t salt[16], opk[32], msg[56], hash[32];
        char salt_b64[64];
        uint64_t nonce=0;
        int found=0;
        unsigned k;
        ApiPow *proof;
        for (k=0;k<sizeof(salt);k++) salt[k]=(uint8_t)(0x40+k);
        for (k=0;k<sizeof(opk);k++) opk[k]=(uint8_t)(0x80+k);
        assert(cp_b64_encode(salt,sizeof(salt),salt_b64,sizeof(salt_b64))>0);
        director_web_api_reset();
        pow_challenges[0].used=1;
        memcpy(pow_challenges[0].salt,salt,sizeof(salt));
        pow_challenges[0].issued=director_now_us();
        pow_challenges[0].bits=18;
        for (nonce=0;nonce<10000000;nonce++) {
            memcpy(msg,salt,sizeof(salt));
            for (k=0;k<8;k++) msg[16+k]=(uint8_t)(nonce>>(56-8*k));
            memcpy(msg+24,opk,sizeof(opk));
            crypto_hash_sha256(hash,msg,sizeof(msg));
            if (pow_leading_zero(hash,18) &&
                !pow_leading_zero(hash,20)) {
                proof=pow_verify(opk,salt_b64,nonce);
                assert(proof==&pow_challenges[0]);
                pow_challenges[0].bits=20;
                assert(pow_verify(opk,salt_b64,nonce)==NULL);
                found=1;
                break;
            }
        }
        assert(found);
    }
    director_web_api_reset();
    puts("director web api ok");
    return 0;
}
