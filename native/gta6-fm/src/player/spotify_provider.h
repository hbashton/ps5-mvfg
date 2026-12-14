#pragma once
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPOTIFY_CONTEXT_CAP 16
#define SPOTIFY_URI_BYTES 128
#define SPOTIFY_NAME_BYTES 80
#define SPOTIFY_TEXT_BYTES 128

enum spotify_provider_status {
    SPOTIFY_STATUS_OFFLINE = 0,
    SPOTIFY_STATUS_PAIRING = 1,
    SPOTIFY_STATUS_CONNECTING = 2,
    SPOTIFY_STATUS_READY = 3,
    SPOTIFY_STATUS_DISCONNECTED = 4,
    SPOTIFY_STATUS_REAUTHORIZE = 5,
    SPOTIFY_STATUS_ERROR = 6
};

enum spotify_context_kind {
    SPOTIFY_CONTEXT_ALBUM = 1,
    SPOTIFY_CONTEXT_PLAYLIST = 2
};

typedef struct spotify_context_item {
    char uri[SPOTIFY_URI_BYTES];
    char name[SPOTIFY_NAME_BYTES];
    uint32_t kind;
} spotify_context_item;

typedef struct spotify_provider_snapshot {
    uint32_t status;
    uint32_t recent_count;
    uint32_t favorite_count;
    uint32_t playing;
    uint32_t paused;
    uint32_t shuffle;
    uint32_t remote_context;
    uint32_t lists_revision;
    uint32_t audio_revision;
    char detail[SPOTIFY_TEXT_BYTES];
    char track[SPOTIFY_TEXT_BYTES];
    char artist[SPOTIFY_TEXT_BYTES];
    spotify_context_item recent[SPOTIFY_CONTEXT_CAP];
    spotify_context_item favorites[SPOTIFY_CONTEXT_CAP];
} spotify_provider_snapshot;

typedef void (*spotify_provider_log_fn)(const char *message);

/* Shared by the C radio loop and host regression tests. A remote Connect
 * context does not invalidate a locally queued source-selection request. */
static inline int spotify_context_request_needed(const char *requested_uri,
                                                 const char *queued_uri) {
    return requested_uri && requested_uri[0] &&
        (!queued_uri || strcmp(requested_uri, queued_uri) != 0);
}

int spotify_provider_start(const char *data_dir, spotify_provider_log_fn logger);
void spotify_provider_shutdown(void);
void spotify_provider_menu_open(void);
void spotify_provider_refresh(void);
void spotify_provider_retry_pairing(void);
int spotify_provider_select_context(const char *uri, int shuffle);
int spotify_provider_favorite(const char *uri, int favorite);
void spotify_provider_set_active(int active);
void spotify_provider_set_paused(int paused);
void spotify_provider_next(void);
void spotify_provider_previous(void);
void spotify_provider_set_shuffle(int shuffle);
size_t spotify_provider_read_pcm(int16_t *stereo, size_t max_frames);
void spotify_provider_get_snapshot(spotify_provider_snapshot *snapshot);

#ifdef __cplusplus
}
#endif
