/* In-process Open Transport loopback HTTP-to-HTTPS / RAM proxy for QuickTime 6.
 *
 * Listens on 127.0.0.1:<port> so QuickTime 6's built-in URLDataHandler can
 * stream YouTube HTTPS (TLS 1.3) tracks on demand via HTTP Range requests,
 * or play full RAM-buffered tracks from TempNewHandle — with ZERO hard drive
 * writes. */
#ifndef MAC9TUBE_LOCAL_PROXY_H
#define MAC9TUBE_LOCAL_PROXY_H

#include "net/net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Portable HTTP request / Range parser (unit-tested on host) ---- */

typedef struct ProxyHttpReq {
    bool ok;
    bool is_head;
    uint32_t session_id;
    int route_idx; /* 0 = v.mp4 (video or muxed), 1 = a.m4a (audio), -1 = unknown */
    bool has_range;
    uint64_t range_start;
    uint64_t range_end; /* UINT64_MAX if open-ended ("bytes=N-") */
} ProxyHttpReq;

/* Parses an HTTP/1.x request header block (up to \r\n\r\n). */
bool local_proxy_parse_req(const char *raw, size_t len, ProxyHttpReq *out);

/* Extracts total length from "Content-Range: bytes S-E/TOTAL". Returns 0 if absent/unknown. */
uint64_t local_proxy_parse_content_range(const char *hdr);

/* Formats a 200 OK or 206 Partial Content response header for the proxy. */
size_t local_proxy_format_resp(char *out, size_t cap, bool partial, const char *mime, uint64_t start, uint64_t end,
                               uint64_t total, bool has_total);

#ifdef MAC9TUBE_MACOS9
#include "platform/macos9/net_ot.h"
#include <Multiverse.h>

typedef struct LocalProxy LocalProxy;

LocalProxy *local_proxy_new(AuOtNet *ot, AuNet *net);
void local_proxy_free(LocalProxy *p);

/* Drives listener accept, worker recv/send, and upstream HTTPS chunks. */
void local_proxy_idle(LocalProxy *p);
bool local_proxy_busy(const LocalProxy *p);
bool local_proxy_ready(const LocalProxy *p);
uint16_t local_proxy_port(const LocalProxy *p);

/* Starts a new playback session (invalidates all previous session URLs and
 * cancels any active upstream transfers). Returns the new session ID. */
uint32_t local_proxy_begin_session(LocalProxy *p);

/* Registers a live HTTPS stream route (route_idx 0 = v.mp4, 1 = a.m4a). */
void local_proxy_set_stream(LocalProxy *p, int route_idx, const char *https_url, const char *user_agent,
                            const char *mime, uint64_t total_len);

/* Registers a RAM-buffered route (Handle owned by caller, valid until
 * local_proxy_begin_session or local_proxy_clear). */
void local_proxy_set_ram(LocalProxy *p, int route_idx, Handle ram_hdl, uint64_t ram_len, const char *mime);

/* Clears all routes and cancels active proxy transfers. */
void local_proxy_clear(LocalProxy *p);

/* Formats "http://127.0.0.1:<port>/<sid>/<v.mp4|a.m4a>" into out. */
bool local_proxy_route_url(const LocalProxy *p, int route_idx, char *out, size_t cap);
#endif

#endif
