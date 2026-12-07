#ifndef DIRECTOR_CONFIG_H
#define DIRECTOR_CONFIG_H
#include <stddef.h>
#include <stdint.h>
enum {
    DIRECTOR_ROOM_CREATION_OPEN=0,
    DIRECTOR_ROOM_CREATION_INVITE=1,
    DIRECTOR_ROOM_CREATION_CLOSED=2
};
typedef struct {
    int room_creation;
    uint64_t store_total_bytes;
    uint64_t max_connections;
    uint64_t max_queued_bytes;
    uint64_t max_rooms;
    uint64_t room_idle_days;
    uint64_t max_members_per_room;
    uint64_t invites_per_room;
    char creation_tokens_file[1024];
} DirectorSettings;
void director_settings_default(DirectorSettings *settings);
int director_settings_parse(const char *path, DirectorSettings *settings,
    char *err, size_t errlen);
int director_room_creation_parse(const char *value, int *out);
const char *director_room_creation_name(int mode);
#endif
