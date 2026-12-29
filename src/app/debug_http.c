/* Lightweight non-blocking Open Transport HTTP server for live Mac9Tube debug logs. */
#include "debug_http.h"

#include "core/core.h"
#include "debug_log.h"
#include "platform/macos9/ot.h"

#include <stdio.h>
#include <string.h>

enum {
    kDbgHttpWorkers = 3,
    kDbgHttpDefaultPort = 8099,
    kDbgHttpMaxPortTry = 10,
    kDbgHttpSendSlice = 16384u
};

typedef enum {
    DHS_OFF = 0,
    DHS_OPENING,
    DHS_BINDING,
    DHS_LISTENING,
    DHS_FAILED
} DbgListenState;

typedef enum {
    DHW_FREE = 0,
    DHW_OPENING,
    DHW_READY,
    DHW_ACCEPTING,
    DHW_RECV_REQ,
    DHW_SENDING,
    DHW_CLOSING,
    DHW_ZOMBIE
} DbgWorkerState;

typedef struct DbgHttpWorker {
    volatile uint8_t ev_open, ev_disc;
    volatile AuOtResult open_result;
    void *volatile open_ref;

    DbgWorkerState state;
    AuOtRef ep;
    char req_buf[1024];
    size_t req_len;
    AuBuf send_buf;
    size_t send_off;
    unsigned long close_tick;
    unsigned long state_tick;
} DbgHttpWorker;

struct DebugHttp {
    volatile uint8_t ev_open, ev_bind, ev_listen, ev_accept;
    volatile AuOtResult open_result, bind_result, accept_result;
    void *volatile open_ref;

    AuOtNet *ot;
    AuOtClient *ot_client;
    DbgHttpHeaderFn header_fn;

    bool held;
    bool code_held;

    DbgListenState lstate;
    AuOtRef listen_ep;
    AuOtInetAddress bind_req_addr;
    AuOtInetAddress bind_ret_addr;
    AuOtBind bind_req;
    AuOtBind bind_ret;
    uint16_t want_port;
    uint16_t try_port;
    uint16_t bound_port;
    char host_ip[32];

    int accepting_idx;
    AuOtCall accept_call;
    AuOtInetAddress accept_addr;

    DbgHttpWorker workers[kDbgHttpWorkers];
};

