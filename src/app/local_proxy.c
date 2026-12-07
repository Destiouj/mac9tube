/* Crash-free Open Transport 127.0.0.1 HTTP-to-HTTPS Range proxy with
 * 2-slot anchor-safe RAM read-ahead cache per route.
 *
 * Key safety & video-smoothness rules:
 *   1. HTTP callbacks (slot_cb_response/slot_cb_data/slot_cb_done) NEVER call
 *      reset_worker(), OTCloseProviderPriv(), or OTSnd() — they only update
 *      the slot buffer and flags; local_proxy_idle() drives all OT I/O.
 *   2. Each route has two independent cache windows:
 *        - Slot 0 (main): 2 MB for video/muxed (1 MB for audio), anchored to
 *          the slowest active worker in the window so interleaved audio+video
 *          connections on muxed MP4 (itag 18) share ONE upstream HTTPS stream
 *          with zero cache-thrash and zero TLS reconnect storms.
 *        - Slot 1 (side): 512 KB (256 KB audio) for out-of-window probes or
 *          divergent track reads, so probes never wipe Slot 0 or cancel its
 *          HTTP/1.1 Keep-Alive TLS 1.3 connection.
 *   3. Flow-controlled workers (send_buf >= 64 KB) never trigger cache
 *      evictions or upstream fetches. */
#include "local_proxy.h"

#include "core/core.h"
#include "platform/macos9/ot.h"

#include <stdio.h>
#include <string.h>

enum {
    kProxyRoutes = 2,
    kProxyWorkers = 6,
    kRouteSlots = 2,
    kSlotMainVidCap = 2048u * 1024u, /* 2 MB main window for video/muxed route 0 */
    kSlotSideVidCap = 512u * 1024u,  /* 512 KB side window for route 0 probes/2nd track */
    kSlotMainAudCap = 1024u * 1024u, /* 1 MB main window for audio route 1 */
    kSlotSideAudCap = 256u * 1024u,  /* 256 KB side window for route 1 probes */
    kRouteFetchChunk = 384u * 1024u, /* 384 KB HTTP/1.1 Keep-Alive chunks */
    kRouteSideChunk = 192u * 1024u,
    kRouteRefillLow = 1024u * 1024u, /* keep >= 1 MB buffered ahead in main video slot */
    kRouteBehindKeep = 512u * 1024u, /* keep up to 512 KB behind lead worker for A/V sync */
    kProxySendSlice = 65536u
};

typedef enum {
    LS_FREE = 0,
    LS_OPENING,
    LS_BINDING,
    LS_LISTENING,
    LS_FAILED
} ListenState;

typedef enum {
    WS_FREE = 0,
    WS_OPENING,
    WS_READY,
    WS_ACCEPTING,
    WS_RECV_REQ,
    WS_SERVING,
    WS_DRAINING,
    WS_CLOSING,
    WS_ZOMBIE
} WorkerState;

struct ProxyRoute;

typedef struct ProxySlot {
    uint8_t *buf;
    size_t cap;
    uint64_t start;
    size_t len;

    AuHttpTransfer *xfer;
    uint64_t fetch_start;
    uint64_t fetch_end; /* inclusive target end */
    bool fetch_err;
    unsigned long last_hit_tick;
    struct ProxyRoute *route;
    int slot_idx;
} ProxySlot;

typedef struct ProxyRoute {
    bool active;
    char *url;
    char ua[128];
    char mime[48];
    uint64_t total_len;

    ProxySlot slots[kRouteSlots];
    struct LocalProxy *owner;
    int idx;
} ProxyRoute;

typedef struct ProxyWorker {
    volatile uint8_t ev_open, ev_disc;
    volatile AuOtResult open_result;
    void *volatile open_ref;

    WorkerState state;
    AuOtRef ep;
    struct LocalProxy *owner;

    char req_buf[2048];
    size_t req_len;

    AuBuf send_buf;
    size_t send_off;

    uint32_t session_id;
    int route_idx;
    bool is_head;
    bool want_partial;
    bool sent_header;
    uint64_t req_start;
    uint64_t req_end;
    uint64_t cur_off;
    uint64_t total_len;
    unsigned long close_tick;
} ProxyWorker;

struct LocalProxy {
    volatile uint8_t ev_open, ev_bind, ev_listen, ev_accept;
    volatile AuOtResult open_result, bind_result, accept_result;
    void *volatile open_ref;

    AuOtNet *ot;
    AuOtClient *ot_client;
    AuNet *net;
    bool held;

    ListenState lstate;
    AuOtRef listen_ep;
    AuOtInetAddress bind_req_addr;
    AuOtInetAddress bind_ret_addr;
    AuOtBind bind_req;
    AuOtBind bind_ret;
    uint16_t port;
    uint16_t fallback_port;

    int accepting_idx;
    AuOtCall accept_call;
    AuOtInetAddress accept_addr;

