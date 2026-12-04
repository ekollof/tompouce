/* Public lobbies (§18.4): id validation, wipe-on-reset, idle predicate,
   store round trip. The auth branch needs live sessions; it is covered
   against a real binary with raw WebSocket frames, not here. */
#include "../director/room.c"
#include "../director/rate_limits.c"
#include "../director/blob_store.c"
#include "../director/store.c"
#include "../src/collab_proto.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static const char L1[]="aaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char L2[]="bbbbbbbbbbbbbbbbbbbbbbbbbb";
static const char L3[]="cccccccccccccccccccccccccc";
static void fill_ids(char out[8][27]) {
    static const char padok[]="aeimquy4";
    unsigned i, j;
    for (i=0;i<8;i++) {
        for (j=0;j<25;j++) out[i][j]=(char)('a'+(int)((i+j)%26));
        out[i][25]=padok[(i*3)%8];
        out[i][26]=0;
    }
}
int main(void) {
    /* Id and name validation: strict base32 with zero pad bits, sane
       lowercase names, deduped ids and names, capped. */
    assert(director_lobby_add("lobby-a",L1)==1);
    assert(director_lobby_add("lobby-a",L1)==1);
    assert(director_lobby_add("other",L1)==0);
    assert(director_lobby_add("",L1)==0);
    assert(director_lobby_add("Bad Name!",L1)==0);
    assert(director_lobby_add("ok",NULL)==0);
    assert(director_lobby_add(NULL,L1)==0);
    assert(director_lobby_add("ok","short")==0);
    assert(director_lobby_add("ok","AAAAAAAAAAAAAAAAAAAAAAAAAA")==0);
    assert(director_lobby_add("ok","00000000000000000000000000")==0);
    assert(director_lobby_add("ok","aaaaaaaaaaaaaaaaaaaaaaaaaa")==0);
    assert(director_lobby_add("ok","aaaaaaaaaaaaaaaaaaaaaaaaa!")==0);
    assert(director_lobby_add("ok","aaaaaaaaaaaaaaaaaaaaaaaaaab")==0);
    {
        char ids[8][27];
        unsigned i;
        char name[16];
        fill_ids(ids);
        /* L1 already takes one slot; seven more fill the table. */
        for (i=1;i<8;i++) {
            snprintf(name,sizeof(name),"lobby-%u",i+1);
            assert(director_lobby_add(name,ids[i])==1);
        }
        /* ids[0] is valid but the table is full. */
        assert(director_lobby_add("full",ids[0])==0);
        /* Accessors serve the /v1/lobbies endpoint. */
        assert(director_lobby_count()==8);
        assert(!strcmp(director_lobby_name(0),"lobby-a"));
        assert(!strcmp(director_lobby_room(0),L1));
        assert(director_lobby_name(8)==NULL);
        assert(director_lobby_room(8)==NULL);
    }
    /* Reset wipes dynamic state but keeps the live slot. */
    {
        DirectorRoom *room=director_room_claim(L2);
        DirectorSlot *slot;
        uint8_t pk[32];
        unsigned i;
        memset(pk,7,sizeof(pk));
        assert(room && !room->is_lobby);
        room->is_lobby=1;
        assert(director_member_add(room,pk,0,1000000u));
        slot=&room->slots[3];
        slot->used=1;
        slot->name_enc=strdup("sealed-name");
        slot->snapshot.data=(uint8_t *)strdup("sealed-bytes");
        slot->snapshot.len=12;
        slot->log=malloc(2*sizeof(*slot->log));
        assert(slot->log);
        slot->log[0].data=(uint8_t *)strdup("a");
        slot->log[1].data=(uint8_t *)strdup("b");
        slot->log_count=2;
        room->invites[0].used=1;
        room->pending_rekey.used=1;
        room->eval_seq=5;
        director_room_reset_lobby(room,2000000u);
        assert(room->used && room->is_lobby && !strcmp(room->id,L2));
        for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
            assert(!room->members[i].used);
        for (i=0;i<DIRECTOR_SLOTS_MAX;i++) {
            assert(!room->slots[i].used);
            assert(!room->slots[i].name_enc);
            assert(!room->slots[i].snapshot.data);
            assert(!room->slots[i].log);
        }
        for (i=0;i<DIRECTOR_INVITES_MAX;i++)
            assert(!room->invites[i].used);
        assert(!room->pending_rekey.used);
        assert(room->active_us==2000000u && room->eval_seq==0);
        assert(room->dirty);
        director_room_destroy(room);
        assert(!director_room_find(L2));
    }
    /* Idle predicate: only memberless lobbies past the timeout. */
    {
        DirectorRoom *room=director_room_claim(L3);
        uint8_t pk[32];
        memset(pk,9,sizeof(pk));
        assert(room);
        room->is_lobby=1;
        room->active_us=1000u;
        assert(director_lobby_idle_due(room,1000u+300u*1000000u+1u,
            300u*1000000u)==1);
        assert(director_lobby_idle_due(room,1000u,300u*1000000u)==0);
        assert(director_lobby_idle_due(room,999u,300u*1000000u)==0);
        assert(director_lobby_idle_due(room,1000u+300u*1000000u+1u,0)==0);
        assert(director_member_add(room,pk,0,1000u));
        assert(director_lobby_idle_due(room,1000u+300u*1000000u+1u,
            300u*1000000u)==0);
        room->is_lobby=0;
        director_room_destroy(room);
        assert(director_lobby_idle_due(room,1000u+300u*1000000u+1u,
            300u*1000000u)==0);
    }
    /* Store round trip preserves the lobby flag; members never persist. */
    {
        static const char L4[]="eeeeeeeeeeeeeeeeeeeeeeeeee";
        DirectorRoom *room;
        uint8_t pk[32];
        char dir[]="/tmp/tpc-lobby-store-XXXXXX";
        char path[128];
        const uint8_t body[]={1,2,3};
        memset(pk,11,sizeof(pk));
        assert(mkdtemp(dir));
        assert(director_store_set_dir(dir));
        room=director_room_create(L4,NULL,1000000u);
        assert(room);
        room->is_lobby=1;
        assert(director_member_add(room,pk,0,1000000u));
        assert(director_store_frame(room,1,1,42,7,3,
            CP_BIN_FLAG_PLAINTEXT,body,sizeof(body),1)==1);
        assert(director_store_frame(room,1,1,43,7,4,
            CP_BIN_FLAG_PLAINTEXT,body,sizeof(body),0)==1);
        memset(room->banned_pk[0],0x5a,CCR_PK_BYTES);
        room->banned_until[0]=9;
        room->banned_n=1;
        room->dirty=1;
        assert(director_store_save(room));
        director_room_destroy(room);
        assert(!director_room_find(L4));
        director_store_load_all();
        room=director_room_find(L4);
        assert(room && room->used && room->is_lobby);
        assert(!strcmp(room->id,L4));
        assert(room->slots[1].used);
        assert(room->banned_n==1 && room->banned_until[0]==9);
        for (unsigned bi=0;bi<CCR_PK_BYTES;bi++)
            assert(room->banned_pk[0][bi]==0x5a);
        {
            DirectorSlot *slot=&room->slots[1];
            const DirectorStored *entries[]={&slot->snapshot,&slot->log[0]};
            assert(slot->has_snapshot && slot->log_count==1);
            for (unsigned index=0;index<2;index++) {
                const DirectorStored *frame=entries[index];
                assert(frame->flags==CP_BIN_FLAG_PLAINTEXT);
                assert(frame->member==1 && frame->seq==42+index &&
                    frame->epoch==7 && frame->kind==3+index);
                assert(frame->len==sizeof(body) &&
                    !memcmp(frame->data,body,sizeof(body)));
            }
            cJSON *legacy=store_frame(&slot->snapshot);
            uint32_t member, seq;
            uint16_t epoch;
            uint8_t kind, flags, *raw=NULL;
            size_t len;
            assert(legacy);
            cJSON_DeleteItemFromObjectCaseSensitive(legacy,"flags");
            assert(store_load_frame(legacy,&member,&seq,&epoch,&kind,
                &flags,&raw,&len));
            assert(flags==0 && member==1 && seq==42 && epoch==7 && kind==3 &&
                len==sizeof(body) && !memcmp(raw,body,len));
            free(raw);
            assert(cJSON_AddStringToObject(legacy,"flags","1"));
            assert(!store_load_frame(legacy,&member,&seq,&epoch,&kind,
                &flags,&raw,&len));
            cJSON_Delete(legacy);
        }
        {
            unsigned i, members=0;
            for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
                members+=(unsigned)room->members[i].used;
            assert(members==0);
        }
        director_store_drop(L4);
        snprintf(path,sizeof(path),"%s/%s.json",dir,L4);
        unlink(path);
        rmdir(dir);
    }
    {
        DirectorRoom probe;
        memset(&probe,0,sizeof(probe));
        probe.key_epoch=2;
        probe.grace_epoch=1;
        probe.grace_valid=1;
        probe.grace_until_us=1000u;
        assert(director_room_epoch_allowed(&probe,2,999u));
        assert(director_room_epoch_allowed(&probe,1,999u));
        assert(!director_room_epoch_allowed(&probe,1,1000u));
        assert(!director_room_epoch_allowed(&probe,0,999u));
        probe.grace_valid=0;
        assert(!director_room_epoch_allowed(&probe,1,999u));
    }
    printf("lobby ok\n");
    return 0;
}
