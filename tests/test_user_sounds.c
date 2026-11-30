/* User-sound slot resolution for Jam sharing (docs/multiplayer.md §11.2):
   per-slot absolute paths out of an owned fixture store, hermetic, no
   network and no engine. The uploader and manifest builder both start
   here: a stable (name, idx) identity plus the bytes to hash. */
#include "sound_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static void write_wav(const char *path, int tag) {
    unsigned char wav[]={'R','I','F','F',44,0,0,0,'W','A','V','E','f','m','t',' ',
        16,0,0,0,1,0,1,0,68,172,0,0,136,88,1,0,2,0,16,0,
        'd','a','t','a',8,0,0,0,0,32,0,192,0,16,0,48};
    wav[45]=(unsigned char)(wav[45]+tag);
    FILE *f=fopen(path,"wb");
    assert(f!=NULL);
    assert(fwrite(wav,1,sizeof(wav),f)==sizeof(wav));
    assert(fclose(f)==0);
}
int main(void) {
    char root[]="/tmp/tompouce-user-sounds-XXXXXX", path[1400];
    const char *previous=getenv("XDG_CONFIG_HOME");
    char *saved=previous?strdup(previous):NULL;
    assert(!previous || saved!=NULL);
    assert(mkdtemp(root)!=NULL && setenv("XDG_CONFIG_HOME",root,1)==0);
    const char *dirs[]={"tompouce","tompouce/sounds","tompouce/sounds/assets"};
    for (int i=0;i<3;i++) {
        snprintf(path,sizeof(path),"%s/%s",root,dirs[i]);
        assert(mkdir(path,0700)==0);
    }
    char names[2][69];
    for (int i=0;i<2;i++) {
        memset(names[i],'a'+i,64);
        memcpy(names[i]+64,".wav",5);
        snprintf(path,sizeof(path),"%s/tompouce/sounds/assets/%s",root,names[i]);
        write_wav(path,i);
    }
    snprintf(path,sizeof(path),"%s/tompouce/sounds/index.json",root);
    FILE *index=fopen(path,"w");
    assert(index!=NULL);
    assert(fprintf(index,"{\"version\":2,\"sounds\":{\"fixture\":["
        "{\"label\":\"a.wav\",\"file\":\"%s\",\"midi\":60},"
        "{\"label\":\"b.wav\",\"file\":\"%s\",\"midi\":72}],"
        "\"solo\":[{\"label\":\"b.wav\",\"file\":\"%s\"}]}}",
        names[0],names[1],names[1])>0);
    assert(fclose(index)==0);
    assert(user_sounds_reload()==2);
    /* Slot counts: raw stored order, unknown reads -1. */
    assert(user_sounds_slot_count("fixture")==2);
    assert(user_sounds_slot_count("FIXTURE")==2);
    assert(user_sounds_slot_count("solo")==1);
    assert(user_sounds_slot_count("nope")==-1);
    assert(user_sounds_slot_count(NULL)==-1);
    /* Slot files resolve to the fixture bytes. */
    char got[1400];
    assert(user_sounds_slot_file("fixture",0,got,sizeof(got))==1);
    assert(strstr(got,names[0])!=NULL);
    assert(user_sounds_slot_file("fixture",1,got,sizeof(got))==1);
    assert(strstr(got,names[1])!=NULL);
    assert(user_sounds_slot_file("solo",0,got,sizeof(got))==1);
    assert(strstr(got,names[1])!=NULL);
    {
        FILE *f=fopen(got,"rb");
        unsigned char head[16];
        assert(f!=NULL && fread(head,1,sizeof(head),f)==sizeof(head));
        assert(!memcmp(head,"RIFF",4) && !memcmp(head+8,"WAVE",4));
        assert(fclose(f)==0);
    }
    /* Fail closed: unknown sound, out-of-range slot, bad buffers. */
    assert(user_sounds_slot_file("nope",0,got,sizeof(got))==-2);
    assert(user_sounds_slot_file(NULL,0,got,sizeof(got))==-2);
    assert(user_sounds_slot_file("fixture",-1,got,sizeof(got))==-2);
    assert(user_sounds_slot_file("fixture",2,got,sizeof(got))==-2);
    assert(user_sounds_slot_file("solo",1,got,sizeof(got))==-2);
    assert(user_sounds_slot_file("fixture",0,NULL,0)==-1);
    assert(user_sounds_slot_file("fixture",0,got,4)==-1);
    /* Case-insensitive name lookup matches acquire. */
    assert(user_sounds_acquire("FIXTURE",0,60)>=0);
    /* Teardown restores the environment exactly. */
    snprintf(path,sizeof(path),"%s/tompouce/sounds/index.json",root);
    assert(!unlink(path));
    for (int i=0;i<2;i++) {
        snprintf(path,sizeof(path),"%s/tompouce/sounds/assets/%s",root,names[i]);
        assert(!unlink(path));
    }
    for (int i=2;i>=0;i--) {
        snprintf(path,sizeof(path),"%s/%s",root,dirs[i]);
        assert(!rmdir(path));
    }
    assert(!rmdir(root));
    assert(saved?!setenv("XDG_CONFIG_HOME",saved,1):!unsetenv("XDG_CONFIG_HOME"));
    free(saved);
    user_sounds_reload();
    puts("user sounds ok");
    return 0;
}
