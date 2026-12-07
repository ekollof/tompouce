#ifndef DIRECTOR_ROOM_H
#define DIRECTOR_ROOM_H
#include "rate_limits.h"
#include "collab_crypto.h"
#include <stddef.h>
#include <stdint.h>
/* Single-room-first director state (docs/multiplayer.md section 6.3).
   Phase 1 scope: fixed room/slot/member caps, opaque per-slot sealed
   snapshot plus capped update log, room clock epochs, no ACLs yet (every
   joined member edits every slot; roles arrive with Phase 2 invites).
   No I/O here; the server loop in main.c owns sockets and timers. */
#define DIRECTOR_ROOMS_MAX 512
#define DIRECTOR_MEMBERS_MAX 16
#define DIRECTOR_SLOTS_MAX 16
/* Public-instance cap per /24 or /56 source. Counted live, so deleting
   or expiring a room releases its slot. */
#define DIRECTOR_ROOMS_PER_PREFIX_MAX 20
/* Owner networks remembered for prefix-ban exemptions. */
#define DIRECTOR_OWNER_PREFIXES_MAX 4
/* Reap memberless rooms after this long without a connection (section
   18.4 room_idle_days). Until the config system lands this is fixed. */
#define DIRECTOR_ROOM_IDLE_US ((uint64_t)1209600*1000000u)
#define DIRECTOR_LOG_CAP 256
#define DIRECTOR_RESUME_SECS 600
typedef struct {
    double ctrl_tokens;
    double bin_tokens;
    uint64_t bucket_us;
} DirectorBucket;
void director_bucket_init(DirectorBucket *bucket, uint64_t now_us);
typedef struct {
    uint8_t key[32];
    int present;
    uint64_t issued_us;
} DirectorResume;
typedef struct {
    int used;
    uint32_t id;
    uint8_t pk[32];
    int is_owner;
    int is_listener; /* role 2: may read, never write */
    char *profile;
    /* Verified invite certificate (owner has none; preshared members
       have none). Re-emitted in joined/member_joined for peer checks. */
    char cert_id[27];
    uint8_t cert_ipk[32];
    int cert_role;
    uint16_t cert_epoch;
    uint64_t cert_expires;
    uint32_t cert_max_uses;
    uint8_t cert_osig[64];
    uint8_t cert_msig[64];
    int has_cert;
    uint64_t delay_us;
    int has_delay;
    /* Director-measured round trips, all in the director's own timebase
       (§8.2 Phase 3): ring of the last 32 ping_req/pong_req samples. The
       delay is the ring minimum halved, so one slow sample cannot lodge;
       samples implying over 5 s are clock garbage, not network delay. */
    uint64_t drtt_ring[32];
    unsigned drtt_start;
    unsigned drtt_n;
    /* Next director ping_req for this member (2 s cadence, swept). */
    uint64_t ping_req_next_us;
    uint64_t last_seen_us;
    /* Normalized source prefix of the last authenticated connection.
       Runtime-only; copied into a ban record if the owner bans this key. */
    uint8_t peer_prefix[16];
    int has_peer_prefix;
    DirectorResume resume;
    /* Malformed-frame strikes for the 1008 policy. */
    unsigned strikes;
    uint64_t strike_window_us;
    /* Token buckets refilled per second (see director_bucket_consume). */
    DirectorBucket bucket;
    /* Per-message-kind rate limits (§13.6). */
    RateState rl;
} DirectorMember;
typedef struct {
    uint8_t *data;
    size_t len;
    uint32_t member;
    uint32_t seq;
    uint16_t epoch;
    uint8_t kind;
    /* Frame flags (only CP_BIN_FLAG_PLAINTEXT exists today). Sealed
       rooms always store 0; lobbies store 1 so replays and late joins
       decode the same way live relays do. */
    uint8_t flags;
    /* Runtime-only arrival order. Persistence reload assigns fresh order;
       snapshot requests never survive a director restart. */
    uint64_t serial;
} DirectorStored;
typedef struct {
    int used;
    DirectorStored snapshot;
    int has_snapshot;
    DirectorStored *log;
    unsigned log_start;
    unsigned log_count;
    uint64_t next_log_serial;
    int snapshot_req_pending;
    uint32_t snapshot_req_member;
    uint8_t snapshot_req_pk[32];
    uint16_t snapshot_req_epoch;
    uint64_t snapshot_req_us;
    uint64_t snapshot_req_cutoff;
    uint32_t snapshot_req_upto[DIRECTOR_MEMBERS_MAX+1];
    uint32_t snapshot_req_tried;
    int snapshot_req_fresh;
    int snapshot_rekey;
    uint64_t resync_req_us;
    uint32_t resync_req_member;
    uint32_t resync_req_recipient;
    uint32_t resync_req_tried;
    int resync_req_pending;
    /* Sealed slot name as sent, owner member id, room-wide mute. */
    char *name_enc;
    uint32_t owner;
    int muted;
    /* Per-slot write ACL (§13.5, §7): member ids shared into this slot.
       The slot owner and the room owner always write; slot 0 is shared
       with every editor. Empty by default except creator on create. */
    uint32_t acl[16];
    unsigned acl_n;
    /* Latest eval record for late joiners (sealed body, verbatim). */
    char *last_enc;
    uint64_t last_seq;
    uint32_t last_author;
    uint64_t last_num;
    unsigned last_den;
    int has_last;
} DirectorSlot;
/* Owner-managed invites (§14.2): the director verifies osig at create
   time and both osig and msig at redeem time. isk never reaches it. */
