/* Join-code store (§14.4): fail-closed validation, bounded capacity,
   opaque ciphertext, reset. No HTTP or engine. */
#include "../director/codes.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static const char room[]="aaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char invite[]="aaaaaaaaaaaaaaaaaaaaaaaaaa";
static const uint8_t salt[16]={0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
static int add_code(const char *room_id, const char *code, const uint8_t *w,
    size_t wlen, uint32_t memlimit, unsigned ops) {
    return director_code_add(room_id,invite,code,w,wlen,salt,memlimit,ops);
}
int main(void) {
    uint8_t w[DIRECTOR_CODE_W_MAX];
    const DirectorCode *found;
    unsigned i;
    assert(sodium_init()>=0);
    director_codes_reset();
    for (i=0;i<sizeof(w);i++) w[i]=(uint8_t)i;
    /* Code alphabet: 4-4-4, 32 symbols, no 0/O/1/I. */
    assert(!director_code_valid(NULL));
    assert(!director_code_valid(""));
    assert(!director_code_valid("K7QF92XMPD4T"));
    assert(!director_code_valid("K7QF-92X0-PD4T"));
    assert(!director_code_valid("K7QF-92XO-PD4T"));
    assert(!director_code_valid("K7QF-92X1-PD4T"));
    assert(!director_code_valid("K7QF-92XI-PD4T"));
    assert(!director_code_valid("K7QF-92XM-PD4"));
    assert(director_code_valid("K7QF-92XM-PD4T"));
    /* Bad rooms, bounds and payloads fail closed. */
    assert(!director_code_add("short",invite,"K7QF-92XM-PD4T",w,20,salt,
        128u*1024u*1024u,3));
    assert(!add_code(room,"bad",w,20,128u*1024u*1024u,3));
    assert(!add_code(room,"K7QF-92XM-PD4T",NULL,20,
        128u*1024u*1024u,3));
    assert(!add_code(room,"K7QF-92XM-PD4T",w,0,
        128u*1024u*1024u,3));
    assert(!add_code(room,"K7QF-92XM-PD4T",w,
        DIRECTOR_CODE_W_MAX+1,128u*1024u*1024u,3));
    assert(!add_code(room,"K7QF-92XM-PD4T",w,20,
        8u*1024u*1024u,3));
    assert(!add_code(room,"K7QF-92XM-PD4T",w,20,
        1024u*1024u*1024u,3));
    assert(!add_code(room,"K7QF-92XM-PD4T",w,20,
        128u*1024u*1024u,0));
    assert(!add_code(room,"K7QF-92XM-PD4T",w,20,
        128u*1024u*1024u,11));
    assert(director_code_find("K7QF-92XM-PD4T")==NULL);
    /* Round trip: opaque bytes, KDF params and room preserved. */
    assert(add_code(room,"K7QF-92XM-PD4T",w,20,
        128u*1024u*1024u,3));
    found=director_code_find("K7QF-92XM-PD4T");
    assert(found!=NULL);
    assert(found->wlen==20 && !memcmp(found->w,w,20));
    assert(found->memlimit==128u*1024u*1024u && found->ops==3);
    assert(!strcmp(found->room,room));
    assert(!strcmp(found->invite_id,invite));
    assert(!memcmp(found->salt,salt,sizeof(salt)));
    assert(!add_code("mfrggzdfmztwq2lknnwg23tpoa","K7QF-92XM-PD4T",w,20,
        128u*1024u*1024u,3));
    assert(!strcmp(director_code_find("K7QF-92XM-PD4T")->room,room));
    assert(director_code_find("AAAA-AAAAA-AAAAA")==NULL);
    /* Replacement keeps one slot and new bytes. */
    memset(w,0xab,32);
    assert(add_code(room,"K7QF-92XM-PD4T",w,32,
        64u*1024u*1024u,4));
    found=director_code_find("K7QF-92XM-PD4T");
    assert(found && found->wlen==32 && found->w[0]==0xab);
    assert(found->memlimit==64u*1024u*1024u && found->ops==4);
    /* Bounded: 256 codes, then no more. */
    director_codes_reset();
    for (i=0;i<DIRECTOR_CODE_MAX;i++) {
        char code[DIRECTOR_CODE_LEN+1];
        const unsigned char *a=(const unsigned char *)"ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        code[0]=a[i%32]; code[1]=a[(i/32)%32]; code[2]=a[(i/1024)%32];
        code[3]=a[(i/32768)%32]; code[4]='-';
        code[5]=a[(i*7)%32]; code[6]=a[(i*3)%32]; code[7]=a[(i*11)%32];
        code[8]=a[(i*5)%32]; code[9]='-';
        code[10]=a[(i*13)%32]; code[11]=a[(i*17)%32];
        code[12]=a[(i*19)%32]; code[13]=a[(i*23)%32]; code[14]=0;
        assert(add_code(room,code,w,32,128u*1024u*1024u,3));
    }
    assert(!add_code(room,"ZZZZ-ZZZZZ-ZZZZZ",w,32,
        128u*1024u*1024u,3));
    director_codes_reset();
    assert(director_code_find("K7QF-92XM-PD4T")==NULL);
    puts("director codes ok");
    return 0;
}
