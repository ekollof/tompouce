#include "scheduler.h"
#include "slider.h"
#include "js_audio.h"
#include "track.h"
#include "audio.h"
#include "collab.h"
#include "collab_clock.h"
#include "collab_proto.h"
#include "stretch.h"
#include "common.h"
#include "midi.h"
#include "prep_pool.h"
#include "prep_profile.h"

#include <pthread.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

volatile int scheduler_running = 0;
double scheduler_start_time = 0.0;
/* Jam-mode re-anchor count (§8.6 acceptance): incremented whenever the
   generator re-anchors the room mapping instead of slewing. The soak
   gate reads it through the accessor below. Scoped to the current room
   membership: joining or leaving a room resets count and last, so a
   steady-state nonzero means drift inside this room, not a previous
   room's switch jump. */
static unsigned long long schedule_collab_reanchors = 0;
/* Steering waits until the fit's uncertainty has stopped moving. A slew
   while epsilon is still settling, or after a compile hitch, is the
   audible drift. Local phase runs until then; the lock-in is one step. */
static int collab_steer_settled;
static double collab_steer_quiet_since;
static double collab_steer_eps;
/* Membership generation last seen by the generator (see
   collab_membership_gen). When it changes, the room changed under us:
   drop the old room's alignment so the next lock-in starts clean
   instead of measuring the old room's cycle numbers against the new
   room's epoch (a minutes-scale phantom "re-anchor"). */
static unsigned collab_room_gen_seen=0;
static int collab_room_lock_fresh=0;
static int collab_steer_ready(double now) {
    double eps;
    if (!collab_audio_trusted()) {
        collab_steer_quiet_since=0.0;
        collab_steer_settled=0;
        return 0;
    }
    eps=collab_clock_epsilon_us();
    /* No fitted uncertainty (the filter is not running). Tests steer
       immediately. A live fit waits until epsilon holds within 2 ms. */
    if (!isfinite(eps) || eps<0.0) return 1;
    if (collab_steer_quiet_since==0.0 || fabs(eps-collab_steer_eps)>2000.0) {
        collab_steer_quiet_since=now;
        collab_steer_eps=eps;
        collab_steer_settled=0;
        return 0;
    }
    if (!collab_steer_settled && now-collab_steer_quiet_since>=1.0)
        collab_steer_settled=1;
    return collab_steer_settled;
}
static double schedule_reanchor_last_ms = 0.0;
static CcReanchorLog schedule_reanchor_log = CC_REANCHOR_LOG_INIT;
static unsigned long long scheduler_collab_reanchors(void)
    __attribute__((unused));
static unsigned long long scheduler_collab_reanchors(void) {
    return schedule_collab_reanchors;
}
/* Re-anchor totals for F4 and /collab status: count, and the signed
   magnitude of the most recent one (0 when none yet). */
void scheduler_collab_reanchor_stats(unsigned long long *count,
    double *last_ms) {
    if (count) *count=schedule_collab_reanchors;
    if (last_ms) *last_ms=schedule_reanchor_last_ms;
}
/* Room slider events (§9.4). The collab thread queues signed records; the
   generator applies them at their cycle, splitting a 50 ms window so notes
   before and after the change keep the value they were queried with. */
#define SCHEDULER_SLIDER_MAX 128
typedef struct {
    double cycle, value;
    int slot, site;
} ScheduledSlider;
static pthread_mutex_t slider_events_lock = PTHREAD_MUTEX_INITIALIZER;
static ScheduledSlider slider_events[SCHEDULER_SLIDER_MAX];
static int slider_event_count;
static unsigned slider_room_generation;

int scheduler_slider_queue(int slot, int site, double value, double at_cycle) {
    int at;
    if (slot<0 || slot>=CP_SLOTS_MAX || site<0 || site>=CP_EVAL_BODY_MAX ||
        !isfinite(value) || !isfinite(at_cycle) || at_cycle<0) return 0;
    pthread_mutex_lock(&slider_events_lock);
    for (int i=0;i<slider_event_count;i++) {
        if (slider_events[i].slot==slot && slider_events[i].site==site &&
            slider_events[i].cycle==at_cycle) {
            slider_events[i].value=value;
            pthread_mutex_unlock(&slider_events_lock);
            return 1;
        }
    }
    if (slider_event_count>=SCHEDULER_SLIDER_MAX) {
        pthread_mutex_unlock(&slider_events_lock);
        return 0;
    }
    at=slider_event_count;
    while (at>0 && slider_events[at-1].cycle>at_cycle) at--;
    memmove(&slider_events[at+1],&slider_events[at],
        (size_t)(slider_event_count-at)*sizeof(*slider_events));
    slider_events[at]=(ScheduledSlider){.cycle=at_cycle,.value=value,
        .slot=slot,.site=site};
    slider_event_count++;
    pthread_mutex_unlock(&slider_events_lock);
    return 1;
}

void scheduler_slider_clear(void) {
    pthread_mutex_lock(&slider_events_lock);
    slider_event_count=0;
    slider_room_generation++;
    pthread_mutex_unlock(&slider_events_lock);
}

int scheduler_slider_pending(int slot, int site, double *value,
    double *cycle) {
    int found=0;
    pthread_mutex_lock(&slider_events_lock);
    for (int i=0;i<slider_event_count;i++) {
        if (slider_events[i].slot!=slot || slider_events[i].site!=site)
            continue;
        if (value) *value=slider_events[i].value;
        if (cycle) *cycle=slider_events[i].cycle;
        found=1;
        break;
    }
    pthread_mutex_unlock(&slider_events_lock);
    return found;
}

static unsigned slider_event_generation(void) {
    unsigned generation;
    pthread_mutex_lock(&slider_events_lock);
    generation=slider_room_generation;
    pthread_mutex_unlock(&slider_events_lock);
    return generation;
}

/* Keep bank writes and selection of the next boundary atomic with a room
   clear. A generator pass from the old room cannot drain the new queue. */
static double slider_event_boundary(JsProgram *program, double cycle,
    double limit, unsigned room_generation) {
    int due=0;
    pthread_mutex_lock(&slider_events_lock);
    if (room_generation==slider_room_generation) {
        if (program) {
            while (due<slider_event_count && slider_events[due].cycle<=cycle) {
                const ScheduledSlider *event=&slider_events[due++];
                javascript_slider_set(program,event->slot,event->site,event->value);
            }
            slider_event_count-=due;
            memmove(slider_events,&slider_events[due],
                (size_t)slider_event_count*sizeof(*slider_events));
        }
        if (slider_event_count && slider_events[0].cycle>cycle)
            limit=fmin(limit,slider_events[0].cycle);
    }
    pthread_mutex_unlock(&slider_events_lock);
    return limit;
}

/* Throttled console line for window corrections, shared by the
   re-anchor and re-acquire paths. `line` is the already-formatted
   event text. */
static void reanchor_log_throttled(const char *line, double e_ms,
    double now) {
    double mag=e_ms<0?-e_ms:e_ms;
    char buf[384];
    if (!cc_reanchor_log_step(&schedule_reanchor_log,now,mag)) return;
    if (schedule_reanchor_log.suppressed)
        snprintf(buf,sizeof(buf),"collab: %s (+%llu in %.0fs, worst %.0f ms)",
            line,schedule_reanchor_log.suppressed,
            now-schedule_reanchor_log.last_at,
            schedule_reanchor_log.worst_ms);
    else
        snprintf(buf,sizeof(buf),"collab: %s",line);
    log_console("%s",buf);
    cc_reanchor_log_done(&schedule_reanchor_log,now);
}