#define DIRECTOR_INVITES_MAX 64
typedef struct {
    int used;
    char id[27]; /* base32 invite id */
    uint8_t ipk[32];
    int role; /* 1 editor, 2 listener */
    uint16_t epoch;
    uint64_t expires;
    uint32_t max_uses;
    uint32_t uses;
    int revoked;
    uint8_t osig[64];
} DirectorInvite;
typedef struct {
    int used;
    uint16_t epoch;
    size_t n;
    CcrRekeyEntry entries[DIRECTOR_MEMBERS_MAX];
    uint8_t osig[64];
} DirectorPendingRekey;
typedef struct {
    int used;
    char id[27];
    uint8_t opk[32];
    int has_opk;
    uint64_t eval_seq;
    /* Key epoch: bumped only by key rotation. Frames sealed under an older
       epoch are stale. Never moves on transport or tempo changes. */
    uint64_t key_epoch;
    /* Accepted previous epoch after a rotation (§14.6 grace). Zero when no
       grace is active; until is server monotonic microseconds. */
    uint16_t grace_epoch;
    int grace_valid;
    uint64_t grace_until_us;
    /* Clock sequence: bumped by transport and tempo epochs. Advertised as
       clock.seq so clients can order epoch broadcasts. */
    uint64_t clock_seq;
    /* Clock epoch: cycle c_e at server time t_us with tempo cps. */
    uint64_t epoch_num;
    unsigned epoch_den;
    uint64_t epoch_us;
    double epoch_cps;
    int running;
    /* Scheduled tempo change not yet active. */
    int has_next;
    uint64_t next_num;
    unsigned next_den;
    uint64_t next_us;
    double next_cps;
    DirectorMember members[DIRECTOR_MEMBERS_MAX];
    DirectorSlot slots[DIRECTOR_SLOTS_MAX];
    /* Public lobby (§18.4): always live, open auth, plaintext, wiped when
       the last member has left and the room idles past the lobby timeout.
       Set at startup from --lobby ids (and persisted); never destroyed by
       the memberless-room sweep, only reset. */
    int is_lobby;
    /* Creator source prefix (/24 IPv4 or /56 IPv6), persisted so restart
       and reload cannot bypass the active-room cap. Lobbies and rooms
       created before this field existed have has_creator=0. */
    uint8_t creator_prefix[16];
    int has_creator;
    DirectorInvite invites[DIRECTOR_INVITES_MAX];
    DirectorPendingRekey pending_rekey;
    /* Banned or kicked member keys for this room (§14.6). Bounded and
       persisted in the room store; until 0 is a permanent ban, otherwise
       the kick expires at that key epoch. */
    uint8_t banned_pk[DIRECTOR_MEMBERS_MAX][CCR_PK_BYTES];
    uint16_t banned_until[DIRECTOR_MEMBERS_MAX]; /* 0 is a ban, otherwise rekey */
    /* Permanent bans also record the target's normalized source prefix
       (/24 IPv4, /56 IPv6) when known. Prefix bans are never standalone:
       entry i always has a pk. New keys from that prefix are refused, but
       the owner key, existing members and the owner's own prefixes are
       exempt (see director_room_admit). */
    uint8_t banned_prefix[DIRECTOR_MEMBERS_MAX][16];
    uint8_t has_banned_prefix[DIRECTOR_MEMBERS_MAX];
    unsigned banned_n;
    /* Last few prefixes the owner authenticated from. A prefix ban must
       not shut out the owner's second client on the same network, so any
       new key from an owner-used prefix stays admissible. Persisted with
       the room; bounded FIFO keeps the most recent entries. */
    uint8_t owner_prefixes[DIRECTOR_OWNER_PREFIXES_MAX][16];
    unsigned owner_prefix_n;
    uint64_t created_us;
    /* Room policy (room_update, owner only). Quantum [0,1] means live. */
    uint64_t quantum_num;
    unsigned quantum_den;
    int locked;
    unsigned max_members;
    int solos_off;
    /* Owner-managed tempo holder grants (Q2): tempo_req is accepted from
       the owner and from members whose pk is listed here. An empty grant
       (sent with an empty member list) revokes everyone at once. */
    uint8_t tempo_grant_pks[16][32];
    int tempo_grant_n;
    /* Last time the room had at least one member (creation counts as
       activity). Memberless rooms older than this are reaped. */
    uint64_t active_us;
    /* Opaque-store persistence (§10, --state-dir): set when in-memory
       state changed since the last disk write; save_err rate-limits the
       failure warning until a write succeeds. */
    int dirty;
    int save_err;
} DirectorRoom;
/* Monotonic server time in microseconds. */
uint64_t director_now_us(void);
/* Find a room by id (validated 26-char name) or an empty slot. */
DirectorRoom *director_room_find(const char *id);
void director_room_set_max_rooms(unsigned max);
unsigned director_room_max_rooms(void);
void director_room_set_idle_us(uint64_t idle_us);
uint64_t director_room_idle_us(void);
void director_room_set_default_members(unsigned max);
unsigned director_room_default_members(void);
unsigned director_room_member_limit(const DirectorRoom *room);
void director_room_set_invite_limit(unsigned max);
unsigned director_room_invite_limit(void);
unsigned director_room_invite_count(const DirectorRoom *room);
int director_room_invite_available(const DirectorRoom *room);
DirectorRoom *director_room_claim(const char *id);
/* Table access for resume scans and sweeps. */
DirectorRoom *director_room_at(unsigned index);
/* Count live, non-lobby rooms created by this normalized source prefix. */
unsigned director_room_count_prefix(const uint8_t prefix[16]);
/* Create on first owner auth: records opk, starts epoch c=0 stopped. */
DirectorRoom *director_room_create(const char *id, const uint8_t *opk,
    uint64_t now_us);