static void dh_barrier(void)
{
#if defined(__powerpc__) || defined(__ppc__)
    __asm__ __volatile__("sync" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

static pascal void dh_listen_notify(void *ctx, AuOtEvent code, AuOtResult result, void *cookie)
{
    DebugHttp *s = ctx;
    if (code == kAuOtEvOpenComplete) {
        s->open_ref = cookie;
        s->open_result = result;
        dh_barrier();
        s->ev_open = 1;
    } else if (code == kAuOtEvBindComplete) {
        s->bind_result = result;
        dh_barrier();
        s->ev_bind = 1;
    } else if (code == kAuOtEvListen) {
        dh_barrier();
        s->ev_listen = 1;
    } else if (code == kAuOtEvAcceptComplete) {
        s->accept_result = result;
        dh_barrier();
        s->ev_accept = 1;
    }
}

static pascal void dh_worker_notify(void *ctx, AuOtEvent code, AuOtResult result, void *cookie)
{
    DbgHttpWorker *w = ctx;
    if (code == kAuOtEvOpenComplete) {
        w->open_ref = cookie;
        w->open_result = result;
        dh_barrier();
        w->ev_open = 1;
    } else if (code == kAuOtEvDisconnect || code == kAuOtEvOrdRel) {
        w->ev_disc = 1;
    }
}

typedef pascal OSStatus (*OtInetGetIfInfoFn)(void *info, SInt32 val);

static void detect_local_ip(char out[32])
{
    out[0] = 0;
    static const unsigned char *const kLibs[2] = {
        (const unsigned char *)"\pOpenTptInternetLib",
        (const unsigned char *)"\pOTInetClientLib"
    };
    OtInetGetIfInfoFn fn = NULL;
    for (int i = 0; i < 2 && !fn; i++) {
        ConnectionID conn;
        Ptr main_addr = NULL;
        Str255 err;
        if (GetSharedLibrary((ConstStr63Param)kLibs[i], kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) ==
            noErr) {
            SymClass cls;
            Ptr sym = NULL;
            if (FindSymbol(conn, (ConstStr255Param) "\pOTInetGetInterfaceInfo", &sym, &cls) == noErr)
                fn = (OtInetGetIfInfoFn)sym;
        }
    }
    if (!fn)
        return;

    /* InetInterfaceInfo begins with UInt32 fAddress (big-endian IPv4) at offset 0. */
    uint32_t info_buf[256];
    memset(info_buf, 0, sizeof info_buf);
    if (fn(info_buf, -1L) == noErr && info_buf[0] != 0) {
        uint32_t ip = info_buf[0];
        snprintf(out, 32, "%u.%u.%u.%u", (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
                 (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu));
    }
}

static void start_worker_open(DebugHttp *s, DbgHttpWorker *w)
{
    w->ev_open = 0;
    w->ev_disc = 0;
    w->open_result = 0;
    w->open_ref = NULL;
    w->ep = NULL;
    w->req_len = 0;
    au_buf_clear(&w->send_buf);
    w->send_off = 0;

    AuOtConfig *cfg = OTCreateConfiguration("tcp");
    if (!cfg) {
        w->state = DHW_FREE;
        return;
    }
    OSStatus err = OTAsyncOpenEndpointPriv(cfg, 0, NULL, dh_worker_notify, w, s->ot_client);
    w->state = (err == 0) ? DHW_OPENING : DHW_FREE;
    w->state_tick = TickCount();
}

static void reset_worker(DebugHttp *s, DbgHttpWorker *w, bool reopen)
{
    if (w->ep) {
        OTCloseProviderPriv(w->ep, s->ot_client);
        w->ep = NULL;
    }
    w->req_len = 0;
    au_buf_clear(&w->send_buf);
    w->send_off = 0;
    w->ev_disc = 0;
    if (reopen && s->lstate != DHS_OFF && s->lstate != DHS_FAILED)
        start_worker_open(s, w);
    else
        w->state = DHW_FREE;
}

static void start_listen_bind(DebugHttp *s, uint16_t port)
{
    memset(&s->bind_req_addr, 0, sizeof s->bind_req_addr);
    s->bind_req_addr.fAddressType = kAuOtAfInet;
    s->bind_req_addr.fPort = port;
    s->bind_req_addr.fHost = 0UL; /* INADDR_ANY so LAN hosts can fetch logs */

    memset(&s->bind_ret_addr, 0, sizeof s->bind_ret_addr);
    s->bind_req.addr.buf = (UInt8 *)&s->bind_req_addr;
    s->bind_req.addr.len = sizeof s->bind_req_addr;
    s->bind_req.addr.maxlen = sizeof s->bind_req_addr;
    s->bind_req.qlen = 3;

    s->bind_ret.addr.buf = (UInt8 *)&s->bind_ret_addr;
    s->bind_ret.addr.len = 0;
    s->bind_ret.addr.maxlen = sizeof s->bind_ret_addr;
    s->bind_ret.qlen = 0;

    s->ev_bind = 0;
    s->bind_result = 0;
    OSStatus err = OTBind(s->listen_ep, &s->bind_req, &s->bind_ret);
    s->lstate = (err == 0) ? DHS_BINDING : DHS_FAILED;
}

static void append_html_escaped(AuBuf *out, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '&')
            au_buf_puts(out, "&amp;");
        else if (c == '<')
            au_buf_puts(out, "&lt;");
        else if (c == '>')
            au_buf_puts(out, "&gt;");
        else
            au_buf_putc(out, c);
    }
}

static void handle_http_req(DebugHttp *s, DbgHttpWorker *w)
{
    /* Parse request line: "GET /path HTTP/1.x" */
    char path[64];
    path[0] = 0;
    const char *sp1 = strchr(w->req_buf, ' ');
    if (sp1) {
        sp1++;
        size_t i = 0;
        while (sp1[i] && sp1[i] != ' ' && sp1[i] != '?' && sp1[i] != '\r' && sp1[i] != '\n' && i + 1 < sizeof path) {
            path[i] = sp1[i];
            i++;
        }
        path[i] = 0;
    }

    AuBuf body;
    au_buf_init(&body);
    const char *ctype = "text/plain; charset=utf-8";
    int status = 200;
    const char *reason = "OK";

    if (strcmp(path, "/") == 0 || strcmp(path, "/log") == 0 || strcmp(path, "/logs") == 0) {
        char hdr[512];
        hdr[0] = 0;
        if (s->header_fn)
            s->header_fn(hdr, sizeof hdr);
        dbg_format_report_lf(&body, hdr);
    } else if (strcmp(path, "/live") == 0 || strcmp(path, "/html") == 0) {
        ctype = "text/html; charset=utf-8";
        char hdr[512];
        hdr[0] = 0;
        if (s->header_fn)
            s->header_fn(hdr, sizeof hdr);
        AuBuf plain;
        dbg_format_report_lf(&plain, hdr);
        au_buf_puts(&body,
                    "<!doctype html><html><head><meta charset=\"utf-8\">"
                    "<meta http-equiv=\"refresh\" content=\"2\">"
                    "<title>Mac9Tube Live Log</title>"
                    "<style>body{background:#111;color:#d8f0d8;font:12px/1.4 monospace;margin:12px;}"
                    "a{color:#7cf;margin-right:12px;}pre{white-space:pre-wrap;}</style></head><body>"
                    "<div><b>Mac9Tube Live Log</b> (2s refresh) &mdash; "
                    "<a href=\"/\">Plain Text</a><a href=\"/live\">Refresh</a><a href=\"/clear\">Clear</a></div><pre>");
        if (plain.data && plain.len > 0)
            append_html_escaped(&body, plain.data, plain.len);
        au_buf_puts(&body, "</pre></body></html>\n");
        au_buf_free(&plain);
    } else if (strcmp(path, "/clear") == 0) {
        dbg_clear();
        au_buf_puts(&body, "Cleared.\n");
    } else {
        status = 404;
        reason = "Not Found";
        au_buf_puts(&body, "Not found. Use /, /log, /live, or /clear\n");
    }

    au_buf_clear(&w->send_buf);
    w->send_off = 0;
    char resp_hdr[320];
    int hlen = snprintf(resp_hdr, sizeof resp_hdr,
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %lu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Connection: close\r\n\r\n",
                        status, reason, ctype, (unsigned long)body.len);
    if (hlen > 0)
        au_buf_append(&w->send_buf, resp_hdr, (size_t)hlen);
    if (body.data && body.len > 0)
        au_buf_append(&w->send_buf, body.data, body.len);
    au_buf_free(&body);

    w->state = DHW_SENDING;
    w->state_tick = TickCount();
}

static bool flush_worker_send(DebugHttp *s, DbgHttpWorker *w)
{
    while (w->send_off < w->send_buf.len) {
        size_t rem = w->send_buf.len - w->send_off;
        if (rem > kDbgHttpSendSlice)
            rem = kDbgHttpSendSlice;
        AuOtResult n = OTSnd(w->ep, w->send_buf.data + w->send_off, (UInt32)rem, 0);
        if (n > 0) {
            w->send_off += (size_t)n;
        } else if (n == kAuOtFlowErr || n == kAuOtNoDataErr) {
            return true;
        } else {
            reset_worker(s, w, true);
            return false;
        }
    }
    au_buf_clear(&w->send_buf);
    w->send_off = 0;
    return true;
}

DebugHttp *debug_http_new(AuOtNet *ot, DbgHttpHeaderFn header_fn)
{
    if (!ot)
        return NULL;
    AuOtClient *client = au_ot_net_client(ot);
    if (!client)
        return NULL;

    DebugHttp *s = au_calloc(sizeof *s);
    s->ot = ot;
    s->ot_client = client;
    s->header_fn = header_fn;
    s->accepting_idx = -1;
    if (HoldMemory(s, sizeof *s) == noErr)
        s->held = true;
    void *ltv = (void *)dh_listen_notify;
    void *lcode = *(void *const *)ltv;
    void *wtv = (void *)dh_worker_notify;
    void *wcode = *(void *const *)wtv;
    if (HoldMemory(ltv, 16u) == noErr && lcode && HoldMemory(lcode, 1024u) == noErr &&
        HoldMemory(wtv, 16u) == noErr && wcode && HoldMemory(wcode, 1024u) == noErr) {
        s->code_held = true;
    }
    return s;
}

bool debug_http_start(DebugHttp *s, uint16_t port)
{
    if (!s || !s->ot_client)
        return false;
    if (s->lstate == DHS_OPENING || s->lstate == DHS_BINDING || s->lstate == DHS_LISTENING)
        return true;

    debug_http_stop(s);
    s->want_port = port ? port : kDbgHttpDefaultPort;
    s->try_port = s->want_port;
    s->bound_port = 0;
    s->accepting_idx = -1;
    detect_local_ip(s->host_ip);

    s->ev_open = 0;
    s->ev_bind = 0;
    s->ev_listen = 0;
    s->ev_accept = 0;
    s->open_result = 0;
    s->open_ref = NULL;

    AuOtConfig *cfg = OTCreateConfiguration("tilisten,tcp");
    if (!cfg) {
        s->lstate = DHS_FAILED;
        return false;
    }
    OSStatus err = OTAsyncOpenEndpointPriv(cfg, 0, NULL, dh_listen_notify, s, s->ot_client);
    if (err != 0) {
        s->lstate = DHS_FAILED;
        return false;
    }
    s->lstate = DHS_OPENING;
    for (int i = 0; i < kDbgHttpWorkers; i++)
        start_worker_open(s, &s->workers[i]);
    return true;
}

void debug_http_stop(DebugHttp *s)
{
    if (!s)
        return;
    for (int i = 0; i < kDbgHttpWorkers; i++) {
        DbgHttpWorker *w = &s->workers[i];
        au_buf_free(&w->send_buf);
        w->send_off = 0;
        if (w->ep) {
            OTCloseProviderPriv(w->ep, s->ot_client);
            w->ep = NULL;
        } else if ((w->state == DHW_OPENING || w->state == DHW_ZOMBIE) && w->ev_open && w->open_result == 0 &&
                   w->open_ref) {
            OTCloseProviderPriv(w->open_ref, s->ot_client);
        }
        w->state = DHW_FREE;
        w->ev_open = 0;
        w->ev_disc = 0;
    }
    if (s->listen_ep) {
        OTCloseProviderPriv(s->listen_ep, s->ot_client);
        s->listen_ep = NULL;
    } else if (s->lstate == DHS_OPENING && s->ev_open && s->open_result == 0 && s->open_ref) {
        OTCloseProviderPriv(s->open_ref, s->ot_client);
    }
    s->lstate = DHS_OFF;
    s->bound_port = 0;
    s->accepting_idx = -1;
}

void debug_http_free(DebugHttp *s)
{
    if (!s)
        return;
    debug_http_stop(s);
    if (s->code_held) {
        void *ltv = (void *)dh_listen_notify;
        void *lcode = *(void *const *)ltv;
        void *wtv = (void *)dh_worker_notify;
        void *wcode = *(void *const *)wtv;
        if (lcode)
            UnholdMemory(lcode, 1024u);
        UnholdMemory(ltv, 16u);
        if (wcode)
            UnholdMemory(wcode, 1024u);
        UnholdMemory(wtv, 16u);
    }
    if (s->held)
        UnholdMemory(s, sizeof *s);
    au_free(s);
}

bool debug_http_is_running(const DebugHttp *s)
{
    return s && (s->lstate == DHS_OPENING || s->lstate == DHS_BINDING || s->lstate == DHS_LISTENING);
}

bool debug_http_busy(const DebugHttp *s)
{
    if (!s || s->lstate == DHS_OFF || s->lstate == DHS_FAILED)
        return false;
    if (s->lstate == DHS_OPENING || s->lstate == DHS_BINDING || s->ev_listen || s->accepting_idx >= 0)
        return true;
    for (int i = 0; i < kDbgHttpWorkers; i++) {
        DbgWorkerState st = s->workers[i].state;
        if (st == DHW_RECV_REQ || st == DHW_SENDING || st == DHW_CLOSING || st == DHW_ACCEPTING)
            return true;
    }
    return false;
}

uint16_t debug_http_port(const DebugHttp *s) { return s ? s->bound_port : 0; }

void debug_http_url(const DebugHttp *s, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (!s || !debug_http_is_running(s)) {
        out[0] = 0;
        return;
    }
    uint16_t p = s->bound_port ? s->bound_port : s->want_port;
    const char *host = s->host_ip[0] ? s->host_ip : "<mac-ip>";
    snprintf(out, cap, "http://%s:%u/", host, (unsigned)p);
}

void debug_http_idle(DebugHttp *s)
{
    if (!s || s->lstate == DHS_OFF || s->lstate == DHS_FAILED)
        return;

    /* 1. Listener open/bind state machine */
    if (s->lstate == DHS_OPENING && s->ev_open) {
        s->ev_open = 0;
        if (s->open_result == 0 && s->open_ref) {
            s->listen_ep = s->open_ref;
            OTSetNonBlocking(s->listen_ep);
            start_listen_bind(s, s->try_port);
        } else {
            dbg_log("HTTP", "Live log server open failed (err=%ld)", (long)s->open_result);
            s->lstate = DHS_FAILED;
            return;
        }
    }

    if (s->lstate == DHS_BINDING && s->ev_bind) {
        s->ev_bind = 0;
        if (s->bind_result == 0) {
            s->bound_port = s->bind_ret_addr.fPort ? s->bind_ret_addr.fPort : s->try_port;
            s->lstate = DHS_LISTENING;
            char url[96];
            debug_http_url(s, url, sizeof url);
            dbg_log("HTTP", "Live log server ready: %s (and /live)", url);
        } else if ((uint16_t)(s->try_port - s->want_port) < kDbgHttpMaxPortTry) {
            s->try_port++;
            start_listen_bind(s, s->try_port);
        } else {
            dbg_log("HTTP", "Live log server bind failed on ports %u-%u (err=%ld)", (unsigned)s->want_port,
                    (unsigned)s->try_port, (long)s->bind_result);
            s->lstate = DHS_FAILED;
            return;
        }
    }

    /* 2. Complete pending worker opens */
    for (int i = 0; i < kDbgHttpWorkers; i++) {
        DbgHttpWorker *w = &s->workers[i];
        if (w->state == DHW_OPENING && w->ev_open) {
            w->ev_open = 0;
            if (w->open_result == 0 && w->open_ref) {
                w->ep = w->open_ref;
                OTSetNonBlocking(w->ep);
                w->state = DHW_READY;
            } else {
                w->state = DHW_FREE;
            }
        }
    }

    /* 3. Complete pending accept */
    if (s->accepting_idx >= 0 && s->ev_accept) {
        s->ev_accept = 0;
        DbgHttpWorker *w = &s->workers[s->accepting_idx];
        s->accepting_idx = -1;
        if (s->accept_result == 0) {
            w->state = DHW_RECV_REQ;
            w->req_len = 0;
            w->state_tick = TickCount();
        } else {
            reset_worker(s, w, true);
        }
    }

    /* 4. Accept new incoming connections */
    if (s->lstate == DHS_LISTENING && s->accepting_idx < 0) {
        int ready_idx = -1;
        for (int i = 0; i < kDbgHttpWorkers; i++) {
            if (s->workers[i].state == DHW_READY) {
                ready_idx = i;
                break;
            }
        }
        if (ready_idx >= 0 && (s->ev_listen || OTLook(s->listen_ep) == kAuOtEvListen)) {
            s->ev_listen = 0;
            memset(&s->accept_call, 0, sizeof s->accept_call);
            memset(&s->accept_addr, 0, sizeof s->accept_addr);
            s->accept_call.addr.buf = (UInt8 *)&s->accept_addr;
            s->accept_call.addr.maxlen = sizeof s->accept_addr;
            if (OTListen(s->listen_ep, &s->accept_call) == 0) {
                DbgHttpWorker *w = &s->workers[ready_idx];
                s->ev_accept = 0;
                s->accept_result = 0;
                if (OTAccept(s->listen_ep, w->ep, &s->accept_call) == 0) {
                    w->state = DHW_ACCEPTING;
                    s->accepting_idx = ready_idx;
                } else {
                    reset_worker(s, w, true);
                }
            }
        }
    }

    /* 5. Pump active HTTP log clients */
    unsigned long now = TickCount();
    for (int i = 0; i < kDbgHttpWorkers; i++) {
        DbgHttpWorker *w = &s->workers[i];

        if (w->state == DHW_RECV_REQ) {
            if ((now - w->state_tick) >= 300UL) { /* 5s idle request timeout */
                reset_worker(s, w, true);
                continue;
            }
            UInt32 flags = 0;
            size_t avail = sizeof(w->req_buf) - 1 - w->req_len;
            if (avail > 0) {
                AuOtResult n = OTRcv(w->ep, w->req_buf + w->req_len, (UInt32)avail, &flags);
                if (n > 0) {
                    w->req_len += (size_t)n;
                    w->req_buf[w->req_len] = 0;
                    if (strstr(w->req_buf, "\r\n\r\n") != NULL || strstr(w->req_buf, "\n\n") != NULL)
                        handle_http_req(s, w);
                } else if (n == kAuOtLookErr) {
                    AuOtResult lk = OTLook(w->ep);
                    if (lk == kAuOtEvDisconnect) {
                        OTRcvDisconnect(w->ep, NULL);
                        reset_worker(s, w, true);
                    } else if (lk == kAuOtEvOrdRel) {
                        OTRcvOrderlyDisconnect(w->ep);
                        reset_worker(s, w, true);
                    }
                } else if (n != kAuOtNoDataErr && n != kAuOtOutStateErr && n < 0) {
                    reset_worker(s, w, true);
                }
            } else {
                reset_worker(s, w, true);
            }
            continue;
        }

        if (w->state == DHW_SENDING) {
            if (!flush_worker_send(s, w))
                continue;
            if (w->send_buf.len == 0) {
                OTSndOrderlyDisconnect(w->ep);
                w->state = DHW_CLOSING;
                w->close_tick = now;
            }
            continue;
        }

        if (w->state == DHW_CLOSING) {
            if (w->ev_disc || (now - w->close_tick) >= 90UL) {
                reset_worker(s, w, true);
            } else if (w->ep) {
                UInt32 flags = 0;
                char sink[128];
                AuOtResult r = OTRcv(w->ep, sink, sizeof sink, &flags);
                if (r == kAuOtLookErr) {
                    AuOtResult lk = OTLook(w->ep);
                    if (lk == kAuOtEvDisconnect) {
                        OTRcvDisconnect(w->ep, NULL);
                        reset_worker(s, w, true);
                    } else if (lk == kAuOtEvOrdRel) {
                        OTRcvOrderlyDisconnect(w->ep);
                        reset_worker(s, w, true);
                    }
                }
            }
        }
    }
}