/* song list: heap strings, grown as tracks are copied */
typedef struct { char *code; } SongTrack;
static SongTrack *song_tracks = NULL;
static int song_cap = 0;
static int song_ntracks = 0;
static int song_pos = -1;
static volatile int song_on = 0;
static volatile int song_hold = 0;
static double song_advance_at = 0.0; /* audio time of next cycle boundary */
/* set when an MCP action wants the editor to follow a position change */
static volatile int song_follow = 0;

void scheduler_song_follow(void) { song_follow = 1; }
int scheduler_song_follow_consume(void) {
    if (!song_follow) return 0;
    song_follow = 0;
    return 1;
}

void scheduler_song_set(int on) {
    pthread_mutex_lock(&tracks_lock);
    on = on ? 1 : 0;
    if (on && song_ntracks > 0) {
        song_on = 1;
        song_pos = 0;
        pthread_mutex_unlock(&tracks_lock);
        scheduler_track_goto(0);
        return;
    }
    song_on = on && song_ntracks > 0 ? 1 : 0;
    pthread_mutex_unlock(&tracks_lock);
}
void scheduler_song_toggle(void) {
    scheduler_song_set(!scheduler_song_on());
}
int scheduler_song_on(void) { return song_on; }
void scheduler_song_hold_set(int on) {
    song_hold = on ? 1 : 0;
}
void scheduler_song_hold_toggle(void) {
    scheduler_song_hold_set(!scheduler_song_hold());
}
int scheduler_song_hold(void) { return song_hold; }
int scheduler_song_pos(void) {
    int p;
    pthread_mutex_lock(&tracks_lock);
    p = (song_ntracks > 0 && song_pos >= 0) ? song_pos : -1;
    pthread_mutex_unlock(&tracks_lock);
    return p;
}
int scheduler_song_index(void) { return scheduler_song_pos(); }
int scheduler_song_count(void) {
    int n;
    pthread_mutex_lock(&tracks_lock);
    n = song_ntracks;
    pthread_mutex_unlock(&tracks_lock);
    return n;
}

static int code_blank(const char *code) {
    if (!code) return 1;
    while (*code && isspace((unsigned char)*code)) code++;
    return *code == 0;
}

static char *song_dup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    if (n > (size_t)INT_MAX) return NULL;
    char *d = malloc(n + 1);
    if (!d) return NULL;
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

static int song_ensure(int need) {
    if (need <= song_cap) return 1;
    if (need > SONG_TRACK_CEILING) return 0;
    int cap = song_cap ? song_cap : 8;
    while (cap < need) {
        if (cap > SONG_TRACK_CEILING / 2) { cap = need; break; }
        cap *= 2;
    }
    if (cap > SONG_TRACK_CEILING) cap = SONG_TRACK_CEILING;
    if (cap < need) return 0;
    SongTrack *np = realloc(song_tracks, (size_t)cap * sizeof(SongTrack));
    if (!np) return 0;
    for (int i = song_cap; i < cap; i++) np[i].code = NULL;
    song_tracks = np;
    song_cap = cap;
    return 1;
}

static void song_clear_all(void) {
    for (int i = 0; i < song_ntracks; i++) {
        free(song_tracks[i].code);
        song_tracks[i].code = NULL;
    }
    song_ntracks = 0;
    song_pos = -1;
}

int scheduler_track_copy(const char *code) {
    if (code_blank(code)) {
        log_console("nothing to copy");
        return -1;
    }
    int idx = -1;
    pthread_mutex_lock(&tracks_lock);
    if (!song_ensure(song_ntracks + 1)) {
        pthread_mutex_unlock(&tracks_lock);
        log_console("track list full (%d)", SONG_TRACK_CEILING);
        return -1;
    }
    int at = (song_pos >= 0 && song_pos < song_ntracks) ? song_pos + 1 : song_ntracks;
    if (at > song_ntracks) at = song_ntracks;
    if (at < song_ntracks)
        memmove(&song_tracks[at + 1], &song_tracks[at],
                (size_t)(song_ntracks - at) * sizeof(SongTrack));
    song_tracks[at].code = song_dup(code);
    if (!song_tracks[at].code) {
        if (at < song_ntracks)
            memmove(&song_tracks[at], &song_tracks[at + 1],
                    (size_t)(song_ntracks - at) * sizeof(SongTrack));
        pthread_mutex_unlock(&tracks_lock);
        log_console("track copy failed");
        return -1;
    }
    song_ntracks++;
    song_pos = at;
    idx = at;
    char *tmp = song_dup(song_tracks[at].code);
    int shown = song_ntracks;
    pthread_mutex_unlock(&tracks_lock);
    if (tmp) { track_load_from_code(tmp); free(tmp); }
    log_console("copied to track %d/%d", idx + 1, shown);
    return idx;
}

int scheduler_track_code(int i, char *buf, int buflen) {
    if (!buf || buflen <= 0) return 0;
    buf[0] = 0;
    pthread_mutex_lock(&tracks_lock);
    int ok = (i >= 0 && i < song_ntracks && song_tracks[i].code);
    if (ok) snprintf(buf, (size_t)buflen, "%s", song_tracks[i].code);
    pthread_mutex_unlock(&tracks_lock);
    return ok;
}

char *scheduler_track_dup(int i) {
    char *d = NULL;
    pthread_mutex_lock(&tracks_lock);
    if (i >= 0 && i < song_ntracks && song_tracks[i].code)
        d = song_dup(song_tracks[i].code);
    pthread_mutex_unlock(&tracks_lock);
    return d;
}

void scheduler_track_update(int i, const char *code) {
    if (!code) return;
    pthread_mutex_lock(&tracks_lock);
    if (i >= 0 && i < song_ntracks) {
        char *d = song_dup(code);
        if (d) {
            free(song_tracks[i].code);
            song_tracks[i].code = d;
        }
    }
    pthread_mutex_unlock(&tracks_lock);
}

void scheduler_song_replace(const char **codes, int n, int active) {
    char *tmp = NULL;
    pthread_mutex_lock(&tracks_lock);
    song_clear_all();
    if (codes && n > 0) {
        if (n > SONG_TRACK_CEILING) n = SONG_TRACK_CEILING;
        if (!song_ensure(n)) n = song_cap;
        int got = 0;
        for (int i = 0; i < n; i++) {
            char *d = song_dup(codes[i] ? codes[i] : "");
            if (!d) break;
            song_tracks[got].code = d;
            got++;
        }
        song_ntracks = got;
        if (got > 0) {
            if (active < 0) active = 0;
            if (active >= got) active = got - 1;
            song_pos = active;
            tmp = song_dup(song_tracks[active].code);
        } else song_on = 0;
    } else {
        song_on = 0;
    }
    pthread_mutex_unlock(&tracks_lock);
    if (tmp) { track_load_from_code(tmp); free(tmp); }
    else event_queue_clear();
}

/* first content line (skips blanks, comments, bpm) for pane display */
int scheduler_track_preview(int i, char *buf, int buflen) {
    if (!buf || buflen <= 0) return 0;
    buf[0] = 0;
    pthread_mutex_lock(&tracks_lock);
    int ok = (i >= 0 && i < song_ntracks);
    if (ok) {
        const char *p = song_tracks[i].code;
        char line[256];
        while (*p) {
            int k = 0;
            while (*p && *p != '\n' && k < 255) line[k++] = *p++;
            line[k] = 0;
            if (*p == '\n') p++;
            char *t = line;
            while (*t == ' ' || *t == '\t') t++;
            if (!*t || *t == '#') continue;
            if (strncmp(t, "bpm ", 4) == 0 || strncmp(t, "bpm\t", 4) == 0) continue;
            snprintf(buf, (size_t)buflen, "%s", t);
            break;
        }
        if (!buf[0]) snprintf(buf, (size_t)buflen, "%s", "(empty)");
    }
    pthread_mutex_unlock(&tracks_lock);
    return ok;
}

