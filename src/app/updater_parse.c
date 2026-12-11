/* Portable GitHub Releases JSON + semver + redirect tag parser for Mac9Tube. */
#include "updater.h"

#include "core/core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void parse_semver(const char *s, int *maj, int *min, int *pat)
{
    *maj = *min = *pat = 0;
    if (!s)
        return;
    if (*s == 'v' || *s == 'V')
        s++;
    sscanf(s, "%d.%d.%d", maj, min, pat);
}

int updater_compare_ver(const char *a, const char *b)
{
    int a1, a2, a3, b1, b2, b3;
    parse_semver(a, &a1, &a2, &a3);
    parse_semver(b, &b1, &b2, &b3);
    if (a1 != b1)
        return a1 - b1;
    if (a2 != b2)
        return a2 - b2;
    return a3 - b3;
}

static bool is_https(const char *u) { return u && strlen(u) >= 8 && au_ieq(u, 8, "https://", 8); }

static size_t skip_ws(const char *s, size_t p, size_t end)
{
    while (p < end && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n'))
        p++;
    return p;
}

static size_t read_str(const char *s, size_t p, size_t end, char *dst, size_t cap, bool nl_to_cr)
{
    if (p >= end || s[p] != '"')
        return 0;
    p++;
    size_t w = 0;
    while (p < end) {
        char c = s[p++];
        if (c == '"') {
            if (dst && cap > 0)
                dst[w] = 0;
            return p;
        }
        if (c == '\\' && p < end) {
            char e = s[p++];
            char out = e;
            if (e == 'n')
                out = nl_to_cr ? '\r' : '\n';
            else if (e == 'r')
                continue;
            else if (e == 't')
                out = ' ';
            else if (e == 'u' && p + 4 <= end) {
                p += 4;
                out = ' ';
            }
            if (dst && w + 1 < cap)
                dst[w++] = out;
        } else {
            if (c == '\n' && nl_to_cr)
                c = '\r';
            else if (c == '\r' && nl_to_cr)
                continue;
            if (dst && w + 1 < cap)
                dst[w++] = c;
        }
    }
    return 0;
}

static size_t skip_val(const char *s, size_t p, size_t end)
{
    p = skip_ws(s, p, end);
    if (p >= end)
        return 0;
    if (s[p] == '"')
        return read_str(s, p, end, NULL, 0, false);
    if (s[p] == '{' || s[p] == '[') {
        int depth = 0;
        while (p < end) {
            if (s[p] == '"') {
                p = read_str(s, p, end, NULL, 0, false);
                if (!p)
                    return 0;
                continue;
            }
            if (s[p] == '{' || s[p] == '[')
                depth++;
            else if (s[p] == '}' || s[p] == ']') {
                depth--;
                p++;
                if (depth == 0)
                    return p;
                continue;
            }
            p++;
        }
        return 0;
    }
    while (p < end && s[p] != ',' && s[p] != '}' && s[p] != ']' && s[p] != ' ' && s[p] != '\t' && s[p] != '\r' &&
           s[p] != '\n')
        p++;
    return p;
}

static bool obj_get(const char *s, size_t os, size_t oe, const char *key, size_t *vs, size_t *ve)
{
    size_t p = skip_ws(s, os, oe);
    if (p >= oe || s[p] != '{')
        return false;
    p++;
    size_t kl = strlen(key);
    while (p < oe) {
        p = skip_ws(s, p, oe);
        if (p >= oe || s[p] == '}')
            return false;
        if (s[p] == ',') {
            p++;
            continue;
        }
        if (s[p] != '"')
            return false;
        size_t ks = p + 1;
        size_t ka = read_str(s, p, oe, NULL, 0, false);
        if (!ka)
            return false;
        bool match = ((ka - 1) - ks == kl && memcmp(s + ks, key, kl) == 0);
        p = skip_ws(s, ka, oe);
        if (p >= oe || s[p] != ':')
            return false;
        p = skip_ws(s, p + 1, oe);
        size_t vend = skip_val(s, p, oe);
        if (!vend)
            return false;
        if (match) {
            *vs = p;
            *ve = vend;
            return true;
        }
        p = vend;
    }
    return false;
}

static bool ends_with_ci(const char *s, const char *sfx)
{
    size_t sl = strlen(s), xl = strlen(sfx);
    return sl >= xl && au_ieq(s + sl - xl, xl, sfx, xl);
}

bool updater_parse_github_release(const char *json, size_t len, UpRelease *out)
{
    memset(out, 0, sizeof *out);
    if (!json || len == 0)
        return false;

    size_t vs = 0, ve = 0;
    char tag[48] = {0};
    if (!obj_get(json, 0, len, "tag_name", &vs, &ve) || !read_str(json, vs, ve, tag, sizeof tag, false) || !tag[0])
        return false;

    const char *ver = (tag[0] == 'v' || tag[0] == 'V') ? tag + 1 : tag;
    snprintf(out->version, sizeof out->version, "%s", ver);

    if (obj_get(json, 0, len, "body", &vs, &ve))
        read_str(json, vs, ve, out->notes, sizeof out->notes, true);

    size_t as = 0, ae = 0;
    if (!obj_get(json, 0, len, "assets", &as, &ae))
        return false;

    size_t p = skip_ws(json, as, ae);
    if (p >= ae || json[p] != '[')
        return false;
    p++;
    while (p < ae) {
        p = skip_ws(json, p, ae);
        if (p >= ae || json[p] == ']')
            break;
        if (json[p] == ',') {
            p++;
            continue;
        }
        size_t oe = skip_val(json, p, ae);
        if (!oe)
            break;

        char name[128] = {0};
        char url[512] = {0};
        uint32_t sz = 0;
        if (obj_get(json, p, oe, "name", &vs, &ve))
            read_str(json, vs, ve, name, sizeof name, false);
        if (obj_get(json, p, oe, "browser_download_url", &vs, &ve))
            read_str(json, vs, ve, url, sizeof url, false);
        if (obj_get(json, p, oe, "size", &vs, &ve)) {
            char nb[32];
            size_t nl = ve - vs;
            if (nl >= sizeof nb)
                nl = sizeof(nb) - 1;
            memcpy(nb, json + vs, nl);
            nb[nl] = 0;
            sz = (uint32_t)strtoul(nb, NULL, 10);
        }

        if (name[0] && ends_with_ci(name, ".app.bin") && is_https(url)) {
            snprintf(out->url, sizeof out->url, "%s", url);
            out->size = sz;
            out->ok = true;
            return true;
        }
        p = oe;
    }
    return false;
}

int updater_parse_github_releases(const char *json, size_t len, UpRelease *out, int max_out)
{
    if (!json || len == 0 || !out || max_out <= 0)
        return 0;
    size_t p = skip_ws(json, 0, len);
    if (p >= len || json[p] != '[')
        return 0;
    p++;
    int count = 0;
    while (p < len && count < max_out) {
        p = skip_ws(json, p, len);
        if (p >= len || json[p] == ']')
            break;
        if (json[p] == ',') {
            p++;
            continue;
        }
        size_t oe = skip_val(json, p, len);
        if (!oe)
            break;
        UpRelease rel;
        if (updater_parse_github_release(json + p, oe - p, &rel))
            out[count++] = rel;
        p = oe;
    }
    return count;
}

bool updater_parse_redirect_tag_for(const char *final_url, const char *repo, const char *asset_prefix, UpRelease *out)
{
    memset(out, 0, sizeof *out);
    if (!final_url || !is_https(final_url) || !repo || !repo[0] || !asset_prefix || !asset_prefix[0])
        return false;
    const char *m = strstr(final_url, "/releases/tag/");
    if (!m)
        return false;
    const char *tag = m + 14;
    if (!tag[0])
        return false;
    char tbuf[48];
    size_t tl = 0;
    while (tag[tl] && tag[tl] != '?' && tag[tl] != '#' && tag[tl] != '/' && tl + 1 < sizeof tbuf) {
        tbuf[tl] = tag[tl];
        tl++;
    }
    tbuf[tl] = 0;
    if (tl == 0)
        return false;
    const char *ver = (tbuf[0] == 'v' || tbuf[0] == 'V') ? tbuf + 1 : tbuf;
    snprintf(out->version, sizeof out->version, "%s", ver);
    snprintf(out->url, sizeof out->url, "https://github.com/%s/releases/download/%s/%s-%s.app.bin", repo, tbuf,
             asset_prefix, ver);
    snprintf(out->notes, sizeof out->notes, "GitHub Release %s", tbuf);
    out->ok = true;
    return true;
}

bool updater_parse_redirect_tag(const char *final_url, UpRelease *out)
{
    return updater_parse_redirect_tag_for(final_url, MAC9TUBE_GITHUB_REPO, "Mac9Tube", out);
}
