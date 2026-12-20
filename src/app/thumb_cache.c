/* Asynchronous YouTube 16:9 thumbnail fetcher, JPEG decoder, and 16-bit GWorld LRU cache.
 *
 * Fetches https://i.ytimg.com/vi/<VIDEO_ID>/mqdefault.jpg (320x180, ~10-13 KB) over Aura's
 * pooled HTTP/1.1 Keep-Alive TLS stack, decodes via stb_image (JPEG-only, zero stdio),
 * box-downscales to 148x83 16-bit Mac RGB555 into a TempMem GWorld, and keeps an LRU RAM
 * cache (zero HDD writes). */
#include "thumb_cache.h"
#include "debug_log.h"

#include "core/core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_SIMD
#define STBI_MALLOC(sz) au_try_alloc(sz)
#define STBI_REALLOC(p, sz) au_try_realloc(p, sz)
#define STBI_FREE(p) au_free(p)

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif
#include "stb_image.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

enum {
    kThumbCacheCap = 48,
    kThumbQueueCap = 64,
    kThumbMaxActive = 2,
    kThumbMaxBytes = 128 * 1024
};

typedef struct ThumbEntry {
    char video_id[16];
    GWorldPtr gw;
    bool used;
    bool failed;
    uint32_t touch;
} ThumbEntry;

typedef struct ThumbSlot {
    bool in_use;
    bool done;
    bool ok;
    int http_status;
    char video_id[16];
    AuHttpTransfer *xfer;
    AuBuf body;
} ThumbSlot;

struct ThumbCache {
    AuNet *net;
    void (*on_ready)(void);
    uint32_t clock;

    ThumbEntry entries[kThumbCacheCap];
    ThumbSlot slots[kThumbMaxActive];

    char queue[kThumbQueueCap][16];
    int q_head;
    int q_count;
};

static bool valid_vid(const char *vid)
{
    if (!vid)
        return false;
    size_t n = strlen(vid);
    if (n != 11)
        return false;
    for (size_t i = 0; i < 11; i++) {
        unsigned char c = (unsigned char)vid[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok)
            return false;
    }
    return true;
}

static void dispose_entry_gw(ThumbEntry *e)
{
    if (e->gw) {
        PixMapHandle pm = GetGWorldPixMap(e->gw);
        if (pm)
            UnlockPixels(pm);
        DisposeGWorld(e->gw);
        e->gw = NULL;
    }
}

static ThumbEntry *find_entry(ThumbCache *tc, const char *vid)
{
    for (int i = 0; i < kThumbCacheCap; i++) {
        if (tc->entries[i].used && strcmp(tc->entries[i].video_id, vid) == 0)
            return &tc->entries[i];
    }
    return NULL;
}

static ThumbEntry *alloc_entry(ThumbCache *tc, const char *vid)
{
    ThumbEntry *existing = find_entry(tc, vid);
    if (existing) {
        dispose_entry_gw(existing);
        existing->failed = false;
        existing->touch = ++tc->clock;
        return existing;
    }
    ThumbEntry *victim = NULL;
    for (int i = 0; i < kThumbCacheCap; i++) {
        if (!tc->entries[i].used) {
            victim = &tc->entries[i];
            break;
        }
        if (!victim || tc->entries[i].touch < victim->touch)
            victim = &tc->entries[i];
    }
    dispose_entry_gw(victim);
    memset(victim, 0, sizeof *victim);
    victim->used = true;
    snprintf(victim->video_id, sizeof victim->video_id, "%s", vid);
    victim->touch = ++tc->clock;
    return victim;
}

static bool is_inflight_or_queued(const ThumbCache *tc, const char *vid)
{
    for (int i = 0; i < kThumbMaxActive; i++) {
        if (tc->slots[i].in_use && strcmp(tc->slots[i].video_id, vid) == 0)
            return true;
    }
    for (int i = 0; i < tc->q_count; i++) {
        int idx = (tc->q_head + i) % kThumbQueueCap;
        if (strcmp(tc->queue[idx], vid) == 0)
            return true;
    }
    return false;
}

/* ---- AuNet transfer callbacks ---- */

static void thumb_on_resp(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)t;
    ThumbSlot *sl = (ThumbSlot *)ctx;
    sl->http_status = r ? r->status : 0;
}

static void thumb_on_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    ThumbSlot *sl = (ThumbSlot *)ctx;
    if (!data || len == 0)
        return;
    if (sl->body.len + len > kThumbMaxBytes) {
        au_http_cancel(t);
        sl->xfer = NULL;
        sl->ok = false;
        sl->done = true;
        return;
    }
    au_buf_append(&sl->body, data, len);
}

static void thumb_on_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)t;
    ThumbSlot *sl = (ThumbSlot *)ctx;
    sl->xfer = NULL;
    sl->ok = (err == AU_NET_OK && sl->http_status >= 200 && sl->http_status < 300 && sl->body.len > 64);
    sl->done = true;
}