void scheduler_track_goto(int i) {
    pthread_mutex_lock(&tracks_lock);
    if (i < 0 || i >= song_ntracks || !song_tracks[i].code) {
        pthread_mutex_unlock(&tracks_lock);
        return;
    }
    song_pos = i;
    char *tmp = song_dup(song_tracks[i].code);
    pthread_mutex_unlock(&tracks_lock);
    if (tmp) { track_load_from_code(tmp); free(tmp); }
}

void scheduler_track_next(void) {
    pthread_mutex_lock(&tracks_lock);
    int n = song_ntracks, p = song_pos;
    pthread_mutex_unlock(&tracks_lock);
    if (n <= 0) return;
    scheduler_track_goto((p + 1) % n);
}

void scheduler_track_prev(void) {
    pthread_mutex_lock(&tracks_lock);
    int n = song_ntracks, p = song_pos;
    pthread_mutex_unlock(&tracks_lock);
    if (n <= 0) return;
    scheduler_track_goto((p - 1 + n) % n);
}

int scheduler_track_move(int i, int j) {
    int ok = 0;
    pthread_mutex_lock(&tracks_lock);
    if (i >= 0 && i < song_ntracks) {
        if (j < 0) j = 0;
        if (j >= song_ntracks) j = song_ntracks - 1;
        if (i != j) {
            SongTrack t;
            memcpy(&t, &song_tracks[i], sizeof(t));
            if (i < j) {
                for (int k = i; k < j; k++)
                    memcpy(&song_tracks[k], &song_tracks[k+1], sizeof(t));
            } else {
                for (int k = i; k > j; k--)
                    memcpy(&song_tracks[k], &song_tracks[k-1], sizeof(t));
            }
            memcpy(&song_tracks[j], &t, sizeof(t));
            if (song_pos == i) song_pos = j;
            else if (song_pos > i && song_pos <= j) song_pos--;
            else if (song_pos < i && song_pos >= j) song_pos++;
        }
        ok = 1;
    }
    pthread_mutex_unlock(&tracks_lock);
    /* no reload: the active buffer still matches what is playing */
    return ok;
}

int scheduler_track_remove(int i) {
    char *tmp = NULL;
    int have = 0;
    pthread_mutex_lock(&tracks_lock);
    if (i < 0 || i >= song_ntracks) { pthread_mutex_unlock(&tracks_lock); return 0; }
    int was_active = (i == song_pos);
    free(song_tracks[i].code);
    if (i < song_ntracks - 1)
        memmove(&song_tracks[i], &song_tracks[i + 1],
                (size_t)(song_ntracks - i - 1) * sizeof(SongTrack));
    song_ntracks--;
    if (song_ntracks >= 0) song_tracks[song_ntracks].code = NULL;
    if (song_pos >= song_ntracks) song_pos = song_ntracks - 1;
    if (song_ntracks == 0) { song_pos = -1; song_on = 0; }
    if (was_active) {
        if (song_pos >= 0 && song_tracks[song_pos].code) {
            tmp = song_dup(song_tracks[song_pos].code);
            have = 1;
        } else {
            have = -1;
        }
    }
    pthread_mutex_unlock(&tracks_lock);
    if (have > 0 && tmp) track_load_from_code(tmp);
    else if (have < 0) event_queue_clear();
    free(tmp);
    return 1;
}

void scheduler_song_step(void) {
    pthread_mutex_lock(&tracks_lock);
    int go = song_on && !song_hold && song_ntracks > 1;
    int nxt = (song_ntracks > 0) ? (song_pos + 1) % song_ntracks : 0;
    pthread_mutex_unlock(&tracks_lock);
    if (go) scheduler_track_goto(nxt);
}

void scheduler_song_sync(void) {
    song_advance_at = 0.0; /* recomputed on next generator pass */
}

typedef struct QNode {
    AudioEvent ev;
    struct QNode *next;
} QNode;

static QNode *qhead = NULL;
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
/* Serializes program-generation transitions with generated-room publication. */
static pthread_mutex_t generation_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned qgeneration = 1;
static int qcount;
static double qnot_before = -HUGE_VAL;
static _Thread_local struct {
    QNode *head;
    int count, active, failed, replace;
    unsigned generation;
    double cutoff;
} qstaging;

/* note history for the piano roll (consumer writes, UI reads) */
static NoteHist note_hist[NOTE_HIST_N];
static int note_hist_pos = 0;
static int note_hist_count = 0;
static pthread_mutex_t hist_lock = PTHREAD_MUTEX_INITIALIZER;

int note_hist_copy(NoteHist *out, int max) {
    if (!out || max <= 0) return 0;
    pthread_mutex_lock(&hist_lock);
    int n = note_hist_count < max ? note_hist_count : max;
    int start = (note_hist_pos - note_hist_count + NOTE_HIST_N * 2) % NOTE_HIST_N;
    for (int i = 0; i < n; i++)
        out[i] = note_hist[(start + i) % NOTE_HIST_N];
    pthread_mutex_unlock(&hist_lock);
    return n;
}

static int ev_display_midi(const AudioEvent *ev) {
    if (ev->is_drum) {
        const char *t = ev->token;
        if (strcmp(t, "bd") == 0) return 36;
        if (strcmp(t, "sd") == 0 || strcmp(t, "sn") == 0) return 38;
        if (strcmp(t, "hh") == 0 || strcmp(t, "hat") == 0) return 42;
        if (strcmp(t, "cp") == 0 || strcmp(t, "clap") == 0) return 39;
        if (strcmp(t, "tom") == 0) return 47;
        return 36;
    }
    if (ev->freq > 0) {
        int m = (int)floor(69.0 + 12.0 * log(ev->freq / 440.0) / log(2.0) + 0.5);
        if (m < 0) m = 0;
        if (m > 127) m = 127;
        return m;
    }
    return 60;
}

void event_queue_clear(void) {
    pthread_mutex_lock(&generation_lock);
    pthread_mutex_lock(&qlock);
    while (qhead) { QNode *n = qhead; qhead = qhead->next; native_synth_release(n->ev.native_synth); stretch_release(n->ev.stretch_buffer); free(n); }
    qcount = 0;
    qnot_before = -HUGE_VAL;
    if (++qgeneration == 0) qgeneration = 1;
    pthread_mutex_unlock(&qlock);
    pthread_mutex_unlock(&generation_lock);
}

void event_queue_new_program(double boundary) {
    pthread_mutex_lock(&generation_lock);
    pthread_mutex_lock(&qlock);
    QNode **link=&qhead;
    while (*link) {
        QNode *node=*link;
        if (node->ev.time>=boundary) {
            *link=node->next; qcount--;
            native_synth_release(node->ev.native_synth); stretch_release(node->ev.stretch_buffer); free(node);
        } else link=&node->next;
    }
    qnot_before=-HUGE_VAL;
    if (++qgeneration==0) qgeneration=1;
    pthread_mutex_unlock(&qlock);
    pthread_mutex_unlock(&generation_lock);
}

void event_queue_refresh(double cutoff) {
    pthread_mutex_lock(&qlock);
    qstaging.active=1; qstaging.cutoff=cutoff; qstaging.generation=qgeneration;
    qstaging.replace=1;
    pthread_mutex_unlock(&qlock);
}

/* Normal generator publication: append completed work without withdrawing
   already queued future events. Returns 1 when this caller owns the staging
   transaction; an existing refresh transaction keeps ownership. */
