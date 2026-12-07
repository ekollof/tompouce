#include "room.h"
#include "blob_store.h"
#include "collab_proto.h"
#include <math.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static DirectorRoom rooms[DIRECTOR_ROOMS_MAX];
static unsigned room_max=DIRECTOR_ROOMS_MAX;
static uint64_t room_idle_us=DIRECTOR_ROOM_IDLE_US;
static unsigned default_max_members=DIRECTOR_MEMBERS_MAX;
static unsigned invite_limit=DIRECTOR_INVITES_MAX;
static unsigned room_used_count(void) {
    unsigned i, n=0;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++)
        n+=(unsigned)(rooms[i].used?1:0);
    return n;
}
void director_room_set_max_rooms(unsigned max) {
    if (!max) max=DIRECTOR_ROOMS_MAX;
    room_max=max>DIRECTOR_ROOMS_MAX?DIRECTOR_ROOMS_MAX:max;
}
unsigned director_room_max_rooms(void) { return room_max; }
void director_room_set_idle_us(uint64_t idle_us) {
    room_idle_us=idle_us?idle_us:DIRECTOR_ROOM_IDLE_US;
}
uint64_t director_room_idle_us(void) { return room_idle_us; }
void director_room_set_default_members(unsigned max) {
    if (!max) max=DIRECTOR_MEMBERS_MAX;
    default_max_members=max>DIRECTOR_MEMBERS_MAX?DIRECTOR_MEMBERS_MAX:max;
}
unsigned director_room_default_members(void) { return default_max_members; }
unsigned director_room_member_limit(const DirectorRoom *room) {
    unsigned max=room && room->max_members?room->max_members:
        default_max_members;
    return max>default_max_members?default_max_members:max;
}
void director_room_set_invite_limit(unsigned max) {
    if (!max) max=DIRECTOR_INVITES_MAX;
    invite_limit=max>DIRECTOR_INVITES_MAX?DIRECTOR_INVITES_MAX:max;
}
unsigned director_room_invite_limit(void) { return invite_limit; }
unsigned director_room_invite_count(const DirectorRoom *room) {
    unsigned i, n=0;
    if (!room) return 0;
    for (i=0;i<DIRECTOR_INVITES_MAX;i++)
        n+=(unsigned)(room->invites[i].used?1:0);
    return n;
}
int director_room_invite_available(const DirectorRoom *room) {
    return room && director_room_invite_count(room)<invite_limit;
}
uint64_t director_now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000000u+(uint64_t)now.tv_nsec/1000u;
}
DirectorRoom *director_room_find(const char *id) {
    unsigned i;
    if (!id) return NULL;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++)
        if (rooms[i].used && !strcmp(rooms[i].id,id)) return &rooms[i];
    return NULL;
}
DirectorRoom *director_room_at(unsigned index) {
    if (index>=DIRECTOR_ROOMS_MAX) return NULL;
    return &rooms[index];
}
unsigned director_room_count_prefix(const uint8_t prefix[16]) {
    unsigned i, n=0;
    if (!prefix) return 0;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=&rooms[i];
        if (!room->used || room->is_lobby || !room->has_creator) continue;
        if (!memcmp(room->creator_prefix,prefix,sizeof(room->creator_prefix)))
            n++;
    }
    return n;
}
int director_room_banned(const DirectorRoom *room, const uint8_t pk[32]) {
    unsigned i;
    if (!room || !pk) return 0;
    for (i=0;i<room->banned_n;i++)
        if ((!room->banned_until[i] ||
                room->key_epoch<room->banned_until[i]) &&
            !memcmp(room->banned_pk[i],pk,CCR_PK_BYTES)) return 1;
    return 0;
}
int director_room_admit(const DirectorRoom *room, const uint8_t pk[32],
    const uint8_t prefix[16]) {
    unsigned i;
    if (!room || !pk) return 1;
    if (director_room_banned(room,pk)) return 0;
    if (!prefix || !room->banned_n) return 1;
    /* Never let a prefix ban remove the owner or anyone already in the
       room. This also keeps the owner's second client on the same NAT
       alive when an unrelated member is banned. */
    if (room->has_opk && !sodium_memcmp(room->opk,pk,CCR_PK_BYTES))
        return 1;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used &&
            !memcmp(room->members[i].pk,pk,CCR_PK_BYTES)) return 1;
    for (i=0;i<room->owner_prefix_n && i<DIRECTOR_OWNER_PREFIXES_MAX;i++)
        if (!memcmp(room->owner_prefixes[i],prefix,16)) return 1;
    for (i=0;i<room->banned_n;i++) {
        if (room->banned_until[i] || !room->has_banned_prefix[i]) continue;
        if (!memcmp(room->banned_prefix[i],prefix,16)) return 0;
    }
    return 1;
}
void director_room_note_owner_prefix(DirectorRoom *room,
    const uint8_t prefix[16]) {
    unsigned i;
    if (!room || !prefix) return;
    for (i=0;i<room->owner_prefix_n && i<DIRECTOR_OWNER_PREFIXES_MAX;i++)
        if (!memcmp(room->owner_prefixes[i],prefix,16)) return;
    if (room->owner_prefix_n<DIRECTOR_OWNER_PREFIXES_MAX) {
        memcpy(room->owner_prefixes[room->owner_prefix_n],prefix,16);
        room->owner_prefix_n++;
    } else {
        memmove(room->owner_prefixes[0],room->owner_prefixes[1],
            16*(DIRECTOR_OWNER_PREFIXES_MAX-1));
        memcpy(room->owner_prefixes[DIRECTOR_OWNER_PREFIXES_MAX-1],prefix,
            16);
    }
    room->dirty=1;
}
DirectorRoom *director_room_claim(const char *id) {
    unsigned i;
    size_t len;
    if (!id) return NULL;
    len=strlen(id);
    if (len!=26) return NULL;
    if (room_used_count()>=room_max) return NULL;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++)
        if (!rooms[i].used) {
            memset(&rooms[i],0,sizeof(rooms[i]));
            memcpy(rooms[i].id,id,27);
            rooms[i].used=1;
            return &rooms[i];
        }
    return NULL;
}
DirectorRoom *director_room_create(const char *id, const uint8_t *opk,
    uint64_t now_us) {
    DirectorRoom *room=director_room_find(id);
    if (room) return NULL;
    room=director_room_claim(id);
    if (!room) return NULL;
    if (opk) {
        memcpy(room->opk,opk,32);
        room->has_opk=1;
    }
    room->epoch_num=0;
    room->epoch_den=1;
    room->epoch_us=now_us;
    room->epoch_cps=0.5;
    room->running=0;
    room->active_us=now_us;
    room->quantum_num=0;
    room->quantum_den=1;
    room->locked=0;
    room->max_members=default_max_members;
    room->created_us=now_us;
    room->dirty=1;
    return room;
}
void director_room_destroy(DirectorRoom *room) {
    unsigned slot, k;
    char id[27];
    if (!room) return;
    memcpy(id,room->id,sizeof(id));
    for (slot=0;slot<DIRECTOR_SLOTS_MAX;slot++) {
        DirectorSlot *state=&room->slots[slot];
        free(state->snapshot.data);
        free(state->name_enc);
        free(state->last_enc);
        if (state->log) {
            for (k=0;k<state->log_count;k++)
                free(state->log[(state->log_start+k)%DIRECTOR_LOG_CAP].data);
            free(state->log);
        }
    }
    memset(room,0,sizeof(*room));
    /* Ciphertext blobs die with the room (memory-only store). */
    director_blob_drop_room(id);
}
int director_room_expired(const DirectorRoom *room, uint64_t now_us) {
    unsigned i;
    if (!room || !room->used) return 0;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used) return 0;
    return now_us>=room->active_us &&
        now_us-room->active_us>room_idle_us;
}
/* A lobby room is due for a reset once it is memberless and has sat
   empty past the lobby idle timeout. Pure predicate for the sweep and
   the unit test; the sweep performs the reset. */