    uint32_t session_id;
    ProxyRoute routes[kProxyRoutes];
    ProxyWorker workers[kProxyWorkers];
};

static void barrier(void)
{
#if defined(__powerpc__) || defined(__ppc__)
    __asm__ __volatile__("sync" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

/* ---- Open Transport notifiers ---- */

static pascal void listen_notify(void *ctx, AuOtEvent code, AuOtResult result, void *cookie)
{
    LocalProxy *p = ctx;
    if (code == kAuOtEvOpenComplete) {
        p->open_ref = cookie;
        p->open_result = result;
        barrier();
        p->ev_open = 1;
    } else if (code == kAuOtEvBindComplete) {
        p->bind_result = result;
        barrier();
        p->ev_bind = 1;
    } else if (code == kAuOtEvListen) {
        barrier();
        p->ev_listen = 1;
    } else if (code == kAuOtEvAcceptComplete) {
        p->accept_result = result;
        barrier();
        p->ev_accept = 1;
    }
}

static pascal void worker_notify(void *ctx, AuOtEvent code, AuOtResult result, void *cookie)
{
    ProxyWorker *w = ctx;
    if (code == kAuOtEvOpenComplete) {
        w->open_ref = cookie;
        w->open_result = result;
        barrier();
        w->ev_open = 1;
    } else if (code == kAuOtEvDisconnect || code == kAuOtEvOrdRel) {
        w->ev_disc = 1;
    }
}

/* ---- Upstream 2-slot anchor-safe read-ahead cache ---- */

static void slot_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r);
static void slot_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len);
static void slot_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err);

static ProxySlot *find_slot_covering(ProxyRoute *rt, uint64_t off, bool touch)
{
    for (int s = 0; s < kRouteSlots; s++) {
        ProxySlot *sl = &rt->slots[s];
        if (sl->buf && sl->len > 0 && off >= sl->start && off < sl->start + sl->len) {
            if (touch)
                sl->last_hit_tick = TickCount();
            return sl;
        }
    }
    return NULL;
}

static const ProxySlot *find_slot_covering_const(const ProxyRoute *rt, uint64_t off)
{
    for (int s = 0; s < kRouteSlots; s++) {
        const ProxySlot *sl = &rt->slots[s];
        if (sl->buf && sl->len > 0 && off >= sl->start && off < sl->start + sl->len)
            return sl;
    }
    return NULL;
}

static bool slot_is_fetching_for(const ProxySlot *sl, uint64_t off)
{
    if (!sl->xfer)
        return false;
    if (off >= sl->fetch_start && off <= sl->fetch_end)
        return true;
    uint64_t c_end = sl->start + sl->len;
    if (off >= sl->start && off >= c_end && (off - c_end) < kRouteFetchChunk && off < sl->start + sl->cap)
        return true;
    return false;
}

static bool slot_has_active_worker(const LocalProxy *p, const ProxyRoute *rt, const ProxySlot *sl)
{
    if (!sl->buf || (sl->len == 0 && !sl->xfer))
        return false;
    uint64_t hi = sl->start + sl->cap;
    for (int i = 0; i < kProxyWorkers; i++) {
        const ProxyWorker *w = &p->workers[i];
        if (w->state == WS_SERVING && w->session_id == p->session_id && w->route_idx == rt->idx) {
            if (w->cur_off >= sl->start && w->cur_off < hi)
                return true;
        }
    }
    return false;
}

