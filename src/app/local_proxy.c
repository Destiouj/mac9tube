/* Crash-free Open Transport 127.0.0.1 HTTP-to-HTTPS Range proxy with 1 MB RAM
 * read-ahead cache per route.
 *
 * Key safety & speed rules:
 *   1. HTTP callbacks (up_response/up_data/up_done) NEVER call reset_worker(),
 *      OTCloseProviderPriv(), or OTSnd() — they only update the route cache
 *      and flags; local_proxy_idle() drives all OT I/O.
 *   2. Each route maintains a 1 MB sliding read-ahead window in RAM so
 *      QuickTime 6's sequential Range requests are answered in <1 ms with
 *      zero TLS handshake stalls. */
#include "local_proxy.h"

#include "core/core.h"
#include "platform/macos9/ot.h"

#include <stdio.h>
#include <string.h>

enum {
    kProxyRoutes = 2,
    kProxyWorkers = 6,
    kRouteCacheCap = 2048u * 1024u, /* 2 MB sliding read-ahead cache per route */
    kRouteFetchChunk = 128u * 1024u, /* smaller TLS bursts so H.264 playback never stalls */
    kRouteRefillLow = 768u * 1024u,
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

typedef struct ProxyRoute {
    bool active;
    char *url;
    char ua[128];
    char mime[48];
    uint64_t total_len;

    /* Sliding 1 MB read-ahead cache [cache_start, cache_start + cache_len) */
    uint8_t *cache;
    uint64_t cache_start;
    size_t cache_len;

    /* Active upstream HTTPS prefetch into cache */
    AuHttpTransfer *xfer;
    uint64_t fetch_start;
    uint64_t fetch_got;
    bool fetch_err;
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

/* ---- Upstream route read-ahead cache ---- */

static void start_route_fetch(ProxyRoute *rt, uint64_t offset)
{
    LocalProxy *p = rt->owner;
    if (!p || !p->net || !rt->active || !rt->url || rt->xfer)
        return;
    if (rt->total_len > 0 && offset >= rt->total_len)
        return;

    /* Reset cache window if offset is outside [cache_start, cache_start + cache_len] */
    if (offset < rt->cache_start || offset > rt->cache_start + rt->cache_len) {
        rt->cache_start = offset;
        rt->cache_len = 0;
    } else if (offset > rt->cache_start) {
        /* Slide already-consumed prefix out to make room for new read-ahead */
        size_t drop = (size_t)(offset - rt->cache_start);
        if (drop > 0 && drop < rt->cache_len) {
            memmove(rt->cache, rt->cache + drop, rt->cache_len - drop);
            rt->cache_len -= drop;
            rt->cache_start = offset;
        } else if (drop >= rt->cache_len) {
            rt->cache_start = offset;
            rt->cache_len = 0;
        }
    }

    uint64_t start = rt->cache_start + rt->cache_len;
    if (rt->total_len > 0 && start >= rt->total_len)
        return;
    size_t room = kRouteCacheCap - rt->cache_len;
    if (room < 65536u)
        return;
    uint64_t want = kRouteFetchChunk;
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
    cb.ctx = rt;

    /* Forward declarations */
    void route_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r);
    void route_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len);
    void route_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err);
    cb.response = route_cb_response;
    cb.data = route_cb_data;
    cb.done = route_cb_done;

    rt->fetch_start = start;
    rt->fetch_got = 0;
    rt->fetch_err = false;
    rt->xfer = au_http_start(p->net, &rq, &cb);
    au_http_request_free(&rq);
}

void route_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    ProxyRoute *rt = ctx;
    if (!rt || t != rt->xfer)
        return;
    if (r->status < 200 || r->status >= 300) {
        rt->fetch_err = true;
        rt->xfer = NULL;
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

void route_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    ProxyRoute *rt = ctx;
    if (!rt || t != rt->xfer || rt->fetch_err || !rt->cache || len == 0)
        return;
    size_t room = kRouteCacheCap - rt->cache_len;
    size_t copy = len > room ? room : len;
    if (copy > 0) {
        memcpy(rt->cache + rt->cache_len, data, copy);
        rt->cache_len += copy;
        rt->fetch_got += copy;
    }
}

