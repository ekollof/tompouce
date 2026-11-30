/* Jam Mode shared-document bundle test (docs/multiplayer.md §9).
 *
 * Loads js/dist/collab.js plus js/test-collab-sync.mjs into a raw
 * QuickJS runtime — the same engine (thirdparty/quickjs) the C code
 * embeds — and checks the scenario's self-reported result. This pins
 * the Yjs wrapper's QuickJS compatibility (no WebCrypto, no timers)
 * and the §10.4 kind=4 primitives (stateVector/diff/svOfUpdate/merge).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "quickjs.h"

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
    return 0;
}