void director_room_destroy(DirectorRoom *room);
/* True when a used room has no members and has been memberless longer
   than DIRECTOR_ROOM_IDLE_US: its slot can be destroyed and reused. */
int director_room_expired(const DirectorRoom *room, uint64_t now_us);
int director_lobby_idle_due(const DirectorRoom *room, uint64_t now_us,
    uint64_t idle_us);
void director_room_reset_lobby(DirectorRoom *room, uint64_t now_us);
#define DIRECTOR_LOBBIES_MAX 8
#define DIRECTOR_LOBBY_NAME_MAX 32
int director_lobby_add(const char *name, const char *id);
void director_lobby_set_idle(uint64_t idle_us);
uint64_t director_lobby_idle_us(void);
unsigned director_lobby_count(void);
const char *director_lobby_name(unsigned i);
const char *director_lobby_room(unsigned i);
int director_room_epoch_allowed(const DirectorRoom *room, uint16_t epoch,
    uint64_t now_us);
int director_room_is_lobby_id(const char *id);
void director_lobbies_reconcile(uint64_t now_us);
/* Member slots: 0..members-1, stable while used. */
DirectorMember *director_member_add(DirectorRoom *room, const uint8_t *pk,
    int is_owner, uint64_t now_us);
DirectorMember *director_member_by_pk(DirectorRoom *room, const uint8_t *pk);
DirectorMember *director_member_by_id(DirectorRoom *room, uint32_t id);
/* Admission against the persisted removal list. A permanent ban entry
   carries both the member key and, when known, its source prefix. A
   matching prefix refuses new keys only: the owner key, existing members
   and prefixes the owner has authenticated from are exempt. Kicks expire
   by key epoch and never contribute a prefix. `prefix` may be NULL when
   the peer address was unavailable. */
