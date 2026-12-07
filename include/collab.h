#ifndef COLLAB_H
#define COLLAB_H
#include <stddef.h>
#include <stdint.h>
#include "collab_lan.h"
#include "collab_link.h"
#include "collab_samples.h"
/* Previous-epoch frame acceptance during the 30 s post-rekey grace.
   Pure so the timing boundary is unit-testable without sleeping. */
static inline int collab_old_frame_allowed(int valid, uint16_t old_epoch,
    uint16_t current_epoch, double until, uint16_t frame_epoch, double now) {
    if (frame_epoch==current_epoch) return 1;
    return valid && frame_epoch==old_epoch && now<until;
}
/* Collab session (docs/multiplayer.md sections 6, 10, 12, 13, 18).
   Phase 0: lifecycle skeleton, transport handshake (hello/welcome) and the
   local nickname. No scheduler, compile or UI integration yet: with no room
   joined the engine behaves exactly as without collab. */
typedef enum {
    COLLAB_IDLE=0,
    COLLAB_CONNECTING,
    COLLAB_CONNECTED,
    COLLAB_BACKOFF,
    COLLAB_FAILED
} CollabState;
typedef struct {
    char url[512];
    char nick_override[64];
    /* Optional TLS trust/material for wss://. ca_file adds a private CA to
       libcurl's normal trust store; peer and hostname verification stay on.
       client_cert/client_key are only needed for an mTLS director. */
    char ca_file[512];
    char client_cert[512];
    char client_key[512];
} CollabConfig;
const char *collab_state_string(CollabState state);
CollabState collab_state(void);
/* Opens the transport and exchanges hello/welcome. Returns nonzero on
   success (state CONNECTED); on failure fills err and enters FAILED. */
int collab_connect(const CollabConfig *cfg, char *err, size_t errlen);
void collab_disconnect(void);
/* Nickname (D14, sections 12.1, 13.5, 18.3): one value per user, stored in
   collab.json, reused in every room. Empty override means stored/generated. */
int collab_nick_get(char *buf, size_t cap);
int collab_nick_set(const char *name, char *err, size_t errlen);
/* Validation only (no persistence): 0 when name is acceptable. */
int collab_nick_check(const char *name, char *err, size_t errlen);
/* Capability gates (section 13.2), checked on the generator before
   preparation. Slot 0 is local and never gated. Remote slots are denied
   by default; per-room consent allowlists arrive with rooms (Phase 2).
   The test hook forces remote slots open; production never calls it. */
typedef enum {
    COLLAB_CAP_OSC=0,
    COLLAB_CAP_MIDI_OUT=1,
    /* Exact target: an LV2 URI, or a managed Carla project file name. */
    COLLAB_CAP_LV2=2,
    /* Exact hostname from samples() after URL resolution. */
    COLLAB_CAP_SAMPLES=3,
    /* No user-supplied target; stored as "csound". */
    COLLAB_CAP_CSOUND=4,
    /* Per-user display choice; stored as "render". */
    COLLAB_CAP_HYDRA=5,
    /* Exact sound name; permits import into the user's sound library. */
    COLLAB_CAP_SHARED_SOUND=6
} CollabCap;
/* Ephemeral remote cursor/selection state published over the kind=2
   awareness doc. Offsets are bytes in the focused slot's source. */
typedef struct {
    uint32_t member;
    int slot;
    int color_idx; /* -1 when the director did not assign one */
    uint32_t cursor;
    uint32_t anchor;
} CollabRemoteCursor;
/* LAN scan room metadata. `room` is empty for a private room; joining one
   needs the invite material, never a bare room id from the scan. */
typedef struct {
    char label[64];
    char room[27];
    int public_room;
    int invite;
    unsigned members;
    unsigned max_members;
} CollabLanRoom;
#ifdef HAVE_COLLAB
int collab_capability_allowed(uint16_t slot, CollabCap cap,
    const char *target);
void collab_capability_set_test(int allow_remote);
/* Consent allowlist (section 13.2, 18.3): per capability and exact target,
   scoped to a room tag, persisted in collab.json under "allow". A NULL
   target never matches (call sites must pass the real target). Returns
   nonzero on success. */
int collab_allow(CollabCap cap, const char *room, const char *target);
int collab_deny(CollabCap cap, const char *room, const char *target);
/* Ask for consent when remote code first reaches a denied capability.
   Non-blocking and safe from generator/worker threads; the TUI polls the
   pending request and asks the user. Returns 1 when a new request was
   queued. Denied targets are not re-asked in this process. */
int collab_consent_request(CollabCap cap, const char *target);
int collab_consent_pending_get(CollabCap *cap, char *room, size_t roomcap,
    char *target, size_t targetcap);
void collab_consent_pending_clear(void);
/* Re-reads collab.json into the in-memory allowlist (persistence check). */
void collab_consent_reload(void);
/* Current room URL (connected URL, else ""). */
const char *collab_room_tag(void);
/* Consent scope: director URL plus the joined room id, so a grant for one
   room never carries into another room on the same director. Returns 0
   (and an empty buffer) when the room id is not known. Legacy URL-only
   grants intentionally do not match. */
int collab_consent_room(char *buf, size_t cap);
/* 1 when any loaded room slot is remote. samples() consent applies only
   then; no room, or an all-local room, keeps the ordinary fetch path. */
int collab_remote_code(void);
/* Hydra text for music_get_code. Returns 1 whenever a room is loaded,
   including a filter that copies nothing, so the caller must not fall
   back to current_code. Joins included slot bodies with newlines and
   truncates to cap. While any slot is remote and hydra is not granted,
   remote bodies and slot 0 are omitted. */
