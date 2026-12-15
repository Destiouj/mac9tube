/* Asynchronous YouTube 16:9 thumbnail fetcher, JPEG decoder, and GWorld LRU cache. */
#ifndef MAC9TUBE_THUMB_CACHE_H
#define MAC9TUBE_THUMB_CACHE_H

#include <Multiverse.h>
#include <stdbool.h>

#include "net/net.h"

enum {
    THUMB_W = 148,
    THUMB_H = 83
};

typedef struct ThumbCache ThumbCache;

ThumbCache *thumb_cache_new(AuNet *net, void (*on_ready)(void));
void thumb_cache_free(ThumbCache *tc);

/* Cancels in-flight requests and clears pending queue while keeping decoded LRU cache. */
void thumb_cache_cancel_pending(ThumbCache *tc);

/* Enqueues a thumbnail fetch for video_id if not already cached or queued. */
void thumb_cache_request(ThumbCache *tc, const char *video_id);

/* Decodes at most one completed JPEG per turn and starts queued fetches when allowed. */
void thumb_cache_idle(ThumbCache *tc, bool allow_new_fetches);

/* Blits cached thumbnail into current QuickDraw port at dst_rect. Returns false if not ready. */
bool thumb_cache_draw(ThumbCache *tc, const char *video_id, const Rect *dst_rect);

/* True when transfers are in flight or queued. */
bool thumb_cache_busy(const ThumbCache *tc);

/* Purges all decoded GWorld thumbnails + pending queue (Debug menu). */
void thumb_cache_purge_all(ThumbCache *tc);

/* Returns live cache occupancy counters for diagnostics. */
void thumb_cache_stats(const ThumbCache *tc, int *out_cached, int *out_cap, int *out_queued, int *out_active);

#endif
