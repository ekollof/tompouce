#include "collab_doc.h"
#include "collab_proto.h"
#include "common.h"
#include "collab.inc"
#include <cjson/cJSON.h>
#include <quickjs.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
/* Jam Mode shared-document host (docs/multiplayer.md §9, §18).
   Dedicated long-lived QuickJS realm for js/dist/collab.js (embedded
   above): one Y.Doc per slot id. Public entry points set a wall-clock
   budget; inputs are size-capped upstream (control frames 16 KiB, binary
   payloads 64 KiB, snapshots/logs 1 MiB), and the realm has a 32 MiB
   heap cap. Single-threaded: call only from the collab poll context. */

#define CD_MEMORY_LIMIT (32u*1024u*1024u)
#define CD_BUDGET_SECONDS 0.05
#define CD_OPEN_BUDGET_SECONDS 2.0
#define CD_BUDGET_MAX 10.0

static JSRuntime *cd_runtime=NULL;
static JSContext *cd_context=NULL;
static double cd_deadline=0.0;
static double cd_budget=CD_BUDGET_SECONDS;
static int cd_active_slot=-1;
static int cd_quarantine[CP_SLOTS_MAX];

static int cd_interrupted(JSRuntime *runtime, void *opaque) {
    (void)runtime;
    (void)opaque;
    if (now_seconds()>cd_deadline) {
        if (cd_active_slot>=0 && cd_active_slot<CP_SLOTS_MAX)
            cd_quarantine[cd_active_slot]=1;
        return 1;
    }
    return 0;
}
static void cd_fail(char *err, size_t errlen, const char *what) {
    if (err && errlen>0) {
        snprintf(err,errlen,"%s",what);
        err[errlen-1]=0;
    }
}
static int cd_check_slot(int slot, char *err, size_t errlen) {
    if (slot<0 || slot>=CP_SLOTS_MAX) {
        cd_fail(err,errlen,"collab doc: bad slot");
        return 0;
    }
    cd_active_slot=slot;
    if (cd_quarantine[slot]) {
        cd_fail(err,errlen,
            "collab doc: slot quarantined; recreate from a snapshot");
        return 0;
    }
    return 1;
}
static int cd_check_awareness_slot(int slot, char *err, size_t errlen) {
    if (slot!=CD_AWARENESS_SLOT && !cd_check_slot(slot,err,errlen))
        return 0;
    cd_active_slot=-1;
    return 1;
}
static int cd_require_open(char *err, size_t errlen) {
    if (!cd_runtime || !cd_context) {
        cd_fail(err,errlen,"collab doc: not open");
        return 0;
    }
    return 1;
}
/* ---- UTF-8 <-> UTF-16 bookkeeping (§9.4, §9.5) ----
   JS counts UTF-16 units; malformed bytes count as one unit each (never
   split, never overrun). */
static size_t cd_ascii_prefix(const char *s, size_t nbytes) {
    size_t i=0;
#if defined(__SSE2__)
    while (nbytes-i>=16) {
        __m128i block=_mm_loadu_si128((const __m128i_u *)(s+i));
        unsigned high=(unsigned)_mm_movemask_epi8(block);
        if (high) return i+(size_t)__builtin_ctz(high);
        i+=16;
    }
#endif
    while (i<nbytes && (unsigned char)s[i]<0x80) i++;
    return i;
}
static size_t cd_utf8_units(const char *s, size_t nbytes) {
    size_t i=0, units=0;
    while (i<nbytes) {
        unsigned char c=(unsigned char)s[i];
        size_t need=1;
        int units_here=1;
        if (c<0x80) {
            size_t ascii=cd_ascii_prefix(s+i,nbytes-i);
            i+=ascii;
            units+=ascii;
            continue;
        } else if ((c&0xe0)==0xc0) {
            need=2;
        } else if ((c&0xf0)==0xe0) {
            need=3;
        } else if ((c&0xf8)==0xf0) {
            need=4;
            units_here=2;
        } else {
            i++;
            units++;
            continue;
        }
        if (need>1) {
            size_t k;
            int valid=1;
            if (i+need>nbytes) valid=0;
            for (k=1;valid && k<need;k++)
                if ((((unsigned char)s[i+k])&0xc0)!=0x80) valid=0;
            if (!valid) {
                i++;
                units++;
                continue;
            }
        }
        i+=need;
        units+=(size_t)units_here;
    }
    return units;
}
static size_t cd_unit_to_byte(const char *s, size_t nbytes, size_t unit) {
    size_t i=0, u=0;
    while (i<nbytes && u<unit) {
        unsigned char c=(unsigned char)s[i];
        size_t need=1;
        int units_here=1;
        if (c<0x80) {
            size_t limit=nbytes-i<unit-u?nbytes-i:unit-u;
            size_t ascii=cd_ascii_prefix(s+i,limit);
            i+=ascii;
            u+=ascii;
            continue;
        } else if ((c&0xe0)==0xc0) {
            need=2;
        } else if ((c&0xf0)==0xe0) {
            need=3;
        } else if ((c&0xf8)==0xf0) {
            need=4;
            units_here=2;
        } else {
            i++;
            u++;
            continue;
        }
        if (need>1) {
            size_t k;
            int valid=1;
            if (i+need>nbytes) valid=0;
            for (k=1;valid && k<need;k++)
                if ((((unsigned char)s[i+k])&0xc0)!=0x80) valid=0;
            if (!valid) {
                i++;
                u++;
                continue;
            }
        }
        i+=need;
        u+=(size_t)units_here;
    }
    return i;
}
static size_t cd_snap_boundary(const char *s, size_t nbytes, size_t pos) {
    if (pos>nbytes) pos=nbytes;
    while (pos>0 && (((unsigned char)s[pos])&0xc0)==0x80) pos--;
    return pos;
}
/* ---- QuickJS bridge ---- */
static int cd_take_exception(JSContext *ctx, JSValue error, char *err,
    size_t errlen) {
    const char *message;
    if (JS_IsException(error)) error=JS_GetException(ctx);
    message=JS_ToCString(ctx,error);
    if (message) {
        char detail[256];
        snprintf(detail,sizeof(detail),"collab doc: %.200s",message);
        JS_FreeCString(ctx,message);
        cd_fail(err,errlen,detail);
    } else {
        if (JS_HasException(ctx)) JS_FreeValue(ctx,JS_GetException(ctx));
        cd_fail(err,errlen,"collab doc: JS exception");
    }
    JS_FreeValue(ctx,error);
    return 0;
}
/* Calls __collab[method](...); returns the result (caller frees) or
   JS_UNDEFINED with *failed set and err filled. */