int collab_hydra_source(char *out, size_t cap);
/* Exact samples() hostname: lowercase letters, digits, dots and hyphens,
   length 1..253, no leading or trailing dot or hyphen, no "..". Writes
   the normalized host. Rejects ports, paths and wildcards. */
int collab_samples_host(const char *in, char *out, size_t cap);
/* Room owner keypair (section 14.1): load or create rooms/<room>.json
   (0600). The osk never leaves the machine; only opk is registered. */
int collab_owner_keypair(const char *room_id, uint8_t osk[64],
    uint8_t opk[32], char *err, size_t errlen);
/* Hap authorship (M1 namespaced ids "N/..." or bare "N"): leading slot
   number, or 0 when absent/malformed. */
int collab_slot_from_id(const char *id);
/* Room composite (sections 9.4, 10.3): per-slot last-evaluated bodies in
   ascending slot order. Remote bodies compile under the remote profile
   whenever any slot is remote (including shared slot 0); all-local rooms
   keep the local profile. A failing slot falls back to its last good body
   with one recompile so one typo never silences the room; when every
   slot fails the previous program keeps playing. On success the composite
   is staged at at_cycle (must be finite) with eval_seq for the shared
   activation path. Not a transport action: callers feed it decrypted eval
   bodies. Returns nonzero when a program was staged. */
void collab_room_reset(void);
/* Slot ids are room slots, 0..CP_SLOTS_MAX-1. Bodies are the exact
   evaluated text (NUL-terminated, bodylen must match strlen). */
int collab_room_set_slot(int slot, const char *body, size_t bodylen,
    int remote);
const char *collab_room_slot_error(int slot);
/* 1 while a deadline-quarantined slot is waiting for a fresh peer
   snapshot; the F9 roster and status line show the resyncing state. */
int collab_slot_resyncing(int slot);
int collab_resyncing(void);
int collab_doc_take_reload(int slot);
int collab_room_apply(double at_cycle, unsigned eval_seq, char *err,
    size_t errlen);
/* Slot roster (M3): owner member id or -1 when unknown, room-wide mute,
   verified name or NULL, last evaluated body or NULL. */
void collab_room_note_author(int slot, uint32_t author);
int collab_slot_owner(int slot);
int collab_slot_muted(int slot);
const char *collab_slot_name(int slot);
const char *collab_room_slot_body(int slot);
/* Room session: auth/join/eval flow (M2, sections 7.3, 10.3, 14.5).
   Requires a connected transport. Keys live only in memory; the room key
   never leaves the client. All control records are sealed; the director
   only sees routing fields. */
int collab_join_room(const char *room_id, const uint8_t room_key[32],
    int as_owner, char *err, size_t errlen);
int collab_joined(void);
int collab_synced(void);
/* Membership generation for the scheduler: bumped whenever room
   membership starts or ends, so room-clock alignment and re-anchor
   stats stay scoped to the current membership. */
unsigned collab_membership_gen(void);
/* Public-lobby state: set when joined.room advertises lobby:true (plaintext
   transport, no room key). The name is the director's, for join banners. */
int collab_is_lobby(void);
const char *collab_lobby_name(void);
/* Reconnect after a transport drop (§10.4) using the remembered session:
   resume with the rotated token, falling back to the original admission
   when the token is dead. Replays and the last-eval compare run through
   the normal join path. Cleared by explicit leave; returns nonzero on a
   joined session. */
int collab_reconnect(char *err, size_t errlen);
/* Sends an eval for slot with the author's per-slot seq. The director
   assigns eval_seq/at_cycle and broadcasts; the sender applies its own
   broadcast like everyone else. */
int collab_eval_send(int slot, const char *body, char *err, size_t errlen);
/* Shared room slider (§9.4): sends {site,value,at_cycle} for slot.
   The sender queues the verified relay along with the other receivers.
   Returns nonzero when sent. */
int collab_slider_send(int slot, int site, double value, char *err,
    size_t errlen);
/* Foreground editor consumes its verified relay after each poll. */
int collab_slider_take_local(int *slot, int *site, double *value);
/* Shared-document typing sync (§9): stages a local edit in the slot's
   Y.Doc (byte offsets into UTF-8 text) and, when connected, broadcasts it
   as a sealed kind=1 frame. Returns nonzero when the local edit is
   accepted, including while offline or when the send fails; the next
   resync carries unsent state as kind=4. Requires current write access,
   or access remembered from the last joined session while offline.
   No-ops (empty edits) succeed without sending. */
int collab_submit_edit(int slot, size_t a_byte, size_t b_byte,
    const char *text_utf8, char *err, size_t errlen);
/* Remote-edit outbox for the UI: pops a JSON array of pending delta batches
   for slot ([[{"retain":n},{"insert":"s"},{"delete":n},...],...], byte offsets,
   malloc'd) or returns 0 leaving *json_out NULL when there is nothing new. */
int collab_doc_deltas(int slot, char **json_out);
/* Whole current doc text for slot (malloc'd UTF-8, "" when unknown).
   NULL on bad slot or allocation failure. */
char *collab_doc_text(int slot);
/* Local-origin Yjs undo/redo for a writable slot. Returns 0 when there is no
   local step to undo/redo; sends the resulting update as kind=1 when online. */
int collab_doc_undo(int slot, char *err, size_t errlen);
int collab_doc_redo(int slot, char *err, size_t errlen);
/* Room-wide ephemeral presence. State is a bounded JSON object with
   nick/name, color, slot and anchor/head (or cursor), or "null" to clear.
   Updates coalesce offline and are re-announced after reconnect. */
