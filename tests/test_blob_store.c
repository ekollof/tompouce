/* Director ciphertext blob store (§11.2, D6): opt-in, 2 MiB per file,
   16 MiB per room, ciphertext only. Hermetic: drives blob_store.c
   directly, no sockets, no threads, no persistence. */
#include "../director/blob_store.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Live room id from the flow suite (26-char base32, decodes to 16 B). */
#define ROOM_A "mfrggzdfmztwq2lknnwg23tpoa"
static void fill(uint8_t *p, size_t n, unsigned seed) {
    size_t i;
    for (i=0;i<n;i++) p[i]=(uint8_t)((seed+i*31)&0xff);
}
int main(void) {
    uint8_t small[64], *big, *got=NULL;
    char room_b[27];
    size_t gotlen=0;
    {
        /* A second valid room id, minted deterministically. */
        uint8_t raw[16];
        size_t i;
        for (i=0;i<sizeof(raw);i++) raw[i]=(uint8_t)(0x40+i);
        assert(cp_b32_encode(raw,sizeof(raw),room_b,sizeof(room_b))==
            26);
    }
    assert(!director_blob_store_enabled());
    /* Disabled: everything reads 0, nothing stored. */
    assert(!director_blob_put(ROOM_A,"b1",small,sizeof(small)));
    assert(!director_blob_get(ROOM_A,"b1",&got,&gotlen));
    assert(got==NULL && gotlen==0);
    assert(director_blob_room_bytes(ROOM_A)==0);
    director_blob_store_enable(1);
    assert(director_blob_store_enabled());
    /* Fail closed: bad rooms, bad ids, bad payloads. */
    assert(!director_blob_put("short","b1",small,sizeof(small)));
    assert(!director_blob_put("MFRGGZDFMZTWQ2LKNNWG23TPOA","b1",small,
        sizeof(small)));
    assert(!director_blob_put(NULL,"b1",small,sizeof(small)));
    assert(!director_blob_put(ROOM_A,"",small,sizeof(small)));
    assert(!director_blob_put(ROOM_A,"a/b",small,sizeof(small)));
    assert(!director_blob_put(ROOM_A,NULL,small,sizeof(small)));
    assert(!director_blob_put(ROOM_A,"b1",NULL,sizeof(small)));
    assert(!director_blob_put(ROOM_A,"b1",small,0));
    {
        static char over[DIRECTOR_BLOB_ID_MAX+8];
        memset(over,'a',sizeof(over)-1);
        over[sizeof(over)-1]=0;
        assert(!director_blob_put(ROOM_A,over,small,sizeof(small)));
    }
    big=malloc(DIRECTOR_BLOB_FILE_MAX+1);
    assert(big!=NULL);
    fill(big,DIRECTOR_BLOB_FILE_MAX+1,7);
    assert(!director_blob_put(ROOM_A,"huge",big,
        DIRECTOR_BLOB_FILE_MAX+1));
    /* Round trip, byte-exact, miss reads 0/NULL. */
    fill(small,sizeof(small),1);
    assert(director_blob_put(ROOM_A,"b1",small,sizeof(small)));
    assert(director_blob_get(ROOM_A,"b1",&got,&gotlen));
    assert(gotlen==sizeof(small) && !memcmp(got,small,sizeof(small)));
    free(got);
    got=NULL;
    assert(!director_blob_get(ROOM_A,"nope",&got,&gotlen));
    assert(got==NULL && gotlen==0);
    assert(!director_blob_get(room_b,"b1",&got,&gotlen));
    assert(director_blob_room_bytes(ROOM_A)==sizeof(small));
    assert(director_blob_room_bytes(room_b)==0);
    assert(director_blob_room_bytes("short")==0);
    /* Per-file cap: exactly 2 MiB stores, one byte more fails. */
    fill(big,DIRECTOR_BLOB_FILE_MAX,2);
    assert(director_blob_put(ROOM_A,"full",big,DIRECTOR_BLOB_FILE_MAX));
    assert(director_blob_room_bytes(ROOM_A)==
        sizeof(small)+DIRECTOR_BLOB_FILE_MAX);
    assert(!director_blob_put(ROOM_A,"full2",big,
        DIRECTOR_BLOB_FILE_MAX+1));
    /* Room cap on a fresh room: eight 2 MiB files fill 16 MiB exactly;
       any more fails. */
    {
        int i;
        char id[16];
        for (i=0;i<8;i++) {
            snprintf(id,sizeof(id),"f%d",i);
            fill(big,DIRECTOR_BLOB_FILE_MAX,(unsigned)(10+i));
            assert(director_blob_put(room_b,id,big,
                DIRECTOR_BLOB_FILE_MAX));
        }
        assert(director_blob_room_bytes(room_b)==
            DIRECTOR_BLOB_ROOM_MAX);
        assert(!director_blob_put(room_b,"over",small,sizeof(small)));
        /* Replacement within cap adjusts the total down. */
        assert(director_blob_put(room_b,"f0",small,sizeof(small)));
        assert(director_blob_room_bytes(room_b)==
            DIRECTOR_BLOB_ROOM_MAX-DIRECTOR_BLOB_FILE_MAX+sizeof(small));
        assert(director_blob_put(room_b,"top",small,sizeof(small)));
        /* Replacement over cap fails and keeps the old bytes. */
        assert(!director_blob_put(room_b,"top",big,
            DIRECTOR_BLOB_FILE_MAX));
        assert(director_blob_get(room_b,"top",&got,&gotlen));
        assert(gotlen==sizeof(small) && got[0]==1);
        free(got);
        got=NULL;
    }
    free(big);
    /* Disable gates access; re-enable restores it (switch only). */
    director_blob_store_enable(0);
    assert(!director_blob_get(ROOM_A,"b1",&got,&gotlen));
    assert(got==NULL);
    director_blob_store_enable(1);
    assert(director_blob_get(ROOM_A,"b1",&got,&gotlen));
    assert(gotlen==sizeof(small));
    free(got);
    got=NULL;
    /* Drop is per-room; reset clears everything. */
    director_blob_drop_room(ROOM_A);
    assert(director_blob_room_bytes(ROOM_A)==0);
    assert(!director_blob_get(ROOM_A,"b1",&got,&gotlen));
    director_blob_drop_room("short");
    assert(director_blob_put(room_b,"k",small,3));
    director_blob_reset();
    assert(director_blob_room_bytes(room_b)==0);
    assert(!director_blob_get(room_b,"k",&got,&gotlen));
    assert(director_blob_store_enabled());
    director_blob_store_enable(0);
    printf("blob store ok (file cap %u, room cap %u)\n",
        DIRECTOR_BLOB_FILE_MAX,DIRECTOR_BLOB_ROOM_MAX);
    return 0;
}