int event_queue_publish_begin(void) {
    int owned=0;
    pthread_mutex_lock(&qlock);
    if (!qstaging.active) {
        qstaging.active=1; qstaging.cutoff=-HUGE_VAL; qstaging.generation=qgeneration;
        qstaging.replace=0; owned=1;
    }
    pthread_mutex_unlock(&qlock);
    return owned;
}

/* qlock held. Publishes or discards this thread's staged events. */
static int finish_staging_locked(int success) {
    int commit=success && !qstaging.failed && qgeneration==qstaging.generation;
    double cutoff=qstaging.cutoff;
    if (commit && qstaging.replace) {
        cutoff=fmax(cutoff,audio_time_now()+.002);
        QNode **link=&qhead;
        while (*link) {
            QNode *node=*link;
            if (node->ev.time>cutoff) {
                *link=node->next; qcount--;
                native_synth_release(node->ev.native_synth);
                stretch_release(node->ev.stretch_buffer); free(node);
            } else link=&node->next;
        }
        /* A replacement whose onset crossed the final cutoff must not be
           reinserted alongside the original (or after it was consumed). */
        link=&qstaging.head;
        while (*link) {
            QNode *node=*link;
            if (node->ev.time<=cutoff) {
                *link=node->next;
                native_synth_release(node->ev.native_synth);
                stretch_release(node->ev.stretch_buffer); free(node);
            } else link=&node->next;
        }
    }
    if (commit) {
        double now=audio_time_now();
        int available=8192-qcount;
        for (QNode *node=qstaging.head;node && available>0;node=node->next,available--)
            if (!node->ev.eviction_only && !node->ev.csound_only && !node->ev.osc_only)
                prep_profile_event(node->ev.control_only?PREP_PUBLISHED_CONTROL:PREP_PUBLISHED_SOURCE,
                    node->ev.time,now);
        QNode *left=qhead, *right=qstaging.head;
        QNode *merged=NULL, **link=&merged;
        while (left && right) {
            if (left->ev.time<=right->ev.time) { *link=left; left=left->next; }
            else if (qcount<8192) { *link=right; right=right->next; qcount++; }
            else break;
            link=&(*link)->next;
        }
        while (left) { *link=left; left=left->next; link=&(*link)->next; }
        if (!left) while (right && qcount<8192) {
            *link=right; right=right->next; qcount++; link=&(*link)->next;
        }
        *link=NULL;
        while (right) {
            QNode *node=right; right=right->next;
            native_synth_release(node->ev.native_synth);
            stretch_release(node->ev.stretch_buffer); free(node);
        }
        qhead=merged;
        if (qstaging.replace) qnot_before=cutoff;
    } else {
        while (qstaging.head) {
            QNode *node=qstaging.head; qstaging.head=node->next;
            native_synth_release(node->ev.native_synth);
            stretch_release(node->ev.stretch_buffer); free(node);
        }
    }
    memset(&qstaging,0,sizeof(qstaging));
    return commit;
}

int event_queue_refresh_finish(int success) {
    if (!qstaging.active) return 0;
    pthread_mutex_lock(&qlock);
    int commit=finish_staging_locked(success);
    pthread_mutex_unlock(&qlock);
    return commit;
}

int event_queue_publish_finish(int owned, int success) {
    if (!owned) return 1;
    pthread_mutex_lock(&qlock);
    int commit=finish_staging_locked(success);
    pthread_mutex_unlock(&qlock);
    return commit;
}

double event_queue_not_before(void) {
    if (qstaging.active) return qstaging.cutoff;
    pthread_mutex_lock(&qlock); double cutoff=qnot_before;
    pthread_mutex_unlock(&qlock); return cutoff;
}

void event_queue_push(AudioEvent *ev) {
    if (qstaging.active) {
        if ((ev->generation && ev->generation!=qstaging.generation) || ev->time<=qstaging.cutoff) return;
        if (qstaging.count>=8192) { qstaging.failed=1; return; }
        QNode *node=malloc(sizeof(*node)); if (!node) { qstaging.failed=1; return; }
        node->ev=*ev; native_synth_retain(ev->native_synth); stretch_retain(ev->stretch_buffer);
        QNode **link=&qstaging.head;
        while (*link && (*link)->ev.time<=ev->time) link=&(*link)->next;
        node->next=*link; *link=node; qstaging.count++; return;
    }
    pthread_mutex_lock(&qlock);
    if ((ev->generation && ev->generation != qgeneration) || ev->time<=qnot_before || qcount >= 8192) {
        pthread_mutex_unlock(&qlock); return;
    }
    QNode *node = malloc(sizeof(QNode));
    if (!node) { pthread_mutex_unlock(&qlock); return; }
    node->ev = *ev;
    native_synth_retain(node->ev.native_synth);
    stretch_retain(node->ev.stretch_buffer);
    // insert sorted by time
    QNode **pp = &qhead;
    while (*pp && (*pp)->ev.time <= ev->time) pp = &(*pp)->next;
    node->next = *pp;
    *pp = node;
    qcount++;
    pthread_mutex_unlock(&qlock);
}

int event_queue_depth(void) {
    pthread_mutex_lock(&qlock);
    int n = qcount;
    pthread_mutex_unlock(&qlock);
    return n;
}

static void queue_token(char *dst, size_t n, const char *src) {
    size_t w = 0;
    if (!dst || n == 0) return;
    if (src) {
        for (size_t i = 0; src[i] && w + 1 < n; i++) {
            unsigned char c = (unsigned char)src[i];
            if (c <= 32 || c >= 127) c = '_';
            dst[w++] = (char)c;
        }
    }
    if (w == 0) dst[w++] = '-';
    dst[w] = 0;
}

int scheduler_debug_queue(char *out, size_t outlen, int limit) {
    typedef struct {
        char token[24];
        int inst, smp, orbit;
        double when, dur, freq, gain, begin, end, speed;
        double cut, q, ft, delay;
    } Row;
    Row rows[48];
    int n = 0, total, i;
    size_t pos = 0;
    if (!out || outlen < 2) return -1;
    if (limit < 1) limit = 1;
    if (limit > 48) limit = 48;
    out[0] = 0;
    pthread_mutex_lock(&qlock);
    total = qcount;
    for (QNode *p = qhead; p && n < limit; p = p->next) {
        const AudioEvent *ev = &p->ev;
        Row *r = &rows[n++];
        memset(r, 0, sizeof(*r));
        queue_token(r->token, sizeof(r->token), ev->token);
        r->inst = ev->inst;
        r->smp = ev->smp;
        r->orbit = ev->orbit;
        r->when = ev->time;
        r->dur = ev->duration;
        r->freq = ev->freq;
        r->gain = ev->gain;
        r->speed = ev->smp_speed;
        r->delay = ev->delay_send;
        if (ev->dsp.enabled) {
            r->begin = ev->dsp.p[DSP_BEGIN];
            r->end = ev->dsp.p[DSP_END];
            r->cut = ev->dsp.p[DSP_LPF];
            r->q = ev->dsp.p[DSP_LPQ];
            r->ft = ev->dsp.p[DSP_FTYPE];
        } else {
            r->end = (ev->smp_end > 0.0 && ev->smp_end <= 1.0) ? ev->smp_end : 1.0;
            r->cut = ev->lpf;
            r->q = ev->lpq;
            r->ft = -1;
        }
    }
    pthread_mutex_unlock(&qlock);
    {
        int hdr = snprintf(out, outlen, "queue %d showing %d\n", total, n);
        if (hdr < 0 || (size_t)hdr >= outlen) return (int)(outlen - 1);
        pos = (size_t)hdr;
    }
    for (i = 0; i < n; i++) {
        const Row *r = &rows[i];
        int w = snprintf(out + pos, outlen - pos,
            "q%d inst=%s tok=%s when=%.3f dur=%.3f freq=%.2f gain=%.3f "
            "smp=%d begin=%.3f end=%.3f spd=%.3f cut=%.3f q=%.3f ft=%.0f orb=%d dly=%.3f\n",
            i, audio_inst_name(r->inst), r->token, r->when, r->dur, r->freq, r->gain,
            r->smp, r->begin, r->end, r->speed, r->cut, r->q, r->ft, r->orbit, r->delay);
        if (w < 0) break;
        if ((size_t)w >= outlen - pos) return (int)(outlen - 1);
        pos += (size_t)w;
    }
    return (int)pos;
}

