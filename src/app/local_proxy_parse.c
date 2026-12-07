/* Portable HTTP/1.1 request, Range, and Content-Range parser for LocalProxy. */
#include "local_proxy.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse_u64(const char *s, const char **endp, uint64_t *out)
{
    if (!s || !isdigit((unsigned char)*s))
        return false;
    uint64_t v = 0;
    while (isdigit((unsigned char)*s)) {
        uint64_t d = (uint64_t)(*s - '0');
        if (v > (UINT64_MAX - d) / 10u)
            return false;
        v = v * 10u + d;
        s++;
    }
    if (endp)
        *endp = s;
    *out = v;
    return true;
}

static bool ci_prefix(const char *s, size_t slen, const char *lit)
{
    size_t n = strlen(lit);
    if (slen < n)
        return false;
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i]))
            return false;
    }
    return true;
}

bool local_proxy_parse_req(const char *raw, size_t len, ProxyHttpReq *out)
{
    if (!raw || len < 14 || !out)
        return false;
    memset(out, 0, sizeof *out);
    out->route_idx = -1;
    out->range_end = UINT64_MAX;

    const char *end = raw + len;
    const char *eol = strstr(raw, "\r\n");
    if (!eol || eol > end)
        return false;

    const char *p = raw;
    if ((size_t)(eol - p) >= 4 && memcmp(p, "GET ", 4) == 0) {
        out->is_head = false;
        p += 4;
    } else if ((size_t)(eol - p) >= 5 && memcmp(p, "HEAD ", 5) == 0) {
        out->is_head = true;
        p += 5;
    } else {
        return false;
    }

    const char *sp = memchr(p, ' ', (size_t)(eol - p));
    if (!sp || sp == p || *p != '/')
        return false;

    /* Expected path: /<session_id>/v.mp4 or /<session_id>/a.m4a */
    const char *path = p + 1;
    uint64_t sid = 0;
    const char *after_sid = NULL;
    if (parse_u64(path, &after_sid, &sid) && after_sid < sp && *after_sid == '/') {
        out->session_id = (uint32_t)sid;
        const char *name = after_sid + 1;
        size_t nlen = (size_t)(sp - name);
        if (nlen == 5 && memcmp(name, "v.mp4", 5) == 0)
            out->route_idx = 0;
        else if (nlen == 5 && memcmp(name, "a.m4a", 5) == 0)
            out->route_idx = 1;
    }

    /* Scan headers for Range: bytes=START-END or bytes=START- */
    const char *line = eol + 2;
    while (line < end) {
        const char *next = strstr(line, "\r\n");
        if (!next || next > end)
            break;
        size_t llen = (size_t)(next - line);
        if (llen == 0)
            break;
        if (ci_prefix(line, llen, "range:")) {
            const char *v = line + 6;
            while (v < next && (*v == ' ' || *v == '\t'))
                v++;
            if (ci_prefix(v, (size_t)(next - v), "bytes=")) {
                v += 6;
                uint64_t rs = 0;
                const char *dash = NULL;
                if (parse_u64(v, &dash, &rs) && dash < next && *dash == '-') {
                    out->has_range = true;
                    out->range_start = rs;
                    const char *after_dash = dash + 1;
                    uint64_t re = 0;
                    const char *after_re = NULL;
                    if (after_dash < next && parse_u64(after_dash, &after_re, &re) && re >= rs)
                        out->range_end = re;
                    else
                        out->range_end = UINT64_MAX;
                }
            }
        }
        line = next + 2;
    }

    out->ok = true;
    return true;
}

uint64_t local_proxy_parse_content_range(const char *hdr)
{
    if (!hdr)
        return 0;
    const char *slash = strchr(hdr, '/');
    if (!slash)
        return 0;
    uint64_t total = 0;
    if (!parse_u64(slash + 1, NULL, &total))
        return 0;
    return total;
}

size_t local_proxy_format_resp(char *out, size_t cap, bool partial, const char *mime, uint64_t start, uint64_t end,
                               uint64_t total, bool has_total)
{
    if (!out || cap == 0)
        return 0;
    const char *ct = (mime && mime[0]) ? mime : "video/mp4";
    int n = 0;
    if (partial) {
        unsigned long cl = (end >= start) ? (unsigned long)(end - start + 1u) : 0u;
        if (has_total) {
            n = snprintf(out, cap,
                         "HTTP/1.1 206 Partial Content\r\n"
                         "Content-Type: %s\r\n"
                         "Accept-Ranges: bytes\r\n"
                         "Content-Range: bytes %lu-%lu/%lu\r\n"
                         "Content-Length: %lu\r\n"
                         "Connection: close\r\n\r\n",
                         ct, (unsigned long)start, (unsigned long)end, (unsigned long)total, cl);
        } else {
            n = snprintf(out, cap,
                         "HTTP/1.1 206 Partial Content\r\n"
                         "Content-Type: %s\r\n"
                         "Accept-Ranges: bytes\r\n"
                         "Content-Range: bytes %lu-%lu/*\r\n"
                         "Content-Length: %lu\r\n"
                         "Connection: close\r\n\r\n",
                         ct, (unsigned long)start, (unsigned long)end, cl);
        }
    } else if (has_total) {
        n = snprintf(out, cap,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: %s\r\n"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Length: %lu\r\n"
                     "Connection: close\r\n\r\n",
                     ct, (unsigned long)total);
    } else {
        n = snprintf(out, cap,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: %s\r\n"
                     "Accept-Ranges: bytes\r\n"
                     "Connection: close\r\n\r\n",
                     ct);
    }
    if (n < 0)
        return 0;
    if ((size_t)n >= cap)
        return cap - 1;
    return (size_t)n;
}