int director_lobby_idle_due(const DirectorRoom *room, uint64_t now_us,
    uint64_t idle_us) {
    unsigned i;
    if (!room || !room->used || !room->is_lobby || !idle_us) return 0;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used) return 0;
    return now_us>=room->active_us && now_us-room->active_us>idle_us;
}
/* Wipe a lobby room back to a fresh empty room under the same id: free
   all slot, member, invite and rekey state, drop its blobs, restart the
   clock and epochs. The slot stays claimed so the lobby is always live
   and joinable, including across the reset itself. */
void director_room_reset_lobby(DirectorRoom *room, uint64_t now_us) {
    unsigned slot, k;
    char id[27];
    if (!room || !room->used) return;
    memcpy(id,room->id,sizeof(id));
    for (slot=0;slot<DIRECTOR_SLOTS_MAX;slot++) {
        DirectorSlot *state=&room->slots[slot];
        free(state->snapshot.data);
        free(state->name_enc);
        free(state->last_enc);
        if (state->log) {
            for (k=0;k<state->log_count;k++)
                free(state->log[(state->log_start+k)%DIRECTOR_LOG_CAP].data);
            free(state->log);
        }
    }
    memset(room,0,sizeof(*room));
    memcpy(room->id,id,sizeof(id));
    room->used=1;
    room->is_lobby=1;
    room->epoch_num=0;
    room->epoch_den=1;
    room->epoch_us=now_us;
    room->epoch_cps=0.5;
    room->running=0;
    room->active_us=now_us;
    room->created_us=now_us;
    room->quantum_num=0;
    room->quantum_den=1;
    room->max_members=default_max_members;
    room->dirty=1;
    /* Ciphertext blobs die with the reset: post-reset history starts clean. */
    director_blob_drop_room(id);
}
/* Public lobbies (§18.4): room ids from --lobby, wiped when the last
   member has left and the room idles past lobby_idle_us (default 5 min).
   The sweep never destroys them, only resets; auth stays open. */
