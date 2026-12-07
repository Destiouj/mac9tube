/* In-process QuickTime 6 DataHandler ('dhlr'/'m9tb') for Mac OS 9.
 *
 * Uses Mac OS 9 Component Manager (RegisterComponent in InterfaceLib) so
 * QuickTime 6 reads a single continuous virtual .mov directly out of our
 * in-process RAM buffers and 2 MB sliding HTTPS read-ahead cache.
 * Zero 127.0.0.1 loopback, zero portal, zero HDD writes, full seeking. */
#include "qt_datah.h"

#include "core/core.h"
#include "media/mp4ref.h"

#include <stdio.h>
#include <string.h>

/* ---- InterfaceLib Component Manager & MixedMode declarations ---- */

typedef struct M9CompRec *M9Component;
typedef struct M9CompInstRec *M9ComponentInstance;
typedef SInt32 M9ComponentResult;

typedef struct M9ComponentDescription {
    OSType componentType;
    OSType componentSubType;
    OSType componentManufacturer;
    UInt32 componentFlags;
    UInt32 componentFlagsMask;
} M9ComponentDescription;

typedef struct M9ComponentParameters {
    UInt8 flags;
    UInt8 paramSize;
    SInt16 what;
    long params[1];
} M9ComponentParameters;

typedef struct M9Wide {
    SInt32 hi;
    UInt32 lo;
} M9Wide;

typedef pascal M9Component (*M9RegCompProc)(M9ComponentDescription *cd, UniversalProcPtr entry, short global,
                                            Handle name, Handle info, Handle icon);
typedef pascal OSErr (*M9UnregCompProc)(M9Component comp);
typedef pascal void (*M9SetStorageProc)(M9ComponentInstance inst, Handle storage);
typedef pascal UniversalProcPtr (*M9NewRDProc)(ProcPtr proc, UInt32 procInfo, SInt8 isa);
typedef pascal void (*M9DispRDProc)(UniversalProcPtr upp);

static struct {
    M9RegCompProc RegisterComponent;
    M9UnregCompProc UnregisterComponent;
    M9SetStorageProc SetComponentInstanceStorage;
    M9NewRDProc NewRoutineDescriptor;
    M9DispRDProc DisposeRoutineDescriptor;
} CM;

enum {
    kM9PowerPCISA = 1,
    /* pascal SInt32 dispatch(ComponentParameters *params, Handle storage) */
    kM9CompRoutineProcInfo = 0x000003F0UL,
    /* pascal void completion(Ptr request, long refcon, OSErr err) */
    kM9DataHCompletionProcInfo = 0x00000BC0UL,

    kM9DataHandlerType = 0x64686C72UL, /* 'dhlr' */
    kM9DataHCanRead = 1L << 0,
    kM9BadCompSelector = -32768L,

    /* Component Manager standard selectors */
    kSelOpen = -1,
    kSelClose = -2,
    kSelCanDo = -3,
    kSelVersion = -4,

    /* Exact Apple QuickTimeComponents.h DataHandler selectors */
    kSelGetData = 0x0002,
    kSelFlushData = 0x0004,
    kSelOpenForRead = 0x0008,
    kSelCloseForRead = 0x0009,
    kSelSetDataRef = 0x000A,
    kSelGetDataRef = 0x000B,
    kSelCompareDataRef = 0x000C,
    kSelTask = 0x000D,
    kSelScheduleData = 0x000E,
    kSelFinishData = 0x000F,
    kSelFlushCache = 0x0010,
    kSelGetFileSize = 0x0012,
    kSelCanUseDataRef = 0x0013,
    kSelGetPreferredBlockSize = 0x001A,
    kSelIsStreaming = 0x001C,
    kSelGetFileName = 0x0025,
    kSelGetAvailableFileSize = 0x0026,
    kSelGetMacOSFileType = 0x0027,
    kSelGetMIMEType = 0x0028,
    kSelGetInfoFlags = 0x002D,
    kSelScheduleData64 = 0x002E,
    kSelGetFileSize64 = 0x0030,
    kSelGetDataAvailability = 0x0037,
    kSelGetAvailableFileSize64 = 0x004E,
    kSelGetDataAvailability64 = 0x004F,
    kSelPlaybackHints = 0x0103,
    kSelPlaybackHints64 = 0x010E,
    kSelGetDataRate = 0x0110,