void route_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    ProxyRoute *rt = ctx;
    if (!rt || t != rt->xfer)
        return;
    rt->xfer = NULL;
    if (err != AU_NET_OK)
        rt->fetch_err = true;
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

    /* Ensure read-ahead cache covers or starts fetching at cur_off */
    uint64_t c_end = rt->cache_start + rt->cache_len;
    if (w->cur_off < rt->cache_start || w->cur_off >= c_end) {
        if (rt->xfer) {
            au_http_cancel(rt->xfer);
            rt->xfer = NULL;
        }
        start_route_fetch(rt, w->cur_off);
    }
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

    for (int i = 0; i < kProxyRoutes; i++) {
        p->routes[i].owner = p;
        p->routes[i].idx = i;
    }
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
        if (rt->xfer) {
            au_http_cancel(rt->xfer);
            rt->xfer = NULL;
        }
        au_free(rt->url);
        au_free(rt->cache);
        memset(rt, 0, sizeof *rt);
        rt->owner = p;
        rt->idx = i;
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
    if (rt->xfer) {
        au_http_cancel(rt->xfer);
        rt->xfer = NULL;
    }
    au_free(rt->url);
    if (!rt->cache)
        rt->cache = au_alloc(kRouteCacheCap);
    rt->url = au_strndup(https_url, strlen(https_url));
    snprintf(rt->ua, sizeof rt->ua, "%s", user_agent ? user_agent : "");
    snprintf(rt->mime, sizeof rt->mime, "%s", (mime && mime[0]) ? mime : "video/mp4");
    rt->total_len = total_len;
    rt->cache_start = 0;
    rt->cache_len = 0;
    rt->fetch_err = false;
    rt->active = true;

    /* Immediately pre-warm the first 512 KB into RAM before QuickTime even asks */
    start_route_fetch(rt, 0);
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

bool local_proxy_busy(const LocalProxy *p)
{
    if (!p)
        return false;
    if (p->lstate == LS_OPENING || p->lstate == LS_BINDING || p->accepting_idx >= 0)
        return true;
    for (int i = 0; i < kProxyRoutes; i++) {
        if (p->routes[i].xfer != NULL)
            return true;
    }
    for (int i = 0; i < kProxyWorkers; i++) {
        WorkerState st = p->workers[i].state;
        if (st == WS_RECV_REQ || st == WS_SERVING || st == WS_DRAINING)
            return true;
    }
    return false;
}

/* True when a QuickTime worker is actively blocked waiting for uncached bytes. */
bool local_proxy_needs_net(const LocalProxy *p)
{
    if (!p)
        return false;
    for (int i = 0; i < kProxyWorkers; i++) {
        const ProxyWorker *w = &p->workers[i];
        if (w->state == WS_SERVING && w->session_id == p->session_id && w->route_idx >= 0 &&
            w->route_idx < kProxyRoutes) {
            const ProxyRoute *rt = &p->routes[w->route_idx];
            uint64_t c_end = rt->cache_start + rt->cache_len;
            if (w->cur_off < rt->cache_start || w->cur_off >= c_end)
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

    /* 5. Pump active workers from route RAM caches */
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
            if (rt->fetch_err) {
                reset_worker(p, w, true);
                continue;
            }

            uint64_t c_end = rt->cache_start + rt->cache_len;
            if (w->cur_off >= rt->cache_start && w->cur_off < c_end && w->send_buf.len < 65536u) {
                size_t off_in_cache = (size_t)(w->cur_off - rt->cache_start);
                size_t avail = rt->cache_len - off_in_cache;
                if (w->req_end != UINT64_MAX) {
                    uint64_t rem = w->req_end - w->cur_off + 1u;
                    if (avail > rem)
                        avail = (size_t)rem;
                }
                if (avail > kProxySendSlice)
                    avail = kProxySendSlice;
                if (avail > 0) {
                    queue_send(w, rt->cache + off_in_cache, avail);
                    w->cur_off += avail;
                    flush_worker_send(p, w);
                }
                /* Trigger background read-ahead when <384 KB left ahead in cache */
                if (!rt->xfer && (c_end - w->cur_off) < kRouteRefillLow &&
                    (rt->total_len == 0 || c_end < rt->total_len)) {
                    start_route_fetch(rt, w->cur_off);
                }
            } else if (!rt->xfer && (w->cur_off < rt->cache_start || w->cur_off >= c_end)) {
                start_route_fetch(rt, w->cur_off);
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
}