unsigned event_queue_generation(void) {
    pthread_mutex_lock(&qlock);
    unsigned n = qgeneration;
    pthread_mutex_unlock(&qlock);
    return n;
}

unsigned event_queue_generation_guard_begin(void) {
    pthread_mutex_lock(&generation_lock);
    return qgeneration;
}

void event_queue_generation_guard_end(void) {
    pthread_mutex_unlock(&generation_lock);
}

/* Shared by the consumer and the device-free send reference harness. */
static void dispatch_midi_event(const AudioEvent *ev) {
    if (ev->control_only) return;
    unsigned char channels[16];
    int count=0;
    if (ev->midi_only && ev->midi_channel_count) {
        if (ev->midi_channel_count>16 || ev->midi_channel_count< -1) return;
        count=ev->midi_channel_count>0?ev->midi_channel_count:0;
        for (int i=0;i<count;i++) {
            if (ev->midi_channels[i]>15) return;
            channels[i]=ev->midi_channels[i];
        }
    } else if (ev->midi_chan>=0 && ev->midi_chan<16) channels[count++]=(unsigned char)ev->midi_chan;
    if (ev->midi_only && ev->midi_chan>=0)
        for (int i=0;i<ev->midi_map_count;i++)
            for (int ch=0;ch<count;ch++) midi_cc_port(channels[ch],ev->midi_map[i][0],ev->midi_map[i][1],ev->midi_port);
    if ((ev->midi_only || (!ev->osc_only && !ev->csound_only)) &&
        ev->midi_chan >= 0 && ev->midi_note >= 0 && !ev->is_drum) {
        int vel = ev->midi_only ? (int)lround(ev->gain * 127.0) : (int)fmax(1, ev->gain * 127.0);
        if (ev->midi_only) midi_notes_for_port(channels,count,ev->midi_note,vel,ev->midi_duration,ev->midi_port);
        else midi_note(ev->midi_chan, ev->midi_note, vel, (int)(ev->duration * 1000.0));
    }
    if (!ev->midi_only || ev->midi_chan < 0) return;
    if (ev->midi_has_prog) for (int ch=0;ch<count;ch++) midi_program_port(channels[ch],ev->midi_prog,ev->midi_port);
    if (ev->midi_has_sysex)
        midi_sysex_port(ev->midi_sysex_id, ev->midi_sysex_id_len, ev->midi_sysex, ev->midi_sysex_len,ev->midi_port);
    if (ev->midi_has_cc) for (int ch=0;ch<count;ch++) midi_cc_port(channels[ch],ev->midi_cc,ev->midi_ccv,ev->midi_port);
    if (ev->midi_nrpn_count) for (int ch=0;ch<count;ch++) midi_cc_batch_port(channels[ch],ev->midi_nrpn,ev->midi_nrpn_count,ev->midi_port);
    if (ev->midi_has_bend) for (int ch=0;ch<count;ch++) midi_bend_port(channels[ch],ev->midi_bend,ev->midi_port);
    if (ev->midi_has_touch) for (int ch=0;ch<count;ch++) midi_touch_port(channels[ch],ev->midi_touch,ev->midi_port);
    if (ev->midi_cycle_start) midi_transport_port(2,ev->midi_port);
    if (ev->midi_cmd) midi_transport_port(ev->midi_cmd,ev->midi_port);
    if (ev->midi_has_post_prog) for (int ch=0;ch<count;ch++) midi_program_port(channels[ch],ev->midi_post_prog,ev->midi_port);
    if (ev->midi_has_post_sysex) midi_sysex_port(ev->midi_post_sysex_id,ev->midi_post_sysex_id_len,ev->midi_post_sysex,ev->midi_post_sysex_len,ev->midi_port);
}

/* consumer thread */
static pthread_t consumer_tid, generator_tid;

/* Reserve native voice state before the next maximum-size render block.
   MIDI/OSC and history stay on their due-time path. Native state allocation
   happens here, outside both the audio callback and the queue lock. */
static int prepare_queued_audio(double now) {
    AudioEvent event; int found=0;
    pthread_mutex_lock(&qlock);
    for (QNode *node=qhead;node && node->ev.time<=now+.1;node=node->next) {
        if (!node->ev.generation || node->ev.audio_prepared || node->ev.csound_only || node->ev.osc_only || node->ev.midi_only) continue;
        node->ev.audio_prepared=1; event=node->ev; found=1;
        native_synth_retain(event.native_synth); stretch_retain(event.stretch_buffer);
        break;
    }
    pthread_mutex_unlock(&qlock);
    if (found) {
        audio_trigger_event(&event);
        native_synth_release(event.native_synth); stretch_release(event.stretch_buffer);
    }
    return found;
}

static void *consumer_thread(void *arg) {
    (void)arg;
    while (scheduler_running) {
        audio_report_errors();
        double now = audio_time_now();
        for (;;) {
            now=audio_time_now();
            pthread_mutex_lock(&qlock);
            QNode *n = qhead;
            if (n && n->ev.time <= now + 0.002) {
                AudioEvent ev = n->ev;
                qhead = n->next;
                qcount--;
                free(n);
                pthread_mutex_unlock(&qlock);
                if (ev.osc_only && !osc_output_send(&ev.osc,ev.time-audio_time_now()))
                    log_console("OSC: output send failed");
                if (!ev.audio_prepared) audio_trigger_event(&ev);
                native_synth_release(ev.native_synth);
                stretch_release(ev.stretch_buffer);
                /* Dominant MIDI combines with every external output but never
                   with a local voice: plain and midichan voices keep local
                   audio plus ALSA, while Csound and OSC stay silent unless
                   their own markers are also present. Extras (CC, program,
                   bend, touch, sysex, transport) fire only on dominant MIDI
                   haps, in web send order after the note. */
                dispatch_midi_event(&ev);
                if (!ev.control_only) {
                    NoteHist h;
                    h.t0 = ev.time;
                    h.dur = ev.duration > 0 ? ev.duration : 0.25;
                    h.midi = ev_display_midi(&ev);
                    h.is_drum = ev.is_drum;
                    h.scope_mask = ev.scope_mask; h.generation = ev.generation;
                    pthread_mutex_lock(&hist_lock);
                    note_hist[note_hist_pos] = h;
                    note_hist_pos = (note_hist_pos + 1) % NOTE_HIST_N;
                    if (note_hist_count < NOTE_HIST_N) note_hist_count++;
                    pthread_mutex_unlock(&hist_lock);
                }
            } else {
                pthread_mutex_unlock(&qlock);
                if (prepare_queued_audio(now)) continue;
                break;
            }
        }
        usleep(1000);
    }
    return NULL;
}

int scheduler_play_spans(double now, int *off, int *len, int max) {
    return scheduler_play_styles(now,off,len,NULL,NULL,max);
}

int scheduler_play_styles(double now, int *off, int *len, uint32_t *color, unsigned *flags, int max) {
    return scheduler_editor_play_styles(now,NULL,off,len,color,flags,max);
}