int collab_awareness_set(const char *json_state, char *err, size_t errlen);
char *collab_awareness_states(char *err, size_t errlen);
/* M4 clock sampling (§8.2): explicit ping round, filter state getters.
   Offset/epsilon are microseconds; drift is relative (e.g. 1e-4 = 100 ppm).
   Epsilon is -1 until the first fit; offset/drift read 0 until then. */
int collab_ping_send(void);
int collab_clock_have_fit(void);
/* Drop the offset/drift filter and restart ping sampling (clock
   discontinuity: test skew hook engage/disengage). */
void collab_clock_reset(void);
double collab_clock_offset_us(void);
double collab_clock_epsilon_us(void);
double collab_clock_drift(void);
/* M4 audio mapping (§8.4-8.6): generator feeds one (m, a) pair per
   iteration while joined, m in microseconds and a in microseconds (audio
   seconds times 1e6), so the fit skew rho stays near 1. a(m) predicts
   audio microseconds for monotonic m (NaN until fitted, rho reads 1
   until fitted). a_sch(c) maps a room cycle through S(c)->m(S)->a(m)
   and returns audio seconds minus caller output latency; nonzero only
   when joined with both fits and an epoch. Anchors derive from a_sch;
   each window then corrects (none/slew/re-anchor). L_total stays 0
   until output-latency plumbing lands. */
void collab_clock_audio_sample(uint64_t m, double a_us);
void collab_clock_audio_reset(void);
int collab_have_audio_fit(void);
int collab_audio_trusted(void);
double collab_audio_rho(void);
double collab_audio_time_for(uint64_t m);
int collab_audio_time_for_cycle(double c, double l_total_us, double *a_sch);
int collab_correct_window(double e_ms, int epoch_changed, double *slew_ms);
/* Room-cycle mapping inputs for the generator (§8.5). Cycle-now needs
   both fits and a stored epoch; cps reads the last applied or joined
   tempo. Epoch change tracks clock-seq drift for re-anchor decisions
   (acknowledge after applying). */
int collab_room_cycle_now(double *c);
double collab_room_cps_now(void);
int collab_room_epoch_changed(void);
void collab_room_epoch_ack(void);
/* Announced-but-pending tempo target (§8.5): nonzero while a staged
   epoch awaits its activation cycle. Applying it early swaps in the
   staged epoch once the room cycle reaches c_b; returns 1 on change. */
int collab_room_has_staged(void);
int collab_room_apply_staged(void);
/* Director-measured maximum one-way room delay in ms (§8.7
   max_delay_ms): -1 until the first clock broadcast carries it. Lets
   every client compute the same activation lead. */
double collab_clock_max_delay_ms(void);
/* Manual output-latency trim in ms, persisted per backend in collab.json
   (§8.5 L_user, bounded to ±500). Total output latency in microseconds:
   measured backend latency or the 20 ms default when unknown, plus trim. */
int collab_latency_trim_ms(void);
int collab_latency_set_trim(int ms, char *err, size_t errlen);
void collab_latency_reload(void);
double collab_latency_total_us(void);
/* Status-line clock segment (§12.3): "…" while syncing/unfitted, "⚠"
   past 25 ms epsilon or 200 ppm drift, else "⇄" plus ±epsilon.
   Returns 0 when not joined. */
int collab_clock_status(char *buf, size_t cap);
/* 1 while a joined or resumable room session owns shared documents. */
int collab_session_remembered(void);
/* Editor-facing write check: current ACL while joined, last remembered ACL
   while offline. */
int collab_editor_can_write(int slot);
/* Processes one inbound frame (timeout_ms<0 waits up to the deadline).
   Returns 1 when a frame was processed, 0 on timeout, -1 on fatal error
   (kicked, banned, auth failure: already disconnected). */
int collab_poll(int timeout_ms);
/* Active transport socket for foreground waits (-1 when disconnected).
   Lets the UI idle loop wake the moment a frame arrives instead of
   discovering it on the next tick, which would inflate measured round
   trips by up to the whole idle wait. */
int collab_poll_fd(void);
/* Last applied director eval_seq (0 when none). Advances only on
   successful activation, so a duplicate broadcast is observable by its
   absence. */
uint64_t collab_last_eval_seq(void);
uint32_t collab_self_id(void);
int collab_member_count(void);
/* 1 while a member is present in the live roster (not left or kicked). */
int collab_member_present(uint32_t id);
/* Room at_cycle of the last applied eval (0.0 when none). */
double collab_last_eval_cycle(void);
/* 1 when the stored bank digest for member differs from ours (0 when
   unknown: no warning without evidence). */
int collab_samples_bank_mismatch(uint32_t member);
/* Publish our file-level sample manifest (§11.2): the slot author maps
   each reachable (name, idx) to the URL it loaded and the SHA-256/size
   of the cached file. Sealed as {"v":1,"entries":[...]} type 5 under
   slot 0 and relayed ephemerally as sealed_msg. Copies the entries for
   member_joined re-announce; n==0 publishes (and caches) an empty
   manifest. Returns nonzero on send. */
int collab_samples_publish(const CsManifestEntry *entries, size_t n);
/* Stored per-member file manifest: number of entries, or -1 when no
   record from member has arrived yet. */
int collab_samples_manifest_count(uint32_t member);
/* Copy the stored manifest into out[cap]: returns the entry count, or
   -1 when unknown or when cap is too small. */
