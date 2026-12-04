/* Song persistence marker: room-authored files carry collab_origin and the
   load/probe APIs expose it without changing legacy files. */
#include "songfile.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static void write_text(const char *path, const char *text) {
    FILE *f=fopen(path,"w");
    assert(f);
    assert(fwrite(text,1,strlen(text),f)==strlen(text));
    assert(fclose(f)==0);
}
int main(void) {
    char path[]="/tmp/tompouce-song-XXXXXX";
    char *code=NULL;
    double bpm=0;
    int origin=0, fd=mkstemp(path);
    assert(fd>=0);
    close(fd);
    assert(songfile_save_tagged(path,"note(60)",120,1,1)==1);
    assert(songfile_collab_origin(path)==1);
    assert(songfile_load_tagged(path,&code,&bpm,1,&origin)==1);
    assert(code && !strcmp(code,"note(60)") && bpm==120 && origin==1);
    free(code);
    code=NULL;
    assert(songfile_save(path,"note(61)",90,1)==1);
    assert(songfile_collab_origin(path)==0);
    assert(songfile_load_tagged(path,&code,&bpm,1,&origin)==1);
    assert(code && !strcmp(code,"note(61)") && bpm==90 && origin==0);
    free(code);
    code=NULL;
    write_text(path,"{\"app\":\"tompouce\",\"version\":2,\"bpm\":75,"
        "\"code\":\"note(62)\"}");
    assert(songfile_collab_origin(path)==0);
    assert(songfile_load(path,&code,&bpm,1)==1);
    assert(code && !strcmp(code,"note(62)") && bpm==75);
    free(code);
    assert(unlink(path)==0);
    printf("songfile collab origin ok\n");
    return 0;
}