int scheduler_editor_play_styles(double now, const char *editor, int *off, int *len, uint32_t *color, unsigned *flags, int max) {
    if (!off || !len || max < 1 || !audio_is_playing()) return 0;
    if (color) memset(color,0,(size_t)max*sizeof(*color));
    if (flags) memset(flags,0,(size_t)max*sizeof(*flags));
    int n = 0;
    pthread_mutex_lock(&tracks_lock);
    for (int ti=0;ti<track_count && n<max;ti++) {
        Track *t=&tracks[ti];
        /* Local programs must still be the evaluated buffer. A room
           program's source is the slot composite; the editor is one slot,
           so the match lives in the style query. */
        if (t->javascript && t->active && !t->mute &&
            (editor || javascript_matches(t->javascript,current_code)))
            n+=javascript_editor_play_styles(t->javascript,editor,now,off+n,len+n,color?color+n:NULL,flags?flags+n:NULL,max-n);
    }
    pthread_mutex_unlock(&tracks_lock);
    return n;
}

/* tracks_lock held on entry and return. Match web Cyclist/zyklus: 50 ms
   query windows, a 100 ms driver with 100 ms overlap, 10 ms initial phase and
   100 ms output latency. Accepted audio/OSC/Csound events
   are never withdrawn by a control change. External tempo pivots at the next
   query boundary; event-level tempo pivots at its onset inside that window. */
/* One scheduled query window. Mirrors the loop body below; factored out so
   a staged activation can split a window across two programs. Returns the
   window end after callee adjustments. */
static double query_segment(JsProgram *program, double begin, double end,
    double limit, double now, double phase, int audible, unsigned generation,
    double *seconds, double *anchor_cycle, double *anchor_time,
    double *origin, int *event_tempo) {
    JsAudioClock clock={.seconds=*seconds,.anchor_cycle=*anchor_cycle,
        .anchor_time=*anchor_time,.end=end,.cycle_limit=limit,
        .has_cycle_limit=isfinite(limit)};
    /* Like Cyclist, an error in one callback must not stop the driver's
       later windows. Keep any tempo checkpoint already accepted. */
    if (program && phase>=now && audible && isfinite(*seconds))
        (void)js_audio_schedule_clock(program,&clock,begin,end,phase+.15,generation);
    if (clock.seconds!=*seconds || clock.anchor_cycle!=*anchor_cycle ||
        clock.anchor_time!=*anchor_time) *event_tempo=1;
    *seconds=clock.seconds;
    *anchor_cycle=clock.anchor_cycle;
    *anchor_time=clock.anchor_time;
    if (isfinite(*seconds)) *origin=*anchor_time-*anchor_cycle**seconds;
    return clock.end;
}

/* query_segment across queued room slider events. The value must change at
   the signed cycle, not at the next 50 ms window, so the window is cut at
   every queued cycle and the due events land between the segments. */
static double query_segment_sliders(JsProgram *program, double begin,
    double end, double limit, double now, double phase, int audible,
    unsigned generation, unsigned room_generation, int sliders_ready,
    double *seconds, double *anchor_cycle, double *anchor_time,
    double *origin, int *event_tempo) {
    double cursor=begin;
    while (cursor<end) {
        double boundary=sliders_ready ?
            slider_event_boundary(program,cursor,limit,room_generation) : limit;
        double cut=fmin(end,boundary);
        double previous_seconds=*seconds, previous_anchor=*anchor_time;
        double next=query_segment(program,cursor,cut,boundary,now,phase,
            audible,generation,
            seconds,anchor_cycle,anchor_time,origin,event_tempo);
        if (next<=cursor || next!=boundary) return fmax(cursor,next);
        cursor=next;
        if (*seconds!=previous_seconds || *anchor_time!=previous_anchor)
            end=fmin(limit,*anchor_cycle+(phase+.15-*anchor_time)/(*seconds));
    }
    return cursor;
}

/* Swap in the staged program. tracks_lock must be held. boundary is the
   audio time of the staged cycle under the current anchors. Refreshes the
   loop-local program handle and generation so querying continues on the
   new program in the same window. */
static void activate_staged_locked(JsProgram **program, unsigned *generation,
    unsigned *transport_revision, double boundary) {
    JsProgram *staged=tracks[0].pending;
    JsProgram *old=tracks[0].javascript;
    cJSON *meta=tracks[0].pending_metadata;
    unsigned seq=tracks[0].pending_seq;
    double cycle=tracks[0].pending_cycle;
    double tick=tracks[0].js_tick;
    tracks[0].pending=NULL;
    tracks[0].pending_metadata=NULL;
    event_queue_new_program(HUGE_VAL);
    javascript_free(*program);
    track_activate_locked(staged,meta,cycle,boundary,tick,1);
    javascript_free(old);
    *program=tracks[0].javascript;
    javascript_retain(*program);
    *generation=tracks[0].compile_generation;
    *transport_revision=tracks[0].transport_revision;
    log_console("collab: eval #%u live",seq);
}