int collab_samples_manifest(uint32_t member, CsManifestEntry *out,
    size_t cap);
/* Publish our blob map (§11.2 user sounds): each shared file's SHA-256
   mapped to its director blob id. Sealed as {"v":1,"blobs":[...]} type 5
   under slot 0 and relayed ephemerally as sealed_msg. Copies the entries
   for member_joined re-announce; n==0 publishes (and caches) an empty
   map. Returns nonzero on send. */
int collab_samples_publish_blobs(const CsBlobEntry *entries, size_t n);
/* Seal user-sound bytes under content subkey 3 and upload them to the
   director blob store (self-hosted, opt-in, §11.2 D6) under a random id,
   with the resume token as bearer. Returns 1 with the id on a 200, 0
   when not joined, too large or the request fails. Never logs the digest,
   id or bytes. */
int collab_samples_upload_blob(const uint8_t *data, size_t len,
    const uint8_t sha256[32], char out_id[CS_BLOB_ID_MAX]);
/* User-sound sharing opt-in: imported sound group names the user agreed
   to upload, persisted in collab.json under "sample_share". */
int collab_sample_share(const char *name, int on);
int collab_sample_shared(const char *name);
int collab_sample_share_list(char out[][64], int cap);
/* Stored per-member blob map: number of entries, or -1 when no record
   from member has arrived yet. */
int collab_samples_blobmap_count(uint32_t member);
/* Copy the stored blob map into out[cap]: returns the entry count, or
   -1 when unknown or when cap is too small. */
int collab_samples_blobmap(uint32_t member, CsBlobEntry *out,
    size_t cap);
/* Fetch and decrypt one shared user-sound blob (§11.2): GET
   /v1/blob/<id>?room=… with the resume token as bearer, open the
   subkey-3 AEAD envelope (room/id-bound AD), then verify size and
   SHA-256. Returns 1 with malloc'd plaintext for the caller to free; 0
   on any failure (bad input, no session, transport, auth, caps, crypto,
   hash or size mismatch). Never called from the audio callback. */
int collab_samples_fetch_blob(const char *blob_id,
    const uint8_t sha256[32], uint64_t size,
    uint8_t **data_out, size_t *len_out);
/* Pre-activation prefetch trace (§11.3 acceptance): cumulative entries
   checked, downloads that succeeded, hash/size mismatches seen. */
void collab_samples_prefetch_stats(int *checked, int *fetched,
    int *mismatch);
/* Stored per-entry mismatches: (member, name, idx) entries whose local
   file failed the manifest check. Returns the stored count (0 when
   none); the copy helper fills out[cap] and returns how many it wrote
   (0 when none or when cap<=0). Names are capped at 64 bytes. */
int collab_samples_entry_mismatch_count(void);
int collab_samples_entry_mismatches(uint32_t *members, char names[][64],
    int *idxs, int cap);
/* Unresolved user sounds: (member, name, idx) entries the author's
   manifest names but which are neither local nor fetchable yet. Count
   and bounded copy helper (cap<=0 or all-NULL outputs read 0). */
int collab_samples_missing_count(void);
int collab_samples_missing(uint32_t *members, char names[][64],
    int *idxs, int cap);
/* 1 when any bank-set, mismatch or missing verdict currently warns. */
int collab_samples_any_mismatch(void);
/* Display nick for a member: verified sealed profile, else "member-<id>".
   Returns 1 for a verified nick, 0 for the fallback. */
int collab_member_nick(uint32_t id, char *buf, size_t cap);
int collab_roster_fingerprint(uint32_t id, char out[17]);
/* Certificate role for a member ("owner", "editor" or "listener").
   Returns 1 on a known member, 0 leaving buf as "?" otherwise. */
int collab_member_role(uint32_t id, char *buf, size_t cap);
/* Director-assigned palette index (0..7), or -1 when unknown. */
int collab_member_color(uint32_t id);
/* Ephemeral remote cursor state; returns the number of live remote
   members written (self excluded). */
int collab_remote_cursors(CollabRemoteCursor *out, int cap);
/* User-facing session actions (M2). All require a joined room unless
   noted; they return nonzero on send. */
int collab_send_profile_update(char *err, size_t errlen);
int collab_send_solos_off(int off, char *err, size_t errlen);
int collab_send_tempo(double cps, char *err, size_t errlen);
int collab_send_tempo_grant(const uint32_t *member_ids, size_t n,
    char *err, size_t errlen);
int collab_leave_room(void);
/* Owner-only room deletion (§7). The director closes every member and
   destroys the room; the local session ends. */
int collab_room_delete(char *err, size_t errlen);
/* Slot moderation backing (§7 slot_create/slot_update/slot_delete,
   §13.5). owner_or_zero 0 means self; naming a slot owned by someone
   else is refused locally (names verify against the owner's key).
   share replaces the whole write list (NULL/0 keeps the director
   default of owner alone). */
int collab_slot_create(int slot, const char *name, uint32_t owner_or_zero,
    const uint32_t *share, size_t share_n, char *err, size_t errlen);
int collab_slot_rename(int slot, const char *name, char *err,
    size_t errlen);
int collab_slot_set_muted(int slot, int muted, char *err, size_t errlen);
int collab_slot_share(int slot, const uint32_t *member_ids, size_t n,
    char *err, size_t errlen);
int collab_slot_delete(int slot, char *err, size_t errlen);
/* Room policy (owner only, §7 room_update). Quantum [0,1] means live. */
int collab_room_set_locked(int locked, char *err, size_t errlen);
int collab_room_set_quantum(uint64_t num, unsigned den, char *err,
    size_t errlen);