static void start_slot_fetch(LocalProxy *p, ProxyRoute *rt, ProxySlot *sl, uint64_t anchor_off)
{
    if (!p || !p->net || !rt->active || !rt->url || !sl->buf || sl->xfer)
        return;
    if (rt->total_len > 0 && anchor_off >= rt->total_len)
        return;

    size_t chunk_sz = (sl->slot_idx == 0) ? kRouteFetchChunk : kRouteSideChunk;
    if (chunk_sz > sl->cap)
        chunk_sz = sl->cap;

    /* Reset window if anchor_off is outside [start, start + len] */
    if (anchor_off < sl->start || anchor_off > sl->start + sl->len) {
        sl->start = anchor_off;
        sl->len = 0;
    } else if (sl->cap - sl->len < chunk_sz) {
        /* Only compact/slide when buffer room drops below one chunk, and
         * NEVER evict bytes still needed by a slower active worker in this
         * window (critical for 2-track muxed MP4 itag 18!). */
        uint64_t keep_from = anchor_off;
        uint64_t behind = (sl->slot_idx == 0) ? kRouteBehindKeep : (sl->cap / 4u);
        if (keep_from > sl->start + behind)
            keep_from -= behind;
        else
            keep_from = sl->start;

        for (int i = 0; i < kProxyWorkers; i++) {
            const ProxyWorker *w = &p->workers[i];
            if (w->state == WS_SERVING && w->session_id == p->session_id && w->route_idx == rt->idx) {
                if (w->cur_off >= sl->start && w->cur_off < keep_from)
                    keep_from = w->cur_off;
            }
        }
        if (keep_from > sl->start) {
            size_t drop = (size_t)(keep_from - sl->start);
            if (drop < sl->len) {
                memmove(sl->buf, sl->buf + drop, sl->len - drop);
                sl->len -= drop;
                sl->start = keep_from;
            } else {
                sl->start = keep_from;
                sl->len = 0;
            }
        }
    }

    uint64_t start = sl->start + sl->len;
    if (rt->total_len > 0 && start >= rt->total_len)
        return;
    size_t room = sl->cap - sl->len;
    if (room < 65536u)
        return;
    uint64_t want = chunk_sz;
    if (want > room)
        want = room;
    uint64_t end = start + want - 1u;
    if (rt->total_len > 0 && end >= rt->total_len)
        end = rt->total_len - 1u;

    AuHttpRequest rq;
    au_http_request_init(&rq, rt->url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.range_start = (int64_t)start;
    rq.range_end = (int64_t)end;
    if (rt->ua[0])
        au_headers_set(&rq.headers, "User-Agent", rt->ua);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = sl;
    cb.response = slot_cb_response;
    cb.data = slot_cb_data;
    cb.done = slot_cb_done;

    sl->fetch_start = start;
    sl->fetch_end = end;
    sl->fetch_err = false;
    sl->last_hit_tick = TickCount();
    sl->xfer = au_http_start(p->net, &rq, &cb);
    au_http_request_free(&rq);
}

static void request_miss_fetch(LocalProxy *p, ProxyRoute *rt, uint64_t off, bool allow_cancel)
{
    if (find_slot_covering(rt, off, false) != NULL)
        return;
    for (int s = 0; s < kRouteSlots; s++) {
        if (slot_is_fetching_for(&rt->slots[s], off))
            return;
    }

    /* If off sits right at the tail of an idle slot that has room, extend it. */
    for (int s = 0; s < kRouteSlots; s++) {
        ProxySlot *sl = &rt->slots[s];
        if (sl->buf && !sl->xfer && off == sl->start + sl->len) {
            start_slot_fetch(p, rt, sl, off);
            return;
        }
    }

    ProxySlot *s0 = &rt->slots[0];
    ProxySlot *s1 = &rt->slots[1];
    bool a0 = slot_has_active_worker(p, rt, s0);
    bool a1 = slot_has_active_worker(p, rt, s1);

    ProxySlot *pick = NULL;
    if (!a0 && !s0->xfer)
        pick = s0;
    else if (!a1 && !s1->xfer)
        pick = s1;
    else if (!a1)
        pick = s1;
    else if (!a0)
        pick = s0;
    else if (!s1->xfer)
        pick = s1;
    else if (!s0->xfer)
        pick = s0;
    else
        pick = (s1->last_hit_tick <= s0->last_hit_tick) ? s1 : s0;

    if (pick->xfer) {
        if (!allow_cancel)
            return;
        /* Only kill an active Keep-Alive transfer if the seek is far away
         * and nobody else is actively reading from this slot. */
        if (slot_has_active_worker(p, rt, pick))
            return;
        au_http_cancel(pick->xfer);
        pick->xfer = NULL;
    }

    start_slot_fetch(p, rt, pick, off);
}

static void slot_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    ProxySlot *sl = ctx;
    if (!sl || !sl->route || t != sl->xfer)
        return;
    ProxyRoute *rt = sl->route;
    if (r->status < 200 || r->status >= 300) {
        sl->fetch_err = true;
        sl->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (rt->total_len == 0) {
        const char *cr = r->headers ? au_headers_get(r->headers, "content-range") : NULL;
        uint64_t tot = local_proxy_parse_content_range(cr);
        if (tot > 0)
            rt->total_len = tot;
        else if (r->status == 200 && r->content_length > 0)
            rt->total_len = (uint64_t)r->content_length;
    }
}

static void slot_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    ProxySlot *sl = ctx;
    if (!sl || t != sl->xfer || sl->fetch_err || !sl->buf || len == 0)
        return;
    size_t room = sl->cap - sl->len;
    size_t copy = len > room ? room : len;
    if (copy > 0) {
        memcpy(sl->buf + sl->len, data, copy);
        sl->len += copy;
    }
    if (sl->len >= sl->cap && copy < len) {
        sl->xfer = NULL;
        au_http_cancel(t);
    }
}

static void slot_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    ProxySlot *sl = ctx;
    if (!sl || t != sl->xfer)
        return;
    sl->xfer = NULL;
    if (err != AU_NET_OK)
        sl->fetch_err = true;
}

/* ---- Worker lifecycle ---- */

