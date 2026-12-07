/* In-process Open Transport loopback HTTP-to-HTTPS / RAM proxy for Mac OS 9.
 *
 * Bridges QuickTime 6's HTTP Range URLDataHandler (127.0.0.1:<port>) to
 * Mac9Tube's mbedTLS TLS 1.3 AuNet stack (live quiet streaming, no HDD) or
 * directly to a TempNewHandle RAM buffer. */
#include "local_proxy.h"

#include "core/core.h"
#include "platform/macos9/ot.h"

#include <stdio.h>
#include <string.h>

enum {
    kProxyRoutes = 2,
    kProxyWorkers = 6,
    kProxyChunkBytes = 256u * 1024u,
    kProxyBackpressureBytes = 64u * 1024u,
    kProxySendSlice = 32768u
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
    WS_SERVING_RAM,
    WS_SERVING_STREAM,
    WS_DRAINING,
    WS_CLOSING,
    WS_ZOMBIE
} WorkerState;

typedef struct ProxyRoute {
    bool active;
    bool is_ram;
    char *url;
    char ua[128];
    char mime[48];
    uint64_t total_len;
    Handle ram_hdl;
} ProxyRoute;

typedef struct ProxyWorker {
    /* Written by notifier */
    volatile uint8_t ev_open, ev_disc;
    volatile AuOtResult open_result;
    void *volatile open_ref;

    /* Main task only */
    WorkerState state;
    AuOtRef ep;
    struct LocalProxy *owner;

    /* Incoming HTTP request */
    char req_buf[2048];
    size_t req_len;

    /* Outgoing response buffer (headers + streamed data) */
    AuBuf send_buf;
    size_t send_off;

    /* Active route copy */
    uint32_t session_id;
    int route_idx;
    bool is_head;
    bool want_partial;
    bool sent_header;
    uint64_t req_start;
    uint64_t req_end; /* inclusive, or UINT64_MAX if unknown */
    uint64_t cur_off; /* next byte offset to read from RAM or upstream */
    uint64_t total_len;

    /* Upstream HTTPS transfer (WS_SERVING_STREAM) */
    AuHttpTransfer *xfer;
    uint64_t chunk_start;
    bool pending_next_chunk;
    bool upstream_done;
    bool upstream_err;
    unsigned long close_tick;
} ProxyWorker;

struct LocalProxy {
    /* Listener notifier fields */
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

/* ---- Open Transport notifiers (deferred task time: record only) ---- */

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
    w->xfer = NULL;
    w->pending_next_chunk = false;
    w->upstream_done = false;
    w->upstream_err = false;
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
    if (w->xfer) {
        au_http_cancel(w->xfer);
        w->xfer = NULL;
    }
    au_buf_clear(&w->send_buf);
    w->send_off = 0;
    w->req_len = 0;
    w->pending_next_chunk = false;
    w->upstream_done = false;
    w->upstream_err = false;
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

static void finish_worker_send(LocalProxy *p, ProxyWorker *w)
{
    (void)p;
    if (w->ep)
        (void)OTSndOrderlyDisconnect(w->ep);
    w->close_tick = TickCount();
    w->state = WS_CLOSING;
}

/* ---- Upstream HTTPS chunk streaming (WS_SERVING_STREAM) ---- */

static void start_upstream_chunk(ProxyWorker *w);

static void up_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    ProxyWorker *w = ctx;
    if (!w || t != w->xfer)
        return;

    if (r->status == 416 && w->sent_header) {
        w->xfer = NULL;
        au_http_cancel(t);
        w->upstream_done = true;
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        w->xfer = NULL;
        au_http_cancel(t);
        w->upstream_err = true;
        return;
    }

    if (w->total_len == 0) {
        const char *cr = r->headers ? au_headers_get(r->headers, "content-range") : NULL;
        uint64_t tot = local_proxy_parse_content_range(cr);
        if (tot > 0) {
            w->total_len = tot;
            LocalProxy *p = w->owner;
            if (p && w->session_id == p->session_id && w->route_idx >= 0 && w->route_idx < kProxyRoutes)
                p->routes[w->route_idx].total_len = tot;
        } else if (r->status == 200 && r->content_length > 0) {
            w->total_len = (uint64_t)r->content_length;
        }
    }