/* Invites (section 14.2, owner only). Creates a single invite and returns
   the link material: base32 id plus base64 invite secret for out-of-band
   delivery. TTL is clamped to 1s..7d. */
int collab_invite_create(int role, unsigned max_uses, unsigned long ttl_s,
    char out_id[27], char out_isk_b64[88], char *err, size_t errlen);
/* Same, with a generated short join code and passphrase wrapped into the
   invite_create request. The director stores only the ciphertext. */
int collab_invite_create_code(int role, unsigned max_uses,
    unsigned long ttl_s, char out_id[27], char out_isk_b64[88],
    CollabInviteCode *code, char *err, size_t errlen);
/* Build the canonical https invite link for a freshly created invite from
   the live room session (owner key, room key, epoch, host). Returns 0 when
   not joined or on bad id/secret/output; the link contains the secret and
   must never be logged. */
int collab_invite_link(const char *id_b32, const char *isk_b64,
    char *out, size_t cap);
/* Join with an invite instead of the preshared proof. pinned_opk pins the
   room trust root (from the link); NULL falls back to trust-on-first-use
   with the fingerprint logged for out-of-band comparison. */
int collab_join_invite(const char *room_id, const uint8_t room_key[32],
    const char *invite_id, const uint8_t isk[64],
    const uint8_t *pinned_opk, char *err, size_t errlen);
/* Parsed invite/owner-link join: derives wss://host[:port]/v1, connects and
   pins opk. Invites redeem normally; owner links authenticate with the
   supplied seed and persist it to the room's 0600 owner-key file. */
int collab_join_link(const CollabLink *link, const char *nick_override,
    char *err, size_t errlen);
/* Redeem a short join code against a LAN director over plaintext HTTP,
   unwrap it locally and join exactly like an invite link. */
int collab_join_code(const char *host, unsigned port, int plaintext,
    const char *code, const char *passphrase, char *err, size_t errlen);
int collab_resolve_code(const char *host, unsigned port, int plaintext,
    const char *code, const char *passphrase, CollabLink *link,
    char *err, size_t errlen);
/* As collab_join_link with explicit private-CA/mTLS material for wss://. */
int collab_join_link_tls(const CollabLink *link, const char *nick_override,
    const char *ca_file, const char *client_cert, const char *client_key,
    char *err, size_t errlen);
/* join_handler policy from collab.json. An empty allowlist permits any host;
   confirmation may be bypassed only when confirm=false and the exact host is
   allowlisted. */
int collab_join_host_allowed(const char *host);
int collab_join_needs_consent(const char *host);
/* 1 when the member's certificate chain verifies (or the member is the
   pinned owner / proof-admitted with no pinned root to check against). */
int collab_member_verified(uint32_t id);
/* Announced-ACL write re-check (§13.5, §14.5): 1 when author may write
   slot under the current roster state (verified, role, ownership,
   shares; slot 0 is shared). Unknown slots fail open (the director owns
   existence); unknown authors fail closed. */
int collab_author_may_write(uint32_t author, int slot);
/* 1 when the joined self may write slot (for TUI gating and send
   pre-checks). 0 when idle. */
int collab_can_write(int slot);
/* Room id of the joined room ("" when idle). Current key epoch and the
   owner's room-wide solo override (from joined/room_updated). */
const char *collab_room_id(void);
uint16_t collab_key_epoch(void);
/* Owner-only key rotation (§14.6). Generates a fresh room key, seals one
   copy per current member, signs the sorted entries with the owner key
   and broadcasts `rekey`. The local client installs its own envelope
   when the broadcast arrives; pending is true until then. */
int collab_rotate(char *err, size_t errlen);
/* Owner-only member removal (§14.6): signs a kick certificate for the
   target member key and the next key epoch, then asks the director to
   close their session. Ban also refuses that key at future auth. */
int collab_kick(uint32_t member, int ban, char *err, size_t errlen);
int collab_key_rotation_pending(void);
int collab_solos_off(void);
/* Room policy from joined/room_updated (§7): lock gate and musical
   quantum ([0,1] is live). */
int collab_room_locked(void);
int collab_room_quantum(uint64_t *num, unsigned *den);
/* Member and slot roster for status output. Return counts. */
int collab_member_ids(uint32_t *out, int cap);
int collab_room_slots(int *out, int cap);
/* Share list of a slot (announced acl.write, §13.5). Returns the count
   (0 when unshared), -1 for a bad slot. */
int collab_slot_acl(int slot, uint32_t *out, int cap);
/* Consent allowlist for status output: up to cap_n targets into out,
   which is cap_n rows of outcap bytes (use 257+). Returns the count. */
int collab_allow_list(CollabCap cap, const char *room, char *out,
    size_t outcap, int cap_n);
/* Random room id (26 base32 chars) plus a random room key, for
   `/collab host`. Joins as owner. */
int collab_generate_room(char *room_id_out, uint8_t key_out[32]);
int collab_host_room(char *err, size_t errlen);
/* Start an owned local director, connect to it and host a private room.
   The director is stopped on explicit leave or TUI shutdown. */
int collab_host_local(char *err, size_t errlen);
void collab_local_shutdown(void);
int collab_local_active(void);
/* Rename the managed local director's LAN node through its private admin
   socket. No-op (error) when no managed director owns this session. */
int collab_local_node_name(const char *name, char *err, size_t errlen);
/* Fetch /v1/rooms from a discovered LAN node over plaintext HTTP. Returns
   the room count, or 0 with err set when the node is unreachable or its
   fingerprint does not match the discovery record. */
