/* User-sound slot resolution for Jam sharing (docs/multiplayer.md §11.2):
   per-slot absolute paths out of an owned fixture store, hermetic, no
   network and no engine. The uploader and manifest builder both start
   here: a stable (name, idx) identity plus the bytes to hash. */
#include "sound_store.h"
#include <assert.h>
#include <sodium.h>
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
    /* Verified-bytes import into a fresh scratch store: creates the
       group, hash-addresses the asset, rewrites index.json atomically,
       and reloads. Out-of-order slots and hash mismatches fail closed. */
    {
        char iroot[]="/tmp/tompouce-import-store-XXXXXX", ipath[1400];
        const char *saved2=getenv("XDG_CONFIG_HOME");
        char *saved2copy=saved2?strdup(saved2):NULL;
        uint8_t bytes[24], digest[32], wrong[32];
        char hex[65], resolved[1400];
        size_t i;
        const char *dirs2[]={"tompouce","tompouce/sounds",
            "tompouce/sounds/assets"};
        assert(!saved2 || saved2copy!=NULL);
        assert(mkdtemp(iroot) && setenv("XDG_CONFIG_HOME",iroot,1)==0);
        for (i=0;i<3;i++) {
            snprintf(ipath,sizeof(ipath),"%s/%s",iroot,dirs2[i]);
            assert(mkdir(ipath,0700)==0);
        }
        for (i=0;i<sizeof(bytes);i++) bytes[i]=(uint8_t)(0x30+i);
        crypto_hash_sha256(digest,bytes,sizeof(bytes));
        memset(wrong,0xee,sizeof(wrong));
        assert(user_sounds_import_bytes("shared",0,"wav",bytes,
            sizeof(bytes),wrong)==-1 && "hash mismatch rejected");
        assert(user_sounds_slot_count("shared")==-1 &&
            "no group after failure");
        assert(user_sounds_import_bytes("shared",1,"wav",bytes,
            sizeof(bytes),digest)==0 && "out-of-order ignored");
        assert(user_sounds_import_bytes("shared",0,"wav",bytes,
            sizeof(bytes),digest)==1 && "slot 0 imported");
        assert(user_sounds_slot_count("shared")==1);
        assert(user_sounds_slot_file("shared",0,resolved,
            sizeof(resolved))==1);
        {
            unsigned k;
            static const char digits[]="0123456789abcdef";
            for (k=0;k<32;k++) {
                hex[2*k]=digits[digest[k]>>4];
                hex[2*k+1]=digits[digest[k]&15];
            }
            hex[64]=0;
        }
        assert(strstr(resolved,hex)!=NULL &&
            strstr(resolved,".wav")!=NULL && "hash-addressed asset");
        {
            FILE *f=fopen(resolved,"rb");
            uint8_t got[sizeof(bytes)];
            assert(f!=NULL);
            assert(fread(got,1,sizeof(got),f)==sizeof(got));
            assert(!memcmp(got,bytes,sizeof(got)) && "bytes exact");
            assert(fclose(f)==0);
        }
        assert(user_sounds_import_bytes("shared",1,"wav",bytes,
            sizeof(bytes),digest)==1 && "slot 1 appended");
        assert(user_sounds_slot_count("shared")==2);
        assert(user_sounds_import_bytes("shared",1,"wav",bytes,
            sizeof(bytes),digest)==0 && "duplicate ignored");
        assert(user_sounds_import_bytes("shared",2,"ogg",bytes,
            sizeof(bytes),digest)==-1 && "bad extension");
        assert(user_sounds_import_bytes(NULL,0,"wav",bytes,
            sizeof(bytes),digest)==-1 && "bad name");
        /* Teardown of the second store. */
        assert(!unlink(resolved));
        snprintf(ipath,sizeof(ipath),"%s/tompouce/sounds/index.json",
            iroot);
        assert(!unlink(ipath));
        for (i=3;i-->0;) {
            snprintf(ipath,sizeof(ipath),"%s/%s",iroot,dirs2[i]);
            assert(!rmdir(ipath));
        }
        assert(!rmdir(iroot));
        assert(saved2copy?!setenv("XDG_CONFIG_HOME",saved2copy,1):
            !unsetenv("XDG_CONFIG_HOME"));
        free(saved2copy);
        user_sounds_reload();
    }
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
