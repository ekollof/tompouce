/* Operator census for the permission-gated Unix admin socket. The public
   surface never serves this: it exposes room ids, member ids and counters
   only, never keys, tokens, sealed blobs, profiles or addresses. */
#include "census.h"
#include "room.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Growable snprintf buffer: bounded by room/member table sizes, exact. */
typedef struct {
    char *p;
    size_t n;
    size_t cap;
    int failed;
} CensusBuf;
static void census_put(CensusBuf *b, const char *fmt, ...) {
    va_list ap;
    int need, have;
    va_start(ap,fmt);
    need=vsnprintf(NULL,0,fmt,ap);
    va_end(ap);
    if (need<0) {
        b->failed=1;
        return;
    }
    have=(int)(b->cap-b->n);
    if (need+1>have) {
        size_t want=b->n+(size_t)need+1, grow=b->cap?b->cap:256;
        char *np;
        while (grow<want) grow*=2;
        np=realloc(b->p,grow);
        if (!np) {
            b->failed=1;
            return;
        }
        b->p=np;
        b->cap=grow;
    }
    va_start(ap,fmt);
    need=vsnprintf(b->p+b->n,b->cap-b->n,fmt,ap);
    va_end(ap);
    if (need<0 || (size_t)need+1>b->cap-b->n) {
        b->failed=1;
        return;
    }
    b->n+=(size_t)need;
}
static const char *census_lobby_name(const char *room_id) {
    unsigned i, n=director_lobby_count();
    for (i=0;i<n;i++)
        if (!strcmp(director_lobby_room(i),room_id))
            return director_lobby_name(i);
    return NULL;
}
char *director_census_json(uint64_t now_us) {
    CensusBuf b={0,0,0,0};
    unsigned i, j, k;
    int first_room=1;
    census_put(&b,"{\"rooms\":[");
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=director_room_at(i);
        const char *lobby;
        unsigned slots_used=0, invites=0;
        int first_member=1;
        if (!room || !room->used) continue;
        for (j=0;j<DIRECTOR_SLOTS_MAX;j++)
            slots_used+=(unsigned)room->slots[j].used;
        for (k=0;k<DIRECTOR_INVITES_MAX;k++)
            invites+=(unsigned)room->invites[k].used;
        lobby=census_lobby_name(room->id);
        census_put(&b,"%s{\"id\":\"%s\",",first_room?"":",",room->id);
        first_room=0;
        if (lobby) census_put(&b,"\"lobby\":\"%s\",",lobby);
        else census_put(&b,"\"lobby\":false,");
        census_put(&b,"\"members\":[");
        for (j=0;j<DIRECTOR_MEMBERS_MAX;j++) {
            DirectorMember *m=&room->members[j];
            uint64_t age_us;
            unsigned long long age_s;
            if (!m->used) continue;
            age_us=now_us>m->last_seen_us?now_us-m->last_seen_us:0;
            age_s=age_us/1000000u;
            if (age_s>999999u) age_s=999999u;
            census_put(&b,"%s{\"id\":%u,\"role\":\"%s\",\"listener\":%s,"
                "\"last_seen_s\":%llu}",
                first_member?"":",",m->id,
                director_member_role_name(m),
                m->is_listener?"true":"false",age_s);
            first_member=0;
        }
        census_put(&b,"],\"slots_used\":%u,\"invites\":%u,"
            "\"epoch\":{\"c_num\":%llu,\"c_den\":%u,\"t_us\":%llu,"
            "\"cps\":%.6f},\"clock_seq\":%llu,\"key_epoch\":%llu,"
            "\"quantum\":[%llu,%u],\"locked\":%s}",
            slots_used,invites,
            (unsigned long long)room->epoch_num,room->epoch_den,
            (unsigned long long)room->epoch_us,room->epoch_cps,
            (unsigned long long)room->clock_seq,
            (unsigned long long)room->key_epoch,
            (unsigned long long)room->quantum_num,room->quantum_den,
            room->locked?"true":"false");
        if (b.failed) break;
    }
    census_put(&b,"]}");
    if (b.failed) {
        free(b.p);
        return NULL;
    }
    return b.p;
}