    kDhMagic = 0x4D394448UL, /* 'M9DH' */
    kDhCacheCap = 2048u * 1024u,  /* 2 MB sliding RAM cache per track */
    kDhFetchChunk = 256u * 1024u, /* 256 KB HTTPS Range fetch chunk */
    kDhRefillLow = 896u * 1024u,  /* trigger refill when <896 KB left ahead */
    kDhMaxPending = 16
};

/* ---- Per-track 2 MB sliding HTTPS RAM cache ---- */

typedef struct DhTrack {
    bool active;
    char *url;
    uint64_t total_len;
    uint8_t *cache;
    uint64_t cache_start;
    size_t cache_len;

    AuHttpTransfer *xfer;
    uint64_t fetch_start;
    uint64_t fetch_got;
    bool fetch_err;
    M9DhSource *owner;
} DhTrack;

typedef struct DhPendingReq {
    bool active;
    Ptr dst;
    uint64_t file_off;
    size_t size;
    long refcon;
    UniversalProcPtr completion;
} DhPendingReq;

struct M9DhSource {
    uint32_t magic;
    bool closed;
    AuNet *net;
    AuOtNet *ot;
    char ua[128];

    uint8_t hdr28[AU_MP4_SELF_MOV_HDR_LEN];
    uint8_t *moov_buf;
    M9VirtLayout layout;

    DhTrack tracks[2];
    DhPendingReq pending[kDhMaxPending];
};

typedef struct M9DhInst {
    M9ComponentInstance self;
    Handle dataRef;
    M9DhSource *src;
} M9DhInst;

/* ---- Upstream HTTPS cache fetcher ---- */

static void trk_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    DhTrack *trk = ctx;
    if (!trk || t != trk->xfer)
        return;
    if (r->status < 200 || r->status >= 300) {
        trk->fetch_err = true;
        trk->xfer = NULL;
        au_http_cancel(t);
    }
}

static void trk_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    DhTrack *trk = ctx;
    if (!trk || t != trk->xfer || trk->fetch_err || !trk->cache || len == 0)
        return;
    size_t room = kDhCacheCap - trk->cache_len;
    size_t copy = len > room ? room : len;
    if (copy > 0) {
        memcpy(trk->cache + trk->cache_len, data, copy);
        trk->cache_len += copy;
        trk->fetch_got += copy;
    }
}

static void trk_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    DhTrack *trk = ctx;
    if (!trk || t != trk->xfer)
        return;
    trk->xfer = NULL;
    if (err != AU_NET_OK)
        trk->fetch_err = true;
}

