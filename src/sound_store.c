#include "sound_store.h"
#include "common.h"
#include "sampler.h"
#include <sodium.h>
#include <cjson/cJSON.h>
#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <sys/stat.h>
#include <strings.h>
#include <errno.h>

typedef struct { char name[64]; char (*files)[72]; int *midi; int *region; int count; } Imported;
static Imported sounds[USER_SOUND_NAMES];
static int count, initialized;
static unsigned revision;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t load_lock = PTHREAD_MUTEX_INITIALIZER;

static int store_path(char *path, size_t size) {
    char root[1024]; struct stat st;
    const char *test_root=getenv("TOMPOUCE_TEST_SOUND_ROOT");
    /* Test-only redirect (documented in sound_store.h): keeps hermetic
       import tests away from the user's real config store. */
    if (test_root && *test_root) {
        if (strlen(test_root)>=sizeof(root)) return 0;
        (void)snprintf(root,sizeof(root),"%s",test_root);
    } else {
        user_dir(root,sizeof(root),"XDG_CONFIG_HOME","tompouce",
            ".config/tompouce");
    }
    if (!*root || lstat(root,&st) || !S_ISDIR(st.st_mode)) return 0;
    int n = snprintf(path,size,"%s/sounds",root);
    return n > 0 && (size_t)n < size && !lstat(path,&st) && S_ISDIR(st.st_mode);
}

static int safe_name(const char *name) {
    if (!name || !isalpha((unsigned char)*name) || strlen(name) >= 64) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (!isalnum(*p) && *p != '_' && *p != '-') return 0;
    return 1;
}

static int safe_file(const char *file) {
    if (!file || strlen(file) > 69 || strlen(file) < 68) return 0;
    for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)file[i])) return 0;
    return !strcmp(file+64,".wav") || !strcmp(file+64,".mp3") || !strcmp(file+64,".flac");
}