static JSValue cd_call(const char *method, int argc, JSValueConst *argv,
    char *err, size_t errlen, int *failed) {
    JSContext *ctx=cd_context;
    JSValue global, holder, func, result;
    *failed=1;
    global=JS_GetGlobalObject(ctx);
    holder=JS_GetPropertyStr(ctx,global,"__collab");
    JS_FreeValue(ctx,global);
    if (JS_IsException(holder)) {
        cd_take_exception(ctx,holder,err,errlen);
        return JS_UNDEFINED;
    }
    if (!JS_IsObject(holder)) {
        JS_FreeValue(ctx,holder);
        cd_fail(err,errlen,"collab doc: __collab missing");
        return JS_UNDEFINED;
    }
    func=JS_GetPropertyStr(ctx,holder,method);
    if (JS_IsException(func)) {
        JS_FreeValue(ctx,holder);
        cd_take_exception(ctx,func,err,errlen);
        return JS_UNDEFINED;
    }
    if (!JS_IsFunction(ctx,func)) {
        JS_FreeValue(ctx,func);
        JS_FreeValue(ctx,holder);
        cd_fail(err,errlen,"collab doc: method missing");
        return JS_UNDEFINED;
    }
    result=JS_Call(ctx,func,holder,argc,argv);
    JS_FreeValue(ctx,func);
    JS_FreeValue(ctx,holder);
    if (JS_IsException(result)) {
        cd_take_exception(ctx,result,err,errlen);
        return JS_UNDEFINED;
    }
    *failed=0;
    return result;
}
static char *cd_call_json(const char *method, int argc, JSValueConst *argv,
    char *err, size_t errlen) {
    JSContext *ctx=cd_context;
    JSValue result, json, stringify, flat;
    int failed=0;
    const char *text;
    char *copy=NULL;
    result=cd_call(method,argc,argv,err,errlen,&failed);
    if (failed) {
        JS_FreeValue(ctx,result);
        return NULL;
    }
    {
        JSValue global=JS_GetGlobalObject(ctx);
        json=JS_GetPropertyStr(ctx,global,"JSON");
        JS_FreeValue(ctx,global);
    }
    if (JS_IsException(json)) {
        cd_take_exception(ctx,json,err,errlen);
        JS_FreeValue(ctx,result);
        return NULL;
    }
    stringify=JS_GetPropertyStr(ctx,json,"stringify");
    JS_FreeValue(ctx,json);
    if (JS_IsException(stringify) || !JS_IsFunction(ctx,stringify)) {
        if (JS_IsException(stringify))
            cd_take_exception(ctx,stringify,err,errlen);
        else {
            JS_FreeValue(ctx,stringify);
            cd_fail(err,errlen,"collab doc: no JSON");
        }
        JS_FreeValue(ctx,result);
        return NULL;
    }
    flat=JS_Call(ctx,stringify,stringify,1,(JSValueConst *)&result);
    JS_FreeValue(ctx,stringify);
    JS_FreeValue(ctx,result);
    if (JS_IsException(flat)) {
        cd_take_exception(ctx,flat,err,errlen);
        return NULL;
    }
    text=JS_ToCString(ctx,flat);
    JS_FreeValue(ctx,flat);
    if (text) {
        size_t n=strlen(text);
        copy=malloc(n+1);
        if (copy) memcpy(copy,text,n+1);
        JS_FreeCString(ctx,text);
    }
    if (!copy) cd_fail(err,errlen,"collab doc: oom");
    return copy;
}
static int cd_take_bytes(JSContext *ctx, JSValue value, uint8_t **out,
    size_t *len_out) {
    size_t byte_offset=0, byte_length=0, bytes_per_element=0;
    JSValue view=JS_GetTypedArrayBuffer(ctx,value,&byte_offset,
        &byte_length,&bytes_per_element);
    uint8_t *base;
    size_t total;
    uint8_t *copy;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!JS_IsException(view)) {
        base=JS_GetArrayBuffer(ctx,&total,view);
        if (base && byte_offset<=total && byte_length<=total-byte_offset) {
            if (byte_length==0 || !out) {
                if (len_out) *len_out=byte_length;
                JS_FreeValue(ctx,view);
                return 1;
            }
            copy=malloc(byte_length);
            JS_FreeValue(ctx,view);
            if (!copy) return 0;
            memcpy(copy,base+byte_offset,byte_length);
            *out=copy;
            if (len_out) *len_out=byte_length;
            return 1;
        }
        JS_FreeValue(ctx,view);
        return 0;
    }
    JS_FreeValue(ctx,view);
    base=JS_GetArrayBuffer(ctx,&total,value);
    if (!base) return 0;
    if (total==0 || !out) {
        if (len_out) *len_out=total;
        return 1;
    }
    copy=malloc(total);
    if (!copy) return 0;
    memcpy(copy,base,total);
    *out=copy;
    if (len_out) *len_out=total;
    return 1;
}
static char *cd_take_string(JSContext *ctx, JSValue value) {
    const char *text=JS_ToCString(ctx,value);
    char *copy;
    size_t n;
    if (!text) return NULL;
    n=strlen(text);
    copy=malloc(n+1);
    if (copy) memcpy(copy,text,n+1);
    JS_FreeCString(ctx,text);
    return copy;
}
static JSValue cd_bytes_arg(JSContext *ctx, const uint8_t *data, size_t len) {
    static const uint8_t empty[1]={0};
    if (!data) data=empty;
    return JS_NewArrayBufferCopy(ctx,data,len);
}
/* ---- public API ---- */
int cd_open(char *err, size_t errlen) {
    JSValue result;
    int failed=0;
    if (cd_runtime && cd_context) return 1;
    cd_close();
    cd_runtime=JS_NewRuntime();
    if (!cd_runtime) {
        cd_fail(err,errlen,"collab doc: no runtime");
        return 0;
    }
    JS_SetMemoryLimit(cd_runtime,CD_MEMORY_LIMIT);
    JS_SetMaxStackSize(cd_runtime,1024*1024);
    JS_SetInterruptHandler(cd_runtime,cd_interrupted,NULL);
    cd_context=JS_NewContext(cd_runtime);
    if (!cd_context) {
        cd_fail(err,errlen,"collab doc: no context");
        cd_close();
        return 0;
    }
    cd_deadline=now_seconds()+CD_OPEN_BUDGET_SECONDS;
    /* QuickJS's lexer reads one byte past the supplied length. The
       generated array is not NUL-terminated and its neighbour in the
       binary can be any byte, so evaluate a padded copy. */
    {
        char *source=calloc((size_t)collab_js_bundle_len+4,1);
        if (!source) {
            cd_fail(err,errlen,"collab doc: oom");
            cd_close();
            return 0;
        }
        memcpy(source,collab_js_bundle,collab_js_bundle_len);
        result=JS_Eval(cd_context,source,collab_js_bundle_len,"collab.js",
            JS_EVAL_TYPE_GLOBAL);
        free(source);
    }
    if (JS_IsException(result)) {
        cd_take_exception(cd_context,result,err,errlen);
        cd_close();
        return 0;
    }
    JS_FreeValue(cd_context,result);
    /* Spot-check the API surface (missing method = stale bundle). */
    {
        JSValue global=JS_GetGlobalObject(cd_context);
        JSValue holder=JS_GetPropertyStr(cd_context,global,"__collab");
        JSValue fn;
        int present=0;
        JS_FreeValue(cd_context,global);
        if (!JS_IsException(holder) && JS_IsObject(holder)) {
            fn=JS_GetPropertyStr(cd_context,holder,"applyLocal");
            present=JS_IsFunction(cd_context,fn);
            JS_FreeValue(cd_context,fn);
        } else if (JS_IsException(holder)) {
            JS_FreeValue(cd_context,holder);
            holder=JS_UNDEFINED;
        }
        JS_FreeValue(cd_context,holder);
        if (!present) {
            cd_fail(err,errlen,"collab doc: bundle lacks __collab");
            cd_close();
            return 0;
        }
    }
    (void)failed;
    return 1;
}
void cd_close(void) {
    if (cd_context) {
        JS_FreeContext(cd_context);
        cd_context=NULL;
    }
    if (cd_runtime) {
        JS_FreeRuntime(cd_runtime);
        cd_runtime=NULL;
    }
    memset(cd_quarantine,0,sizeof(cd_quarantine));
    cd_active_slot=-1;
    cd_budget=CD_BUDGET_SECONDS;
}
void cd_set_budget_seconds(double seconds) {
    if (seconds>0.0 && seconds<=CD_BUDGET_MAX) cd_budget=seconds;
}
int cd_slot_quarantined(int slot) {
    return slot>=0 && slot<CP_SLOTS_MAX?cd_quarantine[slot]:0;
}
int cd_is_open(void) {
    return cd_runtime!=NULL && cd_context!=NULL;
}
int cd_slot_create(int slot, char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0;
    if (slot<0 || slot>=CP_SLOTS_MAX) {
        cd_fail(err,errlen,"collab doc: bad slot");
        return 0;
    }
    /* An explicit create is the snapshot/resync recovery path: clear the
       quarantine before recreating the doc. */
    cd_quarantine[slot]=0;
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return 0;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    result=cd_call("create",1,(JSValueConst *)&arg,err,errlen,&failed);
    JS_FreeValue(cd_context,arg);
    JS_FreeValue(cd_context,result);
    return !failed;
}
int cd_slot_drop(int slot) {
    JSValue arg,result;
    int failed=0;
    char dummy[1];
    if (slot<0 || slot>=CP_SLOTS_MAX || !cd_runtime || !cd_context)
        return 0;
    cd_quarantine[slot]=0;
    cd_active_slot=slot;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    result=cd_call("drop",1,(JSValueConst *)&arg,dummy,0,&failed);
    JS_FreeValue(cd_context,arg);
    JS_FreeValue(cd_context,result);
    return !failed;
}
int cd_apply_local(int slot, size_t a_byte, size_t b_byte,
    const char *text_utf8, uint8_t **update_out, size_t *update_len_out,
    char *err, size_t errlen) {
    JSValue args[4],result;
    JSContext *ctx=cd_context;
    size_t a_unit, b_unit;
    int failed=0;
    if (update_out) *update_out=NULL;
    if (update_len_out) *update_len_out=0;
    if (!text_utf8) text_utf8="";
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return 0;
    cd_deadline=now_seconds()+cd_budget;
    /* Clamp and snap the byte range against the current text first. */
    {
        JSValue text_arg,text_result;
        const char *text_str;
        text_arg=JS_NewInt32(ctx,slot);
        text_result=cd_call("text",1,(JSValueConst *)&text_arg,err,
            errlen,&failed);
        JS_FreeValue(ctx,text_arg);
        if (failed) {
            JS_FreeValue(ctx,text_result);
            return 0;
        }
        text_str=JS_ToCString(ctx,text_result);
        if (!text_str) {
            JS_FreeValue(ctx,text_result);
            cd_fail(err,errlen,"collab doc: oom");
            return 0;
        }
        size_t current_len=strlen(text_str);
        a_byte=cd_snap_boundary(text_str,current_len,a_byte);
        b_byte=cd_snap_boundary(text_str,current_len,b_byte);
        if (b_byte<a_byte) b_byte=a_byte;
        a_unit=cd_utf8_units(text_str,a_byte);
        b_unit=a_unit+cd_utf8_units(text_str+a_byte,b_byte-a_byte);
        JS_FreeCString(ctx,text_str);
        JS_FreeValue(ctx,text_result);
    }
    args[0]=JS_NewInt32(ctx,slot);
    args[1]=JS_NewInt32(ctx,(int32_t)a_unit);
    args[2]=JS_NewInt32(ctx,(int32_t)b_unit);
    args[3]=JS_NewString(ctx,text_utf8);
    if (JS_IsException(args[3])) {
        JS_FreeValue(ctx,args[0]);
        JS_FreeValue(ctx,args[1]);
        JS_FreeValue(ctx,args[2]);
        JS_FreeValue(ctx,args[3]);
        cd_fail(err,errlen,"collab doc: bad text");
        return 0;
    }
    result=cd_call("applyLocal",4,(JSValueConst *)args,err,errlen,&failed);
    JS_FreeValue(ctx,args[0]);
    JS_FreeValue(ctx,args[1]);
    JS_FreeValue(ctx,args[2]);
    JS_FreeValue(ctx,args[3]);
    if (failed) {
        JS_FreeValue(ctx,result);
        return 0;
    }
    if (!cd_take_bytes(ctx,result,update_out,update_len_out)) {
        JS_FreeValue(ctx,result);
        cd_fail(err,errlen,"collab doc: bad update");
        return 0;
    }
    JS_FreeValue(ctx,result);
    return 1;
}
int cd_apply_remote(int slot, const uint8_t *update, size_t len,
    char **deltas_json_out, char *err, size_t errlen) {
    JSValue args[2],result,json,stringify,delta_str;
    JSContext *ctx=cd_context;
    const char *parsed_text;
    char *pre_text=NULL;
    cJSON *ops=NULL,*walk=NULL,*op=NULL;
    size_t unit_pos=0,byte_pos=0,pre_len=0;
    int failed=0;
    if (deltas_json_out) *deltas_json_out=NULL;
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return 0;
    if (!update || !len) {
        cd_fail(err,errlen,"collab doc: empty update");
        return 0;
    }
    cd_deadline=now_seconds()+cd_budget;
    /* Snapshot the pre-image for UTF-16->byte conversion first. */
    {
        char *text=cd_text(slot,err,errlen);
        if (!text) return 0;
        pre_text=text;
        pre_len=strlen(text);
    }
    args[0]=JS_NewInt32(ctx,slot);
    args[1]=cd_bytes_arg(ctx,update,len);
    result=cd_call("applyRemote",2,(JSValueConst *)args,err,errlen,
        &failed);
    JS_FreeValue(ctx,args[0]);
    JS_FreeValue(ctx,args[1]);
    if (failed) {
        JS_FreeValue(ctx,result);
        free(pre_text);
        return 0;
    }
    /* Stringify the delta array through the realm's JSON. */
    {
        JSValue global=JS_GetGlobalObject(ctx);
        json=JS_GetPropertyStr(ctx,global,"JSON");
        JS_FreeValue(ctx,global);
        if (JS_IsException(json)) {
            cd_take_exception(ctx,json,err,errlen);
            JS_FreeValue(ctx,result);
            free(pre_text);
            return 0;
        }
        stringify=JS_GetPropertyStr(ctx,json,"stringify");
        JS_FreeValue(ctx,json);
        if (JS_IsException(stringify) ||
            !JS_IsFunction(ctx,stringify)) {
            if (!JS_IsException(stringify)) JS_FreeValue(ctx,stringify);
            else cd_take_exception(ctx,stringify,err,errlen);
            JS_FreeValue(ctx,result);
            free(pre_text);
            if (!err || !errlen || !err[0]) cd_fail(err,errlen,
                "collab doc: no JSON");
            return 0;
        }
        delta_str=JS_Call(ctx,stringify,json,1,(JSValueConst *)&result);
        JS_FreeValue(ctx,stringify);
        JS_FreeValue(ctx,result);
        if (JS_IsException(delta_str)) {
            cd_take_exception(ctx,delta_str,err,errlen);
            free(pre_text);
            return 0;
        }
        parsed_text=JS_ToCString(ctx,delta_str);
        JS_FreeValue(ctx,delta_str);
        if (!parsed_text) {
            free(pre_text);
            cd_fail(err,errlen,"collab doc: oom");
            return 0;
        }
    }
    ops=cJSON_Parse(parsed_text);
    JS_FreeCString(ctx,parsed_text);
    if (!ops || !cJSON_IsArray(ops)) {
        cJSON_Delete(ops);
        free(pre_text);
        cd_fail(err,errlen,"collab doc: bad deltas");
        return 0;
    }
    /* Flatten the per-event batches into a single op list, converting
       retain/delete runs from UTF-16 units to bytes against the
       pre-image; inserts are already UTF-8. */
    walk=cJSON_CreateArray();
    if (!walk) {
        cJSON_Delete(ops);
        free(pre_text);
        cd_fail(err,errlen,"collab doc: oom");
        return 0;
    }
    cJSON_ArrayForEach(op,ops) {
        const cJSON *item=NULL;
        if (!cJSON_IsArray(op)) goto fail;
        cJSON_ArrayForEach(item,op) {
        const cJSON *retain=cJSON_GetObjectItemCaseSensitive(item,"retain");
        const cJSON *insert=cJSON_GetObjectItemCaseSensitive(item,"insert");
        const cJSON *erase=cJSON_GetObjectItemCaseSensitive(item,"delete");
        cJSON *entry=cJSON_CreateObject();
        if (!entry) goto fail;
        if (cJSON_IsNumber(retain) && retain->valuedouble>=0) {
            size_t units=(size_t)retain->valuedouble;
            size_t start=byte_pos;
            size_t end=cd_unit_to_byte(pre_text,pre_len,unit_pos+units);
            unit_pos+=units;
            byte_pos=end;
            if (!cJSON_AddNumberToObject(entry,"retain",(double)(end-start))) {
                cJSON_Delete(entry);
                goto fail;
            }
        } else if (cJSON_IsString(insert) && insert->valuestring) {
            if (!cJSON_AddStringToObject(entry,"insert",insert->valuestring)) {
                cJSON_Delete(entry);
                goto fail;
            }
        } else if (cJSON_IsNumber(erase) && erase->valuedouble>=0) {
            size_t units=(size_t)erase->valuedouble;
            size_t start=byte_pos;
            size_t end=cd_unit_to_byte(pre_text,pre_len,unit_pos+units);
            unit_pos+=units;
            byte_pos=end;
            if (!cJSON_AddNumberToObject(entry,"delete",(double)(end-start))) {
                cJSON_Delete(entry);
                goto fail;
            }
        } else {
            cJSON_Delete(entry);
            goto fail;
        }
        cJSON_AddItemToArray(walk,entry);
        }
    }
    {
        char *flat=cJSON_PrintUnformatted(walk);
        cJSON_Delete(ops);
        cJSON_Delete(walk);
        free(pre_text);
        if (!flat) {
            cd_fail(err,errlen,"collab doc: oom");
            return 0;
        }
        if (deltas_json_out) *deltas_json_out=flat;
        else free(flat);
        return 1;
    }
fail:
    cJSON_Delete(ops);
    cJSON_Delete(walk);
    free(pre_text);
    cd_fail(err,errlen,"collab doc: bad deltas");
    return 0;
}
char *cd_text(int slot, char *err, size_t errlen) {
    JSValue arg,result;
    char *text;
    int failed=0;
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return NULL;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    result=cd_call("text",1,(JSValueConst *)&arg,err,errlen,&failed);
    JS_FreeValue(cd_context,arg);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return NULL;
    }
    text=cd_take_string(cd_context,result);
    JS_FreeValue(cd_context,result);
    if (!text) cd_fail(err,errlen,"collab doc: oom");
    return text;
}
static int cd_take_slot_bytes(const char *method, int slot, uint8_t **out,
    size_t *len_out, char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return 0;
    /* Snapshot and state-vector encoding only read the live document. */
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    result=cd_call(method,1,(JSValueConst *)&arg,err,errlen,&failed);
    JS_FreeValue(cd_context,arg);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad bytes");
    return ok;
}
int cd_snapshot(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen) {
    return cd_take_slot_bytes("snapshot",slot,out,len_out,err,errlen);
}
int cd_state_vector(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen) {
    return cd_take_slot_bytes("stateVector",slot,out,len_out,err,errlen);
}
int cd_sv_of_update(const uint8_t *update, size_t len, uint8_t **out,
    size_t *len_out, char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_require_open(err,errlen)) return 0;
    if (!update || !len) {
        cd_fail(err,errlen,"collab doc: empty update");
        return 0;
    }
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=cd_bytes_arg(cd_context,update,len);
    result=cd_call("svOfUpdate",1,(JSValueConst *)&arg,err,errlen,&failed);
    JS_FreeValue(cd_context,arg);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad vector");
    return ok;
}
int cd_merge_updates(const uint8_t **updates, const size_t *lens, size_t n,
    uint8_t **out, size_t *len_out, char *err, size_t errlen) {
    JSValue list,result,item;
    size_t i;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_require_open(err,errlen)) return 0;
    if (!updates || !lens || !n) {
        cd_fail(err,errlen,"collab doc: nothing to merge");
        return 0;
    }
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    list=JS_NewArray(cd_context);
    if (JS_IsException(list)) {
        cd_take_exception(cd_context,list,err,errlen);
        return 0;
    }
    for (i=0;i<n;i++) {
        if (!updates[i] || !lens[i]) {
            JS_FreeValue(cd_context,list);
            cd_fail(err,errlen,"collab doc: empty update");
            return 0;
        }
        item=cd_bytes_arg(cd_context,updates[i],lens[i]);
        if (JS_IsException(item) ||
            JS_SetPropertyUint32(cd_context,list,(uint32_t)i,item)<0) {
            cd_take_exception(cd_context,JS_EXCEPTION,err,errlen);
            JS_FreeValue(cd_context,list);
            if (err && errlen && !err[0])
                cd_fail(err,errlen,"collab doc: oom");
            return 0;
        }
    }
    result=cd_call("mergeUpdates",1,(JSValueConst *)&list,err,errlen,
        &failed);
    JS_FreeValue(cd_context,list);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad merge");
    return ok;
}
int cd_diff(int slot, const uint8_t *sv, size_t svlen, uint8_t **out,
    size_t *len_out, char *err, size_t errlen) {
    JSValue args[2],result;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return 0;
    /* NULL with length zero is the empty state vector: a reconnecting
       client whose director lost the store must diff its whole local doc.
       Yjs encodes that vector as one zero byte (not a zero-length array). */
    if (!sv && svlen!=0) {
        cd_fail(err,errlen,"collab doc: missing state vector");
        return 0;
    }
    if (svlen==0) {
        static const uint8_t empty_vector[1]={0};
        sv=empty_vector;
        svlen=sizeof(empty_vector);
    }
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewInt32(cd_context,slot);
    args[1]=cd_bytes_arg(cd_context,sv,svlen);
    result=cd_call("diff",2,(JSValueConst *)args,err,errlen,&failed);
    JS_FreeValue(cd_context,args[0]);
    JS_FreeValue(cd_context,args[1]);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad diff");
    return ok;
}
static int cd_undo_redo(int slot, int redo, uint8_t **out, size_t *len_out,
    char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_check_slot(slot,err,errlen) || !cd_require_open(err,errlen))
        return 0;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    result=cd_call(redo?"redo":"undo",1,(JSValueConst *)&arg,err,errlen,
        &failed);
    JS_FreeValue(cd_context,arg);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    if (JS_IsNull(result)) {
        JS_FreeValue(cd_context,result);
        return 1;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad undo");
    return ok;
}
int cd_undo(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen) {
    return cd_undo_redo(slot,0,out,len_out,err,errlen);
}
int cd_redo(int slot, uint8_t **out, size_t *len_out, char *err,
    size_t errlen) {
    return cd_undo_redo(slot,1,out,len_out,err,errlen);
}
int cd_awareness_set(int slot, const char *json_state, uint8_t **out,
    size_t *len_out, char *err, size_t errlen) {
    JSValue args[2],result,parsed;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_check_awareness_slot(slot,err,errlen) ||
        !cd_require_open(err,errlen)) return 0;
    if (!json_state) json_state="null";
    if (strnlen(json_state,17u*1024u)>16u*1024u) {
        cd_fail(err,errlen,"collab doc: awareness state too large");
        return 0;
    }
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewInt32(cd_context,slot);
    parsed=JS_ParseJSON(cd_context,json_state,strlen(json_state),"<state>");
    if (JS_IsException(parsed)) {
        cd_take_exception(cd_context,parsed,err,errlen);
        JS_FreeValue(cd_context,args[0]);
        return 0;
    }
    args[1]=parsed;
    result=cd_call("awarenessSet",2,(JSValueConst *)args,err,errlen,
        &failed);
    JS_FreeValue(cd_context,args[0]);
    JS_FreeValue(cd_context,args[1]);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad awareness");
    return ok;
}
static int cd_awareness_apply_mode(int slot, const uint8_t *update,
    size_t len, int checked, const uint32_t *expected_client,
    uint32_t *client_out, char **changes_json_out, char *err, size_t errlen) {
    JSValue args[4];
    char *json;
    uint32_t expected=checked && expected_client?*expected_client:0;
    if (changes_json_out) *changes_json_out=NULL;
    if (client_out) *client_out=0;
    if (!cd_check_awareness_slot(slot,err,errlen) ||
        !cd_require_open(err,errlen)) return 0;
    if (!update || !len || len>CP_BIN_PAYLOAD_MAX) {
        cd_fail(err,errlen,"collab doc: bad awareness update size");
        return 0;
    }
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewInt32(cd_context,slot);
    args[1]=cd_bytes_arg(cd_context,update,len);
    if (checked) {
        args[2]=expected_client?JS_NewUint32(cd_context,expected):JS_NULL;
        json=cd_call_json("awarenessApplyChecked",3,(JSValueConst *)args,
            err,errlen);
    } else {
        json=cd_call_json("awarenessApply",2,(JSValueConst *)args,err,
            errlen);
    }
    JS_FreeValue(cd_context,args[0]);
    JS_FreeValue(cd_context,args[1]);
    if (checked) JS_FreeValue(cd_context,args[2]);
    if (!json) return 0;
    if (client_out) {
        cJSON *root=cJSON_Parse(json);
        const cJSON *client=root?
            cJSON_GetObjectItemCaseSensitive(root,"client"):NULL;
        if (!cJSON_IsNumber(client) || client->valuedouble<0 ||
            client->valuedouble>4294967295.0 ||
            client->valuedouble!=(double)(uint32_t)client->valuedouble) {
            cJSON_Delete(root);
            free(json);
            cd_fail(err,errlen,"collab doc: bad awareness result");
            return 0;
        }
        *client_out=(uint32_t)client->valuedouble;
        cJSON_Delete(root);
    }
    if (changes_json_out) *changes_json_out=json;
    else free(json);
    return 1;
}
int cd_awareness_apply(int slot, const uint8_t *update, size_t len,
    char **changes_json_out, char *err, size_t errlen) {
    return cd_awareness_apply_mode(slot,update,len,0,0,NULL,
        changes_json_out,err,errlen);
}
int cd_awareness_apply_checked(int slot, const uint8_t *update, size_t len,
    const uint32_t *expected_client, uint32_t *client_out,
    char **changes_json_out, char *err, size_t errlen) {
    return cd_awareness_apply_mode(slot,update,len,1,expected_client,
        client_out,changes_json_out,err,errlen);
}
int cd_awareness_remove(uint32_t client, char *err, size_t errlen) {
    JSValue args[2],result;
    char dummy[1];
    int failed=0;
    if (!cd_require_open(err,errlen)) return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewInt32(cd_context,CD_AWARENESS_SLOT);
    args[1]=JS_NewUint32(cd_context,client);
    result=cd_call("awarenessRemove",2,(JSValueConst *)args,dummy,0,
        &failed);
    JS_FreeValue(cd_context,args[0]);
    JS_FreeValue(cd_context,args[1]);
    JS_FreeValue(cd_context,result);
    return !failed;
}
int cd_awareness_reset(char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0;
    if (!cd_require_open(err,errlen)) return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,CD_AWARENESS_SLOT);
    result=cd_call("create",1,(JSValueConst *)&arg,err,errlen,&failed);
    JS_FreeValue(cd_context,arg);
    JS_FreeValue(cd_context,result);
    return !failed;
}
int cd_awareness_states(int slot, char **json_out, char *err,
    size_t errlen) {
    JSValue arg;
    char *json;
    if (json_out) *json_out=NULL;
    if (!cd_check_awareness_slot(slot,err,errlen) ||
        !cd_require_open(err,errlen)) return 0;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    json=cd_call_json("awarenessStates",1,(JSValueConst *)&arg,err,errlen);
    JS_FreeValue(cd_context,arg);
    if (!json) return 0;
    if (json_out) *json_out=json;
    else free(json);
    return 1;
}
uint32_t cd_awareness_client(int slot) {
    JSValue arg,result;
    uint32_t id=0;
    int failed=0;
    char dummy[1];
    if ((slot!=CD_AWARENESS_SLOT &&
        (slot<0 || slot>=CP_SLOTS_MAX)) || !cd_runtime || !cd_context)
        return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewInt32(cd_context,slot);
    result=cd_call("awarenessClient",1,(JSValueConst *)&arg,dummy,0,
        &failed);
    JS_FreeValue(cd_context,arg);
    if (!failed) JS_ToUint32(cd_context,&id,result);
    JS_FreeValue(cd_context,result);
    return id;
}
/* ---- Flok bridge protocol (docs/multiplayer.md §16.2) ---- */
static int cd_flok_name_ok(const char *name) {
    size_t n;
    if (!name || !name[0]) return 0;
    n=strnlen(name,129);
    return n<=128;
}
int cd_flok_open(const char *session, char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0;
    if (!cd_flok_name_ok(session)) return 0;
    if (!cd_require_open(err,errlen)) return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewString(cd_context,session);
    if (JS_IsException(arg)) {
        cd_fail(err,errlen,"collab doc: bad flok session");
        return 0;
    }
    result=cd_call("flokOpen",1,(JSValueConst *)&arg,err,errlen,&failed);
    JS_FreeValue(cd_context,arg);
    JS_FreeValue(cd_context,result);
    return !failed;
}
int cd_flok_drop(const char *session) {
    JSValue arg,result;
    int failed=0;
    char dummy[1];
    if (!cd_flok_name_ok(session) || !cd_runtime || !cd_context) return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewString(cd_context,session);
    if (JS_IsException(arg)) return 0;
    result=cd_call("flokDrop",1,(JSValueConst *)&arg,dummy,0,&failed);
    JS_FreeValue(cd_context,arg);
    JS_FreeValue(cd_context,result);
    return !failed;
}
int cd_flok_sync_step1(const char *session, uint8_t **out,
    size_t *len_out, char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_flok_name_ok(session) || !cd_require_open(err,errlen))
        return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewString(cd_context,session);
    if (JS_IsException(arg)) {
        cd_fail(err,errlen,"collab doc: bad flok session");
        return 0;
    }
    result=cd_call("flokSyncStep1",1,(JSValueConst *)&arg,err,errlen,
        &failed);
    JS_FreeValue(cd_context,arg);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad flok sync step");
    return ok;
}
int cd_flok_read_sync(const char *session, const uint8_t *data, size_t len,
    uint8_t **reply_out, size_t *reply_len_out, char *err,
    size_t errlen) {
    JSValue args[2],result;
    int failed=0, ok;
    if (reply_out) *reply_out=NULL;
    if (reply_len_out) *reply_len_out=0;
    if (!cd_flok_name_ok(session) || !data || !len) return 0;
    if (!cd_require_open(err,errlen)) return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewString(cd_context,session);
    args[1]=cd_bytes_arg(cd_context,data,len);
    if (JS_IsException(args[0]) || JS_IsException(args[1]) ||
        JS_IsNull(args[1]) || JS_IsUndefined(args[1])) {
        JS_FreeValue(cd_context,args[0]);
        JS_FreeValue(cd_context,args[1]);
        cd_fail(err,errlen,"collab doc: bad flok sync input");
        return 0;
    }
    result=cd_call("flokReadSync",2,(JSValueConst *)args,err,errlen,
        &failed);
    JS_FreeValue(cd_context,args[0]);
    JS_FreeValue(cd_context,args[1]);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    if (JS_IsNull(result) || JS_IsUndefined(result)) {
        JS_FreeValue(cd_context,result);
        return 1;
    }
    ok=cd_take_bytes(cd_context,result,reply_out,reply_len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad flok sync reply");
    return ok;
}
int cd_flok_snapshot(const char *session, uint8_t **out, size_t *len_out,
    char *err, size_t errlen) {
    JSValue arg,result;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!cd_flok_name_ok(session) || !cd_require_open(err,errlen))
        return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewString(cd_context,session);
    if (JS_IsException(arg)) {
        cd_fail(err,errlen,"collab doc: bad flok session");
        return 0;
    }
    result=cd_call("flokSnapshot",1,(JSValueConst *)&arg,err,errlen,
        &failed);
    JS_FreeValue(cd_context,arg);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad flok snapshot");
    return ok;
}
int cd_flok_targets_json(const char *session, char **json_out, char *err,
    size_t errlen) {
    JSValue arg;
    char *json;
    if (json_out) *json_out=NULL;
    if (!cd_flok_name_ok(session) || !cd_require_open(err,errlen))
        return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    arg=JS_NewString(cd_context,session);
    if (JS_IsException(arg)) {
        cd_fail(err,errlen,"collab doc: bad flok session");
        return 0;
    }
    json=cd_call_json("flokTargets",1,(JSValueConst *)&arg,err,errlen);
    JS_FreeValue(cd_context,arg);
    if (!json) return 0;
    if (json_out) *json_out=json;
    else free(json);
    return 1;
}
int cd_flok_text(const char *session, const char *doc_id, char **text_out,
    char *err, size_t errlen) {
    JSValue args[2],result;
    int failed=0;
    char *text;
    if (text_out) *text_out=NULL;
    if (!cd_flok_name_ok(session) || !cd_flok_name_ok(doc_id) ||
        !cd_require_open(err,errlen)) return 0;
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewString(cd_context,session);
    args[1]=JS_NewString(cd_context,doc_id);
    if (JS_IsException(args[0]) || JS_IsException(args[1])) {
        JS_FreeValue(cd_context,args[0]);
        JS_FreeValue(cd_context,args[1]);
        cd_fail(err,errlen,"collab doc: bad flok doc");
        return 0;
    }
    result=cd_call("flokText",2,(JSValueConst *)args,err,errlen,&failed);
    JS_FreeValue(cd_context,args[0]);
    JS_FreeValue(cd_context,args[1]);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    text=cd_take_string(cd_context,result);
    JS_FreeValue(cd_context,result);
    if (!text) {
        cd_fail(err,errlen,"collab doc: oom");
        return 0;
    }
    if (text_out) *text_out=text;
    else free(text);
    return 1;
}
int cd_flok_apply_local(const char *session, const char *doc_id,
    size_t a_byte, size_t b_byte, const char *text_utf8, uint8_t **out,
    size_t *len_out, char *err, size_t errlen) {
    JSValue args[5],result;
    char *current=NULL;
    size_t current_len=0, a_unit, b_unit;
    int failed=0, ok;
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!text_utf8) text_utf8="";
    if (!cd_flok_name_ok(session) || !cd_flok_name_ok(doc_id))
        return 0;
    if (!cd_flok_text(session,doc_id,&current,err,errlen)) return 0;
    current_len=strlen(current);
    a_byte=cd_snap_boundary(current,current_len,a_byte);
    b_byte=cd_snap_boundary(current,current_len,b_byte);
    if (b_byte<a_byte) b_byte=a_byte;
    a_unit=cd_utf8_units(current,a_byte);
    b_unit=a_unit+cd_utf8_units(current+a_byte,b_byte-a_byte);
    free(current);
    cd_active_slot=-1;
    cd_deadline=now_seconds()+cd_budget;
    args[0]=JS_NewString(cd_context,session);
    args[1]=JS_NewString(cd_context,doc_id);
    args[2]=JS_NewInt32(cd_context,(int32_t)a_unit);
    args[3]=JS_NewInt32(cd_context,(int32_t)b_unit);
    args[4]=JS_NewString(cd_context,text_utf8);
    if (JS_IsException(args[0]) || JS_IsException(args[1]) ||
        JS_IsException(args[2]) || JS_IsException(args[3]) ||
        JS_IsException(args[4])) {
        for (int i=0;i<5;i++) JS_FreeValue(cd_context,args[i]);
        cd_fail(err,errlen,"collab doc: bad flok edit");
        return 0;
    }
    result=cd_call("flokApplyLocal",5,(JSValueConst *)args,err,errlen,
        &failed);
    for (int i=0;i<5;i++) JS_FreeValue(cd_context,args[i]);
    if (failed) {
        JS_FreeValue(cd_context,result);
        return 0;
    }
    ok=cd_take_bytes(cd_context,result,out,len_out);
    JS_FreeValue(cd_context,result);
    if (!ok) cd_fail(err,errlen,"collab doc: bad flok update");
    return ok;
}
