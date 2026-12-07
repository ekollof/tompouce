/* Jam Mode shared-document bundle test (docs/multiplayer.md §9).
 *
 * Loads js/dist/collab.js plus js/test-collab-sync.mjs into a raw
 * QuickJS runtime — the same engine (thirdparty/quickjs) the C code
 * embeds — and checks the scenario's self-reported result. This pins
 * the Yjs wrapper's QuickJS compatibility (no WebCrypto, no timers)
 * and the §10.4 kind=4 primitives (stateVector/diff/svOfUpdate/merge).
 * A second phase drives the same flow through the collab_doc C host
 * (byte offsets, multibyte text, error paths).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "quickjs.h"
#include "collab_doc.h"

static void test_c_api(void);

#ifndef TOMPOUCE_COLLAB_JS
#define TOMPOUCE_COLLAB_JS "js/dist/collab.js"
#endif
#ifndef TOMPOUCE_COLLAB_SYNC_TEST
#define TOMPOUCE_COLLAB_SYNC_TEST "js/test-collab-sync.mjs"
#endif

static char *slurp(const char *path) {
    FILE *f;
    long n;
    char *text;
    size_t got;
    f=fopen(path,"rb");
    if (!f) {
        fprintf(stderr,"collab doc FAILED: cannot open %s\n",path);
        exit(1);
    }
    if (fseek(f,0,SEEK_END)!=0) {
        fclose(f);
        fprintf(stderr,"collab doc FAILED: cannot seek %s\n",path);
        exit(1);
    }
    n=ftell(f);
    if (n<0 || (unsigned long)n>64u*1024u*1024u) {
        fclose(f);
        fprintf(stderr,"collab doc FAILED: bad size %s\n",path);
        exit(1);
    }
    rewind(f);
    text=malloc((size_t)n+1);
    if (!text) {
        fclose(f);
        fprintf(stderr,"collab doc FAILED: oom\n");
        exit(1);
    }
    got=fread(text,1,(size_t)n,f);
    fclose(f);
    if (got!=(size_t)n) {
        free(text);
        fprintf(stderr,"collab doc FAILED: short read %s\n",path);
        exit(1);
    }
    text[n]=0;
    return text;
}

static size_t test_varuint(uint8_t *out, size_t at, uint32_t value) {
    do {
        uint8_t byte=(uint8_t)(value&0x7fu);
        value>>=7;
        if (value) byte|=0x80;
        out[at++]=byte;
    } while (value);
    return at;
}
static size_t test_awareness_update(uint8_t *out, size_t cap,
    uint32_t client, const char *state) {
    size_t len=strlen(state), at=0;
    assert(cap>=len+16);
    at=test_varuint(out,at,1);
    at=test_varuint(out,at,client);
    at=test_varuint(out,at,1);
    at=test_varuint(out,at,(uint32_t)len);
    memcpy(out+at,state,len);
    return at+len;
}

static void fail_exception(JSContext *ctx, const char *what) {
    JSValue error=JS_GetException(ctx);
    const char *message=JS_ToCString(ctx,error);
    fprintf(stderr,"collab doc FAILED: %s: %s\n",what,
        message?message:"(no message)");
    if (message) JS_FreeCString(ctx,message);
    JS_FreeValue(ctx,error);
    exit(1);
}

static void run_file(JSContext *ctx, const char *path, const char *name) {
    char *text=slurp(path);
    size_t length=strlen(text);
    JSValue result=JS_Eval(ctx,text,length,name,
        JS_EVAL_TYPE_GLOBAL);
    free(text);
    if (JS_IsException(result)) fail_exception(ctx,name);
    JS_FreeValue(ctx,result);
}

int main(void) {
    JSRuntime *runtime=JS_NewRuntime();
    JSContext *ctx;
    JSValue global, result;
    const char *text;
    if (!runtime) {
        fprintf(stderr,"collab doc FAILED: no runtime\n");
        return 1;
    }
    ctx=JS_NewContext(runtime);
    if (!ctx) {
        fprintf(stderr,"collab doc FAILED: no context\n");
        JS_FreeRuntime(runtime);
        return 1;
    }
    run_file(ctx,TOMPOUCE_COLLAB_JS,"collab.js");
    run_file(ctx,TOMPOUCE_COLLAB_SYNC_TEST,"test-collab-sync.mjs");
    global=JS_GetGlobalObject(ctx);
    result=JS_GetPropertyStr(ctx,global,"__collabTestResult");
    JS_FreeValue(ctx,global);
    if (JS_IsException(result)) fail_exception(ctx,"result");
    text=JS_ToCString(ctx,result);
    if (!text || strcmp(text,"collab sync ok")!=0) {
        fprintf(stderr,"collab doc FAILED: bad result %s\n",
            text?text:"(null)");
        if (text) JS_FreeCString(ctx,text);
        JS_FreeValue(ctx,result);
        JS_FreeContext(ctx);
        JS_FreeRuntime(runtime);
        return 1;
    }
    JS_FreeCString(ctx,text);
    JS_FreeValue(ctx,result);
    JS_FreeContext(ctx);
    JS_FreeRuntime(runtime);
    printf("collab doc sync ok\n");
    test_c_api();
    printf("collab doc host ok\n");
    return 0;
}

/* Same sync flow through the C host: byte offsets, multibyte text,
   boundary snapping, error paths. Slots 5/6 stand in for two replicas
   (the kind=4 merge/diff path needs no network). */