static void trk_start_fetch(DhTrack *trk, uint64_t want_off, size_t min_bytes)
{
    M9DhSource *src = trk->owner;
    if (!src || !src->net || !trk->active || !trk->url || trk->xfer)
        return;
    if (want_off >= trk->total_len)
        return;

    /* Slide or reset the 2 MB cache window around want_off (keep 64 KB behind for tiny backward seeks) */
    uint64_t keep_start = (want_off > 65536u) ? (want_off - 65536u) : 0;
    if (want_off < trk->cache_start || want_off > trk->cache_start + trk->cache_len) {
        trk->cache_start = want_off;
        trk->cache_len = 0;
    } else if (keep_start > trk->cache_start) {
        size_t drop = (size_t)(keep_start - trk->cache_start);
        if (drop >= trk->cache_len) {
            trk->cache_start = want_off;
            trk->cache_len = 0;
        } else if (drop >= 65536u) {
            memmove(trk->cache, trk->cache + drop, trk->cache_len - drop);
            trk->cache_len -= drop;
            trk->cache_start += drop;
        }
    }

    uint64_t start = trk->cache_start + trk->cache_len;
    if (start >= trk->total_len)
        return;
    size_t room = kDhCacheCap - trk->cache_len;
    if (room < 32768u) {
        /* Make room by sliding right up to want_off */
        if (want_off > trk->cache_start && want_off <= trk->cache_start + trk->cache_len) {
            size_t drop = (size_t)(want_off - trk->cache_start);
            memmove(trk->cache, trk->cache + drop, trk->cache_len - drop);
            trk->cache_len -= drop;
            trk->cache_start = want_off;
            start = trk->cache_start + trk->cache_len;
            room = kDhCacheCap - trk->cache_len;
        }
        if (room < 32768u)
            return;
    }

    size_t want = kDhFetchChunk;
    if (min_bytes > want)
        want = min_bytes;
    if (want > room)
        want = room;
    uint64_t end = start + (uint64_t)want - 1u;
    if (end >= trk->total_len)
        end = trk->total_len - 1u;

    AuHttpRequest rq;
    au_http_request_init(&rq, trk->url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.range_start = (int64_t)start;
    rq.range_end = (int64_t)end;
    if (src->ua[0])
        au_headers_set(&rq.headers, "User-Agent", src->ua);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = trk;
    cb.response = trk_cb_response;
    cb.data = trk_cb_data;
    cb.done = trk_cb_done;

    trk->fetch_start = start;
    trk->fetch_got = 0;
    trk->fetch_err = false;
    trk->xfer = au_http_start(src->net, &rq, &cb);
    au_http_request_free(&rq);
}

/* Attempts to satisfy [file_off, file_off + size) into dst.
 * Returns: 1 = complete, 0 = needs network wait (not complete yet), -1 = error/EOF. */
static int try_read_virtual(M9DhSource *src, uint64_t file_off, uint8_t *dst, size_t size, bool allow_sync_pump)
{
    if (!src || src->closed || !dst)
        return -1;
    if (size == 0)
        return 1;
    if (file_off >= src->layout.total_size)
        return -1;

    uint64_t off = file_off;
    size_t rem = size;
    uint8_t *out = dst;

    while (rem > 0) {
        uint64_t rel = 0, reg_avail = 0;
        M9VirtRegion reg = m9_virt_layout_locate(&src->layout, off, &rel, &reg_avail);
        if (reg == M9_REG_EOF || reg_avail == 0) {
            memset(out, 0, rem);
            return 1;
        }
        size_t take = (rem < reg_avail) ? rem : (size_t)reg_avail;

        if (reg == M9_REG_HDR) {
            memcpy(out, src->hdr28 + rel, take);
            out += take;
            off += take;
            rem -= take;
            continue;
        }
        if (reg == M9_REG_MOOV) {
            memcpy(out, src->moov_buf + rel, take);
            out += take;
            off += take;
            rem -= take;
            continue;
        }

        DhTrack *trk = (reg == M9_REG_TRK0) ? &src->tracks[0] : &src->tracks[1];
        if (!trk->active || !trk->cache)
            return -1;

        uint64_t c_end = trk->cache_start + trk->cache_len;
        if (rel >= trk->cache_start && rel < c_end) {
            size_t in_c = (size_t)(c_end - rel);
            size_t copy = (take < in_c) ? take : in_c;
            memcpy(out, trk->cache + (rel - trk->cache_start), copy);
            out += copy;
            off += copy;
            rem -= copy;

            /* Background read-ahead when <896 KB left ahead of current read position */
            uint64_t ahead = c_end - (rel + copy);
            if (!trk->xfer && ahead < kDhRefillLow && c_end < trk->total_len)
                trk_start_fetch(trk, rel + copy, kDhFetchChunk);
            continue;
        }

        /* Cache miss at rel! */
        if (trk->xfer && (rel < trk->cache_start || rel > trk->fetch_start + kDhFetchChunk)) {
            /* User seeked far away from in-flight fetch: cancel old fetch and jump! */
            au_http_cancel(trk->xfer);
            trk->xfer = NULL;
        }
        if (!trk->xfer)
            trk_start_fetch(trk, rel, take > kDhFetchChunk ? take : kDhFetchChunk);

        if (!allow_sync_pump)
            return 0;

        /* Synchronous read (e.g. seek or initial frame): pump AuNet directly — zero deadlock! */
        unsigned long t0 = TickCount();
        while ((TickCount() - t0) < 900UL) { /* 15s safety timeout */
            if (src->net)
                au_net_pump(src->net);
            if (src->ot)
                au_ot_net_idle(src->ot);
            c_end = trk->cache_start + trk->cache_len;
            if (rel >= trk->cache_start && rel < c_end)
                break;
            if (!trk->xfer) {
                if (trk->fetch_err)
                    return -1;
                trk_start_fetch(trk, rel, take > kDhFetchChunk ? take : kDhFetchChunk);
                if (!trk->xfer)
                    return -1;
            }
        }
        c_end = trk->cache_start + trk->cache_len;
        if (!(rel >= trk->cache_start && rel < c_end))
            return -1;
    }
    return 1;
}

static bool is_range_cached(const M9DhSource *src, uint64_t file_off, size_t size)
{
    uint64_t off = file_off;
    size_t rem = size;
    while (rem > 0) {
        uint64_t rel = 0, reg_avail = 0;
        M9VirtRegion reg = m9_virt_layout_locate(&src->layout, off, &rel, &reg_avail);
        if (reg == M9_REG_EOF || reg_avail == 0)
            return true;
        size_t take = (rem < reg_avail) ? rem : (size_t)reg_avail;
        if (reg == M9_REG_TRK0 || reg == M9_REG_TRK1) {
            const DhTrack *trk = (reg == M9_REG_TRK0) ? &src->tracks[0] : &src->tracks[1];
            uint64_t c_end = trk->cache_start + trk->cache_len;
            if (rel < trk->cache_start || rel + take > c_end)
                return false;
        }
        off += take;
        rem -= take;
    }
    return true;
}

static void invoke_completion(UniversalProcPtr comp, Ptr dst, long refcon, OSErr err)
{
    if (comp)
        CallUniversalProc(comp, kM9DataHCompletionProcInfo, dst, refcon, err);
}

static void pump_pending_reqs(M9DhSource *src)
{
    if (!src || src->closed)
        return;
    for (int i = 0; i < kDhMaxPending; i++) {
        DhPendingReq *r = &src->pending[i];
        if (!r->active)
            continue;
        if (is_range_cached(src, r->file_off, r->size)) {
            int res = try_read_virtual(src, r->file_off, (uint8_t *)r->dst, r->size, false);
            Ptr dst = r->dst;
            long rc = r->refcon;
            UniversalProcPtr comp = r->completion;
            r->active = false;
            invoke_completion(comp, dst, rc, (res > 0) ? noErr : ioErr);
        } else {
            /* Ensure an upstream fetch is active for this pending offset */
            uint64_t rel = 0, avail = 0;
            M9VirtRegion reg = m9_virt_layout_locate(&src->layout, r->file_off, &rel, &avail);
            if (reg == M9_REG_TRK0 || reg == M9_REG_TRK1) {
                DhTrack *trk = (reg == M9_REG_TRK0) ? &src->tracks[0] : &src->tracks[1];
                if (trk->fetch_err) {
                    Ptr dst = r->dst;
                    long rc = r->refcon;
                    UniversalProcPtr comp = r->completion;
                    r->active = false;
                    invoke_completion(comp, dst, rc, ioErr);
                } else if (!trk->xfer) {
                    trk_start_fetch(trk, rel, r->size > kDhFetchChunk ? r->size : kDhFetchChunk);
                }
            }
        }
    }
}

/* ---- QuickTime 6 Component Manager Dispatcher ('dhlr' / 'm9tb') ---- */

static M9DhSource *extract_src(Handle dr)
{
    if (!dr || GetHandleSize(dr) != (Size)sizeof(M9DhSource *))
        return NULL;
    M9DhSource *s = *(M9DhSource **)(*dr);
    if (!s || s->magic != kDhMagic || s->closed)
        return NULL;
    return s;
}

static M9ComponentResult handle_schedule(M9DhInst *inst, Ptr dst, uint64_t file_off, long data_size, long refcon,
                                         UniversalProcPtr completion)
{
    if (!inst || !inst->src || inst->src->closed)
        return ioErr;
    M9DhSource *src = inst->src;
    if (data_size <= 0) {
        invoke_completion(completion, dst, refcon, noErr);
        return noErr;
    }

    /* Fast path: data is already in RAM (hdr, moov, or 2 MB cache hit)! */
    if (is_range_cached(src, file_off, (size_t)data_size)) {
        int r = try_read_virtual(src, file_off, (uint8_t *)dst, (size_t)data_size, false);
        OSErr e = (r > 0) ? noErr : ioErr;
        invoke_completion(completion, dst, refcon, e);
        return e;
    }

    /* Async cache miss: queue request and kick off non-blocking HTTPS fetch! */
    if (completion) {
        for (int i = 0; i < kDhMaxPending; i++) {
            if (!src->pending[i].active) {
                src->pending[i].active = true;
                src->pending[i].dst = dst;
                src->pending[i].file_off = file_off;
                src->pending[i].size = (size_t)data_size;
                src->pending[i].refcon = refcon;
                src->pending[i].completion = completion;

                uint64_t rel = 0, avail = 0;
                M9VirtRegion reg = m9_virt_layout_locate(&src->layout, file_off, &rel, &avail);
                if (reg == M9_REG_TRK0 || reg == M9_REG_TRK1) {
                    DhTrack *trk = (reg == M9_REG_TRK0) ? &src->tracks[0] : &src->tracks[1];
                    if (trk->xfer && (rel < trk->cache_start || rel > trk->fetch_start + kDhFetchChunk)) {
                        au_http_cancel(trk->xfer);
                        trk->xfer = NULL;
                    }
                    if (!trk->xfer)
                        trk_start_fetch(trk, rel, (size_t)data_size > kDhFetchChunk ? (size_t)data_size : kDhFetchChunk);
                }
                return noErr;
            }
        }
    }

    /* Sync read (or pending queue full): pump AuNet directly and return */
    int r = try_read_virtual(src, file_off, (uint8_t *)dst, (size_t)data_size, true);
    OSErr e = (r > 0) ? noErr : ioErr;
    invoke_completion(completion, dst, refcon, e);
    return e;
}

static bool selector_supported(SInt16 sel)
{
    switch (sel) {
    case kSelOpen:
    case kSelClose:
    case kSelCanDo:
    case kSelVersion:
    case kSelGetData:
    case kSelFlushData:
    case kSelOpenForRead:
    case kSelCloseForRead:
    case kSelSetDataRef:
    case kSelGetDataRef:
    case kSelCompareDataRef:
    case kSelTask:
    case kSelScheduleData:
    case kSelFinishData:
    case kSelFlushCache:
    case kSelGetFileSize:
    case kSelCanUseDataRef:
    case kSelGetPreferredBlockSize:
    case kSelIsStreaming:
    case kSelGetFileName:
    case kSelGetAvailableFileSize:
    case kSelGetMacOSFileType:
    case kSelGetMIMEType:
    case kSelGetInfoFlags:
    case kSelScheduleData64:
    case kSelGetFileSize64:
    case kSelGetDataAvailability:
    case kSelGetAvailableFileSize64:
    case kSelGetDataAvailability64:
    case kSelPlaybackHints:
    case kSelPlaybackHints64:
    case kSelGetDataRate:
        return true;
    default:
        return false;
    }
}

static pascal M9ComponentResult m9dh_dispatch(M9ComponentParameters *params, Handle storage)
{
    if (!params)
        return paramErr;
    M9DhInst *inst = (M9DhInst *)storage;
    const uint8_t *raw = (const uint8_t *)&params->params[0];

    switch (params->what) {
    case kSelOpen: {
        M9ComponentInstance self = (M9ComponentInstance)params->params[0];
        M9DhInst *ni = au_calloc(sizeof *ni);
        ni->self = self;
        if (CM.SetComponentInstanceStorage)
            CM.SetComponentInstanceStorage(self, (Handle)ni);
        return noErr;
    }
    case kSelClose: {
        if (inst) {
            if (inst->dataRef)
                DisposeHandle(inst->dataRef);
            au_free(inst);
        }
        return noErr;
    }
    case kSelCanDo: {
        SInt16 sel = (SInt16)(((UInt16)raw[0] << 8) | raw[1]);
        return selector_supported(sel) ? 1L : 0L;
    }
    case kSelVersion:
        return 0x00010000L;

    case kSelCanUseDataRef: {
        /* (Handle dataRef, long *useFlags) -> reverse: [0]=useFlags, [1]=dataRef */
        long *useFlags = (long *)params->params[0];
        Handle dr = (Handle)params->params[1];
        if (!useFlags)
            return paramErr;
        if (extract_src(dr) != NULL) {
            *useFlags = kM9DataHCanRead;
            return noErr;
        }
        *useFlags = 0;
        return noErr;
    }
    case kSelSetDataRef: {
        Handle dr = (Handle)params->params[0];
        M9DhSource *src = extract_src(dr);
        if (!inst || !src)
            return paramErr;
        if (inst->dataRef) {
            DisposeHandle(inst->dataRef);
            inst->dataRef = NULL;
        }
        Handle copy = dr;
        if (HandToHand(&copy) == noErr)
            inst->dataRef = copy;
        inst->src = src;
        return noErr;
    }
    case kSelGetDataRef: {
        Handle *out = (Handle *)params->params[0];
        if (!inst || !out || !inst->dataRef)
            return paramErr;
        Handle copy = inst->dataRef;
        OSErr e = HandToHand(&copy);
        if (e != noErr)
            return e;
        *out = copy;
        return noErr;
    }
    case kSelCompareDataRef: {
        Boolean *eq = (Boolean *)params->params[0];
        Handle other = (Handle)params->params[1];
        if (!inst || !eq)
            return paramErr;
        *eq = (inst->src != NULL && extract_src(other) == inst->src) ? true : false;
        return noErr;
    }
    case kSelOpenForRead:
    case kSelFlushData:
    case kSelFlushCache:
    case kSelPlaybackHints:
    case kSelPlaybackHints64:
        return noErr;

    case kSelCloseForRead: {
        if (inst && inst->src) {
            for (int i = 0; i < kDhMaxPending; i++)
                inst->src->pending[i].active = false;
        }
        return noErr;
    }
    case kSelTask: {
        if (inst && inst->src)
            pump_pending_reqs(inst->src);
        return noErr;
    }
    case kSelGetData: {
        /* (Handle h, long hOffset, long offset, long size) -> reverse: [0]=size, [1]=offset, [2]=hOffset, [3]=h */
        long size = params->params[0];
        long offset = params->params[1];
        long hOffset = params->params[2];
        Handle h = (Handle)params->params[3];
        if (!inst || !inst->src || !h || offset < 0 || size < 0 || hOffset < 0)
            return paramErr;
        if (GetHandleSize(h) < hOffset + size) {
            SetHandleSize(h, hOffset + size);
            if (MemError() != noErr)
                return memFullErr;
        }
        HLock(h);
        int r = try_read_virtual(inst->src, (uint64_t)offset, (uint8_t *)(*h) + hOffset, (size_t)size, true);
        HUnlock(h);
        return (r > 0) ? noErr : ioErr;
    }
    case kSelScheduleData: {
        /* (Ptr dst, long offset, long size, long refCon, schedRec, completion) */
        UniversalProcPtr comp = (UniversalProcPtr)params->params[0];
        long refcon = params->params[2];
        long size = params->params[3];
        long offset = params->params[4];
        Ptr dst = (Ptr)params->params[5];
        if (offset < 0)
            return paramErr;
        return handle_schedule(inst, dst, (uint64_t)offset, size, refcon, comp);
    }
    case kSelScheduleData64: {
        UniversalProcPtr comp = (UniversalProcPtr)params->params[0];
        long refcon = params->params[2];
        long size = params->params[3];
        const M9Wide *woff = (const M9Wide *)params->params[4];
        Ptr dst = (Ptr)params->params[5];
        if (!woff || woff->hi < 0)
            return paramErr;
        uint64_t off = ((uint64_t)(UInt32)woff->hi << 32) | (uint64_t)woff->lo;
        return handle_schedule(inst, dst, off, size, refcon, comp);
    }
    case kSelFinishData: {
        /* (Ptr dst, Boolean cancel) -> 68k stack: raw[0..1]=cancel, raw[2..5]=dst */
        bool cancel = (raw[0] != 0 || raw[1] != 0);
        uint32_t dptr = ((uint32_t)raw[2] << 24) | ((uint32_t)raw[3] << 16) | ((uint32_t)raw[4] << 8) | raw[5];
        Ptr dst = (Ptr)(uintptr_t)dptr;
        if (!inst || !inst->src)
            return noErr;
        M9DhSource *src = inst->src;
        for (int i = 0; i < kDhMaxPending; i++) {
            DhPendingReq *r = &src->pending[i];
            if (!r->active)
                continue;
            if (dst && r->dst != dst)
                continue;
            if (cancel) {
                r->active = false;
            } else {
                int res = try_read_virtual(src, r->file_off, (uint8_t *)r->dst, r->size, true);
                Ptr pd = r->dst;
                long rc = r->refcon;
                UniversalProcPtr comp = r->completion;
                r->active = false;
                invoke_completion(comp, pd, rc, (res > 0) ? noErr : ioErr);
            }
        }
        return noErr;
    }
    case kSelGetFileSize:
    case kSelGetAvailableFileSize: {
        long *sz = (long *)params->params[0];
        if (!inst || !inst->src || !sz)
            return paramErr;
        *sz = (long)inst->src->layout.total_size;
        return noErr;
    }
    case kSelGetFileSize64:
    case kSelGetAvailableFileSize64: {
        M9Wide *sz = (M9Wide *)params->params[0];
        if (!inst || !inst->src || !sz)
            return paramErr;
        sz->hi = (SInt32)(inst->src->layout.total_size >> 32);
        sz->lo = (UInt32)(inst->src->layout.total_size & 0xFFFFFFFFUL);
        return noErr;
    }
    case kSelGetPreferredBlockSize: {
        long *bs = (long *)params->params[0];
        if (bs)
            *bs = 65536L;
        return noErr;
    }
    case kSelIsStreaming: {
        Boolean *st = (Boolean *)params->params[0];
        if (st)
            *st = false; /* random-access movie data handler (supports full scrubbing!) */
        return noErr;
    }
    case kSelGetInfoFlags: {
        UInt32 *fl = (UInt32 *)params->params[0];
        if (fl)
            *fl = 0;
        return noErr;
    }
    case kSelGetDataRate: {
        long *rate = (long *)params->params[0];
        if (rate)
            *rate = 256L * 1024L;
        return noErr;
    }
    case kSelGetMacOSFileType: {
        OSType *ft = (OSType *)params->params[0];
        if (ft)
            *ft = 0x4D6F6F56UL; /* 'MooV' */
        return noErr;
    }
    case kSelGetMIMEType: {
        unsigned char *mt = (unsigned char *)params->params[0];
        if (mt) {
            static const char kMime[] = "video/quicktime";
            mt[0] = (unsigned char)(sizeof(kMime) - 1);
            memcpy(mt + 1, kMime, sizeof(kMime) - 1);
        }
        return noErr;
    }
    case kSelGetFileName: {
        unsigned char *fn = (unsigned char *)params->params[0];
        if (fn) {
            static const char kFn[] = "Mac9Tube.mov";
            fn[0] = (unsigned char)(sizeof(kFn) - 1);
            memcpy(fn + 1, kFn, sizeof(kFn) - 1);
        }
        return noErr;
    }
    case kSelGetDataAvailability: {
        /* (long offset, long len, long *missing_off, long *missing_len) -> [0]=mlen, [1]=moff */
        long *mlen = (long *)params->params[0];
        long *moff = (long *)params->params[1];
        if (moff)
            *moff = 0;
        if (mlen)
            *mlen = 0;
        return noErr;
    }
    case kSelGetDataAvailability64: {
        M9Wide *mlen = (M9Wide *)params->params[0];
        M9Wide *moff = (M9Wide *)params->params[1];
        if (moff) {
            moff->hi = 0;
            moff->lo = 0;
        }
        if (mlen) {
            mlen->hi = 0;
            mlen->lo = 0;
        }
        return noErr;
    }
    default:
        return kM9BadCompSelector;
    }
}

/* ---- Component registration & M9DhSource lifecycle ---- */

static M9Component g_comp = NULL;
static UniversalProcPtr g_comp_upp = NULL;

static Ptr find_cm_sym(ConnectionID conn, const unsigned char *name)
{
    Ptr sym = NULL;
    SymClass cls;
    if (FindSymbol(conn, (ConstStr255Param)name, &sym, &cls) != noErr)
        return NULL;
    return sym;
}

bool m9dh_register(void)
{
    if (g_comp)
        return true;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pInterfaceLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr)
        return false;

    CM.RegisterComponent = (M9RegCompProc)find_cm_sym(conn, (const unsigned char *)"\pRegisterComponent");
    CM.UnregisterComponent = (M9UnregCompProc)find_cm_sym(conn, (const unsigned char *)"\pUnregisterComponent");
    CM.SetComponentInstanceStorage =
        (M9SetStorageProc)find_cm_sym(conn, (const unsigned char *)"\pSetComponentInstanceStorage");
    CM.NewRoutineDescriptor = (M9NewRDProc)find_cm_sym(conn, (const unsigned char *)"\pNewRoutineDescriptor");
    CM.DisposeRoutineDescriptor = (M9DispRDProc)find_cm_sym(conn, (const unsigned char *)"\pDisposeRoutineDescriptor");
    if (!CM.RegisterComponent || !CM.UnregisterComponent || !CM.SetComponentInstanceStorage ||
        !CM.NewRoutineDescriptor || !CM.DisposeRoutineDescriptor)
        return false;

    g_comp_upp = CM.NewRoutineDescriptor((ProcPtr)m9dh_dispatch, kM9CompRoutineProcInfo, (SInt8)kM9PowerPCISA);
    if (!g_comp_upp)
        return false;
    M9ComponentDescription cd;
    memset(&cd, 0, sizeof cd);
    cd.componentType = kM9DataHandlerType;
    cd.componentSubType = kM9DataHandlerSubType;
    cd.componentManufacturer = 0x4D395442UL; /* 'M9TB' */
    cd.componentFlags = kM9DataHCanRead;
    g_comp = CM.RegisterComponent(&cd, g_comp_upp, 0, NULL, NULL, NULL);
    if (!g_comp) {
        CM.DisposeRoutineDescriptor(g_comp_upp);
        g_comp_upp = NULL;
        return false;
    }
    return true;
}

