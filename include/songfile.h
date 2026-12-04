#ifndef SONGFILE_H
#define SONGFILE_H
#include <stddef.h>

/* Whole-song persistence: every song-list track plus the editor buffer.
   Format v2: {"app":"tompouce","version":2,"bpm":N,"code":"...",
   "tracks":["..."],"active":i}. v1 files (no tracks) load as one track.
   editor_code is stored as "code" and in the active slot, so old
   readers still see the current buffer. */

/* Write path with editor_code + full song list (active slot = editor).
   `collab_origin` marks room-authored code; loading it shows a warning and
   the state autosave path refuses to restore it silently.
   Returns track count on success, -1 on failure (logs unless quiet). */
int songfile_save_tagged(const char *path, const char *editor_code,
    double bpm, int quiet, int collab_origin);
int songfile_save(const char *path, const char *editor_code, double bpm,
    int quiet);

/* 1 when the file carries `"collab_origin": true`, 0 otherwise or on a
   read/parse error. */
int songfile_collab_origin(const char *path);

/* Load path: replaces the song list, loads the active buffer into the
   engine (updates current_code). When editor_out is non-NULL it receives
   a malloc'd copy of the active track (caller frees) or NULL on failure.
   bpm_out gets the stored tempo (0 when absent); collab_origin_out gets
   1 for room-authored code. Returns track count, -1 on failure (logs
   unless quiet). */
int songfile_load_tagged(const char *path, char **editor_out,
    double *bpm_out, int quiet, int *collab_origin_out);
int songfile_load(const char *path, char **editor_out, double *bpm_out,
    int quiet);

#endif