static int schedule_live_javascript(double now) {
    if (track_count!=1 || (!tracks[0].javascript && !tracks[0].pending))
        return 0;
    if (!audio_is_playing()) return 1;
    /* M4 room-clock alignment (§8.4-8.6): one (m, a) pair per generator
       iteration while joined, both in microseconds so the fit skew rho
       is near 1. Once filters and epoch are ready the anchors derive
       from the room clock; each iteration then corrects the window
       against a_sch (dead band, capped slew, re-anchor). L_total is 0
       until output-latency plumbing lands. */
    if (collab_joined()) {
        unsigned gen=collab_membership_gen();
        if (gen!=collab_room_gen_seen) {
            /* New membership episode (join, switch, resume): the old
               room's cycle numbers must never be measured against the
               new room's epoch. Force a clean lock-in and scope the
               re-anchor stats to this room. */
            collab_room_gen_seen=gen;
            collab_steer_quiet_since=0.0;
            collab_steer_settled=0;
            tracks[0].collab_clock=0;
            schedule_collab_reanchors=0;
            schedule_reanchor_last_ms=0.0;
            cc_reanchor_log_done(&schedule_reanchor_log,now);
            collab_room_lock_fresh=1;
        }
        collab_clock_audio_sample((uint64_t)(now_seconds()*1000000.0),
            now*1000000.0);
    }
    else {
        collab_steer_quiet_since=0.0;
        collab_steer_settled=0;
        if (tracks[0].collab_clock) tracks[0].collab_clock=0;
    }
    Track *track=&tracks[0];
    if (track->js_seconds<=0) {
        if (!track->javascript) track->next_cycle=now+.11;
        track->js_seconds=audio_sec_per_cycle();
        track->js_origin=track->next_cycle-track->cycle_index*track->js_seconds;
        track->js_cursor=track->cycle_index;
        track->js_tick=now;
        track->js_anchor_cycle=track->js_cursor;
        track->js_anchor_time=track->next_cycle;
        track->js_phase=track->next_cycle-.1;
    }
    double initial_bpm=audio_get_bpm(), seconds=initial_bpm>0?240/initial_bpm:HUGE_VAL;
    /* Room-owned anchors win while aligned: the local tempo path would
       otherwise clobber the room mapping back every iteration. */
    if (!track->collab_clock && seconds!=track->js_seconds) {
        double boundary=track->js_phase+.1;
        if (isfinite(seconds)) track->js_origin=boundary-track->js_cursor*seconds;
        track->js_seconds=seconds;
        track->js_anchor_cycle=track->js_cursor;
        track->js_anchor_time=boundary;
    } else if (track->collab_clock) {
        seconds=track->js_seconds;
    }
    track->slider_revision=slider_revision();
    JsProgram *program=track->javascript;
    javascript_retain(program);
    unsigned generation=track->compile_generation;
    unsigned transport_revision=track->transport_revision;
    double origin=track->js_origin, begin=track->js_cursor, end=begin;
    double anchor_cycle=track->js_anchor_cycle, anchor_time=track->js_anchor_time;
    int event_tempo=0;
    double phase=track->js_phase;
    /* M4 anchor alignment + window correction (§8.5-8.6). Once the clock
       and audio fits plus the joined epoch are ready, jump to the room
       position (a fresh room also takes its own phase/js_tick at
       lock-in; continuing rooms leave timing untouched). Afterwards
       each iteration corrects the window against a_sch: dead band, capped
       slew of the window start, or re-anchor at the next integer cycle
       (also on tempo epochs). L_total is 0 until latency plumbing lands. */
    if (track->collab_clock || collab_joined()) {
        double cps=collab_room_cps_now();
        int trusted=collab_audio_trusted();
        /* A staged tempo change takes effect exactly at c_b; the
           correction below then re-anchors onto it. */
        if (trusted) collab_room_apply_staged();
        if (!track->collab_clock && trusted && cps>0 &&
            collab_steer_ready(now)) {
            double c_now=0.0, anchor=0.0, a_at=0.0;
            if (collab_room_cycle_now(&c_now) &&
                collab_audio_time_for_cycle(floor(c_now),collab_latency_total_us(),&a_at)) {
                double placed;
                double begin_was=begin;
                anchor=floor(c_now);
                seconds=1.0/cps;
                /* The cycle is the room tick. A mapping that places that
                   tick more than a second from the audio clock is not a
                   device delay: keep the tick and play it now. */
                placed=a_at+(c_now-anchor)*seconds;
                if (!isfinite(placed) || fabs(placed-now)>1.0)
                    a_at=now-(c_now-anchor)*seconds;
                anchor_cycle=anchor;
                anchor_time=a_at;
                origin=a_at-anchor*seconds;
                begin=end=c_now;
                if (!program || collab_room_lock_fresh) {
                    /* A fresh room needs its own phase even with a
                       program loaded: carrying the old room's phase
                       into the first correction measures stale cycle
                       numbers against the new epoch (a minutes-scale
                       phantom re-anchor). Snap here, uncounted, and
                       pre-ack the epoch so the first correction
                       measures the new mapping instead of snapping. */
                    phase=a_at+(c_now-anchor)*seconds;
                    track->js_tick=now;
                }
                track->collab_clock=1;
                audio_set_bpm(cps*240.0);
                if (collab_room_lock_fresh) {
                    /* A program staged before this lock-in (join
                       replay) carries a cycle number computed from the
                       old room's cursor. Rebase it into the new room's
                       frame so its activation does not teleport begin
                       back across rooms. */
                    if (track->pending)
                        track->pending_cycle+=c_now-begin_was;
                    collab_room_epoch_ack();
                    collab_room_lock_fresh=0;
                }
            }
        }
        if (track->collab_clock && trusted) {
            double a_target=0.0, slew=0.0, e_ms=0.0;
            int epoch_changed=collab_room_epoch_changed();
            int dec=CC_CORRECT_NONE;
            if (collab_audio_time_for_cycle(begin,collab_latency_total_us(),&a_target)) {
                e_ms=(phase-a_target)*1000.0;
                dec=collab_correct_window(e_ms,epoch_changed,&slew);
            }
            /* Local phase until the fit holds still. An absurd error or a
               tempo epoch still moves; a settling slew does not. */
            if (!collab_steer_ready(now) && !epoch_changed &&
                !cc_reanchor_absurd(e_ms))
                dec=CC_CORRECT_NONE;
            if (dec==CC_CORRECT_REANCHOR) {
                double anchor=floor(begin)+1.0, at=0.0;
                char line[128];
                int snapped=0;
                if (cc_reanchor_absurd(e_ms)) {
                    /* Lost sync (§8.6). The cycle comes from the room.
                       Adopting a scheduled time that is seconds away
                       rewinds the window and the catch-up then turns
                       that gap into millions of cycles. */
                    double c_now=0.0;
                    double rcps=collab_room_cps_now();
                    double was_begin=begin;
                    double mapped=origin+begin*seconds;
                    if (rcps>0 && collab_room_cycle_now(&c_now) &&
                        !epoch_changed && fabs(begin-c_now)<1.0 &&
                        fabs(phase-now)<=1.0 && isfinite(mapped) &&
                        fabs(mapped-phase)<=1.0) {
                        /* Already on the room tick at the audio clock.
                           Another snap would replay the same notes. */
                    } else if (rcps>0 && collab_room_cycle_now(&c_now)) {
                        double placed;
                        int have=collab_audio_time_for_cycle(floor(c_now),
                            collab_latency_total_us(),&at);
                        anchor=floor(c_now);
                        seconds=1.0/rcps;
                        placed=have?at+(c_now-anchor)*seconds:NAN;
                        if (!have || !isfinite(placed) || fabs(placed-now)>1.0)
                            at=now-(c_now-anchor)*seconds;
                        anchor_cycle=anchor;
                        anchor_time=at;
                        origin=at-anchor*seconds;
                        begin=end=anchor;
                        phase=at;
                        track->js_tick=at+.1;
                        track->js_origin=origin;
                        track->js_seconds=seconds;
                        track->js_anchor_cycle=anchor_cycle;
                        track->js_anchor_time=anchor_time;
                        track->js_cursor=begin;
                        track->js_phase=phase;
                        track->cycle_index=begin>=INT_MAX?INT_MAX:
                            begin<=0?0:(int)begin;
                        track->next_cycle=origin+track->cycle_index*seconds;
                        snapped=1;
                        snprintf(line,sizeof(line),
                            "re-acquired room cycle %.0f (was %+.0f ms off; "
                            "cursor was %.0f)",anchor,e_ms,was_begin);
                        reanchor_log_throttled(line,e_ms,now);
                    }
                } else if (collab_audio_time_for_cycle(anchor,
                        collab_latency_total_us(),&at)) {
                    double rcps=collab_room_cps_now();
                    if (rcps>0) seconds=1.0/rcps;
                    anchor_cycle=anchor;
                    anchor_time=at;
                    origin=at-anchor*seconds;
                    begin=end=anchor;
                    phase=at;
                    track->js_tick=at+.1;
                    snprintf(line,sizeof(line),"re-anchored by %.0f ms",
                        e_ms);
                    reanchor_log_throttled(line,e_ms,now);
                    snapped=1;
                }
                if (snapped) {
                    schedule_collab_reanchors++;
                    schedule_reanchor_last_ms=e_ms;
                }
                collab_room_epoch_ack();
            } else if (dec==CC_CORRECT_SLEW) {
                phase+=slew/1000.0;
                if (epoch_changed) collab_room_epoch_ack();
            } else if (epoch_changed) {
                double rcps=collab_room_cps_now();
                if (rcps>0) seconds=1.0/rcps;
                collab_room_epoch_ack();
            }
            /* A tempo epoch takes effect at the audio engine as well, so
               audio_get_bpm(), effect tempo and F4 agree with the room. */
            if (epoch_changed) {
                double rcps=collab_room_cps_now();
                if (rcps>0) audio_set_bpm(rcps*240.0);
            }
        }
    }
    if (!program && collab_joined() && !track->collab_clock)
        return 1;
    int query=now+1e-9>=track->js_tick;
    int room_clock=track->collab_clock;
    if (query) track->js_tick=now+.1;
    int audible=track->active && !track->mute;
    unsigned room_generation=slider_event_generation();
    int sliders_ready=!collab_joined() || (room_clock && collab_audio_trusted());
    pthread_mutex_unlock(&tracks_lock);
    if (query && phase<now) {
        double gap=now-phase;
        /* A stalled clock is not a backlog. Locally, jump the cycle to
           now. In a room the cycle is the room tick: rebase the audio
           anchor and leave the tick where it is. Dividing a bad latency
           by the cycle length is what teleports the cursor. */
        if (gap>1.0) {
            phase=now;
            if (isfinite(seconds) && seconds>0.0) {
                /* A room stall must not walk the cycle forward. A shorter
                   gap is the normal 100 ms phase lead; rebasing that
                   makes every tick look 100 ms late and re-anchors
                   forever, so the pattern never stays scheduled. */
                if (room_clock) origin=phase-begin*seconds;
                else begin=(now-origin)/seconds;
            }
            end=begin;
        } else {
            double missed=ceil(gap/.05);
            begin+=missed*.05/seconds; end=begin; phase+=missed*.05;
        }
    }
    while (query && phase<now+.2-1e-9) {
        double pending_cycle=0, boundary=0, window_end;
        unsigned pending_seq=0;
        int have_pending=0, split=0;
        pthread_mutex_lock(&tracks_lock);
        int current=track_count==1 && tracks[0].compile_generation==generation && tracks[0].transport_revision==transport_revision;
        have_pending=current && tracks[0].pending!=NULL;
        if (have_pending) {
            pending_cycle=tracks[0].pending_cycle;
            pending_seq=tracks[0].pending_seq;
        }
        pthread_mutex_unlock(&tracks_lock);
        if (!current) break;
        /* Late path: the staged cycle is already behind the query cursor,
           so the whole window belongs to the new program. */
        if (have_pending && pending_cycle<=begin) {
            pthread_mutex_lock(&tracks_lock);
            if (track_count!=1 || tracks[0].compile_generation!=generation ||
                tracks[0].transport_revision!=transport_revision) {
                pthread_mutex_unlock(&tracks_lock);
                break;
            }
            if (tracks[0].pending && tracks[0].pending_seq==pending_seq &&
                tracks[0].pending_cycle==pending_cycle) {
                boundary=isfinite(seconds)?anchor_time+(pending_cycle-anchor_cycle)*seconds:anchor_time;
                activate_staged_locked(&program,&generation,
                    &transport_revision,boundary);
            }
            pthread_mutex_unlock(&tracks_lock);
            have_pending=0;
        }
        phase=round(phase*10000)/10000;
        end=begin+.05/seconds;
        window_end=end;
        /* Split path: the staged cycle falls inside this window. The head
           queries the old program, then the tail queries the new one. */
        split=have_pending && begin<pending_cycle && pending_cycle<end;
        if (split) window_end=pending_cycle;
        end=query_segment_sliders(program,begin,window_end,
            have_pending?pending_cycle:HUGE_VAL,now,phase,audible,
            generation,room_generation,sliders_ready,&seconds,&anchor_cycle,
            &anchor_time,&origin,&event_tempo);
        if (have_pending && begin<pending_cycle && end==pending_cycle) {
            pthread_mutex_lock(&tracks_lock);
            if (track_count!=1 || tracks[0].compile_generation!=generation ||
                tracks[0].transport_revision!=transport_revision ||
                !tracks[0].pending || tracks[0].pending_seq!=pending_seq ||
                tracks[0].pending_cycle!=pending_cycle) {
                pthread_mutex_unlock(&tracks_lock);
                if (isfinite(seconds)) phase+=(end-begin)*seconds;
                begin=end;
                break;
            }
            boundary=isfinite(seconds)?anchor_time+(pending_cycle-anchor_cycle)*seconds:anchor_time;
            activate_staged_locked(&program,&generation,
                &transport_revision,boundary);
            pthread_mutex_unlock(&tracks_lock);
            if (end<window_end+.05/seconds && end<pending_cycle+.05/seconds) {
                double tail_end=begin+.05/seconds;
                if (tail_end<end) tail_end=end;
                end=query_segment_sliders(program,end,tail_end,HUGE_VAL,now,
                    phase,audible,generation,room_generation,sliders_ready,
                    &seconds,&anchor_cycle,&anchor_time,&origin,
                    &event_tempo);
            }
        }
        begin=end; phase+=.05;
    }
    if (isfinite(seconds)) javascript_update_visuals(program,now,origin,seconds);
    javascript_free(program);
    pthread_mutex_lock(&tracks_lock);
    if (track_count==1 && tracks[0].compile_generation==generation &&
        tracks[0].transport_revision==transport_revision) {
        tracks[0].js_origin=origin; tracks[0].js_seconds=seconds;
        tracks[0].js_anchor_cycle=anchor_cycle;
        tracks[0].js_anchor_time=anchor_time; tracks[0].js_phase=phase;
        if (event_tempo && audio_get_bpm()==initial_bpm) audio_set_bpm(240/seconds);
        tracks[0].js_cursor=end;
        tracks[0].cycle_index=tracks[0].js_cursor>=INT_MAX?INT_MAX:tracks[0].js_cursor<=0?0:(int)floor(tracks[0].js_cursor);
        tracks[0].next_cycle=isfinite(seconds)?origin+tracks[0].cycle_index*seconds:phase+.1;
    }
    return 1;
}