static void start_worker_open(LocalProxy *p, ProxyWorker *w)
{
    w->ev_open = 0;
    w->ev_disc = 0;
    w->open_result = 0;
    w->open_ref = NULL;
    w->ep = NULL;
    w->req_len = 0;
    w->send_off = 0;
    au_buf_clear(&w->send_buf);
    w->sent_header = false;

    AuOtConfig *cfg = OTCreateConfiguration("tcp");
    if (!cfg) {
        w->state = WS_FREE;
        return;
    }
    OSStatus err = OTAsyncOpenEndpointPriv(cfg, 0, NULL, worker_notify, w, p->ot_client);
    w->state = (err == 0) ? WS_OPENING : WS_FREE;
}

static void reset_worker(LocalProxy *p, ProxyWorker *w, bool reopen)
{
    au_buf_clear(&w->send_buf);
    w->send_off = 0;
    w->req_len = 0;
    w->sent_header = false;

    if (w->ep) {
        OTCloseProviderPriv(w->ep, p->ot_client);
        w->ep = NULL;
    }
    if (w->state == WS_OPENING) {
        w->state = WS_ZOMBIE;
        return;
    }
    w->state = WS_FREE;
    if (reopen)
        start_worker_open(p, w);
}

static void queue_send(ProxyWorker *w, const void *data, size_t len)
{
    if (!data || len == 0)
        return;
    au_buf_append(&w->send_buf, data, len);
}

static bool flush_worker_send(LocalProxy *p, ProxyWorker *w)
{
    if (!w->ep)
        return false;
    while (w->send_off < w->send_buf.len) {
        size_t rem = w->send_buf.len - w->send_off;
        if (rem > kProxySendSlice)
            rem = kProxySendSlice;
        AuOtResult n = OTSnd(w->ep, w->send_buf.data + w->send_off, (UInt32)rem, 0);
        if (n > 0) {
            w->send_off += (size_t)n;
        } else if (n == kAuOtFlowErr || n == 0) {
            break;
        } else if (n == kAuOtLookErr) {
            AuOtResult lk = OTLook(w->ep);
            if (lk == kAuOtEvDisconnect) {
                OTRcvDisconnect(w->ep, NULL);
                reset_worker(p, w, true);
                return false;
            }
            if (lk == kAuOtEvOrdRel) {
                OTRcvOrderlyDisconnect(w->ep);
                reset_worker(p, w, true);
                return false;
            }
            break;
        } else if (n == kAuOtOutStateErr) {
            /* OTAccept handoff still settling: retry next idle pass */
            break;
        } else {
            reset_worker(p, w, true);
            return false;
        }
    }
    if (w->send_off >= w->send_buf.len) {
        au_buf_clear(&w->send_buf);
        w->send_off = 0;
    } else if (w->send_off >= 32768u) {
        size_t keep = w->send_buf.len - w->send_off;
        memmove(w->send_buf.data, w->send_buf.data + w->send_off, keep);
        w->send_buf.len = keep;
        w->send_off = 0;
    }
    return true;
}

static void finish_worker_send(ProxyWorker *w)
{
    if (w->ep)
        (void)OTSndOrderlyDisconnect(w->ep);
    w->close_tick = TickCount();
    w->state = WS_CLOSING;
}

/* ---- Request dispatch ---- */