int user_sounds_reload(void) {
    pthread_mutex_lock(&load_lock);
    char root[1200], path[1400];
    cJSON *manifest = NULL;
    int invalid = 0;
    if (store_path(root,sizeof(root))) {
        snprintf(path,sizeof(path),"%s/index.json",root);
        int fd = open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        if (fd >= 0 || errno != ENOENT) invalid = 1;
        struct stat st;
        if (fd >= 0 && !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 2*1024*1024) {
            size_t length = (size_t)st.st_size, used = 0;
            char *text = malloc(length+1);
            if (text) {
                while (used < length) { ssize_t got = read(fd,text+used,length-used); if (got <= 0) break; used += (size_t)got; }
                text[used] = 0;
                if (used == length) manifest = cJSON_Parse(text);
                if (manifest) invalid = 0;
                free(text);
            }
        }
        if (fd >= 0) close(fd);
    }
    if (invalid) { pthread_mutex_unlock(&load_lock); return -1; }
    Imported *next = calloc(USER_SOUND_NAMES,sizeof(*next));
    if (!next) { cJSON_Delete(manifest); pthread_mutex_unlock(&load_lock); return -1; }
    int n = 0, total = 0;
    if (manifest && (!cJSON_IsObject(manifest) ||
        !cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(manifest,"version")) ||
        (cJSON_GetObjectItemCaseSensitive(manifest,"version")->valuedouble != 1 &&
         cJSON_GetObjectItemCaseSensitive(manifest,"version")->valuedouble != 2) ||
        !cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(manifest,"sounds")))) {
        cJSON_Delete(manifest); free(next); pthread_mutex_unlock(&load_lock); return -1;
    }
    const cJSON *groups = cJSON_GetObjectItemCaseSensitive(manifest,"sounds"), *group;
    cJSON_ArrayForEach(group,groups) {
        if (n >= USER_SOUND_NAMES || !safe_name(group->string) || !cJSON_IsArray(group)) continue;
        int slots = cJSON_GetArraySize(group);
        if (slots < 1 || slots > 1024 || total+slots > 8192) continue;
        char (*files)[72] = calloc((size_t)slots,sizeof(*files));
        int *midi = calloc((size_t)slots,sizeof(*midi));
        int *region = calloc((size_t)slots,sizeof(*region));
        if (!files || !midi || !region) { free(files); free(midi); free(region); continue; }
        int used = 0; const cJSON *item;
        cJSON_ArrayForEach(item,group) {
            const cJSON *file = cJSON_GetObjectItemCaseSensitive(item,"file");
            if (!cJSON_IsString(file) || !safe_file(file->valuestring)) continue;
            /* Pitch/region affect playback grouping; invalid values drop the
               slot. Bank origin only affects replacement and defaults to
               unowned, so it never drops playable audio. */
            int key = 36, area = 0;
            const cJSON *number = cJSON_GetObjectItemCaseSensitive(item,"midi");
            if (number) {
                if (!cJSON_IsNumber(number) || !isfinite(number->valuedouble) ||
                    number->valuedouble < 0 || number->valuedouble > 127 ||
                    floor(number->valuedouble) != number->valuedouble) continue;
                key = (int)number->valuedouble;
            }
            number = cJSON_GetObjectItemCaseSensitive(item,"region");
            if (number) {
                if (!cJSON_IsNumber(number) || !isfinite(number->valuedouble) ||
                    number->valuedouble < 0 || number->valuedouble > 1000000 ||
                    floor(number->valuedouble) != number->valuedouble) continue;
                area = (int)number->valuedouble;
            }
            snprintf(files[used],72,"%s",file->valuestring);
            midi[used] = key; region[used] = area; used++;
        }
        if (!used) { free(files); free(midi); free(region); continue; }
        snprintf(next[n].name,sizeof(next[n].name),"%s",group->string);
        next[n].files = files; next[n].midi = midi; next[n].region = region;
        next[n++].count = used; total += used;
    }
    cJSON_Delete(manifest);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < count; i++) { free(sounds[i].files); free(sounds[i].midi); free(sounds[i].region); }
    memcpy(sounds,next,sizeof(sounds)); count = n; initialized = 1; revision++;
    pthread_mutex_unlock(&lock);
    free(next); pthread_mutex_unlock(&load_lock); return n;
}

static void ensure_store(void) {
    pthread_mutex_lock(&lock); int ready = initialized; pthread_mutex_unlock(&lock);
    if (!ready) {
        (void)user_sounds_reload();
        pthread_mutex_lock(&lock); initialized = 1; pthread_mutex_unlock(&lock);
    }
}

unsigned user_sounds_revision(void) { ensure_store(); pthread_mutex_lock(&lock); unsigned r = revision; pthread_mutex_unlock(&lock); return r; }

int user_sounds_slot_count(const char *name) {
    int n = -1;
    if (!name) return -1;
    ensure_store(); pthread_mutex_lock(&lock);
    for (int i = 0; i < count; i++) if (!strcasecmp(sounds[i].name,name)) {
        n = sounds[i].count;
        break;
    }
    pthread_mutex_unlock(&lock); return n;
}

int user_sounds_slot_file(const char *name, int idx, char *path,
    size_t cap) {
    char file[72] = "";
    if (!name) return -2;
    if (!path || !cap) return -1;
    path[0] = 0;
    ensure_store();
    pthread_mutex_lock(&lock);
    for (int i = 0; i < count; i++) if (!strcasecmp(sounds[i].name,name)) {
        if (idx >= 0 && idx < sounds[i].count)
            snprintf(file,sizeof(file),"%s",sounds[i].files[idx]);
        break;
    }
    pthread_mutex_unlock(&lock);
    if (!*file) return -2;
    char root[1200], assets[1300], full[1400]; struct stat st;
    if (!store_path(root,sizeof(root))) return -1;
    snprintf(assets,sizeof(assets),"%s/assets",root);
    if (lstat(assets,&st) || !S_ISDIR(st.st_mode)) return -1;
    if (snprintf(full,sizeof(full),"%s/%s",assets,file) >= (int)sizeof(full)) return -1;
    /* Symlinks never resolve: the manifest identity must be a store file. */
    if (lstat(full,&st) || !S_ISREG(st.st_mode)) return -1;
    if (strlen(full)+1 > cap) return -1;
    snprintf(path,cap,"%s",full);
    return 1;
}