void m9dh_unregister(void)
{
    if (g_comp && CM.UnregisterComponent) {
        CM.UnregisterComponent(g_comp);
        g_comp = NULL;
    }
    if (g_comp_upp && CM.DisposeRoutineDescriptor) {
        CM.DisposeRoutineDescriptor(g_comp_upp);
        g_comp_upp = NULL;
    }
}

M9DhSource *m9dh_source_new(AuNet *net, AuOtNet *ot, const uint8_t *moov_buf, size_t moov_len, const char *ua,
                            const char *trk0_url, uint64_t trk0_len, const char *trk1_url, uint64_t trk1_len)
{
    if (!net || !moov_buf || moov_len < 16 || !trk0_url || !trk0_url[0] || trk0_len == 0)
        return NULL;

    M9DhSource *src = au_calloc(sizeof *src);
    src->magic = kDhMagic;
    src->net = net;
    src->ot = ot;
    snprintf(src->ua, sizeof src->ua, "%s", ua ? ua : "");

    src->moov_buf = au_alloc(moov_len);
    memcpy(src->moov_buf, moov_buf, moov_len);
    au_mp4_write_self_mov_hdr(src->hdr28, (uint32_t)(trk0_len + (trk1_url ? trk1_len : 0)));
    m9_virt_layout_init(&src->layout, trk0_len, trk1_url ? trk1_len : 0, moov_len);

    src->tracks[0].active = true;
    src->tracks[0].owner = src;
    src->tracks[0].url = au_strndup(trk0_url, strlen(trk0_url));
    src->tracks[0].total_len = trk0_len;
    src->tracks[0].cache = au_alloc(kDhCacheCap);
    trk_start_fetch(&src->tracks[0], 0, kDhFetchChunk);

    if (trk1_url && trk1_url[0] && trk1_len > 0) {
        src->tracks[1].active = true;
        src->tracks[1].owner = src;
        src->tracks[1].url = au_strndup(trk1_url, strlen(trk1_url));
        src->tracks[1].total_len = trk1_len;
        src->tracks[1].cache = au_alloc(kDhCacheCap);
        trk_start_fetch(&src->tracks[1], 0, kDhFetchChunk);
    }

    return src;
}