#define DIRECTOR_LOBBIES_MAX 8
#define DIRECTOR_LOBBY_NAME_MAX 32
static char lobby_ids[DIRECTOR_LOBBIES_MAX][27];
static char lobby_names[DIRECTOR_LOBBIES_MAX][DIRECTOR_LOBBY_NAME_MAX+1];
static unsigned n_lobbies=0;
static uint64_t lobby_idle_us=300u*1000000u;
/* Lobby display names are operator config, matched to the same strict
   id grammar clients enforce. Lowercase ASCII so /join <name> works
   without quoting and JSON needs no escaping. */
static int lobby_name_ok(const char *name) {
    size_t i, n;
    if (!name) return 0;
    n=strlen(name);
    if (!n || n>DIRECTOR_LOBBY_NAME_MAX) return 0;
    if (!((name[0]>='a' && name[0]<='z') ||
            (name[0]>='0' && name[0]<='9'))) return 0;
    for (i=1;i<n;i++) {
        char c=name[i];
        if (!((c>='a' && c<='z') || (c>='0' && c<='9') || c=='-'))
            return 0;
    }
    return 1;
}
int director_lobby_add(const char *name, const char *id) {
    uint8_t raw[16];
    size_t outlen=0;
    unsigned i;
    if (!id || strlen(id)!=26) return 0;
    /* Strict base32 so every configured lobby is actually joinable:
       the protocol and the store both require zero trailing pad bits. */
    if (!cp_b32_decode(id,raw,sizeof(raw),&outlen) || outlen!=sizeof(raw))
        return 0;
    sodium_memzero(raw,sizeof(raw));
    if (!lobby_name_ok(name)) return 0;
    for (i=0;i<n_lobbies;i++) {
        if (!strcmp(lobby_ids[i],id))
            return !strcmp(lobby_names[i],name);
        if (!strcmp(lobby_names[i],name)) return 0;
    }
    if (n_lobbies>=DIRECTOR_LOBBIES_MAX) return 0;
    memcpy(lobby_ids[n_lobbies],id,27);
    memcpy(lobby_names[n_lobbies],name,strlen(name)+1);
    n_lobbies++;
    return 1;
}
unsigned director_lobby_count(void) {
    return n_lobbies;
}
const char *director_lobby_name(unsigned i) {
    if (i>=n_lobbies) return NULL;
    return lobby_names[i];
}
const char *director_lobby_room(unsigned i) {
    if (i>=n_lobbies) return NULL;
    return lobby_ids[i];
}
void director_lobby_set_idle(uint64_t idle_us) {
    if (idle_us) lobby_idle_us=idle_us;
}
uint64_t director_lobby_idle_us(void) {
    return lobby_idle_us;
}
int director_room_epoch_allowed(const DirectorRoom *room, uint16_t epoch,
    uint64_t now_us) {
    if (!room) return 0;
    if (epoch==(uint16_t)room->key_epoch) return 1;
    return room->grace_valid && room->grace_epoch+1==
        (uint16_t)room->key_epoch && epoch==room->grace_epoch &&
        now_us<room->grace_until_us;
}
int director_room_is_lobby_id(const char *id) {
    unsigned i;
    if (!id) return 0;
    for (i=0;i<n_lobbies;i++)
        if (!strcmp(lobby_ids[i],id)) return 1;
    return 0;
}
/* Bring the live table in line with the configured lobby set: missing
   lobbies are created fresh, present ones are re-flagged and wiped to a
   clean start, and rooms that stopped being lobbies keep their content
   but lose the flag. Runs once after the store load. */