int director_room_banned(const DirectorRoom *room, const uint8_t pk[32]);
int director_room_admit(const DirectorRoom *room, const uint8_t pk[32],
    const uint8_t prefix[16]);
/* Record an owner source prefix (deduped, bounded FIFO) and mark the room
   dirty when it changes. */
void director_room_note_owner_prefix(DirectorRoom *room,
    const uint8_t prefix[16]);
/* Role label for rosters and diagnostics: owner, listener or editor. */
const char *director_member_role_name(const DirectorMember *m);
void director_member_remove(DirectorRoom *room, DirectorMember *member);
/* Resume-token bearer check for the blob HTTP endpoint (§11.2). Returns
   nonzero when the member holds the token live. Read-only: unlike WS
   auth it never consumes the token, so WS resume keeps working. */
int director_member_check_resume(const DirectorMember *member,
    const uint8_t token[32], uint64_t now_us);
/* Room cycle c(t) under the current epoch. */
double director_cycle_at(const DirectorRoom *room, uint64_t now_us);
/* Activation instant for an eval/tempo: ceil64(c(now+lead)) with
   lead = max(250 ms, max member delay + 350 ms), capped at 1 s. */
void director_activation_at(const DirectorRoom *room, uint64_t now_us,
    uint64_t *num, unsigned *den, uint64_t *act_us);
/* Director-measured round trip for a member (ping_req d0 echoed in
   pong_req, both stamped on the director clock). Implications over 5 s
   are discarded as clock garbage; otherwise the sample joins the
   last-32 ring and the delay becomes the ring minimum halved, capped
   at 650 ms. A lying clock can only make the room wait, never desync
   it: the activation lead itself stays capped at 1 s. */
#define DIRECTOR_RTT_RING 32
#define DIRECTOR_RTT_GARBAGE_US 5000000u
#define DIRECTOR_DELAY_CAP_US 650000u
void director_member_note_rtt(DirectorMember *member, uint64_t rtt_us);
/* Maximum one-way member delay over the room (0 when unmeasured). The
   clock broadcast reports it as max_delay_ms; every client then
   computes the same activation lead without a per-member channel. */
uint64_t director_room_max_delay_us(const DirectorRoom *room);
int director_room_has_delay(const DirectorRoom *room);
/* Opaque store: replace snapshot (kind 3) or append to the log. Returns
   1 on success, 0 on invalid input/allocation failure, -1 when the log is
   at its hard cap. Only kinds 1/4 enter the log. */
int director_store_frame(DirectorRoom *room, unsigned slot, uint32_t member,
    uint32_t seq, uint16_t epoch, uint8_t kind, uint8_t flags,
    const uint8_t *payload, size_t len, int is_snapshot);
int director_store_needs_snapshot(const DirectorRoom *room, unsigned slot);
int director_store_begin_snapshot(DirectorRoom *room, unsigned slot,
    uint32_t member, const uint8_t pk[32], uint16_t epoch, uint64_t now_us);
/* Call after installing the responder's snapshot. Matching target, key
   epoch and frozen arrival cutoff are required before any truncation. */
int director_store_finish_snapshot(DirectorRoom *room, unsigned slot,
    uint32_t member, const uint8_t pk[32], uint16_t epoch);
/* Token buckets: 1 control and 64 binary tokens per second, burst 256
   control / 8192 binary. Callers pass the member bucket when authed, the
   session bucket before that. */
void director_bucket_init(DirectorBucket *bucket, uint64_t now_us);
int director_bucket_consume(DirectorBucket *bucket, int binary,
    uint64_t now_us);
/* Strike accounting for the 1008 policy: returns strikes in the window. */
unsigned director_strike(DirectorRoom *room, DirectorMember *member,
    uint64_t now_us);
#endif
