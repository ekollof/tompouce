#ifndef WEBSAMP_H
#define WEBSAMP_H
#include <cjson/cJSON.h>
#include <stdatomic.h>
#include "collab_samples.h"
#include "sounds.h"

/* Remote sample maps from Strudel samples(...).
   samples({ bd: 'bd/x.wav' }, 'https://host/pack/')
   samples({ bell: { b4: 'https://host/a.mp3' } })
   samples('github:user/repo')
   samples('https://host/strudel.json')
   The map is replaced on each code load. Audio files download
   into ~/.cache/tompouce/web the first time a name is played.
   http and https only; actual connection addresses must be public, including
   every redirect. Proxy environment variables are ignored for these assets. */

void websamp_load_code(const char *code);
/* JSON array of evaluated samples(...) argument arrays, from the JS host. */
void websamp_load_arguments(const char *json);
/* Catalog resolution does not modify the live sample map. Applying the
   returned catalog array (or NULL for inline maps only) never does I/O. */
char *websamp_catalog_request(const cJSON *calls);
cJSON *websamp_resolve_catalogs(const cJSON *calls, const atomic_int *cancelled);
void websamp_stage_arguments(const char *json);
void websamp_apply_catalogs(const cJSON *calls, const cJSON *catalogs);
/* Bounded text fetch with the same public-URL and redirect policy. Owned. */
char *websamp_fetch_text(const char *url);

/* Sample id, or -1 if this name is not in the map (caller falls
   back to a local bank or the built-in drum). midi < 0 picks the
   nearest pitch to MIDI 36 for a note-keyed name. "bd:1" selects slot 1.
   Plain arrays use MIDI 36 as their playback root, matching Strudel. */
int websamp_acquire(const char *token, double midi);
int websamp_slot_for(const char *token, double midi);

/* 1 if path is a regular file inside the web cache. */
int websamp_is_cache_file(const char *path);

/* Pre-activation prefetch (§11.3): fetch url through the existing
   public-URL policy and download path, so a room manifest entry is on
   disk before its eval stages. 1 when the file is present afterwards
   (cache hit or fresh download), 0 when the URL is rejected or the
   fetch fails. Runs synchronously on the caller (a worker/off-callback
   thread): never call it from the audio callback. */
int websamp_prefetch(const char *url);
/* Cache lookup without network: 1 with the local path when url maps to
   a present, magic-checked cache file, else 0. */
int websamp_cached_path(const char *url, char *out, size_t cap);
/* Mapped cache path for url (no existence check): 1 with the FNV-mapped
   file path when the URL has an audio extension and the cache is
   available, else 0. Lets tests and diagnostics pre-populate or inspect
   the file the downloader will use. */
int websamp_cache_path_for_url(const char *url, char *out, size_t cap);
/* Cumulative prefetch counters for trace proof (calls, successes). */
void websamp_prefetch_stats(int *calls, int *ok);
/* Snapshot the explicit sample slots loaded by the last code evaluation
   for the room manifest (§11.2): each ready (name, idx) whose URL has a
   present, magic-checked cache file, with its URL, SHA-256 and size.
   No network or downloads; unloaded entries are omitted. Returns the
   number written, or -1 when cap is too small or allocation fails. */
int websamp_manifest_entries(CsManifestEntry *out, size_t cap);

/* Test helpers. github spec includes the "github:" prefix.
   as_json appends strudel.json; otherwise the URL is a directory.
   websamp_default_url reads installed Dirt/piano/drum-machine catalogs
   overlaid with uzu-drumkit. It does not download, and a user
   samples() call does not change it. Index is the slot, not wrapped. */
int websamp_github_to_url(const char *spec, int as_json, char *out, int outlen);
int websamp_url_allowed(const char *url);
/* 1 when a fetch of url may open a connection. Public-address denial and
   remote-room samples consent both return 0 before any socket. */
int websamp_fetch_permitted(const char *url);
int websamp_resolve(const char *base, const char *rel, char *out, int outlen);
int websamp_name_count(void);
int websamp_slot_count(const char *name);
int websamp_slot_url(const char *name, int index, char *out, int outlen);
int websamp_slot_midi(const char *name, int index);
int websamp_default_url(const char *name, int index, char *out, int outlen);
/* Catalog snapshots only: never downloads audio. Explicit user maps win. */
int websamp_list_sounds(SoundInfo *out, int capacity);
unsigned websamp_revision(void);
/* Canonical local files referenced by all loaded default manifests, including
 * entries shadowed by later catalogs. Lookup does not perform file I/O. */
int websamp_manifest_contains(const char *absolute_path);

#endif