void director_lobbies_reconcile(uint64_t now_us) {
    unsigned r, i;
    for (i=0;i<n_lobbies;i++) {
        DirectorRoom *room=director_room_find(lobby_ids[i]);
        if (!room) {
            room=director_room_create(lobby_ids[i],NULL,now_us);
            if (!room) {
                fprintf(stderr,"tompouce-director: no room slot for lobby %s\n",
                    lobby_ids[i]);
                continue;
            }
        }
        room->is_lobby=1;
        director_room_reset_lobby(room,now_us);
    }
    for (r=0;r<DIRECTOR_ROOMS_MAX;r++) {
        DirectorRoom *room=director_room_at(r);
        if (room && room->used && room->is_lobby &&
            !director_room_is_lobby_id(room->id))
            room->is_lobby=0;
    }
}
DirectorMember *director_member_add(DirectorRoom *room, const uint8_t *pk,
    int is_owner, uint64_t now_us) {
    unsigned i;
    uint32_t id=1;
    if (!room || !pk) return NULL;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++) {
        unsigned j;
        int clash=0;
        for (j=0;j<DIRECTOR_MEMBERS_MAX;j++)
            if (room->members[j].used && room->members[j].id==id) clash=1;
        if (!clash) break;
        id++;
    }
    if (i>=DIRECTOR_MEMBERS_MAX) return NULL;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (!room->members[i].used) {
            DirectorMember *member=&room->members[i];
            memset(member,0,sizeof(*member));
            member->used=1;
            member->id=id;
            memcpy(member->pk,pk,32);
            member->is_owner=is_owner;
            member->last_seen_us=now_us;
            room->active_us=now_us;
            director_bucket_init(&member->bucket,now_us);
            rl_init(&member->rl,now_us);
            return member;
        }
    return NULL;
}
DirectorMember *director_member_by_pk(DirectorRoom *room,
    const uint8_t *pk) {
    unsigned i;
    if (!room || !pk) return NULL;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used && !memcmp(room->members[i].pk,pk,32))
            return &room->members[i];
    return NULL;
}
DirectorMember *director_member_by_id(DirectorRoom *room, uint32_t id) {
    unsigned i;
    if (!room || !id) return NULL;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used && room->members[i].id==id)
            return &room->members[i];
    return NULL;
}
const char *director_member_role_name(const DirectorMember *m) {
    if (!m) return "editor";
    if (m->is_owner) return "owner";
    return m->is_listener ? "listener" : "editor";
}
void director_member_remove(DirectorRoom *room, DirectorMember *member) {
    if (!room || !member) return;
    free(member->profile);
    memset(member,0,sizeof(*member));
    room->active_us=director_now_us();
}
int director_member_check_resume(const DirectorMember *member,
    const uint8_t token[32], uint64_t now_us) {
    if (!member || !token || !member->used || !member->resume.present)
        return 0;
    if (now_us-member->resume.issued_us>
        (uint64_t)DIRECTOR_RESUME_SECS*1000000u)
        return 0;
    return sodium_memcmp(member->resume.key,token,32)==0;
}
double director_cycle_at(const DirectorRoom *room, uint64_t now_us) {
    double base, delta;
    if (!room || room->epoch_den==0) return 0;
    base=(double)room->epoch_num/(double)room->epoch_den;
    if (now_us<room->epoch_us) return base;
    delta=(double)(now_us-room->epoch_us)*room->epoch_cps/1000000.0;
    return base+delta;
}
void director_activation_at(const DirectorRoom *room, uint64_t now_us,
    uint64_t *num, unsigned *den, uint64_t *act_us) {
    uint64_t lead=250000u, delay=0u, n;
    double cycle, target;
    if (!room || !num || !den || !act_us) return;
    delay=director_room_max_delay_us(room);
    if (delay+350000u>lead) lead=delay+350000u;
    /* Bounded even if every sample is attacker-controlled: a late member
       activates at the next window (section 8.7), nobody stalls the room. */
    if (lead>1000000u) lead=1000000u;
    cycle=director_cycle_at(room,now_us+lead);
    target=ceil(cycle*64.0-1e-9);
    if (target<0) target=0;
    n=(uint64_t)target;
    *num=n;
    *den=64;
    if (room->epoch_cps>0 && room->epoch_den>0) {
        double base=(double)room->epoch_num/(double)room->epoch_den;
        double seconds=(target/64.0-base)/room->epoch_cps;
        if (seconds<0) seconds=0;
        *act_us=room->epoch_us+(uint64_t)(seconds*1000000.0);
    } else {
        *act_us=now_us+lead;
    }
}
void director_member_note_rtt(DirectorMember *member, uint64_t rtt_us) {
    unsigned i, at;
    uint64_t best=0;
    int have=0;
    if (!member || !member->used) return;
    /* Over-5 s implications are clock garbage (a lying or broken clock),
       not network delay: they must not move the room's lead. */
    if (rtt_us>DIRECTOR_RTT_GARBAGE_US) return;
    if (member->drtt_n<DIRECTOR_RTT_RING) {
        at=(member->drtt_start+member->drtt_n)%DIRECTOR_RTT_RING;
        member->drtt_n++;
    } else {
        at=member->drtt_start;
        member->drtt_start=(member->drtt_start+1)%DIRECTOR_RTT_RING;
    }
    member->drtt_ring[at]=rtt_us;
    for (i=0;i<member->drtt_n;i++) {
        uint64_t sample=member->drtt_ring[(member->drtt_start+i)%
            DIRECTOR_RTT_RING];
        if (!have || sample<best) {
            best=sample;
            have=1;
        }
    }
    if (have) {
        uint64_t delay=best/2;
        if (delay>DIRECTOR_DELAY_CAP_US) delay=DIRECTOR_DELAY_CAP_US;
        member->delay_us=delay;
        member->has_delay=1;
    }
}
uint64_t director_room_max_delay_us(const DirectorRoom *room) {
    uint64_t delay=0;
    unsigned i;
    if (!room) return 0;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used && room->members[i].has_delay &&
            room->members[i].delay_us>delay)
            delay=room->members[i].delay_us;
    return delay;
}
int director_room_has_delay(const DirectorRoom *room) {
    unsigned i;
    if (!room) return 0;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used && room->members[i].has_delay)
            return 1;
    return 0;
}
int director_store_frame(DirectorRoom *room, unsigned slot, uint32_t member,
    uint32_t seq, uint16_t epoch, uint8_t kind, uint8_t flags,
    const uint8_t *payload, size_t len, int is_snapshot) {
    DirectorSlot *state;
    DirectorStored *entry;
    uint8_t *copy;
    if (!room || slot>=DIRECTOR_SLOTS_MAX || !payload) return 0;
    if (len>1024u*1024u) return 0;
    if ((is_snapshot && kind!=3) || (!is_snapshot && kind!=1 && kind!=4))
        return 0;
    /* Log/snapshot attribution must be a real member with a nonzero
       sequence: member 0, out-of-range ids and seq 0 can never be
       acknowledged in upto, so storing them would poison compaction. */
    if (!member || member>DIRECTOR_MEMBERS_MAX || !seq) return 0;
    state=&room->slots[slot];
    if (is_snapshot) {
        copy=malloc(len?len:1);
        if (!copy) return 0;
        if (len) memcpy(copy,payload,len);
        free(state->snapshot.data);
        state->snapshot.data=copy;
        state->snapshot.len=len;
        state->snapshot.member=member;
        state->snapshot.seq=seq;
        state->snapshot.epoch=epoch;
        state->snapshot.kind=kind;
        state->snapshot.flags=flags;
        state->has_snapshot=1;
        state->used=1;
        if (state->snapshot_req_pending &&
            state->snapshot_req_member==member &&
            state->snapshot_req_epoch==epoch)
            state->snapshot_req_fresh=1;
        return 1;
    }
    if (state->log_count>=DIRECTOR_LOG_CAP) return -1;
    if (state->next_log_serial==UINT64_MAX) return -1;
    copy=malloc(len?len:1);
    if (!copy) return 0;
    if (len) memcpy(copy,payload,len);
    if (!state->log) {
        state->log=calloc(DIRECTOR_LOG_CAP,sizeof(*state->log));
        if (!state->log) {
            free(copy);
            return 0;
        }
    }
    entry=&state->log[(state->log_start+state->log_count)%DIRECTOR_LOG_CAP];
    entry->data=copy;
    entry->len=len;
    entry->member=member;
    entry->seq=seq;
    entry->epoch=epoch;
    entry->kind=kind;
    entry->flags=flags;
    entry->serial=++state->next_log_serial;
    state->log_count++;
    state->used=1;
    return 1;
}
int director_store_needs_snapshot(const DirectorRoom *room, unsigned slot) {
    if (!room || slot>=DIRECTOR_SLOTS_MAX) return 0;
    return room->slots[slot].snapshot_rekey ||
        room->slots[slot].log_count>DIRECTOR_LOG_CAP/2;
}
int director_store_begin_snapshot(DirectorRoom *room, unsigned slot,
    uint32_t member, const uint8_t pk[32], uint16_t epoch, uint64_t now_us) {
    DirectorSlot *state;
    unsigned i;
    if (!room || !pk || slot>=DIRECTOR_SLOTS_MAX || !member ||
        member>DIRECTOR_MEMBERS_MAX) return 0;
    state=&room->slots[slot];
    if (state->snapshot_req_pending || !director_store_needs_snapshot(room,
            slot)) return 0;
    memset(state->snapshot_req_upto,0,sizeof(state->snapshot_req_upto));
    for (i=0;i<state->log_count;i++) {
        const DirectorStored *entry=&state->log[(state->log_start+i)%
            DIRECTOR_LOG_CAP];
        if (entry->member>0 && entry->member<=DIRECTOR_MEMBERS_MAX &&
            entry->seq>state->snapshot_req_upto[entry->member])
            state->snapshot_req_upto[entry->member]=entry->seq;
    }
    state->snapshot_req_pending=1;
    state->snapshot_req_member=member;
    memcpy(state->snapshot_req_pk,pk,32);
    state->snapshot_req_epoch=epoch;
    state->snapshot_req_us=now_us;
    state->snapshot_req_cutoff=state->next_log_serial;
    state->snapshot_req_fresh=0;
    return 1;
}
int director_store_finish_snapshot(DirectorRoom *room, unsigned slot,
    uint32_t member, const uint8_t pk[32], uint16_t epoch) {
    DirectorSlot *state;
    DirectorStored *survivors;
    unsigned i, count=0, old_count;
    if (!room || !pk || slot>=DIRECTOR_SLOTS_MAX) return 0;
    state=&room->slots[slot];
    if (!state->snapshot_req_pending || state->snapshot_req_member!=member ||
        state->snapshot_req_epoch!=epoch ||
        memcmp(state->snapshot_req_pk,pk,32) || !state->snapshot_req_fresh ||
        !state->has_snapshot || state->snapshot.kind!=3 ||
        state->snapshot.member!=member || state->snapshot.epoch!=epoch)
        return 0;
    survivors=malloc(DIRECTOR_LOG_CAP*sizeof(*survivors));
    if (!survivors) return 0;
    old_count=state->log_count;
    for (i=0;i<old_count;i++) {
        DirectorStored *entry=&state->log[(state->log_start+i)%
            DIRECTOR_LOG_CAP];
        int covered=entry->serial<=state->snapshot_req_cutoff &&
            entry->member>0 && entry->member<=DIRECTOR_MEMBERS_MAX &&
            entry->seq && entry->seq<=state->snapshot_req_upto[entry->
            member];
        if (covered) free(entry->data);
        else survivors[count++]=*entry;
    }
    free(state->log);
    state->log=survivors;
    state->log_start=0;
    state->log_count=count;
    state->snapshot_req_pending=0;
    state->snapshot_req_member=0;
    state->snapshot_req_tried=0;
    state->snapshot_req_fresh=0;
    memset(state->snapshot_req_pk,0,sizeof(state->snapshot_req_pk));
    state->snapshot_rekey=0;
    room->dirty=1;
    return 1;
}
void director_bucket_init(DirectorBucket *bucket, uint64_t now_us) {
    if (!bucket) return;
    bucket->ctrl_tokens=256.0;
    bucket->bin_tokens=8192.0;
    bucket->bucket_us=now_us;
}
int director_bucket_consume(DirectorBucket *bucket, int binary,
    uint64_t now_us) {
    double *tokens, rate, burst, elapsed;
    if (!bucket) return 0;
    if (binary) {
        tokens=&bucket->bin_tokens;
        rate=4096.0;
        burst=8192.0;
    } else {
        tokens=&bucket->ctrl_tokens;
        rate=128.0;
        burst=256.0;
    }
    if (now_us>bucket->bucket_us) {
        elapsed=(double)(now_us-bucket->bucket_us)/1000000.0;
        *tokens+=elapsed*rate;
        if (*tokens>burst) *tokens=burst;
        bucket->bucket_us=now_us;
    }
    if (*tokens<1.0) return 0;
    *tokens-=1.0;
    return 1;
}
unsigned director_strike(DirectorRoom *room, DirectorMember *member,
    uint64_t now_us) {
    (void)room;
    if (!member) return 0;
    if (now_us-member->strike_window_us>10000000u) {
        member->strikes=0;
        member->strike_window_us=now_us;
    }
    member->strikes++;
    return member->strikes;
}