int user_sounds_import_bytes(const char *name, int idx, const char *ext,
    const uint8_t *data, size_t len, const uint8_t sha256[32]) {
    char root[1200], assets[1300], file[72], full[1400], temp[1440];
    char index_path[1440];
    uint8_t digest[32];
    struct stat st;
    cJSON *root_json=NULL, *sounds_json, *group, *slot;
    char *text=NULL;
    size_t n=0;
    ssize_t used=0;
    int fd=-1, tfd=-1, rc=-1;
    static const char *digits="0123456789abcdef";
    size_t i;
    if (!safe_name(name) || idx<0 || idx>1000000 || !ext || !data ||
        !len || len>2u*1024u*1024u || !sha256)
        return -1;
    if (strcmp(ext,"wav") && strcmp(ext,"mp3") && strcmp(ext,"flac"))
        return -1;
    crypto_hash_sha256(digest,data,len);
    if (memcmp(digest,sha256,sizeof(digest))) return -1;
    for (i=0;i<32;i++) {
        file[2*i]=digits[digest[i]>>4];
        file[2*i+1]=digits[digest[i]&15];
    }
    snprintf(file+64,sizeof(file)-64,".%s",ext);
    if (!safe_file(file)) return -1;
    ensure_store();
    pthread_mutex_lock(&lock);
    {
        int found=0, slots=-1;
        for (int k=0;k<count;k++) if (!strcasecmp(sounds[k].name,name)) {
            found=1;
            slots=sounds[k].count;
            break;
        }
        if (!found) slots=0;
        /* Only the next slot is importable: out-of-order entries are
           left missing instead of being substituted. */
        if (idx!=slots) {
            pthread_mutex_unlock(&lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&lock);
    if (!store_path(root,sizeof(root))) return -1;
    snprintf(assets,sizeof(assets),"%s/assets",root);
    if (lstat(assets,&st) || !S_ISDIR(st.st_mode)) return -1;
    if (snprintf(full,sizeof(full),"%s/%s",assets,file)>=
        (int)sizeof(full))
        return -1;
    if (lstat(full,&st)==0) {
        /* Hash address: an existing regular file is the same content. */
        if (!S_ISREG(st.st_mode)) return -1;
    } else if (errno!=ENOENT) return -1;
    else {
        fd=open(full,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        if (fd<0) return -1;
        n=0;
        while (n<len) {
            ssize_t w=write(fd,data+n,len-n);
            if (w<=0) break;
            n+=(size_t)w;
        }
        if (close(fd)!=0 || n!=len) {
            unlink(full);
            return -1;
        }
        fd=-1;
    }
    /* index.json: append the slot to its group, replacing atomically. */
    snprintf(index_path,sizeof(index_path),"%s/index.json",root);
    fd=open(index_path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if (fd<0) {
        if (errno!=ENOENT) goto done;
        root_json=cJSON_CreateObject();
        cJSON_AddNumberToObject(root_json,"version",1);
        sounds_json=cJSON_CreateObject();
        cJSON_AddItemToObject(root_json,"sounds",sounds_json);
    } else {
        if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) ||
            st.st_size<=0 || st.st_size>=2*1024*1024)
            goto done;
        text=malloc((size_t)st.st_size+1);
        if (!text) goto done;
        while ((size_t)used<(size_t)st.st_size) {
            ssize_t r=read(fd,text+used,(size_t)st.st_size-(size_t)used);
            if (r<=0) break;
            used+=r;
        }
        close(fd);
        fd=-1;
        if ((size_t)used!=(size_t)st.st_size) goto done;
        text[used]=0;
        root_json=cJSON_Parse(text);
        if (!root_json ||
            !(sounds_json=cJSON_GetObjectItemCaseSensitive(root_json,
                "sounds")))
            goto done;
    }
    if (fd>=0) {
        close(fd);
        fd=-1;
    }
    if (!cJSON_IsObject(sounds_json)) goto done;
    group=cJSON_GetObjectItemCaseSensitive(sounds_json,name);
    if (!group) {
        group=cJSON_CreateArray();
        if (!group || !cJSON_AddItemToObject(sounds_json,name,group))
            goto done;
    }
    if (!cJSON_IsArray(group) ||
        cJSON_GetArraySize(group)>1000000)
        goto done;
    slot=cJSON_CreateObject();
    if (!slot) goto done;
    cJSON_AddStringToObject(slot,"file",file);
    if (!cJSON_AddItemToArray(group,slot)) goto done;
    text=cJSON_PrintUnformatted(root_json);
    if (!text) goto done;
    snprintf(temp,sizeof(temp),"%s/.index-%ld.tmp",root,(long)getpid());
    tfd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (tfd<0) goto done;
    n=strlen(text);
    used=0;
    while ((size_t)used<n) {
        ssize_t w=write(tfd,text+used,n-(size_t)used);
        if (w<=0) break;
        used+=w;
    }
    if (close(tfd)!=0 || (size_t)used!=n) {
        tfd=-1;
        unlink(temp);
        goto done;
    }
    tfd=-1;
    if (rename(temp,index_path)!=0) {
        unlink(temp);
        goto done;
    }
    rc=user_sounds_reload()>=0?1:-1;
done:
    if (fd>=0) close(fd);
    if (tfd>=0) {
        close(tfd);
        unlink(temp);
    }
    free(text);
    cJSON_Delete(root_json);
    return rc;
}

int user_sounds_list(UserSoundInfo *out, int capacity) {
    ensure_store(); pthread_mutex_lock(&lock);
    for (int i = 0; out && i < count && i < capacity; i++) {
        snprintf(out[i].name,sizeof(out[i].name),"%.63s",sounds[i].name); out[i].slots = sounds[i].count;
    }
    int n = count; pthread_mutex_unlock(&lock); return n;
}

int user_sounds_acquire(const char *name, int index, double midi) {
    ensure_store(); char file[72] = "";
    int base = 36;
    /* Upstream selects by the raw trigger pitch (drums pass -1, which simply
       lands on the lowest key); only non-finite input falls back to 36. */
    if (!isfinite(midi)) midi = 36;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < count; i++) if (!strcasecmp(sounds[i].name,name)) {
        /* Nearest pitch key wins, first in stored order on ties; the sample
           index wraps within that key's region, matching upstream
           getCommonSampleInfo. Flat banks (every key 36) reduce to the
           previous whole-list wrap. */
        int best = -1;
        double best_diff = 0;
        for (int s = 0; s < sounds[i].count; s++) {
            double diff = fabs((double)sounds[i].midi[s]-midi);
            if (best < 0 || diff < best_diff) { best = s; best_diff = diff; }
        }
        int key = sounds[i].midi[best], area = sounds[i].region[best], run = 0;
        for (int s = 0; s < sounds[i].count; s++)
            if (sounds[i].region[s] == area) run++;
        int slot = run > 0 ? index%run : 0;
        if (slot < 0) slot += run;
        for (int s = 0; s < sounds[i].count; s++) {
            if (sounds[i].region[s] != area) continue;
            if (!slot--) { snprintf(file,sizeof(file),"%s",sounds[i].files[s]); break; }
        }
        base = key;
        break;
    }
    pthread_mutex_unlock(&lock);
    if (!*file) return -2;
    char root[1200], assets[1300], path[1400]; struct stat st;
    if (!store_path(root,sizeof(root))) return -1;
    snprintf(assets,sizeof(assets),"%s/assets",root);
    if (lstat(assets,&st) || !S_ISDIR(st.st_mode)) return -1;
    snprintf(path,sizeof(path),"%s/%s",assets,file);
    return smp_acquire_abs(path,base);
}