int collab_lan_rooms(const CollabLanNode *node, CollabLanRoom *out, int cap,
    char *err, size_t errlen);
/* Join a discovered public lobby over ws://host:port/v1. */
int collab_join_lan_lobby(const char *host, unsigned port, const char *room,
    char *err, size_t errlen);
#else
static inline int collab_capability_allowed(uint16_t slot, CollabCap cap,
    const char *target) {
    (void)slot;
    (void)cap;
    (void)target;
    return 1;
}
static inline void collab_capability_set_test(int allow_remote) {
    (void)allow_remote;
}
static inline int collab_allow(CollabCap cap, const char *room,
    const char *target) {
    (void)cap; (void)room; (void)target; return 0;
}
static inline int collab_deny(CollabCap cap, const char *room,
    const char *target) {
    (void)cap; (void)room; (void)target; return 0;
}
static inline int collab_consent_request(CollabCap cap, const char *target) {
    (void)cap; (void)target; return 0;
}
static inline int collab_consent_pending_get(CollabCap *cap, char *room,
    size_t roomcap, char *target, size_t targetcap) {
    (void)cap; (void)room; (void)roomcap; (void)target; (void)targetcap;
    return 0;
}
static inline void collab_consent_pending_clear(void) {}
static inline void collab_consent_reload(void) {}
static inline const char *collab_room_tag(void) { return ""; }
static inline int collab_consent_room(char *buf, size_t cap) {
    (void)cap; if (buf && cap) buf[0]=0; return 0;
}
static inline int collab_remote_code(void) { return 0; }
static inline int collab_hydra_source(char *out, size_t cap) {
    (void)out; (void)cap; return 0;
}
static inline int collab_samples_host(const char *in, char *out, size_t cap) {
    (void)in; (void)out; (void)cap; return 0;
}
static inline int collab_owner_keypair(const char *room_id, uint8_t osk[64],
    uint8_t opk[32], char *err, size_t errlen) {
    (void)room_id; (void)osk; (void)opk; (void)err; (void)errlen; return 0;
}
static inline int collab_slot_from_id(const char *id) {
    (void)id; return 0;
}
static inline void collab_room_reset(void) {}
static inline int collab_room_set_slot(int slot, const char *body,
    size_t bodylen, int remote) {
    (void)slot; (void)body; (void)bodylen; (void)remote; return 0;
}
static inline const char *collab_room_slot_error(int slot) {
    (void)slot; return NULL;
}
static inline int collab_slot_resyncing(int slot) {
    (void)slot; return 0;
}
static inline int collab_resyncing(void) { return 0; }
static inline int collab_doc_take_reload(int slot) {
    (void)slot; return 0;
}
static inline void collab_room_note_author(int slot, uint32_t author) {
    (void)slot; (void)author;
}
static inline int collab_slot_owner(int slot) {
    (void)slot; return -1;
}
static inline int collab_slot_muted(int slot) {
    (void)slot; return 0;
}
static inline const char *collab_slot_name(int slot) {
    (void)slot; return NULL;
}
static inline const char *collab_room_slot_body(int slot) {
    (void)slot; return NULL;
}
static inline int collab_room_apply(double at_cycle, unsigned eval_seq,
    char *err, size_t errlen) {
    (void)at_cycle; (void)eval_seq; (void)err; (void)errlen; return 0;
}
static inline int collab_join_room(const char *room_id,
    const uint8_t room_key[32], int as_owner, char *err, size_t errlen) {
    (void)room_id; (void)room_key; (void)as_owner; (void)err; (void)errlen;
    return 0;
}
static inline int collab_joined(void) { return 0; }
static inline int collab_synced(void) { return 0; }
static inline unsigned collab_membership_gen(void) { return 0; }
static inline int collab_is_lobby(void) { return 0; }
static inline const char *collab_lobby_name(void) { return ""; }
static inline int collab_reconnect(char *err, size_t errlen) {
    (void)err; (void)errlen; return 0;
}
static inline int collab_eval_send(int slot, const char *body, char *err,
    size_t errlen) {
    (void)slot; (void)body; (void)err; (void)errlen; return 0;
}
static inline int collab_slider_send(int slot, int site, double value,
    char *err, size_t errlen) {
    (void)slot; (void)site; (void)value; (void)err; (void)errlen; return 0;
}
static inline int collab_poll(int timeout_ms) {
    (void)timeout_ms; return 0;
}
static inline int collab_poll_fd(void) { return -1; }
static inline int collab_awareness_set(const char *json_state, char *err,
    size_t errlen) {
    (void)json_state; (void)err; (void)errlen; return 0;
}
static inline int collab_ping_send(void) { return 0; }
static inline int collab_clock_have_fit(void) { return 0; }
static inline double collab_clock_offset_us(void) { return 0.0; }
static inline double collab_clock_epsilon_us(void) { return -1.0; }
static inline double collab_clock_drift(void) { return 0.0; }
static inline void collab_clock_audio_sample(uint64_t m, double a) {
    (void)m; (void)a;
}
static inline int collab_have_audio_fit(void) { return 0; }
static inline int collab_audio_trusted(void) { return 0; }
static inline void collab_clock_audio_reset(void) {}
static inline void collab_clock_reset(void) {}
static inline double collab_audio_rho(void) { return 1.0; }
static inline double collab_audio_time_for(uint64_t m) {
    (void)m; return 0.0/0.0;
}
static inline int collab_audio_time_for_cycle(double c, double l_total_us,
    double *a_sch) {
    (void)c; (void)l_total_us;
    if (a_sch) *a_sch=0.0;
    return 0;
}
static inline int collab_correct_window(double e_ms, int epoch_changed,
    double *slew_ms) {
    (void)e_ms; (void)epoch_changed;
    if (slew_ms) *slew_ms=0.0;
    return 0;
}
static inline int collab_room_cycle_now(double *c) {
    if (c) *c=0.0;
    return 0;
}
static inline double collab_room_cps_now(void) { return 0.5; }
static inline int collab_room_epoch_changed(void) { return 0; }
static inline void collab_room_epoch_ack(void) {}
static inline int collab_room_has_staged(void) { return 0; }
static inline int collab_room_apply_staged(void) { return 0; }
static inline double collab_clock_max_delay_ms(void) { return -1.0; }
static inline int collab_latency_trim_ms(void) { return 0; }
static inline int collab_latency_set_trim(int ms, char *err, size_t errlen) {
    (void)ms; (void)err; (void)errlen; return 0;
}
static inline void collab_latency_reload(void) {}
static inline double collab_latency_total_us(void) { return 20000.0; }
static inline int collab_clock_status(char *buf, size_t cap) {
    (void)buf; (void)cap; return 0;
}
static inline char *collab_awareness_states(char *err, size_t errlen) {
    (void)err; (void)errlen; return NULL;
}
static inline uint64_t collab_last_eval_seq(void) { return 0; }
static inline double collab_last_eval_cycle(void) { return 0.0; }
static inline int collab_samples_bank_mismatch(uint32_t member) {
    (void)member; return 0;
}
static inline int collab_samples_publish(
    const CsManifestEntry *entries, size_t n) {
    (void)entries; (void)n; return 0;
}
static inline int collab_samples_manifest_count(uint32_t member) {
    (void)member; return -1;
}
static inline int collab_samples_manifest(uint32_t member,
    CsManifestEntry *out, size_t cap) {
    (void)member; (void)out; (void)cap; return -1;
}
static inline int collab_samples_publish_blobs(
    const CsBlobEntry *entries, size_t n) {
    (void)entries; (void)n; return 0;
}
static inline int collab_samples_upload_blob(const uint8_t *data, size_t len,
    const uint8_t sha256[32], char out_id[CS_BLOB_ID_MAX]) {
    (void)data; (void)len; (void)sha256; (void)out_id; return 0;
}
static inline int collab_sample_share(const char *name, int on) {
    (void)name; (void)on; return 0;
}
static inline int collab_sample_shared(const char *name) {
    (void)name; return 0;
}
static inline int collab_sample_share_list(char out[][64], int cap) {
    (void)out; (void)cap; return 0;
}
static inline int collab_samples_blobmap_count(uint32_t member) {
    (void)member; return -1;
}
static inline int collab_samples_blobmap(uint32_t member,
    CsBlobEntry *out, size_t cap) {
    (void)member; (void)out; (void)cap; return -1;
}
static inline int collab_samples_fetch_blob(const char *blob_id,
    const uint8_t sha256[32], uint64_t size,
    uint8_t **data_out, size_t *len_out) {
    (void)blob_id; (void)sha256; (void)size;
    if (data_out) *data_out=NULL;
    if (len_out) *len_out=0;
    return 0;
}
static inline void collab_samples_prefetch_stats(int *checked, int *fetched,
    int *mismatch) {
    if (checked) *checked=0;
    if (fetched) *fetched=0;
    if (mismatch) *mismatch=0;
}
static inline int collab_samples_entry_mismatch_count(void) { return 0; }
static inline int collab_samples_entry_mismatches(uint32_t *members,
    char names[][64], int *idxs, int cap) {
    (void)members; (void)names; (void)idxs; (void)cap; return 0;
}
static inline int collab_samples_missing_count(void) { return 0; }
static inline int collab_samples_missing(uint32_t *members,
    char names[][64], int *idxs, int cap) {
    (void)members; (void)names; (void)idxs; (void)cap; return 0;
}
static inline int collab_samples_any_mismatch(void) { return 0; }
static inline uint32_t collab_self_id(void) { return 0; }
static inline int collab_member_count(void) { return 0; }
static inline int collab_member_nick(uint32_t id, char *buf, size_t cap) {
    (void)id; (void)buf; (void)cap; return 0;
}
static inline int collab_member_role(uint32_t id, char *buf, size_t cap) {
    (void)id; (void)buf; (void)cap; return 0;
}
static inline int collab_member_color(uint32_t id) {
    (void)id; return -1;
}
static inline int collab_remote_cursors(CollabRemoteCursor *out, int cap) {
    (void)out; (void)cap; return 0;
}
static inline int collab_send_profile_update(char *err, size_t errlen) {
    (void)err; (void)errlen; return 0;
}
static inline int collab_send_solos_off(int off, char *err, size_t errlen) {
    (void)off; (void)err; (void)errlen; return 0;
}
static inline int collab_send_tempo(double cps, char *err, size_t errlen) {
    (void)cps; (void)err; (void)errlen; return 0;
}
static inline int collab_send_tempo_grant(const uint32_t *member_ids,
    size_t n, char *err, size_t errlen) {
    (void)member_ids; (void)n; (void)err; (void)errlen; return 0;
}
static inline int collab_slot_create(int slot, const char *name,
    uint32_t owner_or_zero, const uint32_t *share, size_t share_n,
    char *err, size_t errlen) {
    (void)slot; (void)name; (void)owner_or_zero; (void)share;
    (void)share_n; (void)err; (void)errlen; return 0;
}
static inline int collab_slot_rename(int slot, const char *name,
    char *err, size_t errlen) {
    (void)slot; (void)name; (void)err; (void)errlen; return 0;
}
static inline int collab_slot_set_muted(int slot, int muted, char *err,
    size_t errlen) {
    (void)slot; (void)muted; (void)err; (void)errlen; return 0;
}
static inline int collab_slot_share(int slot, const uint32_t *member_ids,
    size_t n, char *err, size_t errlen) {
    (void)slot; (void)member_ids; (void)n; (void)err; (void)errlen;
    return 0;
}
static inline int collab_slot_delete(int slot, char *err, size_t errlen) {
    (void)slot; (void)err; (void)errlen; return 0;
}
static inline int collab_room_set_locked(int locked, char *err,
    size_t errlen) {
    (void)locked; (void)err; (void)errlen; return 0;
}
static inline int collab_room_set_quantum(uint64_t num, unsigned den,
    char *err, size_t errlen) {
    (void)num; (void)den; (void)err; (void)errlen; return 0;
}
static inline int collab_invite_create(int role, unsigned max_uses,
    unsigned long ttl_s, char *out_id, char *out_isk_b64, char *err,
    size_t errlen) {
    (void)role; (void)max_uses; (void)ttl_s; (void)out_id; (void)out_isk_b64;
    (void)err; (void)errlen; return 0;
}
static inline int collab_invite_create_code(int role, unsigned max_uses,
    unsigned long ttl_s, char *out_id, char *out_isk_b64,
    CollabInviteCode *code, char *err, size_t errlen) {
    (void)role; (void)max_uses; (void)ttl_s; (void)out_id; (void)out_isk_b64;
    (void)code; (void)err; (void)errlen; return 0;
}
static inline int collab_invite_link(const char *id_b32,
    const char *isk_b64, char *out, size_t cap) {
    (void)id_b32; (void)isk_b64;
    if (out && cap) out[0]=0;
    return 0;
}
static inline int collab_join_invite(const char *room_id,
    const uint8_t room_key[32], const char *invite_id, const uint8_t isk[64],
    const uint8_t *pinned_opk, char *err, size_t errlen) {
    (void)room_id; (void)room_key; (void)invite_id; (void)isk;
    (void)pinned_opk; (void)err; (void)errlen; return 0;
}
static inline int collab_member_verified(uint32_t id) {
    (void)id; return 0;
}
static inline int collab_author_may_write(uint32_t author, int slot) {
    (void)author; (void)slot; return 0;
}
static inline int collab_can_write(int slot) {
    (void)slot; return 0;
}
static inline int collab_room_locked(void) { return 0; }
static inline int collab_room_quantum(uint64_t *num, unsigned *den) {
    if (num) *num=0;
    if (den) *den=1;
    return 0;
}
static inline int collab_leave_room(void) { return 1; }
static inline int collab_room_delete(char *err, size_t errlen) {
    (void)err; (void)errlen; return 0;
}
static inline const char *collab_room_id(void) { return ""; }
static inline uint16_t collab_key_epoch(void) { return 0; }
static inline int collab_rotate(char *err, size_t errlen) {
    (void)err; (void)errlen; return 0;
}
static inline int collab_kick(uint32_t member, int ban, char *err,
    size_t errlen) {
    (void)member; (void)ban; (void)err; (void)errlen; return 0;
}
static inline int collab_key_rotation_pending(void) { return 0; }
static inline int collab_solos_off(void) { return 0; }
static inline int collab_member_ids(uint32_t *out, int cap) {
    (void)out; (void)cap; return 0;
}
static inline int collab_member_present(uint32_t id) { (void)id; return 0; }
static inline int collab_room_slots(int *out, int cap) {
    (void)out; (void)cap; return 0;
}
static inline int collab_slot_acl(int slot, uint32_t *out, int cap) {
    (void)slot; (void)out; (void)cap; return -1;
}
static inline int collab_allow_list(CollabCap cap, const char *room,
    char *out, size_t outcap, int cap_n) {
    (void)cap; (void)room; (void)out; (void)outcap; (void)cap_n; return 0;
}
static inline int collab_generate_room(char *room_id_out,
    uint8_t key_out[32]) {
    (void)room_id_out; (void)key_out; return 0;
}
static inline int collab_host_room(char *err, size_t errlen) {
    (void)err; (void)errlen; return 0;
}
static inline int collab_host_local(char *err, size_t errlen) {
    (void)err; (void)errlen; return 0;
}
static inline void collab_local_shutdown(void) {}
static inline int collab_local_active(void) { return 0; }
static inline int collab_local_node_name(const char *name, char *err,
    size_t errlen) {
    (void)name; (void)err; (void)errlen; return 0;
}
static inline int collab_lan_rooms(const CollabLanNode *node,
    CollabLanRoom *out, int cap, char *err, size_t errlen) {
    (void)node; (void)out; (void)cap; (void)err; (void)errlen; return 0;
}
static inline int collab_join_lan_lobby(const char *host, unsigned port,
    const char *room, char *err, size_t errlen) {
    (void)host; (void)port; (void)room; (void)err; (void)errlen; return 0;
}
static inline int collab_join_code(const char *host, unsigned port,
    int plaintext, const char *code, const char *passphrase, char *err,
    size_t errlen) {
    (void)host; (void)port; (void)plaintext; (void)code; (void)passphrase;
    (void)err; (void)errlen; return 0;
}
#endif
#endif
