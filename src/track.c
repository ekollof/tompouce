#include "track.h"
#include "websamp.h"
#include "audio.h"
#include "scheduler.h"
#include "slider.h"
#include <ctype.h>
#include <limits.h>
#include <stdatomic.h>

Track tracks[MAX_TRACKS];
int track_count = 0;
pthread_mutex_t tracks_lock = PTHREAD_MUTEX_INITIALIZER;
static char current_code_empty[] = "";
char *current_code = current_code_empty;
static atomic_int track_remote_program;

int track_remote_program_active(void) {
    return atomic_load(&track_remote_program);
}

int current_code_set(const char *s) {
    if (!s) s = "";
    if (s == current_code) return 1;
    size_t n = strlen(s);
    if (n > (size_t)INT_MAX) return 0;
    char *p = malloc(n + 1);
    if (!p) return 0;
    memcpy(p, s, n + 1);
    if (current_code != current_code_empty) free(current_code);
    current_code = p;
    return 1;
}

static void free_tracks(void) {
    for (int i=0;i<track_count;i++) {
        javascript_free(tracks[i].javascript);
        javascript_free(tracks[i].pending);
        cJSON_Delete(tracks[i].pending_metadata);
    }
    track_count=0;
}

int track_load_from_code(const char *code_buf) {
    if (!code_buf) code_buf = "";
    if (strlen(code_buf) > (size_t)INT_MAX) {
        log_console("code exceeds the editor offset limit");
        return 0;
    }
    JsProgram *program = NULL;
    cJSON *metadata = NULL;
    {
        char error[512];
        pthread_mutex_lock(&tracks_lock);
        JsProgram *previous=track_count==1?tracks[0].javascript:NULL;
        javascript_retain(previous);
        pthread_mutex_unlock(&tracks_lock);
        program = javascript_compile_from(code_buf,audio_get_bpm(),previous,&metadata,error,sizeof(error));
        if (program && !javascript_prepare_csound_from(program,metadata,previous,error,sizeof(error))) {
            javascript_free(program); program = NULL;
            cJSON_Delete(metadata); metadata = NULL;
        }
        javascript_free(previous);
        if (!program) {
            pthread_mutex_lock(&tracks_lock);
            int stored = current_code_set(code_buf);
            pthread_mutex_unlock(&tracks_lock);
            if (!stored) log_console("out of memory");
            else log_console("JavaScript: %s (keeping the last playable pattern)",error);
            return 0;
        }
        char *samples = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(metadata,"samples"));
        websamp_load_arguments(samples);
        free(samples);
    }
    pthread_mutex_lock(&tracks_lock);
    if (!current_code_set(code_buf)) {
        pthread_mutex_unlock(&tracks_lock);
        javascript_free(program);
        cJSON_Delete(metadata);
        log_console("out of memory");
        return 0;
    }
    double now=audio_time_now(), music_cursor=0, tick=now;
    double boundary=round((now+.01)*10000)/10000+.1;
    int replace_javascript=track_count==1 && tracks[0].javascript;
    int continuous=replace_javascript && audio_is_playing() && tracks[0].js_seconds>0;
    if (continuous) {
        music_cursor=tracks[0].js_cursor;
        boundary=tracks[0].js_phase+.1;
        tick=tracks[0].js_tick;
        if (boundary<now+.05) {
            music_cursor+=(now+.1-boundary)/tracks[0].js_seconds;
            boundary=now+.1; tick=now;
        }
    }
    free_tracks();
    /* Web output has already accepted these notes. Replacing a pattern, even
       after Stop, invalidates producers without withdrawing committed audio. */
    if (replace_javascript) event_queue_new_program(HUGE_VAL);
    else event_queue_clear();
    track_activate_locked(program,metadata,music_cursor,boundary,tick,0);
    pthread_mutex_unlock(&tracks_lock);
    if (!continuous) scheduler_song_sync();
    log_console("Loaded JavaScript/Strudel pattern, bpm %.0f",audio_get_bpm());
    return 1;
}

/* Shared activation: swap in program/metadata at the given cursor. The
   caller must hold tracks_lock; the program must be prepared (compile,
   csound, samples) off the audio callback, and ownership transfers here.
   keep_state preserves the local monitor and transport state across a room
   activation; the immediate path resets it exactly as before. A superseded
   staged program is dropped. */