    if (!w->sent_header) {
        LocalProxy *p = w->owner;
        const char *mime = (p && w->route_idx >= 0 && w->route_idx < kProxyRoutes) ? p->routes[w->route_idx].mime
                                                                                   : "video/mp4";
        uint64_t end = w->req_end;
        if (w->total_len > 0 && (end == UINT64_MAX || end >= w->total_len))
            end = w->total_len - 1u;
        w->req_end = end;

        char hdr[384];
        size_t hlen = local_proxy_format_resp(hdr, sizeof hdr, w->want_partial && end != UINT64_MAX, mime,
                                              w->req_start, end, w->total_len, w->total_len > 0);
        queue_send(w, hdr, hlen);
        w->sent_header = true;
    }
}

static void up_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    ProxyWorker *w = ctx;
    if (!w || t != w->xfer || len == 0 || w->upstream_err)
        return;

    size_t use = len;
    if (w->req_end != UINT64_MAX) {
        if (w->cur_off > w->req_end)
            use = 0;
        else {
            uint64_t rem = w->req_end - w->cur_off + 1u;
            if ((uint64_t)use > rem)
                use = (size_t)rem;
        }
    }
    if (use > 0) {
        queue_send(w, data, use);
        w->cur_off += (uint64_t)use;
        flush_worker_send(w->owner, w);
    }
}

static void up_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    ProxyWorker *w = ctx;
    if (!w || t != w->xfer)
        return;
    w->xfer = NULL;
    if (w->upstream_err)
        return;
    if (err != AU_NET_OK) {
        w->upstream_err = true;
        return;
    }
    if (w->req_end != UINT64_MAX && w->cur_off > w->req_end) {
        w->upstream_done = true;
        return;
    }
    if (w->total_len > 0 && w->cur_off >= w->total_len) {
        w->upstream_done = true;
        return;
    }
    if (w->cur_off == w->chunk_start) {
        w->upstream_done = true;
        return;
    }
    w->pending_next_chunk = true;
}

static void start_upstream_chunk(ProxyWorker *w)
{
    LocalProxy *p = w->owner;
    if (!p || !p->net || w->session_id != p->session_id || w->route_idx < 0 || w->route_idx >= kProxyRoutes) {
        w->upstream_err = true;
        return;
    }
    ProxyRoute *rt = &p->routes[w->route_idx];
    if (!rt->active || rt->is_ram || !rt->url) {
        w->upstream_err = true;
        return;
    }

    uint64_t start = w->cur_off;
    uint64_t end = start + (uint64_t)kProxyChunkBytes - 1u;
    if (w->req_end != UINT64_MAX && end > w->req_end)
        end = w->req_end;
    if (w->total_len > 0 && end >= w->total_len)
        end = w->total_len - 1u;
    if (w->total_len > 0 && start >= w->total_len) {
        w->upstream_done = true;
        return;
    }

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
    cb.ctx = w;
    cb.response = up_response;
    cb.data = up_data;
    cb.done = up_done;

    w->chunk_start = start;
    w->xfer = au_http_start(p->net, &rq, &cb);
    au_http_request_free(&rq);
    if (!w->xfer)
        w->upstream_err = true;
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

    if (w->is_head && w->total_len > 0) {
        char hdr[384];
        size_t hlen = local_proxy_format_resp(hdr, sizeof hdr, w->want_partial, rt->mime, w->req_start, w->req_end,
                                              w->total_len, true);
        queue_send(w, hdr, hlen);
        w->state = WS_DRAINING;
        return;
    }

    if (rt->is_ram && rt->ram_hdl) {
        char hdr[384];
        size_t hlen = local_proxy_format_resp(hdr, sizeof hdr, w->want_partial, rt->mime, w->req_start, w->req_end,
                                              w->total_len, true);
        queue_send(w, hdr, hlen);
        w->sent_header = true;
        w->state = w->is_head ? WS_DRAINING : WS_SERVING_RAM;
        return;
    }

    /* Live HTTPS stream mode */
    if (w->total_len > 0) {
        char hdr[384];
        size_t hlen = local_proxy_format_resp(hdr, sizeof hdr, w->want_partial, rt->mime, w->req_start, w->req_end,
                                              w->total_len, true);
        queue_send(w, hdr, hlen);
        w->sent_header = true;
    }
    w->state = WS_SERVING_STREAM;
    start_upstream_chunk(w);
}

/* ---- Listener setup ---- */

