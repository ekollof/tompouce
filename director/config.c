/* Strict operator configuration: a small key=value file with defaults
   and CLI overrides. Unknown or duplicate keys fail closed. */
#include "config.h"
#include "session.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define CONFIG_MAX 65536
void director_settings_default(DirectorSettings *settings) {
    if (!settings) return;
    settings->room_creation=DIRECTOR_ROOM_CREATION_OPEN;
    settings->store_total_bytes=0;
    settings->max_connections=DIRECTOR_SESSIONS_MAX;
    settings->max_queued_bytes=DIRECTOR_SESSION_TX_MAX;
    settings->max_rooms=DIRECTOR_ROOMS_MAX;
    settings->room_idle_days=14;
    settings->max_members_per_room=DIRECTOR_MEMBERS_MAX;
    settings->invites_per_room=DIRECTOR_INVITES_MAX;
    settings->creation_tokens_file[0]=0;
}
int director_room_creation_parse(const char *value, int *out) {
    if (!value || !out) return 0;
    if (!strcmp(value,"open-pow")) {
        *out=DIRECTOR_ROOM_CREATION_OPEN;
        return 1;
    }
    if (!strcmp(value,"invite-only")) {
        *out=DIRECTOR_ROOM_CREATION_INVITE;
        return 1;
    }
    if (!strcmp(value,"closed")) {
        *out=DIRECTOR_ROOM_CREATION_CLOSED;
        return 1;
    }
    return 0;
}
const char *director_room_creation_name(int mode) {
    if (mode==DIRECTOR_ROOM_CREATION_INVITE) return "invite-only";
    return mode==DIRECTOR_ROOM_CREATION_CLOSED?"closed":"open-pow";
}
static char *trim(char *text) {
    char *end;
    if (!text) return text;
    while (isspace((unsigned char)*text)) text++;
    end=text+strlen(text);
    while (end>text && isspace((unsigned char)end[-1])) *--end=0;
    return text;
}
static int parse_u64(const char *text, uint64_t *out) {
    char *end=NULL;
    unsigned long long value;
    if (!text || !*text || *text=='-' || *text=='+' ||
        !isdigit((unsigned char)*text)) return 0;
    errno=0;
    value=strtoull(text,&end,10);
    if (errno || !end || *end) return 0;
    *out=(uint64_t)value;
    return 1;
}
static int config_error(char *err, size_t errlen, const char *path,
    unsigned line, const char *what) {
    if (err && errlen>0)
        snprintf(err,errlen,"%s:%u: %s",path,line,what);
    return 0;
}
int director_settings_parse(const char *path, DirectorSettings *settings,
    char *err, size_t errlen) {
    struct stat st;
    char *text=NULL;
    char *line;
    int fd=-1;
    size_t got=0, length;
    unsigned lineno=0;
    int seen_room=0, seen_store=0, seen_tokens=0, seen_conn=0, seen_queue=0;
    int seen_max_rooms=0, seen_idle=0, seen_members=0, seen_invites=0;
    int ok=0;
    if (err && errlen>0) err[0]=0;
    if (!path || !*path || !settings)
        return config_error(err,errlen,path?path:"(config)",0,
            "invalid configuration path");
    director_settings_default(settings);
    fd=open(path,O_RDONLY|O_NONBLOCK
#ifdef O_CLOEXEC
        |O_CLOEXEC
#endif
        );
    if (fd<0) {
        snprintf(err,errlen,"%s: %s",path,strerror(errno));
        return 0;
    }
    if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_size<0 ||
        (uint64_t)st.st_size>CONFIG_MAX) {
        close(fd);
        return config_error(err,errlen,path,0,
            "configuration must be a regular file up to 64 KiB");
    }
    length=(size_t)st.st_size;
    text=malloc(length+1);
    if (!text) {
        close(fd);
        return config_error(err,errlen,path,0,"out of memory");
    }
    while (got<length) {
        ssize_t n=read(fd,text+got,length-got);
        if (n<0) {
            if (errno==EINTR) continue;
            close(fd);
            free(text);
            snprintf(err,errlen,"%s: %s",path,strerror(errno));
            return 0;
        }
        if (n==0) break;
        got+=(size_t)n;
    }
    close(fd);
    text[got]=0;
    if (got!=length) {
        free(text);
        return config_error(err,errlen,path,0,"short configuration read");
    }
    if (memchr(text,0,length)) {
        free(text);
        return config_error(err,errlen,path,0,"embedded NUL in configuration");
    }
    line=text;
    while (line && *line) {
        char *next=strchr(line,'\n');
        char *key, *value, *eq;
        if (next) *next=0;
        lineno++;
        key=trim(line);
        if (*key && *key!='#') {
            eq=strchr(key,'=');
            if (!eq) {
                config_error(err,errlen,path,lineno,"expected key=value");
                goto done;
            }
            *eq=0;
            value=trim(eq+1);
            key=trim(key);
            if (!*key || !*value) {
                config_error(err,errlen,path,lineno,"empty key or value");
                goto done;
            }
            if (!strcmp(key,"room_creation")) {
                if (seen_room++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate room_creation");
                    goto done;
                }
                if (!director_room_creation_parse(value,
                        &settings->room_creation)) {
                    config_error(err,errlen,path,lineno,
                        "room_creation must be open-pow, invite-only or "
                        "closed");
                    goto done;
                }
            } else if (!strcmp(key,"store_total_bytes")) {
                if (seen_store++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate store_total_bytes");
                    goto done;
                }
                if (!parse_u64(value,&settings->store_total_bytes)) {
                    config_error(err,errlen,path,lineno,
                        "store_total_bytes must be a decimal byte count");
                    goto done;
                }
            } else if (!strcmp(key,"max_connections")) {
                if (seen_conn++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate max_connections");
                    goto done;
                }
                if (!parse_u64(value,&settings->max_connections) ||
                    settings->max_connections<1 ||
                    settings->max_connections>DIRECTOR_SESSIONS_MAX) {
                    config_error(err,errlen,path,lineno,
                        "max_connections must be 1..4096");
                    goto done;
                }
            } else if (!strcmp(key,"max_queued_bytes")) {
                if (seen_queue++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate max_queued_bytes");
                    goto done;
                }
                if (!parse_u64(value,&settings->max_queued_bytes) ||
                    settings->max_queued_bytes<4096 ||
                    settings->max_queued_bytes>DIRECTOR_SESSION_TX_MAX) {
                    config_error(err,errlen,path,lineno,
                        "max_queued_bytes must be 4096..67108864");
                    goto done;
                }
            } else if (!strcmp(key,"max_rooms")) {
                if (seen_max_rooms++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate max_rooms");
                    goto done;
                }
                if (!parse_u64(value,&settings->max_rooms) ||
                    settings->max_rooms<DIRECTOR_LOBBIES_MAX+8 ||
                    settings->max_rooms>DIRECTOR_ROOMS_MAX) {
                    config_error(err,errlen,path,lineno,
                        "max_rooms must be 16..512");
                    goto done;
                }
            } else if (!strcmp(key,"room_idle_days")) {
                if (seen_idle++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate room_idle_days");
                    goto done;
                }
                if (!parse_u64(value,&settings->room_idle_days) ||
                    settings->room_idle_days<1 ||
                    settings->room_idle_days>365) {
                    config_error(err,errlen,path,lineno,
                        "room_idle_days must be 1..365");
                    goto done;
                }
            } else if (!strcmp(key,"max_members_per_room")) {
                if (seen_members++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate max_members_per_room");
                    goto done;
                }
                if (!parse_u64(value,&settings->max_members_per_room) ||
                    settings->max_members_per_room<1 ||
                    settings->max_members_per_room>DIRECTOR_MEMBERS_MAX) {
                    config_error(err,errlen,path,lineno,
                        "max_members_per_room must be 1..16");
                    goto done;
                }
            } else if (!strcmp(key,"invites_per_room")) {
                if (seen_invites++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate invites_per_room");
                    goto done;
                }
                if (!parse_u64(value,&settings->invites_per_room) ||
                    settings->invites_per_room<1 ||
                    settings->invites_per_room>DIRECTOR_INVITES_MAX) {
                    config_error(err,errlen,path,lineno,
                        "invites_per_room must be 1..64");
                    goto done;
                }
            } else if (!strcmp(key,"creation_tokens_file")) {
                if (seen_tokens++) {
                    config_error(err,errlen,path,lineno,
                        "duplicate creation_tokens_file");
                    goto done;
                }
                if (value[0]!='/' || strlen(value)>=sizeof(
                        settings->creation_tokens_file)) {
                    config_error(err,errlen,path,lineno,
                        "creation_tokens_file must be an absolute path");
                    goto done;
                }
                snprintf(settings->creation_tokens_file,
                    sizeof(settings->creation_tokens_file),"%s",value);
            } else {
                config_error(err,errlen,path,lineno,"unknown key");
                goto done;
            }
        }
        if (!next) break;
        line=next+1;
    }
    ok=1;
done:
    free(text);
    return ok;
}
