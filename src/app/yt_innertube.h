/* Native YouTube Innertube client for Mac9Tube (Mac OS 9).
 * Uses Aura's non-blocking mbedTLS HTTP/HTTPS stack to search YouTube and
 * resolve direct M4A (AAC) and H.264 MP4 streams with no external server. */
#ifndef MAC9TUBE_YT_INNERTUBE_H
#define MAC9TUBE_YT_INNERTUBE_H

#include "net/net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define YT_IOS_UA "com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)"
#define YT_IOS_STD_UA "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)"
#define YT_IOS_OPUS_UA                                                                                                 \
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 "            \
    "Safari/605.1.15"
#define YT_ANDROID_UA "com.google.android.youtube/21.26.364 (Linux; U; Android 11) gzip"
#define YT_MAX_RESULTS 500
#define YT_MAX_VID_FORMATS 6

typedef struct YtVideoFmt {
    char *url;
    uint64_t len;
    int itag;
    int width;
    int height;
    char label[24];
    bool is_muxed;
} YtVideoFmt;

typedef struct YtSearchItem {
    char video_id[16];
    char playlist_id[64];
    bool is_playlist;
    char title[128];
    char author[64];
    char duration[16];
} YtSearchItem;

typedef struct YtSearchResult {
    bool ok;
    bool is_playlist;
    char error[160];
    int count;
    YtSearchItem items[YT_MAX_RESULTS];
} YtSearchResult;

typedef struct YtMediaInfo {
    bool ok;
    char error[160];
    char video_id[16];
    char title[128];
    char author[64];
    char stream_ua[128];
    char client_used[24];
    uint32_t length_sec;

    /* Best direct M4A audio stream (itag 140 preferred, 139 fallback) */
    char *audio_url;
    uint64_t audio_len;
    int audio_itag;

    /* Low-bandwidth M4A audio stream (itag 139: 48k HE-AAC) */
    char *low_audio_url;
    uint64_t low_audio_len;
    int low_audio_itag;

    /* Low-bandwidth WebM Opus stream (itag 249 48k preferred, 250/600/251 fallback) */
    char *opus_url;
    uint64_t opus_len;
    int opus_itag;

    /* Best direct H.264 MP4 video stream (default 240p pick) */
    char *video_url;
    uint64_t video_len;
    int video_itag;
    char video_label[24];
    bool video_is_muxed;

    /* All available direct H.264 MP4 video streams for resolution picker */
    YtVideoFmt video_fmts[YT_MAX_VID_FORMATS];
    int video_fmt_count;
} YtMediaInfo;

/* Selects the best H.264 video stream matching target_height (e.g. 144, 240,
 * 360, 480, 720), falling back to the nearest lower then nearest higher res. */
const YtVideoFmt *yt_media_pick_video(const YtMediaInfo *info, int target_height);

typedef struct YtClient YtClient;

typedef enum {
    YT_CLIENT_AUTO = 0,
    YT_CLIENT_IOS_PRODUCER = 1,
    YT_CLIENT_IOS_OPUS = 2,
    YT_CLIENT_ANDROID = 3
} YtForceClient;

const char *yt_force_client_name(YtForceClient mode);
void yt_client_set_force(YtClient *yt, YtForceClient mode);
YtForceClient yt_client_get_force(const YtClient *yt);

/* Extracts an 11-character YouTube video ID from a URL or raw ID.
 * Returns false when input is a free-text search query or playlist-only URL. */
bool yt_extract_video_id(const char *input, char out_id[16]);

/* Extracts a YouTube playlist ID (PL..., OLAK..., UU..., RD...) from a URL or raw ID. */
bool yt_extract_playlist_id(const char *input, char out_list[64]);

void yt_media_info_free(YtMediaInfo *info);

YtClient *yt_client_new(AuNet *net);
void yt_client_free(YtClient *yt);
void yt_client_cancel(YtClient *yt);
bool yt_client_busy(const YtClient *yt);

typedef void (*YtSearchDoneFn)(void *ctx, const YtSearchResult *res);
typedef void (*YtPlayerDoneFn)(void *ctx, YtMediaInfo *info);

/* Quietly pre-fetches VISIONOS visitorData at startup so it is already warm
 * before the user searches or plays their first video. */
bool yt_client_prefetch_visitor(YtClient *yt);

/* Starts an async YouTube search (WEB Innertube). Calls cb on completion. */
bool yt_client_search(YtClient *yt, const char *query, YtSearchDoneFn cb, void *ctx);

/* Starts an async YouTube playlist lookup (WEB Innertube browse). */
bool yt_client_playlist(YtClient *yt, const char *playlist_id, YtSearchDoneFn cb, void *ctx);

/* Starts an async YouTube player lookup. When prefer_opus is true, tries
 * ANDROID_VR (direct WebM Opus itag 249/251 + H.264 DASH) first; when
 * prefer_muxed_360 is true, tries ANDROID (progressive muxed 360p itag 18)
 * first; both fall back cleanly to IOS_PRODUCER if unavailable. */
bool yt_client_resolve(YtClient *yt, const char *video_id, bool prefer_muxed_360, bool prefer_opus, YtPlayerDoneFn cb,
                       void *ctx);

/* Resolves directly via VISIONOS 1.00 (fresh visitorData + direct WebM Opus + H.264). */
bool yt_client_resolve_visionos(YtClient *yt, const char *video_id, YtPlayerDoneFn cb, void *ctx);

/* Resolves directly via IOS_PRODUCER (seek-safe 0-100% HTTP 206, zero PO-token 403 wall). */
bool yt_client_resolve_producer(YtClient *yt, const char *video_id, YtPlayerDoneFn cb, void *ctx);

/* Call once per event-loop turn to fire deferred completion callbacks safely
 * outside au_net_pump(). */
void yt_client_idle(YtClient *yt);

/* Host/unit-testable parsers. */
void yt_parse_search_json(const char *json, size_t len, YtSearchResult *out);
void yt_parse_playlist_json(const char *json, size_t len, YtSearchResult *out);
void yt_parse_player_json(const char *video_id, const char *json, size_t len, YtMediaInfo *out);

#endif
