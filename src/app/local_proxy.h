/* In-process Open Transport loopback HTTP-to-HTTPS proxy for QuickTime 6.
 *
 * Listens on 127.0.0.1:<port> so QuickTime 6's built-in URLDataHandler can
 * stream YouTube HTTPS (TLS 1.3) tracks continuously with a 1 MB RAM
 * read-ahead cache — zero hard drive writes, zero full-video download. */
#ifndef MAC9TUBE_LOCAL_PROXY_H
#define MAC9TUBE_LOCAL_PROXY_H

#include "net/net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ProxyHttpReq {
    bool ok;
    bool is_head;
    uint32_t session_id;
    int route_idx; /* 0 = v.mp4 (video or muxed), 1 = a.m4a (audio), -1 = unknown */
    bool has_range;
    uint64_t range_start;
    uint64_t range_end; /* UINT64_MAX if open-ended ("bytes=N-") */
} ProxyHttpReq;

bool local_proxy_parse_req(const char *raw, size_t len, ProxyHttpReq *out);
uint64_t local_proxy_parse_content_range(const char *hdr);
size_t local_proxy_format_resp(char *out, size_t cap, bool partial, const char *mime, uint64_t start, uint64_t end,
                               uint64_t total, bool has_total);

#ifdef MAC9TUBE_MACOS9
#include "platform/macos9/net_ot.h"
#include <Multiverse.h>

typedef struct LocalProxy LocalProxy;

LocalProxy *local_proxy_new(AuOtNet *ot, AuNet *net);
void local_proxy_free(LocalProxy *p);

void local_proxy_idle(LocalProxy *p);
bool local_proxy_busy(const LocalProxy *p);
bool local_proxy_needs_net(const LocalProxy *p);
size_t local_proxy_cached_bytes(const LocalProxy *p, int route_idx);
bool local_proxy_ready(const LocalProxy *p);
uint16_t local_proxy_port(const LocalProxy *p);

uint32_t local_proxy_begin_session(LocalProxy *p);
void local_proxy_set_stream(LocalProxy *p, int route_idx, const char *https_url, const char *user_agent,
                            const char *mime, uint64_t total_len);
void local_proxy_clear(LocalProxy *p);
bool local_proxy_route_url(const LocalProxy *p, int route_idx, char *out, size_t cap);
#endif

#endif
