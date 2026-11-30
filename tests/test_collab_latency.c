/* Jam-mode output-latency trim (§8.5 L_user): per-backend persisted
   milliseconds, bounded to ±500, plus the measured-or-20 ms fallback
   total. Runs against an isolated XDG_CONFIG_HOME; no audio backend is
   active in tests, so the measured side reads NaN. */
#include "audio_output.h"
#include "collab.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static char backend[32];
static void write_json(const char *body) {
    char path[1100];
    FILE *file;
    assert((size_t)snprintf(path,sizeof(path),"%s/tompouce/collab.json",
        getenv("XDG_CONFIG_HOME"))<sizeof(path));
    file=fopen(path,"w");
    assert(file);
    assert(fputs(body,file)!=EOF);
    assert(fclose(file)==0);
}
static char *read_json(void) {
    char path[1100], *text=NULL;
    FILE *file=NULL;
    long length=0;
    size_t got;
    assert((size_t)snprintf(path,sizeof(path),"%s/tompouce/collab.json",
        getenv("XDG_CONFIG_HOME"))<sizeof(path));
    file=fopen(path,"rb");
    assert(file);
    assert(fseek(file,0,SEEK_END)==0 && (length=ftell(file))>0);
    assert(fseek(file,0,SEEK_SET)==0);
    text=malloc((size_t)length+1);
    assert(text);
    got=fread(text,1,(size_t)length,file);
    assert(got==(size_t)length);
    fclose(file);
    text[length]=0;
    return text;
}
int main(void) {
    char template[]="/tmp/tompouce-collab-latency-XXXXXX";
    char *tmpdir=mkdtemp(template);
    char err[128]="";
    double measured, base;
    assert(tmpdir && setenv("XDG_CONFIG_HOME",tmpdir,1)==0);
    snprintf(backend,sizeof(backend),"%s",audio_output_name());
    assert(backend[0]);
    /* No backend is active under test: measured latency is NaN, so the
       20 ms default applies and the trim starts at 0. */
    measured=audio_output_latency_seconds();
    assert(!audio_output_active() && !isfinite(measured));
    assert(collab_latency_trim_ms()==0);
    base=(isfinite(measured) && measured>=0 ? measured : 0.020)*1e6;
    assert(collab_latency_total_us()==base);
    /* Bounds are enforced without touching the file or the value. */
    assert(!collab_latency_set_trim(501,err,sizeof(err)));
    assert(!collab_latency_set_trim(-501,err,sizeof(err)));
    assert(collab_latency_trim_ms()==0);
    /* A valid trim persists under the backend key and feeds the total,
       taking effect immediately (no 1 s cache lag). */
    assert(collab_latency_set_trim(50,err,sizeof(err)));
    assert(collab_latency_trim_ms()==50);
    assert(collab_latency_total_us()==base+50000.0);
    {
        char *text=read_json();
        char want[96];
        assert((size_t)snprintf(want,sizeof(want),"\"%s\"",backend)<
            sizeof(want));
        assert(strstr(text,want)!=NULL);
        assert(strstr(text,"50")!=NULL);
        free(text);
    }
    /* The file round-trips through the loader as well. */
    collab_latency_reload();
    assert(collab_latency_trim_ms()==50);
    assert(collab_latency_total_us()==base+50000.0);
    /* A fresh file with a valid entry loads on demand; non-integers and
       out-of-range values are dropped. */
    write_json("{\"latency_trim\":{\"other\":-30}}");
    collab_latency_reload();
    assert(collab_latency_trim_ms()==0);
    {
        char body[128];
        assert((size_t)snprintf(body,sizeof(body),
                "{\"latency_trim\":{\"%s\":-30}}",backend)<sizeof(body));
        write_json(body);
    }
    collab_latency_reload();
    assert(collab_latency_trim_ms()==-30);
    assert(collab_latency_total_us()==base-30000.0);
    {
        char body[128];
        assert((size_t)snprintf(body,sizeof(body),
                "{\"latency_trim\":{\"%s\":12.5}}",backend)<sizeof(body));
        write_json(body);
    }
    collab_latency_reload();
    assert(collab_latency_trim_ms()==0);
    /* Corrupt files fail closed to defaults instead of crashing. */
    write_json("{corrupt");
    collab_latency_reload();
    assert(collab_latency_trim_ms()==0);
    assert(collab_latency_total_us()==base);
    puts("collab latency trim ok");
    return 0;
}