/* Box-filter downscale RGB888 (sw x sh) into a 16-bit Mac OS 9 RGB555 GWorld (THUMB_W x THUMB_H). */
static GWorldPtr decode_to_gworld(const unsigned char *jpg, size_t jpg_len)
{
    int sw = 0, sh = 0, comp = 0;
    unsigned char *rgb = stbi_load_from_memory(jpg, (int)jpg_len, &sw, &sh, &comp, 3);
    if (!rgb || sw <= 0 || sh <= 0) {
        if (rgb)
            stbi_image_free(rgb);
        return NULL;
    }

    Rect r;
    SetRect(&r, 0, 0, THUMB_W, THUMB_H);
    GWorldPtr gw = NULL;
    QDErr err = NewGWorld(&gw, 16, &r, NULL, NULL, useTempMem);
    if (err != noErr || !gw)
        err = NewGWorld(&gw, 16, &r, NULL, NULL, 0);
    if (err != noErr || !gw) {
        stbi_image_free(rgb);
        return NULL;
    }

    PixMapHandle pm = GetGWorldPixMap(gw);
    if (!pm || !LockPixels(pm)) {
        DisposeGWorld(gw);
        stbi_image_free(rgb);
        return NULL;
    }

    unsigned char *base = (unsigned char *)GetPixBaseAddr(pm);
    int stride = (**pm).rowBytes & 0x3FFF;
    int src_stride = sw * 3;

    /* Crop vertically to 16:9 if source happens to be 4:3 letterboxed (rare for mqdefault). */
    int crop_y0 = 0;
    int crop_h = sh;
    if (sh * 16 > sw * 10) {
        int want_h = (sw * 9) / 16;
        if (want_h > 0 && want_h < sh) {
            crop_y0 = (sh - want_h) / 2;
            crop_h = want_h;
        }
    }

    for (int dy = 0; dy < THUMB_H; dy++) {
        int sy0 = crop_y0 + (dy * crop_h) / THUMB_H;
        int sy1 = crop_y0 + ((dy + 1) * crop_h) / THUMB_H;
        if (sy1 <= sy0)
            sy1 = sy0 + 1;
        if (sy1 > sh)
            sy1 = sh;

        uint16_t *dst_row = (uint16_t *)(base + dy * stride);
        for (int dx = 0; dx < THUMB_W; dx++) {
            int sx0 = (dx * sw) / THUMB_W;
            int sx1 = ((dx + 1) * sw) / THUMB_W;
            if (sx1 <= sx0)
                sx1 = sx0 + 1;
            if (sx1 > sw)
                sx1 = sw;

            unsigned int sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const unsigned char *sp = rgb + sy * src_stride + sx0 * 3;
                for (int sx = sx0; sx < sx1; sx++) {
                    sr += sp[0];
                    sg += sp[1];
                    sb += sp[2];
                    sp += 3;
                    cnt++;
                }
            }
            if (cnt > 1) {
                sr /= cnt;
                sg /= cnt;
                sb /= cnt;
            }
            dst_row[dx] = (uint16_t)(((sr >> 3) << 10) | ((sg >> 3) << 5) | (sb >> 3));
        }
    }

    stbi_image_free(rgb);
    return gw;
}

static void start_slot(ThumbCache *tc, ThumbSlot *sl, const char *vid)
{
    memset(sl, 0, sizeof *sl);
    sl->in_use = true;
    snprintf(sl->video_id, sizeof sl->video_id, "%s", vid);

    char url[96];
    snprintf(url, sizeof url, "https://i.ytimg.com/vi/%s/mqdefault.jpg", vid);

    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_IMAGE;
    rq.no_cache = true;
    rq.omit_credentials = true;
    rq.total_timeout_ms = 12000;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = sl;
    cb.response = thumb_on_resp;
    cb.data = thumb_on_data;
    cb.done = thumb_on_done;

    sl->xfer = au_http_start(tc->net, &rq, &cb);
    au_http_request_free(&rq);
}

/* ---- Public API ---- */

ThumbCache *thumb_cache_new(AuNet *net, void (*on_ready)(void))
{
    ThumbCache *tc = (ThumbCache *)au_calloc(sizeof *tc);
    tc->net = net;
    tc->on_ready = on_ready;
    return tc;
}

void thumb_cache_cancel_pending(ThumbCache *tc)
{
    if (!tc)
        return;
    tc->q_head = 0;
    tc->q_count = 0;
    for (int i = 0; i < kThumbMaxActive; i++) {
        ThumbSlot *sl = &tc->slots[i];
        if (sl->xfer) {
            au_http_cancel(sl->xfer);
            sl->xfer = NULL;
        }
        au_buf_free(&sl->body);
        sl->in_use = false;
        sl->done = false;
        sl->ok = false;
    }
}

void thumb_cache_free(ThumbCache *tc)
{
    if (!tc)
        return;
    thumb_cache_cancel_pending(tc);
    for (int i = 0; i < kThumbCacheCap; i++) {
        dispose_entry_gw(&tc->entries[i]);
    }
    au_free(tc);
}