static void *generator_thread(void *arg) {
    (void)arg;
    // align start
    scheduler_start_time = audio_time_now();
    while (scheduler_running) {
        pthread_mutex_lock(&tracks_lock);
        double now = audio_time_now();
        if (schedule_live_javascript(now)) {
            pthread_mutex_unlock(&tracks_lock);
            if (song_on && song_ntracks>1) {
                if (song_hold || song_advance_at<=0) song_advance_at=now+audio_sec_per_cycle();
                if (now>=song_advance_at) { scheduler_song_step(); song_advance_at=now+audio_sec_per_cycle(); }
            }
            usleep(5000); continue;
        }
        pthread_mutex_unlock(&tracks_lock);
        usleep(5000);
    }
    return NULL;
}

void scheduler_init(void) {
    prep_pool_start(0,0);
    scheduler_running = 1;
    pthread_create(&consumer_tid, NULL, consumer_thread, NULL);
    pthread_create(&generator_tid, NULL, generator_thread, NULL);
}
void scheduler_shutdown(void) {
    scheduler_running = 0;
    pthread_join(consumer_tid, NULL);
    pthread_join(generator_tid, NULL);
    prep_pool_stop();
    osc_output_shutdown();
    javascript_release_csound_session();
    pthread_mutex_lock(&tracks_lock);
    song_clear_all();
    free(song_tracks);
    song_tracks = NULL;
    song_cap = 0;
    pthread_mutex_unlock(&tracks_lock);
}
void scheduler_start(void) {
    if (!scheduler_running) scheduler_init();
}
void scheduler_transport_set(int on) {
    pthread_mutex_lock(&tracks_lock);
    int was=audio_is_playing();
    audio_toggle_play(on);
    if (!on || !was) {
        double now=audio_time_now();
        for (int i=0;i<track_count;i++) if (tracks[i].javascript ||
            tracks[i].pending) {
            Track *track=&tracks[i];
            track->transport_revision++;
            track->js_cursor=track->js_anchor_cycle=0;
            track->cycle_index=0;
            track->js_phase=on?round((now+.01)*10000)/10000:0;
            track->js_anchor_time=track->js_phase+.1;
            track->js_origin=track->js_anchor_time;
            track->js_tick=on?now:HUGE_VAL;
            track->js_seconds=audio_sec_per_cycle();
            track->next_cycle=on?track->js_origin:0;
        }
    }
    pthread_mutex_unlock(&tracks_lock);
}
void scheduler_stop(void) {
    scheduler_shutdown();
    event_queue_clear();
}
