#include "collab.h"
#include "collab_flok.h"
#include "collab_clock.h"
#include "collab_crypto.h"
#include "collab_doc.h"
#include "collab_proto.h"
#include "collab_samples.h"
#include "collab_transport.h"
#include "sound_store.h"
#include "websamp.h"
#include "common.h"
#include "javascript.h"
#include "scheduler.h"
#include "track.h"
#include "audio.h"
#include "audio_output.h"
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
/* Engine version claim, matching src/mcp.c. */
#define COLLAB_CLIENT_VERSION "0.1.0"
/* Nick limits from section 13.5. */
#define NICK_BYTES_MAX 32
#define NICK_COLS_MAX 24
/* collab.json access mirrors section 18.3: XDG_CONFIG_HOME or ~/.config. */
#define COLLAB_JSON_BYTES_MAX 65536
#define COLLAB_ALLOW_ROOMS_MAX 16
#define COLLAB_ALLOW_TARGETS_MAX 16
/* Consent is scoped by director URL + room id. collab_url is 512 bytes
   and the room id is 26, so 640 covers the joined key. */
#define COLLAB_ALLOW_ROOM_MAX 640
#define COLLAB_ALLOW_TARGET_MAX 256
static CollabState collab_current_state=COLLAB_IDLE;
static CollabTransport *collab_transport=NULL;
static char collab_url[512]="";
/* Last successful transport config, kept across disconnect and explicit
   leave so a later room operation (e.g. /collab host) can reconnect
   without asking for the URL again. Same sensitivity as collab_url
   (host/port and local TLS paths only, no secrets). Overwritten on
   every successful connect, so it always points at the most recent
   director. */
static CollabConfig collab_last_config;
static int collab_have_last_config=0;
static char collab_tls_ca[512]="";
static char collab_tls_client_cert[512]="";
static char collab_tls_client_key[512]="";
static char collab_nick[64]="";
const char *collab_state_string(CollabState state) {
    switch (state) {
    case COLLAB_IDLE: return "idle";
    case COLLAB_CONNECTING: return "connecting";
    case COLLAB_CONNECTED: return "connected";
    case COLLAB_BACKOFF: return "backoff";
    case COLLAB_FAILED: return "failed";
    }
    return "unknown";
}
CollabState collab_state(void) {
    return collab_current_state;
}
/* --- nick validation (section 13.5) --- */
/* Decode one UTF-8 sequence. Returns the code point and sets *len, or -1. */
static int nick_decode(const uint8_t *s, size_t left, size_t *len) {
    uint8_t first;
    int point;
    if (left==0) return -1;
    first=s[0];
    if (first<0x80) {
        *len=1;
        return first;
    }
    if ((first&0xe0)==0xc0) {
        if (left<2 || (s[1]&0xc0)!=0x80) return -1;
        point=((first&0x1f)<<6)|(s[1]&0x3f);
        if (point<0x80) return -1; /* overlong */
        *len=2;
        return point;
    }
    if ((first&0xf0)==0xe0) {
        if (left<3 || (s[1]&0xc0)!=0x80 || (s[2]&0xc0)!=0x80) return -1;
        point=((first&0x0f)<<12)|((s[1]&0x3f)<<6)|(s[2]&0x3f);
        if (point<0x800) return -1; /* overlong */
        if (point>=0xd800 && point<=0xdfff) return -1; /* surrogate */
        *len=3;
        return point;
    }
    if ((first&0xf8)==0xf0) {
        if (left<4 || (s[1]&0xc0)!=0x80 || (s[2]&0xc0)!=0x80 ||
            (s[3]&0xc0)!=0x80) return -1;
        point=((first&0x07)<<18)|((s[1]&0x3f)<<12)|((s[2]&0x3f)<<6)|
            (s[3]&0x3f);
        if (point<0x10000 || point>0x10ffff) return -1;
        *len=4;
        return point;
    }
    return -1;
}
/* Bidi and format controls are rejected outright (section 13.5). */
static int nick_rejected(int point) {
    if (point<0x20) return 1; /* C0 */
    if (point>=0x7f && point<=0x9f) return 1; /* DEL, C1 */
    if (point==0x061c) return 1;
    if (point==0x200e || point==0x200f) return 1;
    if (point>=0x202a && point<=0x202e) return 1;
    if (point>=0x2066 && point<=0x2069) return 1;
    if (point==0xfeff) return 1;
    if (point>=0xfff9 && point<=0xfffb) return 1;
    return 0;
}
static int nick_combining(int point) {
    if (point>=0x0300 && point<=0x036f) return 1;
    if (point>=0x1ab0 && point<=0x1aff) return 1;
    if (point>=0x1dc0 && point<=0x1dff) return 1;
    if (point>=0x20d0 && point<=0x20ff) return 1;
    if (point>=0xfe20 && point<=0xfe2f) return 1;
    return 0;
}
static int nick_wide(int point) {
    if (point>=0x1100 && point<=0x115f) return 1;
    if (point>=0x2e80 && point<=0x303e) return 1;
    if (point>=0x3041 && point<=0x33ff) return 1;
    if (point>=0x3400 && point<=0x4dbf) return 1;
    if (point>=0x4e00 && point<=0x9fff) return 1;
    if (point>=0xf900 && point<=0xfaff) return 1;
    if (point>=0xff00 && point<=0xff60) return 1;
    if (point>=0xffe0 && point<=0xffe6) return 1;
    if (point>=0x20000 && point<=0x3fffd) return 1;
    return 0;
}
static int nick_space(int point) {
    switch (point) {
    case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x20:
        return 1;
    }
    return 0;
}
static void nick_fail(char *err, size_t errlen, const char *what) {
    if (!err || errlen==0) return;
    snprintf(err,errlen,"nick: %s",what);
    err[errlen-1]=0;
}
/* Validates and normalizes into out (outcap must hold NICK_BYTES_MAX+1).
   Returns the normalized byte length, or -1 with err set. */
static int nick_normalize(const char *name, char *out, size_t outcap,
    char *err, size_t errlen) {
    const uint8_t *bytes;
    size_t left, at=0, cols=0;
    int point, pending_space=0;
    size_t len;
    if (!name) {
        nick_fail(err,errlen,"name required");
        return -1;
    }
    bytes=(const uint8_t *)name;
    left=strnlen(name,NICK_BYTES_MAX+1);
    if (left>NICK_BYTES_MAX) {
        nick_fail(err,errlen,"at most 32 UTF-8 bytes");
        return -1;
    }
    while (left>0) {
        point=nick_decode(bytes,left,&len);
        if (point<0) {
            nick_fail(err,errlen,"invalid UTF-8");
            return -1;
        }
        if (nick_rejected(point)) {
            nick_fail(err,errlen,"control and bidi-control characters are rejected");
            return -1;
        }
        if (nick_space(point)) {
            pending_space=1;
        } else {
            size_t width;
            if (pending_space && at>0) {
                if (at+1>outcap-1) {
                    nick_fail(err,errlen,"at most 32 UTF-8 bytes");
                    return -1;
                }
                out[at++]=' ';
                cols+=1;
            }
            pending_space=0;
            if (nick_combining(point)) {
                width=0;
            } else if (nick_wide(point)) {
                width=2;
            } else {
                width=1;
            }
            if (cols+width>NICK_COLS_MAX) {
                nick_fail(err,errlen,"at most 24 display columns");
                return -1;
            }
            if (at+len>outcap-1) {
                nick_fail(err,errlen,"at most 32 UTF-8 bytes");
                return -1;
            }
            memcpy(out+at,bytes,len);
            at+=len;
            cols+=width;
        }
        bytes+=len;
        left-=len;
    }
    if (at==0) {
        nick_fail(err,errlen,"name required");
        return -1;
    }
    out[at]=0;
    return (int)at;
}
int collab_nick_check(const char *name, char *err, size_t errlen) {
    char normalized[NICK_BYTES_MAX+1];
    return nick_normalize(name,normalized,sizeof(normalized),err,errlen)>=0;
}
/* --- capability gates (section 13.2) --- */
static atomic_int collab_test_allow_remote=0;
static uint8_t collab_challenge[CCR_CHALLENGE_BYTES];
static int collab_have_challenge=0;
static int collab_have_slider_echo=0;
static int collab_have_doc_resync=0;
/* Consent lookup lives below; declared here for the gate. */
static int collab_consent_current(CollabCap cap, const char *target);
void collab_capability_set_test(int allow_remote) {
    collab_test_allow_remote=allow_remote?1:0;
}
int collab_capability_allowed(uint16_t slot, CollabCap cap,
    const char *target) {
    /* A composite with no remote body is entirely local code. Once any
       remote body is present, global transforms can touch every hap and
       a remote hap can forge a smaller id, so every event slot is gated. */
    (void)slot;
    switch (cap) {
    case COLLAB_CAP_OSC:
    case COLLAB_CAP_MIDI_OUT:
    case COLLAB_CAP_LV2:
    case COLLAB_CAP_SAMPLES:
    case COLLAB_CAP_CSOUND:
    case COLLAB_CAP_HYDRA:
        break;
    default:
        return 0;
    }
    if (!collab_remote_code()) return 1;
    if (collab_test_allow_remote) return 1;
    /* Consent is scoped by director URL and room id with exact targets; a
       missing target or room never matches. Call sites must pass the real
       target. Legacy URL-only grants intentionally do not match. */
    if (!target || !target[0]) return 0;
    return collab_consent_current(cap,target);
}
/* --- generated default (section 18.3): adjective-noun, one CSPRNG byte
   per word masked to 7 bits over embedded 128-entry lists. --- */
static const char *const nick_first[128]={
    "amber","azure","birch","brass","bronze","cedar","chalk","copper",
    "coral","cream","crimson","dusk","ember","fern","flint","frost",
    "garnet","ginger","glacier","granite","hazel","honey","indigo","iron",
    "ivory","jade","juniper","kelp","linen","lunar","maple","marble",
    "mossy","misty","nickel","ochre","olive","onyx","opal","pearl",
    "pepper","pine","plum","quartz","raven","reed","rosy","rusty",
    "sage","sandy","sepia","silky","slate","smoky","solar","stone",
    "sunny","tawny","teal","timber","topaz","umber","velvet","wheat",
    "willow","ashen","autumn","brisk","calm","cinder","clear",
    "cosy","dapple","drowsy","eager","fable","fleet","gentle","glimmer",
    "hollow","humming","idle","jolly","kindly","lithe","mellow","nimble",
    "noble","patient","quiet","rapid","restful","rough","rowdy","rural",
    "shady","silent","silver","sleek","slow","small","smooth","snappy",
    "soft","spare","sparkling","spry","still","sturdy","subtle","supple",
    "swift","tender","tidal","tranquil","vivid","warm","wary","wispy",
    "young",
    "frosty","golden","hazy","humble","icy","jovial","lowly","lucky"
};
static const char *const nick_second[128]={
    "otter","owl","fox","wren","mole","vole","heron","newt",
    "badger","beaver","bison","boar","caplin","chough","civet","conch",
    "cricket","dace","dingo","dove","egret","eland","finch","gannet",
    "gecko","grouse","gull","hare","ibex","ibis","jackal","kestrel",
    "koala","lark","lemur","limpet","loon","lynx","magpie","marmot",
    "marten","merlin","mink","mosquito","mussel","ocelot","okapi","osprey",
    "oyster","panda","parrot","perch","pipit","plover","puffin","quail",
    "quokka","robin","rook","sable","salmon","sculpin","shrew","shrike",
    "skink","smelt","snipe","sparrow","stoat","stork","swallow","swiftlet",
    "teal","tench","thrush","tit","toad","torrent","trout","turbot",
    "vicuna","viper","waxwing","weasel","whelk","whimbrel","widgeon","wombat",
    "drum","reed","stone","brook","canyon","comet","dune","fjord",
    "grove","harbor","islet","lagoon","lantern","meadow","meteor",
    "orchard","prairie","quarry","ridge","spruce","summit","tarn","thicket",
    "tundra","valley","alder","aster","clover","dahlia","heather","holly",
    "iris","lichen","lotus","nettle","orchid","petal","poppy","sedge",
    "sorrel",
};
static int nick_random_bytes(uint8_t *out, size_t len) {
#if defined(__linux__) || defined(__OpenBSD__)
    if (getentropy(out,len)==0) return 1;
#endif
    {
        FILE *random=fopen("/dev/urandom","rb");
        size_t got;
        if (!random) return 0;
        got=fread(out,1,len,random);
        fclose(random);
        return got==len;
    }
}
/* --- collab.json (section 18.3) --- */
static int collab_json_path(char *buf, size_t cap);
static int collab_config_dir(char *buf, size_t cap);
static char *collab_read_file(const char *path, size_t *outlen);
static void collab_consent_load(void);
static atomic_int collab_consent_loaded=0;
/* Atomic save of a collab.json root (0600, tmp+rename). Consumes root. */
static int collab_json_write(cJSON *root) {
    char path[1100], dir[1024], tmp[1120];
    char *printed=NULL;
    size_t length;
    int fd, ok=0;
    FILE *file=NULL;
    if (!root) return 0;
    if (!collab_json_path(path,sizeof(path))) {
        cJSON_Delete(root);
        return 0;
    }
    if (!collab_config_dir(dir,sizeof(dir))) {
        cJSON_Delete(root);
        return 0;
    }
    mkdir(dir,0700);
    printed=cJSON_Print(root);
    cJSON_Delete(root);
    if (!printed) return 0;
    length=strlen(printed);
    if (snprintf(tmp,sizeof(tmp),"%s/.collab.json.XXXXXX",dir)>=(int)sizeof(tmp)) {
        free(printed);
        return 0;
    }
    fd=mkstemp(tmp);
    if (fd<0) {
        free(printed);
        return 0;
    }
    if (fchmod(fd,0600)!=0) {
        close(fd);
        unlink(tmp);
        free(printed);
        return 0;
    }
    file=fdopen(fd,"w");
    if (!file) {
        close(fd);
        unlink(tmp);
        free(printed);
        return 0;
    }
    if (fwrite(printed,1,length,file)!=length || fputc('\n',file)==EOF) {
        fclose(file);
        unlink(tmp);
        free(printed);
        return 0;
    }
    if (fclose(file)!=0) {
        unlink(tmp);
        free(printed);
        return 0;
    }
    if (rename(tmp,path)!=0) {
        unlink(tmp);
        free(printed);
        return 0;
    }
    free(printed);
    ok=1;
    return ok;
}
/* Parsed collab.json root, or a fresh object when missing/unreadable. */
static cJSON *collab_json_load(void) {
    char path[1100];
    char *text=NULL;
    cJSON *root=NULL;
    if (!collab_json_path(path,sizeof(path))) return NULL;
    text=collab_read_file(path,NULL);
    if (text) {
        root=cJSON_Parse(text);
        free(text);
        if (root) return root;
    }
    return cJSON_CreateObject();
}
static int collab_config_dir(char *buf, size_t cap) {
    const char *base=getenv("XDG_CONFIG_HOME");
    if (base && base[0]=='/') {
        if (snprintf(buf,cap,"%s/tompouce",base)>=(int)cap) return 0;
        return 1;
    }
    base=getenv("HOME");
    if (!base || !base[0]) return 0;
    if (snprintf(buf,cap,"%s/.config/tompouce",base)>=(int)cap) return 0;
    return 1;
}
static int collab_json_path(char *buf, size_t cap) {
    char dir[1024];
    if (!collab_config_dir(dir,sizeof(dir))) return 0;
    if (snprintf(buf,cap,"%s/collab.json",dir)>=(int)cap) return 0;
    return 1;
}
static char *collab_read_file(const char *path, size_t *outlen) {
    FILE *file=fopen(path,"rb");
    long length;
    char *text;
    size_t got;
    if (!file) return NULL;
    if (fseek(file,0,SEEK_END)!=0) {
        fclose(file);
        return NULL;
    }
    length=ftell(file);
    if (length<0 || length>(long)COLLAB_JSON_BYTES_MAX) {
        fclose(file);
        return NULL;
    }
    rewind(file);
    text=malloc((size_t)length+1);
    if (!text) {
        fclose(file);
        return NULL;
    }
    got=fread(text,1,(size_t)length,file);
    fclose(file);
    if (got!=(size_t)length) {
        free(text);
        return NULL;
    }
    text[length]=0;
    if (outlen) *outlen=(size_t)length;
    return text;
}
static int collab_load_stored_nick(char *buf, size_t cap) {
    char path[1100], normalized[NICK_BYTES_MAX+1], err[128];
    char *text=NULL;
    cJSON *root=NULL, *item=NULL;
    int ok=0;
    if (!collab_json_path(path,sizeof(path))) return 0;
    text=collab_read_file(path,NULL);
    if (!text) return 0;
    root=cJSON_Parse(text);
    free(text);
    if (!root) return 0;
    item=cJSON_GetObjectItemCaseSensitive(root,"nick");
    if (cJSON_IsString(item) && item->valuestring &&
        nick_normalize(item->valuestring,normalized,sizeof(normalized),
            err,sizeof(err))>=0) {
        size_t n=strlen(normalized);
        if (n<cap) {
            memcpy(buf,normalized,n+1);
            ok=1;
        }
    }
    cJSON_Delete(root);
    return ok;
}
static int collab_store_nick(const char *nick) {
    cJSON *root=NULL;
    if (!nick) return 0;
    root=collab_json_load();
    if (!root) return 0;
    cJSON_DeleteItemFromObjectCaseSensitive(root,"nick");
    if (!cJSON_AddStringToObject(root,"nick",nick)) {
        cJSON_Delete(root);
        return 0;
    }
    return collab_json_write(root);
}
static void collab_set_nick(const char *nick) {
    size_t n=strlen(nick);
    if (n>=sizeof(collab_nick)) n=sizeof(collab_nick)-1;
    memcpy(collab_nick,nick,n);
    collab_nick[n]=0;
}
static int collab_ensure_nick(const char *override, char *err, size_t errlen) {
    char normalized[NICK_BYTES_MAX+1];
    uint8_t draw[2];
    /* --collab-nick wins for the run and is never written back. */
    if (override && override[0]) {
        if (nick_normalize(override,normalized,sizeof(normalized),
                err,errlen)<0) return 0;
        collab_set_nick(normalized);
        return 1;
    }
    if (collab_load_stored_nick(normalized,sizeof(normalized))) {
        collab_set_nick(normalized);
        return 1;
    }
    /* Generated default, saved before connecting so it stays stable. */
    if (!nick_random_bytes(draw,sizeof(draw))) {
        if (err && errlen>0) {
            snprintf(err,errlen,"nick: no randomness available");
            err[errlen-1]=0;
        }
        return 0;
    }
    if (snprintf(normalized,sizeof(normalized),"%s-%s",
            nick_first[draw[0]&0x7f],
            nick_second[draw[1]&0x7f])>=(int)sizeof(normalized)) {
        if (err && errlen>0) {
            snprintf(err,errlen,"nick: generated name too long");
            err[errlen-1]=0;
        }
        return 0;
    }
    collab_set_nick(normalized);
    if (!collab_store_nick(normalized) && err && errlen>0) {
        /* A failed write must never block the join: keep the session
           name and say so once. */
        snprintf(err,errlen,"nick: kept %s for this session (save failed)",
            normalized);
        err[errlen-1]=0;
    }
    return 1;
}
int collab_nick_get(char *buf, size_t cap) {
    size_t n;
    if (!buf || cap==0) return 0;
    n=strlen(collab_nick);
    if (n>=cap) return 0;
    memcpy(buf,collab_nick,n+1);
    return 1;
}
int collab_nick_set(const char *name, char *err, size_t errlen) {
    char normalized[NICK_BYTES_MAX+1];
    if (nick_normalize(name,normalized,sizeof(normalized),err,errlen)<0)
        return 0;
    collab_set_nick(normalized);
    if (!collab_store_nick(normalized)) {
        if (err && errlen>0) {
            snprintf(err,errlen,"nick: kept %s for this session (save failed)",
                normalized);
            err[errlen-1]=0;
        }
    }
    return 1;
}
/* --- session (section 10.1, Phase 0 subset) --- */
/* Forward declarations for the M2 flow state below. */
static void collab_session_reset(void);
static void collab_fail(char *err, size_t errlen, const char *what);
void collab_disconnect(void) {
    collab_consent_pending_clear();
    ctr_close(collab_transport);
    collab_transport=NULL;
    collab_url[0]=0;
    collab_have_challenge=0;
    collab_have_slider_echo=0;
    collab_have_doc_resync=0;
    collab_room_reset();
    collab_session_reset();
    collab_current_state=COLLAB_IDLE;
}
static int collab_hello(CollabTransport *ct, char *err, size_t errlen) {
    cJSON *hello=cJSON_CreateObject();
    cJSON *client=NULL, *caps=NULL, *proto=NULL;
    char *text=NULL;
    int ok=0, is_binary=0;
    uint8_t *reply=NULL;
    size_t replylen=0;
    cJSON *welcome=NULL, *type=NULL;
    if (!hello) {
        if (err && errlen>0) snprintf(err,errlen,"collab: out of memory");
        return 0;
    }
    client=cJSON_AddObjectToObject(hello,"client");
    caps=cJSON_CreateArray();
    proto=cJSON_CreateArray();
    if (!client || !caps || !proto) goto done;
    cJSON_AddStringToObject(hello,"t","hello");
    cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
    cJSON_AddItemToObject(hello,"proto",proto);
    proto=NULL;
    cJSON_AddStringToObject(client,"name","tompouce");
    cJSON_AddStringToObject(client,"version",COLLAB_CLIENT_VERSION);
    cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
    cJSON_AddItemToArray(caps,cJSON_CreateString("sliders"));
    cJSON_AddItemToArray(caps,cJSON_CreateString("slider-echo"));
    cJSON_AddItemToArray(caps,cJSON_CreateString(CP_CAP_RESYNC));
    cJSON_AddItemToObject(hello,"caps",caps);
    caps=NULL;
    text=cJSON_PrintUnformatted(hello);
    if (!text) goto done;
    if (!ctr_send_text(ct,text,0)) {
        if (err && errlen>0) snprintf(err,errlen,"collab: hello send failed");
        goto done;
    }
    if (ctr_recv(ct,&is_binary,&reply,&replylen,10000)<=0 || is_binary ||
        !reply) {
        if (err && errlen>0)
            snprintf(err,errlen,"collab: no welcome from director");
        goto done;
    }
    welcome=cJSON_ParseWithLength((const char *)reply,replylen);
    if (!welcome) {
        if (err && errlen>0)
            snprintf(err,errlen,"collab: bad welcome frame");
        goto done;
    }
    type=cJSON_GetObjectItemCaseSensitive(welcome,"t");
    if (!cJSON_IsString(type) || strcmp(type->valuestring,"welcome")!=0) {
        if (err && errlen>0)
            snprintf(err,errlen,"collab: expected welcome");
        goto done;
    }
    {
        const cJSON *challenge=cJSON_GetObjectItemCaseSensitive(welcome,
            "challenge");
        size_t outlen=0;
        collab_have_challenge=0;
        if (cJSON_IsString(challenge) && challenge->valuestring &&
            cp_b64_decode(challenge->valuestring,collab_challenge,
                sizeof(collab_challenge),&outlen) &&
            outlen==sizeof(collab_challenge)) {
            collab_have_challenge=1;
        }
    }
    {
        const cJSON *offered=cJSON_GetObjectItemCaseSensitive(welcome,"caps");
        const cJSON *item;
        if (cJSON_IsArray(offered)) {
            cJSON_ArrayForEach(item,offered) {
                if (!cJSON_IsString(item)) continue;
                if (!strcmp(item->valuestring,"slider-echo"))
                    collab_have_slider_echo=1;
                if (!strcmp(item->valuestring,CP_CAP_RESYNC))
                    collab_have_doc_resync=1;
            }
        }
    }
    ok=1;
done:
    cJSON_Delete(welcome);
    free(reply);
    free(text);
    cJSON_Delete(hello);
    return ok;
}
int collab_connect(const CollabConfig *cfg, char *err, size_t errlen) {
    CollabTransport *ct;
    char fail[256]="";
    if (!cfg || !cfg->url[0] ||
        strnlen(cfg->url,sizeof(cfg->url))==sizeof(cfg->url) ||
        strnlen(cfg->nick_override,sizeof(cfg->nick_override))==
            sizeof(cfg->nick_override) ||
        strnlen(cfg->ca_file,sizeof(cfg->ca_file))==sizeof(cfg->ca_file) ||
        strnlen(cfg->client_cert,sizeof(cfg->client_cert))==
            sizeof(cfg->client_cert) ||
        strnlen(cfg->client_key,sizeof(cfg->client_key))==
            sizeof(cfg->client_key)) {
        if (err && errlen>0) snprintf(err,errlen,"collab: bad config");
        return 0;
    }
    /* A Tompouce room owns collab_room; a Flok bridge cannot coexist with it. */
    collab_flok_disconnect();
    /* Persisted grants must be in place before room code reaches a gate;
       the gate paths themselves never touch the filesystem. */
    if (!collab_consent_loaded) collab_consent_load();
    collab_disconnect();
    collab_current_state=COLLAB_CONNECTING;
    if (!ccr_init()) {
        collab_current_state=COLLAB_FAILED;
        if (err && errlen>0) snprintf(err,errlen,"collab: sodium init failed");
        return 0;
    }
    if (!collab_ensure_nick(cfg->nick_override[0]?cfg->nick_override:NULL,
            fail,sizeof(fail))) {
        collab_current_state=COLLAB_FAILED;
        if (err && errlen>0) {
            snprintf(err,errlen,"%s",fail);
            err[errlen-1]=0;
        }
        return 0;
    }
    ct=ctr_open_tls(cfg->url,CP_SUBPROTOCOL,cfg->ca_file,
        cfg->client_cert,cfg->client_key,fail,sizeof(fail));
    if (!ct) {
        collab_current_state=COLLAB_FAILED;
        if (err && errlen>0) {
            snprintf(err,errlen,"%s",fail);
            err[errlen-1]=0;
        }
        return 0;
    }
    if (!collab_hello(ct,fail,sizeof(fail))) {
        collab_current_state=COLLAB_FAILED;
        ctr_close(ct);
        if (err && errlen>0) {
            snprintf(err,errlen,"%s",fail);
            err[errlen-1]=0;
        }
        return 0;
    }
    collab_transport=ct;
    /* A different director has a different monotonic clock: drop the
       offset/drift and audio fits so the new room maps against the new
       server time. Same-director reconnects keep their converged fits
       (room switches must not reconverge: see collab_doc_session_reset). */
    if (collab_have_last_config && strcmp(collab_last_config.url,cfg->url))
        collab_clock_reset();
    snprintf(collab_url,sizeof(collab_url),"%s",cfg->url);
    snprintf(collab_tls_ca,sizeof(collab_tls_ca),"%s",cfg->ca_file);
    snprintf(collab_tls_client_cert,sizeof(collab_tls_client_cert),"%s",
        cfg->client_cert);
    snprintf(collab_tls_client_key,sizeof(collab_tls_client_key),"%s",
        cfg->client_key);
    collab_current_state=COLLAB_CONNECTED;
    collab_last_config=*cfg;
    collab_have_last_config=1;
    /* A stored-generated nick that failed to save warned inside
       collab_ensure_nick; surface it once here without failing. */
    if (fail[0] && err && errlen>0) {
        snprintf(err,errlen,"%s",fail);
        err[errlen-1]=0;
    }
    return 1;
}
/* Per capability, room-scoped exact-target allows. Bounded static tables:
   consent is checked per event on the generator, so no allocation there. */
typedef struct {
    char room[COLLAB_ALLOW_ROOM_MAX+1];
    char targets[COLLAB_ALLOW_TARGETS_MAX][COLLAB_ALLOW_TARGET_MAX+1];
    int ntargets;
} CollabAllowRoom;
static CollabAllowRoom collab_allow_osc[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_allow_midi[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_allow_lv2[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_allow_samples[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_allow_csound[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_allow_hydra[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_allow_shared_sound[COLLAB_ALLOW_ROOMS_MAX];
/* Session refusals: a prompt answered "no" is not repeated for the same
   room, capability and target until the process restarts. Grants remain
   the persisted decision; a refusal only suppresses the prompt. */
static CollabAllowRoom collab_refuse_osc[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_refuse_midi[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_refuse_lv2[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_refuse_samples[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_refuse_csound[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_refuse_hydra[COLLAB_ALLOW_ROOMS_MAX];
static CollabAllowRoom collab_refuse_shared_sound[COLLAB_ALLOW_ROOMS_MAX];
typedef struct {
    int active;
    CollabCap cap;
    char room[COLLAB_ALLOW_ROOM_MAX+1];
    char target[COLLAB_ALLOW_TARGET_MAX+1];
} CollabConsentPending;
static pthread_mutex_t collab_consent_pending_mu=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t collab_consent_mu=PTHREAD_MUTEX_INITIALIZER;
static char collab_consent_scope[COLLAB_ALLOW_ROOM_MAX+1];
static atomic_int collab_samples_refresh;
static CollabConsentPending collab_consent_pending;
static const CollabCap collab_stored_caps[]={
    COLLAB_CAP_OSC,COLLAB_CAP_MIDI_OUT,COLLAB_CAP_LV2,
    COLLAB_CAP_SAMPLES,COLLAB_CAP_CSOUND,COLLAB_CAP_HYDRA,
    COLLAB_CAP_SHARED_SOUND
};
/* User-sound sharing opt-in (§11.2, D6): imported sound groups the user
   explicitly agreed to upload as blobs. Persisted under "sample_share". */
#define COLLAB_SHARE_MAX 16
#define COLLAB_SHARE_NAME_MAX 63
static char collab_shared_sounds[COLLAB_SHARE_MAX][COLLAB_SHARE_NAME_MAX+1];
static int collab_shared_count;
static char collab_shared_room[640];
#define COLLAB_JOIN_HOSTS_MAX 16
#define COLLAB_JOIN_HOST_MAX 255
static int collab_join_confirm=1;
static char collab_join_hosts[COLLAB_JOIN_HOSTS_MAX][COLLAB_JOIN_HOST_MAX+1];
static int collab_join_host_count;
static const char *collab_cap_key(CollabCap cap) {
    switch (cap) {
    case COLLAB_CAP_OSC: return "osc";
    case COLLAB_CAP_MIDI_OUT: return "midi_out";
    case COLLAB_CAP_LV2: return "lv2";
    case COLLAB_CAP_SAMPLES: return "samples";
    case COLLAB_CAP_CSOUND: return "csound";
    case COLLAB_CAP_HYDRA: return "hydra";
    case COLLAB_CAP_SHARED_SOUND: return "shared_sound";
    }
    return NULL;
}
static CollabAllowRoom *collab_allow_table(CollabCap cap) {
    switch (cap) {
    case COLLAB_CAP_OSC: return collab_allow_osc;
    case COLLAB_CAP_MIDI_OUT: return collab_allow_midi;
    case COLLAB_CAP_LV2: return collab_allow_lv2;
    case COLLAB_CAP_SAMPLES: return collab_allow_samples;
    case COLLAB_CAP_CSOUND: return collab_allow_csound;
    case COLLAB_CAP_HYDRA: return collab_allow_hydra;
    case COLLAB_CAP_SHARED_SOUND: return collab_allow_shared_sound;
    }
    return NULL;
}
static CollabAllowRoom *collab_refuse_table(CollabCap cap) {
    switch (cap) {
    case COLLAB_CAP_OSC: return collab_refuse_osc;
    case COLLAB_CAP_MIDI_OUT: return collab_refuse_midi;
    case COLLAB_CAP_LV2: return collab_refuse_lv2;
    case COLLAB_CAP_SAMPLES: return collab_refuse_samples;
    case COLLAB_CAP_CSOUND: return collab_refuse_csound;
    case COLLAB_CAP_HYDRA: return collab_refuse_hydra;
    case COLLAB_CAP_SHARED_SOUND: return collab_refuse_shared_sound;
    }
    return NULL;
}
static int collab_allow_valid(const char *room, const char *target) {
    size_t rl, tl;
    if (!room || !target) return 0;
    rl=strlen(room);
    tl=strlen(target);
    return rl>0 && rl<=COLLAB_ALLOW_ROOM_MAX && tl>0 &&
        tl<=COLLAB_ALLOW_TARGET_MAX;
}
static int collab_allow_room_index(CollabAllowRoom *table, const char *room) {
    int i, free_slot=-1;
    for (i=0;i<COLLAB_ALLOW_ROOMS_MAX;i++) {
        if (!table[i].room[0]) {
            if (free_slot<0) free_slot=i;
            continue;
        }
        if (!strcmp(table[i].room,room)) return i;
    }
    return free_slot;
}
static int collab_consent_listed(CollabAllowRoom *table, const char *room,
    const char *target) {
    int i, j;
    if (!table || !collab_allow_valid(room,target)) return 0;
    for (i=0;i<COLLAB_ALLOW_ROOMS_MAX;i++) {
        if (strcmp(table[i].room,room)) continue;
        for (j=0;j<table[i].ntargets;j++) {
            if (!strcmp(table[i].targets[j],target)) return 1;
        }
    }
    return 0;
}
static int collab_consent_has(CollabCap cap, const char *room,
    const char *target) {
    return collab_consent_listed(collab_allow_table(cap),room,target);
}
static int collab_consent_current(CollabCap cap, const char *target) {
    int allowed;
    if (pthread_mutex_trylock(&collab_consent_mu)!=0) return 0;
    allowed=collab_consent_has(cap,collab_consent_scope,target);
    pthread_mutex_unlock(&collab_consent_mu);
    return allowed;
}
static int collab_consent_refused(CollabCap cap, const char *room,
    const char *target) {
    return collab_consent_listed(collab_refuse_table(cap),room,target);
}
static int collab_consent_refuse_add(CollabCap cap, const char *room,
    const char *target) {
    CollabAllowRoom *table=collab_refuse_table(cap);
    int ri, i;
    if (!table || !collab_allow_valid(room,target)) return 0;
    ri=collab_allow_room_index(table,room);
    if (ri<0) return 0;
    if (!table[ri].room[0]) {
        snprintf(table[ri].room,sizeof(table[ri].room),"%s",room);
        table[ri].ntargets=0;
    }
    for (i=0;i<table[ri].ntargets;i++)
        if (!strcmp(table[ri].targets[i],target)) return 1;
    if (table[ri].ntargets>=COLLAB_ALLOW_TARGETS_MAX) return 0;
    snprintf(table[ri].targets[table[ri].ntargets],
        sizeof(table[ri].targets[table[ri].ntargets]),"%s",target);
    table[ri].ntargets++;
    return 1;
}
static void collab_consent_refuse_remove(CollabCap cap, const char *room,
    const char *target) {
    CollabAllowRoom *table=collab_refuse_table(cap);
    int ri, i;
    if (!table || !collab_allow_valid(room,target)) return;
    for (ri=0;ri<COLLAB_ALLOW_ROOMS_MAX;ri++) {
        if (strcmp(table[ri].room,room)) continue;
        for (i=0;i<table[ri].ntargets;i++) {
            if (strcmp(table[ri].targets[i],target)) continue;
            table[ri].ntargets--;
            memmove(table[ri].targets[i],table[ri].targets[i+1],
                (size_t)(table[ri].ntargets-i)*
                    sizeof(table[ri].targets[0]));
            if (!table[ri].ntargets) table[ri].room[0]=0;
            return;
        }
    }
}
/* Push the in-memory tables into root under "allow". */
static int collab_consent_save_json(cJSON *root) {
    cJSON *allow=NULL, *capobj=NULL, *roomobj=NULL;
    int c, i, j;
    if (!root) return 0;
    cJSON_DeleteItemFromObjectCaseSensitive(root,"allow");
    allow=cJSON_CreateObject();
    if (!allow) return 0;
    for (c=0;c<(int)(sizeof(collab_stored_caps)/sizeof(collab_stored_caps[0]));c++) {
        CollabAllowRoom *table=collab_allow_table(collab_stored_caps[c]);
        capobj=cJSON_CreateObject();
        if (!capobj) {
            cJSON_Delete(allow);
            return 0;
        }
        for (i=0;i<COLLAB_ALLOW_ROOMS_MAX;i++) {
            cJSON *list;
            if (!table[i].room[0]) continue;
            list=cJSON_CreateArray();
            if (!list) {
                cJSON_Delete(allow);
                return 0;
            }
            for (j=0;j<table[i].ntargets;j++) {
                if (!cJSON_AddItemToArray(list,
                        cJSON_CreateString(table[i].targets[j]))) {
                    cJSON_Delete(list);
                    cJSON_Delete(allow);
                    return 0;
                }
            }
            roomobj=list;
            if (!cJSON_AddItemToObject(capobj,table[i].room,roomobj)) {
                cJSON_Delete(roomobj);
                cJSON_Delete(allow);
                return 0;
            }
        }
        if (!cJSON_AddItemToObject(allow,collab_cap_key(collab_stored_caps[c]),capobj)) {
            cJSON_Delete(capobj);
            cJSON_Delete(allow);
            return 0;
        }
    }
    if (!cJSON_AddItemToObject(root,"allow",allow)) {
        cJSON_Delete(allow);
        return 0;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(root,"sample_share");
    cJSON_DeleteItemFromObjectCaseSensitive(root,"sample_share_room");
    if (collab_shared_count) {
        cJSON *shared=cJSON_CreateArray();
        int s;
        if (!shared) return 0;
        for (s=0;s<collab_shared_count;s++) {
            if (!cJSON_AddItemToArray(shared,
                    cJSON_CreateString(collab_shared_sounds[s]))) {
                cJSON_Delete(shared);
                return 0;
            }
        }
        if (!cJSON_AddItemToObject(root,"sample_share",shared)) {
            cJSON_Delete(shared);
            return 0;
        }
        cJSON_AddStringToObject(root,"sample_share_room",collab_shared_room);
    }
    return 1;
}
static void collab_consent_clear(void) {
    memset(collab_allow_osc,0,sizeof(collab_allow_osc));
    memset(collab_allow_midi,0,sizeof(collab_allow_midi));
    memset(collab_allow_lv2,0,sizeof(collab_allow_lv2));
    memset(collab_allow_samples,0,sizeof(collab_allow_samples));
    memset(collab_allow_csound,0,sizeof(collab_allow_csound));
    memset(collab_allow_hydra,0,sizeof(collab_allow_hydra));
    memset(collab_allow_shared_sound,0,sizeof(collab_allow_shared_sound));
    collab_join_confirm=1;
    collab_join_host_count=0;
    memset(collab_join_hosts,0,sizeof(collab_join_hosts));
    memset(collab_shared_sounds,0,sizeof(collab_shared_sounds));
    collab_shared_count=0;
    collab_shared_room[0]=0;
}
static void collab_join_handler_load(const cJSON *root) {
    const cJSON *handler=cJSON_GetObjectItemCaseSensitive(root,"join_handler");
    const cJSON *confirm=cJSON_IsObject(handler)?
        cJSON_GetObjectItemCaseSensitive(handler,"confirm"):NULL;
    const cJSON *hosts=cJSON_IsObject(handler)?
        cJSON_GetObjectItemCaseSensitive(handler,"allowed_hosts"):NULL;
    const cJSON *host=NULL;
    if (cJSON_IsBool(confirm)) collab_join_confirm=cJSON_IsTrue(confirm);
    if (cJSON_IsArray(hosts)) {
        cJSON_ArrayForEach(host,hosts) {
            size_t len;
            if (!cJSON_IsString(host) || !host->valuestring) continue;
            len=strlen(host->valuestring);
            if (!len || len>COLLAB_JOIN_HOST_MAX ||
                collab_join_host_count>=COLLAB_JOIN_HOSTS_MAX) continue;
            snprintf(collab_join_hosts[collab_join_host_count++],
                sizeof(collab_join_hosts[0]),"%s",host->valuestring);
        }
    }
    if (!collab_join_confirm && !collab_join_host_count) collab_join_confirm=1;
}
/* Rebuild the in-memory tables from collab.json. Malformed entries are
   skipped; bounds from the static tables apply. */
static void collab_consent_load_locked(void) {
    char path[1100];
    char *text=NULL;
    cJSON *root=NULL, *allow=NULL;
    int c;
    collab_consent_clear();
    collab_consent_loaded=1;
    if (!collab_json_path(path,sizeof(path))) return;
    text=collab_read_file(path,NULL);
    if (!text) return;
    root=cJSON_Parse(text);
    free(text);
    if (!root) return;
    collab_join_handler_load(root);
    {
        const cJSON *shared=cJSON_GetObjectItemCaseSensitive(root,
            "sample_share");
        const cJSON *room=cJSON_GetObjectItemCaseSensitive(root,
            "sample_share_room");
        const cJSON *name=NULL;
        if (cJSON_IsString(room) && room->valuestring &&
            room->valuestring[0] &&
            strlen(room->valuestring)<sizeof(collab_shared_room))
            snprintf(collab_shared_room,sizeof(collab_shared_room),"%s",
                room->valuestring);
        cJSON_ArrayForEach(name,shared) {
            if (!cJSON_IsString(name) || !name->valuestring ||
                !name->valuestring[0] ||
                strlen(name->valuestring)>COLLAB_SHARE_NAME_MAX ||
                collab_shared_count>=COLLAB_SHARE_MAX)
                continue;
            snprintf(collab_shared_sounds[collab_shared_count++],
                sizeof(collab_shared_sounds[0]),"%s",name->valuestring);
        }
    }
    allow=cJSON_GetObjectItemCaseSensitive(root,"allow");
    if (!cJSON_IsObject(allow)) {
        cJSON_Delete(root);
        return;
    }
    for (c=0;c<(int)(sizeof(collab_stored_caps)/sizeof(collab_stored_caps[0]));c++) {
        CollabAllowRoom *table=collab_allow_table(collab_stored_caps[c]);
        const cJSON *capobj=cJSON_GetObjectItemCaseSensitive(allow,
            collab_cap_key(collab_stored_caps[c]));
        const cJSON *roomobj=NULL;
        if (!cJSON_IsObject(capobj)) continue;
        cJSON_ArrayForEach(roomobj,capobj) {
            const cJSON *target=NULL;
            int ri;
            if (!roomobj->string || !roomobj->string[0] ||
                strlen(roomobj->string)>COLLAB_ALLOW_ROOM_MAX) continue;
            if (!cJSON_IsArray(roomobj)) continue;
            ri=collab_allow_room_index(table,roomobj->string);
            if (ri<0 || table[ri].room[0]) continue;
            snprintf(table[ri].room,sizeof(table[ri].room),"%s",
                roomobj->string);
            cJSON_ArrayForEach(target,roomobj) {
                if (!cJSON_IsString(target) || !target->valuestring ||
                    !target->valuestring[0] ||
                    strlen(target->valuestring)>COLLAB_ALLOW_TARGET_MAX)
                    continue;
                if (table[ri].ntargets>=COLLAB_ALLOW_TARGETS_MAX) break;
                snprintf(table[ri].targets[table[ri].ntargets],
                    sizeof(table[ri].targets[table[ri].ntargets]),"%s",
                    target->valuestring);
                table[ri].ntargets++;
            }
            if (!table[ri].ntargets) table[ri].room[0]=0;
        }
    }
    cJSON_Delete(root);
}
static void collab_consent_load(void) {
    pthread_mutex_lock(&collab_consent_mu);
    collab_consent_load_locked();
    pthread_mutex_unlock(&collab_consent_mu);
}
void collab_consent_reload(void) {
    collab_consent_load();
}
int collab_consent_pending_get(CollabCap *cap, char *room, size_t roomcap,
    char *target, size_t targetcap) {
    int active;
    if (!cap || !room || !roomcap || !target || !targetcap) return 0;
    pthread_mutex_lock(&collab_consent_pending_mu);
    active=collab_consent_pending.active;
    if (active) {
        *cap=collab_consent_pending.cap;
        snprintf(room,roomcap,"%s",collab_consent_pending.room);
        snprintf(target,targetcap,"%s",collab_consent_pending.target);
    }
    pthread_mutex_unlock(&collab_consent_pending_mu);
    return active;
}
void collab_consent_pending_clear(void) {
    pthread_mutex_lock(&collab_consent_pending_mu);
    memset(&collab_consent_pending,0,sizeof(collab_consent_pending));
    pthread_mutex_unlock(&collab_consent_pending_mu);
}
/* --- output-latency trim (§8.5 L_user): manual per-backend milliseconds,
   persisted in collab.json under "latency_trim". Bounded to ±500 ms. */
#define COLLAB_TRIM_MIN_MS (-500)
#define COLLAB_TRIM_MAX_MS 500
#define COLLAB_TRIM_BACKENDS 8
typedef struct {
    char backend[32];
    int ms;
    int used;
} CollabTrim;
static CollabTrim collab_trims[COLLAB_TRIM_BACKENDS];
static int collab_trim_loaded=0;
/* Total-latency cache generation: bumped by set_trim so a trim change
   takes effect on the next query instead of waiting out the 1 s TTL. */
static unsigned collab_latency_gen=0;
static const char *collab_trim_backend(void) {
    const char *name=audio_output_name();
    return name&&*name?name:"default";
}
static int collab_trim_slot(const char *backend) {
    int i, free_at=-1;
    for (i=0;i<COLLAB_TRIM_BACKENDS;i++) {
        if (collab_trims[i].used && !strcmp(collab_trims[i].backend,
                backend)) return i;
        if (!collab_trims[i].used && free_at<0) free_at=i;
    }
    return free_at;
}
static void collab_trim_load(void) {
    char path[1100], *text=NULL;
    cJSON *root=NULL, *obj=NULL, *entry=NULL;
    int i;
    for (i=0;i<COLLAB_TRIM_BACKENDS;i++) {
        collab_trims[i].used=0;
        collab_trims[i].ms=0;
        collab_trims[i].backend[0]=0;
    }
    collab_trim_loaded=1;
    if (!collab_json_path(path,sizeof(path))) return;
    text=collab_read_file(path,NULL);
    if (!text) return;
    root=cJSON_Parse(text);
    free(text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }
    obj=cJSON_GetObjectItemCaseSensitive(root,"latency_trim");
    if (cJSON_IsObject(obj)) {
        cJSON_ArrayForEach(entry,obj) {
            const char *name=entry->string;
            double v;
            int at;
            if (!name || !*name ||
                strlen(name)>=sizeof(collab_trims[0].backend) ||
                !cJSON_IsNumber(entry)) continue;
            v=entry->valuedouble;
            if (!isfinite(v) || v<COLLAB_TRIM_MIN_MS ||
                v>COLLAB_TRIM_MAX_MS || floor(v)!=v) continue;
            at=collab_trim_slot(name);
            if (at<0) continue;
            snprintf(collab_trims[at].backend,
                sizeof(collab_trims[at].backend),"%s",name);
            collab_trims[at].ms=(int)v;
            collab_trims[at].used=1;
        }
    }
    cJSON_Delete(root);
}
void collab_latency_reload(void) {
    collab_trim_load();
    collab_latency_gen++;
}
int collab_latency_trim_ms(void) {
    const char *backend;
    int i;
    if (!collab_trim_loaded) collab_trim_load();
    backend=collab_trim_backend();
    for (i=0;i<COLLAB_TRIM_BACKENDS;i++)
        if (collab_trims[i].used &&
            !strcmp(collab_trims[i].backend,backend))
            return collab_trims[i].ms;
    return 0;
}
int collab_latency_set_trim(int ms, char *err, size_t errlen) {
    cJSON *root=NULL, *obj=NULL, *item=NULL;
    char backend[32];
    int at, old_ms=0, old_used=0;
    if (ms<COLLAB_TRIM_MIN_MS || ms>COLLAB_TRIM_MAX_MS) {
        collab_fail(err,errlen,"collab: trim must be -500..500 ms");
        return 0;
    }
    if (!collab_trim_loaded) collab_trim_load();
    snprintf(backend,sizeof(backend),"%s",collab_trim_backend());
    at=collab_trim_slot(backend);
    if (at<0) {
        collab_fail(err,errlen,"collab: trim table full");
        return 0;
    }
    old_ms=collab_trims[at].ms;
    old_used=collab_trims[at].used;
    snprintf(collab_trims[at].backend,sizeof(collab_trims[at].backend),"%s",
        backend);
    collab_trims[at].ms=ms;
    collab_trims[at].used=1;
    root=collab_json_load();
    if (!root) {
        collab_fail(err,errlen,"collab: cannot load collab.json");
        goto fail;
    }
    obj=cJSON_GetObjectItemCaseSensitive(root,"latency_trim");
    if (!cJSON_IsObject(obj)) {
        obj=cJSON_CreateObject();
        if (!obj) {
            cJSON_Delete(root);
            collab_fail(err,errlen,"collab: out of memory");
            goto fail;
        }
        cJSON_AddItemToObject(root,"latency_trim",obj);
    }
    cJSON_DeleteItemFromObject(obj,backend);
    item=cJSON_CreateNumber((double)ms);
    if (!item) {
        cJSON_Delete(root);
        collab_fail(err,errlen,"collab: out of memory");
        goto fail;
    }
    cJSON_AddItemToObject(obj,backend,item);
    if (!collab_json_write(root)) {
        collab_fail(err,errlen,"collab: cannot write collab.json");
        goto fail;
    }
    collab_latency_gen++;
    return 1;
fail:
    collab_trims[at].ms=old_ms;
    collab_trims[at].used=old_used;
    return 0;
}
/* Total output latency in microseconds (§8.5): measured backend latency
   or the 20 ms default when unknown, plus the manual per-backend trim.
   Cached for 1 s: backend queries can block (Pulse round trip), and the
   generator asks every iteration. Trim changes bump the generation and
   take effect on the next query. */
double collab_latency_total_us(void) {
    static double cached_total=20000.0;
    static double cached_at=-1.0;
    static unsigned cached_gen=0;
    double now=now_seconds();
    if (cached_at>=0.0 && now-cached_at<1.0 &&
        cached_gen==collab_latency_gen) return cached_total;
    {
        double out=audio_output_latency_seconds();
        /* A real output latency is milliseconds. A larger value means a
           backend units bug; never let it steer the room mapping. */
        if (!isfinite(out) || out<0.0 || out>2.0) out=0.020;
        cached_total=out*1000000.0+(double)collab_latency_trim_ms()*1000.0;
    }
    cached_at=now;
    cached_gen=collab_latency_gen;
    return cached_total;
}
static int collab_join_host_allowed_locked(const char *host) {
    int i;
    if (!host || !*host) return 0;
    if (!collab_join_host_count) return 1;
    for (i=0;i<collab_join_host_count;i++)
        if (!strcasecmp(collab_join_hosts[i],host)) return 1;
    return 0;
}
int collab_join_host_allowed(const char *host) {
    int ok;
    pthread_mutex_lock(&collab_consent_mu);
    if (!collab_consent_loaded) collab_consent_load_locked();
    ok=collab_join_host_allowed_locked(host);
    pthread_mutex_unlock(&collab_consent_mu);
    return ok;
}
int collab_join_needs_consent(const char *host) {
    int needed;
    pthread_mutex_lock(&collab_consent_mu);
    if (!collab_consent_loaded) collab_consent_load_locked();
    needed=collab_join_confirm || !collab_join_host_allowed_locked(host);
    pthread_mutex_unlock(&collab_consent_mu);
    return needed;
}
static int collab_allow_locked(CollabCap cap, const char *room,
    const char *target) {
    CollabAllowRoom *table=collab_allow_table(cap);
    cJSON *root=NULL;
    int ri, i;
    if (!table || !collab_allow_valid(room,target)) return 0;
    ri=collab_allow_room_index(table,room);
    if (ri<0) return 0;
    if (!table[ri].room[0]) {
        snprintf(table[ri].room,sizeof(table[ri].room),"%s",room);
        table[ri].ntargets=0;
    }
    for (i=0;i<table[ri].ntargets;i++) {
        if (!strcmp(table[ri].targets[i],target)) {
            collab_consent_refuse_remove(cap,room,target);
            return 1;
        }
    }
    if (table[ri].ntargets>=COLLAB_ALLOW_TARGETS_MAX) return 0;
    snprintf(table[ri].targets[table[ri].ntargets],
        sizeof(table[ri].targets[table[ri].ntargets]),"%s",target);
    table[ri].ntargets++;
    /* Fail closed: roll back when the file cannot be written. */
    root=collab_json_load();
    if (!root || !collab_consent_save_json(root) ||
        !collab_json_write(root)) {
        table[ri].ntargets--;
        if (!table[ri].ntargets) table[ri].room[0]=0;
        return 0;
    }
    collab_consent_refuse_remove(cap,room,target);
    return 1;
}
static int collab_deny_locked(CollabCap cap, const char *room,
    const char *target) {
    CollabAllowRoom *table=collab_allow_table(cap);
    cJSON *root=NULL;
    int ri, i, found=-1;
    char saved[COLLAB_ALLOW_TARGET_MAX+1];
    if (!table || !collab_allow_valid(room,target)) return 0;
    for (ri=0;ri<COLLAB_ALLOW_ROOMS_MAX;ri++) {
        if (strcmp(table[ri].room,room)) continue;
        for (i=0;i<table[ri].ntargets;i++) {
            if (!strcmp(table[ri].targets[i],target)) {
                found=i;
                break;
            }
        }
        break;
    }
    if (ri>=COLLAB_ALLOW_ROOMS_MAX || found<0) {
        return collab_consent_refuse_add(cap,room,target);
    }
    snprintf(saved,sizeof(saved),"%s",table[ri].targets[found]);
    table[ri].ntargets--;
    memmove(table[ri].targets[found],table[ri].targets[found+1],
        (size_t)(table[ri].ntargets-found)*sizeof(table[ri].targets[0]));
    if (!table[ri].ntargets) table[ri].room[0]=0;
    root=collab_json_load();
    if (!root || !collab_consent_save_json(root) ||
        !collab_json_write(root)) {
        /* Roll back: restore the room and target. */
        int r2=collab_allow_room_index(table,room);
        if (r2<0) return 0;
        if (!table[r2].room[0]) {
            snprintf(table[r2].room,sizeof(table[r2].room),"%s",room);
            table[r2].ntargets=0;
        }
        if (table[r2].ntargets<COLLAB_ALLOW_TARGETS_MAX) {
            snprintf(table[r2].targets[table[r2].ntargets],
                sizeof(table[r2].targets[table[r2].ntargets]),"%s",saved);
            table[r2].ntargets++;
        }
        return 0;
    }
    (void)collab_consent_refuse_add(cap,room,target);
    return 1;
}
int collab_allow(CollabCap cap, const char *room, const char *target) {
    int ok;
    pthread_mutex_lock(&collab_consent_mu);
    if (!collab_consent_loaded) collab_consent_load_locked();
    ok=collab_allow_locked(cap,room,target);
    if (ok && cap==COLLAB_CAP_SHARED_SOUND && !strcmp(collab_consent_scope,room))
        atomic_store(&collab_samples_refresh,1);
    pthread_mutex_unlock(&collab_consent_mu);
    return ok;
}
int collab_deny(CollabCap cap, const char *room, const char *target) {
    int ok;
    pthread_mutex_lock(&collab_consent_mu);
    if (!collab_consent_loaded) collab_consent_load_locked();
    ok=collab_deny_locked(cap,room,target);
    pthread_mutex_unlock(&collab_consent_mu);
    return ok;
}
static int collab_share_tag(char *out, size_t cap) {
    int n;
    const char *room_id=collab_room_id();
    if (!out || !cap || !collab_url[0] || !room_id[0]) return 0;
    n=snprintf(out,cap,"%s#%s",collab_url,room_id);
    return n>0 && (size_t)n<cap;
}
static void collab_samples_cancel_upload(const char *name);
int collab_sample_share(const char *name, int on) {
    char backup[COLLAB_SHARE_MAX][COLLAB_SHARE_NAME_MAX+1];
    char backup_room[sizeof(collab_shared_room)];
    char tag[sizeof(collab_shared_room)];
    int backup_count, i, found=-1;
    cJSON *root=NULL;
    if (!name || !name[0] || strlen(name)>COLLAB_SHARE_NAME_MAX) return 0;
    if (!collab_consent_loaded) collab_consent_load();
    if (!collab_share_tag(tag,sizeof(tag))) return 0;
    if (strcmp(tag,collab_shared_room)) {
        if (!on) return 1;
        memset(collab_shared_sounds,0,sizeof(collab_shared_sounds));
        collab_shared_count=0;
        snprintf(collab_shared_room,sizeof(collab_shared_room),"%s",tag);
        found=-1;
    }
    for (i=0;i<collab_shared_count;i++)
        if (!strcmp(collab_shared_sounds[i],name)) { found=i; break; }
    if ((on && found>=0) || (!on && found<0)) return 1;
    if (on && collab_shared_count>=COLLAB_SHARE_MAX) return 0;
    memcpy(backup,collab_shared_sounds,sizeof(backup));
    snprintf(backup_room,sizeof(backup_room),"%s",collab_shared_room);
    backup_count=collab_shared_count;
    if (on) {
        snprintf(collab_shared_sounds[collab_shared_count++],
            sizeof(collab_shared_sounds[0]),"%s",name);
    } else {
        collab_shared_count--;
        memmove(collab_shared_sounds[found],collab_shared_sounds[found+1],
            (size_t)(collab_shared_count-found)*
                sizeof(collab_shared_sounds[0]));
        memset(collab_shared_sounds[collab_shared_count],0,
            sizeof(collab_shared_sounds[0]));
    }
    /* Fail closed: the opt-in only stands once collab.json is written. */
    root=collab_json_load();
    if (!root || !collab_consent_save_json(root) || !collab_json_write(root)) {
        memcpy(collab_shared_sounds,backup,sizeof(backup));
        snprintf(collab_shared_room,sizeof(collab_shared_room),"%s",
            backup_room);
        collab_shared_count=backup_count;
        return 0;
    }
    if (!on) collab_samples_cancel_upload(name);
    return 1;
}
int collab_sample_shared(const char *name) {
    char tag[sizeof(collab_shared_room)];
    int i;
    if (!name || !name[0]) return 0;
    if (!collab_consent_loaded) collab_consent_load();
    if (!collab_share_tag(tag,sizeof(tag)) ||
        strcmp(tag,collab_shared_room))
        return 0;
    for (i=0;i<collab_shared_count;i++)
        if (!strcmp(collab_shared_sounds[i],name)) return 1;
    return 0;
}
int collab_sample_share_list(char out[][64], int cap) {
    char tag[sizeof(collab_shared_room)];
    int i;
    if (!out || cap<=0) return 0;
    if (!collab_consent_loaded) collab_consent_load();
    if (!collab_share_tag(tag,sizeof(tag)) ||
        strcmp(tag,collab_shared_room))
        return 0;
    for (i=0;i<collab_shared_count && i<cap;i++)
        snprintf(out[i],64,"%s",collab_shared_sounds[i]);
    return collab_shared_count<cap?collab_shared_count:cap;
}
const char *collab_room_tag(void) {
    return collab_url;
}
int collab_consent_room(char *buf, size_t cap) {
    int n;
    if (!buf || !cap) return 0;
    pthread_mutex_lock(&collab_consent_mu);
    n=snprintf(buf,cap,"%s",collab_consent_scope);
    pthread_mutex_unlock(&collab_consent_mu);
    return n>0 && (size_t)n<cap;
}
int collab_samples_host(const char *in, char *out, size_t cap) {
    size_t i, n;
    int prev_dot=0;
    if (!in || !out || cap<2) return 0;
    n=strlen(in);
    if (!n || n>253 || n>=cap) return 0;
    if (in[0]=='.' || in[0]=='-' || in[n-1]=='.' || in[n-1]=='-') return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)in[i];
        if (c=='.') {
            if (prev_dot) return 0;
            prev_dot=1;
            out[i]='.';
            continue;
        }
        prev_dot=0;
        if (c=='-' || isalnum(c)) {
            out[i]=(char)tolower(c);
            continue;
        }
        return 0;
    }
    out[n]=0;
    return 1;
}
int collab_slot_from_id(const char *id) {
    long slot;
    char *end;
    if (!id || !*id || !isdigit((unsigned char)*id)) return 0;
    slot=strtol(id,&end,10);
    if (end==id || slot<0 || slot>1023) return 0;
    if (*end && *end!='/') return 0;
    return (int)slot;
}
/* --- room composite (sections 9.4, 10.3) --- */
#define COLLAB_ROOM_SLOTS_MAX 32
#define COLLAB_ROOM_BODY_MAX (256*1024)
#define COLLAB_ROOM_NAME_MAX 64
typedef struct {
    int slot;
    int remote;
    char *body;      /* last evaluated body */
    char *last_good; /* last body that compiled clean */
    char error[256];
    int ok;
    uint32_t owner;  /* last author member id, UINT32_MAX when unknown */
    int muted;       /* room-wide mute from slot objects */
    char name[COLLAB_ROOM_NAME_MAX+1]; /* verified slot name, "" when none */
    int has_name;
    uint32_t acl[16]; /* announced per-slot write shares (§13.5, §7) */
    unsigned acl_n;
    /* Announced ownership (§7 slot objects). Unlike owner above (last
       writer, for attribution), this only moves on slot_create/update,
       so a share removal the client has seen beats stale attribution in
       the write re-check below. */
    uint32_t aowner;
    int has_aowner;
} CollabRoomSlot;
static CollabRoomSlot collab_room[COLLAB_ROOM_SLOTS_MAX];
static int collab_room_n=0;
/* Atomic mirror of "any remote body" so the audio-callback gates do not
   read the mutable room table. Refreshed whenever a body's origin or the
   room table changes. */
static atomic_int collab_remote_active=0;
int collab_remote_code(void) {
    return atomic_load(&collab_remote_active) || track_remote_program_active();
}
static void collab_remote_refresh(void) {
    int i;
    for (i=0;i<collab_room_n;i++) {
        if (collab_room[i].remote) {
            atomic_store(&collab_remote_active,1);
            return;
        }
    }
    atomic_store(&collab_remote_active,0);
}
int collab_hydra_source(char *out, size_t cap) {
    int i, any_remote=0, allow_all;
    size_t at=0;
    if (collab_room_n<=0 || !out || cap==0) return 0;
    for (i=0;i<collab_room_n;i++)
        if (collab_room[i].remote) any_remote=1;
    /* any_remote covers shared slot 0; the grant is checked as slot 1
       with the stored target "render". */
    allow_all=!any_remote ||
        collab_capability_allowed(1,COLLAB_CAP_HYDRA,"render");
    if (any_remote && !allow_all)
        collab_consent_request(COLLAB_CAP_HYDRA,"render");
    out[0]=0;
    for (i=0;i<collab_room_n;i++) {
        const char *body=collab_room[i].body;
        size_t n, room;
        if (!allow_all && (collab_room[i].remote || collab_room[i].slot==0))
            continue;
        if (!body || !body[0]) continue;
        n=strlen(body);
        if (at>=cap-1) break;
        room=cap-1-at;
        if (at) {
            if (room<1) break;
            out[at++]='\n';
            room--;
        }
        if (n>room) n=room;
        if (n) {
            memcpy(out+at,body,n);
            at+=n;
        }
    }
    out[at]=0;
    return 1;
}
/* Owner's room-wide solo override (§12.6), from joined/room_updated;
   defined with the session state below. */
static int collab_solos_off_flag;
/* Room policy from joined/room_updated (§7): lock gate, musical quantum
   ([0,1] means live). */
static int collab_locked_flag;
static uint64_t collab_quantum_num;
static unsigned collab_quantum_den=1;
/* Applies a room:{quantum, locked, solos_off?} object from joined or
   room_updated. Unknown/missing fields keep their current values so a
   partial broadcast never resets policy. */
static void collab_apply_room_object(const cJSON *room) {
    const cJSON *locked, *solos, *q;
    if (!cJSON_IsObject(room)) return;
    locked=cJSON_GetObjectItemCaseSensitive(room,"locked");
    if (cJSON_IsBool(locked)) collab_locked_flag=cJSON_IsTrue(locked);
    solos=cJSON_GetObjectItemCaseSensitive(room,"solos_off");
    if (cJSON_IsBool(solos)) collab_solos_off_flag=cJSON_IsTrue(solos);
    q=cJSON_GetObjectItemCaseSensitive(room,"quantum");
    if (cJSON_IsArray(q) && cJSON_GetArraySize(q)==2) {
        const cJSON *num=cJSON_GetArrayItem(q,0);
        const cJSON *den=cJSON_GetArrayItem(q,1);
        if (cJSON_IsNumber(num) && cJSON_IsNumber(den) &&
            num->valuedouble>=0 && num->valuedouble<9007199254740992.0 &&
            num->valuedouble==(double)(uint64_t)num->valuedouble &&
            (den->valuedouble==1 || den->valuedouble==2 ||
                den->valuedouble==4 || den->valuedouble==8 ||
                den->valuedouble==16 || den->valuedouble==32 ||
                den->valuedouble==64)) {
            collab_quantum_num=(uint64_t)num->valuedouble;
            collab_quantum_den=(unsigned)den->valuedouble;
        }
    }
}
void collab_room_reset(void) {
    int i;
    for (i=0;i<collab_room_n;i++) {
        free(collab_room[i].body);
        free(collab_room[i].last_good);
    }
    memset(collab_room,0,sizeof(collab_room));
    collab_room_n=0;
    collab_remote_refresh();
}
static int collab_room_find(int slot) {
    int i;
    for (i=0;i<collab_room_n;i++) {
        if (collab_room[i].slot==slot) return i;
    }
    return -1;
}
/* Ensures a roster entry for slots known without a body yet (joined slot
   list, slot_created). Bodiless entries are skipped at compile time. */
static int collab_room_ensure_slot(int slot) {
    int at, i;
    if (slot<0 || slot>=CP_SLOTS_MAX) return -1;
    at=collab_room_find(slot);
    if (at>=0) return at;
    if (collab_room_n>=COLLAB_ROOM_SLOTS_MAX) return -1;
    for (at=0;at<collab_room_n;at++) {
        if (collab_room[at].slot>slot) break;
    }
    for (i=collab_room_n;i>at;i--) collab_room[i]=collab_room[i-1];
    memset(&collab_room[at],0,sizeof(collab_room[at]));
    collab_room[at].slot=slot;
    collab_room[at].owner=UINT32_MAX;
    collab_room_n++;
    return at;
}
static void collab_room_remove_slot(int slot) {
    int at=collab_room_find(slot), i;
    if (at<0) return;
    free(collab_room[at].body);
    free(collab_room[at].last_good);
    for (i=at;i+1<collab_room_n;i++) collab_room[i]=collab_room[i+1];
    memset(&collab_room[collab_room_n-1],0,
        sizeof(collab_room[collab_room_n-1]));
    collab_room_n--;
    collab_remote_refresh();
}
int collab_room_set_slot(int slot, const char *body, size_t bodylen,
    int remote) {
    size_t length;
    char *copy=NULL;
    int at, i;
    if (slot<0 || slot>=CP_SLOTS_MAX || !body) return 0;
    length=strlen(body);
    if (length!=bodylen || length>COLLAB_ROOM_BODY_MAX) return 0;
    copy=malloc(length+1);
    if (!copy) return 0;
    memcpy(copy,body,length+1);
    at=collab_room_find(slot);
    if (at>=0) {
        free(collab_room[at].body);
        collab_room[at].body=copy;
        collab_room[at].remote=remote?1:0;
        collab_room[at].ok=0;
        collab_room[at].error[0]=0;
        collab_remote_refresh();
        return 1;
    }
    if (collab_room_n>=COLLAB_ROOM_SLOTS_MAX) {
        free(copy);
        return 0;
    }
    for (at=0;at<collab_room_n;at++) {
        if (collab_room[at].slot>slot) break;
    }
    for (i=collab_room_n;i>at;i--) collab_room[i]=collab_room[i-1];
    collab_room[at].slot=slot;
    collab_room[at].remote=remote?1:0;
    collab_room[at].body=copy;
    collab_room[at].last_good=NULL;
    collab_room[at].error[0]=0;
    collab_room[at].ok=0;
    collab_room[at].owner=UINT32_MAX;
    collab_room[at].muted=0;
    collab_room[at].name[0]=0;
    collab_room[at].has_name=0;
    collab_room[at].acl_n=0;
    collab_room[at].aowner=0;
    collab_room[at].has_aowner=0;
    collab_room_n++;
    collab_remote_refresh();
    return 1;
}
/* Records the last author (for the F9 roster and write attribution). */
void collab_room_note_author(int slot, uint32_t author) {
    int at=collab_room_find(slot);
    if (at>=0) collab_room[at].owner=author;
}
int collab_slot_owner(int slot) {
    int at=collab_room_find(slot);
    if (at<0 || collab_room[at].owner==UINT32_MAX) return -1;
    return (int)collab_room[at].owner;
}
int collab_slot_muted(int slot) {
    int at=collab_room_find(slot);
    return at>=0 && collab_room[at].muted;
}
int collab_slot_acl(int slot, uint32_t *out, int cap) {
    int at=collab_room_find(slot);
    unsigned i;
    int n=0;
    if (at<0) return -1;
    if (!out || cap<=0) return (int)collab_room[at].acl_n;
    for (i=0;i<collab_room[at].acl_n && n<cap;i++)
        out[n++]=collab_room[at].acl[i];
    return n;
}
const char *collab_slot_name(int slot) {
    int at=collab_room_find(slot);
    if (at<0 || !collab_room[at].has_name) return NULL;
    return collab_room[at].name;
}
const char *collab_room_slot_body(int slot) {
    int at=collab_room_find(slot);
    if (at<0) return NULL;
    return collab_room[at].body;
}
const char *collab_room_slot_error(int slot) {
    int at=collab_room_find(slot);
    if (at<0 || collab_room[at].ok) return NULL;
    return collab_room[at].error;
}
static void collab_room_fail(char *err, size_t errlen, const char *what) {
    if (err && errlen>0) {
        snprintf(err,errlen,"%s",what);
        err[errlen-1]=0;
    }
}
/* Compile the current bodies; on per-slot failure substitute last-good
   bodies once and recompile. Author-facing ok/error always describe the
   current body; *n_ok counts slots contributing audio (ok or substituted
   clean). Updates last_good for ok slots. */
static JsProgram *collab_room_compile(JsProfile profile, JsProgram *previous,
    cJSON **metadata, char *fail, size_t faillen, int *n_ok) {
    CollabSlotText texts[COLLAB_ROOM_SLOTS_MAX];
    JsProgram *program=NULL;
    cJSON *meta=NULL, *slots=NULL;
    int i, ok=0, substituted_any=0, ntexts=0;
    int substituted[COLLAB_ROOM_SLOTS_MAX]={0};
    int audible[COLLAB_ROOM_SLOTS_MAX]={0};
    *n_ok=0;
    if (metadata) *metadata=NULL;
    /* Only slots with an evaluated body join the composite; bodiless
       roster entries (joined list, slot_created) wait for their first
       eval. Room-wide mutes (§7 slot_update{muted}) filter at this output
       stage, so every client silences a moderated slot the same way.
       All per-slot bookkeeping below is by room index. */
    for (i=0;i<collab_room_n;i++) {
        if (!collab_room[i].body) continue;
        if (collab_room[i].muted) continue;
        texts[ntexts].slot=collab_room[i].slot;
        texts[ntexts].text=collab_room[i].body;
        ntexts++;
    }
    if (!ntexts) {
        snprintf(fail,faillen,"room has no evaluated slots");
        return NULL;
    }
    program=javascript_compile_slots_ex(texts,ntexts,audio_get_bpm(),
        previous,&profile,collab_solos_off_flag,&meta,fail,faillen);
    if (!program) return NULL;
    if (previous &&
        !javascript_prepare_csound_from(program,meta,previous,fail,faillen)) {
        javascript_free(program);
        cJSON_Delete(meta);
        return NULL;
    }
    slots=meta?cJSON_GetObjectItemCaseSensitive(meta,"slots"):NULL;
    if (!cJSON_IsArray(slots) ||
        cJSON_GetArraySize(slots)!=ntexts) {
        snprintf(fail,faillen,"room compile returned no slot report");
        javascript_free(program);
        cJSON_Delete(meta);
        return NULL;
    }
    /* Substitute last-good bodies for failing slots and compile once more:
       every client derives the same composite from the same input, and one
       member's typo never silences the room. Metadata order matches texts
       order; room bookkeeping is by room index. */
    for (i=0;i<ntexts;i++) {
        const cJSON *entry=cJSON_GetArrayItem(slots,i);
        const cJSON *entry_ok=entry?cJSON_GetObjectItemCaseSensitive(entry,
            "ok"):NULL;
        const cJSON *entry_id=entry?cJSON_GetObjectItemCaseSensitive(entry,
            "id"):NULL;
        int at=cJSON_IsNumber(entry_id)?collab_room_find(entry_id->valueint):
            -1;
        const cJSON *entry_err=entry?cJSON_GetObjectItemCaseSensitive(entry,
            "error"):NULL;
        if (at<0) continue;
        collab_room[at].ok=cJSON_IsTrue(entry_ok);
        if (cJSON_IsString(entry_err) && entry_err->valuestring) {
            snprintf(collab_room[at].error,sizeof(collab_room[at].error),
                "%s",entry_err->valuestring);
        } else collab_room[at].error[0]=0;
        audible[at]=collab_room[at].ok;
        if (!collab_room[at].ok && collab_room[at].last_good) {
            texts[i].text=collab_room[at].last_good;
            substituted[at]=1;
            substituted_any=1;
        }
    }
    if (substituted_any) {
        JsProgram *retry=NULL;
        cJSON *retry_meta=NULL;
        char retry_fail[256]="";
        retry=javascript_compile_slots_ex(texts,ntexts,
            audio_get_bpm(),previous,&profile,collab_solos_off_flag,&retry_meta,
            retry_fail,sizeof(retry_fail));
        if (retry) {
            if (previous && !javascript_prepare_csound_from(retry,
                    retry_meta,previous,retry_fail,sizeof(retry_fail))) {
                javascript_free(retry);
                cJSON_Delete(retry_meta);
            } else {
                javascript_free(program);
                cJSON_Delete(meta);
                program=retry;
                meta=retry_meta;
                slots=cJSON_GetObjectItemCaseSensitive(meta,"slots");
                for (i=0;i<ntexts && cJSON_IsArray(slots);i++) {
                    const cJSON *entry=cJSON_GetArrayItem(slots,i);
                    const cJSON *entry_ok=entry?
                        cJSON_GetObjectItemCaseSensitive(entry,"ok"):NULL;
                    const cJSON *entry_id=entry?
                        cJSON_GetObjectItemCaseSensitive(entry,"id"):NULL;
                    int at=cJSON_IsNumber(entry_id)?collab_room_find(
                        entry_id->valueint):-1;
                    const cJSON *entry_err=entry?
                        cJSON_GetObjectItemCaseSensitive(entry,"error"):NULL;
                    if (at<0) continue;
                    if (substituted[at]) {
                        /* The current body stays failed for the author;
                           the room plays the substituted last-good. */
                        if (cJSON_IsTrue(entry_ok)) audible[at]=1;
                        continue;
                    }
                    collab_room[at].ok=cJSON_IsTrue(entry_ok);
                    if (cJSON_IsString(entry_err) && entry_err->valuestring) {
                        snprintf(collab_room[at].error,
                            sizeof(collab_room[at].error),"%s",
                            entry_err->valuestring);
                    } else collab_room[at].error[0]=0;
                    audible[at]=collab_room[at].ok;
                }
            }
        }
    }
    for (i=0;i<collab_room_n;i++) {
        if (collab_room[i].ok) {
            free(collab_room[i].last_good);
            collab_room[i].last_good=NULL;
            if (collab_room[i].body) {
                collab_room[i].last_good=strdup(collab_room[i].body);
                if (!collab_room[i].last_good) {
                    collab_room[i].ok=0;
                    audible[i]=0;
                    snprintf(collab_room[i].error,
                        sizeof(collab_room[i].error),"out of memory");
                    continue;
                }
            }
            audible[i]=1;
        }
        if (audible[i]) ok++;
    }
    *n_ok=ok;
    if (metadata) *metadata=meta;
    else cJSON_Delete(meta);
    return program;
}
/* Defined with the sample-manifest store below; called here. */
static void collab_samples_prefetch_hook(void);
static void collab_samples_publish_loaded(int queue_uploads);
static void collab_samples_queue_catalogs(JsProgram *program, char *request);
static int collab_samples_queue_upload(const char *name, const char *path,
    const uint8_t digest[32]);
static void collab_samples_jobs_reset(void);
static void collab_samples_jobs_pump(void);
static void collab_samples_forget_member(uint32_t member);
int collab_room_apply(double at_cycle, unsigned eval_seq, char *err,
    size_t errlen) {
    JsProgram *program=NULL, *previous=NULL;
    cJSON *metadata=NULL;
    char fail[256]="";
    JsProfile profile;
    int i, any_remote=0, n_ok=0;
    if (!isfinite(at_cycle) || at_cycle<0) {
        collab_room_fail(err,errlen,"room eval needs a finite at_cycle");
        return 0;
    }
    if (collab_room_n==0) {
        collab_room_fail(err,errlen,"room has no slots");
        return 0;
    }
    for (i=0;i<collab_room_n;i++) {
        if (collab_room[i].remote) {
            any_remote=1;
            break;
        }
    }
    profile=any_remote?js_profile_remote():js_profile_local();
    pthread_mutex_lock(&tracks_lock);
    if (track_count==1 && tracks[0].javascript) {
        previous=tracks[0].javascript;
        javascript_retain(previous);
    }
    pthread_mutex_unlock(&tracks_lock);
    program=collab_room_compile(profile,previous,&metadata,fail,sizeof(fail),
        &n_ok);
    javascript_free(previous);
    if (!program) {
        /* The previous program keeps playing; never silence the room. */
        collab_room_fail(err,errlen,fail[0]?fail:"room compile failed");
        return 0;
    }
    if (!n_ok) {
        javascript_free(program);
        cJSON_Delete(metadata);
        collab_room_fail(err,errlen,"every room slot failed");
        return 0;
    }
    const cJSON *samples=cJSON_GetObjectItemCaseSensitive(metadata,"samples");
    char *catalog_request=collab_joined()?websamp_catalog_request(samples):NULL;
    if (catalog_request) javascript_retain(program);
    if (!track_stage_program(program,metadata,at_cycle,eval_seq)) {
        if (catalog_request) javascript_free(program);
        free(catalog_request);
        javascript_free(program);
        cJSON_Delete(metadata);
        collab_room_fail(err,errlen,"no live track to stage into");
        return 0;
    }
    collab_samples_queue_catalogs(catalog_request?program:NULL,catalog_request);
    /* Commit the shared activation before doing sample maintenance.
       Missing assets can still resolve through the normal lazy path. */
    collab_samples_prefetch_hook();
    collab_samples_publish_loaded(1);
    return 1;
}
/* --- room session flow (M2, sections 7.3, 10.3, 14.5, 14.7) --- */
#define COLLAB_MAX_MEMBERS 16
typedef struct {
    uint32_t id;
    uint8_t pk[CCR_PK_BYTES];
    char role[8];
    char nick[64];
    int has_nick;
    unsigned color_idx;
    int has_color;
    int verified; /* member key or certificate chain checks out */
    uint32_t awareness_client;
    int has_awareness;
    uint32_t awareness_seq;
    int has_awareness_seq;
    int is_owner; /* pk matches the room opk */
    int left; /* retained for historical evals after leaving the live roster */
    int has_cert;
    uint8_t cert_invite_id[16];
    uint8_t cert_ipk[CCR_PK_BYTES];
    int cert_role;
    uint16_t cert_epoch;
    uint64_t cert_expires;
    uint32_t cert_max_uses;
    uint8_t cert_osig[CCR_SIG_BYTES];
    uint8_t cert_msig[CCR_SIG_BYTES];
} CollabMember;
static CollabMember collab_members[COLLAB_MAX_MEMBERS];
static int collab_nmembers=0;
static uint32_t collab_self_member=0;
static int collab_have_self=0;
/* Sealed bank digests per member (§11.2): the last {"v":1,"banks":…}
   record heard from each member id, plus whether it differs from ours.
   Keyed by member id (stable for the room); cleared on session reset
   like the roster itself. */
static struct {
    int used;
    uint32_t id;
    uint8_t digest[32];
    int has_digest;
    int mismatch;
} collab_bank_digests[COLLAB_MAX_MEMBERS];
/* File-level sample manifests per member (§11.2): the last
   {"v":1,"entries":[...]} record heard from each member id. Entries are
   heap-copied (up to CS_MANIFEST_MAX_ENTRIES each); cleared on session
   reset like the roster itself. Our own last-published manifest is kept
   separately for member_joined re-announce. */
static struct {
    int used;
    uint32_t id;
    CsManifestEntry *entries;
    size_t n;
} collab_file_manifests[COLLAB_MAX_MEMBERS];
static CsManifestEntry *collab_own_manifest=NULL;
static size_t collab_own_manifest_n=0;
static int collab_have_own_manifest=0;
/* Sealed blob maps per member (§11.2 user sounds): the last
   {"v":1,"blobs":[{sha256,blob}]} record heard from each member id.
   Heap-copied (up to CS_BLOB_MAX_ENTRIES each); cleared on session
   reset like the roster itself. Our own last-published map is kept
   separately for member_joined re-announce. */
static struct {
    int used;
    uint32_t id;
    CsBlobEntry *entries;
    size_t n;
} collab_blob_maps[COLLAB_MAX_MEMBERS];
static CsBlobEntry *collab_own_blobmap=NULL;
static size_t collab_own_blobmap_n=0;
static CsBlobEntry collab_uploaded_blobs[CS_BLOB_MAX_ENTRIES];
static size_t collab_uploaded_blobs_n;
static int collab_have_own_blobmap=0;
/* Per-entry sample mismatches (§11.3, TODO M5 acceptance): the bounded
   list of (member, name, idx) entries whose local file failed the
   manifest hash/size check. */
#define COLLAB_SAMPLE_MISMATCH_MAX 32
static struct {
    int used;
    uint32_t member;
    char name[CS_MANIFEST_NAME_MAX];
    int idx;
} collab_sample_mismatches[COLLAB_SAMPLE_MISMATCH_MAX];
/* User-sound entries we could not resolve (§11.2): the author's blob
   map has no entry, the fetch failed, or the slot cannot be imported
   yet. Bounded; surfaced as "⚠ missing sounds" in the UI. */
#define COLLAB_SAMPLE_MISSING_MAX 32
static struct {
    int used;
    uint32_t member;
    char name[CS_MANIFEST_NAME_MAX];
    int idx;
} collab_sample_missing[COLLAB_SAMPLE_MISSING_MAX];
static int collab_am_owner=0;
static uint8_t collab_self_pk[CCR_PK_BYTES];
static uint8_t collab_self_sk[CCR_SK_BYTES];
static int collab_have_keys=0;
static uint8_t collab_roomkey[CCR_KEY_BYTES];
static int collab_have_roomkey=0;
/* Public-lobby mode: no room key exists anywhere client-side, frames go
   out and are accepted in the clear, and joined reported e2e:false with
   a lobby name. Set on joined, cleared with everything else on reset. */
static int collab_lobby_mode=0;
static char collab_lobby_title[64];
static uint8_t collab_sub_frame[CCR_KEY_BYTES];
static uint8_t collab_sub_ctrl[CCR_KEY_BYTES];
static uint8_t collab_sub_blob[CCR_KEY_BYTES];
/* Previous epoch kept for the director's 30 s post-rekey grace. */
static uint8_t collab_old_sub_frame[CCR_KEY_BYTES];
static uint16_t collab_old_key_epoch=0;
static int collab_old_key_valid=0;
static double collab_old_key_until=0.0;
static uint8_t collab_admission[CCR_KEY_BYTES];
static uint16_t collab_key_epoch_value=0;
static int collab_rotation_pending=0;
static uint8_t collab_opk[CCR_PK_BYTES];
static int collab_have_opk=0;
/* Pinned trust root (section 14.7, 14.11): set from the invite link when
   given, else trust-on-first-use from the first joined frame (logged for
   out-of-band comparison). strength 1=TOFU, 2=explicit. */
static uint8_t collab_pinned_opk[CCR_PK_BYTES];
static char collab_pin_room[CCR_ROOM_ID_LEN+1];
static int collab_pin_strength=0;
/* Pending invite auth (M3): set by collab_join_invite, consumed by the
   auth step. mode 0 = preshared bootstrap (owner:true or proof),
   mode 1 = invite, mode 2 = resume token. */
static int collab_join_mode=0;
static uint8_t collab_invite_ipk[CCR_PK_BYTES];
static uint8_t collab_invite_msk[CCR_SK_BYTES];
static uint8_t collab_invite_buf[16];
static int collab_have_invite=0;
/* Last joined session (§10.4): survives transport drops so a fresh
   handshake can resume instead of re-admitting. Written on join success
   (and refreshed on every auth_ok token rotation); cleared only by
   explicit leave. Nothing here is secret except the room key, invite
   secret and restored owner seed, which already live in memory while
   joined. */
static struct {
    int valid;
    char url[sizeof(collab_url)];
    char room_id[CCR_ROOM_ID_LEN+1];
    uint8_t room_key[CCR_KEY_BYTES];
    int as_owner;
    int via_invite;
    uint8_t invite_id[16];
    uint8_t isk[CCR_SK_BYTES];
    uint8_t owner_seed[CCR_SEED_BYTES];
    int have_owner_seed;
    uint8_t resume[32];
    int have_resume;
    int via_lobby;
    uint16_t key_epoch;
} collab_last;
static void collab_last_clear(void) {
    sodium_memzero(&collab_last,sizeof(collab_last));
}
static char collab_roomid[CCR_ROOM_ID_LEN+1];
static char collab_removed_room[CCR_ROOM_ID_LEN+1];
static struct {
    uint8_t pk[CCR_PK_BYTES];
    uint16_t until;
} collab_removed[64];
static size_t collab_removed_n;
static struct {
    char room[CCR_ROOM_ID_LEN+1];
    uint8_t pk[CCR_PK_BYTES];
    uint16_t epoch;
    int ban;
} collab_removal_pending;
static int collab_key_removed(const uint8_t pk[CCR_PK_BYTES]) {
    if (strcmp(collab_removed_room,collab_roomid)) return 0;
    for (size_t i=0;i<collab_removed_n;i++)
        if ((!collab_removed[i].until ||
                collab_key_epoch_value<collab_removed[i].until) &&
            !memcmp(collab_removed[i].pk,pk,CCR_PK_BYTES)) return 1;
    return 0;
}
static atomic_int collab_joined_flag=0;
int collab_consent_request(CollabCap cap, const char *target) {
    int queued=0;
    if (!atomic_load(&collab_joined_flag) || !target || !target[0] ||
        strlen(target)>COLLAB_ALLOW_TARGET_MAX)
        return 0;
    /* Generator and worker threads only queue; never wait for the UI. */
    if (pthread_mutex_trylock(&collab_consent_mu)!=0) return 0;
    if (!collab_consent_scope[0] ||
        collab_consent_has(cap,collab_consent_scope,target) ||
        collab_consent_refused(cap,collab_consent_scope,target) ||
        pthread_mutex_trylock(&collab_consent_pending_mu)!=0)
        goto done;
    if (!collab_consent_pending.active) {
        collab_consent_pending.active=1;
        collab_consent_pending.cap=cap;
        snprintf(collab_consent_pending.room,
            sizeof(collab_consent_pending.room),"%s",collab_consent_scope);
        snprintf(collab_consent_pending.target,
            sizeof(collab_consent_pending.target),"%s",target);
        queued=1;
    }
    pthread_mutex_unlock(&collab_consent_pending_mu);
done:
    pthread_mutex_unlock(&collab_consent_mu);
    return queued;
}
static atomic_int collab_synced_flag=0;
/* Membership generation: bumped whenever room membership starts or ends
   (join success, explicit leave, transport drop). The scheduler watches
   it to scope room-clock alignment and re-anchor stats to the current
   membership: without this, a correction measured right after a room
   switch reads the old room's cycle numbers against the new room's
   epoch and logs a minutes-scale "re-anchor" that then lingers in
   /collab status forever. */
static atomic_uint collab_membership_gen_ctr=0;
static struct {
    int ready, slot, site;
    double value;
} collab_slider_local;
static uint8_t collab_resume[32];
static int collab_have_resume=0;
static uint64_t collab_author_seq[CP_SLOTS_MAX];
static struct {
    uint8_t pk[CCR_PK_BYTES];
    uint64_t seq[CP_SLOTS_MAX];
} collab_seen_authors[64];
static size_t collab_seen_count;
static uint64_t *collab_eval_watermark(const uint8_t pk[CCR_PK_BYTES],
    int slot, int create) {
    size_t i;
    for (i=0;i<collab_seen_count;i++)
        if (!memcmp(collab_seen_authors[i].pk,pk,CCR_PK_BYTES))
            return &collab_seen_authors[i].seq[slot];
    if (!create || i==sizeof(collab_seen_authors)/sizeof(*collab_seen_authors))
        return NULL;
    memcpy(collab_seen_authors[i].pk,pk,CCR_PK_BYTES);
    memset(collab_seen_authors[i].seq,0,sizeof(collab_seen_authors[i].seq));
    collab_seen_count++;
    return &collab_seen_authors[i].seq[slot];
}
static uint64_t collab_last_eval_applied=0;
/* Room at_cycle of the last applied eval (0 when none). Stored alongside
   the seq above so tests can check activation agreement across clients. */
static double collab_last_eval_room_cycle=0.0;
/* Shared-document typing sync (§9): one monotonic binary sequence per
   room membership. It survives transport drops and resumes, and resets
   only on a room change or explicit leave. Receivers do not gate on seq:
   Yjs updates are idempotent, and a director restart may reuse author ids.
   Replay is bounded per slot (a 1 MiB snapshot plus a 1 MiB log, matching
   §9.6); UI deltas accumulate in order up to the composite text cap. */
#define COLLAB_REPLAY_MAX_BYTES (2u*CP_SNAPSHOT_MAX)
#define COLLAB_REPLAY_MAX_UPDATES 4096u
#define COLLAB_DELTA_MAX_BYTES CP_COMPOSITE_MAX
static uint32_t collab_bin_seq=0;
static uint8_t collab_doc_known[CP_SLOTS_MAX];
static uint8_t collab_doc_writable[CP_SLOTS_MAX];
static uint8_t collab_doc_warned[CP_SLOTS_MAX];
static uint8_t collab_doc_resyncing[CP_SLOTS_MAX];
static uint8_t collab_doc_reload[CP_SLOTS_MAX];
static double collab_doc_resync_at[CP_SLOTS_MAX];
static uint32_t collab_doc_seen[CP_SLOTS_MAX][COLLAB_MAX_MEMBERS+1];
typedef struct {
    uint8_t **updates;
    size_t *lens;
    size_t n, cap, bytes;
} CollabReplay;
static CollabReplay collab_replay[CP_SLOTS_MAX];
static char *collab_doc_pending[CP_SLOTS_MAX];
#define COLLAB_AWARENESS_STATE_MAX (16u*1024u)
#define COLLAB_AWARENESS_SEND_INTERVAL 0.1
#define COLLAB_AWARENESS_HEARTBEAT 15.0
static char *collab_awareness_local=NULL;
static uint8_t *collab_awareness_pending=NULL;
static size_t collab_awareness_pending_len=0;
static double collab_awareness_last_send=0.0;
static double collab_awareness_last_heartbeat=0.0;
static double collab_snapshot_req_at[CP_SLOTS_MAX];
static double collab_resync_reply_at[CP_SLOTS_MAX];
static int collab_awareness_warned=0;
/* M4 clock filter (§8.2-8.3): NTP-style offset/drift fit over ping rounds. */
static CollabClock collab_clock;
static pthread_mutex_t collab_clock_lock=PTHREAD_MUTEX_INITIALIZER;
/* Auto-schedule (§8.2): 16-ping burst at 100 ms on synced, one ping every
   2 s, 500 ms cadence while the filter flags a step. At most one ping per
   pump call to stay inside the ping budget. */
static int collab_clock_burst_left=0;
static double collab_clock_burst_next=0.0;
static double collab_clock_last_ping=0.0;
static void collab_replay_free_slot(int slot) {
    size_t i;
    CollabReplay *replay;
    if (slot<0 || slot>=CP_SLOTS_MAX) return;
    replay=&collab_replay[slot];
    for (i=0;i<replay->n;i++) free(replay->updates[i]);
    free(replay->updates);
    free(replay->lens);
    memset(replay,0,sizeof(*replay));
}
static void collab_replay_free_all(void) {
    int slot;
    for (slot=0;slot<CP_SLOTS_MAX;slot++) collab_replay_free_slot(slot);
}
/* Takes ownership of update only on success. */
static int collab_replay_add(int slot, uint8_t *update, size_t len) {
    CollabReplay *replay;
    if (slot<0 || slot>=CP_SLOTS_MAX || !update || !len) return 0;
    replay=&collab_replay[slot];
    if (replay->n>=COLLAB_REPLAY_MAX_UPDATES ||
        len>COLLAB_REPLAY_MAX_BYTES-replay->bytes) return 0;
    if (replay->n==replay->cap) {
        size_t cap=replay->cap?replay->cap*2:8;
        uint8_t **updates;
        size_t *lens;
        if (cap>COLLAB_REPLAY_MAX_UPDATES) cap=COLLAB_REPLAY_MAX_UPDATES;
        if (cap>SIZE_MAX/sizeof(*updates) ||
            cap>SIZE_MAX/sizeof(*lens)) return 0;
        updates=realloc(replay->updates,cap*sizeof(*updates));
        if (!updates) return 0;
        replay->updates=updates;
        lens=realloc(replay->lens,cap*sizeof(*lens));
        if (!lens) return 0;
        replay->lens=lens;
        replay->cap=cap;
    }
    replay->updates[replay->n]=update;
    replay->lens[replay->n]=len;
    replay->n++;
    replay->bytes+=len;
    return 1;
}
/* Append remote delta batches without losing an earlier batch the UI has
   not consumed. Each batch is relative to the state after the previous
   one, so preserve the operation arrays as separate batches. */
static int collab_doc_stash_deltas(int slot, const char *deltas) {
    cJSON *pending=NULL, *incoming=NULL;
    char *flat=NULL;
    size_t oldlen, newlen, cap;
    int ok=0;
    if (slot<0 || slot>=CP_SLOTS_MAX || !deltas) return 0;
    incoming=cJSON_ParseWithLength(deltas,strlen(deltas));
    if (!cJSON_IsArray(incoming)) goto done;
    if (cJSON_GetArraySize(incoming)==0) {
        ok=1;
        goto done;
    }
    oldlen=collab_doc_pending[slot]?strlen(collab_doc_pending[slot]):2;
    newlen=strlen(deltas);
    if (oldlen>COLLAB_DELTA_MAX_BYTES ||
        newlen>COLLAB_DELTA_MAX_BYTES-oldlen) goto done;
    if (collab_doc_pending[slot]) {
        pending=cJSON_Parse(collab_doc_pending[slot]);
        if (!cJSON_IsArray(pending)) goto done;
    } else {
        pending=cJSON_CreateArray();
        if (!pending) goto done;
    }
    if (!cJSON_AddItemToArray(pending,incoming)) goto done;
    incoming=NULL;
    flat=cJSON_PrintUnformatted(pending);
    if (!flat) goto done;
    cap=strlen(flat)+1;
    if (cap>COLLAB_DELTA_MAX_BYTES) goto done;
    free(collab_doc_pending[slot]);
    collab_doc_pending[slot]=flat;
    flat=NULL;
    ok=1;
done:
    free(flat);
    cJSON_Delete(pending);
    cJSON_Delete(incoming);
    return ok;
}
static int collab_doc_ensure_slot(int slot, char *err, size_t errlen) {
    if (slot<0 || slot>=CP_SLOTS_MAX) {
        collab_fail(err,errlen,"collab doc: bad slot");
        return 0;
    }
    if (collab_doc_known[slot]) return 1;
    if (!cd_is_open()) {
        collab_fail(err,errlen,"collab doc: runtime is not open");
        return 0;
    }
    if (!cd_slot_create(slot,err,errlen)) return 0;
    collab_doc_known[slot]=1;
    collab_doc_writable[slot]=collab_have_self?(uint8_t)collab_author_may_write(
        collab_self_member,slot):0;
    return 1;
}
static void collab_doc_drop_slot(int slot) {
    if (slot<0 || slot>=CP_SLOTS_MAX) return;
    if (collab_doc_known[slot]) cd_slot_drop(slot);
    collab_doc_known[slot]=0;
    collab_doc_writable[slot]=0;
    collab_doc_warned[slot]=0;
    collab_doc_resyncing[slot]=0;
    collab_doc_reload[slot]=0;
    collab_doc_resync_at[slot]=0.0;
    memset(collab_doc_seen[slot],0,sizeof(collab_doc_seen[slot]));
    collab_snapshot_req_at[slot]=0.0;
    collab_resync_reply_at[slot]=0.0;
    collab_replay_free_slot(slot);
    free(collab_doc_pending[slot]);
    collab_doc_pending[slot]=NULL;
}
static void collab_doc_refresh_writable(void) {
    int slot;
    if (!collab_have_self) return;
    for (slot=0;slot<CP_SLOTS_MAX;slot++) {
        if (collab_doc_known[slot])
            collab_doc_writable[slot]=(uint8_t)collab_author_may_write(
                collab_self_member,slot);
    }
}
/* Yjs encodes an empty update as the two structural bytes {0,0}. */
static int collab_update_empty(const uint8_t *update, size_t len) {
    return update && len==2 && update[0]==0 && update[1]==0;
}
/* Room-session teardown for shared docs: explicit leave or a room change.
   Transport drops keep docs and queued UI deltas; kind=4 heals the room. */
static void collab_doc_session_reset(void) {
    int slot;
    free(collab_awareness_local);
    collab_awareness_local=NULL;
    free(collab_awareness_pending);
    collab_awareness_pending=NULL;
    collab_awareness_pending_len=0;
    collab_awareness_last_send=0.0;
    collab_awareness_last_heartbeat=0.0;
    memset(collab_snapshot_req_at,0,sizeof(collab_snapshot_req_at));
    memset(collab_resync_reply_at,0,sizeof(collab_resync_reply_at));
    collab_awareness_warned=0;
    memset(collab_doc_seen,0,sizeof(collab_doc_seen));
    /* NOTE: the clock/drift and audio fits are deliberately NOT reset
       here. They estimate the director's monotonic clock and the audio
       clock, both independent of the room; wiping them on every
       leave/switch forces a reconvergence transient whose first
       corrections the generator counts as re-anchors (minutes-scale
       phantoms on unlucky early fits). Room-scoped state (epoch,
       staged tempo, max delay) is reset in collab_session_reset, and a
       director change resets the fits in collab_connect. */
    collab_replay_free_all();
    for (slot=0;slot<CP_SLOTS_MAX;slot++) {
        collab_doc_known[slot]=0;
        collab_doc_writable[slot]=0;
        collab_doc_warned[slot]=0;
        collab_doc_resyncing[slot]=0;
        collab_doc_reload[slot]=0;
        collab_doc_resync_at[slot]=0.0;
        free(collab_doc_pending[slot]);
        collab_doc_pending[slot]=NULL;
    }
    collab_bin_seq=0;
    cd_close();
}
static int collab_solos_off_flag=0;
/* Room→local cycle mapping. Director at_cycle is seconds of the room
   epoch, not of this client's membership. collab_epoch_c is that epoch's
   start cycle; a clock update replaces it without moving the join wall.
   Counting only time-since-join therefore schedules the eval a full
   epoch-age later, and two clients that joined seconds apart start
   seconds apart. The fitted room cycle is the same clock the director
   used. Without a fit yet, land on the local cursor instead of guessing. */
static double collab_epoch_c=0.0;
static double collab_room_cps=0.5;
/* M4 room-cycle anchor (§8.5): server microseconds of the joined epoch. */
static uint64_t collab_epoch_us=0;
/* Tempo-epoch tracking (§8.5-8.6): the generator re-anchors while the
   stored epoch differs from the last acknowledged one, then acks.
   `next` announcements stage a future epoch applied exactly at c_b. */
static double collab_applied_c=0.0;
static uint64_t collab_applied_us=0;
static double collab_applied_cps=0.0;
static int collab_staged_valid=0;
static double collab_staged_c=0.0;
static uint64_t collab_staged_us=0;
static double collab_staged_cps=0.0;
/* Director-measured maximum one-way room delay in ms (§8.7): the clock
   broadcast's max_delay_ms, -1 until the first broadcast carries it.
   It lets every client compute the same activation lead; no control
   decision reads it yet (status/F7 panels are later). */
static double collab_max_delay_ms=-1.0;
static void collab_session_reset(void) {
    collab_samples_jobs_reset();
    atomic_store(&collab_samples_refresh,0);
    pthread_mutex_lock(&collab_consent_mu);
    collab_consent_scope[0]=0;
    collab_consent_pending_clear();
    pthread_mutex_unlock(&collab_consent_mu);
    scheduler_slider_clear();
    collab_slider_local.ready=0;
    sodium_memzero(collab_self_sk,sizeof(collab_self_sk));
    sodium_memzero(collab_roomkey,sizeof(collab_roomkey));
    sodium_memzero(collab_sub_frame,sizeof(collab_sub_frame));
    sodium_memzero(collab_sub_ctrl,sizeof(collab_sub_ctrl));
    sodium_memzero(collab_sub_blob,sizeof(collab_sub_blob));
    sodium_memzero(collab_admission,sizeof(collab_admission));
    sodium_memzero(collab_resume,sizeof(collab_resume));
    memset(collab_members,0,sizeof(collab_members));
    collab_nmembers=0;
    collab_self_member=0;
    collab_have_self=0;
    memset(collab_bank_digests,0,sizeof(collab_bank_digests));
    memset(collab_sample_mismatches,0,sizeof(collab_sample_mismatches));
    memset(collab_sample_missing,0,sizeof(collab_sample_missing));
    {
        size_t mi;
        for (mi=0;mi<sizeof(collab_file_manifests)/
                sizeof(collab_file_manifests[0]);mi++) {
            free(collab_file_manifests[mi].entries);
            memset(&collab_file_manifests[mi],0,
                sizeof(collab_file_manifests[mi]));
        }
        free(collab_own_manifest);
        collab_own_manifest=NULL;
        collab_own_manifest_n=0;
        collab_have_own_manifest=0;
        {
            size_t bi;
            for (bi=0;bi<sizeof(collab_blob_maps)/
                    sizeof(collab_blob_maps[0]);bi++) {
                free(collab_blob_maps[bi].entries);
                memset(&collab_blob_maps[bi],0,
                    sizeof(collab_blob_maps[bi]));
            }
            free(collab_own_blobmap);
            collab_own_blobmap=NULL;
            collab_own_blobmap_n=0;
            collab_have_own_blobmap=0;
        }
    }
    collab_am_owner=0;
    collab_have_keys=0;
    collab_have_roomkey=0;
    collab_key_epoch_value=0;
    sodium_memzero(collab_old_sub_frame,sizeof(collab_old_sub_frame));
    collab_old_key_epoch=0;
    collab_old_key_valid=0;
    collab_old_key_until=0.0;
    collab_rotation_pending=0;
    collab_have_opk=0;
    collab_lobby_mode=0;
    collab_lobby_title[0]=0;
    collab_roomid[0]=0;
    if (atomic_exchange(&collab_joined_flag,0))
        atomic_fetch_add(&collab_membership_gen_ctr,1u);
    collab_synced_flag=0;
    collab_have_resume=0;
    collab_solos_off_flag=0;
    collab_locked_flag=0;
    collab_quantum_num=0;
    collab_quantum_den=1;
    collab_join_mode=0;
    collab_have_invite=0;
    sodium_memzero(collab_invite_msk,sizeof(collab_invite_msk));
    sodium_memzero(collab_invite_ipk,sizeof(collab_invite_ipk));
    sodium_memzero(collab_invite_buf,sizeof(collab_invite_buf));
    pthread_mutex_lock(&collab_clock_lock);
    collab_epoch_c=0.0;
    collab_room_cps=0.5;
    collab_epoch_us=0;
    collab_applied_c=0.0;
    collab_applied_us=0;
    collab_applied_cps=0.0;
    collab_staged_valid=0;
    collab_staged_c=0.0;
    collab_staged_us=0;
    collab_staged_cps=0.0;
    collab_max_delay_ms=-1.0;
    pthread_mutex_unlock(&collab_clock_lock);
    /* NOTE: per-slot author seqs, high-water marks and last applied eval
       survive here on purpose: they belong to an ongoing membership and
       must span transport drops (§10.4). join_inner clears them when the
       room actually changes (or after an explicit leave cleared the
       snapshot). The Yjs docs and binary seq likewise survive drops;
       only the join-attempt replay buffer is always discarded here. */
    collab_replay_free_all();
}
/* --- owner keys (section 14.1) --- */
static char *collab_b64enc(const uint8_t *in, size_t len);
/* Per-room owner keypair, rooms/<room>.json (0600, b64 opk+osk). The osk
   never leaves the machine; only opk is registered and pinned. */
static int collab_owner_exists(const char *room_id) {
    char name[CCR_ROOM_ID_LEN+6];
    struct stat st;
    int dir=ccr_config_open(1), result=-1;
    if (dir<0) return -1;
    snprintf(name,sizeof(name),"%s.json",room_id);
    if (fstatat(dir,name,&st,AT_SYMLINK_NOFOLLOW)==0) result=1;
    else if (errno==ENOENT) result=0;
    close(dir);
    return result;
}
static int collab_owner_read(const char *room_id, uint8_t osk[64],
    uint8_t opk[32]) {
    char name[CCR_ROOM_ID_LEN+6], text[512];
    struct stat st;
    cJSON *root=NULL, *osk_item, *opk_item;
    size_t b64len=0, outlen=0;
    uint8_t derived_pk[CCR_PK_BYTES];
    int ok=0, dir, fd;
    ssize_t length;
    if (!ccr_room_ok(room_id)) return 0;
    dir=ccr_config_open(1);
    if (dir<0) return 0;
    snprintf(name,sizeof(name),"%s.json",room_id);
    fd=openat(dir,name,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    close(dir);
    if (fd<0) return 0;
    length=(fstat(fd,&st)==0 && S_ISREG(st.st_mode) &&
        st.st_uid==geteuid() && (st.st_mode&0777)==0600 &&
        st.st_size>0 && st.st_size<(off_t)sizeof(text))?
        read(fd,text,sizeof(text)-1):-1;
    close(fd);
    if (length<0 || length!=st.st_size || memchr(text,0,(size_t)length)) {
        sodium_memzero(text,sizeof(text));
        return 0;
    }
    text[length]=0;
    root=cJSON_ParseWithOpts(text,NULL,1);
    sodium_memzero(text,sizeof(text));
    if (!root) return 0;
    osk_item=cJSON_GetObjectItemCaseSensitive(root,"osk");
    opk_item=cJSON_GetObjectItemCaseSensitive(root,"opk");
    if (cJSON_IsString(osk_item) && cJSON_IsString(opk_item)) {
        b64len=strlen(osk_item->valuestring);
        if (b64len && cp_b64_decode(osk_item->valuestring,osk,64,&outlen) &&
            outlen==64) {
            b64len=strlen(opk_item->valuestring);
            if (b64len && cp_b64_decode(opk_item->valuestring,opk,32,
                    &outlen) &&
                outlen==32 &&
                crypto_sign_ed25519_sk_to_pk(derived_pk,osk)==0 &&
                sodium_memcmp(derived_pk,opk,sizeof(derived_pk))==0) {
                ok=1;
            }
        }
    }
    if (cJSON_IsString(osk_item))
        sodium_memzero(osk_item->valuestring,strlen(osk_item->valuestring));
    cJSON_Delete(root);
    sodium_memzero(derived_pk,sizeof(derived_pk));
    if (!ok) {
        if (osk) sodium_memzero(osk,64);
        if (opk) sodium_memzero(opk,32);
    }
    return ok;
}
static int collab_owner_store(const char *room_id, const uint8_t osk[64],
    const uint8_t opk[32], char *err, size_t errlen) {
    uint8_t derived_pk[CCR_PK_BYTES];
    cJSON *root=NULL;
    char *osk_b64=NULL, *opk_b64=NULL, *text=NULL;
    char name[CCR_ROOM_ID_LEN+6], tmp[32];
    size_t text_len=0;
    int dir=-1, fd, ok=0;
    FILE *file=NULL;
    if (!room_id || !osk || !opk || !ccr_room_ok(room_id)) {
        collab_fail(err,errlen,"collab: bad owner key");
        return 0;
    }
    if (crypto_sign_ed25519_sk_to_pk(derived_pk,osk)!=0 ||
        sodium_memcmp(derived_pk,opk,sizeof(derived_pk))!=0) {
        collab_fail(err,errlen,"collab: owner key does not match public key");
        return 0;
    }
    sodium_memzero(derived_pk,sizeof(derived_pk));
    osk_b64=collab_b64enc(osk,64);
    opk_b64=collab_b64enc(opk,CCR_PK_BYTES);
    if (!osk_b64 || !opk_b64) {
        collab_fail(err,errlen,"collab: out of memory");
        goto done;
    }
    root=cJSON_CreateObject();
    if (!root || !cJSON_AddStringToObject(root,"osk",osk_b64) ||
        !cJSON_AddStringToObject(root,"opk",opk_b64)) {
        collab_fail(err,errlen,"collab: out of memory");
        goto done;
    }
    text=cJSON_Print(root);
    if (!text) {
        collab_fail(err,errlen,"collab: out of memory");
        goto done;
    }
    text_len=strlen(text);
    dir=ccr_config_open(1);
    if (dir<0) {
        collab_fail(err,errlen,"collab: no config directory");
        goto done;
    }
    snprintf(name,sizeof(name),"%s.json",room_id);
    snprintf(tmp,sizeof(tmp),".owner-%08x%08x",randombytes_random(),
        randombytes_random());
    fd=openat(dir,tmp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0 || fchmod(fd,0600)!=0) {
        if (fd>=0) {
            close(fd);
            unlinkat(dir,tmp,0);
        }
        collab_fail(err,errlen,"collab: cannot write owner key");
        goto done;
    }
    file=fdopen(fd,"w");
    if (!file) {
        close(fd);
        unlinkat(dir,tmp,0);
        collab_fail(err,errlen,"collab: cannot write owner key");
        goto done;
    }
    if (fwrite(text,1,text_len,file)!=text_len || fputc('\n',file)==EOF) {
        fclose(file);
        file=NULL;
        unlinkat(dir,tmp,0);
        collab_fail(err,errlen,"collab: cannot write owner key");
        goto done;
    }
    if (fclose(file)!=0) {
        file=NULL;
        unlinkat(dir,tmp,0);
        collab_fail(err,errlen,"collab: cannot write owner key");
        goto done;
    }
    file=NULL;
    if (linkat(dir,tmp,dir,name,0)!=0) {
        unlinkat(dir,tmp,0);
        collab_fail(err,errlen,"collab: cannot write owner key");
        goto done;
    }
    unlinkat(dir,tmp,0);
    ok=1;
done:
    if (dir>=0) close(dir);
    if (file) fclose(file);
    if (text) {
        sodium_memzero(text,text_len);
        free(text);
    }
    if (osk_b64) {
        sodium_memzero(osk_b64,strlen(osk_b64));
        free(osk_b64);
    }
    free(opk_b64);
    cJSON *secret=cJSON_GetObjectItemCaseSensitive(root,"osk");
    if (cJSON_IsString(secret))
        sodium_memzero(secret->valuestring,strlen(secret->valuestring));
    cJSON_Delete(root);
    sodium_memzero(derived_pk,sizeof(derived_pk));
    return ok;
}
int collab_owner_keypair(const char *room_id, uint8_t osk[64],
    uint8_t opk[32], char *err, size_t errlen) {
    uint8_t fresh_sk[64], fresh_pk[32];
    int ok;
    if (!room_id || !osk || !opk) return 0;
    if (!ccr_room_ok(room_id)) {
        collab_fail(err,errlen,"collab: bad room id");
        return 0;
    }
    if (collab_owner_read(room_id,osk,opk)) return 1;
    if (collab_owner_exists(room_id)!=0) {
        collab_fail(err,errlen,"collab: existing owner key is unreadable");
        return 0;
    }
    if (!ccr_owner_generate(fresh_sk,fresh_pk)) {
        collab_fail(err,errlen,"collab: no randomness for owner key");
        return 0;
    }
    ok=collab_owner_store(room_id,fresh_sk,fresh_pk,err,errlen);
    if (ok) {
        memcpy(osk,fresh_sk,sizeof(fresh_sk));
        memcpy(opk,fresh_pk,sizeof(fresh_pk));
    }
    sodium_memzero(fresh_sk,sizeof(fresh_sk));
    sodium_memzero(fresh_pk,sizeof(fresh_pk));
    return ok;
}

static void collab_fail(char *err, size_t errlen, const char *what) {
    if (err && errlen>0) {
        snprintf(err,errlen,"%s",what);
        err[errlen-1]=0;
    }
}
/* Receive one frame; text goes to *text_out (caller frees), binary to
   *bin_out (caller frees). Exactly one of them is set. Returns 1 on a
   frame, 0 on timeout, -1 on close/error. */
static int collab_recv_frame(char **text_out, uint8_t **bin_out,
    size_t *binlen_out, int timeout_ms) {
    int is_binary=0;
    uint8_t *payload=NULL;
    size_t length=0;
    int rc;
    *text_out=NULL;
    *bin_out=NULL;
    if (binlen_out) *binlen_out=0;
    if (!collab_transport) return -1;
    rc=ctr_recv(collab_transport,&is_binary,&payload,&length,timeout_ms);
    if (rc<=0) return rc;
    if (is_binary) {
        *bin_out=payload;
        if (binlen_out) *binlen_out=length;
        return 1;
    }
    if (memchr(payload,0,length)) {
        free(payload);
        return 0;
    }
    *text_out=(char *)payload;
    return 1;
}
static int collab_send_json(cJSON *obj) {
    char *text;
    int ok;
    if (!obj || !collab_transport) return 0;
    text=cJSON_PrintUnformatted(obj);
    if (!text) return 0;
    ok=ctr_send_text(collab_transport,text,strlen(text));
    free(text);
    return ok;
}
/* T8 recovery: a deadline-interrupted slot doc is quarantined in
   collab_doc.c. Drop it, show the resyncing state, and ask the director
   for a fresh peer snapshot. The local text is not preserved; updates
   that already reached a peer come back in that snapshot. */
static void collab_doc_resync_begin(int slot) {
    double requested;
    if (slot<0 || slot>=CP_SLOTS_MAX) return;
    requested=collab_doc_resync_at[slot];
    if (!collab_doc_resyncing[slot])
        log_console("Jam: slot %d document quarantined; resyncing",slot);
    collab_doc_drop_slot(slot);
    collab_doc_resyncing[slot]=1;
    collab_doc_resync_at[slot]=requested;
}
static void collab_doc_resync_done(int slot) {
    if (slot<0 || slot>=CP_SLOTS_MAX || !collab_doc_resyncing[slot]) return;
    collab_doc_resyncing[slot]=0;
    collab_doc_resync_at[slot]=0.0;
    collab_doc_reload[slot]=1;
    log_console("Jam: slot %d resynced from snapshot",slot);
}
static void collab_doc_resync_pump(void) {
    int slot;
    double now;
    if (!collab_transport || !collab_joined_flag || !collab_synced_flag ||
        !collab_have_doc_resync)
        return;
    now=now_seconds();
    for (slot=0;slot<CP_SLOTS_MAX;slot++) {
        cJSON *req;
        int first=collab_doc_resync_at[slot]==0.0;
        if (!collab_doc_resyncing[slot]) continue;
        if (!first && now-collab_doc_resync_at[slot]<5.0) continue;
        collab_doc_resync_at[slot]=now;
        req=cJSON_CreateObject();
        if (!req) continue;
        cJSON_AddStringToObject(req,"t","resync_req");
        cJSON_AddNumberToObject(req,"slot",(double)slot);
        if (collab_send_json(req) && first)
            log_console("Jam: requested resync for slot %d",slot);
        cJSON_Delete(req);
    }
}
int collab_slot_resyncing(int slot) {
    return slot>=0 && slot<CP_SLOTS_MAX?collab_doc_resyncing[slot]:0;
}
int collab_doc_take_reload(int slot) {
    if (slot<0 || slot>=CP_SLOTS_MAX || !collab_doc_reload[slot])
        return 0;
    collab_doc_reload[slot]=0;
    return 1;
}
int collab_resyncing(void) {
    int slot;
    for (slot=0;slot<CP_SLOTS_MAX;slot++)
        if (collab_doc_resyncing[slot]) return 1;
    return 0;
}
/* malloc'd base64url of in (no padding). */
static char *collab_b64enc(const uint8_t *in, size_t len) {
    size_t cap=4*((len+2)/3)+1;
    char *out=malloc(cap);
    if (!out) return NULL;
    out[cp_b64_encode(in,len,out,cap)]=0;
    return out;
}
static int collab_member_find(uint32_t id) {
    int i;
    for (i=0;i<collab_nmembers;i++) {
        if (collab_members[i].id==id) return i;
    }
    return -1;
}
static int collab_get_member_id(const cJSON *object, uint32_t *id) {
    return cJSON_IsObject(object) && cp_get_u32(object,"member",id) &&
        *id>0 && *id<=COLLAB_MAX_MEMBERS;
}
/* Verify a sealed type-2 profile against the member key and store the
   nick (validated) or drop it. Forged renames never render. In a public
   lobby the profile is base64 of the raw JSON instead (see
   collab_lobby_profile); admission on the member signature is the whole
   trust decision there. */
static void collab_member_profile(int index, const char *sealed_b64) {
    CollabMember *member;
    uint8_t *enc=NULL, *plain=NULL;
    size_t enclen=0, plainlen=0, b64len;
    char nick[64], color[64];
    if (index<0 || index>=collab_nmembers || !sealed_b64) return;
    member=&collab_members[index];
    b64len=strlen(sealed_b64);
    if (!b64len || b64len>2*CP_COMPOSITE_MAX) return;
    enc=malloc(b64len*3/4+4);
    if (!enc) return;
    if (!cp_b64_decode(sealed_b64,enc,b64len*3/4+4,&enclen)) {
        free(enc);
        return;
    }
    if (collab_lobby_mode) {
        plain=enc;
        plainlen=enclen;
        enc=NULL;
    } else if (!collab_have_roomkey ||
        ccr_open_ctrl_typed(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_PROFILE,0,member->pk,enc,
            enclen,&plain,&plainlen,NULL,NULL,NULL)!=1) {
        free(enc);
        free(plain);
        return;
    } else {
        free(enc);
    }
    if (ccr_profile_parse((const char *)plain,plainlen,nick,sizeof(nick),
            color,sizeof(color)) &&
        collab_nick_check(nick,NULL,0)) {
        snprintf(member->nick,sizeof(member->nick),"%s",nick);
        member->has_nick=1;
    }
    sodium_memzero(plain,plainlen);
    free(plain);
}
static void collab_verify_member(int at);
static int collab_member_add(uint32_t id, const uint8_t *pk,
    const char *role, const char *profile_b64) {
    CollabMember *member;
    int at=collab_member_find(id), slot;
    int same_identity=at>=0 && !memcmp(collab_members[at].pk,pk,
        CCR_PK_BYTES);
    if (collab_key_removed(pk) ||
        (id==collab_self_member && memcmp(pk,collab_self_pk,CCR_PK_BYTES)))
        return 0;
    if (!collab_lobby_mode && at>=0 && !same_identity &&
        !collab_members[at].left) return 0;
    if (at<0) {
        if (collab_nmembers>=COLLAB_MAX_MEMBERS) return 0;
        at=collab_nmembers++;
    }
    member=&collab_members[at];
    if (!same_identity) {
        member->has_nick=0;
        member->nick[0]=0;
        if (member->has_awareness)
            cd_awareness_remove(member->awareness_client,NULL,0);
        member->awareness_client=0;
        member->has_awareness=0;
        member->awareness_seq=0;
        member->has_awareness_seq=0;
        if (id>0 && id<=COLLAB_MAX_MEMBERS)
            for (slot=0;slot<CP_SLOTS_MAX;slot++)
                collab_doc_seen[slot][id]=0;
    }
    member->id=id;
    member->left=0;
    memcpy(member->pk,pk,CCR_PK_BYTES);
    snprintf(member->role,sizeof(member->role),"%s",role?role:"editor");
    member->verified=0;
    member->is_owner=0;
    member->has_cert=0;
    if (profile_b64) collab_member_profile(at,profile_b64);
    return 1;
}
static void collab_member_set_color(int at, const cJSON *obj) {
    const cJSON *color=cJSON_IsObject(obj)?
        cJSON_GetObjectItemCaseSensitive(obj,"color_idx"):NULL;
    if (at<0 || at>=collab_nmembers || !cJSON_IsNumber(color)) return;
    if (color->valuedouble<0 || color->valuedouble>=8 ||
        floor(color->valuedouble)!=color->valuedouble) return;
    collab_members[at].color_idx=(unsigned)color->valuedouble;
    collab_members[at].has_color=1;
}
/* Trust decision per member (§14.2, §14.7, §14.11): the owner (pk matches
   the room opk) and holders of a certificate chain that verifies against
   the pinned root are verified. Preshared members without certificates
   stay verified unless a strong (link-pinned) root exists that they do
   not chain to — that is the ghost case, shown as unverified. */
static void collab_verify_member(int at) {
    CollabMember *m;
    const uint8_t *opk;
    if (at<0 || at>=collab_nmembers) return;
    m=&collab_members[at];
    m->verified=0;
    m->is_owner=0;
    if (collab_lobby_mode) {
        /* Public lobby: no owner key or certificates exist anywhere by
           design. Admission on the member signature is the whole trust
           decision, so every joined member is a verified plain editor. */
        m->verified=1;
        return;
    }
    if (!collab_have_opk) return;
    opk=collab_pin_strength>0?collab_pinned_opk:collab_opk;
    if (!memcmp(m->pk,opk,CCR_PK_BYTES)) {
        m->is_owner=1;
        m->verified=1;
        snprintf(m->role,sizeof(m->role),"owner");
        return;
    }
    if (m->has_cert) {
        CollabInvite cert;
        uint8_t msig[CCR_SIG_BYTES];
        memcpy(cert.invite_id,m->cert_invite_id,sizeof(cert.invite_id));
        memcpy(cert.ipk,m->cert_ipk,sizeof(cert.ipk));
        cert.role=m->cert_role;
        cert.epoch=m->cert_epoch;
        cert.expires=m->cert_expires;
        cert.max_uses=(uint16_t)(m->cert_max_uses>65535?65535:
            m->cert_max_uses);
        memcpy(cert.osig,m->cert_osig,sizeof(cert.osig));
        memcpy(msig,m->cert_msig,sizeof(msig));
        if (ccr_invite_verify(opk,collab_roomid,&cert,msig,m->pk,
                (uint64_t)time(NULL),0)) {
            m->verified=1;
            snprintf(m->role,sizeof(m->role),"%s",
                cert.role==CCR_ROLE_LISTENER?"listener":"editor");
        }
        sodium_memzero(&cert,sizeof(cert));
        sodium_memzero(msig,sizeof(msig));
        return;
    }
    if (collab_pin_strength<2) m->verified=1;
}
/* Stores a member certificate from joined/member_joined and re-checks
   trust. Returns nonzero when the object was well-formed. */
static int collab_member_set_cert(int at, const cJSON *cert) {
    const cJSON *id_item, *ipk_item, *role_item, *epoch_item, *exp_item,
        *uses_item, *osig_item, *msig_item;
    size_t outlen=0;
    CollabMember *m;
    if (at<0 || at>=collab_nmembers || !cJSON_IsObject(cert)) return 0;
    m=&collab_members[at];
    id_item=cJSON_GetObjectItemCaseSensitive(cert,"id");
    ipk_item=cJSON_GetObjectItemCaseSensitive(cert,"ipk");
    role_item=cJSON_GetObjectItemCaseSensitive(cert,"role");
    epoch_item=cJSON_GetObjectItemCaseSensitive(cert,"epoch");
    exp_item=cJSON_GetObjectItemCaseSensitive(cert,"expires");
    uses_item=cJSON_GetObjectItemCaseSensitive(cert,"max_uses");
    osig_item=cJSON_GetObjectItemCaseSensitive(cert,"osig");
    msig_item=cJSON_GetObjectItemCaseSensitive(cert,"msig");
    if (!cJSON_IsString(id_item) || !id_item->valuestring ||
        strlen(id_item->valuestring)!=26 ||
        !cJSON_IsString(ipk_item) ||
        !cJSON_IsNumber(role_item) ||
        !cJSON_IsNumber(epoch_item) || !cJSON_IsNumber(exp_item) ||
        !cJSON_IsNumber(uses_item) || !cJSON_IsString(osig_item) ||
        !cJSON_IsString(msig_item)) {
        return 0;
    }
    double role=role_item->valuedouble, epoch=epoch_item->valuedouble;
    double expires=exp_item->valuedouble, uses=uses_item->valuedouble;
    if ((role!=CCR_ROLE_EDITOR && role!=CCR_ROLE_LISTENER) ||
        !(epoch>=0 && epoch<=65535) || floor(epoch)!=epoch ||
        !(expires>0 && expires<9007199254740992.0) ||
        floor(expires)!=expires || !(uses>=1 && uses<=65535) ||
        floor(uses)!=uses) return 0;
    {
        uint8_t iid[16];
        if (!cp_b32_decode(id_item->valuestring,iid,sizeof(iid),
                &outlen) ||
            outlen!=sizeof(iid)) {
            return 0;
        }
        memcpy(m->cert_invite_id,iid,sizeof(iid));
        sodium_memzero(iid,sizeof(iid));
    }
    if (!cp_b64_decode(ipk_item->valuestring,m->cert_ipk,
            sizeof(m->cert_ipk),&outlen) ||
        outlen!=sizeof(m->cert_ipk)) {
        return 0;
    }
    if (!cp_b64_decode(osig_item->valuestring,m->cert_osig,
            sizeof(m->cert_osig),&outlen) ||
        outlen!=sizeof(m->cert_osig) ||
        !cp_b64_decode(msig_item->valuestring,m->cert_msig,
            sizeof(m->cert_msig),&outlen) ||
        outlen!=sizeof(m->cert_msig)) {
        return 0;
    }
    m->cert_role=(int)role;
    m->cert_epoch=(uint16_t)epoch;
    m->cert_expires=(uint64_t)expires;
    m->cert_max_uses=(uint32_t)uses;
    m->has_cert=m->cert_role==CCR_ROLE_EDITOR ||
        m->cert_role==CCR_ROLE_LISTENER;
    collab_verify_member(at);
    return m->has_cert;
}
/* Forward declarations for the expect loop. */
static int collab_handle_text(cJSON *obj);
static int collab_install_rekey(const cJSON *obj, uint16_t epoch, int from_join);
/* Receive until a text frame with t==want (or timeout_ms total).
   Other text frames dispatch normally; binary replay is skipped.
   Returns the parsed owned object (caller frees with cJSON_Delete). */
static cJSON *collab_expect(const char *want, int timeout_ms, char *err,
    size_t errlen) {
    uint64_t deadline=(uint64_t)(now_seconds()*1000)+(uint64_t)timeout_ms;
    while (collab_transport) {
        char *text=NULL;
        uint8_t *bin=NULL;
        size_t binlen=0;
        cJSON *obj=NULL;
        CpMsg msg;
        int64_t left;
        uint64_t now=(uint64_t)(now_seconds()*1000);
        int step, got;
        if (now>=deadline) {
            collab_fail(err,errlen,"collab: timed out waiting for reply");
            return NULL;
        }
        left=(int64_t)(deadline-now);
        step=left>2000?2000:(int)left;
        got=collab_recv_frame(&text,&bin,&binlen,step);
        if (got<0) {
            collab_disconnect();
            collab_fail(err,errlen,"collab: disconnected while waiting");
            return NULL;
        }
        if (!got) continue;
        if (bin) {
            free(bin);
            continue;
        }
        CpError parse=text?cp_parse_control(text,strlen(text),&msg):CP_E_SCHEMA;
        free(text);
        if (parse!=CP_E_NONE) continue;
        obj=msg.owned;
        {
            const cJSON *type=cJSON_GetObjectItemCaseSensitive(obj,"t");
            int is_want=cJSON_IsString(type) && type->valuestring &&
                !strcmp(type->valuestring,want);
            int rc;
            if (is_want) return obj;
            /* Fatal frames (kick, ban, auth failure) kill the session:
               abort the wait instead of idling to the deadline. */
            rc=collab_handle_text(obj);
            cJSON_Delete(obj);
            if (rc<0) {
                collab_disconnect();
                collab_fail(err,errlen,"collab: session failed");
                return NULL;
            }
        }
    }
    collab_fail(err,errlen,"collab: disconnected while waiting");
    return NULL;
}
/* Map a director at_cycle (room frame) into local pending cycles.
   Past instants land on the current cursor: the staged path activates
   them at the next window without rewinding, like a late local load.
   Before the room-clock lock-in, the local cursor still belongs to the
   previous room (or nothing yet), so map against room time instead:
   otherwise a replayed eval would teleport begin to a stale cycle
   number and the next correction would log a phantom re-anchor. */
static double collab_pending_for(double at_cycle) {
    double room_now, local_cursor, pending;
    int locked;
    if (!collab_room_cycle_now(&room_now) || !isfinite(room_now))
        room_now=at_cycle;
    pthread_mutex_lock(&tracks_lock);
    locked=track_count==1 && tracks[0].collab_clock;
    local_cursor=(track_count==1 && tracks[0].javascript)?
        tracks[0].js_cursor:room_now;
    pthread_mutex_unlock(&tracks_lock);
    if (!locked) local_cursor=room_now;
    pending=at_cycle<=room_now?local_cursor:local_cursor+
        (at_cycle-room_now);
    return pending;
}
/* --- eval receive path --- */
/* Applies one decrypted eval record: per-(author,slot) seq gate, room
   update, shared-instant staging, author ack. Returns 1 when activated. */
static int collab_apply_eval_text(uint32_t author, int slot,
    uint64_t eval_seq, double at_cycle, const char *body) {
    char fail[256]="";
    uint64_t capped=eval_seq>0xffffffffu?0xffffffffu:(uint64_t)eval_seq;
    if (!collab_room_set_slot(slot,body,strlen(body),
            author!=collab_self_member)) {
        log_console("Jam: eval #%llu from member %u rejected (slot)",
            (unsigned long long)eval_seq,author);
        return 0;
    }
    collab_room_note_author(slot,author);
    if (!collab_room_apply(collab_pending_for(at_cycle),(unsigned)capped,
            fail,sizeof(fail))) {
        log_console("Jam: eval #%llu did not stage: %s",
            (unsigned long long)eval_seq,fail[0]?fail:"no reason");
        return 0;
    }
    collab_last_eval_applied=eval_seq;
    collab_last_eval_room_cycle=at_cycle;
    return 1;
}
static int collab_send_ack(uint64_t eval_seq) {
    cJSON *ack=cJSON_CreateObject();
    int ok;
    if (!ack) return 0;
    cJSON_AddStringToObject(ack,"t","ack");
    cJSON_AddNumberToObject(ack,"ref",(double)(eval_seq>0xffffffffu?
        0xffffffffu:eval_seq));
    ok=collab_send_json(ack);
    cJSON_Delete(ack);
    return ok;
}
/* Applies a slot object from joined/slot_created/slot_updated: ensures
   the roster entry, stores owner/muted, and verifies+stores the sealed
   type-3 name against the owner's key (raw name bytes, not JSON). */
static void collab_apply_slot_object(const cJSON *entry) {
    const cJSON *slot_item, *owner_item, *muted_item, *name_item;
    int slot, at, owner=-1;
    if (!cJSON_IsObject(entry)) return;
    slot_item=cJSON_GetObjectItemCaseSensitive(entry,"slot");
    if (!cJSON_IsNumber(slot_item) || slot_item->valuedouble<0 ||
        slot_item->valuedouble>=CP_SLOTS_MAX ||
        slot_item->valuedouble!=(double)(int)slot_item->valuedouble) {
        return;
    }
    slot=(int)slot_item->valuedouble;
    at=collab_room_ensure_slot(slot);
    if (at<0) return;
    owner_item=cJSON_GetObjectItemCaseSensitive(entry,"owner");
    if (cJSON_IsNumber(owner_item) && owner_item->valuedouble>=0) {
        owner=(int)owner_item->valuedouble;
        collab_room[at].owner=(uint32_t)owner;
        collab_room[at].aowner=(uint32_t)owner;
        collab_room[at].has_aowner=1;
    }
    muted_item=cJSON_GetObjectItemCaseSensitive(entry,"muted");
    if (cJSON_IsBool(muted_item))
        collab_room[at].muted=cJSON_IsTrue(muted_item);
    {
        /* Announced per-slot write shares (§13.5). Malformed entries are
           ignored (the director validates); the list replaces the old one
           so clearing shares takes effect. */
        const cJSON *acl_item=cJSON_GetObjectItemCaseSensitive(entry,
            "acl");
        const cJSON *write=cJSON_IsObject(acl_item)?
            cJSON_GetObjectItemCaseSensitive(acl_item,"write"):NULL;
        const cJSON *id_item=NULL;
        unsigned n=0;
        uint32_t ids[16];
        if (cJSON_IsArray(write)) {
            cJSON_ArrayForEach(id_item,write) {
                double v;
                if (!cJSON_IsNumber(id_item)) break;
                v=id_item->valuedouble;
                if (!(v>=1) || v>4294967295.0 ||
                    v!=(double)(uint64_t)v || n>=16) {
                    break;
                }
                ids[n++]=(uint32_t)v;
            }
            if (!id_item) {
                memcpy(collab_room[at].acl,ids,n*sizeof(ids[0]));
                collab_room[at].acl_n=n;
            }
        }
    }
    name_item=cJSON_GetObjectItemCaseSensitive(entry,"slot_name");
    if (cJSON_IsString(name_item) && name_item->valuestring && owner>=0) {
        int owner_at=collab_member_find((uint32_t)owner);
        size_t b64len=strlen(name_item->valuestring);
        if (owner_at>=0 && b64len && b64len<=2048) {
            uint8_t *raw=malloc(b64len*3/4+4), *plain=NULL;
            size_t rawlen=0, plainlen=0;
            if (raw && cp_b64_decode(name_item->valuestring,raw,
                    b64len*3/4+4,&rawlen) &&
                ccr_open_ctrl_typed(collab_sub_ctrl,collab_roomid,
                    collab_key_epoch_value,CCR_CTRL_SLOT_NAME,(uint16_t)slot,
                    collab_members[owner_at].pk,raw,rawlen,&plain,
                    &plainlen,NULL,NULL,NULL)==1 &&
                plainlen>0 && plainlen<=COLLAB_ROOM_NAME_MAX) {
                memcpy(collab_room[at].name,plain,plainlen);
                collab_room[at].name[plainlen]=0;
                collab_room[at].has_name=1;
            }
            if (plain) {
                sodium_memzero(plain,plainlen);
                free(plain);
            }
            free(raw);
        }
    }
    if (collab_have_self) {
        char docerr[256]="";
        if (!collab_doc_ensure_slot(slot,docerr,sizeof(docerr)))
            log_console("Jam: slot %d document unavailable: %s",slot,
                docerr[0]?docerr:"no reason");
        else
            collab_doc_writable[slot]=(uint8_t)collab_author_may_write(
                collab_self_member,slot);
    }
}

/* Announced-ACL write re-check (§13.5, §14.5): mirrors the director's
   slot_writable rule against the roster state. The director is the primary
   enforcer; this catches a malicious director relaying writes that
   contradict its own announced ownership/shares. Unknown slots and slots
   with no announced owner fail open (the director owns existence and
   attribution); unknown authors and unverified ghosts fail closed. */
int collab_author_may_write(uint32_t author, int slot) {
    int at, i, rat;
    const CollabMember *m;
    if (slot<0 || slot>=CP_SLOTS_MAX) return 0;
    at=collab_member_find(author);
    if (at<0) return 0;
    m=&collab_members[at];
    if (!m->verified) return 0;
    if (m->is_owner) return 1;
    if (!strcmp(m->role,"listener")) return 0;
    if (slot==0) return 1;
    rat=collab_room_find(slot);
    if (rat<0) return 1;
    /* An announced owner (or share removal) the client has seen beats
       stale last-writer attribution: only the announced owner, a share
       entry, or no contrary announcement may write. */
    if (collab_room[rat].has_aowner &&
        collab_room[rat].aowner!=author) {
        for (i=0;i<(int)collab_room[rat].acl_n;i++)
            if (collab_room[rat].acl[i]==author) return 1;
        return 0;
    }
    return 1;
}
int collab_can_write(int slot) {
    if (!collab_joined_flag || !collab_have_self) return 0;
    return collab_author_may_write(collab_self_member,slot);
}
/* --- shared-document wire path (§7.4, §9, §10.4) --- */
#define COLLAB_FRAME_SEAL_OVERHEAD \
    (CCR_NONCE_BYTES+CCR_TAG_BYTES+CCR_SIG_BYTES)
static int collab_send_doc_frame(uint8_t kind, int slot, const uint8_t *update,
    size_t len) {
    size_t cap=(kind==3 || kind==CP_BIN_RESYNC_SNAPSHOT)?
        CP_SNAPSHOT_MAX:CP_BIN_PAYLOAD_MAX;
    size_t enclen=0, frame_len;
    uint8_t *enc=NULL, *frame=NULL;
    uint32_t seq;
    int ok=0, slot_ok;
    if (kind==2) slot_ok=slot==(int)CP_AWARENESS_SLOT;
    else slot_ok=slot>=0 && slot<CP_SLOTS_MAX;
    if (!collab_transport || !collab_joined_flag ||
        (!collab_have_roomkey && !collab_lobby_mode) ||
        !collab_have_keys || !slot_ok || !update || !len ||
        collab_bin_seq==UINT32_MAX) return 0;
    if (collab_lobby_mode) {
        /* Public lobby: the room key does not exist, so frames go out
           in the clear with the plaintext bit set. Same framing, no
           sealed envelope. */
        if (len>cap-CP_BIN_HEADER) return 0;
        seq=collab_bin_seq+1;
        collab_bin_seq=seq;
        frame_len=CP_BIN_HEADER+len;
        frame=malloc(frame_len);
        if (!frame) goto done;
        frame[0]=CP_BIN_VER;
        frame[1]=kind;
        frame[2]=(uint8_t)(((uint16_t)slot)>>8);
        frame[3]=(uint8_t)slot;
        frame[4]=frame[5]=frame[6]=frame[7]=0; /* director assigns member */
        frame[8]=(uint8_t)(seq>>24);
        frame[9]=(uint8_t)(seq>>16);
        frame[10]=(uint8_t)(seq>>8);
        frame[11]=(uint8_t)seq;
        frame[12]=(uint8_t)(collab_key_epoch_value>>8);
        frame[13]=(uint8_t)collab_key_epoch_value;
        frame[14]=CP_BIN_FLAG_PLAINTEXT;
        frame[15]=0;
        frame[16]=(uint8_t)(len>>24);
        frame[17]=(uint8_t)(len>>16);
        frame[18]=(uint8_t)(len>>8);
        frame[19]=(uint8_t)len;
        memcpy(frame+CP_BIN_HEADER,update,len);
        ok=ctr_send_binary(collab_transport,frame,frame_len);
        if (ok && kind!=2 && kind!=CP_BIN_RESYNC_SNAPSHOT &&
            slot>=0 && slot<CP_SLOTS_MAX &&
            collab_self_member>0 &&
            collab_self_member<=COLLAB_MAX_MEMBERS &&
            seq>collab_doc_seen[slot][collab_self_member])
            collab_doc_seen[slot][collab_self_member]=seq;
        goto done;
    }
    if (len>cap-COLLAB_FRAME_SEAL_OVERHEAD) return 0;
    seq=collab_bin_seq+1;
    if (!ccr_seal_frame(collab_sub_frame,collab_roomid,
            collab_key_epoch_value,(uint16_t)slot,kind,seq,collab_self_pk,
            collab_self_sk,update,len,&enc,&enclen)) return 0;
    /* A consumed sequence is never reused, even if the socket write fails.
       Gaps are harmless; the next reconnect diff carries unsent state. */
    collab_bin_seq=seq;
    if (enclen>SIZE_MAX-CP_BIN_HEADER) goto done;
    frame_len=CP_BIN_HEADER+enclen;
    frame=malloc(frame_len);
    if (!frame) goto done;
    frame[0]=CP_BIN_VER;
    frame[1]=kind;
    frame[2]=(uint8_t)(((uint16_t)slot)>>8);
    frame[3]=(uint8_t)slot;
    frame[4]=frame[5]=frame[6]=frame[7]=0; /* director assigns member */
    frame[8]=(uint8_t)(seq>>24);
    frame[9]=(uint8_t)(seq>>16);
    frame[10]=(uint8_t)(seq>>8);
    frame[11]=(uint8_t)seq;
    frame[12]=(uint8_t)(collab_key_epoch_value>>8);
    frame[13]=(uint8_t)collab_key_epoch_value;
    frame[14]=frame[15]=0;
    frame[16]=(uint8_t)(enclen>>24);
    frame[17]=(uint8_t)(enclen>>16);
    frame[18]=(uint8_t)(enclen>>8);
    frame[19]=(uint8_t)enclen;
    memcpy(frame+CP_BIN_HEADER,enc,enclen);
    ok=ctr_send_binary(collab_transport,frame,frame_len);
    if (ok && kind!=2 && kind!=CP_BIN_RESYNC_SNAPSHOT &&
        slot>=0 && slot<CP_SLOTS_MAX &&
        collab_self_member>0 && collab_self_member<=COLLAB_MAX_MEMBERS &&
        seq>collab_doc_seen[slot][collab_self_member])
        collab_doc_seen[slot][collab_self_member]=seq;
done:
    if (enc) sodium_memzero(enc,enclen);
    free(enc);
    free(frame);
    return ok;
}
static int collab_awareness_store_update(const uint8_t *update, size_t len,
    char *err, size_t errlen) {
    uint8_t *copy=NULL;
    if (!update || !len || len>CP_BIN_PAYLOAD_MAX-COLLAB_FRAME_SEAL_OVERHEAD) {
        collab_fail(err,errlen,"collab: awareness update too large");
        return 0;
    }
    copy=malloc(len);
    if (!copy) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    memcpy(copy,update,len);
    free(collab_awareness_pending);
    collab_awareness_pending=copy;
    collab_awareness_pending_len=len;
    return 1;
}
static int collab_awareness_flush(char *err, size_t errlen) {
    double now=now_seconds();
    if (!collab_awareness_pending || !collab_joined_flag ||
        !collab_synced_flag) return 1;
    if (now-collab_awareness_last_send<COLLAB_AWARENESS_SEND_INTERVAL)
        return 1;
    if (!collab_send_doc_frame(2,(int)CP_AWARENESS_SLOT,
            collab_awareness_pending,collab_awareness_pending_len)) {
        collab_fail(err,errlen,"collab: awareness send failed");
        return 0;
    }
    free(collab_awareness_pending);
    collab_awareness_pending=NULL;
    collab_awareness_pending_len=0;
    collab_awareness_last_send=now;
    return 1;
}
static void collab_awareness_pump(void) {
    double now=now_seconds();
    char err[128]="";
    if (!collab_joined_flag || !collab_synced_flag ||
        !collab_awareness_local) return;
    if (strcmp(collab_awareness_local,"null") &&
        now-collab_awareness_last_heartbeat>=COLLAB_AWARENESS_HEARTBEAT) {
        uint8_t *update=NULL;
        size_t len=0;
        if (cd_awareness_set(CD_AWARENESS_SLOT,collab_awareness_local,&update,
                &len,err,sizeof(err)) &&
            collab_awareness_store_update(update,len,err,sizeof(err))) {
            collab_awareness_last_heartbeat=now;
        }
        free(update);
    }
    if (!collab_awareness_flush(err,sizeof(err)) && !collab_awareness_warned) {
        log_console("Jam: %s",err[0]?err:"awareness send failed");
        collab_awareness_warned=1;
    }
}
int collab_awareness_set(const char *json_state, char *err, size_t errlen) {
    uint8_t *update=NULL;
    size_t len=0;
    char *copy;
    if (!json_state || strnlen(json_state,COLLAB_AWARENESS_STATE_MAX+1)>
        COLLAB_AWARENESS_STATE_MAX) {
        collab_fail(err,errlen,"collab: awareness state too large");
        return 0;
    }
    if (!cd_is_open()) {
        collab_fail(err,errlen,"collab: document runtime is not open");
        return 0;
    }
    if (!cd_awareness_set(CD_AWARENESS_SLOT,json_state,&update,&len,err,
            errlen)) return 0;
    copy=strdup(json_state);
    if (!copy || !collab_awareness_store_update(update,len,err,errlen)) {
        free(copy);
        free(update);
        return 0;
    }
    free(update);
    free(collab_awareness_local);
    collab_awareness_local=copy;
    collab_awareness_last_heartbeat=now_seconds();
    if (!collab_awareness_flush(err,errlen)) return 0;
    return 1;
}
char *collab_awareness_states(char *err, size_t errlen) {
    char *json=NULL;
    if (!cd_is_open()) {
        collab_fail(err,errlen,"collab: document runtime is not open");
        return NULL;
    }
    if (!cd_awareness_states(CD_AWARENESS_SLOT,&json,err,errlen)) return NULL;
    return json;
}
int collab_remote_cursors(CollabRemoteCursor *out, int cap) {
    char err[128]="";
    char *json;
    cJSON *root;
    int i, n=0;
    if (!out || cap<=0 || !collab_joined_flag || !cd_is_open()) return 0;
    json=collab_awareness_states(err,sizeof(err));
    if (!json) return 0;
    root=cJSON_Parse(json);
    free(json);
    if (!root) return 0;
    for (i=0;i<collab_nmembers && n<cap;i++) {
        char key[16];
        const cJSON *state, *slot, *cursor, *anchor;
        double cursor_value=0, anchor_value=0;
        CollabMember *member=&collab_members[i];
        if (member->left || member->id==collab_self_member ||
            !member->has_awareness) continue;
        snprintf(key,sizeof(key),"%u",member->awareness_client);
        state=cJSON_GetObjectItemCaseSensitive(root,key);
        if (!cJSON_IsObject(state)) continue;
        slot=cJSON_GetObjectItemCaseSensitive(state,"slot");
        cursor=cJSON_GetObjectItemCaseSensitive(state,"cursor");
        anchor=cJSON_GetObjectItemCaseSensitive(state,"anchor");
        if (!cJSON_IsNumber(slot)) continue;
        if (cJSON_IsArray(cursor) && cJSON_GetArraySize(cursor)==2) {
            const cJSON *start=cJSON_GetArrayItem(cursor,0);
            const cJSON *end=cJSON_GetArrayItem(cursor,1);
            if (!cJSON_IsNumber(start) || !cJSON_IsNumber(end)) continue;
            anchor_value=start->valuedouble;
            cursor_value=end->valuedouble;
        } else if (cJSON_IsNumber(cursor)) {
            cursor_value=cursor->valuedouble;
            anchor_value=cJSON_IsNumber(anchor)?anchor->valuedouble:
                cursor_value;
        } else continue;
        if (slot->valuedouble<0 || slot->valuedouble>=CP_SLOTS_MAX ||
            cursor_value<0 || cursor_value>(double)CP_COMPOSITE_MAX ||
            anchor_value<0 || anchor_value>(double)CP_COMPOSITE_MAX ||
            floor(slot->valuedouble)!=slot->valuedouble ||
            floor(cursor_value)!=cursor_value ||
            floor(anchor_value)!=anchor_value) continue;
        out[n].member=member->id;
        out[n].slot=(int)slot->valuedouble;
        out[n].color_idx=member->has_color?(int)member->color_idx:-1;
        out[n].cursor=(uint32_t)cursor_value;
        out[n].anchor=(uint32_t)anchor_value;
        n++;
    }
    cJSON_Delete(root);
    return n;
}
/* M4 clock sampling (§8.2): one explicit ping round. The director stamps
   t1 on receipt and t2 on send; the pong handler stamps t3 and feeds the
   filter. Auto-schedule (join burst, 2 s cadence, post-step burst) lands
   next; callers pace explicit pings under the 4/s ping budget. */
int collab_ping_send(void) {
    cJSON *ping;
    uint64_t t0;
    if (!collab_transport || !collab_joined_flag) return 0;
    t0=(uint64_t)(now_seconds()*1000000.0);
    ping=cJSON_CreateObject();
    if (!ping) return 0;
    cJSON_AddStringToObject(ping,"t","ping");
    cJSON_AddNumberToObject(ping,"t0",(double)t0);
    if (!collab_send_json(ping)) {
        cJSON_Delete(ping);
        return 0;
    }
    cJSON_Delete(ping);
    return 1;
}
int collab_clock_have_fit(void) {
    int fit;
    pthread_mutex_lock(&collab_clock_lock);
    fit=collab_clock.have_fit;
    pthread_mutex_unlock(&collab_clock_lock);
    return fit;
}
double collab_clock_offset_us(void) {
    uint64_t now_us;
    double off;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_clock.have_fit) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0.0;
    }
    now_us=(uint64_t)(now_seconds()*1000000.0);
    off=cc_server_time(&collab_clock,now_us)-(double)now_us;
    pthread_mutex_unlock(&collab_clock_lock);
    return off;
}
double collab_clock_epsilon_us(void) {
    double eps;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_clock.have_fit) {
        pthread_mutex_unlock(&collab_clock_lock);
        return -1.0;
    }
    eps=collab_clock.epsilon;
    pthread_mutex_unlock(&collab_clock_lock);
    return eps;
}
double collab_clock_drift(void) {
    double beta;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_clock.have_fit) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0.0;
    }
    beta=collab_clock.beta;
    pthread_mutex_unlock(&collab_clock_lock);
    return beta;
}
/* Status-line clock segment (§12.3): "…" while syncing or unfitted,
   "⚠" when epsilon exceeds 25 ms or drift exceeds 200 ppm, else "⇄".
   Returns 0 when not joined (caller falls back to room-only text). */
int collab_clock_status(char *buf, size_t cap) {
    double eps, drift;
    int fit, synced;
    if (!buf || !cap) return 0;
    buf[0]=0;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_joined_flag) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0;
    }
    synced=collab_synced_flag;
    fit=collab_clock.have_fit;
    eps=collab_clock.epsilon;
    drift=collab_clock.beta;
    pthread_mutex_unlock(&collab_clock_lock);
    if (!synced || !fit) {
        snprintf(buf,cap,"%s","…");
        return 1;
    }
    {
        char eps_text[24];
        const char *glyph="⇄";
        if (eps>=1000.0) snprintf(eps_text,sizeof(eps_text),"±%.1fms",
            eps/1000.0);
        else snprintf(eps_text,sizeof(eps_text),"±%.0fµs",eps);
        if (eps>25000.0 || fabs(drift)>0.0002) glyph="⚠";
        snprintf(buf,cap,"%s %s",glyph,eps_text);
    }
    return 1;
}
/* M4 audio mapping (§8.4): generator thread feeds one (m, a) pair per
   iteration while joined; the poll thread owns pong samples. One small
   mutex guards the whole filter either way. */
void collab_clock_audio_sample(uint64_t m, double a) {
    pthread_mutex_lock(&collab_clock_lock);
    cc_audio_add_sample(&collab_clock,m,a);
    pthread_mutex_unlock(&collab_clock_lock);
}
/* Drop the audio ring and fit (audio clock discontinuity: backend
   restart, silent-mode transition, test rebase). The next samples
   rebuild it; steering stays held until the fit trusts again. */
void collab_clock_audio_reset(void) {
    unsigned i;
    pthread_mutex_lock(&collab_clock_lock);
    for (i=0;i<CC_AUDIO_SAMPLES;i++) {
        collab_clock.am[i]=0;
        collab_clock.aa[i]=0.0;
    }
    collab_clock.a_start=0;
    collab_clock.a_count=0;
    collab_clock.m_ref_a=0;
    collab_clock.gamma=0.0;
    collab_clock.rho=1.0;
    collab_clock.have_audio_fit=0;
    collab_clock.audio_trusted=0;
    pthread_mutex_unlock(&collab_clock_lock);
}
/* Drop the offset/drift filter and restart ping sampling (clock
   discontinuity: test skew hook engage/disengage). The join burst
   re-arms so the filter reconverges without waiting a full cadence. */
void collab_clock_reset(void) {
    pthread_mutex_lock(&collab_clock_lock);
    cc_init(&collab_clock);
    pthread_mutex_unlock(&collab_clock_lock);
    collab_clock_burst_left=16;
    collab_clock_burst_next=0.0;
    collab_clock_last_ping=0.0;
}
int collab_have_audio_fit(void) {
    int fit;
    pthread_mutex_lock(&collab_clock_lock);
    fit=collab_clock.have_audio_fit;
    pthread_mutex_unlock(&collab_clock_lock);
    return fit;
}
int collab_audio_trusted(void) {
    int trusted;
    pthread_mutex_lock(&collab_clock_lock);
    trusted=collab_clock.have_audio_fit && collab_clock.audio_trusted;
    pthread_mutex_unlock(&collab_clock_lock);
    return trusted;
}
double collab_audio_rho(void) {
    double rho;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_clock.have_audio_fit) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 1.0;
    }
    rho=collab_clock.rho;
    pthread_mutex_unlock(&collab_clock_lock);
    return rho;
}
double collab_audio_time_for(uint64_t m) {
    double a;
    pthread_mutex_lock(&collab_clock_lock);
    a=cc_audio_time(&collab_clock,m);
    pthread_mutex_unlock(&collab_clock_lock);
    return a;
}
/* Room cycle to scheduled audio time (§8.5): S(c) from the joined epoch,
   m(S) through the offset fit, a(m) through the audio fit, minus caller
   output latency. Returns 0 until joined with both fits and an epoch. */
int collab_audio_time_for_cycle(double c, double l_total_us, double *a_sch) {
    double s, m, a_us;
    if (a_sch) *a_sch=0.0;
    if (!isfinite(c) || !isfinite(l_total_us) || l_total_us<0 ||
        !a_sch) return 0;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_joined_flag || !collab_clock.have_fit ||
        !collab_clock.have_audio_fit || !collab_epoch_us ||
        collab_room_cps<=0) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0;
    }
    s=(double)collab_epoch_us+(c-collab_epoch_c)/collab_room_cps*1000000.0;
    m=(double)cc_client_time(&collab_clock,s);
    a_us=cc_audio_time(&collab_clock,(uint64_t)(m+0.5));
    pthread_mutex_unlock(&collab_clock_lock);
    if (!isfinite(a_us)) return 0;
    *a_sch=a_us/1000000.0-l_total_us/1000000.0;
    return 1;
}
/* Window correction decision (§8.6) for the generator to apply once
   anchors come from a_sch (pending room-cycle alignment). */
int collab_correct_window(double e_ms, int epoch_changed, double *slew_ms) {
    return cc_correction(e_ms,epoch_changed,slew_ms);
}
/* Room-cycle mapping inputs for the generator (§8.5). Cycle-now needs
   both fits and a stored epoch; cps reads the last applied or joined
   tempo. Epoch change tracks clock-seq drift for re-anchor decisions. */
int collab_room_cycle_now(double *c) {
    uint64_t now_us;
    double s;
    if (c) *c=0.0;
    if (!c) return 0;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_joined_flag || !collab_clock.have_fit || !collab_epoch_us ||
        collab_room_cps<=0) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0;
    }
    now_us=(uint64_t)(now_seconds()*1000000.0);
    s=cc_server_time(&collab_clock,now_us);
    *c=collab_epoch_c+(s-(double)collab_epoch_us)/1000000.0*
        collab_room_cps;
    pthread_mutex_unlock(&collab_clock_lock);
    if (!isfinite(*c)) {
        *c=0.0;
        return 0;
    }
    return 1;
}
double collab_room_cps_now(void) {
    double cps;
    pthread_mutex_lock(&collab_clock_lock);
    cps=collab_room_cps;
    pthread_mutex_unlock(&collab_clock_lock);
    return cps;
}
/* Epoch identity is the triple, not the clock seq: a re-announced or
   re-applied identical epoch is a no-op, while any tempo/anchor change
   (even back to a previous cps) always differs in t_us or c. */
static int collab_epoch_differs_locked(void) {
    return collab_epoch_c!=collab_applied_c ||
        collab_epoch_us!=collab_applied_us ||
        collab_room_cps!=collab_applied_cps;
}
int collab_room_epoch_changed(void) {
    int changed;
    pthread_mutex_lock(&collab_clock_lock);
    changed=collab_joined_flag && collab_epoch_differs_locked();
    pthread_mutex_unlock(&collab_clock_lock);
    return changed;
}
void collab_room_epoch_ack(void) {
    pthread_mutex_lock(&collab_clock_lock);
    collab_applied_c=collab_epoch_c;
    collab_applied_us=collab_epoch_us;
    collab_applied_cps=collab_room_cps;
    pthread_mutex_unlock(&collab_clock_lock);
}
/* Validate a clock epoch object {c:[n,d], t_us, cps}; on success fills
   the triple. Shared by applied, announced and joined epochs. */
static int collab_clock_epoch_parse(const cJSON *epoch, double *c,
    uint64_t *t_us, double *cps) {
    const cJSON *cn, *tus, *cp;
    uint64_t num=0;
    unsigned den=1;
    if (!cJSON_IsObject(epoch) || !c || !t_us || !cps) return 0;
    cn=cJSON_GetObjectItemCaseSensitive(epoch,"c");
    if (!cp_get_cycle(epoch,"c",&num,&den) || !cJSON_IsArray(cn))
        return 0;
    tus=cJSON_GetObjectItemCaseSensitive(epoch,"t_us");
    if (!cJSON_IsNumber(tus) || !isfinite(tus->valuedouble) ||
        tus->valuedouble<0 || tus->valuedouble>=9007199254740992.0 ||
        floor(tus->valuedouble)!=tus->valuedouble) return 0;
    cp=cJSON_GetObjectItemCaseSensitive(epoch,"cps");
    if (!cJSON_IsNumber(cp) || !(cp->valuedouble>0) || cp->valuedouble>4)
        return 0;
    *c=(double)num/(double)den;
    *t_us=(uint64_t)tus->valuedouble;
    *cps=cp->valuedouble;
    return 1;
}
/* Optional director-measured room delay (§8.7 max_delay_ms): ceiling
   milliseconds over connected members, absent until the first pong_req
   lands. Malformed values are ignored, never stored. */
static int collab_max_delay_parse(const cJSON *clock, double *ms) {
    const cJSON *md=cJSON_IsObject(clock)?
        cJSON_GetObjectItemCaseSensitive(clock,"max_delay_ms"):NULL;
    if (!cJSON_IsNumber(md) || !isfinite(md->valuedouble) ||
        md->valuedouble<0 || md->valuedouble>60000.0) return 0;
    *ms=md->valuedouble;
    return 1;
}
double collab_clock_max_delay_ms(void) {
    double ms;
    pthread_mutex_lock(&collab_clock_lock);
    ms=collab_max_delay_ms;
    pthread_mutex_unlock(&collab_clock_lock);
    return ms;
}
int collab_room_has_staged(void) {
    int staged;
    pthread_mutex_lock(&collab_clock_lock);
    staged=collab_joined_flag && collab_staged_valid;
    pthread_mutex_unlock(&collab_clock_lock);
    return staged;
}
/* Apply a staged epoch whose activation cycle has arrived (§8.5).
   Returns 1 when the stored epoch changed (the generator then
   re-anchors through the normal epoch-changed path). */
int collab_room_apply_staged(void) {
    uint64_t now_us;
    double s, c_now;
    int applied=0;
    pthread_mutex_lock(&collab_clock_lock);
    if (!collab_joined_flag || !collab_staged_valid ||
        !collab_clock.have_fit || !collab_epoch_us ||
        collab_room_cps<=0) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0;
    }
    now_us=(uint64_t)(now_seconds()*1000000.0);
    s=cc_server_time(&collab_clock,now_us);
    if (!isfinite(s)) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0;
    }
    c_now=collab_epoch_c+(s-(double)collab_epoch_us)/1000000.0*
        collab_room_cps;
    if (!isfinite(c_now) || c_now<collab_staged_c) {
        pthread_mutex_unlock(&collab_clock_lock);
        return 0;
    }
    collab_epoch_c=collab_staged_c;
    collab_epoch_us=collab_staged_us;
    collab_room_cps=collab_staged_cps;
    collab_staged_valid=0;
    collab_staged_c=0.0;
    collab_staged_us=0;
    collab_staged_cps=0.0;
    applied=1;
    pthread_mutex_unlock(&collab_clock_lock);
    return applied;
}
static void collab_clock_pump(void) {
    double now, interval;
    if (!collab_transport || !collab_joined_flag || !collab_synced_flag)
        return;
    now=now_seconds();
    if (collab_clock_burst_left>0) {
        if (now<collab_clock_burst_next) return;
        if (!collab_ping_send()) return;
        collab_clock_burst_left--;
        collab_clock_burst_next=now+0.1;
        collab_clock_last_ping=now;
        return;
    }
    {
        int step=0;
        pthread_mutex_lock(&collab_clock_lock);
        step=collab_clock.reset_recommended;
        pthread_mutex_unlock(&collab_clock_lock);
        interval=step?0.5:2.0;
    }
    if (collab_clock_last_ping!=0.0 &&
        now-collab_clock_last_ping<interval) return;
    if (!collab_ping_send()) return;
    collab_clock_last_ping=now;
}
/* Verify and decrypt before parsing CRDT or awareness bytes. Unknown
   authors, ghosts, plaintext debug frames, stale/future epochs and ACL
   violations fail closed. */
/* Plaintext lobby payload: copy verbatim instead of decrypting. The
   sender was already verified as a joined member with write rights;
   in a public lobby there is no key to check against, by design. */
static int collab_plain_copy(const uint8_t *payload, size_t payload_len,
    uint8_t **plain, size_t *plainlen) {
    if (!payload || !payload_len || !plain || !plainlen) return 0;
    *plain=malloc(payload_len);
    if (!*plain) return 0;
    memcpy(*plain,payload,payload_len);
    *plainlen=payload_len;
    return 1;
}
static void collab_expire_old_key(void) {
    if (collab_old_key_valid && now_seconds()>=collab_old_key_until) {
        sodium_memzero(collab_old_sub_frame,sizeof(collab_old_sub_frame));
        collab_old_key_valid=0;
        collab_old_key_until=0.0;
    }
}
static int collab_handle_binary(const uint8_t *frame, size_t len) {
    CpBinHeader hdr;
    const uint8_t *payload=NULL;
    size_t payload_len=0, plainlen=0;
    uint8_t *plain=NULL;
    uint8_t *frame_key=collab_sub_frame;
    char *deltas=NULL;
    char err[256]="";
    int at, rc;
    if (!frame || !collab_joined_flag ||
        (!collab_have_roomkey && !collab_lobby_mode) ||
        !collab_have_keys) return 1;
    collab_expire_old_key();
    if (cp_parse_binary(frame,len,&hdr,&payload,&payload_len)!=CP_E_NONE)
        return 1;
    if (!collab_old_frame_allowed(collab_old_key_valid,
            collab_old_key_epoch,collab_key_epoch_value,
            collab_old_key_until,hdr.epoch,now_seconds())) return 1;
    if (hdr.epoch!=collab_key_epoch_value) frame_key=collab_old_sub_frame;
    /* Sealed rooms reject plaintext outright. Lobbies accept it: every
       frame is public by design, and the sender is verified as a joined
       member with write rights below. */
    if (!!(hdr.flags&CP_BIN_FLAG_PLAINTEXT)!=collab_lobby_mode)
        return 1;
    if (hdr.kind==2) {
        uint32_t client=0;
        if (hdr.slot!=CP_AWARENESS_SLOT || hdr.member==collab_self_member)
            return 1;
        at=collab_member_find(hdr.member);
        if (at<0 || collab_members[at].left ||
            !collab_members[at].verified) return 1;
        if (!hdr.seq) return 1;
        if (collab_members[at].has_awareness_seq &&
            (hdr.seq<=collab_members[at].awareness_seq)) return 1;
        if ((hdr.flags&CP_BIN_FLAG_PLAINTEXT) && collab_lobby_mode) {
            if (!collab_plain_copy(payload,payload_len,&plain,&plainlen))
                return 1;
        } else if ((rc=ccr_open_frame(frame_key,collab_roomid,
                hdr.epoch,hdr.slot,hdr.kind,hdr.seq,collab_members[at].pk,
                payload,payload_len,&plain,&plainlen))!=1 ||
            !plain || !plainlen) {
            free(plain);
            return 1;
        }
        if (!cd_awareness_apply_checked(CD_AWARENESS_SLOT,plain,plainlen,
                collab_members[at].has_awareness?
                &collab_members[at].awareness_client:NULL,&client,NULL,
                err,sizeof(err))) {
            if (!collab_awareness_warned) {
                log_console("Jam: dropped invalid awareness from member %u: %s",
                    hdr.member,err[0]?err:"invalid update");
                collab_awareness_warned=1;
            }
            free(plain);
            return 1;
        }
        if (!collab_members[at].has_awareness) {
            collab_members[at].awareness_client=client;
            collab_members[at].has_awareness=1;
        }
        collab_members[at].awareness_seq=hdr.seq;
        collab_members[at].has_awareness_seq=1;
        free(plain);
        return 1;
    }
    if (hdr.slot>=CP_SLOTS_MAX) return 1;
    if (hdr.kind==CP_BIN_RESYNC_SNAPSHOT &&
        (!collab_have_doc_resync || !collab_synced_flag ||
         !collab_doc_resyncing[hdr.slot] ||
         !hdr.seq || hdr.epoch!=collab_key_epoch_value)) return 1;
    at=collab_member_find(hdr.member);
    if (hdr.kind==CP_BIN_RESYNC_SNAPSHOT &&
        (at<0 || collab_members[at].left)) return 1;
    if ((hdr.flags&CP_BIN_FLAG_PLAINTEXT) && collab_lobby_mode) {
        if (!collab_plain_copy(payload,payload_len,&plain,&plainlen))
            return 1;
        if (collab_synced_flag &&
            (at<0 || !collab_members[at].verified ||
             !collab_author_may_write(hdr.member,hdr.slot))) {
            /* Live frames need a verified writer in the current roster.
               Pre-sync replay skips this: the director vetted admission
               and ACLs when it stored the frame, so late joiners also
               apply history from departed authors. */
            free(plain);
            return 1;
        }
    } else {
        if (at<0) return 1;
        if ((rc=ccr_open_frame(frame_key,collab_roomid,
                hdr.epoch,hdr.slot,hdr.kind,hdr.seq,collab_members[at].pk,
                payload,payload_len,&plain,&plainlen))!=1 ||
            !plain || !plainlen) {
            free(plain);
            return 1;
        }
        if (!collab_members[at].verified ||
            !collab_author_may_write(hdr.member,hdr.slot)) {
            free(plain);
            return 1;
        }
    }
    if (!collab_synced_flag) {
        if (!collab_replay_add((int)hdr.slot,plain,plainlen)) {
            log_console("Jam: replay for slot %u exceeds client limits",
                hdr.slot);
            free(plain);
            return -1;
        }
        if (hdr.member>0 && hdr.member<=COLLAB_MAX_MEMBERS &&
            hdr.seq>collab_doc_seen[hdr.slot][hdr.member])
            collab_doc_seen[hdr.slot][hdr.member]=hdr.seq;
        return 1;
    }
    if (!collab_doc_ensure_slot((int)hdr.slot,err,sizeof(err))) {
        log_console("Jam: slot %u document unavailable: %s",hdr.slot,
            err[0]?err:"no reason");
        free(plain);
        return -1;
    }
    if (!cd_apply_remote((int)hdr.slot,plain,plainlen,&deltas,err,
            sizeof(err))) {
        if (cd_slot_quarantined((int)hdr.slot)) {
            collab_doc_resync_begin((int)hdr.slot);
        } else if (!collab_doc_warned[hdr.slot]) {
            log_console("Jam: dropped invalid document update for slot %u: %s",
                hdr.slot,err[0]?err:"no reason");
            collab_doc_warned[hdr.slot]=1;
        }
        free(deltas);
        free(plain);
        return 1;
    }
    collab_doc_warned[hdr.slot]=0;
    if (hdr.kind==CP_BIN_RESYNC_SNAPSHOT)
        collab_doc_resync_done((int)hdr.slot);
    if (hdr.kind!=CP_BIN_RESYNC_SNAPSHOT &&
        hdr.member>0 && hdr.member<=COLLAB_MAX_MEMBERS &&
        hdr.seq>collab_doc_seen[hdr.slot][hdr.member])
        collab_doc_seen[hdr.slot][hdr.member]=hdr.seq;
    if (!collab_doc_resyncing[hdr.slot] &&
        hdr.kind!=CP_BIN_RESYNC_SNAPSHOT &&
        !collab_doc_stash_deltas((int)hdr.slot,deltas)) {
        log_console("Jam: UI delta queue full for slot %u",hdr.slot);
        free(deltas);
        free(plain);
        return -1;
    }
    free(deltas);
    free(plain);
    return 1;
}
/* Merge the verified snapshot/log replay as one snapshot-anchored update,
   apply it to the surviving local doc, then send only the local state the
   director lacks. With no replay the state vector is empty, so a director
   that lost its store is healed with the whole local doc. */
static int collab_finish_sync(const cJSON *obj) {
    const cJSON *slots=cJSON_GetObjectItemCaseSensitive(obj,"slots");
    const cJSON *entry=NULL;
    uint8_t listed[CP_SLOTS_MAX]={0};
    int slot;
    char err[256]="";
    if (!cJSON_IsArray(slots)) return 0;
    cJSON_ArrayForEach(entry,slots) {
        CollabReplay *replay;
        const uint8_t **parts=NULL;
        size_t *lens=NULL, merged_len=0, sv_len=0, diff_len=0;
        uint8_t *merged=NULL, *sv=NULL, *diff=NULL;
        char *deltas=NULL;
        int replay_failed=0;
        size_t i;
        if (!cJSON_IsNumber(entry) || entry->valuedouble<0 ||
            entry->valuedouble>=CP_SLOTS_MAX ||
            entry->valuedouble!=(double)(int)entry->valuedouble) return 0;
        slot=(int)entry->valuedouble;
        if (listed[slot]) continue;
        err[0]=0;
        if (!collab_doc_ensure_slot(slot,err,sizeof(err))) {
            log_console("Jam: sync slot %d failed: %s",slot,
                err[0]?err:"no reason");
            return 0;
        }
        replay=&collab_replay[slot];
        if (replay->n) {
            if (replay->n>SIZE_MAX/sizeof(*parts) ||
                replay->n>SIZE_MAX/sizeof(*lens)) return 0;
            parts=malloc(replay->n*sizeof(*parts));
            lens=malloc(replay->n*sizeof(*lens));
            if (!parts || !lens) goto slot_fail;
            for (i=0;i<replay->n;i++) {
                parts[i]=replay->updates[i];
                lens[i]=replay->lens[i];
            }
            if (!cd_merge_updates(parts,lens,replay->n,&merged,&merged_len,
                    err,sizeof(err))) {
                replay_failed=1;
                goto slot_fail;
            }
            free(parts);
            free(lens);
            parts=NULL;
            lens=NULL;
            if (!cd_apply_remote(slot,merged,merged_len,&deltas,err,
                    sizeof(err)) ||
                !cd_sv_of_update(merged,merged_len,&sv,&sv_len,err,
                    sizeof(err))) {
                replay_failed=1;
                goto slot_fail;
            }
            if (!collab_doc_stash_deltas(slot,deltas)) {
                snprintf(err,sizeof(err),"UI delta queue full");
                goto slot_fail;
            }
        }
        /* sv=NULL,sv_len=0 is the empty vector when there was no replay. */
        if (!cd_diff(slot,sv,sv_len,&diff,&diff_len,err,sizeof(err)))
            goto slot_fail;
        if (!collab_update_empty(diff,diff_len)) {
            if (!collab_can_write(slot))
                log_console("Jam: slot %d is no longer writable; "
                    "local edits kept offline",slot);
            else if (!collab_send_doc_frame(4,slot,diff,diff_len)) {
                snprintf(err,sizeof(err),
                    "kind=4 send failed or update too large");
                goto slot_fail;
            }
        }
        free(parts);
        free(lens);
        free(merged);
        free(sv);
        free(diff);
        free(deltas);
        if (replay->n) collab_doc_resync_done(slot);
        collab_replay_free_slot(slot);
        listed[slot]=1;
        continue;
slot_fail:
        log_console("Jam: sync slot %d failed: %s",slot,
            err[0]?err:"no reason");
        free(parts);
        free(lens);
        free(merged);
        free(sv);
        free(diff);
        free(deltas);
        if (!replay_failed && !cd_slot_quarantined(slot)) return 0;
        collab_doc_resync_begin(slot);
        listed[slot]=1;
    }
    /* The director's slot list is authoritative. Do not resurrect a doc
       for a slot deleted while this client was offline. */
    for (slot=0;slot<CP_SLOTS_MAX;slot++)
        if ((collab_doc_known[slot] || collab_doc_resyncing[slot]) &&
            !listed[slot]) collab_doc_drop_slot(slot);
    return 1;
}
static int collab_handle_snapshot_req(const cJSON *obj) {
    const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,"slot");
    const cJSON *resync=cJSON_GetObjectItemCaseSensitive(obj,"resync");
    const cJSON *refresh=cJSON_GetObjectItemCaseSensitive(obj,"refresh");
    const cJSON *upto=cJSON_GetObjectItemCaseSensitive(obj,"upto");
    uint32_t members[CP_MEMBERS_MAX], seqs[CP_MEMBERS_MAX];
    size_t count=0, i;
    double now=now_seconds();
    double *last;
    int slot;
    uint8_t *snapshot=NULL;
    size_t len=0;
    char err[256]="";
    if (!collab_joined_flag || !collab_synced_flag ||
        !cJSON_IsNumber(item) || item->valuedouble<0 ||
        item->valuedouble>=CP_SLOTS_MAX ||
        item->valuedouble!=(double)(int)item->valuedouble) return 1;
    slot=(int)item->valuedouble;
    if (resync) {
        if (!collab_have_doc_resync || !cJSON_IsTrue(resync) ||
            refresh || upto) return 1;
    } else if (refresh) {
        if (!cJSON_IsTrue(refresh) || !collab_key_epoch_value ||
            !cJSON_IsObject(upto) || upto->child) return 1;
    } else if (!cp_get_upto(obj,"upto",members,seqs,CP_MEMBERS_MAX,&count))
        return 1;
    if (!collab_can_write(slot) ||
        !collab_doc_known[slot] || collab_doc_resyncing[slot]) return 1;
    for (i=0;i<count;i++)
        if (members[i]>COLLAB_MAX_MEMBERS ||
            !collab_doc_seen[slot][members[i]] ||
            collab_doc_seen[slot][members[i]]<seqs[i]) return 1;
    last=resync?&collab_resync_reply_at[slot]:&collab_snapshot_req_at[slot];
    if (*last && now-*last<(resync?5.0:30.0)) return 1;
    *last=now;
    if (!cd_snapshot(slot,&snapshot,&len,err,sizeof(err))) {
        if (cd_slot_quarantined(slot)) collab_doc_resync_begin(slot);
        else
            log_console("Jam: snapshot request for slot %d failed: %s",slot,
                err[0]?err:"no reason");
        return 1;
    }
    if (!collab_send_doc_frame(resync?CP_BIN_RESYNC_SNAPSHOT:3,
            slot,snapshot,len))
        log_console("Jam: snapshot response for slot %d could not be sent",
            slot);
    free(snapshot);
    return 1;
}
/* Sealed sample manifests (§11.2): bank-set digest exchange. The inner
   record is {"v":1,"banks":"<64 hex>"} sealed as a type-5 control
   record under slot 0 in the AD (room-wide, not slot-bound) and relayed
   ephemerally as sealed_msg with the sender's member id attached by the
   director. Unknown future versions are dropped: they cannot be
   interpreted safely. */
static int collab_samples_announce(void) {
    char banks[1024], gm[1024], hex[65];
    uint8_t digest[32], *enc=NULL;
    size_t enclen=0;
    char *json=NULL, *b64=NULL;
    cJSON *req=NULL, *obj=NULL;
    int ok=0;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys ||
        !collab_have_roomkey)
        return 0;
    if (!cs_bank_paths(banks,sizeof(banks),gm,sizeof(gm)))
        return 0;
    if (!cs_bank_digest(banks,gm,digest)) return 0;
    cs_bank_digest_hex(digest,hex);
    obj=cJSON_CreateObject();
    if (!obj) return 0;
    cJSON_AddNumberToObject(obj,"v",1);
    cJSON_AddStringToObject(obj,"banks",hex);
    json=cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) return 0;
    if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_MANIFEST,0,collab_self_pk,
            collab_self_sk,(const uint8_t *)json,strlen(json),&enc,
            &enclen)) {
        free(json);
        return 0;
    }
    free(json);
    b64=collab_b64enc(enc,enclen);
    sodium_memzero(enc,enclen);
    free(enc);
    if (!b64) return 0;
    req=cJSON_CreateObject();
    if (!req) {
        free(b64);
        return 0;
    }
    cJSON_AddStringToObject(req,"t","sealed_msg");
    cJSON_AddStringToObject(req,"enc",b64);
    free(b64);
    ok=collab_send_json(req);
    cJSON_Delete(req);
    if (!ok) log_console("Jam: manifest announce failed");
    return ok;
}
/* Record one member's announced digest and warn on divergence. Repeats
   are quiet; a return to matching logs an all-clear. */
static void collab_samples_note(uint32_t member,
    const uint8_t digest[32]) {
    int i, at=-1;
    char banks[1024], gm[1024];
    uint8_t mine[32];
    int have_mine=cs_bank_paths(banks,sizeof(banks),gm,sizeof(gm)) &&
        cs_bank_digest(banks,gm,mine);
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_bank_digests[i].used &&
            collab_bank_digests[i].id==member)
            at=i;
    if (at<0) {
        for (i=0;i<COLLAB_MAX_MEMBERS;i++)
            if (!collab_bank_digests[i].used) {
                at=i;
                break;
            }
        if (at<0) return;
        memset(&collab_bank_digests[at],0,sizeof(collab_bank_digests[at]));
        collab_bank_digests[at].used=1;
        collab_bank_digests[at].id=member;
    }
    if (collab_bank_digests[at].has_digest &&
        !memcmp(collab_bank_digests[at].digest,digest,
            sizeof(collab_bank_digests[at].digest)))
        return;
    memcpy(collab_bank_digests[at].digest,digest,
        sizeof(collab_bank_digests[at].digest));
    collab_bank_digests[at].has_digest=1;
    if (!have_mine) {
        collab_bank_digests[at].mismatch=0;
        return;
    }
    if (!memcmp(digest,mine,sizeof(mine))) {
        if (collab_bank_digests[at].mismatch) {
            collab_bank_digests[at].mismatch=0;
            log_console("Jam: samples: bank set now matches member-%u",member);
        }
        return;
    }
    collab_bank_digests[at].mismatch=1;
    log_console("Jam: samples: bank set differs from member-%u; "
        "default sounds may not match",member);
}
int collab_samples_bank_mismatch(uint32_t member) {
    int i;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_bank_digests[i].used &&
            collab_bank_digests[i].id==member)
            return collab_bank_digests[i].mismatch?1:0;
    return 0;
}
/* Seal and send one file manifest (shared by publish and re-announce).
   Returns nonzero on send. */
static int collab_samples_send_entries(const CsManifestEntry *entries,
    size_t n) {
    char *json=NULL, *b64=NULL;
    uint8_t *enc=NULL;
    size_t enclen=0;
    cJSON *req=NULL;
    int ok=0;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys ||
        !collab_have_roomkey)
        return 0;
    json=cs_manifest_build(entries,n);
    if (!json) return 0;
    if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_MANIFEST,0,collab_self_pk,
            collab_self_sk,(const uint8_t *)json,strlen(json),&enc,
            &enclen)) {
        free(json);
        return 0;
    }
    free(json);
    b64=collab_b64enc(enc,enclen);
    sodium_memzero(enc,enclen);
    free(enc);
    if (!b64) return 0;
    req=cJSON_CreateObject();
    if (!req) {
        free(b64);
        return 0;
    }
    cJSON_AddStringToObject(req,"t","sealed_msg");
    cJSON_AddStringToObject(req,"enc",b64);
    free(b64);
    ok=collab_send_json(req);
    cJSON_Delete(req);
    if (!ok) log_console("Jam: sample manifest send failed");
    return ok;
}
int collab_samples_publish(const CsManifestEntry *entries, size_t n) {
    CsManifestEntry *copy=NULL;
    if (n>CS_MANIFEST_MAX_ENTRIES || (!entries && n)) return 0;
    if (n) {
        size_t i;
        copy=malloc(n*sizeof(*copy));
        if (!copy) return 0;
        for (i=0;i<n;i++) copy[i]=entries[i];
    }
    if (!collab_samples_send_entries(entries,n)) {
        free(copy);
        return 0;
    }
    free(collab_own_manifest);
    collab_own_manifest=copy;
    collab_own_manifest_n=n;
    collab_have_own_manifest=1;
    return 1;
}
/* Field-wise: CsManifestEntry has padding that struct assignment does
   not guarantee to copy, so memcmp could report a phantom change. */
static int collab_samples_same_entries(const CsManifestEntry *a, size_t an,
    const CsManifestEntry *b, size_t bn) {
    size_t i;
    if (an!=bn) return 0;
    for (i=0;i<an;i++) {
        if (a[i].idx!=b[i].idx || a[i].size!=b[i].size ||
            strcmp(a[i].name,b[i].name) || strcmp(a[i].url,b[i].url) ||
            memcmp(a[i].sha256,b[i].sha256,sizeof(a[i].sha256)))
            return 0;
    }
    return 1;
}
static int collab_samples_same_blobs(const CsBlobEntry *a, size_t an,
    const CsBlobEntry *b, size_t bn) {
    size_t i;
    if (an!=bn) return 0;
    for (i=0;i<an;i++) {
        if (memcmp(a[i].sha256,b[i].sha256,sizeof(a[i].sha256)) ||
            strcmp(a[i].blob,b[i].blob))
            return 0;
    }
    return 1;
}
/* Read one user-sound slot for upload, bounded to the director's file cap. */
static int collab_samples_read_file(const char *path, uint8_t **out,
    size_t *len_out) {
    FILE *f;
    struct stat st;
    uint8_t *data;
    size_t got;
    int fd;
    *out=NULL;
    *len_out=0;
    if (!path) return 0;
    fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if (fd<0) return 0;
    if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_size<=0 ||
        (uint64_t)st.st_size>CS_BLOB_DATA_MAX) {
        close(fd);
        return 0;
    }
    f=fdopen(fd,"rb");
    if (!f) {
        close(fd);
        return 0;
    }
    data=malloc((size_t)st.st_size);
    if (!data) {
        fclose(f);
        return 0;
    }
    got=fread(data,1,(size_t)st.st_size,f);
    fclose(f);
    if (got!=(size_t)st.st_size) {
        sodium_memzero(data,got);
        free(data);
        return 0;
    }
    *out=data;
    *len_out=got;
    return 1;
}
/* Publish the explicit sample files this client actually loaded for the
   current composite plus the opted-in user sounds. Runs after a room eval
   stages, off the audio callback; web entries only include files already
   in the cache, so nothing here downloads except a user's own shared sound
   upload. Unchanged snapshots stay quiet (sealed messages are
   rate-limited); an empty snapshot clears an older announcement. */
static void collab_samples_publish_loaded(int queue_uploads) {
    CsManifestEntry *entries;
    CsBlobEntry *blobs;
    int n, bn=0, full=0;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys ||
        !collab_have_roomkey)
        return;
    entries=malloc(CS_MANIFEST_MAX_ENTRIES*sizeof(*entries));
    blobs=malloc(CS_BLOB_MAX_ENTRIES*sizeof(*blobs));
    if (!entries || !blobs) {
        free(entries);
        free(blobs);
        return;
    }
    n=websamp_manifest_entries(entries,CS_MANIFEST_MAX_ENTRIES);
    if (n<0) {
        log_console("Jam: samples: manifest exceeds %d entries; not published",
            CS_MANIFEST_MAX_ENTRIES);
        n=0;
    }
    /* Opted-in user sounds (D6): upload each slot once, map its digest to
       the blob id, and name the slot in the manifest so peers import it. */
    for (int s=0;s<collab_shared_count;s++) {
        const char *name=collab_shared_sounds[s];
        int slots;
        /* The persisted list belongs to the room it was opted into. */
        if (!collab_sample_shared(name)) continue;
        slots=user_sounds_slot_count(name);
        for (int idx=0;idx<slots;idx++) {
            char path[1400];
            uint8_t digest[32];
            uint64_t size=0;
            char blob_id[CS_BLOB_ID_MAX];
            int at;
            const char *dot;
            if (n>=CS_MANIFEST_MAX_ENTRIES || bn>=CS_BLOB_MAX_ENTRIES) {
                full=1;
                break;
            }
            if (user_sounds_slot_file(name,idx,path,sizeof(path))!=1 ||
                !cs_manifest_hash_file(path,digest,&size) ||
                size>CS_BLOB_DATA_MAX)
                continue;
            at=cs_blobmap_find(collab_uploaded_blobs,collab_uploaded_blobs_n,
                digest);
            if (at>=0) {
                snprintf(blob_id,sizeof(blob_id),"%s",
                    collab_uploaded_blobs[at].blob);
            } else {
                if (queue_uploads && !collab_samples_queue_upload(name,path,digest))
                    full=1;
                continue;
            }
            dot=strrchr(path,'.');
            snprintf(entries[n].name,sizeof(entries[n].name),"%s",name);
            entries[n].idx=idx;
            snprintf(entries[n].url,sizeof(entries[n].url),"user://%s/%d%s",
                name,idx,dot && strlen(dot)<8?dot:".wav");
            memcpy(entries[n].sha256,digest,sizeof(digest));
            entries[n].size=size;
            n++;
            memcpy(blobs[bn].sha256,digest,sizeof(digest));
            snprintf(blobs[bn].blob,sizeof(blobs[bn].blob),"%s",blob_id);
            bn++;
        }
    }
    if (full)
        log_console("Jam: samples: manifest full; some shared sounds were skipped");
    /* Blob map first: a peer activating the manifest finds the id. */
    if ((bn>0 || collab_have_own_blobmap) &&
        !(collab_have_own_blobmap &&
          collab_samples_same_blobs(blobs,(size_t)bn,collab_own_blobmap,
              collab_own_blobmap_n)))
        (void)collab_samples_publish_blobs(blobs,(size_t)bn);
    if ((n>0 || collab_have_own_manifest) &&
        !(collab_have_own_manifest &&
          collab_samples_same_entries(entries,(size_t)n,
              collab_own_manifest,collab_own_manifest_n)))
        (void)collab_samples_publish(entries,(size_t)n);
    free(entries);
    free(blobs);
}
/* Store one member's file manifest; repeats with identical bytes stay
   quiet, first arrivals and changes log the entry count. */
static void collab_samples_store(uint32_t member,
    const CsManifestEntry *entries, size_t n) {
    int i, at=-1;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_file_manifests[i].used &&
            collab_file_manifests[i].id==member)
            at=i;
    if (at<0) {
        for (i=0;i<COLLAB_MAX_MEMBERS;i++)
            if (!collab_file_manifests[i].used) {
                at=i;
                break;
            }
        if (at<0) return;
        memset(&collab_file_manifests[at],0,
            sizeof(collab_file_manifests[at]));
        collab_file_manifests[at].used=1;
        collab_file_manifests[at].id=member;
    } else if (collab_file_manifests[at].n==n && (!n ||
            !memcmp(collab_file_manifests[at].entries,entries,
                n*sizeof(*entries))))
        return;
    {
        CsManifestEntry *copy=NULL;
        if (n) {
            copy=malloc(n*sizeof(*copy));
            if (!copy) return;
            memcpy(copy,entries,n*sizeof(*copy));
        }
        free(collab_file_manifests[at].entries);
        collab_file_manifests[at].entries=copy;
        collab_file_manifests[at].n=n;
    }
    /* A fresh manifest supersedes old per-entry verdicts for the member;
       the pre-activation hook re-evaluates them against local files. */
    collab_samples_forget_member(member);
    log_console("Jam: samples: manifest from member-%u: %u %s",member,
        (unsigned)n,n==1?"entry":"entries");
}
int collab_samples_manifest_count(uint32_t member) {
    int i;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_file_manifests[i].used &&
            collab_file_manifests[i].id==member)
            return (int)collab_file_manifests[i].n;
    return -1;
}
int collab_samples_manifest(uint32_t member, CsManifestEntry *out,
    size_t cap) {
    int i;
    if (!out && cap) return -1;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_file_manifests[i].used &&
            collab_file_manifests[i].id==member) {
            if (cap<collab_file_manifests[i].n) return -1;
            if (collab_file_manifests[i].n)
                memcpy(out,collab_file_manifests[i].entries,
                    collab_file_manifests[i].n*sizeof(*out));
            return (int)collab_file_manifests[i].n;
        }
    return -1;
}
/* Seal and send one blob map (shared by publish and re-announce).
   Returns nonzero on send. */
static int collab_samples_send_blobs(const CsBlobEntry *entries,
    size_t n) {
    char *json=NULL, *b64=NULL;
    uint8_t *enc=NULL;
    size_t enclen=0;
    cJSON *req=NULL;
    int ok=0;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys ||
        !collab_have_roomkey)
        return 0;
    json=cs_blobmap_build(entries,n);
    if (!json) return 0;
    if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_MANIFEST,0,collab_self_pk,
            collab_self_sk,(const uint8_t *)json,strlen(json),&enc,
            &enclen)) {
        free(json);
        return 0;
    }
    free(json);
    b64=collab_b64enc(enc,enclen);
    sodium_memzero(enc,enclen);
    free(enc);
    if (!b64) return 0;
    req=cJSON_CreateObject();
    if (!req) {
        free(b64);
        return 0;
    }
    cJSON_AddStringToObject(req,"t","sealed_msg");
    cJSON_AddStringToObject(req,"enc",b64);
    free(b64);
    ok=collab_send_json(req);
    cJSON_Delete(req);
    if (!ok) log_console("Jam: blob map send failed");
    return ok;
}
int collab_samples_publish_blobs(const CsBlobEntry *entries, size_t n) {
    CsBlobEntry *copy=NULL;
    if (n>CS_BLOB_MAX_ENTRIES || (!entries && n)) return 0;
    if (n) {
        size_t i;
        copy=malloc(n*sizeof(*copy));
        if (!copy) return 0;
        for (i=0;i<n;i++) copy[i]=entries[i];
    }
    if (!collab_samples_send_blobs(entries,n)) {
        free(copy);
        return 0;
    }
    free(collab_own_blobmap);
    collab_own_blobmap=copy;
    collab_own_blobmap_n=n;
    collab_have_own_blobmap=1;
    return 1;
}
/* Store one member's blob map; repeats with identical bytes stay
   quiet, first arrivals and changes log the entry count. */
static void collab_samples_store_blobs(uint32_t member,
    const CsBlobEntry *entries, size_t n) {
    int i, at=-1;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_blob_maps[i].used &&
            collab_blob_maps[i].id==member)
            at=i;
    if (at<0) {
        for (i=0;i<COLLAB_MAX_MEMBERS;i++)
            if (!collab_blob_maps[i].used) {
                at=i;
                break;
            }
        if (at<0) return;
        memset(&collab_blob_maps[at],0,
            sizeof(collab_blob_maps[at]));
        collab_blob_maps[at].used=1;
        collab_blob_maps[at].id=member;
    } else if (collab_blob_maps[at].n==n && (!n ||
            !memcmp(collab_blob_maps[at].entries,entries,
                n*sizeof(*entries))))
        return;
    {
        CsBlobEntry *copy=NULL;
        if (n) {
            copy=malloc(n*sizeof(*copy));
            if (!copy) return;
            memcpy(copy,entries,n*sizeof(*copy));
        }
        free(collab_blob_maps[at].entries);
        collab_blob_maps[at].entries=copy;
        collab_blob_maps[at].n=n;
    }
    log_console("Jam: samples: blob map from member-%u: %u %s",member,
        (unsigned)n,n==1?"entry":"entries");
}
int collab_samples_blobmap_count(uint32_t member) {
    int i;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_blob_maps[i].used &&
            collab_blob_maps[i].id==member)
            return (int)collab_blob_maps[i].n;
    return -1;
}
int collab_samples_blobmap(uint32_t member, CsBlobEntry *out,
    size_t cap) {
    int i;
    if (!out && cap) return -1;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_blob_maps[i].used &&
            collab_blob_maps[i].id==member) {
            if (cap<collab_blob_maps[i].n) return -1;
            if (collab_blob_maps[i].n)
                memcpy(out,collab_blob_maps[i].entries,
                    collab_blob_maps[i].n*sizeof(*out));
            return (int)collab_blob_maps[i].n;
        }
    return -1;
}
/* Blob ids are director-minted URL-safe tokens; reject anything else
   before it reaches a URL (mirrors director_blob_id_ok). */
static int collab_blob_id_ok(const char *id) {
    size_t i, n;
    if (!id || !(n=strlen(id)) || n>=CS_BLOB_ID_MAX) return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)id[i];
        if (!(c>='0' && c<='9') && !(c>='a' && c<='z') &&
            !(c>='A' && c<='Z') && c!='_' && c!='-')
            return 0;
    }
    return 1;
}
/* Shared HTTP target and bearer header for the director blob endpoint
   (§11.2): ws(s)://host[:port] maps to http(s)://host[:port], the room
   rides in the query and the resume token is the bearer. Returns 1 and
   fills both buffers. */
static int collab_blob_http_target(const char *blob_id, char *http_url,
    size_t url_cap, char *auth, size_t auth_cap) {
    const char *rest;
    size_t hostlen;
    char *resume_b64=NULL;
    int insecure=0, w;
    char perr[256]="";
    if (!collab_blob_id_ok(blob_id) || !collab_joined_flag ||
        !collab_have_resume || !collab_have_roomkey || !collab_url[0] ||
        !collab_roomid[0])
        return 0;
    /* Same transport policy as the WS connect: ws(s):// only, with the
       loopback/plaintext rule enforced in one place. */
    if (!ctr_ws_policy_ok(collab_url,&insecure,perr,sizeof(perr)))
        return 0;
    if (!strncmp(collab_url,"ws://",5)) rest=collab_url+5;
    else if (!strncmp(collab_url,"wss://",6)) rest=collab_url+6;
    else return 0;
    hostlen=strcspn(rest,"/?#");
    if (!hostlen || hostlen>512) return 0;
    if (!strncmp(collab_url,"wss://",6))
        w=snprintf(http_url,url_cap,"https://%.*s/v1/blob/%s?room=%s",
            (int)hostlen,rest,blob_id,collab_roomid);
    else
        w=snprintf(http_url,url_cap,"http://%.*s/v1/blob/%s?room=%s",
            (int)hostlen,rest,blob_id,collab_roomid);
    if (w<0 || (size_t)w>=url_cap) return 0;
    resume_b64=collab_b64enc(collab_resume,sizeof(collab_resume));
    if (!resume_b64) return 0;
    w=snprintf(auth,auth_cap,"Authorization: Bearer %s",resume_b64);
    sodium_memzero(resume_b64,strlen(resume_b64));
    free(resume_b64);
    if (w<=0 || (size_t)w>=auth_cap) {
        sodium_memzero(auth,auth_cap);
        return 0;
    }
    return 1;
}
/* Common curl setup for blob HTTP: direct connection (ambient proxies
   must not see the bearer token or redirect the request), pinned TLS with
   the session's CA and client certificate. */
static void collab_blob_curl(CURL *h, const char *http_url) {
    curl_easy_setopt(h,CURLOPT_URL,http_url);
    curl_easy_setopt(h,CURLOPT_TIMEOUT,20L);
    curl_easy_setopt(h,CURLOPT_CONNECTTIMEOUT,8L);
    curl_easy_setopt(h,CURLOPT_HAPPY_EYEBALLS_TIMEOUT_MS,200L);
    curl_easy_setopt(h,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(h,CURLOPT_FOLLOWLOCATION,0L);
    curl_easy_setopt(h,CURLOPT_PROXY,"");
    if (!strncmp(http_url,"https://",8)) {
        curl_easy_setopt(h,CURLOPT_SSL_VERIFYPEER,1L);
        curl_easy_setopt(h,CURLOPT_SSL_VERIFYHOST,2L);
        if (collab_tls_ca[0])
            curl_easy_setopt(h,CURLOPT_CAINFO,collab_tls_ca);
        if (collab_tls_client_cert[0] && collab_tls_client_key[0]) {
            curl_easy_setopt(h,CURLOPT_SSLCERT,collab_tls_client_cert);
            curl_easy_setopt(h,CURLOPT_SSLKEY,collab_tls_client_key);
        }
    }
}
typedef struct {
    uint8_t *data;
    size_t len;
} CollabBlobBody;
static size_t collab_blob_discard(void *contents, size_t size, size_t nmemb,
    void *user) {
    (void)contents;
    (void)user;
    return size*nmemb;
}
static size_t collab_blob_write(void *contents, size_t size,
    size_t nmemb, void *userp) {
    size_t n;
    CollabBlobBody *b=userp;
    uint8_t *grown;
    if (!contents || !userp) return 0;
    if (nmemb!=0 && size>(size_t)-1/nmemb) return 0;
    n=size*nmemb;
    if (n>CS_BLOB_FILE_MAX || b->len>CS_BLOB_FILE_MAX-n) return 0;
    grown=realloc(b->data,b->len+n+1);
    if (!grown) return 0;
    b->data=grown;
    memcpy(b->data+b->len,contents,n);
    b->len+=n;
    b->data[b->len]=0;
    return n;
}
/* Blob ciphertext is nonce(24) ‖ AEAD(plaintext) with a room/id-bound AD
   and the room's content subkey 3 (§11.2). The director only stores it. */
#define COLLAB_BLOB_NONCE_BYTES 24
#define COLLAB_BLOB_TAG_BYTES 16
typedef struct {
    CURL *curl;
    struct curl_slist *headers;
    uint8_t ad[128], key[32];
    int adlen;
} CollabBlobHttp;

static void collab_blob_close(CollabBlobHttp *http) {
    if (http->curl) curl_easy_cleanup(http->curl);
    curl_slist_free_all(http->headers);
    sodium_memzero(http,sizeof(*http));
}

static int collab_blob_open(CollabBlobHttp *http, const char *id) {
    char url[1024], auth[192];
    if (!collab_blob_http_target(id,url,sizeof(url),auth,sizeof(auth)))
        return 0;
    http->adlen=snprintf((char *)http->ad,sizeof(http->ad),
        "tpc-blob-v1%c%s%c%s",0,collab_roomid,0,id);
    http->curl=curl_easy_init();
    http->headers=curl_slist_append(NULL,auth);
    sodium_memzero(auth,sizeof(auth));
    if (!http->curl || !http->headers || http->adlen<=0 ||
        (size_t)http->adlen>=sizeof(http->ad)) {
        collab_blob_close(http);
        return 0;
    }
    memcpy(http->key,collab_sub_blob,sizeof(http->key));
    collab_blob_curl(http->curl,url);
    curl_easy_setopt(http->curl,CURLOPT_HTTPHEADER,http->headers);
    return 1;
}

static int collab_blob_fetch(CollabBlobHttp *http,
    const uint8_t sha256[32], uint64_t size,
    uint8_t **data_out, size_t *len_out) {
    uint8_t digest[32];
    uint8_t *plain=NULL;
    unsigned long long plainlen=0;
    CURL *h=http->curl;
    CollabBlobBody body={0};
    CURLcode code;
    long status=0;
    if (data_out) *data_out=NULL;
    if (len_out) *len_out=0;
    if (!sha256 || !size || size>CS_BLOB_DATA_MAX || !data_out || !len_out)
        return 0;
    curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,collab_blob_write);
    curl_easy_setopt(h,CURLOPT_WRITEDATA,&body);
    code=curl_easy_perform(h);
    if (code==CURLE_OK)
        curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&status);
    if (code!=CURLE_OK || status!=200 || body.len<
            COLLAB_BLOB_NONCE_BYTES+COLLAB_BLOB_TAG_BYTES) {
        sodium_memzero(body.data,body.len);
        free(body.data);
        return 0;
    }
    {
        unsigned long long ctlen=(unsigned long long)(body.len-
            COLLAB_BLOB_NONCE_BYTES);
        plain=malloc((size_t)ctlen-COLLAB_BLOB_TAG_BYTES+1);
        if (!plain || crypto_aead_xchacha20poly1305_ietf_decrypt(plain,
                &plainlen,NULL,body.data+COLLAB_BLOB_NONCE_BYTES,ctlen,
                http->ad,(unsigned long long)http->adlen,body.data,http->key)) {
            sodium_memzero(body.data,body.len);
            free(body.data);
            free(plain);
            return 0;
        }
    }
    sodium_memzero(body.data,body.len);
    free(body.data);
    /* Verify before surfacing: exact size and SHA-256, else drop. */
    if (plainlen!=size) {
        sodium_memzero(plain,plainlen);
        free(plain);
        return 0;
    }
    crypto_hash_sha256(digest,plain,(size_t)plainlen);
    if (memcmp(digest,sha256,32)) {
        sodium_memzero(plain,plainlen);
        free(plain);
        return 0;
    }
    *data_out=plain;
    *len_out=(size_t)plainlen;
    return 1;
}
int collab_samples_fetch_blob(const char *id, const uint8_t sha256[32],
    uint64_t size, uint8_t **data_out, size_t *len_out) {
    CollabBlobHttp http={0};
    if (data_out) *data_out=NULL;
    if (len_out) *len_out=0;
    if (!sha256 || !size || size>CS_BLOB_DATA_MAX || !data_out || !len_out ||
        !collab_blob_open(&http,id)) return 0;
    int ok=collab_blob_fetch(&http,sha256,size,data_out,len_out);
    collab_blob_close(&http);
    return ok;
}

static void collab_blob_new_id(char id[CS_BLOB_ID_MAX]) {
    uint8_t raw[16];
    randombytes_buf(raw,sizeof(raw));
    id[0]='b';
    sodium_bin2hex(id+1,CS_BLOB_ID_MAX-1,raw,sizeof(raw));
}

static int collab_blob_upload(CollabBlobHttp *http, const uint8_t *data,
    size_t len, const uint8_t sha256[32]) {
    uint8_t actual[32], *sealed;
    unsigned long long sealedlen=0;
    size_t sealed_size;
    CURL *h=http->curl;
    CURLcode code;
    long status=0;
    int ok=0;
    crypto_hash_sha256(actual,data,len);
    if (memcmp(actual,sha256,32)) return 0;
    sealed_size=COLLAB_BLOB_NONCE_BYTES+len+COLLAB_BLOB_TAG_BYTES;
    sealed=malloc(sealed_size);
    if (!sealed) return 0;
    randombytes_buf(sealed,COLLAB_BLOB_NONCE_BYTES);
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            sealed+COLLAB_BLOB_NONCE_BYTES,&sealedlen,data,len,http->ad,
            (unsigned long long)http->adlen,NULL,sealed,http->key))
        goto done;
    curl_easy_setopt(h,CURLOPT_CUSTOMREQUEST,"PUT");
    curl_easy_setopt(h,CURLOPT_POSTFIELDS,sealed);
    curl_easy_setopt(h,CURLOPT_POSTFIELDSIZE,(long)(COLLAB_BLOB_NONCE_BYTES+
        sealedlen));
    curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,collab_blob_discard);
    code=curl_easy_perform(h);
    if (code==CURLE_OK)
        curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&status);
    ok=code==CURLE_OK && status==200;
done:
    sodium_memzero(sealed,sealed_size);
    free(sealed);
    return ok;
}

int collab_samples_upload_blob(const uint8_t *data, size_t len,
    const uint8_t sha256[32], char out_id[CS_BLOB_ID_MAX]) {
    CollabBlobHttp http={0};
    char id[CS_BLOB_ID_MAX];
    if (!out_id) return 0;
    out_id[0]=0;
    if (!data || !len || len>CS_BLOB_DATA_MAX || !sha256) return 0;
    collab_blob_new_id(id);
    if (!collab_blob_open(&http,id)) return 0;
    int ok=collab_blob_upload(&http,data,len,sha256);
    collab_blob_close(&http);
    if (ok) snprintf(out_id,CS_BLOB_ID_MAX,"%s",id);
    return ok;
}

typedef enum { SAMPLE_WEB, SAMPLE_DOWNLOAD, SAMPLE_UPLOAD, SAMPLE_CATALOG } CollabSampleOp;
typedef struct CollabSampleJob {
    struct CollabSampleJob *next;
    CollabSampleOp op;
    uint32_t owner;
    CsManifestEntry entry;
    char source[1400];
    char blob_id[CS_BLOB_ID_MAX];
    CollabBlobHttp http;
    uint8_t *data;
    size_t len;
    JsProgram *program;
    char *request;
    cJSON *calls, *catalogs;
    int remote;
    int ok;
    atomic_int done, cancelled;
} CollabSampleJob;

static CollabSampleJob *collab_sample_head, *collab_sample_tail;
static unsigned collab_sample_jobs;
static int collab_sample_running;
static int collab_sample_publish_dirty;
static pthread_t collab_sample_thread;

static void collab_sample_job_free(CollabSampleJob *job) {
    if (job->data) {
        sodium_memzero(job->data,job->len);
        free(job->data);
    }
    collab_blob_close(&job->http);
    javascript_free(job->program);
    free(job->request);
    cJSON_Delete(job->calls);
    cJSON_Delete(job->catalogs);
    free(job);
}

static void collab_samples_jobs_reset(void) {
    CollabSampleJob *job=collab_sample_running?collab_sample_head->next:
        collab_sample_head;
    while (job) {
        CollabSampleJob *next=job->next;
        collab_sample_job_free(job);
        job=next;
    }
    if (collab_sample_running) {
        atomic_store(&collab_sample_head->cancelled,1);
        collab_sample_head->next=NULL;
        collab_sample_tail=collab_sample_head;
    } else {
        collab_sample_head=collab_sample_tail=NULL;
    }
    collab_sample_jobs=collab_sample_running?1:0;
    collab_uploaded_blobs_n=0;
    collab_sample_publish_dirty=0;
}

static void collab_samples_cancel_upload(const char *name) {
    for (CollabSampleJob *job=collab_sample_head;job;job=job->next)
        if (job->op==SAMPLE_UPLOAD && !strcmp(job->entry.name,name))
            atomic_store(&job->cancelled,1);
}

static int collab_sample_queue(CollabSampleOp op, uint32_t owner,
    const CsManifestEntry *entry, const char *source) {
    for (CollabSampleJob *job=collab_sample_head;job;job=job->next) {
        if (!atomic_load(&job->cancelled) && job->op==op && job->owner==owner &&
            job->entry.idx==entry->idx && !strcmp(job->entry.name,entry->name) &&
            !memcmp(job->entry.sha256,entry->sha256,sizeof(entry->sha256)) &&
            (op==SAMPLE_UPLOAD || !strcmp(job->source,source))) return 1;
    }
    if (collab_sample_jobs>=CS_MANIFEST_MAX_ENTRIES) return 0;
    CollabSampleJob *job=calloc(1,sizeof(*job));
    if (!job) return 0;
    atomic_init(&job->done,0);
    atomic_init(&job->cancelled,0);
    job->op=op;
    job->owner=owner;
    job->entry=*entry;
    snprintf(job->source,sizeof(job->source),"%s",source);
    if (collab_sample_tail) collab_sample_tail->next=job;
    else collab_sample_head=job;
    collab_sample_tail=job;
    collab_sample_jobs++;
    return 1;
}

static int collab_samples_queue_upload(const char *name, const char *path,
    const uint8_t digest[32]) {
    CsManifestEntry entry={0};
    snprintf(entry.name,sizeof(entry.name),"%s",name);
    memcpy(entry.sha256,digest,sizeof(entry.sha256));
    return collab_sample_queue(SAMPLE_UPLOAD,0,&entry,path);
}

/* Catalog resolution uses the newest stage. Identical requests can finish
   for that stage without repeating a fetch already in progress. */
static void collab_samples_queue_catalogs(JsProgram *program, char *request) {
    int remote=collab_remote_code();
    CollabSampleJob *previous=NULL, *job=collab_sample_head;
    while (job) {
        CollabSampleJob *next=job->next;
        if (job->op!=SAMPLE_CATALOG) {
            previous=job;
        } else if (request && !atomic_load(&job->cancelled) &&
            remote==job->remote && !strcmp(request,job->request)) {
            javascript_free(job->program);
            job->program=program;
            free(request);
            return;
        } else if (!previous && collab_sample_running) {
            atomic_store(&job->cancelled,1);
            previous=job;
        } else {
            if (previous) previous->next=next;
            else collab_sample_head=next;
            if (collab_sample_tail==job) collab_sample_tail=previous;
            collab_sample_jobs--;
            collab_sample_job_free(job);
        }
        job=next;
    }
    if (!request) return;
    job=calloc(1,sizeof(*job));
    if (!job) {
        javascript_free(program);
        free(request);
        return;
    }
    atomic_init(&job->done,0);
    atomic_init(&job->cancelled,0);
    job->op=SAMPLE_CATALOG;
    job->program=program;
    job->request=request;
    job->remote=remote;
    if (collab_sample_running) {
        job->next=collab_sample_head->next;
        collab_sample_head->next=job;
    } else {
        job->next=collab_sample_head;
        collab_sample_head=job;
    }
    if (!job->next) collab_sample_tail=job;
    collab_sample_jobs++;
}

static int collab_sample_progress(void *opaque, curl_off_t dtotal,
    curl_off_t dnow, curl_off_t utotal, curl_off_t unow) {
    CollabSampleJob *job=opaque;
    (void)dtotal; (void)dnow; (void)utotal; (void)unow;
    return atomic_load(&job->cancelled);
}

static void *collab_sample_worker(void *arg) {
    CollabSampleJob *job=arg;
    uint8_t *data=NULL;
    size_t len=0;
    if (atomic_load(&job->cancelled)) goto done;
    switch (job->op) {
    case SAMPLE_CATALOG:
        job->calls=cJSON_Parse(job->request);
        job->catalogs=websamp_resolve_catalogs(job->calls,&job->cancelled);
        break;
    case SAMPLE_WEB:
        job->ok=websamp_prefetch(job->source);
        break;
    case SAMPLE_DOWNLOAD:
        job->ok=collab_blob_fetch(&job->http,job->entry.sha256,
            job->entry.size,&job->data,&job->len);
        break;
    case SAMPLE_UPLOAD:
        if (collab_samples_read_file(job->source,&data,&len)) {
            job->ok=collab_blob_upload(&job->http,data,len,job->entry.sha256);
            sodium_memzero(data,len);
            free(data);
        }
        break;
    }
done:
    collab_blob_close(&job->http);
    atomic_store(&job->done,1);
    return NULL;
}

static void collab_samples_jobs_cleanup(void) {
    collab_samples_jobs_reset();
    if (collab_sample_running) {
        pthread_join(collab_sample_thread,NULL);
        collab_sample_running=0;
        collab_samples_jobs_reset();
    }
}
/* Per-entry sample mismatches (§11.3, TODO M5 acceptance): helpers over
   the store declared with the other session state above. A fresh
   manifest from the member clears its stale verdicts, and a later
   matching check clears that entry. */
static void collab_samples_forget_member(uint32_t member) {
    int i;
    for (i=0;i<COLLAB_SAMPLE_MISMATCH_MAX;i++)
        if (collab_sample_mismatches[i].used &&
            collab_sample_mismatches[i].member==member)
            memset(&collab_sample_mismatches[i],0,
                sizeof(collab_sample_mismatches[i]));
    for (i=0;i<COLLAB_SAMPLE_MISSING_MAX;i++)
        if (collab_sample_missing[i].used &&
            collab_sample_missing[i].member==member)
            memset(&collab_sample_missing[i],0,
                sizeof(collab_sample_missing[i]));
}
/* Record one mismatch; duplicates stay quiet, overflow drops (the
   aggregate counter still advances). */
static void collab_samples_note_entry_mismatch(uint32_t member,
    const char *name, int idx) {
    int i, free_at=-1;
    if (!name) return;
    for (i=0;i<COLLAB_SAMPLE_MISMATCH_MAX;i++) {
        if (collab_sample_mismatches[i].used &&
            collab_sample_mismatches[i].member==member &&
            collab_sample_mismatches[i].idx==idx &&
            !strcmp(collab_sample_mismatches[i].name,name))
            return;
        if (!collab_sample_mismatches[i].used && free_at<0) free_at=i;
    }
    if (free_at<0) return;
    memset(&collab_sample_mismatches[free_at],0,
        sizeof(collab_sample_mismatches[free_at]));
    collab_sample_mismatches[free_at].used=1;
    collab_sample_mismatches[free_at].member=member;
    snprintf(collab_sample_mismatches[free_at].name,
        sizeof(collab_sample_mismatches[free_at].name),"%s",name);
    collab_sample_mismatches[free_at].idx=idx;
}
static void collab_samples_clear_entry_mismatch(uint32_t member,
    const char *name, int idx) {
    int i;
    if (!name) return;
    for (i=0;i<COLLAB_SAMPLE_MISMATCH_MAX;i++)
        if (collab_sample_mismatches[i].used &&
            collab_sample_mismatches[i].member==member &&
            collab_sample_mismatches[i].idx==idx &&
            !strcmp(collab_sample_mismatches[i].name,name))
            memset(&collab_sample_mismatches[i],0,
                sizeof(collab_sample_mismatches[i]));
}
int collab_samples_entry_mismatch_count(void) {
    int i, n=0;
    for (i=0;i<COLLAB_SAMPLE_MISMATCH_MAX;i++)
        if (collab_sample_mismatches[i].used) n++;
    return n;
}
/* Record one unresolved (member,name,idx); duplicates stay quiet. */
static void collab_samples_note_missing(uint32_t member,
    const char *name, int idx) {
    int i, free_at=-1;
    if (!name) return;
    for (i=0;i<COLLAB_SAMPLE_MISSING_MAX;i++) {
        if (collab_sample_missing[i].used &&
            collab_sample_missing[i].member==member &&
            collab_sample_missing[i].idx==idx &&
            !strncmp(collab_sample_missing[i].name,name,
                CS_MANIFEST_NAME_MAX))
            return;
        if (!collab_sample_missing[i].used && free_at<0) free_at=i;
    }
    if (free_at<0) return;
    memset(&collab_sample_missing[free_at],0,
        sizeof(collab_sample_missing[free_at]));
    collab_sample_missing[free_at].used=1;
    collab_sample_missing[free_at].member=member;
    (void)snprintf(collab_sample_missing[free_at].name,
        sizeof(collab_sample_missing[free_at].name),"%s",name);
    collab_sample_missing[free_at].idx=idx;
}
static void collab_samples_clear_missing(uint32_t member,
    const char *name, int idx) {
    int i;
    if (!name) return;
    for (i=0;i<COLLAB_SAMPLE_MISSING_MAX;i++)
        if (collab_sample_missing[i].used &&
            collab_sample_missing[i].member==member &&
            collab_sample_missing[i].idx==idx &&
            !strncmp(collab_sample_missing[i].name,name,
                CS_MANIFEST_NAME_MAX))
            memset(&collab_sample_missing[i],0,
                sizeof(collab_sample_missing[i]));
}
int collab_samples_missing_count(void) {
    int i, n=0;
    for (i=0;i<COLLAB_SAMPLE_MISSING_MAX;i++)
        if (collab_sample_missing[i].used) n++;
    return n;
}
int collab_samples_missing(uint32_t *members, char names[][64],
    int *idxs, int cap) {
    int i, n=0;
    if ((!members && !names && !idxs) || cap<=0) return 0;
    for (i=0;i<COLLAB_SAMPLE_MISSING_MAX && n<cap;i++) {
        if (!collab_sample_missing[i].used) continue;
        if (members) members[n]=collab_sample_missing[i].member;
        if (names)
            (void)snprintf(names[n],64,"%s",
                collab_sample_missing[i].name);
        if (idxs) idxs[n]=collab_sample_missing[i].idx;
        n++;
    }
    return n;
}
int collab_samples_entry_mismatches(uint32_t *members, char names[][64],
    int *idxs, int cap) {
    int i, n=0;
    if ((!members && !names && !idxs) || cap<=0) return 0;
    for (i=0;i<COLLAB_SAMPLE_MISMATCH_MAX && n<cap;i++) {
        if (!collab_sample_mismatches[i].used) continue;
        if (members) members[n]=collab_sample_mismatches[i].member;
        if (names)
            snprintf(names[n],64,"%s",
                collab_sample_mismatches[i].name);
        if (idxs) idxs[n]=collab_sample_mismatches[i].idx;
        n++;
    }
    return n;
}
/* 1 when any bank-set or per-entry sample verdict currently warns. */
int collab_samples_any_mismatch(void) {
    int i;
    for (i=0;i<COLLAB_MAX_MEMBERS;i++)
        if (collab_bank_digests[i].used &&
            collab_bank_digests[i].mismatch)
            return 1;
    if (collab_samples_entry_mismatch_count()>0 ||
        collab_samples_missing_count()>0)
        return 1;
    return 0;
}
/* Look up the blob id a member published for sha256. Uses the bounded
   per-member store; no digest or blob id is ever logged. */
static int collab_samples_blob_for(uint32_t member,
    const uint8_t sha256[32], char out[CS_BLOB_ID_MAX]) {
    CsBlobEntry *entries;
    int n, at, found=0;
    if (!out || !sha256) return 0;
    entries=malloc(sizeof(*entries)*CS_BLOB_MAX_ENTRIES);
    if (!entries) return 0;
    n=collab_samples_blobmap(member,entries,CS_BLOB_MAX_ENTRIES);
    if (n>=0) {
        at=cs_blobmap_find(entries,(size_t)n,sha256);
        if (at>=0) {
            (void)snprintf(out,CS_BLOB_ID_MAX,"%s",entries[at].blob);
            found=1;
        }
    }
    free(entries);
    return found;
}
/* Pre-activation prefetch (§11.3) trace counters: entries checked,
   downloads that succeeded, hash/size mismatches seen. */
static int collab_prefetch_checked=0;
static int collab_prefetch_fetched=0;
static int collab_prefetch_mismatch=0;
void collab_samples_prefetch_stats(int *checked, int *fetched,
    int *mismatch) {
    if (checked) *checked=collab_prefetch_checked;
    if (fetched) *fetched=collab_prefetch_fetched;
    if (mismatch) *mismatch=collab_prefetch_mismatch;
}
static int collab_sample_queue_download(uint32_t owner, const CsManifestEntry *en) {
    char blob_id[CS_BLOB_ID_MAX];
    if (!collab_samples_blob_for(owner,en->sha256,blob_id)) return 0;
    if (!collab_consent_current(COLLAB_CAP_SHARED_SOUND,en->name)) {
        collab_consent_request(COLLAB_CAP_SHARED_SOUND,en->name);
        return 0;
    }
    return collab_sample_queue(SAMPLE_DOWNLOAD,owner,en,blob_id);
}

/* Check local files and queue missing media after staging the eval. */
static void collab_samples_prefetch_hook(void) {
    int s, e;
    uint8_t seen[COLLAB_MAX_MEMBERS]={0};
    for (s=0;s<collab_room_n;s++) {
        uint32_t owner;
        int mi, m;
        if (!collab_room[s].remote) continue;
        owner=collab_room[s].owner;
        if (owner==UINT32_MAX) continue;
        mi=-1;
        for (m=0;m<COLLAB_MAX_MEMBERS;m++)
            if (collab_file_manifests[m].used &&
                collab_file_manifests[m].id==owner) {
                mi=m;
                break;
            }
        if (mi<0 || seen[mi]) continue;
        seen[mi]=1;
        for (e=0;e<(int)collab_file_manifests[mi].n;e++) {
            const CsManifestEntry *en=&collab_file_manifests[mi].entries[e];
            char path[1400];
            uint8_t digest[32];
            uint64_t size=0;
            collab_prefetch_checked++;
            /* A local hit is authoritative; verify it against the
               manifest, clear the missing verdict on success. */
            if (websamp_cached_path(en->url,path,sizeof(path)) ||
                (!strncmp(en->url,"user://",7) &&
                 user_sounds_slot_file(en->name,en->idx,path,sizeof(path))==1)) {
                if (!cs_manifest_hash_file(path,digest,&size) ||
                    size!=en->size || memcmp(digest,en->sha256,32)) {
                    collab_prefetch_mismatch++;
                    collab_samples_note_entry_mismatch(owner,en->name,
                        en->idx);
                    log_console("Jam: samples: mismatch %s:%d "
                        "(local file differs from manifest)",en->name,
                        en->idx);
                } else {
                    collab_samples_clear_entry_mismatch(owner,en->name,
                        en->idx);
                    collab_samples_clear_missing(owner,en->name,en->idx);
                }
                continue;
            }
            collab_samples_note_missing(owner,en->name,en->idx);
            if (!(websamp_fetch_permitted(en->url) &&
                  collab_sample_queue(SAMPLE_WEB,owner,en,en->url)) &&
                !collab_sample_queue_download(owner,en))
                log_console("Jam: samples: missing %s:%d (still lazy-loads)",
                    en->name,en->idx);
        }
    }
}
static int collab_sample_entry_current(const CollabSampleJob *job) {
    for (int i=0;i<COLLAB_MAX_MEMBERS;i++) {
        if (!collab_file_manifests[i].used ||
            collab_file_manifests[i].id!=job->owner) continue;
        for (size_t j=0;j<collab_file_manifests[i].n;j++) {
            const CsManifestEntry *en=&collab_file_manifests[i].entries[j];
            if (en->idx==job->entry.idx && en->size==job->entry.size &&
                !strcmp(en->name,job->entry.name) &&
                !strcmp(en->url,job->entry.url) &&
                !memcmp(en->sha256,job->entry.sha256,sizeof(en->sha256)))
                return 1;
        }
    }
    return 0;
}

static void collab_sample_complete(CollabSampleJob *job) {
    const CsManifestEntry *en=&job->entry;
    if (job->op==SAMPLE_CATALOG) {
        if (job->catalogs && track_apply_sample_catalogs(job->program,
                job->calls,job->catalogs))
            collab_samples_publish_loaded(0);
        return;
    }
    if (job->op==SAMPLE_UPLOAD) {
        if (job->ok && collab_uploaded_blobs_n<CS_BLOB_MAX_ENTRIES) {
            CsBlobEntry *blob=&collab_uploaded_blobs[collab_uploaded_blobs_n++];
            memcpy(blob->sha256,en->sha256,sizeof(blob->sha256));
            snprintf(blob->blob,sizeof(blob->blob),"%s",job->blob_id);
            collab_sample_publish_dirty=1;
        } else if (!job->ok) {
            log_console("Jam: samples: shared sound upload failed");
        }
        return;
    }
    if (!collab_sample_entry_current(job)) return;
    if (job->op==SAMPLE_WEB) {
        char path[512];
        uint8_t digest[32];
        uint64_t size;
        if (!job->ok || !websamp_cached_path(en->url,path,sizeof(path))) {
            (void)collab_sample_queue_download(job->owner,en);
            return;
        }
        collab_prefetch_fetched++;
        if (!cs_manifest_hash_file(path,digest,&size) || size!=en->size ||
            memcmp(digest,en->sha256,sizeof(digest))) {
            collab_prefetch_mismatch++;
            collab_samples_note_entry_mismatch(job->owner,en->name,en->idx);
            log_console("Jam: samples: mismatch %s:%d (download differs from manifest)",
                en->name,en->idx);
            return;
        }
    } else {
        const char *dot=strrchr(en->url,'.');
        const char *ext=dot?dot+1:"wav";
        if (strlen(ext)>6 || ext[strspn(ext,"abcdefghijklmnopqrstuvwxyz0123456789")])
            ext="wav";
        if (!job->ok || !collab_consent_current(COLLAB_CAP_SHARED_SOUND,en->name) ||
            user_sounds_import_bytes(en->name,en->idx,ext,job->data,job->len,
                en->sha256)!=1) return;
        collab_prefetch_fetched++;
        log_console("Jam: samples: imported %s:%d",en->name,en->idx);
    }
    collab_samples_clear_missing(job->owner,en->name,en->idx);
    collab_samples_clear_entry_mismatch(job->owner,en->name,en->idx);
}

static void collab_samples_jobs_pump(void) {
    static int cleanup_registered;
    CollabSampleJob *job=collab_sample_head;
    if (!job) return;
    if (collab_sample_running) {
        if (!atomic_load(&job->done)) return;
        pthread_join(collab_sample_thread,NULL);
        collab_sample_running=0;
    } else if (!atomic_load(&job->cancelled) &&
        (job->op==SAMPLE_CATALOG ||
         (job->op==SAMPLE_UPLOAD?collab_sample_shared(job->entry.name):
          collab_sample_entry_current(job)))) {
        if (!cleanup_registered)
            cleanup_registered=atexit(collab_samples_jobs_cleanup)==0;
        if (job->op==SAMPLE_UPLOAD) collab_blob_new_id(job->blob_id);
        if (job->op==SAMPLE_DOWNLOAD)
            snprintf(job->blob_id,sizeof(job->blob_id),"%.*s",
                (int)sizeof(job->blob_id)-1,job->source);
        if ((job->op==SAMPLE_UPLOAD ||
              (job->op==SAMPLE_DOWNLOAD &&
               collab_consent_current(COLLAB_CAP_SHARED_SOUND,job->entry.name))) &&
            collab_blob_open(&job->http,job->blob_id)) {
            curl_easy_setopt(job->http.curl,CURLOPT_NOPROGRESS,0L);
            curl_easy_setopt(job->http.curl,CURLOPT_XFERINFOFUNCTION,collab_sample_progress);
            curl_easy_setopt(job->http.curl,CURLOPT_XFERINFODATA,job);
        }
        if (cleanup_registered &&
            (job->op==SAMPLE_CATALOG || job->op==SAMPLE_WEB || job->http.curl) &&
            pthread_create(&collab_sample_thread,NULL,collab_sample_worker,job)==0) {
            collab_sample_running=1;
            return;
        }
    }
    collab_sample_head=job->next;
    if (!collab_sample_head) collab_sample_tail=NULL;
    collab_sample_jobs--;
    if (!atomic_load(&job->cancelled)) collab_sample_complete(job);
    collab_sample_job_free(job);
    if (collab_sample_publish_dirty) {
        for (CollabSampleJob *next=collab_sample_head;next;next=next->next)
            if (next->op==SAMPLE_UPLOAD && !atomic_load(&next->cancelled)) return;
        collab_sample_publish_dirty=0;
        collab_samples_publish_loaded(0);
    }
}

static int collab_handle_sealed_msg(const cJSON *obj) {
    const cJSON *from=cJSON_GetObjectItemCaseSensitive(obj,"from");
    const cJSON *enc=cJSON_GetObjectItemCaseSensitive(obj,"enc");
    uint32_t author=0;
    int at=-1;
    uint8_t *raw=NULL, *plain=NULL;
    size_t rawlen=0, plainlen=0, b64len;
    const uint8_t *author_pk;
    cJSON *inner=NULL;
    const cJSON *v, *banks;
    uint8_t digest[32];
    size_t k;
    if (!collab_joined_flag || collab_lobby_mode || !collab_have_roomkey ||
        !cJSON_IsNumber(from) || from->valuedouble<1 ||
        from->valuedouble>4294967295.0 ||
        floor(from->valuedouble)!=from->valuedouble ||
        !cJSON_IsString(enc) || !enc->valuestring)
        return 1;
    author=(uint32_t)from->valuedouble;
    at=collab_member_find(author);
    if (at<0 || !collab_members[at].verified || collab_members[at].left)
        return 1;
    author_pk=collab_members[at].pk;
    b64len=strlen(enc->valuestring);
    if (!b64len || b64len>2*CP_BIN_PAYLOAD_MAX) return 1;
    raw=malloc(b64len*3/4+4);
    if (!raw) return 1;
    if (!cp_b64_decode(enc->valuestring,raw,b64len*3/4+4,&rawlen)) {
        free(raw);
        return 1;
    }
    if (ccr_open_ctrl_typed(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_MANIFEST,0,author_pk,raw,
            rawlen,&plain,&plainlen,NULL,NULL,NULL)!=1) {
        free(raw);
        free(plain);
        return 1;
    }
    free(raw);
    inner=cp_parse_object((const char *)plain,plainlen);
    if (!inner) {
        sodium_memzero(plain,plainlen);
        free(plain);
        return 1;
    }
    v=cJSON_GetObjectItemCaseSensitive(inner,"v");
    banks=cJSON_GetObjectItemCaseSensitive(inner,"banks");
    if (cJSON_IsString(banks)) {
        if (!cJSON_IsNumber(v) || v->valuedouble!=1.0 ||
            !banks->valuestring ||
            strlen(banks->valuestring)!=64) {
            cJSON_Delete(inner);
            sodium_memzero(plain,plainlen);
            free(plain);
            return 1;
        }
        for (k=0;k<32;k++) {
            int hi, lo;
            char a=banks->valuestring[2*k], b=banks->valuestring[2*k+1];
            hi=(a>='0' && a<='9')?a-'0':(a>='a' && a<='f')?a-'a'+10:
                (a>='A' && a<='F')?a-'A'+10:-1;
            lo=(b>='0' && b<='9')?b-'0':(b>='a' && b<='f')?b-'a'+10:
                (b>='A' && b<='F')?b-'A'+10:-1;
            if (hi<0 || lo<0) {
                cJSON_Delete(inner);
                sodium_memzero(plain,plainlen);
                free(plain);
                return 1;
            }
            digest[k]=(uint8_t)((hi<<4)|lo);
        }
        cJSON_Delete(inner);
        sodium_memzero(plain,plainlen);
        free(plain);
        collab_samples_note(author,digest);
        return 1;
    }
    {
        const cJSON *blobs=cJSON_GetObjectItemCaseSensitive(inner,
            "blobs");
        if (cJSON_IsArray(blobs)) {
            CsBlobEntry *parsed=NULL;
            int n;
            cJSON_Delete(inner);
            if (!cJSON_IsNumber(v) || v->valuedouble!=1.0) {
                sodium_memzero(plain,plainlen);
                free(plain);
                return 1;
            }
            parsed=malloc(sizeof(*parsed)*CS_BLOB_MAX_ENTRIES);
            if (!parsed) {
                sodium_memzero(plain,plainlen);
                free(plain);
                return 1;
            }
            n=cs_blobmap_parse((const char *)plain,plainlen,parsed,
                CS_BLOB_MAX_ENTRIES);
            sodium_memzero(plain,plainlen);
            free(plain);
            if (n<0) {
                free(parsed);
                return 1;
            }
            collab_samples_store_blobs(author,parsed,(size_t)n);
            free(parsed);
            return 1;
        }
    }
    {
        const cJSON *entries=cJSON_GetObjectItemCaseSensitive(inner,
            "entries");
        CsManifestEntry *parsed=NULL;
        int n;
        cJSON_Delete(inner);
        if (!cJSON_IsNumber(v) || v->valuedouble!=1.0 ||
            !cJSON_IsArray(entries)) {
            sodium_memzero(plain,plainlen);
            free(plain);
            return 1;
        }
        parsed=malloc(sizeof(*parsed)*CS_MANIFEST_MAX_ENTRIES);
        if (!parsed) {
            sodium_memzero(plain,plainlen);
            free(plain);
            return 1;
        }
        n=cs_manifest_parse((const char *)plain,plainlen,parsed,
            CS_MANIFEST_MAX_ENTRIES);
        sodium_memzero(plain,plainlen);
        free(plain);
        if (n<0) {
            free(parsed);
            return 1;
        }
        collab_samples_store(author,parsed,(size_t)n);
        free(parsed);
        return 1;
    }
}
/* Test-only room-now override for the acceptance window
   (TOMPOUCE_COLLAB_TEST_EVAL_NOW, room cycles). Production never sets it. */
static int collab_eval_test_now(double *now) {
    const char *value=getenv("TOMPOUCE_COLLAB_TEST_EVAL_NOW");
    char *end=NULL;
    double parsed;
    if (!value || !*value || !now) return 0;
    parsed=strtod(value,&end);
    if (end==value || *end || !isfinite(parsed)) return 0;
    *now=parsed;
    return 1;
}
/* §8.7 live-eval acceptance. Replay paths (last_eval in joined, stored-log
   catch-up and reconnect) call collab_room_apply directly and never reach
   this check. */
static int collab_eval_accept(double at_cycle) {
    double room_now, cps, q, lead_ms;
    uint64_t qnum=0;
    unsigned qden=1;
    if (!isfinite(at_cycle) || at_cycle<0) return 0;
    if (!collab_eval_test_now(&room_now)) {
        if (!collab_room_cycle_now(&room_now) || !isfinite(room_now))
            return 1; /* no fit yet: the director still owns the instant */
    }
    cps=collab_room_cps_now();
    if (!(cps>0) || !isfinite(cps)) return 1;
    if (!collab_room_quantum(&qnum,&qden) || !qden) { qnum=0; qden=1; }
    if (!qnum) { qnum=1; qden=8; }
    q=(double)qnum/qden;
    lead_ms=collab_clock_max_delay_ms();
    if (!(lead_ms>=0)) lead_ms=0.0;
    lead_ms+=350.0;
    if (lead_ms<250.0) lead_ms=250.0;
    if (lead_ms>1000.0) lead_ms=1000.0;
    return cp_eval_window_ok(at_cycle,room_now,cps,lead_ms,q);
}
static int collab_handle_eval(cJSON *obj) {
    const void *vo=obj;
    uint32_t slot32=0, author32=0;
    uint64_t seq=0, num=0;
    unsigned den=1;
    double at_cycle;
    const char *enc=NULL;
    int slot;
    uint8_t *raw=NULL, *plain=NULL;
    size_t rawlen=0, plainlen=0, b64len;
    char *body=NULL;
    int body_slot=-1;
    uint64_t body_seq=0;
    int applied=0;
    if (!collab_joined_flag || !collab_synced_flag ||
        (!collab_lobby_mode && !collab_have_roomkey)) return 1;
    if (!cp_get_u32(vo,"slot",&slot32) || slot32>=CP_SLOTS_MAX) return 1;
    if (!cp_get_u32(vo,"author",&author32)) return 1;
    {
        const cJSON *seq_item=cJSON_GetObjectItemCaseSensitive(obj,
            "eval_seq");
        if (!cJSON_IsNumber(seq_item) || !(seq_item->valuedouble>=0) ||
            seq_item->valuedouble>=9007199254740992.0 ||
            seq_item->valuedouble!=(double)(uint64_t)seq_item->valuedouble)
            return 1;
        seq=(uint64_t)seq_item->valuedouble;
    }
    if (!cp_get_cycle(vo,"at_cycle",&num,&den)) return 1;
    at_cycle=(double)num/(double)den;
    if (!isfinite(at_cycle) || at_cycle<0) return 1;
    if (!cp_get_string(vo,"enc",&enc,2*CP_COMPOSITE_MAX) || !enc) return 1;
    slot=(int)slot32;
    {
        int at=collab_member_find(author32);
        uint8_t *author_pk;
        int rc;
        if (at<0) {
            /* Unknown author: not in the verified member set. */
            return 1;
        }
        /* Ghost members (no chain to the pinned root) may stay listed
           but their evals never apply. */
        if (!collab_members[at].verified) return 1;
        /* Announced-ACL re-check (§13.5): drop writes the director should
           never have relayed (see collab_author_may_write). */
        if (!collab_author_may_write(author32,slot)) return 1;
        author_pk=collab_members[at].pk;
        b64len=strlen(enc);
        raw=malloc(b64len*3/4+4);
        if (!raw) return 1;
        if (!cp_b64_decode(enc,raw,b64len*3/4+4,&rawlen)) {
            free(raw);
            return 1;
        }
        if (collab_lobby_mode) {
            /* Public lobby: enc is base64 of the raw eval JSON (see
               collab_eval_send). The sender was verified as a joined
               member with slot rights above; there is no key to open
               with, by lobby design. */
            plain=raw;
            plainlen=rawlen;
            raw=NULL;
        } else if ((rc=ccr_open_ctrl_typed(collab_sub_ctrl,collab_roomid,
                collab_key_epoch_value,CCR_CTRL_EVAL,(uint16_t)slot,
                author_pk,raw,rawlen,&plain,&plainlen,NULL,NULL,NULL))!=1) {
            /* Stale epoch, forgery or undecryptable: drop and count it.
               Ten failures from one member in a minute warn (M-later). */
            free(raw);
            free(plain);
            return 1;
        } else {
            free(raw);
        }
    }
    if (!ccr_eval_parse((const char *)plain,plainlen,&body_slot,&body_seq,
            &body) ||
        body_slot!=slot) {
        sodium_memzero(plain,plainlen);
        free(plain);
        free(body);
        return 1;
    }
    sodium_memzero(plain,plainlen);
    free(plain);
    {
        int at=collab_member_find(author32);
        uint64_t *seen=collab_eval_watermark(collab_members[at].pk,slot,1);
        if (!seen || body_seq<=*seen) {
            free(body);
            return 1;
        }
        *seen=body_seq;
    }
    if (!collab_eval_accept(at_cycle)) {
        log_console("Jam: eval #%llu from member %u outside the activation "
            "window",(unsigned long long)seq,author32);
        free(body);
        return 1;
    }
    applied=collab_apply_eval_text(author32,slot,seq,at_cycle,body);
    free(body);
    if (applied) collab_send_ack(seq);
    return 1;
}
/* Slider activation (§9.4): the same lead as an eval, quantized to the room
   quantum or 1/8 cycle while live. The signed pair is exact on every client. */
static int collab_slider_target(uint64_t *num, unsigned *den) {
    double room_now=0.0, cps, lead_ms, target, q, d;
    uint64_t qnum=0;
    unsigned qden=1;
    if (!collab_room_cycle_now(&room_now) || !isfinite(room_now)) return 0;
    cps=collab_room_cps_now();
    if (!(cps>0) || !isfinite(cps)) return 0;
    lead_ms=collab_clock_max_delay_ms();
    if (!(lead_ms>=0)) lead_ms=0.0;
    lead_ms+=350.0;
    if (lead_ms<250.0) lead_ms=250.0;
    if (lead_ms>1000.0) lead_ms=1000.0;
    if (!collab_room_quantum(&qnum,&qden) || !qden) { qnum=0; qden=1; }
    q=qnum==0?0.125:(double)qnum/(double)qden;
    if (!(q>0) || !isfinite(q)) return 0;
    target=ceil((room_now+lead_ms/1000.0*cps)/q-1e-9)*q;
    if (!isfinite(target) || target<0) return 0;
    d=qnum==0?8.0:(double)qden;
    if (!(d==1 || d==2 || d==4 || d==8 || d==16 || d==32 || d==64)) return 0;
    if (target*d>=9007199254740992.0) return 0;
    *num=(uint64_t)(target*d);
    *den=(unsigned)d;
    return 1;
}
/* Reject slider instants a room could not have signed from this clock: a
   stale replay, a far-future cycle, or an off-grid value. */
static int collab_slider_accept(uint64_t num, unsigned den, double *room_now) {
    double at_cycle=(double)num/den, cps, q, lead_ms;
    uint64_t qnum=0;
    unsigned qden=1;
    if (!collab_room_cycle_now(room_now) || !isfinite(*room_now)) return 0;
    cps=collab_room_cps_now();
    if (!(cps>0) || !isfinite(cps)) return 0;
    if (!collab_room_quantum(&qnum,&qden) || !qden) { qnum=0; qden=1; }
    if (!qnum) { qnum=1; qden=8; }
    if ((num*qden)%(qnum*den)!=0) return 0;
    q=(double)qnum/qden;
    lead_ms=collab_clock_max_delay_ms();
    if (!(lead_ms>=0)) lead_ms=0.0;
    lead_ms+=350.0;
    if (lead_ms<250.0) lead_ms=250.0;
    if (lead_ms>1000.0) lead_ms=1000.0;
    if (at_cycle<*room_now-0.5) return 0;
    if (at_cycle>*room_now+(lead_ms/1000.0+2.0)*cps+q) return 0;
    return 1;
}

static int collab_slider_writable(uint32_t author, int slot) {
    int member=collab_member_find(author), at=collab_room_find(slot);
    if (member<0 || collab_members[member].left ||
        !collab_author_may_write(author,slot)) return 0;
    return slot==0 || collab_members[member].is_owner ||
        (at>=0 && collab_room[at].has_aowner && collab_room[at].aowner!=0);
}

/* Keep consumed records through the entire receive window, including a
   same-room reconnect. Saturation drops new records instead of evicting
   ones that are still eligible for replay. */
static int collab_slider_once(const uint8_t *raw, size_t rawlen, int member,
    int slot, int site, double value, double cycle, double room_now) {
    static struct {
        uint8_t hash[crypto_generichash_BYTES];
        char room[CCR_ROOM_ID_LEN+1];
        double cycle, received;
    } seen[512];
    uint8_t hash[crypto_generichash_BYTES];
    crypto_generichash_state state;
    double received=now_seconds();
    int free_at=-1, expired_at=-1;
    if (crypto_generichash_init(&state,NULL,0,sizeof(hash))!=0 ||
        crypto_generichash_update(&state,(const uint8_t *)collab_roomid,
            CCR_ROOM_ID_LEN)!=0 ||
        crypto_generichash_update(&state,collab_members[member].pk,
            CCR_PK_BYTES)!=0 ||
        crypto_generichash_update(&state,(const uint8_t *)&slot,
            sizeof(slot))!=0 ||
        crypto_generichash_update(&state,raw,rawlen)!=0 ||
        crypto_generichash_final(&state,hash,sizeof(hash))!=0) return 0;
    for (size_t i=0;i<sizeof(seen)/sizeof(*seen);i++) {
        if (!seen[i].room[0]) {
            if (free_at<0) free_at=(int)i;
            continue;
        }
        if (!memcmp(seen[i].hash,hash,sizeof(hash))) return 0;
        int expired=!strcmp(seen[i].room,collab_roomid)?
            seen[i].cycle<room_now-0.5:received-seen[i].received>60.0;
        if (expired && (expired_at<0 || seen[i].received<seen[expired_at].received))
            expired_at=(int)i;
    }
    if (free_at<0) free_at=expired_at;
    if (free_at<0) return 0;
    memcpy(seen[free_at].hash,hash,sizeof(hash));
    memcpy(seen[free_at].room,collab_roomid,sizeof(seen[free_at].room));
    seen[free_at].cycle=cycle;
    seen[free_at].received=received;
    return scheduler_slider_queue(slot,site,value,cycle);
}

static int collab_handle_slider(cJSON *obj) {
    uint32_t slot32=0, author32=0;
    const char *enc=NULL;
    int slot, at, site=-1;
    double value=0.0, room_now;
    uint64_t num=0;
    unsigned den=1;
    uint8_t raw[CCR_SLIDER_WIRE_MAX], *plain=NULL;
    const uint8_t *record;
    size_t rawlen=0, plainlen=0;
    if (!collab_joined_flag || !collab_synced_flag ||
        (!collab_lobby_mode && !collab_have_roomkey)) return 1;
    if (!cp_get_u32(obj,"slot",&slot32) || slot32>=CP_SLOTS_MAX) return 1;
    if (!cp_get_u32(obj,"author",&author32)) return 1;
    if (!cp_get_string(obj,"enc",&enc,CCR_SLIDER_B64_MAX)) return 1;
    slot=(int)slot32;
    at=collab_member_find(author32);
    if (at<0 || !collab_slider_writable(author32,slot)) return 1;
    if (!cp_b64_decode(enc,raw,sizeof(raw),&rawlen)) return 1;
    if (collab_lobby_mode) {
        /* Public lobby (§18.4): no room key, so the record travels as
           base64 JSON in the same opaquely-relayed field. */
        record=raw; plainlen=rawlen;
    } else {
        if (ccr_open_ctrl_typed(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_SLIDER,(uint16_t)slot,
            collab_members[at].pk,raw,rawlen,&plain,&plainlen,NULL,NULL,
            NULL)!=1) return 1;
        record=plain;
    }
    if (ccr_slider_parse((const char *)record,plainlen,&site,&value,&num,
            &den) && collab_slider_accept(num,den,&room_now) &&
        collab_slider_once(raw,rawlen,at,slot,site,value,
            (double)num/den,room_now) && author32==collab_self_member) {
        collab_slider_local.ready=1;
        collab_slider_local.slot=slot;
        collab_slider_local.site=site;
        collab_slider_local.value=value;
    }
    if (plain) sodium_memzero(plain,plainlen);
    free(plain);
    return 1;
}

int collab_slider_take_local(int *slot, int *site, double *value) {
    if (!collab_slider_local.ready || !slot || !site || !value) return 0;
    *slot=collab_slider_local.slot;
    *site=collab_slider_local.site;
    *value=collab_slider_local.value;
    collab_slider_local.ready=0;
    return 1;
}
/* --- frame dispatch (shared by poll and the join drain) --- */
/* Returns 1 handled, -1 fatal (caller disconnects). */
/* --- key rotation (§14.6) --- */
int collab_key_rotation_pending(void) {
    return collab_rotation_pending;
}
static int collab_install_room_key(const uint8_t key[32], uint16_t epoch) {
    if (!key) return 0;
    /* Manifests and blob ids are keyed by the room epoch: a rotation must
       re-upload opted-in user sounds under the new subkey 3. */
    collab_samples_jobs_reset();
    free(collab_own_manifest);
    collab_own_manifest=NULL;
    collab_own_manifest_n=0;
    collab_have_own_manifest=0;
    free(collab_own_blobmap);
    collab_own_blobmap=NULL;
    collab_own_blobmap_n=0;
    collab_have_own_blobmap=0;
    if (collab_have_roomkey &&
        epoch==(uint16_t)(collab_key_epoch_value+1)) {
        memcpy(collab_old_sub_frame,collab_sub_frame,CCR_KEY_BYTES);
        collab_old_key_epoch=collab_key_epoch_value;
        collab_old_key_valid=1;
        collab_old_key_until=now_seconds()+30.0;
    }
    scheduler_slider_clear();
    collab_slider_local.ready=0;
    memcpy(collab_roomkey,key,CCR_KEY_BYTES);
    collab_have_roomkey=1;
    ccr_admission_key(collab_roomkey,collab_admission);
    ccr_subkey(collab_roomkey,2,collab_sub_ctrl);
    ccr_subkey(collab_roomkey,1,collab_sub_frame);
    ccr_subkey(collab_roomkey,3,collab_sub_blob);
    collab_key_epoch_value=epoch;
    memset(collab_snapshot_req_at,0,sizeof(collab_snapshot_req_at));
    memset(collab_resync_reply_at,0,sizeof(collab_resync_reply_at));
    memset(collab_doc_resync_at,0,sizeof(collab_doc_resync_at));
    if (collab_joined_flag && collab_last.valid &&
        !strcmp(collab_last.room_id,collab_roomid)) {
        memcpy(collab_last.room_key,key,CCR_KEY_BYTES);
        collab_last.key_epoch=epoch;
    }
    collab_rotation_pending=0;
    return 1;
}
static int collab_entry_cmp(const void *a, const void *b) {
    const CcrRekeyEntry *x=a, *y=b;
    return x->member<y->member?-1:x->member>y->member?1:0;
}
int collab_rotate(char *err, size_t errlen) {
    CcrRekeyEntry *entries=NULL;
    uint8_t new_key[32], digest[32], sig[64];
    cJSON *msg=NULL, *array=NULL, *item=NULL;
    char b64[CCR_REKEY_SEALED_BYTES*2], sig_b64[128];
    size_t n, i;
    int ok=0;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys ||
        !collab_have_opk || !collab_am_owner || collab_lobby_mode ||
        collab_key_epoch_value==UINT16_MAX) {
        collab_fail(err,errlen,"collab: only the owner can rotate keys");
        return 0;
    }
    if (collab_rotation_pending) {
        collab_fail(err,errlen,"collab: key rotation already pending");
        return 0;
    }
    if (!strcmp(collab_removal_pending.room,collab_roomid)) {
        collab_fail(err,errlen,"collab: waiting for verified member removal");
        return 0;
    }
    if (collab_nmembers<1 || collab_nmembers>COLLAB_MAX_MEMBERS) return 0;
    entries=calloc((size_t)collab_nmembers,sizeof(*entries));
    if (!entries) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    randombytes_buf(new_key,sizeof(new_key));
    for (i=0,n=0;i<(size_t)collab_nmembers;i++) {
        if (collab_key_removed(collab_members[i].pk)) continue;
        entries[n].member=collab_members[i].id;
        entries[n].len=CCR_REKEY_SEALED_BYTES;
        if (!ccr_rekey_seal(new_key,collab_members[i].pk,
                entries[n].sealed))
            goto done;
        n++;
    }
    qsort(entries,n,sizeof(*entries),
        collab_entry_cmp);
    if (!ccr_rekey_digest(entries,n,digest) ||
        !ccr_rekey_sign(collab_self_sk,collab_roomid,
            (uint16_t)(collab_key_epoch_value+1),digest,sig))
        goto done;
    msg=cJSON_CreateObject();
    array=cJSON_CreateArray();
    if (!msg || !array) goto done;
    for (i=0;i<n;i++) {
        item=cJSON_CreateObject();
        if (!item || cp_b64_encode(entries[i].sealed,entries[i].len,
                b64,sizeof(b64))==0) {
            cJSON_Delete(item);
            goto done;
        }
        if (!cJSON_AddNumberToObject(item,"member",entries[i].member) ||
            !cJSON_AddStringToObject(item,"sealed",b64) ||
            !cJSON_AddItemToArray(array,item)) {
            cJSON_Delete(item);
            goto done;
        }
    }
    if (!cJSON_AddStringToObject(msg,"t","rekey") ||
        !cJSON_AddNumberToObject(msg,"epoch",collab_key_epoch_value+1) ||
        !cJSON_AddItemToObject(msg,"entries",array)) goto done;
    array=NULL;
    if (cp_b64_encode(sig,sizeof(sig),sig_b64,sizeof(sig_b64))==0)
        goto done;
    if (!cJSON_AddStringToObject(msg,"osig",sig_b64) ||
        !collab_send_json(msg)) goto done;
    collab_rotation_pending=1;
    ok=1;
done:
    cJSON_Delete(array);
    cJSON_Delete(msg);
    sodium_memzero(new_key,sizeof(new_key));
    sodium_memzero(digest,sizeof(digest));
    sodium_memzero(sig,sizeof(sig));
    free(entries);
    if (!ok) collab_fail(err,errlen,"collab: rotate failed");
    return ok;
}
int collab_kick(uint32_t member, int ban, char *err, size_t errlen) {
    cJSON *msg=NULL;
    uint8_t sig[CCR_SIG_BYTES], pk[CCR_PK_BYTES];
    char b64[128];
    int at, ok=0;
    if (!collab_transport || !collab_joined_flag ||
        !collab_have_keys || !collab_have_opk || !collab_am_owner ||
        collab_lobby_mode || collab_key_epoch_value==UINT16_MAX ||
        collab_rotation_pending ||
        (ban!=0 && ban!=1)) {
        collab_fail(err,errlen,"collab: only the owner can kick");
        return 0;
    }
    if (!member || member==collab_self_member) {
        collab_fail(err,errlen,"collab: bad member id");
        return 0;
    }
    at=collab_member_find(member);
    if (at<0 || collab_members[at].left ||
        !memcmp(collab_members[at].pk,collab_opk,CCR_PK_BYTES)) {
        collab_fail(err,errlen,"collab: member not in room");
        return 0;
    }
    memcpy(pk,collab_members[at].pk,sizeof(pk));
    if (!strcmp(collab_removal_pending.room,collab_roomid) &&
        (memcmp(collab_removal_pending.pk,pk,sizeof(pk)) ||
         collab_removal_pending.ban!=ban)) {
        collab_fail(err,errlen,"collab: waiting for verified member removal");
        return 0;
    }
    if (!ccr_kick_sign(collab_self_sk,collab_roomid,pk,
            (uint16_t)(collab_key_epoch_value+1),ban,sig)) {
        collab_fail(err,errlen,"collab: could not sign kick");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg ||
        !cJSON_AddStringToObject(msg,"t",ban?"member_ban":"member_kick") ||
        !cJSON_AddNumberToObject(msg,"member",(double)member) ||
        cp_b64_encode(sig,sizeof(sig),b64,sizeof(b64))==0 ||
        !cJSON_AddStringToObject(msg,"kcert",b64)) {
        cJSON_Delete(msg);
        sodium_memzero(sig,sizeof(sig));
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    sodium_memzero(sig,sizeof(sig));
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (ok) {
        memcpy(collab_removal_pending.room,collab_roomid,
            sizeof(collab_removal_pending.room));
        memcpy(collab_removal_pending.pk,pk,sizeof(pk));
        collab_removal_pending.epoch=(uint16_t)(collab_key_epoch_value+1);
        collab_removal_pending.ban=ban;
    } else collab_fail(err,errlen,"collab: kick send failed");
    sodium_memzero(pk,sizeof(pk));
    return ok;
}
/* Director broadcasts the owner-signed rekey; install this member's
   envelope after verifying the same digest/signature the director saw. */
static int collab_install_rekey(const cJSON *obj, uint16_t epoch, int from_join) {
    const cJSON *epoch_item=cJSON_GetObjectItemCaseSensitive(obj,"epoch");
    const cJSON *entries_item=cJSON_GetObjectItemCaseSensitive(obj,"entries");
    const cJSON *osig_item=cJSON_GetObjectItemCaseSensitive(obj,"osig");
    CcrRekeyEntry entries[COLLAB_MAX_MEMBERS];
    uint8_t digest[32], sig[64], new_key[32], sealed[CCR_REKEY_SEALED_BYTES];
    size_t outlen=0, n=0, i;
    cJSON *ack;
    int found=-1, ok=0;
    if (!collab_have_roomkey || !collab_have_opk || collab_lobby_mode ||
        !epoch || !cJSON_IsNumber(epoch_item) || epoch_item->valuedouble!=epoch ||
        epoch<=collab_key_epoch_value ||
        !cJSON_IsArray(entries_item) ||
        !cJSON_IsString(osig_item) ||
        !cp_b64_decode(osig_item->valuestring,sig,sizeof(sig),&outlen) ||
        outlen!=sizeof(sig))
        goto done;
    {
        const cJSON *entry;
        cJSON_ArrayForEach(entry,entries_item) {
            uint32_t member;
            const cJSON *se=cJSON_GetObjectItemCaseSensitive(entry,
                "sealed");
            if (n>=COLLAB_MAX_MEMBERS || !cp_get_u32(entry,"member",&member) ||
                !member ||
                !cJSON_IsString(se) ||
                !cp_b64_decode(se->valuestring,sealed,sizeof(sealed),
                    &outlen) || outlen!=sizeof(sealed))
                goto done;
            for (i=0;i<n;i++)
                if (entries[i].member==member) goto done;
            memset(&entries[n],0,sizeof(entries[n]));
            entries[n].member=member;
            entries[n].len=sizeof(sealed);
            memcpy(entries[n].sealed,sealed,sizeof(sealed));
            n++;
        }
    }
    if (!n || !ccr_rekey_digest(entries,n,digest) ||
        !ccr_rekey_verify(collab_opk,collab_roomid,(uint16_t)epoch,digest,
            sig))
        goto done;
    for (i=0;i<n;i++)
        if (entries[i].member==collab_self_member)
            found=(int)i;
    if (found<0 ||
        !ccr_rekey_open(collab_self_sk,entries[found].sealed,new_key))
        goto done;
    if (!collab_install_room_key(new_key,(uint16_t)epoch)) goto done;
    log_console("Jam: key rotated to epoch %u",(unsigned)epoch);
    if (!from_join) {
        ack=cJSON_CreateObject();
        if (ack) {
            cJSON_AddStringToObject(ack,"t","rekey_ack");
            cJSON_AddNumberToObject(ack,"epoch",(double)epoch);
            (void)collab_send_json(ack);
            cJSON_Delete(ack);
        }
    }
    ok=1;
done:
    sodium_memzero(new_key,sizeof(new_key));
    sodium_memzero(digest,sizeof(digest));
    sodium_memzero(sig,sizeof(sig));
    sodium_memzero(sealed,sizeof(sealed));
    sodium_memzero(entries,sizeof(entries));
    return ok;
}
static int collab_handle_rekey(cJSON *obj) {
    if (collab_joined_flag && collab_key_epoch_value<UINT16_MAX)
        (void)collab_install_rekey(obj,(uint16_t)(collab_key_epoch_value+1),0);
    return 1;
}
static void collab_member_drop(uint32_t id) {
    int at=collab_member_find(id);
    if (at<0) return;
    if (collab_members[at].has_awareness)
        cd_awareness_remove(collab_members[at].awareness_client,NULL,0);
    memmove(&collab_members[at],&collab_members[at+1],
        (size_t)(collab_nmembers-at-1)*sizeof(*collab_members));
    memset(&collab_members[--collab_nmembers],0,sizeof(*collab_members));
    for (int i=0;i<collab_room_n;i++) {
        unsigned kept=0;
        if (collab_room[i].aowner==id) collab_room[i].aowner=0;
        for (unsigned j=0;j<collab_room[i].acl_n;j++)
            if (collab_room[i].acl[j]!=id)
                collab_room[i].acl[kept++]=collab_room[i].acl[j];
        collab_room[i].acl_n=kept;
    }
    if (id<=COLLAB_MAX_MEMBERS)
        for (int i=0;i<CP_SLOTS_MAX;i++) collab_doc_seen[i][id]=0;
    for (int i=0;i<COLLAB_MAX_MEMBERS;i++) {
        if (collab_file_manifests[i].id==id) {
            free(collab_file_manifests[i].entries);
            memset(&collab_file_manifests[i],0,sizeof(collab_file_manifests[i]));
        }
        if (collab_blob_maps[i].id==id) {
            free(collab_blob_maps[i].entries);
            memset(&collab_blob_maps[i],0,sizeof(collab_blob_maps[i]));
        }
        if (collab_bank_digests[i].id==id)
            memset(&collab_bank_digests[i],0,sizeof(collab_bank_digests[i]));
    }
    collab_samples_forget_member(id);
}
static int collab_handle_member_kicked(cJSON *obj) {
    const void *vo=obj;
    uint32_t member=0;
    uint8_t pk[CCR_PK_BYTES], sig[CCR_SIG_BYTES];
    size_t outlen=0;
    const cJSON *epoch_item=cJSON_GetObjectItemCaseSensitive(obj,
        "epoch_next");
    const cJSON *ban=cJSON_GetObjectItemCaseSensitive(obj,"ban");
    uint16_t epoch_next;
    int owner_kick=0;
    if (collab_lobby_mode || !collab_have_opk || !collab_have_self ||
        collab_key_epoch_value==UINT16_MAX || !cJSON_IsBool(ban) ||
        !cp_get_u32(vo,"member",&member) || !member ||
        !cp_get_b64(vo,"pk",pk,sizeof(pk),&outlen) ||
        outlen!=sizeof(pk) ||
        !cp_get_b64(vo,"kcert",sig,sizeof(sig),&outlen) ||
        outlen!=sizeof(sig) ||
        !cJSON_IsNumber(epoch_item) ||
        epoch_item->valuedouble!=collab_key_epoch_value+1) return 1;
    epoch_next=(uint16_t)epoch_item->valuedouble;
    if (!memcmp(collab_opk,pk,CCR_PK_BYTES) ||
        !ccr_kick_verify(collab_opk,collab_roomid,pk,epoch_next,
            cJSON_IsTrue(ban),sig))
        return 1;
    if (collab_key_removed(pk)) return 1;
    if (!strcmp(collab_removal_pending.room,collab_roomid) &&
        !memcmp(collab_removal_pending.pk,pk,sizeof(pk)) &&
        collab_removal_pending.epoch==epoch_next &&
        collab_removal_pending.ban==cJSON_IsTrue(ban)) {
        owner_kick=1;
        collab_removal_pending.room[0]=0;
    }
    if (strcmp(collab_removed_room,collab_roomid)) {
        memcpy(collab_removed_room,collab_roomid,sizeof(collab_removed_room));
        collab_removed_n=0;
    }
    size_t at=collab_removed_n;
    for (size_t i=0;i<collab_removed_n;i++)
        if (collab_removed[i].until &&
            collab_removed[i].until<=collab_key_epoch_value) at=i;
    if (at>=sizeof(collab_removed)/sizeof(*collab_removed)) return -1;
    if (at==collab_removed_n) collab_removed_n++;
    memcpy(collab_removed[at].pk,pk,sizeof(pk));
    collab_removed[at].until=cJSON_IsTrue(ban)?0:epoch_next;
    if (!memcmp(collab_self_pk,pk,CCR_PK_BYTES)) {
        collab_last_clear();
        track_clear_pending();
        log_console("Jam: removed from room");
        return -1;
    }
    for (int i=collab_nmembers-1;i>=0;i--)
        if (!memcmp(collab_members[i].pk,pk,CCR_PK_BYTES))
            collab_member_drop(collab_members[i].id);
    collab_doc_refresh_writable();
    scheduler_slider_clear();
    collab_slider_local.ready=0;
    log_console("Jam: verified member removal");
    if (owner_kick && collab_am_owner && !collab_lobby_mode) {
        char rerr[256]="";
        if (!collab_rotate(rerr,sizeof(rerr)))
            log_console("Jam: rotation after removal failed: %s",
                rerr[0]?rerr:"no reason");
    }
    return 1;
}
static int collab_handle_text(cJSON *obj) {
    const cJSON *type=cJSON_GetObjectItemCaseSensitive(obj,"t");
    const char *name=cJSON_IsString(type)?type->valuestring:"";
    if (!strcmp(name,"eval")) return collab_handle_eval(obj);
    if (!strcmp(name,"slider")) return collab_handle_slider(obj);
    if (!strcmp(name,"rekey")) return collab_handle_rekey(obj);
    if (!strcmp(name,"sealed_msg")) return collab_handle_sealed_msg(obj);
    if (!strcmp(name,"member_joined") || !strcmp(name,"member_updated")) {
        const cJSON *member=cJSON_GetObjectItemCaseSensitive(obj,"member");
        const cJSON *mpk=cJSON_IsObject(member)?
            cJSON_GetObjectItemCaseSensitive(member,"pk"):NULL;
        const cJSON *role=cJSON_IsObject(member)?
            cJSON_GetObjectItemCaseSensitive(member,"role"):NULL;
        const cJSON *profile=cJSON_IsObject(member)?
            cJSON_GetObjectItemCaseSensitive(member,"profile"):NULL;
        uint8_t pk[CCR_PK_BYTES];
        size_t outlen=0;
        uint32_t id;
        int joined=!strcmp(name,"member_joined");
        if (!collab_get_member_id(member,&id)) return 1;
        if (!cJSON_IsString(mpk) ||
            !cp_b64_decode(mpk->valuestring,pk,sizeof(pk),&outlen) ||
            outlen!=sizeof(pk)) {
            return 1;
        }
        if (!collab_member_add(id,pk,
            cJSON_IsString(role)?role->valuestring:"editor",
            cJSON_IsString(profile)?profile->valuestring:NULL)) return 1;
        {
            const cJSON *cert=cJSON_IsObject(member)?
                cJSON_GetObjectItemCaseSensitive(member,"cert"):NULL;
            int at=collab_member_find(id);
            if (at>=0 && cert)
                collab_member_set_cert(at,cert);
            else if (at>=0)
                collab_verify_member(at);
            if (at>=0) {
                CollabMember *m=&collab_members[at];
                collab_member_set_color(at,member);
                /* The director orders this event before presence from
                   the new session, including replacement without a leave.
                   Presence bindings and replay counters are session-local. */
                if (joined && m->verified && id!=collab_self_member) {
                    if (m->has_awareness)
                        cd_awareness_remove(m->awareness_client,NULL,0);
                    m->has_awareness=0;
                    m->awareness_client=0;
                    m->has_awareness_seq=0;
                    m->awareness_seq=0;
                }
            }
        }
        if (id==collab_self_member) {
            collab_have_self=1;
            collab_doc_refresh_writable();
        } else if (joined && collab_joined_flag &&
            collab_synced_flag) {
            /* Presence is not replayed. Send it on the next poll so a
               new peer need not wait for the full heartbeat interval. */
            collab_awareness_last_heartbeat=0.0;
            /* Re-announce our bank set so the newcomer learns it without
               waiting for our next eval; best effort. */
            collab_samples_announce();
            if (collab_have_own_manifest)
                collab_samples_send_entries(collab_own_manifest,
                    collab_own_manifest_n);
            if (collab_have_own_blobmap)
                collab_samples_send_blobs(collab_own_blobmap,
                    collab_own_blobmap_n);
        }
        return 1;
    }
    if (!strcmp(name,"member_left")) {
        const cJSON *member=cJSON_GetObjectItemCaseSensitive(obj,"member");
        uint32_t id;
        if (!collab_get_member_id(member,&id)) return 1;
        int at=collab_member_find(id);
        if (at>=0) {
            collab_members[at].left=1;
            if (collab_members[at].has_awareness)
                cd_awareness_remove(collab_members[at].awareness_client,
                    NULL,0);
            collab_members[at].has_awareness=0;
            collab_members[at].awareness_client=0;
            collab_members[at].has_nick=0;
            collab_members[at].nick[0]=0;
        }
        return 1;
    }
    if (!strcmp(name,"slot_created") || !strcmp(name,"slot_updated")) {
        collab_apply_slot_object(obj);
        return 1;
    }
    if (!strcmp(name,"slot_deleted")) {
        const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,"slot");
        if (cJSON_IsNumber(item) && item->valuedouble>=0 &&
            item->valuedouble<CP_SLOTS_MAX &&
            item->valuedouble==(double)(int)item->valuedouble) {
            int slot=(int)item->valuedouble;
            collab_room_remove_slot(slot);
            collab_doc_drop_slot(slot);
        }
        return 1;
    }
    if (!strcmp(name,"room_updated")) {
        const cJSON *room=cJSON_GetObjectItemCaseSensitive(obj,"room");
        collab_apply_room_object(room);
        return 1;
    }
    if (!strcmp(name,"snapshot_req")) {
        return collab_handle_snapshot_req(obj);
    }
    if (!strcmp(name,"synced")) {
        if (collab_synced_flag) return 1;
        if (!collab_finish_sync(obj)) {
            log_console("Jam: document replay/resync failed");
            return -1;
        }
        collab_synced_flag=1;
        collab_clock_burst_left=16;
        collab_clock_burst_next=0.0;
        collab_clock_pump();
        collab_awareness_pump();
        /* Bank-set digest goes out once we can seal: members already
           here learn ours; joiners trigger a re-announce each. */
        collab_samples_announce();
        return 1;
    }
    if (!strcmp(name,"ack")) {
        const cJSON *ref=cJSON_GetObjectItemCaseSensitive(obj,"ref");
        const cJSON *late=cJSON_GetObjectItemCaseSensitive(obj,"late_by");
        if (cJSON_IsNumber(late))
            log_console("Jam: peer applied eval #%d %.0f ms late",
                cJSON_IsNumber(ref)?ref->valueint:-1,late->valuedouble);
        return 1;
    }
    if (!strcmp(name,"error")) {
        const cJSON *code=cJSON_GetObjectItemCaseSensitive(obj,"code");
        const char *label="unknown";
        if (cJSON_IsString(code)) {
            for (int i=CP_E_PROTO;i<=CP_E_INTERNAL;i++) {
                const char *known=cp_error_string((CpError)i);
                if (!strcmp(code->valuestring,known)) {
                    label=known;
                    break;
                }
            }
        }
        log_console("Jam: director error %s",label);
        if (cJSON_IsString(code) && (!strcmp(code->valuestring,"auth") ||
                !strcmp(code->valuestring,"banned"))) {
            return -1;
        }
        return 1;
    }
    if (!strcmp(name,"kicked") || !strcmp(name,"member_kicked"))
        return collab_handle_member_kicked(obj);
    /* Director-sent delay sampling (§8.2 Phase 3): echo the director
       timestamp immediately. The round trip is measured entirely on
       the director clock, so a lying client clock cannot move the
       room's lead. Malformed frames are dropped, never answered. */
    if (!strcmp(name,"ping_req")) {
        const cJSON *d0=cJSON_GetObjectItemCaseSensitive(obj,"d0");
        cJSON *rep;
        if (!cJSON_IsNumber(d0) || !isfinite(d0->valuedouble) ||
            d0->valuedouble<0 || d0->valuedouble>=9007199254740992.0 ||
            floor(d0->valuedouble)!=d0->valuedouble) return 1;
        if (!collab_joined_flag) return 1;
        rep=cJSON_CreateObject();
        if (!rep) return 1;
        cJSON_AddStringToObject(rep,"t","pong_req");
        cJSON_AddNumberToObject(rep,"d0",d0->valuedouble);
        if (!collab_send_json(rep)) {
            cJSON_Delete(rep);
            return 1;
        }
        cJSON_Delete(rep);
        return 1;
    }
    if (!strcmp(name,"pong")) {        const cJSON *t0=cJSON_GetObjectItemCaseSensitive(obj,"t0");
        const cJSON *t1=cJSON_GetObjectItemCaseSensitive(obj,"t1");
        const cJSON *t2=cJSON_GetObjectItemCaseSensitive(obj,"t2");
        uint64_t now_us=(uint64_t)(now_seconds()*1000000.0);
        if (!cJSON_IsNumber(t0) || !cJSON_IsNumber(t1) ||
            !cJSON_IsNumber(t2)) return 1;
        if (!isfinite(t0->valuedouble) || !isfinite(t1->valuedouble) ||
            !isfinite(t2->valuedouble) || t0->valuedouble<0 ||
            t1->valuedouble<0 || t2->valuedouble<0 ||
            t0->valuedouble>9007199254740992.0 ||
            t1->valuedouble>9007199254740992.0 ||
            t2->valuedouble>9007199254740992.0 ||
            floor(t0->valuedouble)!=t0->valuedouble ||
            floor(t1->valuedouble)!=t1->valuedouble ||
            floor(t2->valuedouble)!=t2->valuedouble) return 1;
        pthread_mutex_lock(&collab_clock_lock);
        cc_add_sample(&collab_clock,(uint64_t)t0->valuedouble,
            (uint64_t)t1->valuedouble,(uint64_t)t2->valuedouble,now_us);
        pthread_mutex_unlock(&collab_clock_lock);
        return 1;
    }
    if (!strcmp(name,"clock")) {
        /* Tempo epochs (§8.5): the applied epoch replaces the current one
           (an identical re-announcement is a no-op via triple compare);
           a `next` epoch stages the scheduled change, applied by the
           generator exactly at c_b. */
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(obj,"clock");
        const cJSON *epoch=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"epoch"):NULL;
        const cJSON *next=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"next"):NULL;
        const cJSON *seq=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"seq"):NULL;
        double c=0.0, cps=0.0, max_ms=-1.0;
        uint64_t t_us=0;
        if (!collab_joined_flag || !collab_clock_epoch_parse(epoch,&c,
                &t_us,&cps) || !cJSON_IsNumber(seq) ||
            !(seq->valuedouble>=0) ||
            seq->valuedouble>=9007199254740992.0 ||
            floor(seq->valuedouble)!=seq->valuedouble) return 1;
        pthread_mutex_lock(&collab_clock_lock);
        collab_epoch_c=c;
        collab_epoch_us=t_us;
        collab_room_cps=cps;
        if (collab_max_delay_parse(clock,&max_ms) ||
            !cJSON_GetObjectItemCaseSensitive(clock,"max_delay_ms"))
            collab_max_delay_ms=max_ms;
        collab_staged_valid=0;
        collab_staged_c=0.0;
        collab_staged_us=0;
        collab_staged_cps=0.0;
        if (cJSON_IsObject(next)) {
            double nc=0.0, ncps=0.0;
            uint64_t ntus=0;
            if (collab_clock_epoch_parse(next,&nc,&ntus,&ncps)) {
                collab_staged_valid=1;
                collab_staged_c=nc;
                collab_staged_us=ntus;
                collab_staged_cps=ncps;
            }
        }
        pthread_mutex_unlock(&collab_clock_lock);
        return 1;
    }
    /* joined/auth_ok/welcome and future types: nothing to do here. */
    (void)name;
    return 1;
}
/* Active transport socket for foreground waits (-1 when disconnected).
   Fetched fresh every UI tick: reconnects replace the descriptor. */
int collab_poll_fd(void) {
    if (!collab_transport) return -1;
    return ctr_fd(collab_transport);
}
int collab_poll(int timeout_ms) {
    char *text=NULL;
    uint8_t *bin=NULL;
    size_t binlen=0;
    cJSON *obj=NULL;
    CpMsg msg;
    int rc;
    if (!collab_transport) return -1;
    if (atomic_exchange(&collab_samples_refresh,0)) collab_samples_prefetch_hook();
    collab_samples_jobs_pump();
    (void)collab_local_active();
    collab_clock_pump();
    collab_awareness_pump();
    collab_doc_resync_pump();
    rc=collab_recv_frame(&text,&bin,&binlen,timeout_ms);
    if (rc<=0) {
        free(text);
        free(bin);
        if (rc<0) collab_disconnect();
        else {
            collab_clock_pump();
            collab_awareness_pump();
            collab_doc_resync_pump();
        }
        return rc;
    }
    if (bin) {
        rc=collab_handle_binary(bin,binlen);
        free(bin);
        if (rc<0) collab_disconnect();
        return rc;
    }
    CpError parse=cp_parse_control(text,strlen(text),&msg);
    free(text);
    if (parse!=CP_E_NONE) return 1;
    obj=msg.owned;
    rc=collab_handle_text(obj);
    cJSON_Delete(obj);
    if (rc<0) collab_disconnect();
    return rc;
}
/* --- join (section 14.7) --- */
int collab_joined(void) {
    return collab_joined_flag;
}
unsigned collab_membership_gen(void) {
    return atomic_load(&collab_membership_gen_ctr);
}
int collab_synced(void) {
    return collab_synced_flag;
}
int collab_is_lobby(void) {
    return collab_joined_flag && collab_lobby_mode;
}
const char *collab_lobby_name(void) {
    return collab_lobby_mode?collab_lobby_title:"";
}
uint64_t collab_last_eval_seq(void) {
    return collab_last_eval_applied;
}
/* Room at_cycle of the last applied eval (0.0 when none). */
double collab_last_eval_cycle(void) {
    return collab_last_eval_room_cycle;
}
uint32_t collab_self_id(void) {
    return collab_self_member;
}
int collab_member_count(void) {
    int i, n=0;
    for (i=0;i<collab_nmembers;i++)
        if (!collab_members[i].left) n++;
    return n;
}
int collab_member_present(uint32_t id) {
    int at=collab_member_find(id);
    return at>=0 && !collab_members[at].left;
}
int collab_member_nick(uint32_t id, char *buf, size_t cap) {
    int at;
    if (!buf || !cap) return 0;
    at=collab_member_find(id);
    if (at>=0 && collab_members[at].has_nick) {
        snprintf(buf,cap,"%s",collab_members[at].nick);
        return 1;
    }
    snprintf(buf,cap,"member-%u",id);
    return 0;
}
int collab_roster_fingerprint(uint32_t id, char out[17]) {
    char nick[64], other[64];
    int i, at=collab_member_find(id);
    if (!out) return 0;
    out[0]=0;
    if (at<0 || collab_members[at].left) return 0;
    collab_member_nick(id,nick,sizeof(nick));
    for (i=0;i<collab_nmembers;i++) {
        if (i==at || collab_members[i].left) continue;
        collab_member_nick(collab_members[i].id,other,sizeof(other));
        if (strncmp(nick,other,12)) continue;
        ccr_fingerprint(collab_members[at].pk,out);
        return 1;
    }
    return 0;
}
int collab_member_role(uint32_t id, char *buf, size_t cap) {
    int at;
    if (!buf || !cap) return 0;
    at=collab_member_find(id);
    if (at<0) {
        snprintf(buf,cap,"?");
        return 0;
    }
    snprintf(buf,cap,"%s",collab_members[at].role);
    return 1;
}
int collab_member_color(uint32_t id) {
    int at=collab_member_find(id);
    if (at<0 || !collab_members[at].has_color) return -1;
    return (int)collab_members[at].color_idx;
}
/* Sends auth with a fresh member keypair, a proof when claiming, and
   returns after auth_ok. The challenge comes from the welcome frame. */
static int collab_auth(const char *room_id, int as_owner, char *err,
    size_t errlen) {
    uint8_t sig[CCR_SIG_BYTES], mac[CCR_KEY_BYTES];
    char *pk_b64=NULL, *sig_b64=NULL, *proof_b64=NULL;
    cJSON *auth=NULL, *reply=NULL;
    int ok=0;
    if (!collab_have_keys || (!collab_have_roomkey && collab_join_mode!=3) ||
        !collab_have_challenge) {
        collab_fail(err,errlen,"collab: no keys or challenge for auth");
        return 0;
    }
    if (!ccr_auth_sign(collab_self_sk,collab_challenge,room_id,
            collab_self_pk,sig) ||
        !ccr_proof(collab_admission,collab_challenge,room_id,
            collab_self_pk,mac)) {
        collab_fail(err,errlen,"collab: could not sign auth");
        return 0;
    }
    pk_b64=collab_b64enc(collab_self_pk,sizeof(collab_self_pk));
    sig_b64=collab_b64enc(sig,sizeof(sig));
    if (!pk_b64 || !sig_b64) {
        free(pk_b64);
        free(sig_b64);
        sodium_memzero(sig,sizeof(sig));
        sodium_memzero(mac,sizeof(mac));
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    auth=cJSON_CreateObject();
    if (!auth) {
        free(pk_b64);
        free(sig_b64);
        sodium_memzero(sig,sizeof(sig));
        sodium_memzero(mac,sizeof(mac));
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(auth,"t","auth");
    cJSON_AddStringToObject(auth,"room",room_id);
    cJSON_AddStringToObject(auth,"pk",pk_b64);
    cJSON_AddStringToObject(auth,"sig",sig_b64);
    if (collab_join_mode==1) {
        /* Invite redemption: msig over (room, invite, pk) instead of the
           preshared proof. The director checks the stored certificate. */
        uint8_t msig[CCR_SIG_BYTES];
        char *msig_b64=NULL, *ipk_b64=NULL;
        char id_text[27];
        cJSON *invite=NULL;
        int done=0;
        if (!collab_have_invite ||
            !ccr_invite_member_sign(collab_invite_msk,room_id,
                collab_invite_buf,collab_self_pk,msig)) {
            collab_fail(err,errlen,"collab: could not sign invite");
            goto auth_done;
        }
        if (cp_b32_encode(collab_invite_buf,sizeof(collab_invite_buf),
                id_text,sizeof(id_text))!=26) {
            sodium_memzero(msig,sizeof(msig));
            collab_fail(err,errlen,"collab: bad invite id");
            goto auth_done;
        }
        msig_b64=collab_b64enc(msig,sizeof(msig));
        ipk_b64=collab_b64enc(collab_invite_ipk,
            sizeof(collab_invite_ipk));
        sodium_memzero(msig,sizeof(msig));
        if (!msig_b64 || !ipk_b64) {
            free(msig_b64);
            free(ipk_b64);
            collab_fail(err,errlen,"collab: out of memory");
            goto auth_done;
        }
        invite=cJSON_CreateObject();
        if (!invite) {
            free(msig_b64);
            free(ipk_b64);
            collab_fail(err,errlen,"collab: out of memory");
            goto auth_done;
        }
        cJSON_AddStringToObject(invite,"id",id_text);
        cJSON_AddStringToObject(invite,"ipk",ipk_b64);
        cJSON_AddStringToObject(invite,"msig",msig_b64);
        free(msig_b64);
        free(ipk_b64);
        cJSON_AddItemToObject(auth,"invite",invite);
        done=1;
    auth_done:
        sodium_memzero(sig,sizeof(sig));
        sodium_memzero(mac,sizeof(mac));
        free(pk_b64);
        free(sig_b64);
        free(proof_b64);
        if (!done) {
            cJSON_Delete(auth);
            return 0;
        }
    } else if (collab_join_mode==2) {
        /* Resume (§10.4): re-present the single-use token from auth_ok
           instead of re-proving admission. The director rotates it on
           every success; a dead token falls back to full admission. */
        char *resume_b64=NULL;
        if (!collab_have_resume) {
            collab_fail(err,errlen,"collab: no resume token");
            sodium_memzero(sig,sizeof(sig));
            sodium_memzero(mac,sizeof(mac));
            free(pk_b64);
            free(sig_b64);
            cJSON_Delete(auth);
            return 0;
        }
        resume_b64=collab_b64enc(collab_resume,sizeof(collab_resume));
        sodium_memzero(sig,sizeof(sig));
        sodium_memzero(mac,sizeof(mac));
        free(pk_b64);
        free(sig_b64);
        if (!resume_b64) {
            cJSON_Delete(auth);
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
        cJSON_AddStringToObject(auth,"resume",resume_b64);
        free(resume_b64);
        free(proof_b64);
    } else if (collab_join_mode==3) {
        /* Public lobby: the director admits on the member signature
           alone, so no proof, invite or resume is attached. */
        sodium_memzero(sig,sizeof(sig));
        sodium_memzero(mac,sizeof(mac));
        free(pk_b64);
        free(sig_b64);
        free(proof_b64);
    } else {
        proof_b64=collab_b64enc(mac,sizeof(mac));
        sodium_memzero(sig,sizeof(sig));
        sodium_memzero(mac,sizeof(mac));
        free(pk_b64);
        free(sig_b64);
        if (!proof_b64) {
            cJSON_Delete(auth);
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        free(proof_b64);
        if (as_owner) cJSON_AddTrueToObject(auth,"owner");
    }
    if (!collab_send_json(auth)) {
        cJSON_Delete(auth);
        collab_fail(err,errlen,"collab: auth send failed");
        return 0;
    }
    cJSON_Delete(auth);
    reply=collab_expect("auth_ok",10000,err,errlen);
    if (!reply) return 0;
    {
        const cJSON *resume=cJSON_GetObjectItemCaseSensitive(reply,"resume");
        size_t outlen=0;
        if (cJSON_IsString(resume) && resume->valuestring &&
            cp_b64_decode(resume->valuestring,collab_resume,
                sizeof(collab_resume),&outlen) &&
            outlen==sizeof(collab_resume)) {
            collab_have_resume=1;
            /* The token rotates on every success: keep the snapshot
               usable for the next drop. */
            if (collab_last.valid &&
                !strcmp(collab_last.room_id,room_id)) {
                memcpy(collab_last.resume,collab_resume,
                    sizeof(collab_last.resume));
                collab_last.have_resume=1;
            }
        }
    }
    cJSON_Delete(reply);
    ok=1;
    return ok;
}
/* Seals our nick as a type-2 profile record under the current epoch. */
static char *collab_sealed_profile(void) {
    char nick[64];
    char *json=NULL;
    uint8_t *enc=NULL;
    size_t enclen=0;
    char *out=NULL;
    if (!collab_nick_get(nick,sizeof(nick))) return NULL;
    json=ccr_profile_json(nick,NULL);
    if (!json) return NULL;
    if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,collab_key_epoch_value,
            CCR_CTRL_PROFILE,0,collab_self_pk,collab_self_sk,
            (const uint8_t *)json,strlen(json),&enc,&enclen)) {
        free(json);
        return NULL;
    }
    free(json);
    out=collab_b64enc(enc,enclen);
    sodium_memzero(enc,enclen);
    free(enc);
    return out;
}
/* Our nick as a lobby-plaintext profile: base64 of the raw JSON, no
   seal. Admission on the member signature is the whole trust decision;
   anyone in the room can read it, exactly like lobby doc frames and
   evals. Nicks stay labels, never identities (§12.5). */
static char *collab_lobby_profile(void) {
    char nick[64], *json=NULL, *out=NULL;
    if (!collab_nick_get(nick,sizeof(nick))) return NULL;
    json=ccr_profile_json(nick,NULL);
    if (!json) return NULL;
    out=collab_b64enc((const uint8_t *)json,strlen(json));
    free(json);
    return out;
}
static int collab_join_inner(const char *room_id, const uint8_t room_key[32],
    int as_owner, int use_invite, const uint8_t *invite_id,
    const uint8_t *isk, const uint8_t *pinned_opk, int use_resume,
    const uint8_t *resume_token, const uint8_t *owner_seed, int use_lobby,
    int expected_epoch,
    char *err, size_t errlen) {
    uint8_t master[CCR_SEED_BYTES];
    uint8_t pk[CCR_PK_BYTES], sk[CCR_SK_BYTES];
    cJSON *join=NULL, *joined=NULL;
    const cJSON *room=NULL, *members=NULL, *slots=NULL, *you=NULL;
    double max_cycle=-1;
    uint64_t max_seq=0;
    int have_apply=0;
    uint16_t advertised_epoch=0;
    if (!collab_transport || collab_current_state!=COLLAB_CONNECTED) {
        collab_fail(err,errlen,"collab: connect first");
        return 0;
    }
    if (!room_id || (!room_key && !use_lobby)) {
        collab_fail(err,errlen,"collab: room id and key required");
        return 0;
    }
    if (!ccr_room_ok(room_id)) {
        collab_fail(err,errlen,"collab: bad room id");
        return 0;
    }
    /* Same-room rejoin (resume without leave): the per-slot author
       counters and high-water marks belong to an ongoing membership, so
       a fresh eval must not look like a replayed duplicate. A different
       room (or a join after explicit leave, which clears the snapshot)
       starts clean. The counters live outside session_reset so a bare
       transport drop does not wipe them before the rejoin. */
    {
        int same_room=collab_last.valid && collab_last.room_id[0] &&
            !strcmp(collab_last.room_id,room_id);
        collab_session_reset();
        collab_room_reset();
        if (!same_room) {
            track_clear_pending();
            collab_doc_session_reset();
            memset(collab_author_seq,0,sizeof(collab_author_seq));
            collab_seen_count=0;
            collab_last_eval_applied=0;
            collab_last_eval_room_cycle=0.0;
        }
    }
    collab_join_mode=use_resume?2:(use_invite?1:(use_lobby?3:0));
    if (use_resume) {
        if (!resume_token) {
            collab_fail(err,errlen,"collab: resume token required");
            return 0;
        }
        memcpy(collab_resume,resume_token,sizeof(collab_resume));
        collab_have_resume=1;
    }
    if (use_invite) {
        if (!invite_id || !isk) {
            collab_fail(err,errlen,"collab: invite required");
            return 0;
        }
        memcpy(collab_invite_buf,invite_id,CCR_INVITE_ID_BYTES);
        if (crypto_sign_ed25519_sk_to_pk(collab_invite_ipk,isk)!=0) {
            collab_fail(err,errlen,"collab: bad invite secret");
            return 0;
        }
        memcpy(collab_invite_msk,isk,CCR_SK_BYTES);
        collab_have_invite=1;
    }
    if (strcmp(collab_pin_room,room_id)) {
        collab_pin_strength=0;
        memcpy(collab_pin_room,room_id,sizeof(collab_pin_room));
    }
    if (pinned_opk) {
        if (collab_pin_strength==2 &&
            sodium_memcmp(collab_pinned_opk,pinned_opk,CCR_PK_BYTES)!=0) {
            collab_fail(err,errlen,"collab: owner key conflicts with room pin");
            collab_session_reset();
            return 0;
        }
        memcpy(collab_pinned_opk,pinned_opk,CCR_PK_BYTES);
        collab_pin_strength=2;
    }
    if (owner_seed) {
        if ((!as_owner && !use_resume) ||
            crypto_sign_seed_keypair(pk,sk,owner_seed)!=0) {
            collab_fail(err,errlen,"collab: bad owner seed");
            return 0;
        }
    } else {
        if (!ccr_identity_load_or_create(master,NULL,0)) {
            collab_fail(err,errlen,"collab: no identity seed");
            return 0;
        }
        if (!ccr_room_keypair(master,room_id,pk,sk)) {
            sodium_memzero(master,sizeof(master));
            collab_fail(err,errlen,"collab: no member key");
            return 0;
        }
        sodium_memzero(master,sizeof(master));
    }
    memcpy(collab_self_pk,pk,sizeof(pk));
    memcpy(collab_self_sk,sk,sizeof(sk));
    sodium_memzero(sk,sizeof(sk));
    collab_have_keys=1;
    if (!use_lobby) {
        memcpy(collab_roomkey,room_key,CCR_KEY_BYTES);
        collab_have_roomkey=1;
        ccr_admission_key(room_key,collab_admission);
        ccr_subkey(room_key,2,collab_sub_ctrl);
        ccr_subkey(room_key,1,collab_sub_frame);
        ccr_subkey(room_key,3,collab_sub_blob);
    }
    collab_key_epoch_value=expected_epoch>=0?(uint16_t)expected_epoch:0;
    snprintf(collab_roomid,sizeof(collab_roomid),"%s",room_id);
    if (!collab_auth(room_id,as_owner,err,errlen)) {
        collab_session_reset();
        return 0;
    }
    {
        char *profile=use_lobby?collab_lobby_profile():
            collab_sealed_profile();
        if (!use_lobby && !profile) {
            collab_fail(err,errlen,"collab: could not seal profile");
            collab_session_reset();
            return 0;
        }
        join=cJSON_CreateObject();
        if (!join) {
            free(profile);
            collab_fail(err,errlen,"collab: out of memory");
            collab_session_reset();
            return 0;
        }
        cJSON_AddStringToObject(join,"t","join");
        cJSON_AddStringToObject(join,"room",room_id);
        /* Lobbies carry the nick as plaintext base64 (collab_lobby_profile);
           sealed rooms carry the sealed envelope. A missing lobby nick
           just degrades to member-N, so no failure here. */
        if (profile) {
            cJSON_AddStringToObject(join,"profile",profile);
            free(profile);
        }
        if (!collab_send_json(join)) {
            cJSON_Delete(join);
            collab_fail(err,errlen,"collab: join send failed");
            collab_session_reset();
            return 0;
        }
        cJSON_Delete(join);
    }
    joined=collab_expect("joined",10000,err,errlen);
    if (!joined) {
        collab_session_reset();
        return 0;
    }
    room=cJSON_GetObjectItemCaseSensitive(joined,"room");
    you=cJSON_GetObjectItemCaseSensitive(joined,"you");
    if (!cJSON_IsObject(room)) {
        cJSON_Delete(joined);
        collab_fail(err,errlen,"collab: bad joined message");
        collab_session_reset();
        return 0;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(room,"e2e"))) {
        if (use_lobby ||
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(room,"lobby"))) {
            cJSON_Delete(joined);
            collab_fail(err,errlen,"collab: lobby expected plaintext");
            collab_session_reset();
            return 0;
        }
    } else if (use_lobby &&
        cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(room,"e2e")) &&
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(room,"lobby"))) {
        const cJSON *lname=cJSON_GetObjectItemCaseSensitive(room,
            "lobby_name");
        collab_lobby_mode=1;
        if (cJSON_IsString(lname) && lname->valuestring)
            snprintf(collab_lobby_title,sizeof(collab_lobby_title),"%s",
                lname->valuestring);
    } else {
        cJSON_Delete(joined);
        collab_fail(err,errlen,"collab: room is not end-to-end");
        collab_session_reset();
        return 0;
    }
    {
        const cJSON *epoch=cJSON_GetObjectItemCaseSensitive(room,"epoch");
        const cJSON *opk=cJSON_GetObjectItemCaseSensitive(room,"opk");
        size_t outlen=0;
        collab_apply_room_object(room);
        if ((!collab_lobby_mode &&
                (!cJSON_IsNumber(epoch) || !(epoch->valuedouble>=0) ||
                 epoch->valuedouble>=65536 ||
                 floor(epoch->valuedouble)!=epoch->valuedouble ||
                 !cJSON_IsString(opk) ||
                 !cp_b64_decode(opk->valuestring,collab_opk,
                    sizeof(collab_opk),&outlen) || outlen!=sizeof(collab_opk))) ||
            (collab_lobby_mode && (opk ||
                (epoch && (!cJSON_IsNumber(epoch) || epoch->valuedouble!=0))))) {
            cJSON_Delete(joined);
            collab_fail(err,errlen,"collab: invalid room key metadata");
            collab_session_reset();
            return 0;
        }
        if (!collab_lobby_mode) {
            advertised_epoch=(uint16_t)epoch->valuedouble;
            if (as_owner && sodium_memcmp(collab_self_pk,collab_opk,
                    sizeof(collab_opk))!=0) {
                cJSON_Delete(joined);
                collab_fail(err,errlen,"collab: room owner key mismatch");
                collab_session_reset();
                return 0;
            }
            collab_have_opk=1;
            if (collab_pin_strength==0) {
                memcpy(collab_pinned_opk,collab_opk,
                    sizeof(collab_pinned_opk));
                collab_pin_strength=1;
                {
                    char fp[17];
                    ccr_fingerprint(collab_opk,fp);
                    log_console("Jam: owner key %s (verify out-of-band)",
                        fp);
                }
            } else if (sodium_memcmp(collab_pinned_opk,collab_opk,
                    sizeof(collab_opk))!=0) {
                cJSON_Delete(joined);
                collab_fail(err,errlen,"collab: owner key changed");
                collab_session_reset();
                return 0;
            }
        }
    }
    {
        if (!collab_get_member_id(you,&collab_self_member)) {
            cJSON_Delete(joined);
            collab_fail(err,errlen,"collab: no member id");
            collab_session_reset();
            return 0;
        }
        collab_have_self=1;
        collab_am_owner=collab_have_opk &&
            sodium_memcmp(collab_self_pk,collab_opk,CCR_PK_BYTES)==0;
        {
            int at=collab_member_find(collab_self_member);
            if (at>=0) collab_member_set_color(at,you);
        }
    }
    {
        const cJSON *pr=cJSON_GetObjectItemCaseSensitive(joined,
            "pending_rekey");
        if ((collab_lobby_mode && pr) ||
            (advertised_epoch!=collab_key_epoch_value &&
                (advertised_epoch<collab_key_epoch_value || !pr ||
                 !collab_install_rekey(pr,advertised_epoch,1)))) {
            cJSON_Delete(joined);
            collab_fail(err,errlen,"collab: link key epoch is stale");
            collab_session_reset();
            return 0;
        }
    }
    members=cJSON_GetObjectItemCaseSensitive(joined,"members");
    if (cJSON_IsArray(members)) {
        const cJSON *entry=NULL;
        cJSON_ArrayForEach(entry,members) {
            const cJSON *mpk=cJSON_GetObjectItemCaseSensitive(entry,"pk");
            const cJSON *role=cJSON_GetObjectItemCaseSensitive(entry,
                "role");
            const cJSON *profile=cJSON_GetObjectItemCaseSensitive(entry,
                "profile");
            uint8_t pk[CCR_PK_BYTES];
            uint32_t id;
            size_t outlen=0;
            if (!collab_get_member_id(entry,&id) ||
                !cJSON_IsString(mpk) ||
                !cp_b64_decode(mpk->valuestring,pk,sizeof(pk),&outlen) ||
                outlen!=sizeof(pk)) {
                continue;
            }
            if (!collab_member_add(id,pk,
                cJSON_IsString(role)?role->valuestring:"editor",
                cJSON_IsString(profile)?profile->valuestring:NULL)) continue;
            {
                int at=collab_member_find(id);
                const cJSON *cert=cJSON_GetObjectItemCaseSensitive(entry,
                    "cert");
                if (at>=0 && cert)
                    collab_member_set_cert(at,cert);
                else if (at>=0)
                    collab_verify_member(at);
                if (at>=0) collab_member_set_color(at,entry);
            }
        }
    }
    {
        int at=collab_member_find(collab_self_member);
        if (at>=0) collab_member_set_color(at,you);
    }
    /* Anchor the provisional room→local mapping (M4 owns the real
       filter): the epoch start is adopted at the join instant. The M4
       server-microsecond anchor (t_us) is stored alongside for a_sch. */
    {
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(joined,"clock");
        const cJSON *epoch=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"epoch"):NULL;
        const cJSON *next=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"next"):NULL;
        double c=0.0, cps=0.0, max_ms=-1.0;
        uint64_t t_us=0;
        pthread_mutex_lock(&collab_clock_lock);
        if (collab_clock_epoch_parse(epoch,&c,&t_us,&cps)) {
            collab_epoch_c=c;
            collab_epoch_us=t_us;
            collab_room_cps=cps;
            collab_applied_c=c;
            collab_applied_us=t_us;
            collab_applied_cps=cps;
        }
        collab_max_delay_ms=-1.0;
        if (collab_max_delay_parse(clock,&max_ms))
            collab_max_delay_ms=max_ms;
        collab_staged_valid=0;
        collab_staged_c=0.0;
        collab_staged_us=0;
        collab_staged_cps=0.0;
        if (cJSON_IsObject(next) &&
            collab_clock_epoch_parse(next,&c,&t_us,&cps)) {
            collab_staged_valid=1;
            collab_staged_c=c;
            collab_staged_us=t_us;
            collab_staged_cps=cps;
        }
        pthread_mutex_unlock(&collab_clock_lock);
        scheduler_slider_clear();
    }
    if (!cd_is_open() && !cd_open(err,errlen)) {
        cJSON_Delete(joined);
        collab_fail(err,errlen,"collab: document runtime unavailable");
        collab_session_reset();
        return 0;
    }
    if (!cd_awareness_reset(err,errlen)) {
        cJSON_Delete(joined);
        collab_fail(err,errlen,"collab: awareness runtime unavailable");
        collab_session_reset();
        return 0;
    }
    free(collab_awareness_pending);
    collab_awareness_pending=NULL;
    collab_awareness_pending_len=0;
    collab_awareness_last_heartbeat=now_seconds();
    if (collab_awareness_local) {
        uint8_t *update=NULL;
        size_t len=0;
        if (!cd_awareness_set(CD_AWARENESS_SLOT,collab_awareness_local,&update,
                &len,err,sizeof(err)) ||
            !collab_awareness_store_update(update,len,err,errlen)) {
            free(update);
            cJSON_Delete(joined);
            collab_fail(err,errlen,"collab: awareness restore failed");
            collab_session_reset();
            return 0;
        }
        free(update);
    }
    slots=cJSON_GetObjectItemCaseSensitive(joined,"slots");
    if (cJSON_IsArray(slots)) {
        const cJSON *entry=NULL;
        cJSON_ArrayForEach(entry,slots) {
            const cJSON *last=cJSON_GetObjectItemCaseSensitive(entry,
                "last_eval");
            const cJSON *enc_item, *seq_item;
            uint32_t slot_id, author;
            uint8_t *raw=NULL, *plain=NULL;
            size_t rawlen=0, plainlen=0, b64len;
            uint64_t seq=0, num=0;
            unsigned den=1;
            char *body=NULL;
            int body_slot=-1;
            uint64_t body_seq=0;
            int slot;
            /* Roster data first: owner, mute, verified name. Slots
               without a last eval stay bodiless until one arrives. */
            collab_apply_slot_object(entry);
            if (!cJSON_IsObject(last) || !cp_get_u32(entry,"slot",&slot_id) ||
                slot_id>=CP_SLOTS_MAX || !cp_get_u32(last,"author",&author))
                continue;
            slot=(int)slot_id;
            enc_item=cJSON_GetObjectItemCaseSensitive(last,"enc");
            seq_item=cJSON_GetObjectItemCaseSensitive(last,"seq");
            if (!cJSON_IsString(enc_item) || !enc_item->valuestring ||
                !cJSON_IsNumber(seq_item) || !(seq_item->valuedouble>=0) ||
                seq_item->valuedouble>=9007199254740992.0 ||
                floor(seq_item->valuedouble)!=seq_item->valuedouble ||
                !cp_get_cycle(last,"at_cycle",&num,&den) ||
                !collab_author_may_write(author,slot)) {
                continue;
            }
            {
                int at=collab_member_find(author);
                uint8_t *apk;
                int rc;
                if (at<0) continue;
                apk=collab_members[at].pk;
                b64len=strlen(enc_item->valuestring);
                if (!b64len || b64len>2*CP_COMPOSITE_MAX) continue;
                raw=malloc(b64len*3/4+4);
                if (!raw) continue;
                if (!cp_b64_decode(enc_item->valuestring,raw,b64len*3/4+4,
                        &rawlen)) {
                    free(raw);
                    continue;
                }
                if (collab_lobby_mode) {
                    plain=raw;
                    plainlen=rawlen;
                    raw=NULL;
                    rc=1;
                } else rc=ccr_open_ctrl_typed(collab_sub_ctrl,collab_roomid,
                    collab_key_epoch_value,CCR_CTRL_EVAL,(uint16_t)slot,apk,raw,
                    rawlen,&plain,&plainlen,NULL,NULL,NULL);
                free(raw);
                if (rc!=1) {
                    free(plain);
                    continue;
                }
            }
            if (!ccr_eval_parse((const char *)plain,plainlen,&body_slot,
                    &body_seq,&body) ||
                body_slot!=slot) {
                sodium_memzero(plain,plainlen);
                free(plain);
                free(body);
                continue;
            }
            sodium_memzero(plain,plainlen);
            free(plain);
            seq=(uint64_t)seq_item->valuedouble;
            int member=collab_member_find(author);
            uint64_t *seen=collab_eval_watermark(collab_members[member].pk,
                slot,1);
            if (!seen || !body_seq || body_seq<*seen) {
                free(body);
                continue;
            }
            if (!collab_room_set_slot(slot,body,strlen(body),
                    author!=collab_self_member)) {
                free(body);
                continue;
            }
            free(body);
            collab_room_note_author(slot,author);
            *seen=body_seq;
            {
                double at=(double)num/(double)den;
                if (at>max_cycle) {
                    max_cycle=at;
                    max_seq=seq;
                    have_apply=1;
                }
            }
        }
    }
    cJSON_Delete(joined);
    pthread_mutex_lock(&collab_consent_mu);
    snprintf(collab_consent_scope,sizeof(collab_consent_scope),"%s#%s",
        collab_url,collab_roomid);
    pthread_mutex_unlock(&collab_consent_mu);
    collab_joined_flag=1;
    atomic_fetch_add(&collab_membership_gen_ctr,1u);
    {
        /* The generator may not tick before the replay below stages
           evals. Clear the old room's alignment now so pending cycles
           map against the new room (see collab_pending_for) instead
           of the previous room's cursor. The generator re-locks on
           its next pass. */
        pthread_mutex_lock(&tracks_lock);
        if (track_count==1) tracks[0].collab_clock=0;
        pthread_mutex_unlock(&tracks_lock);
    }
    /* Drain the stored replay; live frames dispatch normally. */
    {
        uint64_t deadline=(uint64_t)(now_seconds()*1000)+30000;
        while (!collab_synced_flag && collab_transport) {
            uint64_t now=(uint64_t)(now_seconds()*1000);
            int64_t left;
            int step, got;
            if (now>=deadline) {
                collab_fail(err,errlen,"collab: replay timed out");
                collab_disconnect();
                return 0;
            }
            left=(int64_t)(deadline-now);
            step=left>2000?2000:(int)left;
            got=collab_poll(step);
            if (got<0) {
                collab_fail(err,errlen,"collab: replay failed");
                return 0;
            }
        }
    }
    if (!collab_synced_flag) {
        collab_fail(err,errlen,"collab: replay ended before sync");
        collab_disconnect();
        return 0;
    }
    if (have_apply && isfinite(max_cycle) && max_cycle>=0) {
        char fail[256]="";
        uint64_t capped=max_seq>0xffffffffu?0xffffffffu:max_seq;
        if (!collab_room_apply(collab_pending_for(max_cycle),
                (unsigned)capped,fail,sizeof(fail))) {
            log_console("Jam: replay did not stage: %s",
                fail[0]?fail:"no reason");
        }
    }
    /* Joined and replayed: remember the session so a transport drop can
       resume it (§10.4). Cleared only by explicit leave. */
    collab_last.valid=1;
    collab_last.key_epoch=collab_key_epoch_value;
    snprintf(collab_last.url,sizeof(collab_last.url),"%s",collab_url);
    snprintf(collab_last.room_id,sizeof(collab_last.room_id),"%s",room_id);
    if (use_lobby) {
        /* No key material exists for a lobby; reconnect re-joins the
           same open way instead of resuming. */
        sodium_memzero(collab_last.room_key,sizeof(collab_last.room_key));
    } else {
        memcpy(collab_last.room_key,room_key,CCR_KEY_BYTES);
    }
    if (owner_seed) {
        memcpy(collab_last.owner_seed,owner_seed,CCR_SEED_BYTES);
        collab_last.have_owner_seed=1;
    } else if (!use_resume) {
        sodium_memzero(collab_last.owner_seed,sizeof(collab_last.owner_seed));
        collab_last.have_owner_seed=0;
    }
    /* A resume re-admits the original membership: keep its admission
       material, only the token rotates. */
    if (!use_resume) {
        collab_last.as_owner=as_owner;
        collab_last.via_invite=use_invite?1:0;
        collab_last.via_lobby=use_lobby?1:0;
        if (use_invite && invite_id && isk) {
            memcpy(collab_last.invite_id,invite_id,CCR_INVITE_ID_BYTES);
            memcpy(collab_last.isk,isk,CCR_SK_BYTES);
        } else {
            sodium_memzero(collab_last.invite_id,
                sizeof(collab_last.invite_id));
            sodium_memzero(collab_last.isk,sizeof(collab_last.isk));
        }
    }
    if (collab_have_resume) {
        memcpy(collab_last.resume,collab_resume,sizeof(collab_last.resume));
        collab_last.have_resume=1;
    } else {
        collab_last.have_resume=0;
        sodium_memzero(collab_last.resume,sizeof(collab_last.resume));
    }
    return 1;
}
int collab_join_room(const char *room_id, const uint8_t room_key[32],
    int as_owner, char *err, size_t errlen) {
    return collab_join_inner(room_id,room_key,as_owner,0,NULL,NULL,NULL,0,
        NULL,NULL,0,-1,err,errlen);
}
int collab_join_invite(const char *room_id, const uint8_t room_key[32],
    const char *invite_id, const uint8_t isk[64],
    const uint8_t *pinned_opk, char *err, size_t errlen) {
    uint8_t decoded[16];
    size_t outlen=0;
    if (!room_id || !room_key || !invite_id || !isk) {
        collab_fail(err,errlen,"collab: room, key and invite required");
        return 0;
    }
    if (!cp_b32_decode(invite_id,decoded,sizeof(decoded),&outlen) ||
        outlen!=sizeof(decoded)) {
        collab_fail(err,errlen,"collab: bad invite id");
        return 0;
    }
    return collab_join_inner(room_id,room_key,0,1,decoded,isk,pinned_opk,0,
        NULL,NULL,0,-1,err,errlen);
}
static int collab_url_host(const char *host, char *out, size_t cap) {
    size_t len;
    if (!host || !out || !cap) return 0;
    if (collab_lan_url_host(host,out,cap)) return 1;
    if (strchr(host,':')) return 0;
    len=strnlen(host,CL_HOST_MAX+1);
    if (len>=CL_HOST_MAX+1 || !cl_host_ok(host,len)) return 0;
    if (snprintf(out,cap,"%s",host)>=(int)cap) return 0;
    return 1;
}

int collab_join_link_tls(const CollabLink *link, const char *nick_override,
    const char *ca_file, const char *client_cert, const char *client_key,
    char *err, size_t errlen) {
    CollabConfig cfg;
    char url[512], authority[512];
    uint8_t owner_sk[CCR_SK_BYTES], owner_pk[CCR_PK_BYTES];
    uint8_t existing_sk[CCR_SK_BYTES], existing_pk[CCR_PK_BYTES];
    int owner, lobby, owner_file_present=0, joined=0;
    if (!link || (link->kind!=COLLAB_LINK_INVITE &&
            link->kind!=COLLAB_LINK_OWNER &&
            link->kind!=COLLAB_LINK_LOBBY)) {
        collab_fail(err,errlen,"collab: not an invite, owner or lobby link");
        return 0;
    }
    if (nick_override &&
        strnlen(nick_override,sizeof(cfg.nick_override))==
            sizeof(cfg.nick_override)) {
        collab_fail(err,errlen,"collab: nickname override too long");
        return 0;
    }
    if ((ca_file && strnlen(ca_file,sizeof(cfg.ca_file))==sizeof(cfg.ca_file)) ||
        (client_cert && strnlen(client_cert,sizeof(cfg.client_cert))==
            sizeof(cfg.client_cert)) ||
        (client_key && strnlen(client_key,sizeof(cfg.client_key))==
            sizeof(cfg.client_key)) ||
        (!!(client_cert && *client_cert)!=!!(client_key && *client_key))) {
        collab_fail(err,errlen,"collab: bad TLS configuration");
        return 0;
    }
    if (!cl_host_ok(link->host,strnlen(link->host,sizeof(link->host))) ||
        strnlen(link->room,sizeof(link->room))==sizeof(link->room) ||
        !link->port || link->port>65535 || !ccr_room_ok(link->room)) {
        collab_fail(err,errlen,"collab: bad parsed link");
        return 0;
    }
    owner=link->kind==COLLAB_LINK_OWNER;
    lobby=link->kind==COLLAB_LINK_LOBBY;
    if (owner) {
        if (crypto_sign_seed_keypair(owner_pk,owner_sk,link->owner_seed)!=0 ||
            sodium_memcmp(owner_pk,link->opk,sizeof(owner_pk))!=0) {
            collab_fail(err,errlen,"collab: owner seed does not match link");
            goto fail;
        }
        owner_file_present=collab_owner_exists(link->room);
        if (owner_file_present<0) {
            collab_fail(err,errlen,"collab: cannot inspect saved owner key");
            goto fail;
        }
        if (owner_file_present) {
            if (!collab_owner_read(link->room,existing_sk,existing_pk)) {
                collab_fail(err,errlen,"collab: existing owner key is unreadable");
                goto fail;
            }
            if (sodium_memcmp(existing_pk,link->opk,sizeof(existing_pk))!=0) {
                collab_fail(err,errlen,"collab: owner key conflicts with saved key");
                goto fail;
            }
        }
    }
    if (link->plaintext && ((ca_file && *ca_file) ||
            (client_cert && *client_cert) ||
            (client_key && *client_key))) {
        collab_fail(err,errlen,
            "collab: TLS options on a plaintext LAN link");
        goto fail;
    }
    if (!collab_url_host(link->host,authority,sizeof(authority))) {
        collab_fail(err,errlen,"collab: bad link host");
        goto fail;
    }
    snprintf(url,sizeof(url),"%s://%s:%u/v1",
        link->plaintext?"ws":"wss",authority,link->port);
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"%s",url);
    if (nick_override)
        snprintf(cfg.nick_override,sizeof(cfg.nick_override),"%s",nick_override);
    if (ca_file) snprintf(cfg.ca_file,sizeof(cfg.ca_file),"%s",ca_file);
    if (client_cert)
        snprintf(cfg.client_cert,sizeof(cfg.client_cert),"%s",client_cert);
    if (client_key)
        snprintf(cfg.client_key,sizeof(cfg.client_key),"%s",client_key);
    if (!collab_connect(&cfg,err,errlen)) goto fail;
    if (lobby) {
        /* No key material: the director admits lobby joins on the
           member signature alone, and the joined frame carries
           e2e:false. collab_key_epoch stays 0, matching the lobby. */
        joined=collab_join_inner(link->room,NULL,0,0,NULL,NULL,NULL,0,
            NULL,NULL,1,-1,err,errlen);
    } else if (owner) {
        joined=collab_join_inner(link->room,link->room_key,1,0,NULL,NULL,
            link->opk,0,NULL,link->owner_seed,0,link->epoch,err,errlen);
    } else {
        joined=collab_join_inner(link->room,link->room_key,0,1,
            link->invite_id,link->isk,link->opk,0,NULL,NULL,0,link->epoch,
            err,errlen);
    }
    if (!joined) goto disconnect;
    if (owner && !owner_file_present &&
        !collab_owner_store(link->room,owner_sk,link->opk,err,errlen)) {
        collab_leave_room();
        goto fail;
    }
    sodium_memzero(owner_sk,sizeof(owner_sk));
    sodium_memzero(owner_pk,sizeof(owner_pk));
    sodium_memzero(existing_sk,sizeof(existing_sk));
    sodium_memzero(existing_pk,sizeof(existing_pk));
    return 1;
disconnect:
    collab_disconnect();
fail:
    sodium_memzero(owner_sk,sizeof(owner_sk));
    sodium_memzero(owner_pk,sizeof(owner_pk));
    sodium_memzero(existing_sk,sizeof(existing_sk));
    sodium_memzero(existing_pk,sizeof(existing_pk));
    return 0;
}
int collab_join_link(const CollabLink *link, const char *nick_override,
    char *err, size_t errlen) {
    return collab_join_link_tls(link,nick_override,NULL,NULL,NULL,err,errlen);
}
/* Fetch and parse GET /v1/codes/<code> from a LAN or self-hosted
   director. The response is public ciphertext plus the client's salt. */
static int collab_http_json_timeout(const char *url, const char *post,
    char **out, size_t *outlen, long *status_out, long timeout_s,
    long connect_s);

static int collab_code_get(const char *authority, unsigned port,
    const char *code, CollabCodeBlob *blob, char *room,
    size_t roomcap, char *err, size_t errlen) {
    char url[512];
    char *body=NULL;
    size_t bodylen=0;
    long status=0;
    cJSON *root=NULL;
    const cJSON *w_item, *room_item, *kdf, *alg, *salt, *mem, *ops;
    size_t outlen=0;
    int ok=0;
    if (snprintf(url,sizeof(url),"http://%s:%u/v1/codes/%s",
            authority,port,code)>=
            (int)sizeof(url))
        return 0;
    if (!collab_http_json_timeout(url,NULL,&body,&bodylen,&status,5L,3L) ||
        status!=200 || memchr(body,0,bodylen))
        goto done;
    root=cJSON_ParseWithLengthOpts(body,bodylen+1,NULL,1);
    if (!root) goto done;
    w_item=cJSON_GetObjectItemCaseSensitive(root,"w");
    room_item=cJSON_GetObjectItemCaseSensitive(root,"room");
    kdf=cJSON_GetObjectItemCaseSensitive(root,"kdf");
    if (!cJSON_IsString(w_item) || !w_item->valuestring || !cJSON_IsObject(kdf))
        goto done;
    if (!cp_b64_decode(w_item->valuestring,blob->w,sizeof(blob->w),
            &outlen) || (outlen!=CL_CODE_W_V1 && outlen!=CL_CODE_W_V2))
        goto done;
    blob->wlen=outlen;
    if (outlen==CL_CODE_W_V1) {
        if (!cJSON_IsString(room_item) || !ccr_room_ok(room_item->valuestring))
            goto done;
        snprintf(room,roomcap,"%s",room_item->valuestring);
    } else {
        room[0]=0;
    }
    alg=cJSON_GetObjectItemCaseSensitive(kdf,"alg");
    salt=cJSON_GetObjectItemCaseSensitive(kdf,"salt");
    mem=cJSON_GetObjectItemCaseSensitive(kdf,"memlimit");
    ops=cJSON_GetObjectItemCaseSensitive(kdf,"ops");
    if (!cJSON_IsString(alg) || !alg->valuestring ||
        strcmp(alg->valuestring,"argon2id13") ||
        !cJSON_IsString(salt) || !salt->valuestring ||
        !cp_b64_decode(salt->valuestring,blob->salt,sizeof(blob->salt),
            &outlen) || outlen!=sizeof(blob->salt) ||
        !cJSON_IsNumber(mem) || !cJSON_IsNumber(ops) ||
        !(mem->valuedouble>=16.0*1024*1024 &&
          mem->valuedouble<=512.0*1024*1024) ||
        !(ops->valuedouble>=1 && ops->valuedouble<=10))
        goto done;
    blob->memlimit=(uint32_t)mem->valuedouble;
    blob->ops=(unsigned)ops->valuedouble;
    if (mem->valuedouble!=blob->memlimit || ops->valuedouble!=blob->ops ||
        (blob->wlen==CL_CODE_W_V2 &&
         (blob->memlimit!=CL_CODE_MEMLIMIT || blob->ops!=CL_CODE_OPS)))
        goto done;
    blob->argon2id=1;
    ok=1;
done:
    cJSON_Delete(root);
    if (body) {
        sodium_memzero(body,bodylen);
        free(body);
    }
    if (!ok && err && errlen)
        snprintf(err,errlen,"collab: join-code lookup failed");
    return ok;
}
int collab_resolve_code(const char *host, unsigned port, int plaintext,
    const char *code, const char *passphrase, CollabLink *link,
    char *err, size_t errlen) {
    CollabCodeBlob blob;
    char authority[CL_HOST_MAX+8], room[27], canonical[CL_CODE_LEN+1];
    int ok=0;
    memset(&blob,0,sizeof(blob));
    if (!link) return 0;
    memset(link,0,sizeof(*link));
    if (!host || !port || port>65535 || !plaintext || !code || !passphrase ||
        (strcmp(host,"localhost") && !collab_lan_host_ok(host)) ||
        !collab_url_host(host,authority,sizeof(authority)) ||
        !cl_code_normalize(code,canonical,sizeof(canonical),0)) {
        collab_fail(err,errlen,"collab: bad join-code target");
        return 0;
    }
    if (!collab_join_host_allowed(host)) {
        collab_fail(err,errlen,"collab: join-code host is not allowlisted");
        return 0;
    }
    if (!collab_code_get(authority,port,canonical,&blob,room,
            sizeof(room),err,errlen))
        goto done;
    snprintf(link->host,sizeof(link->host),"%s",host);
    link->port=port;
    link->plaintext=plaintext;
    snprintf(link->room,sizeof(link->room),"%s",room);
    ok=cl_code_unwrap(&blob,canonical,passphrase,link,err,errlen);
done:
    if (!ok) cl_link_clear(link);
    sodium_memzero(&blob,sizeof(blob));
    return ok;
}
int collab_join_code(const char *host, unsigned port, int plaintext,
    const char *code, const char *passphrase, char *err, size_t errlen) {
    CollabLink link;
    if (!collab_resolve_code(host,port,plaintext,code,passphrase,&link,err,errlen))
        return 0;
    int ok=collab_join_link(&link,NULL,err,errlen);
    cl_link_clear(&link);
    return ok;
}
int collab_join_lan_lobby(const char *host, unsigned port, const char *room,
    char *err, size_t errlen) {
    CollabConfig cfg;
    char url[512], authority[512];
    if (!collab_lan_host_ok(host) || !port || port>65535 ||
        !ccr_room_ok(room) ||
        !collab_url_host(host,authority,sizeof(authority))) {
        collab_fail(err,errlen,"collab: bad LAN lobby target");
        return 0;
    }
    snprintf(url,sizeof(url),"ws://%s:%u/v1",authority,port);
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"%s",url);
    if (!collab_connect(&cfg,err,errlen)) return 0;
    if (!collab_join_inner(room,NULL,0,0,NULL,NULL,NULL,0,NULL,NULL,1,-1,
            err,errlen)) {
        collab_disconnect();
        return 0;
    }
    return 1;
}
/* Reconnect after a transport drop (§10.4): resume the remembered session
   with the rotated token, falling back to the original admission when the
   token is dead (expired, consumed, or the director restarted). Replays
   and the last-eval compare run through the normal join path, so missed
   evals apply exactly like a late join. */
int collab_reconnect(char *err, size_t errlen) {
    char url[sizeof(collab_last.url)];
    char room_id[CCR_ROOM_ID_LEN+1];
    uint8_t room_key[CCR_KEY_BYTES];
    uint8_t resume[32];
    uint8_t invite_id[16], isk[CCR_SK_BYTES];
    uint8_t owner_seed[CCR_SEED_BYTES];
    int as_owner, via_invite, via_lobby, have_resume, have_owner_seed;
    int epoch;
    CollabConfig cfg;
    if (!collab_last.valid) {
        collab_fail(err,errlen,"collab: no session to resume (join first)");
        return 0;
    }
    snprintf(url,sizeof(url),"%s",collab_last.url);
    snprintf(room_id,sizeof(room_id),"%s",collab_last.room_id);
    memcpy(room_key,collab_last.room_key,sizeof(room_key));
    as_owner=collab_last.as_owner;
    via_invite=collab_last.via_invite;
    via_lobby=collab_last.via_lobby;
    epoch=collab_last.key_epoch;
    have_resume=collab_last.have_resume;
    memcpy(resume,collab_last.resume,sizeof(resume));
    memcpy(invite_id,collab_last.invite_id,sizeof(invite_id));
    memcpy(isk,collab_last.isk,sizeof(isk));
    have_owner_seed=collab_last.have_owner_seed;
    memcpy(owner_seed,collab_last.owner_seed,sizeof(owner_seed));
    if (!url[0] || !ccr_room_ok(room_id)) {
        collab_fail(err,errlen,"collab: no session to resume (join first)");
        goto fail;
    }
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"%s",url);
    snprintf(cfg.ca_file,sizeof(cfg.ca_file),"%s",collab_tls_ca);
    snprintf(cfg.client_cert,sizeof(cfg.client_cert),"%s",
        collab_tls_client_cert);
    snprintf(cfg.client_key,sizeof(cfg.client_key),"%s",collab_tls_client_key);
    if (!collab_connect(&cfg,err,errlen)) goto fail;
    if (have_resume && collab_join_inner(room_id,room_key,0,0,NULL,NULL,
            NULL,1,resume,have_owner_seed?owner_seed:NULL,0,epoch,err,errlen)) {
        sodium_memzero(room_key,sizeof(room_key));
        sodium_memzero(resume,sizeof(resume));
        sodium_memzero(isk,sizeof(isk));
        sodium_memzero(owner_seed,sizeof(owner_seed));
        return 1;
    }
    /* Resume failed (or no token): re-handshake, then re-admit the
       original way. Admission material may be spent (single-use invite),
       which surfaces here as the director's refusal. */
    if (have_resume)
        log_console("Jam: resume refused, re-admitting");
    if (!collab_connect(&cfg,err,errlen)) goto fail;
    if (via_lobby) {
        int ok=collab_join_inner(room_id,NULL,0,0,NULL,NULL,NULL,0,
            NULL,NULL,1,-1,err,errlen);
        sodium_memzero(room_key,sizeof(room_key));
        sodium_memzero(resume,sizeof(resume));
        sodium_memzero(isk,sizeof(isk));
        sodium_memzero(owner_seed,sizeof(owner_seed));
        return ok;
    }
    if (via_invite) {
        int ok=collab_join_inner(room_id,room_key,0,1,invite_id,isk,NULL,
            0,NULL,NULL,0,epoch,err,errlen);
        sodium_memzero(room_key,sizeof(room_key));
        sodium_memzero(resume,sizeof(resume));
        sodium_memzero(isk,sizeof(isk));
        sodium_memzero(owner_seed,sizeof(owner_seed));
        return ok;
    }
    {
        int ok=collab_join_inner(room_id,room_key,as_owner,0,NULL,NULL,
            NULL,0,NULL,have_owner_seed?owner_seed:NULL,0,epoch,err,errlen);
        sodium_memzero(room_key,sizeof(room_key));
        sodium_memzero(resume,sizeof(resume));
        sodium_memzero(isk,sizeof(isk));
        sodium_memzero(owner_seed,sizeof(owner_seed));
        return ok;
    }
fail:
    sodium_memzero(room_key,sizeof(room_key));
    sodium_memzero(resume,sizeof(resume));
    sodium_memzero(isk,sizeof(isk));
    sodium_memzero(owner_seed,sizeof(owner_seed));
    return 0;
}
int collab_eval_send(int slot, const char *body, char *err, size_t errlen) {
    char *json=NULL;
    uint8_t *enc=NULL;
    size_t enclen=0, length;
    char *b64=NULL;
    cJSON *req=NULL;
    uint64_t seq;
    int ok=0;
    if (!collab_transport || !collab_joined_flag ||
        (!collab_have_roomkey && !collab_lobby_mode) ||
        !collab_have_keys) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (slot<0 || slot>=CP_SLOTS_MAX || !body) {
        collab_fail(err,errlen,"collab: bad slot or body");
        return 0;
    }
    length=strlen(body);
    if (length>CP_EVAL_BODY_MAX) {
        collab_fail(err,errlen,"collab: body exceeds 256 KiB");
        return 0;
    }
    /* Local first: listeners never write, and editors need the slot to be
       theirs, shared or unclaimed. The director enforces the same rule. */
    if (!collab_can_write(slot)) {
        collab_fail(err,errlen,"collab: slot is not writable for you");
        return 0;
    }
    seq=++collab_author_seq[slot];
    if (!seq) seq=++collab_author_seq[slot];
    /* Rejoin replays our own last_eval into the high-water marks while
       the send counter restarts at zero; never emit at or below what
       already applied, or our own (and every peer's) duplicate gate
       drops the fresh eval. Monotonic per-slot send seqs can never look
       like replays. */
    const uint64_t *seen=collab_eval_watermark(collab_self_pk,slot,0);
    if (seen && seq<=*seen) seq=*seen+1;
    if (!seq) seq=1;
    collab_author_seq[slot]=seq;
    json=ccr_eval_json(slot,seq,body);
    if (!json) {
        collab_fail(err,errlen,"collab: bad eval record");
        return 0;
    }
    if (collab_lobby_mode) {
        /* Public lobby: no room key exists, so the eval JSON travels as
           base64 in the same opaquely-relayed enc field the director
           broadcasts. Receivers verify the joined author and slot rights
           before applying; confidentiality is absent by lobby design,
           exactly like the plaintext doc frames. */
        b64=collab_b64enc((const uint8_t *)json,strlen(json));
        free(json);
        if (!b64) {
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
    } else {
        if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,
                collab_key_epoch_value,CCR_CTRL_EVAL,(uint16_t)slot,
                collab_self_pk,collab_self_sk,(const uint8_t *)json,
                strlen(json),&enc,&enclen)) {
            free(json);
            collab_fail(err,errlen,"collab: could not seal eval");
            return 0;
        }
        free(json);
        b64=collab_b64enc(enc,enclen);
        sodium_memzero(enc,enclen);
        free(enc);
        if (!b64) {
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
    }
    req=cJSON_CreateObject();
    if (!req) {
        free(b64);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(req,"t","eval_req");
    cJSON_AddNumberToObject(req,"slot",(double)slot);
    cJSON_AddStringToObject(req,"enc",b64);
    free(b64);
    ok=collab_send_json(req);
    cJSON_Delete(req);
    if (!ok) collab_fail(err,errlen,"collab: eval_req send failed");
    return ok;
}
int collab_slider_send(int slot, int site, double value, char *err,
    size_t errlen) {
    char *json=NULL, *b64=NULL;
    uint8_t *enc=NULL;
    size_t enclen=0;
    cJSON *req=NULL;
    uint64_t num=0;
    unsigned den=1;
    int ok;
    if (!collab_transport || !collab_joined_flag || !collab_synced_flag ||
        (!collab_have_roomkey && !collab_lobby_mode) ||
        !collab_have_keys) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (!collab_have_slider_echo) {
        collab_fail(err,errlen,"collab: director does not confirm sliders");
        return 0;
    }
    if (slot<0 || slot>=CP_SLOTS_MAX || site<0 || !isfinite(value)) {
        collab_fail(err,errlen,"collab: bad slider target");
        return 0;
    }
    if (!collab_slider_writable(collab_self_member,slot)) {
        collab_fail(err,errlen,"collab: slot is not writable for you");
        return 0;
    }
    if (!collab_slider_target(&num,&den)) {
        collab_fail(err,errlen,"collab: room clock not synced yet");
        return 0;
    }
    json=ccr_slider_json(site,value,num,den);
    if (!json) {
        collab_fail(err,errlen,"collab: bad slider record");
        return 0;
    }
    if (collab_lobby_mode) {
        b64=collab_b64enc((const uint8_t *)json,strlen(json));
        free(json);
        if (!b64) {
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
    } else {
        if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,
                collab_key_epoch_value,CCR_CTRL_SLIDER,(uint16_t)slot,
                collab_self_pk,collab_self_sk,(const uint8_t *)json,
                strlen(json),&enc,&enclen)) {
            free(json);
            collab_fail(err,errlen,"collab: could not seal slider");
            return 0;
        }
        free(json);
        b64=collab_b64enc(enc,enclen);
        sodium_memzero(enc,enclen);
        free(enc);
        if (!b64) {
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
    }
    req=cJSON_CreateObject();
    if (!req || !cJSON_AddStringToObject(req,"t","slider") ||
        !cJSON_AddNumberToObject(req,"slot",slot) ||
        !cJSON_AddStringToObject(req,"enc",b64)) {
        cJSON_Delete(req);
        free(b64);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    free(b64);
    ok=collab_send_json(req);
    cJSON_Delete(req);
    if (!ok) collab_fail(err,errlen,"collab: slider send failed");
    return ok;
}
int collab_submit_edit(int slot, size_t a_byte, size_t b_byte,
    const char *text_utf8, char *err, size_t errlen) {
    char *current=NULL;
    uint8_t *update=NULL;
    size_t update_len=0, current_len, text_len;
    int allowed, ok=0;
    if (slot<0 || slot>=CP_SLOTS_MAX || !text_utf8 || a_byte>b_byte) {
        collab_fail(err,errlen,"collab doc: bad edit");
        return 0;
    }
    allowed=collab_editor_can_write(slot);
    if (!allowed) {
        collab_fail(err,errlen,"collab: slot is not writable for you");
        return 0;
    }
    if (!collab_doc_ensure_slot(slot,err,errlen)) return 0;
    current=cd_text(slot,err,errlen);
    if (!current) {
        if (cd_slot_quarantined(slot)) collab_doc_resync_begin(slot);
        return 0;
    }
    current_len=strlen(current);
    text_len=strlen(text_utf8);
    if (a_byte>current_len) a_byte=current_len;
    if (b_byte>current_len) b_byte=current_len;
    if (text_len>CP_EVAL_BODY_MAX ||
        current_len-(b_byte-a_byte)>CP_EVAL_BODY_MAX-text_len) {
        collab_fail(err,errlen,"collab doc: text exceeds 256 KiB");
        goto done;
    }
    if (!cd_apply_local(slot,a_byte,b_byte,text_utf8,&update,&update_len,
            err,errlen)) goto done;
    /* The local edit is accepted even while offline or if the socket write
       fails. The next successful resync carries it as a kind=4 diff. */
    if (!collab_update_empty(update,update_len) && collab_transport &&
        collab_joined_flag &&
        (collab_have_roomkey || collab_lobby_mode) && collab_have_keys &&
        !collab_send_doc_frame(1,slot,update,update_len))
        log_console("Jam: edit for slot %d queued (send failed or too large)",
            slot);
    ok=1;
done:
    if (cd_slot_quarantined(slot)) collab_doc_resync_begin(slot);
    if (update) sodium_memzero(update,update_len);
    free(update);
    free(current);
    return ok;
}
int collab_doc_deltas(int slot, char **json_out) {
    if (!json_out) return 0;
    *json_out=NULL;
    if (slot<0 || slot>=CP_SLOTS_MAX || !collab_doc_pending[slot]) return 0;
    *json_out=collab_doc_pending[slot];
    collab_doc_pending[slot]=NULL;
    return 1;
}
char *collab_doc_text(int slot) {
    char *text;
    if (slot<0 || slot>=CP_SLOTS_MAX) return NULL;
    if (!collab_doc_known[slot]) return strdup("");
    text=cd_text(slot,NULL,0);
    if (!text && cd_slot_quarantined(slot)) {
        collab_doc_resync_begin(slot);
        return strdup("");
    }
    return text;
}
int collab_session_remembered(void) {
    return collab_last.valid?1:0;
}
int collab_editor_can_write(int slot) {
    if (slot<0 || slot>=CP_SLOTS_MAX || collab_doc_resyncing[slot]) return 0;
    return collab_joined_flag?collab_can_write(slot):
        (collab_last.valid && collab_doc_writable[slot]);
}
static int collab_doc_undo_redo(int slot, int redo, char *err, size_t errlen) {
    uint8_t *update=NULL;
    size_t update_len=0;
    int ok=0;
    if (!collab_editor_can_write(slot)) {
        collab_fail(err,errlen,"collab: slot is not writable for you");
        return 0;
    }
    if (!collab_doc_known[slot]) {
        collab_fail(err,errlen,"collab: document is not available");
        return 0;
    }
    if (!(redo?cd_redo(slot,&update,&update_len,err,errlen):
            cd_undo(slot,&update,&update_len,err,errlen))) {
        if (cd_slot_quarantined(slot)) collab_doc_resync_begin(slot);
        return 0;
    }
    if (!update || !update_len) {
        collab_fail(err,errlen,redo?"nothing to redo":"nothing to undo");
        free(update);
        return 0;
    }
    if (collab_transport && collab_joined_flag &&
        (collab_have_roomkey || collab_lobby_mode) && collab_have_keys &&
        !collab_send_doc_frame(1,slot,update,update_len))
        log_console("Jam: %s for slot %d queued (send failed or too large)",
            redo?"redo":"undo",slot);
    ok=1;
    if (update) sodium_memzero(update,update_len);
    free(update);
    return ok;
}
int collab_doc_undo(int slot, char *err, size_t errlen) {
    return collab_doc_undo_redo(slot,0,err,errlen);
}
int collab_doc_redo(int slot, char *err, size_t errlen) {
    return collab_doc_undo_redo(slot,1,err,errlen);
}
/* --- user-facing session actions (M2) --- */
int collab_send_profile_update(char *err, size_t errlen) {
    char *sealed=NULL;
    cJSON *msg=NULL;
    int ok=0;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    sealed=collab_lobby_mode?collab_lobby_profile():collab_sealed_profile();
    if (!sealed) {
        collab_fail(err,errlen,"collab: could not seal profile");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        free(sealed);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","profile_update");
    cJSON_AddStringToObject(msg,"enc",sealed);
    ok=collab_send_json(msg);
    if (ok) collab_member_profile(collab_member_find(collab_self_member),
        sealed);
    free(sealed);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: profile_update send failed");
    return ok;
}
int collab_send_solos_off(int off, char *err, size_t errlen) {
    cJSON *msg=NULL;
    int ok;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","room_update");
    if (off) cJSON_AddTrueToObject(msg,"solos_off");
    else cJSON_AddFalseToObject(msg,"solos_off");
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: room_update send failed");
    return ok;
}
int collab_send_tempo(double cps, char *err, size_t errlen) {
    cJSON *msg=NULL;
    int ok;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (!(cps>0) || cps>4 || !isfinite(cps)) {
        collab_fail(err,errlen,"collab: cps in (0,4] required");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","tempo_req");
    cJSON_AddNumberToObject(msg,"cps",cps);
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: tempo_req send failed");
    return ok;
}
/* Shared sender for slot_create/slot_update/slot_delete. The director
   enforces owner/ACL/role rules; the client pre-checks the obvious local
   cases (listener self, unwritable roster state) for a fast error. */
static int collab_send_slot_op(cJSON *msg, int slot, char *err,
    size_t errlen) {
    int ok;
    if (!collab_transport || !collab_joined_flag) {
        cJSON_Delete(msg);
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (slot<0 || slot>=CP_SLOTS_MAX) {
        cJSON_Delete(msg);
        collab_fail(err,errlen,"collab: slot 0-15 required");
        return 0;
    }
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: slot op send failed");
    return ok;
}
/* Seals a slot name the way the roster opener expects: type-3 record
   under the room control subkey, verified against the signing member.
   Names travel sealed (§14.5); the director only routes the blob. */
static char *collab_seal_slot_name(int slot, const char *name) {
    uint8_t *enc=NULL;
    size_t enclen=0, length;
    char *out=NULL;
    if (!name || (length=strlen(name))==0 || length>COLLAB_ROOM_NAME_MAX)
        return NULL;
    if (!ccr_seal_ctrl(collab_sub_ctrl,collab_roomid,
            collab_key_epoch_value,CCR_CTRL_SLOT_NAME,(uint16_t)slot,
            collab_self_pk,collab_self_sk,(const uint8_t *)name,length,
            &enc,&enclen)) {
        return NULL;
    }
    out=collab_b64enc(enc,enclen);
    sodium_memzero(enc,enclen);
    free(enc);
    return out;
}
/* Moderation UI backing (§7, §13.5): create/rename/delete/share/mute a
   slot. owner_or_zero 0 means self (the default); naming a slot owned by
   someone else is refused locally because the roster opener verifies the
   name against the owner's key. share replaces the whole write list;
   share NULL/0 keeps the director default (owner alone on create). */
int collab_slot_create(int slot, const char *name, uint32_t owner_or_zero,
    const uint32_t *share, size_t share_n, char *err, size_t errlen) {
    cJSON *msg=NULL;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (slot<0 || slot>=CP_SLOTS_MAX) {
        collab_fail(err,errlen,"collab: slot 0-15 required");
        return 0;
    }
    if (share_n>16) {
        collab_fail(err,errlen,"collab: at most 16 shares");
        return 0;
    }
    if (name && (owner_or_zero!=0 && owner_or_zero!=collab_self_member)) {
        collab_fail(err,errlen,"collab: only the owner names their slot");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","slot_create");
    cJSON_AddNumberToObject(msg,"slot",(double)slot);
    if (name) {
        char *sealed=collab_seal_slot_name(slot,name);
        if (!sealed) {
            cJSON_Delete(msg);
            collab_fail(err,errlen,"collab: bad slot name");
            return 0;
        }
        cJSON_AddStringToObject(msg,"slot_name",sealed);
        free(sealed);
    }
    if (owner_or_zero) cJSON_AddNumberToObject(msg,"owner",
        (double)owner_or_zero);
    if (share && share_n) {
        cJSON *acl=cJSON_CreateObject(), *write=cJSON_CreateArray();
        size_t i;
        if (!acl || !write) {
            cJSON_Delete(acl);
            cJSON_Delete(write);
            cJSON_Delete(msg);
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
        for (i=0;i<share_n;i++)
            cJSON_AddItemToArray(write,
                cJSON_CreateNumber((double)share[i]));
        cJSON_AddItemToObject(acl,"write",write);
        cJSON_AddItemToObject(msg,"acl",acl);
    }
    return collab_send_slot_op(msg,slot,err,errlen);
}
int collab_slot_rename(int slot, const char *name, char *err,
    size_t errlen) {
    cJSON *msg=NULL;
    char *sealed=NULL;
    if (!collab_transport || !collab_joined_flag || !collab_have_keys) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    sealed=collab_seal_slot_name(slot,name);
    if (!sealed) {
        collab_fail(err,errlen,"collab: bad slot name");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        free(sealed);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","slot_update");
    cJSON_AddNumberToObject(msg,"slot",(double)slot);
    cJSON_AddStringToObject(msg,"slot_name",sealed);
    free(sealed);
    return collab_send_slot_op(msg,slot,err,errlen);
}
int collab_slot_set_muted(int slot, int muted, char *err, size_t errlen) {
    cJSON *msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","slot_update");
    cJSON_AddNumberToObject(msg,"slot",(double)slot);
    if (muted) cJSON_AddTrueToObject(msg,"muted");
    else cJSON_AddFalseToObject(msg,"muted");
    return collab_send_slot_op(msg,slot,err,errlen);
}
int collab_slot_share(int slot, const uint32_t *member_ids, size_t n,
    char *err, size_t errlen) {
    cJSON *msg=NULL, *acl=NULL, *write=NULL;
    size_t i;
    if (n>16) {
        collab_fail(err,errlen,"collab: at most 16 shares");
        return 0;
    }
    msg=cJSON_CreateObject();
    acl=cJSON_CreateObject();
    write=cJSON_CreateArray();
    if (!msg || !acl || !write) {
        cJSON_Delete(msg);
        cJSON_Delete(acl);
        cJSON_Delete(write);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    for (i=0;i<n;i++)
        cJSON_AddItemToArray(write,cJSON_CreateNumber((double)member_ids[i]));
    cJSON_AddItemToObject(acl,"write",write);
    cJSON_AddStringToObject(msg,"t","slot_update");
    cJSON_AddNumberToObject(msg,"slot",(double)slot);
    cJSON_AddItemToObject(msg,"acl",acl);
    return collab_send_slot_op(msg,slot,err,errlen);
}
int collab_slot_delete(int slot, char *err, size_t errlen) {
    cJSON *msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","slot_delete");
    cJSON_AddNumberToObject(msg,"slot",(double)slot);
    return collab_send_slot_op(msg,slot,err,errlen);
}
/* Room policy (owner only, §7 room_update). Quantum [0,1] means live. */
int collab_room_set_locked(int locked, char *err, size_t errlen) {
    cJSON *msg=NULL;
    int ok;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","room_update");
    if (locked) cJSON_AddTrueToObject(msg,"locked");
    else cJSON_AddFalseToObject(msg,"locked");
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: room_update send failed");
    return ok;
}
int collab_room_set_quantum(uint64_t num, unsigned den, char *err,
    size_t errlen) {
    cJSON *msg=NULL, *q=NULL;
    int ok;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (num>=9007199254740992ULL || (den!=1 && den!=2 && den!=4 &&
            den!=8 && den!=16 && den!=32 && den!=64)) {
        collab_fail(err,errlen,"collab: bad quantum");
        return 0;
    }
    msg=cJSON_CreateObject();
    q=cJSON_CreateArray();
    if (!msg || !q) {
        cJSON_Delete(msg);
        cJSON_Delete(q);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddItemToArray(q,cJSON_CreateNumber((double)num));
    cJSON_AddItemToArray(q,cJSON_CreateNumber((double)den));
    cJSON_AddStringToObject(msg,"t","room_update");
    cJSON_AddItemToObject(msg,"quantum",q);
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: room_update send failed");
    return ok;
}
/* Owner-signed tempo holder list (Q2): replaces the whole set, so an
   empty list revokes everyone. Signed with the room owner key when the
   rooms file has one, else with the session key for Phase-1 bootstrap
   rooms (whose registered opk is the creator's member key). The
   director verifies against the registered opk either way. */
int collab_send_tempo_grant(const uint32_t *member_ids, size_t n,
    char *err, size_t errlen) {
    uint8_t pks[16][32];
    uint8_t osk[64], opk[32], sig[64];
    uint8_t *b64=NULL;
    cJSON *msg=NULL, *list=NULL;
    size_t i, b64len=0;
    int ok=0, have_osk=0;
    size_t b64cap;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (!collab_am_owner) {
        collab_fail(err,errlen,"collab: only the room owner grants tempo");
        return 0;
    }
    if (!member_ids && n) {
        collab_fail(err,errlen,"collab: no holder list");
        return 0;
    }
    if (n>16) {
        collab_fail(err,errlen,"collab: at most 16 holders");
        return 0;
    }
    for (i=0;i<n;i++) {
        int at=collab_member_find(member_ids[i]);
        if (at<0) {
            collab_fail(err,errlen,"collab: unknown member");
            return 0;
        }
        memcpy(pks[i],collab_members[at].pk,sizeof(pks[i]));
    }
    {
        /* Prefer the room owner key, but only when it matches the joined
           room's registered opk; fall back to the session member key for
           bootstrap rooms whose opk is the owner member. This also ignores
           stale files from other rooms. */
        uint8_t file_osk[64], file_opk[32];
        if (collab_have_opk && collab_owner_read(collab_roomid,file_osk,
                file_opk) &&
            !memcmp(file_opk,collab_opk,sizeof(file_opk))) {
            memcpy(osk,file_osk,sizeof(osk));
            have_osk=1;
        } else if (collab_am_owner && collab_have_keys &&
            collab_have_opk &&
            !memcmp(collab_opk,collab_self_pk,sizeof(collab_opk))) {
            memcpy(osk,collab_self_sk,sizeof(osk));
            have_osk=1;
        } else {
            collab_fail(err,errlen,"collab: no signing key for this room");
        }
        sodium_memzero(file_osk,sizeof(file_osk));
        sodium_memzero(file_opk,sizeof(file_opk));
        if (!have_osk) return 0;
    }
    if (!ccr_tempo_grant_sign(osk,collab_roomid,
            n?(const uint8_t *)pks:NULL,n,sig)) {
        sodium_memzero(osk,sizeof(osk));
        collab_fail(err,errlen,"collab: could not sign grant");
        return 0;
    }
    sodium_memzero(osk,sizeof(osk));
    /* 88 chars for the signature plus ~45 per holder. */
    b64cap=n*45+128;
    b64=malloc(b64cap);
    if (!b64) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    b64len=cp_b64_encode(sig,sizeof(sig),(char *)b64,b64cap);
    if (!b64len) {
        free(b64);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    msg=cJSON_CreateObject();
    list=cJSON_CreateArray();
    if (!msg || !list) {
        cJSON_Delete(msg);
        cJSON_Delete(list);
        free(b64);
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    for (i=0;i<n;i++) {
        char pk[64];
        if (!cp_b64_encode(pks[i],sizeof(pks[i]),pk,sizeof(pk)) ||
            !cJSON_AddItemToArray(list,cJSON_CreateString(pk))) {
            cJSON_Delete(msg);
            cJSON_Delete(list);
            free(b64);
            collab_fail(err,errlen,"collab: out of memory");
            return 0;
        }
        sodium_memzero(pks[i],sizeof(pks[i]));
    }
    sodium_memzero(opk,sizeof(opk));
    cJSON_AddStringToObject(msg,"t","tempo_grant");
    cJSON_AddItemToObject(msg,"members",list);
    cJSON_AddStringToObject(msg,"osig",(const char *)b64);
    free(b64);
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) collab_fail(err,errlen,"collab: tempo_grant send failed");
    return ok;
}
int collab_room_delete(char *err, size_t errlen) {
    cJSON *msg;
    int ok;
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (!collab_am_owner) {
        collab_fail(err,errlen,"collab: only the owner deletes the room");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","room_delete");
    ok=collab_send_json(msg);
    cJSON_Delete(msg);
    if (!ok) {
        collab_fail(err,errlen,"collab: room_delete send failed");
        return 0;
    }
    /* The director closes every member and destroys the room. Treat the
       successful send as the end of this local session; there is no ack. */
    collab_leave_room();
    return 1;
}
int collab_leave_room(void) {
    if (collab_transport && collab_joined_flag) {
        cJSON *msg=cJSON_CreateObject();
        if (msg) {
            cJSON_AddStringToObject(msg,"t","leave");
            collab_send_json(msg);
            cJSON_Delete(msg);
        }
    }
    /* Explicit leave drops the member record server-side, so there is
       nothing to resume and no offline document state to carry. */
    collab_last_clear();
    track_clear_pending();
    collab_doc_session_reset();
    collab_disconnect();
    return 1;
}
int collab_member_verified(uint32_t id) {
    int at=collab_member_find(id);
    if (at<0 || at>=collab_nmembers) return 0;
    return collab_members[at].verified?1:0;
}
/* Owner-only invite creation (§14.2): mints a certificate with the room
   owner key, registers it with the director, and returns the link
   material. The invite secret never leaves this machine except through
   the returned out-of-band string. */
static int collab_live_invite_link(const char *id_b32,
    const uint8_t isk[64], CollabLink *link);
/* Generate the code/passphrase and attach the wrapped blob to an already
   built invite_create message. Returns 1 on success. */
static int collab_invite_attach_code(cJSON *msg, const char *id_text,
    const uint8_t isk[CCR_SK_BYTES], CollabInviteCode *out, char *err,
    size_t errlen) {
    CollabCodeBlob blob;
    CollabLink link;
    char *w_b64=NULL, *salt_b64=NULL;
    cJSON *code_obj=NULL, *kdf=NULL;
    int ok=0;
    memset(&blob,0,sizeof(blob));
    memset(&link,0,sizeof(link));
    if (out) memset(out,0,sizeof(*out));
    if (!msg || !id_text || !isk || !out) goto done;
    if (!cl_code_generate(out->code,out->passphrase) ||
        !collab_live_invite_link(id_text,isk,&link) ||
        !cl_code_wrap(&link,out->code,out->passphrase,&blob,err,errlen))
        goto done;
    cl_link_clear(&link);
    w_b64=collab_b64enc(blob.w,blob.wlen);
    salt_b64=collab_b64enc(blob.salt,sizeof(blob.salt));
    if (!w_b64 || !salt_b64) goto done;
    code_obj=cJSON_CreateObject();
    kdf=cJSON_CreateObject();
    if (!code_obj || !kdf) goto done;
    if (!cJSON_AddStringToObject(code_obj,"code",out->code) ||
        !cJSON_AddStringToObject(code_obj,"w",w_b64) ||
        !cJSON_AddStringToObject(kdf,"alg","argon2id13") ||
        !cJSON_AddStringToObject(kdf,"salt",salt_b64))
        goto done;
    cJSON_AddNumberToObject(kdf,"memlimit",(double)blob.memlimit);
    cJSON_AddNumberToObject(kdf,"ops",(double)blob.ops);
    if (!cJSON_AddItemToObject(code_obj,"kdf",kdf)) goto done;
    kdf=NULL;
    if (!cJSON_AddItemToObject(msg,"code",code_obj)) goto done;
    code_obj=NULL;
    ok=1;
done:
    if (code_obj) cJSON_Delete(code_obj);
    if (kdf) cJSON_Delete(kdf);
    free(w_b64);
    free(salt_b64);
    cl_link_clear(&link);
    sodium_memzero(&blob,sizeof(blob));
    if (!ok) {
        if (out) sodium_memzero(out,sizeof(*out));
        if (err && errlen)
            snprintf(err,errlen,"collab: could not build the join code");
    }
    return ok;
}
static int collab_invite_create_inner(int role, unsigned max_uses,
    unsigned long ttl_s, char out_id[27], char out_isk_b64[88],
    CollabInviteCode *code_out, char *err, size_t errlen) {
    CollabInvite invite;
    uint8_t isk[CCR_SK_BYTES], osk[CCR_SK_BYTES];
    uint8_t file_opk[CCR_PK_BYTES];
    uint64_t now_s, expires;
    unsigned long ttl;
    uint16_t uses;
    int have_osk=0;
    cJSON *msg=NULL;
    char *ipk_b64=NULL, *osig_b64=NULL, *isk_b64=NULL;
    char id_text[27];
    if (!collab_transport || !collab_joined_flag) {
        collab_fail(err,errlen,"collab: join a room first");
        return 0;
    }
    if (!collab_am_owner) {
        collab_fail(err,errlen,"collab: only the owner makes invites");
        return 0;
    }
    if (role!=CCR_ROLE_EDITOR && role!=CCR_ROLE_LISTENER) {
        collab_fail(err,errlen,"collab: role is 1 (editor) or 2 (listener)");
        return 0;
    }
    if (!out_id || !out_isk_b64) {
        collab_fail(err,errlen,"collab: no invite output");
        return 0;
    }
    ttl=ttl_s<1?1:ttl_s;
    if (ttl>7ul*24ul*3600ul) ttl=7ul*24ul*3600ul;
    uses=max_uses<1?1:max_uses>65535?65535:(uint16_t)max_uses;
    /* Unix seconds per §14.2 (now_seconds is monotonic uptime). */
    now_s=(uint64_t)time(NULL);
    expires=now_s+(uint64_t)ttl;
    if (expires<now_s+1) expires=now_s+1;
    if (collab_have_opk && collab_owner_read(collab_roomid,osk,
            file_opk) &&
        !memcmp(file_opk,collab_opk,sizeof(file_opk))) {
        have_osk=1;
    } else if (collab_am_owner && collab_have_keys && collab_have_opk &&
        !memcmp(collab_opk,collab_self_pk,sizeof(collab_opk))) {
        memcpy(osk,collab_self_sk,sizeof(osk));
        have_osk=1;
    } else {
        collab_fail(err,errlen,"collab: no signing key for this room");
    }
    sodium_memzero(file_opk,sizeof(file_opk));
    if (!have_osk) return 0;
    if (!ccr_invite_create(osk,collab_roomid,role,
            collab_key_epoch_value,expires,uses,&invite,isk)) {
        sodium_memzero(osk,sizeof(osk));
        collab_fail(err,errlen,"collab: could not mint invite");
        return 0;
    }
    sodium_memzero(osk,sizeof(osk));
    if (cp_b32_encode(invite.invite_id,sizeof(invite.invite_id),id_text,
            sizeof(id_text))!=26) {
        sodium_memzero(&invite,sizeof(invite));
        sodium_memzero(isk,sizeof(isk));
        collab_fail(err,errlen,"collab: bad invite id");
        return 0;
    }
    ipk_b64=collab_b64enc(invite.ipk,sizeof(invite.ipk));
    osig_b64=collab_b64enc(invite.osig,sizeof(invite.osig));
    isk_b64=collab_b64enc(isk,sizeof(isk));
    if (!ipk_b64 || !osig_b64 || !isk_b64) {
        free(ipk_b64);
        free(osig_b64);
        free(isk_b64);
        sodium_memzero(&invite,sizeof(invite));
        sodium_memzero(isk,sizeof(isk));
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    msg=cJSON_CreateObject();
    if (!msg) {
        free(ipk_b64);
        free(osig_b64);
        free(isk_b64);
        sodium_memzero(&invite,sizeof(invite));
        sodium_memzero(isk,sizeof(isk));
        collab_fail(err,errlen,"collab: out of memory");
        return 0;
    }
    cJSON_AddStringToObject(msg,"t","invite_create");
    cJSON_AddStringToObject(msg,"invite_id",id_text);
    cJSON_AddStringToObject(msg,"ipk",ipk_b64);
    cJSON_AddNumberToObject(msg,"role",(double)role);
    cJSON_AddNumberToObject(msg,"epoch",(double)collab_key_epoch_value);
    cJSON_AddNumberToObject(msg,"expires",(double)expires);
    cJSON_AddNumberToObject(msg,"max_uses",(double)uses);
    cJSON_AddStringToObject(msg,"osig",osig_b64);
    free(ipk_b64);
    free(osig_b64);
    sodium_memzero(&invite,sizeof(invite));
    if (code_out && !collab_invite_attach_code(msg,id_text,isk,code_out,
            err,errlen)) {
        cJSON_Delete(msg);
        free(isk_b64);
        sodium_memzero(isk,sizeof(isk));
        return 0;
    }
    if (!collab_send_json(msg)) {
        cJSON_Delete(msg);
        free(isk_b64);
        sodium_memzero(isk,sizeof(isk));
        if (code_out) sodium_memzero(code_out,sizeof(*code_out));
        collab_fail(err,errlen,"collab: invite_create send failed");
        return 0;
    }
    cJSON_Delete(msg);
    snprintf(out_id,27,"%s",id_text);
    snprintf(out_isk_b64,88,"%s",isk_b64);
    free(isk_b64);
    sodium_memzero(isk,sizeof(isk));
    return 1;
}
int collab_invite_create(int role, unsigned max_uses, unsigned long ttl_s,
    char out_id[27], char out_isk_b64[88], char *err, size_t errlen) {
    return collab_invite_create_inner(role,max_uses,ttl_s,out_id,
        out_isk_b64,NULL,err,errlen);
}
int collab_invite_create_code(int role, unsigned max_uses,
    unsigned long ttl_s, char out_id[27], char out_isk_b64[88],
    CollabInviteCode *code, char *err, size_t errlen) {
    return collab_invite_create_inner(role,max_uses,ttl_s,out_id,
        out_isk_b64,code,err,errlen);
}
/* Live room fields for a freshly minted invite. Used for link building
   and for the join-code wrapper; no I/O. */
static int collab_live_invite_link(const char *id_b32,
    const uint8_t isk[64], CollabLink *link) {
    const char *rest;
    size_t hostlen, outlen=0;
    unsigned port=443;
    int plaintext=0;
    if (!link || !id_b32 || !isk || !collab_url[0] ||
        !collab_joined_flag || !collab_have_roomkey)
        return 0;
    rest=strstr(collab_url,"://");
    if (!rest) return 0;
    if (!strncmp(collab_url,"ws://",5)) {
        plaintext=1;
        port=80;
    } else if (!strncmp(collab_url,"wss://",6)) {
        port=443;
    } else {
        return 0;
    }
    rest+=3;
    hostlen=strcspn(rest,"/?#");
    memset(link,0,sizeof(*link));
    if (!cl_parse_authority(rest,hostlen,link->host,sizeof(link->host),port,
            &port)) return 0;
    link->kind=COLLAB_LINK_INVITE;
    link->port=port;
    link->plaintext=plaintext;
    (void)snprintf(link->room,sizeof(link->room),"%s",collab_roomid);
    memcpy(link->opk,collab_opk,sizeof(link->opk));
    memcpy(link->room_key,collab_roomkey,sizeof(link->room_key));
    link->epoch=collab_key_epoch_value;
    memcpy(link->isk,isk,64);
    if (strlen(id_b32)!=26 ||
        !cp_b32_decode(id_b32,link->invite_id,sizeof(link->invite_id),
            &outlen) || outlen!=sizeof(link->invite_id))
        return 0;
    return 1;
}
int collab_invite_link(const char *id_b32, const char *isk_b64,
    char *out, size_t cap) {
    CollabLink link;
    uint8_t isk[64];
    size_t outlen=0;
    int ok=0;
    if (!out || !cap || !id_b32 || !isk_b64) return 0;
    out[0]=0;
    if (!cp_b64_decode(isk_b64,isk,sizeof(isk),&outlen) ||
        outlen!=sizeof(isk)) {
        sodium_memzero(isk,sizeof(isk));
        return 0;
    }
    if (collab_live_invite_link(id_b32,isk,&link))
        ok=cl_build_link(&link,0,out,cap)>0;
    cl_link_clear(&link);
    sodium_memzero(isk,sizeof(isk));
    return ok;
}
/* Random room id: 16 bytes as 26 lowercase base32 chars (no padding). */
static void collab_b32(const uint8_t *in, char *out) {
    static const char alphabet[]="abcdefghijklmnopqrstuvwxyz234567";
    uint32_t window=0;
    int have=0, at=0, i;
    for (i=0;i<16;i++) {
        window=(window<<8)|in[i];
        have+=8;
        while (have>=5 && at<26) {
            have-=5;
            out[at++] = alphabet[(window>>have)&31];
        }
    }
    if (at<26) out[at++] = alphabet[(window<<(5-have))&31];
    out[at]=0;
}
int collab_generate_room(char *room_id_out, uint8_t key_out[32]) {
    uint8_t raw[16];
    if (!room_id_out || !key_out) return 0;
    randombytes_buf(raw,sizeof(raw));
    collab_b32(raw,room_id_out);
    sodium_memzero(raw,sizeof(raw));
    if (!ccr_room_ok(room_id_out)) return 0;
    randombytes_buf(key_out,32);
    return 1;
}
/* --- public room creation: PoW + POST /v1/rooms (§18.4) --- */
static int collab_http_origin(char *out, size_t cap) {
    const char *rest;
    size_t hostlen;
    int w;
    if (!out || !cap || !collab_url[0]) return 0;
    if (!strncmp(collab_url,"ws://",5)) {
        rest=collab_url+5;
        hostlen=strcspn(rest,"/?#");
        if (!hostlen || hostlen>512) return 0;
        w=snprintf(out,cap,"http://%.*s",(int)hostlen,rest);
    } else if (!strncmp(collab_url,"wss://",6)) {
        rest=collab_url+6;
        hostlen=strcspn(rest,"/?#");
        if (!hostlen || hostlen>512) return 0;
        w=snprintf(out,cap,"https://%.*s",(int)hostlen,rest);
    } else return 0;
    return w>0 && (size_t)w<cap;
}
static size_t collab_http_write(void *contents, size_t size, size_t nmemb,
    void *userp) {
    CollabBlobBody *body=userp;
    if (size && nmemb>(65536-body->len)/size) return 0;
    return collab_blob_write(contents,size,nmemb,userp);
}
static int collab_http_json_timeout(const char *url, const char *post,
    char **out, size_t *outlen, long *status_out, long timeout_s,
    long connect_s) {
    CURL *h=NULL;
    struct curl_slist *hdrs=NULL;
    CollabBlobBody body={0};
    CURLcode code;
    long status=0;
    int ok=0;
    if (out) *out=NULL;
    if (outlen) *outlen=0;
    if (status_out) *status_out=0;
    if (!url || !out || !outlen) return 0;
    h=curl_easy_init();
    if (!h) return 0;
    if (post) {
        hdrs=curl_slist_append(hdrs,"Content-Type: application/json");
        if (!hdrs) goto done;
    }
    curl_easy_setopt(h,CURLOPT_URL,url);
    if (hdrs) curl_easy_setopt(h,CURLOPT_HTTPHEADER,hdrs);
    curl_easy_setopt(h,CURLOPT_TIMEOUT,timeout_s);
    curl_easy_setopt(h,CURLOPT_CONNECTTIMEOUT,connect_s);
    curl_easy_setopt(h,CURLOPT_HAPPY_EYEBALLS_TIMEOUT_MS,200L);
    curl_easy_setopt(h,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(h,CURLOPT_FOLLOWLOCATION,0L);
    curl_easy_setopt(h,CURLOPT_PROXY,"");
    if (post) {
        curl_easy_setopt(h,CURLOPT_POST,1L);
        curl_easy_setopt(h,CURLOPT_POSTFIELDS,post);
        curl_easy_setopt(h,CURLOPT_POSTFIELDSIZE,(long)strlen(post));
    }
    if (!strncmp(url,"https://",8)) {
        curl_easy_setopt(h,CURLOPT_SSL_VERIFYPEER,1L);
        curl_easy_setopt(h,CURLOPT_SSL_VERIFYHOST,2L);
        if (collab_tls_ca[0])
            curl_easy_setopt(h,CURLOPT_CAINFO,collab_tls_ca);
        if (collab_tls_client_cert[0] && collab_tls_client_key[0]) {
            curl_easy_setopt(h,CURLOPT_SSLCERT,collab_tls_client_cert);
            curl_easy_setopt(h,CURLOPT_SSLKEY,collab_tls_client_key);
        }
    }
    curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,collab_http_write);
    curl_easy_setopt(h,CURLOPT_WRITEDATA,&body);
    code=curl_easy_perform(h);
    if (code==CURLE_OK)
        curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&status);
    if (status_out) *status_out=status;
    if (code==CURLE_OK && status==200 && body.data &&
        body.len<=65536) {
        *out=(char *)body.data;
        *outlen=body.len;
        body.data=NULL;
        ok=1;
    }
done:
    if (body.data) {
        sodium_memzero(body.data,body.len);
        free(body.data);
    }
    if (hdrs) curl_slist_free_all(hdrs);
    if (h) curl_easy_cleanup(h);
    return ok;
}
static int collab_http_json(const char *url, const char *post, char **out,
    size_t *outlen, long *status_out) {
    return collab_http_json_timeout(url,post,out,outlen,status_out,30L,8L);
}
static void collab_lan_label(char *out, size_t cap, const char *in) {
    size_t i=0;
    if (!out || !cap) return;
    while (in && *in && i+1<cap) {
        unsigned char c=(unsigned char)*in++;
        out[i++]=(c>=0x20 && c!=0x7f)?(char)c:'?';
    }
    out[i]=0;
    if (!out[0]) snprintf(out,cap,"room");
}

static unsigned collab_lan_count(const cJSON *item) {
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
        item->valuedouble<0 || item->valuedouble>65535 ||
        floor(item->valuedouble)!=item->valuedouble) return 0;
    return (unsigned)item->valuedouble;
}

int collab_lan_rooms(const CollabLanNode *node, CollabLanRoom *out, int cap,
    char *err, size_t errlen) {
    char url[640], *text=NULL;
    char authority[512];
    size_t len=0;
    long status=0;
    cJSON *root=NULL, *rooms, *entry;
    const cJSON *fp_item;
    int n=0;
    if (!node || !collab_lan_host_ok(node->host) || !node->port ||
        node->port>65535 || strnlen(node->fp,sizeof(node->fp))!=COLLAB_LAN_FP_MAX ||
        !out || cap<=0 || !collab_url_host(node->host,authority,
            sizeof(authority))) {
        collab_fail(err,errlen,"collab: bad LAN room target");
        return 0;
    }
    snprintf(url,sizeof(url),"http://%s:%u/v1/rooms",authority,node->port);
    if (!collab_http_json_timeout(url,NULL,&text,&len,&status,5L,3L)) {
        collab_fail(err,errlen,status?
            "collab: LAN room list refused":"collab: LAN node unreachable");
        return 0;
    }
    root=cJSON_ParseWithLength(text,len);
    free(text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        collab_fail(err,errlen,"collab: bad LAN room list");
        return 0;
    }
    fp_item=cJSON_GetObjectItemCaseSensitive(root,"fp");
    if (!cJSON_IsString(fp_item) ||
        strcmp(fp_item->valuestring,node->fp)) {
        cJSON_Delete(root);
        collab_fail(err,errlen,"collab: LAN node fingerprint changed");
        return 0;
    }
    rooms=cJSON_GetObjectItemCaseSensitive(root,"rooms");
    if (!cJSON_IsArray(rooms)) {
        cJSON_Delete(root);
        collab_fail(err,errlen,"collab: bad LAN room list");
        return 0;
    }
    cJSON_ArrayForEach(entry,rooms) {
        const cJSON *label, *pub, *room, *invite, *members, *max;
        if (!cJSON_IsObject(entry) || n>=cap) continue;
        label=cJSON_GetObjectItemCaseSensitive(entry,"label");
        pub=cJSON_GetObjectItemCaseSensitive(entry,"public");
        room=cJSON_GetObjectItemCaseSensitive(entry,"room");
        invite=cJSON_GetObjectItemCaseSensitive(entry,"invite");
        members=cJSON_GetObjectItemCaseSensitive(entry,"members");
        max=cJSON_GetObjectItemCaseSensitive(entry,"max");
        memset(&out[n],0,sizeof(out[n]));
        collab_lan_label(out[n].label,sizeof(out[n].label),
            cJSON_IsString(label)?label->valuestring:"room");
        out[n].public_room=cJSON_IsTrue(pub);
        if (out[n].public_room) {
            if (!cJSON_IsString(room) || !ccr_room_ok(room->valuestring))
                continue;
            snprintf(out[n].room,sizeof(out[n].room),"%s",
                room->valuestring);
        }
        out[n].invite=cJSON_IsTrue(invite);
        out[n].members=collab_lan_count(members);
        out[n].max_members=collab_lan_count(max);
        n++;
    }
    cJSON_Delete(root);
    return n;
}

static int collab_pow_ok(const uint8_t hash[32], unsigned bits) {
    unsigned zero=0, i;
    for (i=0;i<32;i++) {
        uint8_t v=hash[i];
        if (!v) { zero+=8; if (zero>=bits) return 1; continue; }
        while (!(v&0x80)) { zero++; v<<=1; if (zero>=bits) return 1; }
        break;
    }
    return zero>=bits;
}
static int collab_public_room_create(char room[27], uint8_t key[32],
    uint8_t owner_seed[32], uint8_t owner_sk[64], uint8_t owner_pk[32],
    int *fallback, char *err, size_t errlen) {
    char base[640], url[768], *text=NULL, *post=NULL;
    const char *token=getenv("TOMPOUCE_COLLAB_CREATION_TOKEN");
    size_t textlen=0;
    cJSON *pow=NULL, *body=NULL;
    const cJSON *salt_item, *bits_item, *room_item;
    uint8_t salt[16], hash[32], msg[16+8+32];
    size_t saltlen=0;
    uint64_t nonce, limit, i;
    unsigned bits;
    long status=0;
    int ok=0;
    if (fallback) *fallback=0;
    if (token && *token) {
        size_t i;
        if (strnlen(token,65)!=64) {
            collab_fail(err,errlen,
                "collab: creation token must be 64 hex characters");
            return 0;
        }
        for (i=0;i<64;i++) {
            if (!isxdigit((unsigned char)token[i])) {
                collab_fail(err,errlen,
                    "collab: creation token must be 64 hex characters");
                return 0;
            }
        }
    }
    if (!collab_http_origin(base,sizeof(base))) {
        collab_fail(err,errlen,"collab: no HTTP origin for PoW");
        return 0;
    }
    snprintf(url,sizeof(url),"%s/v1/pow",base);
    if (!collab_http_json(url,NULL,&text,&textlen,&status)) {
        if (status==429) {
            collab_fail(err,errlen,"collab: room creation quota reached");
        } else {
            collab_fail(err,errlen,
                "collab: proof-of-work challenge unavailable");
            if (fallback && (status==404 || status==405 ||
                    status==501))
                *fallback=1;
        }
        return 0;
    }
    pow=cJSON_ParseWithLength(text,textlen);
    if (!pow || !cJSON_IsObject(pow) ||
        !(salt_item=cJSON_GetObjectItemCaseSensitive(pow,"salt")) ||
        !cJSON_IsString(salt_item) ||
        !cp_b64_decode(salt_item->valuestring,salt,sizeof(salt),&saltlen) ||
        saltlen!=sizeof(salt) ||
        !(bits_item=cJSON_GetObjectItemCaseSensitive(pow,"bits")) ||
        !cJSON_IsNumber(bits_item) || bits_item->valuedouble<1 ||
        bits_item->valuedouble>20 ||
        floor(bits_item->valuedouble)!=bits_item->valuedouble) {
        collab_fail(err,errlen,"collab: bad proof-of-work challenge");
        goto done;
    }
    bits=(unsigned)bits_item->valuedouble;
    randombytes_buf(key,32);
    randombytes_buf(owner_seed,32);
    if (crypto_sign_seed_keypair(owner_pk,owner_sk,owner_seed)!=0) {
        collab_fail(err,errlen,"collab: owner key generation failed");
        goto done;
    }
    /* Expected work is 2^bits, so stopping exactly there fails about
       1/e of the time. Allow a 32x tail; 2e-14 failure at 16 bits. */
    limit=(1ULL<<bits)*32;
    for (nonce=0;nonce<limit;nonce++) {
        for (i=0;i<16;i++) msg[i]=salt[i];
        for (i=0;i<8;i++) msg[16+i]=(uint8_t)(nonce>>(56-8*i));
        memcpy(msg+24,owner_pk,32);
        crypto_hash_sha256(hash,msg,sizeof(msg));
        if (collab_pow_ok(hash,bits)) break;
    }
    if (nonce>=limit) {
        collab_fail(err,errlen,"collab: proof-of-work exhausted");
        goto done;
    }
    body=cJSON_CreateObject();
    if (!body) {
        collab_fail(err,errlen,"collab: out of memory");
        goto done;
    }
    {
        char opk_b64[64], salt_b64[64];
        cJSON *pobj=cJSON_CreateObject();
        if (!pobj || cp_b64_encode(owner_pk,32,opk_b64,sizeof(opk_b64))==0 ||
            cp_b64_encode(salt,sizeof(salt),salt_b64,sizeof(salt_b64))==0) {
            cJSON_Delete(pobj);
            collab_fail(err,errlen,"collab: out of memory");
            goto done;
        }
        cJSON_AddStringToObject(pobj,"salt",salt_b64);
        cJSON_AddNumberToObject(pobj,"nonce",(double)nonce);
        cJSON_AddStringToObject(body,"opk",opk_b64);
        cJSON_AddItemToObject(body,"pow",pobj);
        if (token && *token)
            cJSON_AddStringToObject(body,"token",token);
    }
    post=cJSON_PrintUnformatted(body);
    if (!post) {
        collab_fail(err,errlen,"collab: out of memory");
        goto done;
    }
    free(text);
    text=NULL;
    textlen=0;
    snprintf(url,sizeof(url),"%s/v1/rooms",base);
    if (!collab_http_json(url,post,&text,&textlen,&status)) {
        if (status==429) {
            collab_fail(err,errlen,"collab: room creation quota reached");
        } else if (status==403) {
            collab_fail(err,errlen,"collab: room creation refused "
                "(closed instance or invite token required)");
        } else {
            collab_fail(err,errlen,"collab: room creation refused");
            if (fallback && (status==404 || status==405 ||
                    status==501))
                *fallback=1;
        }
        goto done;
    }
    {
        cJSON *reply=cJSON_ParseWithLength(text,textlen);
        if (!reply ||
            !(room_item=cJSON_GetObjectItemCaseSensitive(reply,"room")) ||
            !cJSON_IsString(room_item) || !room_item->valuestring ||
            strlen(room_item->valuestring)!=26 ||
            !ccr_room_ok(room_item->valuestring)) {
            cJSON_Delete(reply);
            collab_fail(err,errlen,"collab: bad room creation reply");
            goto done;
        }
        snprintf(room,27,"%s",room_item->valuestring);
        cJSON_Delete(reply);
    }
    ok=1;
done:
    cJSON_Delete(pow);
    cJSON_Delete(body);
    if (post) {
        sodium_memzero(post,strlen(post));
        free(post);
    }
    if (text) {
        sodium_memzero(text,textlen);
        free(text);
    }
    return ok;
}
int collab_host_room(char *err, size_t errlen) {
    char room_id[CCR_ROOM_ID_LEN+1];
    uint8_t key[32], owner_seed[32], owner_sk[CCR_SK_BYTES];
    uint8_t owner_pk[CCR_PK_BYTES];
    int ok=0, public_room=0, fallback=0;
    if (collab_joined()) {
        collab_fail(err,errlen,"Leave the current room before hosting");
        return 0;
    }
    if (!collab_transport || collab_current_state!=COLLAB_CONNECTED) {
        /* A fresh TUI (--collab never given, or a room left behind)
           has no transport. Reconnect to the last director instead of
           making the user restart: the remembered config carries the
           same URL, nick and TLS material as the last connect. */
        if (!collab_have_last_config) {
            collab_fail(err,errlen,"collab: connect first (use --collab URL or /collab join <link>)");
            return 0;
        }
        if (!collab_connect(&collab_last_config,err,errlen))
            return 0;
    }
    memset(room_id,0,sizeof(room_id));
    memset(key,0,sizeof(key));
    memset(owner_seed,0,sizeof(owner_seed));
    memset(owner_sk,0,sizeof(owner_sk));
    memset(owner_pk,0,sizeof(owner_pk));
    if (collab_public_room_create(room_id,key,owner_seed,owner_sk,owner_pk,
            &fallback,err,errlen))
        public_room=1;
    else if (!fallback) {
        goto done;
    } else if (!collab_generate_room(room_id,key)) {
        collab_fail(err,errlen,"collab: no randomness available");
        goto done;
    }
    if (public_room) {
        ok=collab_join_inner(room_id,key,1,0,NULL,NULL,NULL,0,NULL,
            owner_seed,0,-1,err,errlen);
        if (ok) ok=collab_owner_store(room_id,owner_sk,owner_pk,err,errlen);
    } else {
        ok=collab_join_room(room_id,key,1,err,errlen);
        if (ok && !collab_owner_store(room_id,collab_self_sk,collab_self_pk,
                err,errlen)) {
            collab_leave_room();
            ok=0;
        }
    }
    if (!ok && public_room) collab_leave_room();
done:
    sodium_memzero(key,sizeof(key));
    sodium_memzero(owner_seed,sizeof(owner_seed));
    sodium_memzero(owner_sk,sizeof(owner_sk));
    sodium_memzero(owner_pk,sizeof(owner_pk));
    return ok;
}
const char *collab_room_id(void) {
    return collab_roomid[0]?collab_roomid:"";
}
int collab_solos_off(void) {
    return collab_solos_off_flag?1:0;
}
int collab_room_locked(void) {
    return collab_locked_flag?1:0;
}
/* Current room quantum ([0,1] is live). Returns nonzero and fills the
   pair when joined (always valid: live by default). */
int collab_room_quantum(uint64_t *num, unsigned *den) {
    if (num) *num=collab_quantum_num;
    if (den) *den=collab_quantum_den;
    return collab_joined_flag?1:0;
}
uint16_t collab_key_epoch(void) {
    return collab_key_epoch_value;
}
int collab_member_ids(uint32_t *out, int cap) {
    int i, n=0;
    if (!out || cap<=0) return 0;
    for (i=0;i<collab_nmembers && n<cap;i++)
        if (!collab_members[i].left) out[n++]=collab_members[i].id;
    return n;
}
int collab_room_slots(int *out, int cap) {
    int i, n=0;
    if (!out || cap<=0) return 0;
    for (i=0;i<collab_room_n && n<cap;i++) out[n++]=collab_room[i].slot;
    return n;
}
int collab_allow_list(CollabCap cap, const char *room, char *out,
    size_t outcap, int cap_n) {
    CollabAllowRoom *table=collab_allow_table(cap);
    int ri, i, n=0;
    /* out is cap_n rows of COLLAB_ALLOW_TARGET_MAX+1 bytes. */
    if (!table || !out || !outcap || cap_n<=0) return 0;
    if (!collab_allow_valid(room,"x")) return 0;
    if (!collab_consent_loaded) collab_consent_load();
    ri=-1;
    for (i=0;i<COLLAB_ALLOW_ROOMS_MAX;i++) {
        if (!strcmp(table[i].room,room)) {
            ri=i;
            break;
        }
    }
    if (ri<0) return 0;
    for (i=0;i<table[ri].ntargets && n<cap_n;i++) {
        snprintf(out+(size_t)n*outcap,outcap,"%s",table[ri].targets[i]);
        n++;
    }
    return n;
}