void thumb_cache_request(ThumbCache *tc, const char *video_id)
{
    if (!tc || !tc->net || !valid_vid(video_id))
        return;
    if (find_entry(tc, video_id) != NULL)
        return;
    if (is_inflight_or_queued(tc, video_id))
        return;
    if (tc->q_count >= kThumbQueueCap)
        return;
    int tail = (tc->q_head + tc->q_count) % kThumbQueueCap;
    snprintf(tc->queue[tail], sizeof tc->queue[tail], "%s", video_id);
    tc->q_count++;
}

void thumb_cache_idle(ThumbCache *tc, bool allow_new_fetches)
{
    if (!tc || !tc->net)
        return;

    /* Decode at most 1 completed JPEG per event-loop turn so UI stays snappy. */
    for (int i = 0; i < kThumbMaxActive; i++) {
        ThumbSlot *sl = &tc->slots[i];
        if (sl->in_use && sl->done) {
            ThumbEntry *e = alloc_entry(tc, sl->video_id);
            if (sl->ok && sl->body.data && sl->body.len > 64) {
                e->gw = decode_to_gworld((const unsigned char *)sl->body.data, sl->body.len);
                e->failed = (e->gw == NULL);
            } else {
                e->failed = true;
            }
            if (dbg_verbose()) {
                dbg_log("THUMB", "%s %s (%lu B, HTTP %d)", e->failed ? "FAIL" : "OK", sl->video_id,
                        (unsigned long)sl->body.len, sl->http_status);
            }
            au_buf_free(&sl->body);
            sl->in_use = false;
            sl->done = false;
            sl->ok = false;
            if (!e->failed && tc->on_ready)
                tc->on_ready();
            break;
        }
    }

    if (!allow_new_fetches)
        return;

    for (int i = 0; i < kThumbMaxActive && tc->q_count > 0; i++) {
        if (tc->slots[i].in_use)
            continue;
        while (tc->q_count > 0) {
            char vid[16];
            snprintf(vid, sizeof vid, "%s", tc->queue[tc->q_head]);
            tc->q_head = (tc->q_head + 1) % kThumbQueueCap;
            tc->q_count--;
            if (find_entry(tc, vid) != NULL)
                continue;
            bool dup_active = false;
            for (int j = 0; j < kThumbMaxActive; j++) {
                if (tc->slots[j].in_use && strcmp(tc->slots[j].video_id, vid) == 0) {
                    dup_active = true;
                    break;
                }
            }
            if (dup_active)
                continue;
            start_slot(tc, &tc->slots[i], vid);
            break;
        }
    }
}

bool thumb_cache_draw(ThumbCache *tc, const char *video_id, const Rect *dst_rect)
{
    if (!tc || !dst_rect || !valid_vid(video_id))
        return false;
    ThumbEntry *e = find_entry(tc, video_id);
    if (!e || e->failed || !e->gw)
        return false;
    e->touch = ++tc->clock;

    GrafPtr port = NULL;
    GetPort(&port);
    if (!port)
        return false;

    PixMapHandle pm = GetGWorldPixMap(e->gw);
    if (!pm || !GetPixBaseAddr(pm))
        return false;

    ForeColor(blackColor);
    BackColor(whiteColor);
    Rect src;
    SetRect(&src, 0, 0, THUMB_W, THUMB_H);
    CopyBits((BitMap *)*pm, &port->portBits, &src, dst_rect, srcCopy, NULL);
    return true;
}

bool thumb_cache_busy(const ThumbCache *tc)
{
    if (!tc)
        return false;
    if (tc->q_count > 0)
        return true;
    for (int i = 0; i < kThumbMaxActive; i++) {
        if (tc->slots[i].in_use)
            return true;
    }
    return false;
}

void thumb_cache_purge_all(ThumbCache *tc)
{
    if (!tc)
        return;
    thumb_cache_cancel_pending(tc);
    for (int i = 0; i < kThumbCacheCap; i++) {
        dispose_entry_gw(&tc->entries[i]);
        memset(&tc->entries[i], 0, sizeof tc->entries[i]);
    }
}

void thumb_cache_stats(const ThumbCache *tc, int *out_cached, int *out_cap, int *out_queued, int *out_active)
{
    int cached = 0, active = 0;
    if (tc) {
        for (int i = 0; i < kThumbCacheCap; i++) {
            if (tc->entries[i].used && !tc->entries[i].failed && tc->entries[i].gw)
                cached++;
        }
        for (int i = 0; i < kThumbMaxActive; i++) {
            if (tc->slots[i].in_use)
                active++;
        }
    }
    if (out_cached)
        *out_cached = cached;
    if (out_cap)
        *out_cap = kThumbCacheCap;
    if (out_queued)
        *out_queued = tc ? tc->q_count : 0;
    if (out_active)
        *out_active = active;
}
