/* Local Flok bridge acceptance (docs/multiplayer.md §16.2).
   tests/test_collab_flok.py starts a Flok-compatible Node server and sets
   TOMPOUCE_FLOK_URL. The server seeds one strudel doc and publishes one
   eval; this client must map the doc to slot 1, receive both, edit the
   doc and publish an eval back. */
#include "collab_flok.h"
#include "collab.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int got_text;
static int got_eval;

static void slot_cb(int slot, const char *doc_id, const char *text,
    size_t len, void *user) {
    (void)user;
    (void)len;
    if (slot==1 && doc_id && !strcmp(doc_id,"doc-1") && text &&
        !strcmp(text,"note(60)"))
        got_text=1;
}
static void eval_cb(int slot, const char *doc_id, const char *body,
    size_t len, int from, int to, void *user) {
    (void)len; (void)from; (void)to; (void)user;
    if (slot==1 && doc_id && !strcmp(doc_id,"doc-1") && body &&
        !strcmp(body,"note(62)"))
        got_eval=1;
}
int main(void) {
    const char *url=getenv("TOMPOUCE_FLOK_URL");
    char err[256]="";
    char doc_id[COLLAB_FLOK_DOC_MAX+1];
    char *text=NULL;
    size_t len=0;
    int i, n;
    if (!url || !url[0]) {
        puts("collab flok acceptance skipped: set TOMPOUCE_FLOK_URL");
        return 0;
    }
    collab_flok_set_callbacks(slot_cb,eval_cb,NULL);
    if (!collab_flok_connect(url,"flok-bridge-test",err,sizeof(err))) {
        fprintf(stderr,"flok connect failed: %s\n",err);
        return 1;
    }
    assert(!collab_flok_connect("wss://fixture@127.0.0.1:1",
        "flok-bridge-test",err,sizeof(err)));
    assert(strstr(err,"cannot contain credentials") && collab_flok_connected());
    for (i=0;i<300 && !(got_text && got_eval);i++) {
        n=collab_flok_poll(100,err,sizeof(err));
        if (n<0) {
            fprintf(stderr,"flok poll failed: %s\n",err);
            collab_flok_disconnect();
            return 1;
        }
    }
    if (!got_text || !got_eval) {
        fprintf(stderr,"flok timeout: text=%d eval=%d\n",got_text,got_eval);
        collab_flok_disconnect();
        return 1;
    }
    assert(collab_flok_slot_for_doc("doc-1")==1);
    assert(collab_flok_doc_for_slot(1,doc_id,sizeof(doc_id)));
    assert(!strcmp(doc_id,"doc-1"));
    assert(collab_flok_text_for_slot(1,&text,&len,err,sizeof(err)));
    assert(text && len==8 && !strcmp(text,"note(60)"));
    free(text);
    /* The engine path rebuilds collab_room with remote=1 slots and stages
       through the remote-profile composite. */
    if (!collab_flok_engine_apply(err,sizeof(err))) {
        fprintf(stderr,"flok engine apply failed: %s\n",err);
        collab_flok_disconnect();
        return 1;
    }
    assert(!collab_joined());
    assert(collab_remote_code());
    assert(collab_room_slot_body(1) &&
        strstr(collab_room_slot_body(1),"note(60)"));
    if (!collab_flok_apply_local(1,0,0,"s(\"bd\") ",err,sizeof(err))) {
        fprintf(stderr,"flok edit failed: %s\n",err);
        collab_flok_disconnect();
        return 1;
    }
    if (!collab_flok_publish_eval(1,"note(64)",0,4,err,sizeof(err))) {
        fprintf(stderr,"flok eval publish failed: %s\n",err);
        collab_flok_disconnect();
        return 1;
    }
    for (i=0;i<20;i++)
        (void)collab_flok_poll(50,err,sizeof(err));
    collab_flok_disconnect();
    puts("collab flok acceptance ok");
    return 0;
}
