/* Strict director configuration: known keys only, bounded file, defaults,
   CLI-compatible room_creation and store_total_bytes parsing. */
#include "../director/config.c"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static void write_config(char *path, const char *text) {
    char local[]="/tmp/tompouce-cfg-XXXXXX";
    int fd=mkstemp(local);
    size_t length=strlen(text);
    assert(fd>=0);
    assert(write(fd,text,length)==(ssize_t)length);
    close(fd);
    snprintf(path,64,"%s",local);
}
static void expect_bad(const char *text) {
    char path[]="/tmp/tompouce-cfg-XXXXXX";
    char err[256];
    DirectorSettings settings;
    write_config(path,text);
    assert(!director_settings_parse(path,&settings,err,sizeof(err)));
    assert(err[0]!=0);
    assert(unlink(path)==0);
}
int main(void) {
    char path[]="/tmp/tompouce-cfg-XXXXXX";
    char err[256];
    DirectorSettings settings;
    write_config(path,
        " # comment\nroom_creation = closed\n"
        "store_total_bytes = 1048576\n"
        "max_connections = 32\n"
        "max_queued_bytes = 131072\n"
        "max_rooms = 64\n"
        "room_idle_days = 30\n"
        "max_members_per_room = 8\n"
        "invites_per_room = 32\n");
    assert(director_settings_parse(path,&settings,err,sizeof(err)));
    assert(settings.room_creation==DIRECTOR_ROOM_CREATION_CLOSED);
    assert(settings.store_total_bytes==1048576);
    assert(settings.max_connections==32);
    assert(settings.max_queued_bytes==131072);
    assert(settings.max_rooms==64);
    assert(settings.room_idle_days==30);
    assert(settings.max_members_per_room==8);
    assert(settings.invites_per_room==32);
    assert(!strcmp(director_room_creation_name(settings.room_creation),
        "closed"));
    assert(unlink(path)==0);

    write_config(path,
        "max_rooms = 16\nroom_idle_days = 1\n"
        "max_rooms = 16\n");
    /* Duplicate key stays rejected even at the lower bound. */
    assert(!director_settings_parse(path,&settings,err,sizeof(err)));
    assert(unlink(path)==0);
    write_config(path,"max_rooms = 16\nroom_idle_days = 1\n");
    assert(director_settings_parse(path,&settings,err,sizeof(err)));
    assert(settings.max_rooms==16 && settings.room_idle_days==1);
    assert(unlink(path)==0);
    write_config(path,"max_rooms = 512\nroom_idle_days = 365\n");
    assert(director_settings_parse(path,&settings,err,sizeof(err)));
    assert(settings.max_rooms==512 && settings.room_idle_days==365);
    assert(unlink(path)==0);

    write_config(path,"room_creation=open-pow\nstore_total_bytes=0\n");
    assert(director_settings_parse(path,&settings,err,sizeof(err)));
    assert(settings.room_creation==DIRECTOR_ROOM_CREATION_OPEN);
    assert(settings.store_total_bytes==0);
    assert(unlink(path)==0);

    write_config(path,
        "room_creation = invite-only\n"
        "creation_tokens_file = /etc/tompouce/jam-tokens\n");
    assert(director_settings_parse(path,&settings,err,sizeof(err)));
    assert(settings.room_creation==DIRECTOR_ROOM_CREATION_INVITE);
    assert(!strcmp(settings.creation_tokens_file,
        "/etc/tompouce/jam-tokens"));
    assert(!strcmp(director_room_creation_name(settings.room_creation),
        "invite-only"));
    assert(unlink(path)==0);

    write_config(path,"# only defaults\n");
    assert(director_settings_parse(path,&settings,err,sizeof(err)));
    assert(settings.room_creation==DIRECTOR_ROOM_CREATION_OPEN);
    assert(settings.store_total_bytes==0);
    assert(settings.max_connections==DIRECTOR_SESSIONS_MAX);
    assert(settings.max_queued_bytes==DIRECTOR_SESSION_TX_MAX);
    assert(settings.max_rooms==DIRECTOR_ROOMS_MAX);
    assert(settings.room_idle_days==14);
    assert(settings.max_members_per_room==DIRECTOR_MEMBERS_MAX);
    assert(settings.invites_per_room==DIRECTOR_INVITES_MAX);
    assert(settings.creation_tokens_file[0]==0);
    assert(unlink(path)==0);

    expect_bad("unknown_key = 1\n");
    expect_bad("room_creation = closed\nroom_creation = open-pow\n");
    expect_bad("room_creation = invite-only\n"
        "creation_tokens_file = relative/tokens\n");
    expect_bad("room_creation = invite-only\n"
        "creation_tokens_file = /a\ncreation_tokens_file = /b\n");
    expect_bad("creation_tokens_file =\n");
    expect_bad("store_total_bytes = -1\n");
    expect_bad("store_total_bytes = nope\n");
    expect_bad("store_total_bytes = 12x\n");
    expect_bad("store_total_bytes = +12\n");
    expect_bad("max_connections = 0\n");
    expect_bad("max_connections = 4097\n");
    expect_bad("max_connections = nope\n");
    expect_bad("max_queued_bytes = 4095\n");
    expect_bad("max_queued_bytes = 67108865\n");
    expect_bad("max_rooms = 15\n");
    expect_bad("max_rooms = 513\n");
    expect_bad("max_rooms = nope\n");
    expect_bad("max_rooms = -1\n");
    expect_bad("room_idle_days = 0\n");
    expect_bad("room_idle_days = 366\n");
    expect_bad("room_idle_days = nope\n");
    expect_bad("max_members_per_room = 0\n");
    expect_bad("max_members_per_room = 17\n");
    expect_bad("max_members_per_room = nope\n");
    expect_bad("invites_per_room = 0\n");
    expect_bad("invites_per_room = 65\n");
    expect_bad("invites_per_room = nope\n");
    expect_bad("max_connections = 8\nmax_connections = 9\n");
    expect_bad("max_queued_bytes = 65536\nmax_queued_bytes = 131072\n");
    expect_bad("max_rooms = 32\nmax_rooms = 33\n");
    expect_bad("room_idle_days = 7\nroom_idle_days = 8\n");
    expect_bad("max_members_per_room = 8\nmax_members_per_room = 9\n");
    expect_bad("invites_per_room = 32\ninvites_per_room = 33\n");
    expect_bad("room_creation\n");
    expect_bad("room_creation = closed\nroom_creation\n");

    assert(!director_settings_parse("/does/not/exist",&settings,err,
        sizeof(err)));
    assert(err[0]!=0);

    {
        static const char binary[]="# prefix\n\0room_creation = closed\n";
        char bad[]="/tmp/tompouce-cfg-XXXXXX";
        int fd=mkstemp(bad);
        assert(fd>=0);
        assert(write(fd,binary,sizeof(binary)-1)==(ssize_t)(sizeof(binary)-1));
        assert(close(fd)==0);
        assert(!director_settings_parse(bad,&settings,err,sizeof(err)));
        assert(strstr(err,"embedded NUL"));
        assert(unlink(bad)==0);
        assert(mkfifo(bad,0600)==0);
        assert(!director_settings_parse(bad,&settings,err,sizeof(err)));
        assert(strstr(err,"regular file"));
        assert(unlink(bad)==0);
    }

    {
        char big[CONFIG_MAX+2];
        memset(big,'#',sizeof(big)-1);
        big[sizeof(big)-1]=0;
        expect_bad(big);
    }
    printf("director config ok\n");
    return 0;
}