static void handle_worker_req(LocalProxy *p, ProxyWorker *w)
{
    ProxyHttpReq req;
    if (!local_proxy_parse_req(w->req_buf, w->req_len, &req) || req.session_id != p->session_id ||
        req.route_idx < 0 || req.route_idx >= kProxyRoutes || !p->routes[req.route_idx].active) {
        static const char k404[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        queue_send(w, k404, sizeof(k404) - 1);
        w->state = WS_DRAINING;
        return;
    }

    ProxyRoute *rt = &p->routes[req.route_idx];
    w->session_id = req.session_id;
    w->route_idx = req.route_idx;
    w->is_head = req.is_head;
    w->want_partial = req.has_range;
    w->total_len = rt->total_len;
    w->req_start = req.has_range ? req.range_start : 0;
    w->req_end = req.has_range ? req.range_end : UINT64_MAX;
    if (w->total_len > 0) {
        if (w->req_start >= w->total_len) {
            static const char k416[] =
                "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            queue_send(w, k416, sizeof(k416) - 1);
            w->state = WS_DRAINING;
            return;
        }
        if (w->req_end == UINT64_MAX || w->req_end >= w->total_len)
            w->req_end = w->total_len - 1u;
    }
    w->cur_off = w->req_start;

    if (w->total_len > 0) {
        char hdr[384];
        size_t hlen = local_proxy_format_resp(hdr, sizeof hdr, w->want_partial, rt->mime, w->req_start, w->req_end,
                                              w->total_len, true);
        queue_send(w, hdr, hlen);
        w->sent_header = true;
    }

    if (w->is_head && w->total_len > 0) {
        w->state = WS_DRAINING;
        return;
    }

    w->state = WS_SERVING;

    /* Ensure one of the route's cache slots covers or fetches cur_off without
     * wiping an active main stream used by another worker. */
    request_miss_fetch(p, rt, w->cur_off, true);
}

/* ---- Listener setup ---- */

static void start_listen_bind(LocalProxy *p, uint16_t port)
{
    memset(&p->bind_req_addr, 0, sizeof p->bind_req_addr);
    p->bind_req_addr.fAddressType = kAuOtAfInet;
    p->bind_req_addr.fPort = port;
    p->bind_req_addr.fHost = 0x7F000001UL;

    memset(&p->bind_ret_addr, 0, sizeof p->bind_ret_addr);
    p->bind_req.addr.buf = (UInt8 *)&p->bind_req_addr;
    p->bind_req.addr.len = sizeof p->bind_req_addr;
    p->bind_req.addr.maxlen = sizeof p->bind_req_addr;
    p->bind_req.qlen = 4;

    p->bind_ret.addr.buf = (UInt8 *)&p->bind_ret_addr;
    p->bind_ret.addr.len = 0;
    p->bind_ret.addr.maxlen = sizeof p->bind_ret_addr;
    p->bind_ret.qlen = 0;

    p->ev_bind = 0;
    p->bind_result = 0;
    OSStatus err = OTBind(p->listen_ep, &p->bind_req, &p->bind_ret);
    p->lstate = (err == 0) ? LS_BINDING : LS_FAILED;
}

/* ---- Public API ---- */

static void init_route_ptrs(LocalProxy *p, int idx)
{
    ProxyRoute *rt = &p->routes[idx];
    rt->owner = p;
    rt->idx = idx;
    for (int s = 0; s < kRouteSlots; s++) {
        rt->slots[s].route = rt;
        rt->slots[s].slot_idx = s;
    }
}

LocalProxy *local_proxy_new(AuOtNet *ot, AuNet *net)
{
    if (!ot || !net)
        return NULL;
    AuOtClient *client = au_ot_net_client(ot);
    if (!client)
        return NULL;

    LocalProxy *p = au_calloc(sizeof *p);
    p->ot = ot;
    p->ot_client = client;
    p->net = net;
    p->accepting_idx = -1;
    p->fallback_port = 19090;
    p->session_id = 1;
    if (HoldMemory(p, sizeof *p) == noErr)
        p->held = true;

    for (int i = 0; i < kProxyRoutes; i++)
        init_route_ptrs(p, i);
    for (int i = 0; i < kProxyWorkers; i++)
        p->workers[i].owner = p;

    AuOtConfig *cfg = OTCreateConfiguration("tilisten,tcp");
    if (!cfg) {
        p->lstate = LS_FAILED;
        return p;
    }
    OSStatus err = OTAsyncOpenEndpointPriv(cfg, 0, NULL, listen_notify, p, p->ot_client);
    p->lstate = (err == 0) ? LS_OPENING : LS_FAILED;

    for (int i = 0; i < kProxyWorkers; i++)
        start_worker_open(p, &p->workers[i]);

    return p;
}

void local_proxy_clear(LocalProxy *p)
{
    if (!p)
        return;
    for (int i = 0; i < kProxyRoutes; i++) {
        ProxyRoute *rt = &p->routes[i];
        for (int s = 0; s < kRouteSlots; s++) {
            ProxySlot *sl = &rt->slots[s];
            if (sl->xfer) {
                au_http_cancel(sl->xfer);
                sl->xfer = NULL;
            }
            au_free(sl->buf);
            sl->buf = NULL;
        }
        au_free(rt->url);
        memset(rt, 0, sizeof *rt);
        init_route_ptrs(p, i);
    }
    for (int i = 0; i < kProxyWorkers; i++) {
        ProxyWorker *w = &p->workers[i];
        if (w->state == WS_RECV_REQ || w->state == WS_SERVING || w->state == WS_DRAINING || w->state == WS_CLOSING)
            reset_worker(p, w, true);
    }
}

void local_proxy_free(LocalProxy *p)
{
    if (!p)
        return;
    local_proxy_clear(p);
    for (int i = 0; i < kProxyWorkers; i++) {
        ProxyWorker *w = &p->workers[i];
        au_buf_free(&w->send_buf);
        if (w->ep)
            OTCloseProviderPriv(w->ep, p->ot_client);
        else if ((w->state == WS_OPENING || w->state == WS_ZOMBIE) && w->ev_open && w->open_result == 0)
            OTCloseProviderPriv(w->open_ref, p->ot_client);
    }
    if (p->listen_ep)
        OTCloseProviderPriv(p->listen_ep, p->ot_client);
    else if (p->lstate == LS_OPENING && p->ev_open && p->open_result == 0)
        OTCloseProviderPriv(p->open_ref, p->ot_client);
    if (p->held)
        UnholdMemory(p, sizeof *p);
    au_free(p);
}

uint32_t local_proxy_begin_session(LocalProxy *p)
{
    if (!p)
        return 0;
    local_proxy_clear(p);
    p->session_id++;
    if (p->session_id == 0)
        p->session_id = 1;
    return p->session_id;
}

void local_proxy_set_stream(LocalProxy *p, int route_idx, const char *https_url, const char *user_agent,
                            const char *mime, uint64_t total_len)
{
    if (!p || route_idx < 0 || route_idx >= kProxyRoutes || !https_url || !https_url[0])
        return;
    ProxyRoute *rt = &p->routes[route_idx];
    for (int s = 0; s < kRouteSlots; s++) {
        ProxySlot *sl = &rt->slots[s];
        if (sl->xfer) {
            au_http_cancel(sl->xfer);
            sl->xfer = NULL;
        }
        size_t want_cap = (route_idx == 0) ? (s == 0 ? kSlotMainVidCap : kSlotSideVidCap)
                                           : (s == 0 ? kSlotMainAudCap : kSlotSideAudCap);
        if (!sl->buf || sl->cap != want_cap) {
            au_free(sl->buf);
            sl->buf = au_alloc(want_cap);
            sl->cap = sl->buf ? want_cap : 0;
        }
        sl->start = 0;
        sl->len = 0;
        sl->fetch_start = 0;
        sl->fetch_end = 0;
        sl->fetch_err = false;
        sl->last_hit_tick = 0;
    }
    au_free(rt->url);
    rt->url = au_strndup(https_url, strlen(https_url));
    snprintf(rt->ua, sizeof rt->ua, "%s", user_agent ? user_agent : "");
    snprintf(rt->mime, sizeof rt->mime, "%s", (mime && mime[0]) ? mime : "video/mp4");
    rt->total_len = total_len;
    rt->active = true;

    /* Immediately begin pre-warming Slot 0 from byte 0 before QuickTime asks. */
    start_slot_fetch(p, rt, &rt->slots[0], 0);
}

bool local_proxy_ready(const LocalProxy *p) { return p && p->lstate == LS_LISTENING && p->port != 0; }

uint16_t local_proxy_port(const LocalProxy *p) { return p ? p->port : 0; }

bool local_proxy_route_url(const LocalProxy *p, int route_idx, char *out, size_t cap)
{
    if (!local_proxy_ready(p) || !out || cap == 0 || (route_idx != 0 && route_idx != 1))
        return false;
    snprintf(out, cap, "http://127.0.0.1:%u/%lu/%s", (unsigned)p->port, (unsigned long)p->session_id,
             route_idx == 0 ? "v.mp4" : "a.m4a");
    return true;
}

size_t local_proxy_cached_bytes(const LocalProxy *p, int route_idx)
{
    if (!p || route_idx < 0 || route_idx >= kProxyRoutes)
        return 0;
    const ProxyRoute *rt = &p->routes[route_idx];
    if (!rt->active)
        return 0;
    return rt->slots[0].len;
}

bool local_proxy_busy(const LocalProxy *p)
{
    if (!p)
        return false;
    if (p->lstate == LS_OPENING || p->lstate == LS_BINDING || p->accepting_idx >= 0)
        return true;
    for (int i = 0; i < kProxyRoutes; i++) {
        for (int s = 0; s < kRouteSlots; s++) {
            if (p->routes[i].slots[s].xfer != NULL)
                return true;
        }
    }
    for (int i = 0; i < kProxyWorkers; i++) {
        WorkerState st = p->workers[i].state;
        if (st == WS_RECV_REQ || st == WS_SERVING || st == WS_DRAINING)
            return true;
    }
    return false;
}

/* True ONLY when a non-flow-controlled QuickTime worker is blocked on uncached bytes. */
bool local_proxy_needs_net(const LocalProxy *p)
{
    if (!p)
        return false;
    for (int i = 0; i < kProxyWorkers; i++) {
        const ProxyWorker *w = &p->workers[i];
        if (w->state == WS_SERVING && (w->send_buf.len - w->send_off) < 65536u && w->session_id == p->session_id &&
            w->route_idx >= 0 && w->route_idx < kProxyRoutes) {
            const ProxyRoute *rt = &p->routes[w->route_idx];
            if (rt->active && find_slot_covering_const(rt, w->cur_off) == NULL)
                return true;
        }
    }
    return false;
}

void local_proxy_idle(LocalProxy *p)
{
    if (!p)
        return;

    /* 1. Drive listener state machine */
    if (p->lstate == LS_OPENING && p->ev_open) {
        p->ev_open = 0;
        if (p->open_result == 0 && p->open_ref) {
            p->listen_ep = p->open_ref;
            OTSetNonBlocking(p->listen_ep);
            start_listen_bind(p, 0);
        } else {
            p->lstate = LS_FAILED;
        }
    } else if (p->lstate == LS_BINDING && p->ev_bind) {
        p->ev_bind = 0;
        if (p->bind_result == 0 && p->bind_ret_addr.fPort != 0) {
            p->port = p->bind_ret_addr.fPort;
            p->lstate = LS_LISTENING;
        } else if (p->fallback_port < 19110) {
            start_listen_bind(p, p->fallback_port++);
        } else {
            p->lstate = LS_FAILED;
        }
    }

    /* 2. Complete pending OTAccept */
    if (p->accepting_idx >= 0 && p->ev_accept) {
        p->ev_accept = 0;
        int idx = p->accepting_idx;
        p->accepting_idx = -1;
        ProxyWorker *w = &p->workers[idx];
        if (p->accept_result == 0 && w->state == WS_ACCEPTING)
            w->state = WS_RECV_REQ;
        else
            reset_worker(p, w, true);
    }

    /* 3. Advance worker opens / zombies */
    for (int i = 0; i < kProxyWorkers; i++) {
        ProxyWorker *w = &p->workers[i];
        if (w->state == WS_OPENING && w->ev_open) {
            w->ev_open = 0;
            if (w->open_result == 0 && w->open_ref) {
                w->ep = w->open_ref;
                OTSetNonBlocking(w->ep);
                w->state = WS_READY;
            } else {
                w->state = WS_FREE;
            }
        } else if (w->state == WS_ZOMBIE && w->ev_open) {
            w->ev_open = 0;
            if (w->open_result == 0 && w->open_ref)
                OTCloseProviderPriv(w->open_ref, p->ot_client);
            start_worker_open(p, w);
        }
    }

    /* 4. Accept incoming QuickTime connections on 127.0.0.1 */
    if (p->lstate == LS_LISTENING && p->accepting_idx < 0) {
        int ready_idx = -1;
        for (int i = 0; i < kProxyWorkers; i++) {
            if (p->workers[i].state == WS_READY) {
                ready_idx = i;
                break;
            }
        }
        if (ready_idx >= 0 && (p->ev_listen || OTLook(p->listen_ep) == kAuOtEvListen)) {
            p->ev_listen = 0;
            memset(&p->accept_call, 0, sizeof p->accept_call);
            memset(&p->accept_addr, 0, sizeof p->accept_addr);
            p->accept_call.addr.buf = (UInt8 *)&p->accept_addr;
            p->accept_call.addr.maxlen = sizeof p->accept_addr;
            if (OTListen(p->listen_ep, &p->accept_call) == 0) {
                ProxyWorker *w = &p->workers[ready_idx];
                p->ev_accept = 0;
                p->accept_result = 0;
                OSStatus aerr = OTAccept(p->listen_ep, w->ep, &p->accept_call);
                if (aerr == 0) {
                    w->state = WS_ACCEPTING;
                    p->accepting_idx = ready_idx;
                } else {
                    reset_worker(p, w, true);
                }
            }
        }
    }

    /* 5. Pump active workers from route RAM cache slots */
    for (int i = 0; i < kProxyWorkers; i++) {
        ProxyWorker *w = &p->workers[i];

        if (w->state == WS_RECV_REQ) {
            UInt32 flags = 0;
            size_t avail = sizeof(w->req_buf) - 1 - w->req_len;
            if (avail > 0) {
                AuOtResult n = OTRcv(w->ep, w->req_buf + w->req_len, (UInt32)avail, &flags);
                if (n > 0) {
                    w->req_len += (size_t)n;
                    w->req_buf[w->req_len] = 0;
                    if (strstr(w->req_buf, "\r\n\r\n") != NULL)
                        handle_worker_req(p, w);
                } else if (n == kAuOtLookErr) {
                    AuOtResult lk = OTLook(w->ep);
                    if (lk == kAuOtEvDisconnect) {
                        OTRcvDisconnect(w->ep, NULL);
                        reset_worker(p, w, true);
                    } else if (lk == kAuOtEvOrdRel) {
                        OTRcvOrderlyDisconnect(w->ep);
                        reset_worker(p, w, true);
                    }
                } else if (n != kAuOtNoDataErr && n != kAuOtOutStateErr && n < 0) {
                    reset_worker(p, w, true);
                }
            } else {
                reset_worker(p, w, true);
            }
            continue;
        }

        if (w->state == WS_SERVING) {
            if (!flush_worker_send(p, w))
                continue;
            ProxyRoute *rt = (w->session_id == p->session_id && w->route_idx >= 0 && w->route_idx < kProxyRoutes)
                                 ? &p->routes[w->route_idx]
                                 : NULL;
            if (!rt || !rt->active) {
                reset_worker(p, w, true);
                continue;
            }
            if (!w->sent_header && rt->total_len > 0) {
                w->total_len = rt->total_len;
                if (w->req_end == UINT64_MAX || w->req_end >= w->total_len)
                    w->req_end = w->total_len - 1u;
                char hdr[384];
                size_t hlen = local_proxy_format_resp(hdr, sizeof hdr, w->want_partial, rt->mime, w->req_start,
                                                      w->req_end, w->total_len, true);
                queue_send(w, hdr, hlen);
                w->sent_header = true;
                if (w->is_head) {
                    w->state = WS_DRAINING;
                    continue;
                }
            }

            if (w->total_len > 0 && (w->cur_off > w->req_end || w->cur_off >= w->total_len)) {
                w->state = WS_DRAINING;
                continue;
            }

            /* Never feed or trigger cache evictions for a flow-controlled worker. */
            if ((w->send_buf.len - w->send_off) >= 65536u)
                continue;

            ProxySlot *sl = find_slot_covering(rt, w->cur_off, true);
            if (sl) {
                size_t off_in_slot = (size_t)(w->cur_off - sl->start);
                size_t avail = sl->len - off_in_slot;
                if (w->req_end != UINT64_MAX) {
                    uint64_t rem = w->req_end - w->cur_off + 1u;
                    if (avail > rem)
                        avail = (size_t)rem;
                }
                if (avail > kProxySendSlice)
                    avail = kProxySendSlice;
                if (avail > 0) {
                    queue_send(w, sl->buf + off_in_slot, avail);
                    w->cur_off += avail;
                    flush_worker_send(p, w);
                }
            } else {
                if (rt->slots[0].fetch_err && rt->slots[1].fetch_err) {
                    reset_worker(p, w, true);
                    continue;
                }
                request_miss_fetch(p, rt, w->cur_off, false);
            }
            continue;
        }

        if (w->state == WS_DRAINING) {
            if (!flush_worker_send(p, w))
                continue;
            if (w->send_buf.len == 0)
                finish_worker_send(w);
            continue;
        }

        if (w->state == WS_CLOSING) {
            if (w->ev_disc || (TickCount() - w->close_tick) >= 120UL) {
                reset_worker(p, w, true);
            } else if (w->ep) {
                UInt32 flags = 0;
                char sink[256];
                AuOtResult r = OTRcv(w->ep, sink, sizeof sink, &flags);
                if (r == kAuOtLookErr) {
                    AuOtResult lk = OTLook(w->ep);
                    if (lk == kAuOtEvDisconnect) {
                        OTRcvDisconnect(w->ep, NULL);
                        reset_worker(p, w, true);
                    } else if (lk == kAuOtEvOrdRel) {
                        OTRcvOrderlyDisconnect(w->ep);
                        reset_worker(p, w, true);
                    }
                }
            }
        }
    }

    /* 6. Proactive background read-ahead fill so caches stay full (1+ MB ahead)
     *    over HTTP/1.1 Keep-Alive even between worker reads and during startup. */
    for (int i = 0; i < kProxyRoutes; i++) {
        ProxyRoute *rt = &p->routes[i];
        if (!rt->active)
            continue;

        ProxySlot *s0 = &rt->slots[0];
        if (s0->buf && !s0->xfer && !s0->fetch_err) {
            uint64_t c_end = s0->start + s0->len;
            if (rt->total_len == 0 || c_end < rt->total_len) {
                uint64_t lead = s0->start;
                bool has_w = false;
                for (int k = 0; k < kProxyWorkers; k++) {
                    const ProxyWorker *w = &p->workers[k];
                    if (w->state == WS_SERVING && w->session_id == p->session_id && w->route_idx == i) {
                        if (w->cur_off >= s0->start && w->cur_off <= c_end) {
                            if (!has_w || w->cur_off > lead) {
                                lead = w->cur_off;
                                has_w = true;
                            }
                        }
                    }
                }
                uint64_t ahead = (c_end > lead) ? (c_end - lead) : 0;
                size_t refill_low = (i == 0) ? kRouteRefillLow : (kRouteRefillLow / 2u);
                if (ahead < refill_low)
                    start_slot_fetch(p, rt, s0, has_w ? lead : s0->start);
            }
        }

        ProxySlot *s1 = &rt->slots[1];
        if (s1->buf && !s1->xfer && !s1->fetch_err) {
            uint64_t c_end = s1->start + s1->len;
            if (rt->total_len == 0 || c_end < rt->total_len) {
                uint64_t lead = s1->start;
                bool has_w = false;
                for (int k = 0; k < kProxyWorkers; k++) {
                    const ProxyWorker *w = &p->workers[k];
                    if (w->state == WS_SERVING && w->session_id == p->session_id && w->route_idx == i &&
                        (w->send_buf.len - w->send_off) < 65536u) {
                        if (w->cur_off >= s1->start && w->cur_off <= c_end) {
                            if (!has_w || w->cur_off > lead) {
                                lead = w->cur_off;
                                has_w = true;
                            }
                        }
                    }
                }
                if (has_w && (c_end - lead) < kRouteSideChunk)
                    start_slot_fetch(p, rt, s1, lead);
            }
        }
    }
}