void track_activate_locked(JsProgram *program, cJSON *metadata,
    double music_cursor, double boundary, double tick, int keep_state) {
    int mute=0, solo=0, active=1, transport_revision=0;
    if (keep_state && track_count==1) {
        mute=tracks[0].mute;
        solo=tracks[0].solo;
        active=tracks[0].active;
        transport_revision=tracks[0].transport_revision;
    }
    if (track_count==1 && tracks[0].pending) {
        javascript_free(tracks[0].pending);
        cJSON_Delete(tracks[0].pending_metadata);
    }
    audio_set_csound(javascript_csound(program));
    audio_set_reference_mode(1);
    javascript_activate_sliders(program);
    Track *t = &tracks[0];
    memset(t,0,sizeof(*t));
    t->slider_revision=slider_revision();
    t->javascript = program;
    atomic_store(&track_remote_program,javascript_uses_remote_profile(program));
    const cJSON *visuals = cJSON_GetObjectItemCaseSensitive(metadata,"visuals");
    t->visual_requests = cJSON_IsNumber(visuals) ? visuals->valueint & 3 : 0;
    t->compile_generation = event_queue_generation();
    t->mute=mute;
    t->solo=solo;
    t->active = active;
    t->transport_revision=transport_revision;
    t->collab_clock=keep_state;
    snprintf(t->keyword,sizeof(t->keyword),"javascript");
    track_count = 1;
    const cJSON *tempo = cJSON_GetObjectItemCaseSensitive(metadata,"bpm");
    if (cJSON_IsNumber(tempo) && isfinite(tempo->valuedouble)) audio_set_bpm(tempo->valuedouble);
    t->js_seconds=audio_sec_per_cycle();
    t->js_cursor=music_cursor; t->js_origin=isfinite(t->js_seconds)?boundary-music_cursor*t->js_seconds:boundary; t->js_tick=tick;
    t->js_anchor_cycle=music_cursor;
    t->js_anchor_time=boundary; t->js_phase=boundary-.1;
    t->cycle_index=music_cursor>=INT_MAX?INT_MAX:music_cursor<=0?0:(int)floor(music_cursor);
    t->next_cycle=isfinite(t->js_seconds)?t->js_origin+t->cycle_index*t->js_seconds:boundary;
    cJSON_Delete(metadata);
}

int track_stage_program(JsProgram *program, cJSON *metadata,
    double activate_cycle, unsigned eval_seq) {
    if (!program || !isfinite(activate_cycle)) return 0;
    char *samples=cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(metadata,"samples"));
    pthread_mutex_lock(&tracks_lock);
    if (track_count>1) {
        pthread_mutex_unlock(&tracks_lock);
        free(samples);
        return 0;
    }
    websamp_stage_arguments(samples);
    free(samples);
    if (track_count==0) {
        memset(&tracks[0],0,sizeof(tracks[0]));
        tracks[0].active=1;
        tracks[0].compile_generation=event_queue_generation();
        track_count=1;
    }
    if (tracks[0].pending) {
        javascript_free(tracks[0].pending);
        cJSON_Delete(tracks[0].pending_metadata);
    }
    tracks[0].pending=program;
    tracks[0].pending_metadata=metadata;
    tracks[0].pending_cycle=activate_cycle;
    tracks[0].pending_seq=eval_seq;
    pthread_mutex_unlock(&tracks_lock);
    return 1;
}

int track_apply_sample_catalogs(const JsProgram *program, const cJSON *calls,
    const cJSON *catalogs) {
    pthread_mutex_lock(&tracks_lock);
    int current=track_count==1 && program &&
        program==(tracks[0].pending?tracks[0].pending:tracks[0].javascript);
    if (current) websamp_apply_catalogs(calls,catalogs);
    pthread_mutex_unlock(&tracks_lock);
    return current;
}

void track_clear_pending(void) {
    pthread_mutex_lock(&tracks_lock);
    if (track_count==1 && tracks[0].pending) {
        javascript_free(tracks[0].pending);
        cJSON_Delete(tracks[0].pending_metadata);
        tracks[0].pending=NULL;
        tracks[0].pending_metadata=NULL;
    }
    pthread_mutex_unlock(&tracks_lock);
}