static void start_listen_bind(LocalProxy *p, uint16_t port)
{
    memset(&p->bind_req_addr, 0, sizeof p->bind_req_addr);
    p->bind_req_addr.fAddressType = kAuOtAfInet;
    p->bind_req_addr.fPort = port;
    p->bind_req_addr.fHost = 0x7F000001UL; /* 127.0.0.1 (big-endian PPC) */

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
    if (err != 0)
        p->lstate = LS_FAILED;
    else
        p->lstate = LS_BINDING;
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
        au_free(p->routes[i].url);
        memset(&p->routes[i], 0, sizeof p->routes[i]);
    }
    for (int i = 0; i < kProxyWorkers; i++) {
        ProxyWorker *w = &p->workers[i];
        if (w->state == WS_RECV_REQ || w->state == WS_SERVING_RAM || w->state == WS_SERVING_STREAM ||
            w->state == WS_DRAINING || w->state == WS_CLOSING) {
            reset_worker(p, w, true);
        }
    }
}

void local_proxy_free(LocalProxy *p)
{
    if (!p)
        return;
    for (int i = 0; i < kProxyRoutes; i++)
        au_free(p->routes[i].url);
    for (int i = 0; i < kProxyWorkers; i++) {
        ProxyWorker *w = &p->workers[i];
        if (w->xfer) {
            au_http_cancel(w->xfer);
            w->xfer = NULL;
        }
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
    au_free(rt->url);
    memset(rt, 0, sizeof *rt);
    rt->active = true;
    rt->is_ram = false;
    rt->url = au_strndup(https_url, strlen(https_url));
    snprintf(rt->ua, sizeof rt->ua, "%s", user_agent ? user_agent : "");
    snprintf(rt->mime, sizeof rt->mime, "%s", (mime && mime[0]) ? mime : "video/mp4");
    rt->total_len = total_len;
}

void local_proxy_set_ram(LocalProxy *p, int route_idx, Handle ram_hdl, uint64_t ram_len, const char *mime)
{
    if (!p || route_idx < 0 || route_idx >= kProxyRoutes || !ram_hdl || ram_len == 0)
        return;
    ProxyRoute *rt = &p->routes[route_idx];
    au_free(rt->url);
    memset(rt, 0, sizeof *rt);
    rt->active = true;
    rt->is_ram = true;
    rt->ram_hdl = ram_hdl;
    rt->total_len = ram_len;
    snprintf(rt->mime, sizeof rt->mime, "%s", (mime && mime[0]) ? mime : "video/mp4");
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
    for (int i = 0; i < kProxyWorkers; i++) {
        WorkerState st = p->workers[i].state;
        if (st == WS_RECV_REQ || st == WS_SERVING_RAM || st == WS_SERVING_STREAM || st == WS_DRAINING)
            return true;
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
        if (p->accept_result == 0 && w->state == WS_ACCEPTING) {
            w->state = WS_RECV_REQ;
        } else {
            reset_worker(p, w, true);
        }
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

    /* 5. Pump active workers */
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
                } else if (n != kAuOtNoDataErr && n < 0) {
                    reset_worker(p, w, true);
                }
            } else {
                reset_worker(p, w, true);
            }
            continue;
        }

        if (w->state == WS_SERVING_RAM) {
            if (!flush_worker_send(p, w))
                continue;
            if (w->send_buf.len < kProxyBackpressureBytes) {
                ProxyRoute *rt = (w->session_id == p->session_id && w->route_idx >= 0 && w->route_idx < kProxyRoutes)
                                     ? &p->routes[w->route_idx]
                                     : NULL;
                if (!rt || !rt->active || !rt->is_ram || !rt->ram_hdl) {
                    reset_worker(p, w, true);
                    continue;
                }
                if (w->cur_off > w->req_end || w->cur_off >= rt->total_len) {
                    w->state = WS_DRAINING;
                } else {
                    uint64_t rem = w->req_end - w->cur_off + 1u;
                    if (rem > kProxySendSlice)
                        rem = kProxySendSlice;
                    HLock(rt->ram_hdl);
                    queue_send(w, (const uint8_t *)(*rt->ram_hdl) + w->cur_off, (size_t)rem);
                    HUnlock(rt->ram_hdl);
                    w->cur_off += rem;
                    flush_worker_send(p, w);
                }
            }
            continue;
        }

        if (w->state == WS_SERVING_STREAM) {
            if (!flush_worker_send(p, w))
                continue;
            if (w->upstream_err) {
                reset_worker(p, w, true);
                continue;
            }
            if (w->pending_next_chunk && !w->xfer && w->send_buf.len < kProxyBackpressureBytes) {
                w->pending_next_chunk = false;
                start_upstream_chunk(w);
            }
            if (w->upstream_done && !w->xfer && w->send_buf.len == 0) {
                finish_worker_send(p, w);
                continue;
            }
            continue;
        }

        if (w->state == WS_DRAINING) {
            if (!flush_worker_send(p, w))
                continue;
            if (w->send_buf.len == 0)
                finish_worker_send(p, w);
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
