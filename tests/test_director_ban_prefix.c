/* IP-prefix bans: /24 and /56 scope, key-only entries, owner and
   second-client protection, kick expiry, and store round trip. */
#include "../director/client_limit.c"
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
static const char ROOM[]="mfrggzdfmztwq2lknnwg23tpoa";
static void prefix_for(const char *peer, uint8_t out[16]) {
    DirectorClientAddr addr;
    assert(director_client_addr_parse(peer,NULL,NULL,0,&addr));
    director_client_prefix(&addr,out);
}
static void fill_key(uint8_t key[32], uint8_t value) {
    memset(key,value,sizeof(uint8_t)*32);
}
static void set_permanent_ban(DirectorRoom *room, unsigned at,
    const uint8_t pk[32], const uint8_t prefix[16]) {
    memcpy(room->banned_pk[at],pk,CCR_PK_BYTES);
    room->banned_until[at]=0;
    memcpy(room->banned_prefix[at],prefix,16);
    room->has_banned_prefix[at]=1;
}
int main(void) {
    uint8_t owner_pk[32], member_pk[32], banned_pk[32], banned6_pk[32];
    uint8_t other_pk[32], owner_net_pk[32];
    uint8_t banned4[16], same4[16], other4[16], owner4[16];
    uint8_t banned6[16], same6[16], other6[16];
    DirectorRoom *room;
    fill_key(owner_pk,0x11);
    fill_key(member_pk,0x22);
    fill_key(banned_pk,0x33);
    fill_key(banned6_pk,0x66);
    fill_key(other_pk,0x44);
    fill_key(owner_net_pk,0x55);
    prefix_for("203.0.113.7",banned4);
    prefix_for("203.0.113.200",same4);
    prefix_for("203.0.114.7",other4);
    prefix_for("198.51.100.9",owner4);
    prefix_for("2001:db8:ab00:1200::1",banned6);
    prefix_for("2001:db8:ab00:12ff::1",same6);
    prefix_for("2001:db8:ab00:1300::1",other6);
    assert(!memcmp(banned4,same4,16));
    assert(memcmp(banned4,other4,16));
    assert(!memcmp(banned6,same6,16));
    assert(memcmp(banned6,other6,16));

    room=director_room_create(ROOM,owner_pk,1000000u);
    assert(room && room->has_opk);
    assert(director_member_add(room,member_pk,0,1000000u));
    director_room_note_owner_prefix(room,owner4);

    /* A permanent ban always carries the key, optionally a prefix. */
    set_permanent_ban(room,0,banned_pk,banned4);
    set_permanent_ban(room,1,banned6_pk,banned6);
    room->banned_n=2;
    assert(director_room_banned(room,banned_pk));
    assert(!director_room_admit(room,banned_pk,banned4));
    assert(!director_room_admit(room,other_pk,banned4));
    assert(!director_room_admit(room,other_pk,same4));
    assert(director_room_admit(room,other_pk,other4));
    assert(!director_room_admit(room,other_pk,banned6));
    assert(!director_room_admit(room,other_pk,same6));
    assert(director_room_admit(room,other_pk,other6));

    /* Owner key, current members and owner-used prefixes are exempt. */
    assert(director_room_admit(room,owner_pk,banned4));
    assert(director_room_admit(room,member_pk,banned4));
    assert(director_room_admit(room,owner_net_pk,owner4));
    assert(!director_room_admit(room,owner_net_pk,banned4));

    /* A kick expires by key epoch and never carries a prefix ban. */
    room->banned_until[0]=5;
    room->key_epoch=4;
    assert(director_room_banned(room,banned_pk));
    assert(director_room_admit(room,other_pk,banned4));
    room->key_epoch=5;
    assert(!director_room_banned(room,banned_pk));
    assert(director_room_admit(room,banned_pk,banned4));
    assert(director_room_admit(room,other_pk,banned4));

    /* Missing peer data cannot trigger a prefix ban, but the key ban
       still applies. */
    room->banned_until[0]=0;
    assert(!director_room_admit(room,banned_pk,NULL));
    assert(director_room_admit(room,other_pk,NULL));

    /* Owner-prefix FIFO keeps the most recent four networks. */
    for (unsigned i=0;i<5;i++) {
        uint8_t p[16]={0};
        p[0]=(uint8_t)(10+i);
        director_room_note_owner_prefix(room,p);
    }
    assert(room->owner_prefix_n==4);
    assert(room->owner_prefixes[0][0]==11);
    assert(room->owner_prefixes[3][0]==14);

    /* Store round trip preserves the optional prefix and owner networks. */
    {
        char dir[]="/tmp/tompouce-ban-prefix-XXXXXX";
        char state[128];
        assert(mkdtemp(dir));
        snprintf(state,sizeof(state),"%s/state",dir);
        assert(director_store_set_dir(state));
        room->active_us=director_now_us();
        room->created_us=room->active_us;
        room->dirty=1;
        assert(director_store_save(room));
        director_room_destroy(room);
        director_store_load_all();
        room=director_room_find(ROOM);
        assert(room);
        assert(room->banned_n==2);
        assert(room->has_banned_prefix[0]);
        assert(!memcmp(room->banned_prefix[0],banned4,16));
        assert(room->has_banned_prefix[1]);
        assert(!memcmp(room->banned_prefix[1],banned6,16));
        assert(room->owner_prefix_n==4);
        assert(room->owner_prefixes[3][0]==14);
        assert(director_store_delete(ROOM));
        director_room_destroy(room);
        assert(rmdir(state)==0);
        assert(rmdir(dir)==0);
    }
    printf("director ban prefix ok\n");
    return 0;
}