static void test_c_api(void) {
    char err[256];
    uint8_t *update=NULL, *other=NULL, *snap=NULL, *sv=NULL, *diff=NULL;
    size_t update_len=0, other_len=0, snap_len=0, sv_len=0, diff_len=0;
    char *text=NULL, *deltas=NULL, *states=NULL, *changes=NULL;
    assert(cd_open(err,sizeof(err)));
    assert(cd_is_open());
    assert(cd_open(err,sizeof(err))); /* idempotent */
    assert(cd_slot_create(5,err,sizeof(err)));
    assert(cd_slot_create(6,err,sizeof(err)));
    /* Local edit on 5 ("hello "), relayed to 6. */
    assert(cd_apply_local(5,0,0,"hello ",&update,&update_len,err,
        sizeof(err)));
    assert(update && update_len>0);
    assert(cd_apply_remote(6,update,update_len,&deltas,err,sizeof(err)));
    assert(deltas && !strcmp(deltas,"[{\"insert\":\"hello \"}]"));
    free(deltas);
    deltas=NULL;
    free(update);
    update=NULL;
    text=cd_text(5,err,sizeof(err));
    assert(text && !strcmp(text,"hello "));
    free(text);
    text=cd_text(6,err,sizeof(err));
    assert(text && !strcmp(text,"hello "));
    free(text);
    /* Multibyte on fresh slots: 'a' + emoji (4B/2u) + 'b' (6B/4u).
       Byte range [2,5) starts inside the emoji and snaps down to [1,5). */
    assert(cd_slot_create(10,err,sizeof(err)));
    assert(cd_slot_create(11,err,sizeof(err)));
    assert(cd_apply_local(10,0,0,"a\360\237\230\200b",&update,&update_len,
        err,sizeof(err)));
    assert(update && update_len>0);
    assert(cd_apply_remote(11,update,update_len,&deltas,err,sizeof(err)));
    free(update);
    update=NULL;
    free(deltas);
    deltas=NULL;
    text=cd_text(11,err,sizeof(err));
    assert(text && !strcmp(text,"a\360\237\230\200b"));
    free(text);
    assert(cd_apply_local(10,2,5,"X",&update,&update_len,err,sizeof(err)));
    assert(update && update_len>0);
    text=cd_text(10,err,sizeof(err));
    assert(text && !strcmp(text,"aXb"));
    free(text);
    assert(cd_apply_remote(11,update,update_len,&deltas,err,sizeof(err)));
    free(update);
    update=NULL;
    text=cd_text(11,err,sizeof(err));
    assert(text && !strcmp(text,"aXb"));
    free(text);
    assert(deltas && !strcmp(deltas,
        "[{\"retain\":1},{\"delete\":4},{\"insert\":\"X\"}]"));
    free(deltas);
    deltas=NULL;
    /* Out-of-range clamps to the end instead of failing. */
    assert(cd_apply_local(10,1000000,1000000,"!",&update,&update_len,err,
        sizeof(err)));
    assert(update && update_len>0);
    free(update);
    update=NULL;
    text=cd_text(10,err,sizeof(err));
    assert(text && !strcmp(text,"aXb!"));
    free(text);
    /* A supplementary character starts in the last byte of a vector.
       Snap the edit inside it and count the continuation into the tail. */
    assert(cd_slot_create(14,err,sizeof(err)));
    assert(cd_slot_create(15,err,sizeof(err)));
    assert(cd_apply_local(14,0,0,"012345678901234567890123456789a"
        "\360\237\230\200" "tail",&update,&update_len,err,sizeof(err)));
    assert(cd_apply_remote(15,update,update_len,NULL,err,sizeof(err)));
    free(update);
    assert(cd_apply_local(14,33,36,"X",&update,&update_len,err,sizeof(err)));
    assert(cd_apply_remote(15,update,update_len,&deltas,err,sizeof(err)));
    assert(deltas && !strcmp(deltas,
        "[{\"retain\":31},{\"delete\":5},{\"insert\":\"X\"}]"));
    free(deltas);
    deltas=NULL;
    free(update);
    update=NULL;
    text=cd_text(14,err,sizeof(err));
    assert(text && !strcmp(text,"012345678901234567890123456789aXail"));
    free(text);
    text=cd_text(15,err,sizeof(err));
    assert(text && !strcmp(text,"012345678901234567890123456789aXail"));
    free(text);
    assert(cd_slot_drop(14));
    assert(cd_slot_drop(15));
    /* kind=4 path: diff of 5 against 6's vector heals a lagging slot. */
    assert(cd_apply_local(5,0,0,">> ",NULL,NULL,err,sizeof(err)));
    assert(cd_state_vector(6,&sv,&sv_len,err,sizeof(err)));
    assert(sv && sv_len>0);
    assert(cd_diff(5,sv,sv_len,&diff,&diff_len,err,sizeof(err)));
    assert(diff && diff_len>0);
    free(sv);
    sv=NULL;
    assert(cd_apply_remote(6,diff,diff_len,&deltas,err,sizeof(err)));
    free(diff);
    diff=NULL;
    free(deltas);
    deltas=NULL;
    text=cd_text(6,err,sizeof(err));
    assert(text && !strcmp(text,">> hello "));
    free(text);
    /* svOfUpdate + mergeUpdates: merged history from clock 0 covers the
       replica fully, so diffing against it is a no-op. (svOfUpdate only
       counts clock-0-anchored structs, which is exactly what a snapshot
       plus its log tail provides; incremental-only merges yield an
       empty vector and therefore a harmless superset diff.) */
    assert(cd_snapshot(5,&snap,&snap_len,err,sizeof(err)));
    assert(snap && snap_len>0);
    assert(cd_apply_local(5,0,0,"A",&update,&update_len,err,sizeof(err)));
    assert(cd_apply_local(5,0,0,"B",&other,&other_len,err,sizeof(err)));
    {
        const uint8_t *parts[3]={snap,update,other};
        const size_t lens[3]={snap_len,update_len,other_len};
        uint8_t *merged=NULL;
        size_t merged_len=0;
        assert(cd_merge_updates(parts,lens,3,&merged,&merged_len,err,
            sizeof(err)));
        assert(merged && merged_len>0);
        assert(cd_slot_create(12,err,sizeof(err)));
        assert(cd_apply_remote(12,merged,merged_len,&deltas,err,
            sizeof(err)));
        free(deltas);
        deltas=NULL;
        text=cd_text(12,err,sizeof(err));
        assert(text && !strcmp(text,"BA>> hello "));
        free(text);
        assert(cd_sv_of_update(merged,merged_len,&sv,&sv_len,err,
            sizeof(err)));
        assert(sv && sv_len>0);
        free(merged);
        assert(cd_diff(12,sv,sv_len,&diff,&diff_len,err,sizeof(err)));
        assert(diff && diff_len<=2);
        free(sv);
        sv=NULL;
        assert(cd_slot_create(13,err,sizeof(err)));
        assert(cd_apply_remote(13,diff,diff_len,&deltas,err,sizeof(err)));
        free(diff);
        diff=NULL;
        free(deltas);
        deltas=NULL;
        text=cd_text(13,err,sizeof(err));
        assert(text && !strcmp(text,""));
        free(text);
    }
    free(update);
    update=NULL;
    free(other);
    other=NULL;
    free(snap);
    snap=NULL;
    /* Snapshot restores a fresh slot. */
    assert(cd_snapshot(5,&snap,&snap_len,err,sizeof(err)));
    assert(snap && snap_len>0);
    assert(cd_slot_create(7,err,sizeof(err)));
    assert(cd_apply_remote(7,snap,snap_len,&deltas,err,sizeof(err)));
    free(snap);
    snap=NULL;
    free(deltas);
    deltas=NULL;
    text=cd_text(7,err,sizeof(err));
    assert(text && !strcmp(text,"BA>> hello "));
    free(text);
    /* Undo/redo roundtrip; empty undo is NULL. */
    assert(cd_slot_create(8,err,sizeof(err)));
    assert(cd_apply_local(8,0,0,"abc",NULL,NULL,err,sizeof(err)));
    assert(cd_undo(8,&update,&update_len,err,sizeof(err)));
    assert(update);
    free(update);
    update=NULL;
    text=cd_text(8,err,sizeof(err));
    assert(text && !strcmp(text,""));
    free(text);
    assert(cd_redo(8,&update,&update_len,err,sizeof(err)));
    assert(update);
    free(update);
    update=NULL;
    text=cd_text(8,err,sizeof(err));
    assert(text && !strcmp(text,"abc"));
    free(text);
    assert(cd_slot_create(9,err,sizeof(err)));
    assert(cd_undo(9,&update,&update_len,err,sizeof(err)));
    assert(!update && !update_len);
    /* Awareness roundtrip between two replica slots. */
    assert(cd_awareness_client(5)!=0);
    assert(cd_awareness_set(5,"{\"nick\":\"ann\"}",&update,&update_len,err,
        sizeof(err)));
    assert(update && update_len>0);
    assert(cd_awareness_apply(6,update,update_len,&changes,err,
        sizeof(err)));
    free(update);
    update=NULL;
    assert(changes && strstr(changes,"\"added\""));
    free(changes);
    changes=NULL;
    assert(cd_awareness_states(6,&states,err,sizeof(err)));
    assert(states && strstr(states,"\"ann\""));
    free(states);
    states=NULL;
    /* Checked wire application binds one client id, rejects a different
       author identity and validates the whole update before mutation. */
    {
        uint32_t client=0, other=0, expected=0;
        uint8_t *other_update=NULL, high_update[64];
        size_t other_len=0, high_len=0;
        char *before=NULL;
        assert(cd_slot_create(12,err,sizeof(err)));
        assert(cd_awareness_client(12)!=cd_awareness_client(5));
        assert(cd_awareness_set(12,"{\"nick\":\"mallory\"}",&other_update,
            &other_len,err,sizeof(err)));
        assert(cd_awareness_set(5,"{\"nick\":\"ann\"}",&update,&update_len,
            err,sizeof(err)));
        assert(cd_awareness_apply_checked(6,update,update_len,NULL,&client,
            NULL,err,sizeof(err)));
        assert(client!=0);
        /* Trailing bytes are rejected before apply. */
        {
            uint8_t *bad=malloc(update_len+1);
            assert(bad);
            memcpy(bad,update,update_len);
            bad[update_len]=0;
            assert(!cd_awareness_apply_checked(6,bad,update_len+1,
                &client,NULL,NULL,err,sizeof(err)));
            free(bad);
        }
        assert(!cd_awareness_apply_checked(6,other_update,other_len,
            &client,NULL,NULL,err,sizeof(err)));
        assert(cd_awareness_states(6,&before,err,sizeof(err)));
        assert(before && !strstr(before,"mallory"));
        free(before);
        before=NULL;
        free(other_update);
        other_update=NULL;
        free(update);
        update=NULL;
        assert(cd_awareness_set(5,"null",&update,&update_len,err,
            sizeof(err)));
        assert(cd_awareness_apply_checked(6,update,update_len,&client,
            &other,NULL,err,sizeof(err)));
        assert(other==client);
        free(update);
        update=NULL;
        assert(cd_awareness_states(6,&states,err,sizeof(err)));
        assert(states && !strstr(states,"\"ann\""));
        free(states);
        states=NULL;
        /* Client ids are full u32 values, not signed host integers. */
        expected=0xfedcba98u;
        high_len=test_awareness_update(high_update,sizeof(high_update),
            expected,"{\"nick\":\"wide\"}");
        assert(cd_awareness_apply_checked(6,high_update,high_len,NULL,
            &other,NULL,err,sizeof(err)));
        assert(other==expected);
        other=expected;
        assert(cd_awareness_apply_checked(6,high_update,high_len,&other,
            &other,NULL,err,sizeof(err)));
        assert(other==expected);
        other=expected-1;
        assert(!cd_awareness_apply_checked(6,high_update,high_len,&other,
            NULL,NULL,err,sizeof(err)));
    }
    /* Room-wide presence uses its own doc and can be reset independently. */
    assert(cd_awareness_reset(err,sizeof(err)));
    assert(cd_awareness_set(CD_AWARENESS_SLOT,"{\"nick\":\"room\"}",
        &update,&update_len,err,sizeof(err)));
    assert(update && update_len>0);
    free(update);
    update=NULL;
    assert(cd_awareness_states(CD_AWARENESS_SLOT,&states,err,sizeof(err)));
    assert(states && strstr(states,"\"room\""));
    free(states);
    states=NULL;
    assert(cd_awareness_reset(err,sizeof(err)));
    assert(cd_awareness_states(CD_AWARENESS_SLOT,&states,err,sizeof(err)));
    assert(states && !strstr(states,"\"room\""));
    free(states);
    states=NULL;
    /* A malformed local state is rejected without replacing the old one. */
    assert(!cd_awareness_set(CD_AWARENESS_SLOT,"{\"nick\":\"x\",\"bad\":1}",
        &update,&update_len,err,sizeof(err)));
    assert(!update && !update_len);
    /* An empty state vector means "diff the whole doc", which is what a
       reconnect uses when the director lost its opaque store. */
    assert(cd_slot_create(9,err,sizeof(err)));
    if (!cd_diff(9,NULL,0,&diff,&diff_len,err,sizeof(err))) {
        fprintf(stderr,"empty-doc diff failed: %s\n",err);
        abort();
    }
    assert(diff && diff_len==2 && diff[0]==0 && diff[1]==0);
    free(diff);
    diff=NULL;
    assert(cd_slot_create(13,err,sizeof(err)));
    if (!cd_diff(5,NULL,0,&diff,&diff_len,err,sizeof(err))) {
        fprintf(stderr,"empty-vector diff failed: %s\n",err);
        abort();
    }
    assert(diff && diff_len>0);
    assert(cd_apply_remote(13,diff,diff_len,&deltas,err,sizeof(err)));
    free(diff);
    diff=NULL;
    free(deltas);
    deltas=NULL;
    text=cd_text(13,err,sizeof(err));
    {
        char *source=cd_text(5,err,sizeof(err));
        assert(text && source && !strcmp(text,source));
        free(source);
    }
    free(text);
    text=NULL;
    /* Error paths: bad slot, garbage update, missing vector, closed. */
    assert(!cd_apply_local(99,0,0,"x",&update,&update_len,err,sizeof(err)));
    assert(!update);
    {
        static const uint8_t garbage[16]={1,2,3,4,5,6,7,8,9,10,11,12,13,
            14,15,16};
        assert(!cd_apply_remote(5,garbage,sizeof(garbage),&deltas,err,
            sizeof(err)));
        assert(!deltas);
    }
    assert(!cd_diff(5,NULL,1,&diff,&diff_len,err,sizeof(err)));
    assert(!diff);
    assert(!cd_slot_drop(99));
    /* Deadline quarantine: a tiny per-call budget interrupts a large
       update, marks only that slot, and an explicit create recovers it. */
    {
        size_t big=256u*1024u;
        char *blob=malloc(big+1);
        uint8_t *quarantine_update=NULL;
        size_t quarantine_len=0;
        const uint8_t *parts[32];
        size_t lens[32], i;
        uint8_t *merged=NULL;
        size_t merged_len=0;
        assert(blob);
        memset(blob,'x',big);
        blob[big]=0;
        assert(cd_slot_create(12,err,sizeof(err)));
        assert(cd_apply_local(12,0,0,"valid replay fixture",&quarantine_update,
            &quarantine_len,err,sizeof(err)));
        for (i=0;i<32;i++) {
            parts[i]=quarantine_update;
            lens[i]=quarantine_len;
        }
        cd_set_budget_seconds(0.000000001);
        assert(!cd_merge_updates(parts,lens,32,&merged,&merged_len,err,
            sizeof(err)));
        assert(!merged && !cd_slot_quarantined(12));
        free(quarantine_update);
        quarantine_update=NULL;
        cd_set_budget_seconds(0.05);
        for (i=0;i<32;i++) {
            assert(cd_apply_local(12,0,0,"snapshot fixture",
                &quarantine_update,&quarantine_len,err,sizeof(err)));
            free(quarantine_update);
        }
        cd_set_budget_seconds(0.000000001);
        assert(!cd_snapshot(12,&quarantine_update,&quarantine_len,err,
            sizeof(err)));
        assert(!quarantine_update && !cd_slot_quarantined(12));
        cd_set_budget_seconds(0.05);
        assert(cd_slot_create(12,err,sizeof(err)));
        cd_set_budget_seconds(0.000000001);
        (void)cd_apply_local(12,0,0,blob,&quarantine_update,
            &quarantine_len,err,sizeof(err));
        assert(cd_slot_quarantined(12));
        assert(!cd_text(12,err,sizeof(err)));
        assert(strstr(err,"quarantined")!=NULL);
        cd_set_budget_seconds(0.05);
        assert(cd_slot_create(12,err,sizeof(err)));
        assert(!cd_slot_quarantined(12));
        assert(cd_apply_local(12,0,0,"ok",&quarantine_update,
            &quarantine_len,err,sizeof(err)));
        free(quarantine_update);
        free(blob);
        printf("collab doc quarantine ok\n");
    }
    cd_close();
    assert(!cd_is_open());
    assert(!cd_apply_local(5,0,0,"x",&update,&update_len,err,sizeof(err)));
    assert(!update);
    assert(cd_text(5,err,sizeof(err))==NULL);
    assert(cd_awareness_client(5)==0);
    assert(cd_open(err,sizeof(err)));
    assert(cd_slot_create(5,err,sizeof(err)));
    text=cd_text(5,err,sizeof(err));
    assert(text && !strcmp(text,""));
    free(text);
    cd_close();
}