void m9dh_source_free(M9DhSource *src)
{
    if (!src)
        return;
    src->closed = true;
    src->magic = 0;
    for (int i = 0; i < 2; i++) {
        if (src->tracks[i].xfer) {
            au_http_cancel(src->tracks[i].xfer);
            src->tracks[i].xfer = NULL;
        }
        au_free(src->tracks[i].url);
        au_free(src->tracks[i].cache);
    }
    au_free(src->moov_buf);
    au_free(src);
}

Handle m9dh_make_dataref(M9DhSource *src)
{
    if (!src)
        return NULL;
    Handle dr = NewHandle((Size)sizeof(M9DhSource *));
    if (!dr)
        return NULL;
    HLock(dr);
    *(M9DhSource **)(*dr) = src;
    HUnlock(dr);
    return dr;
}

void m9dh_idle(M9DhSource *src)
{
    if (!src || src->closed)
        return;
    pump_pending_reqs(src);
}

bool m9dh_needs_net(const M9DhSource *src)
{
    if (!src || src->closed)
        return false;
    for (int i = 0; i < kDhMaxPending; i++) {
        if (src->pending[i].active)
            return true;
    }
    return false;
}

bool m9dh_has_active_xfer(const M9DhSource *src)
{
    if (!src || src->closed)
        return false;
    return src->tracks[0].xfer != NULL || src->tracks[1].xfer != NULL;
}
