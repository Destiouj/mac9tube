/* Native YouTube Innertube search + IOS direct M4A/MP4 extractor. */
#include "yt_innertube.h"
#include "debug_log.h"

#include "core/core.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define YT_MAX_RESP_BYTES (2u * 1024u * 1024u)

/* ---- Video ID extraction ---- */

static bool is_vid_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

static bool take_vid_11(const char *p, char out_id[16])
{
    for (int i = 0; i < 11; i++) {
        if (!is_vid_char(p[i]))
            return false;
    }
    if (is_vid_char(p[11]))
        return false;
    memcpy(out_id, p, 11);
    out_id[11] = 0;
    return true;
}

bool yt_extract_video_id(const char *input, char out_id[16])
{
    if (!input || !out_id)
        return false;
    while (*input == ' ' || *input == '\t' || *input == '\r' || *input == '\n')
        input++;
    size_t len = strlen(input);
    while (len > 0 && (input[len - 1] == ' ' || input[len - 1] == '\t' || input[len - 1] == '\r' ||
                       input[len - 1] == '\n'))
        len--;
    if (len == 11) {
        char tmp[12];
        memcpy(tmp, input, 11);
        tmp[11] = 0;
        if (take_vid_11(tmp, out_id))
            return true;
    }

    static const char *const kMarkers[] = {
        "v=", "youtu.be/", "/shorts/", "/embed/", "/live/", "/v/",
    };
    for (size_t i = 0; i < sizeof(kMarkers) / sizeof(kMarkers[0]); i++) {
        const char *m = kMarkers[i];
        size_t ml = strlen(m);
        const char *p = input;
        while ((p = strstr(p, m)) != NULL) {
            if (i == 0 && p > input && p[-1] != '?' && p[-1] != '&') {
                p += ml;
                continue;
            }
            if (take_vid_11(p + ml, out_id))
                return true;
            p += ml;
        }
    }
    return false;
}

bool yt_extract_playlist_id(const char *input, char out_list[64])
{
    if (!input || !out_list)
        return false;
    while (*input == ' ' || *input == '\t' || *input == '\r' || *input == '\n')
        input++;
    const char *p = strstr(input, "list=");
    if (p && (p == input || p[-1] == '?' || p[-1] == '&')) {
        p += 5;
    } else if (strncmp(input, "PL", 2) == 0 || strncmp(input, "OLAK", 4) == 0 || strncmp(input, "UU", 2) == 0 ||
               strncmp(input, "RD", 2) == 0) {
        p = input;
    } else {
        return false;
    }
    size_t n = 0;
    while (p[n] && is_vid_char(p[n]) && n + 1 < 64)
        n++;
    if (n < 10)
        return false;
    memcpy(out_list, p, n);
    out_list[n] = 0;
    return true;
}

void yt_media_info_free(YtMediaInfo *info)
{
    if (!info)
        return;
    au_free(info->audio_url);
    au_free(info->low_audio_url);
    au_free(info->opus_url);
    au_free(info->video_url);
    for (int i = 0; i < info->video_fmt_count && i < YT_MAX_VID_FORMATS; i++)
        au_free(info->video_fmts[i].url);
    memset(info, 0, sizeof *info);
}

const YtVideoFmt *yt_media_pick_video(const YtMediaInfo *info, int target_height)
{
    if (!info || info->video_fmt_count <= 0)
        return NULL;
    if (target_height <= 0)
        target_height = 240;

    /* 1. Exact match (prefer muxed if equal height). */
    const YtVideoFmt *exact = NULL;
    for (int i = 0; i < info->video_fmt_count; i++) {
        const YtVideoFmt *f = &info->video_fmts[i];
        if (f->height == target_height && (!exact || f->is_muxed))
            exact = f;
    }
    if (exact)
        return exact;

    /* 2. Highest resolution <= target_height. */
    const YtVideoFmt *below = NULL;
    for (int i = 0; i < info->video_fmt_count; i++) {
        const YtVideoFmt *f = &info->video_fmts[i];
        if (f->height > 0 && f->height <= target_height) {
            if (!below || f->height > below->height)
                below = f;
        }
    }
    if (below)
        return below;

    /* 3. Lowest resolution > target_height. */
    const YtVideoFmt *above = &info->video_fmts[0];
    for (int i = 1; i < info->video_fmt_count; i++) {
        const YtVideoFmt *f = &info->video_fmts[i];
        if (f->height > 0 && (above->height <= 0 || f->height < above->height))
            above = f;
    }
    return above;
}

/* ---- Compact JSON scanner helpers ---- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static size_t skip_ws(const char *s, size_t pos, size_t end)
{
    while (pos < end && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n'))
        pos++;
    return pos;
}

/* Reads a JSON string starting at opening '"' at s[pos]. Returns position just
 * after closing '"' (or 0 on error). Appends decoded UTF-8/ASCII bytes into out. */
static size_t read_json_str_buf(const char *s, size_t pos, size_t end, AuBuf *out)
{
    if (pos >= end || s[pos] != '"')
        return 0;
    pos++;
    while (pos < end) {
        char c = s[pos++];
        if (c == '"')
            return pos;
        if (c == '\\' && pos < end) {
            char e = s[pos++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                if (out)
                    au_buf_putc(out, e);
                break;
            case 'b':
                if (out)
                    au_buf_putc(out, '\b');
                break;
            case 'f':
                if (out)
                    au_buf_putc(out, '\f');
                break;
            case 'n':
                if (out)
                    au_buf_putc(out, '\n');
                break;
            case 'r':
                if (out)
                    au_buf_putc(out, '\r');
                break;
            case 't':
                if (out)
                    au_buf_putc(out, '\t');
                break;
            case 'u':
                if (pos + 4 <= end) {
                    int h0 = hex_val(s[pos]), h1 = hex_val(s[pos + 1]), h2 = hex_val(s[pos + 2]),
                        h3 = hex_val(s[pos + 3]);
                    if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                        uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                        pos += 4;
                        if (out) {
                            if (cp < 0x80u) {
                                au_buf_putc(out, (char)cp);
                            } else if (cp < 0x800u) {
                                au_buf_putc(out, (char)(0xC0u | (cp >> 6)));
                                au_buf_putc(out, (char)(0x80u | (cp & 0x3Fu)));
                            } else {
                                au_buf_putc(out, (char)(0xE0u | (cp >> 12)));
                                au_buf_putc(out, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
                                au_buf_putc(out, (char)(0x80u | (cp & 0x3Fu)));
                            }
                        }
                    }
                }
                break;
            default:
                if (out)
                    au_buf_putc(out, e);
                break;
            }
        } else if (out) {
            au_buf_putc(out, c);
        }
    }
    return 0;
}

static size_t read_json_str_copy(const char *s, size_t pos, size_t end, char *dst, size_t cap)
{
    AuBuf b;
    au_buf_init(&b);
    size_t next = read_json_str_buf(s, pos, end, &b);
    if (next && dst && cap > 0) {
        size_t n = b.len < cap - 1 ? b.len : cap - 1;
        if (n > 0)
            memcpy(dst, b.data, n);
        dst[n] = 0;
    }
    au_buf_free(&b);
    return next;
}

/* Skips one JSON value starting at s[pos]. Returns position just past value, or 0 on error. */
static size_t skip_json_val(const char *s, size_t pos, size_t end)
{
    pos = skip_ws(s, pos, end);
    if (pos >= end)
        return 0;
    char c = s[pos];
    if (c == '"')
        return read_json_str_buf(s, pos, end, NULL);
    if (c == '{' || c == '[') {
        int depth = 0;
        while (pos < end) {
            char ch = s[pos];
            if (ch == '"') {
                pos = read_json_str_buf(s, pos, end, NULL);
                if (!pos)
                    return 0;
                continue;
            }
            if (ch == '{' || ch == '[')
                depth++;
            else if (ch == '}' || ch == ']') {
                depth--;
                pos++;
                if (depth == 0)
                    return pos;
                continue;
            }
            pos++;
        }
        return 0;
    }
    /* number, true, false, null */
    while (pos < end && s[pos] != ',' && s[pos] != '}' && s[pos] != ']' && s[pos] != ' ' && s[pos] != '\t' &&
           s[pos] != '\r' && s[pos] != '\n')
        pos++;
    return pos;
}

/* Finds direct top-level key inside JSON object [obj_start, obj_end).
 * Writes [val_start, val_end) of the value and returns true if found. */
static bool json_obj_get(const char *s, size_t obj_start, size_t obj_end, const char *key, size_t *val_start,
                         size_t *val_end)
{
    size_t pos = skip_ws(s, obj_start, obj_end);
    if (pos >= obj_end || s[pos] != '{')
        return false;
    pos++;
    size_t klen = strlen(key);
    while (pos < obj_end) {
        pos = skip_ws(s, pos, obj_end);
        if (pos >= obj_end || s[pos] == '}')
            return false;
        if (s[pos] == ',') {
            pos++;
            continue;
        }
        if (s[pos] != '"')
            return false;
        size_t ks = pos + 1;
        size_t ke_after = read_json_str_buf(s, pos, obj_end, NULL);
        if (!ke_after)
            return false;
        size_t ke = ke_after - 1;
        bool match = (ke - ks == klen && memcmp(s + ks, key, klen) == 0);
        pos = skip_ws(s, ke_after, obj_end);
        if (pos >= obj_end || s[pos] != ':')
            return false;
        pos = skip_ws(s, pos + 1, obj_end);
        size_t vend = skip_json_val(s, pos, obj_end);
        if (!vend)
            return false;
        if (match) {
            *val_start = pos;
            *val_end = vend;
            return true;
        }
        pos = vend;
    }
    return false;
}

/* Extracts text from a YouTube text object: either {"simpleText":"..."} or {"runs":[{"text":"..."}]} */
static bool yt_extract_text_obj(const char *s, size_t start, size_t end, char *dst, size_t cap)
{
    size_t vs = 0, ve = 0;
    if (json_obj_get(s, start, end, "simpleText", &vs, &ve))
        return read_json_str_copy(s, vs, ve, dst, cap) != 0;
    if (json_obj_get(s, start, end, "runs", &vs, &ve)) {
        size_t p = skip_ws(s, vs, ve);
        if (p < ve && s[p] == '[') {
            p = skip_ws(s, p + 1, ve);
            size_t elem_end = skip_json_val(s, p, ve);
            if (elem_end) {
                size_t ts = 0, te = 0;
                if (json_obj_get(s, p, elem_end, "text", &ts, &te))
                    return read_json_str_copy(s, ts, te, dst, cap) != 0;
            }
        }
    }
    return false;
}

static uint64_t parse_u64_val(const char *s, size_t vs, size_t ve)
{
    char tmp[32];
    if (vs < ve && s[vs] == '"') {
        if (!read_json_str_copy(s, vs, ve, tmp, sizeof tmp))
            return 0;
    } else {
        size_t n = ve - vs;
        if (n >= sizeof tmp)
            n = sizeof(tmp) - 1;
        memcpy(tmp, s + vs, n);
        tmp[n] = 0;
    }
    return (uint64_t)strtoull(tmp, NULL, 10);
}

/* ---- JSON parsers for Search and Player ---- */

static bool has_dup_playlist(const YtSearchResult *out, const char *pid)
{
    for (int i = 0; i < out->count; i++) {
        if (out->items[i].is_playlist && strcmp(out->items[i].playlist_id, pid) == 0)
            return true;
    }
    return false;
}

static bool looks_like_playlist_id(const char *s)
{
    if (!s)
        return false;
    size_t n = strlen(s);
    if (n < 10)
        return false;
    return strncmp(s, "PL", 2) == 0 || strncmp(s, "OLAK", 4) == 0 || strncmp(s, "UU", 2) == 0 ||
           strncmp(s, "RD", 2) == 0 || strncmp(s, "FL", 2) == 0 || strncmp(s, "LL", 2) == 0;
}

static void extract_thumb_vid_from_slice(const char *s, size_t start, size_t end, char out_vid[16])
{
    static const char *const kMarkers[2] = {"ytimg.com/vi/", "ytimg.com/vi_webp/"};
    for (int m = 0; m < 2; m++) {
        size_t ml = strlen(kMarkers[m]);
        for (size_t i = start; i + ml + 11 <= end; i++) {
            if (s[i] == 'y' && memcmp(s + i, kMarkers[m], ml) == 0) {
                const char *cand = s + i + ml;
                bool ok = true;
                for (size_t k = 0; k < 11; k++) {
                    unsigned char c = (unsigned char)cand[k];
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                          c == '_')) {
                        ok = false;
                        break;
                    }
                }
                if (ok && (i + ml + 11 == end || cand[11] == '/' || cand[11] == '\\' || cand[11] == '"')) {
                    memcpy(out_vid, cand, 11);
                    out_vid[11] = 0;
                    return;
                }
            }
        }
    }
}

void yt_parse_search_json(const char *json, size_t len, YtSearchResult *out)
{
    memset(out, 0, sizeof *out);
    if (!json || len == 0) {
        snprintf(out->error, sizeof out->error, "Empty YouTube search response");
        return;
    }

    const char *n_vid = "\"videoRenderer\"";
    const char *n_pl = "\"playlistRenderer\"";
    const char *n_lk = "\"lockupViewModel\"";
    size_t l_vid = strlen(n_vid);
    size_t l_pl = strlen(n_pl);
    size_t l_lk = strlen(n_lk);
    size_t pos = 0;

    while (pos < len && out->count < YT_MAX_RESULTS) {
        int kind = 0; /* 1=videoRenderer, 2=playlistRenderer, 3=lockupViewModel */
        size_t hit_pos = len;
        size_t hit_len = 0;

        for (size_t i = pos; i < len; i++) {
            if (json[i] != '"')
                continue;
            if (i + l_vid <= len && memcmp(json + i, n_vid, l_vid) == 0) {
                kind = 1;
                hit_pos = i;
                hit_len = l_vid;
                break;
            }
            if (i + l_pl <= len && memcmp(json + i, n_pl, l_pl) == 0) {
                kind = 2;
                hit_pos = i;
                hit_len = l_pl;
                break;
            }
            if (i + l_lk <= len && memcmp(json + i, n_lk, l_lk) == 0) {
                kind = 3;
                hit_pos = i;
                hit_len = l_lk;
                break;
            }
        }
        if (kind == 0)
            break;

        size_t p = skip_ws(json, hit_pos + hit_len, len);
        if (p >= len || json[p] != ':') {
            pos = p;
            continue;
        }
        p = skip_ws(json, p + 1, len);
        size_t obj_end = skip_json_val(json, p, len);
        if (!obj_end)
            break;
        pos = obj_end;

        size_t vs = 0, ve = 0;
        if (kind == 1) {
            char vid[16] = {0};
            if (!json_obj_get(json, p, obj_end, "videoId", &vs, &ve) ||
                !read_json_str_copy(json, vs, ve, vid, sizeof vid) || strlen(vid) != 11)
                continue;

            bool dup = false;
            for (int i = 0; i < out->count; i++) {
                if (!out->items[i].is_playlist && strcmp(out->items[i].video_id, vid) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;

            YtSearchItem *it = &out->items[out->count];
            memset(it, 0, sizeof *it);
            snprintf(it->video_id, sizeof it->video_id, "%s", vid);

            if (json_obj_get(json, p, obj_end, "title", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->title, sizeof it->title);
            if (!it->title[0])
                snprintf(it->title, sizeof it->title, "%s", vid);

            if (json_obj_get(json, p, obj_end, "ownerText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->author, sizeof it->author);
            else if (json_obj_get(json, p, obj_end, "longBylineText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->author, sizeof it->author);

            if (json_obj_get(json, p, obj_end, "lengthText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->duration, sizeof it->duration);
            else
                snprintf(it->duration, sizeof it->duration, "LIVE");

            out->count++;
        } else if (kind == 2) {
            char pid[64] = {0};
            if (!json_obj_get(json, p, obj_end, "playlistId", &vs, &ve) ||
                !read_json_str_copy(json, vs, ve, pid, sizeof pid) || !looks_like_playlist_id(pid) ||
                has_dup_playlist(out, pid))
                continue;

            YtSearchItem *it = &out->items[out->count];
            memset(it, 0, sizeof *it);
            it->is_playlist = true;
            snprintf(it->playlist_id, sizeof it->playlist_id, "%s", pid);
            extract_thumb_vid_from_slice(json, p, obj_end, it->video_id);

            if (json_obj_get(json, p, obj_end, "title", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->title, sizeof it->title);
            if (!it->title[0])
                snprintf(it->title, sizeof it->title, "%s", pid);

            if (json_obj_get(json, p, obj_end, "longBylineText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->author, sizeof it->author);
            else if (json_obj_get(json, p, obj_end, "shortBylineText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->author, sizeof it->author);

            char vcnt[16] = {0};
            if (json_obj_get(json, p, obj_end, "videoCount", &vs, &ve) &&
                read_json_str_copy(json, vs, ve, vcnt, sizeof vcnt) && vcnt[0])
                snprintf(it->duration, sizeof it->duration, "%s vid", vcnt);
            else
                snprintf(it->duration, sizeof it->duration, "LIST");

            out->count++;
        } else if (kind == 3) {
            /* 2026 YouTube WEB search playlists use lockupViewModel */
            char ctype[48] = {0};
            if (json_obj_get(json, p, obj_end, "contentType", &vs, &ve))
                read_json_str_copy(json, vs, ve, ctype, sizeof ctype);
            bool is_pl_type = (strcmp(ctype, "LOCKUP_CONTENT_TYPE_PLAYLIST") == 0 ||
                               strcmp(ctype, "LOCKUP_CONTENT_TYPE_ALBUM") == 0);
            char pid[64] = {0};
            if (!json_obj_get(json, p, obj_end, "contentId", &vs, &ve) ||
                !read_json_str_copy(json, vs, ve, pid, sizeof pid))
                continue;
            if (!is_pl_type && !looks_like_playlist_id(pid))
                continue;
            if (!looks_like_playlist_id(pid) || has_dup_playlist(out, pid))
                continue;

            YtSearchItem *it = &out->items[out->count];
            memset(it, 0, sizeof *it);
            it->is_playlist = true;
            snprintf(it->playlist_id, sizeof it->playlist_id, "%s", pid);
            extract_thumb_vid_from_slice(json, p, obj_end, it->video_id);

            size_t ms = 0, me = 0;
            if (json_obj_get(json, p, obj_end, "metadata", &ms, &me)) {
                size_t ls = 0, le = 0;
                if (json_obj_get(json, ms, me, "lockupMetadataViewModel", &ls, &le)) {
                    size_t ts = 0, te = 0;
                    if (json_obj_get(json, ls, le, "title", &ts, &te)) {
                        size_t cs = 0, ce = 0;
                        if (json_obj_get(json, ts, te, "content", &cs, &ce))
                            read_json_str_copy(json, cs, ce, it->title, sizeof it->title);
                    }
                    size_t m2s = 0, m2e = 0;
                    if (json_obj_get(json, ls, le, "metadata", &m2s, &m2e)) {
                        size_t cms = 0, cme = 0;
                        if (json_obj_get(json, m2s, m2e, "contentMetadataViewModel", &cms, &cme)) {
                            size_t rs = 0, re = 0;
                            if (json_obj_get(json, cms, cme, "metadataRows", &rs, &re)) {
                                size_t rp = skip_ws(json, rs, re);
                                if (rp < re && json[rp] == '[') {
                                    rp = skip_ws(json, rp + 1, re);
                                    size_t row_end = skip_json_val(json, rp, re);
                                    size_t ps = 0, pe = 0;
                                    if (row_end && json_obj_get(json, rp, row_end, "metadataParts", &ps, &pe)) {
                                        size_t pp = skip_ws(json, ps, pe);
                                        if (pp < pe && json[pp] == '[') {
                                            pp = skip_ws(json, pp + 1, pe);
                                            size_t part_end = skip_json_val(json, pp, pe);
                                            size_t txs = 0, txe = 0, cs = 0, ce = 0;
                                            if (part_end && json_obj_get(json, pp, part_end, "text", &txs, &txe) &&
                                                json_obj_get(json, txs, txe, "content", &cs, &ce)) {
                                                read_json_str_copy(json, cs, ce, it->author, sizeof it->author);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (!it->title[0])
                snprintf(it->title, sizeof it->title, "%s", pid);

            /* Try extracting video count badge (e.g. "24 videos") from contentImage */
            const char *tkey = "\"text\"";
            size_t tkl = strlen(tkey);
            for (size_t i = p; i + tkl < obj_end; i++) {
                if (json[i] == '"' && memcmp(json + i, tkey, tkl) == 0) {
                    size_t q = skip_ws(json, i + tkl, obj_end);
                    if (q < obj_end && json[q] == ':') {
                        q = skip_ws(json, q + 1, obj_end);
                        char cand[32] = {0};
                        if (q < obj_end && json[q] == '"' && read_json_str_copy(json, q, obj_end, cand, sizeof cand) &&
                            cand[0] >= '0' && cand[0] <= '9' && strstr(cand, "video")) {
                            unsigned long cnt = strtoul(cand, NULL, 10);
                            if (cnt > 0) {
                                snprintf(it->duration, sizeof it->duration, "%lu vid", cnt);
                                break;
                            }
                        }
                    }
                }
            }
            if (!it->duration[0])
                snprintf(it->duration, sizeof it->duration, "LIST");

            out->count++;
        }
    }

    if (out->count == 0) {
        snprintf(out->error, sizeof out->error, "No results found");
        return;
    }
    out->ok = true;
}

static bool has_dup_vid(const YtSearchResult *out, const char *vid)
{
    for (int i = 0; i < out->count; i++) {
        if (strcmp(out->items[i].video_id, vid) == 0)
            return true;
    }
    return false;
}

static bool looks_like_duration(const char *s)
{
    if (!s || !s[0])
        return false;
    int colons = 0, digits = 0;
    for (const char *p = s; *p; p++) {
        if (*p == ':')
            colons++;
        else if (*p >= '0' && *p <= '9')
            digits++;
        else
            return false;
    }
    return colons >= 1 && colons <= 2 && digits >= 3;
}

static void extract_continuation_token(const char *json, size_t len, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    const char *needle = "\"continuationCommand\"";
    size_t nlen = strlen(needle);
    size_t pos = 0;
    while (pos + nlen < len) {
        const char *hit = NULL;
        for (size_t i = pos; i + nlen <= len; i++) {
            if (json[i] == '"' && memcmp(json + i, needle, nlen) == 0) {
                hit = json + i;
                break;
            }
        }
        if (!hit)
            break;
        size_t p = skip_ws(json, (size_t)(hit - json) + nlen, len);
        if (p >= len || json[p] != ':') {
            pos = p;
            continue;
        }
        p = skip_ws(json, p + 1, len);
        size_t oend = skip_json_val(json, p, len);
        if (!oend)
            break;
        size_t ts = 0, te = 0;
        if (json_obj_get(json, p, oend, "token", &ts, &te)) {
            char tok[512] = {0};
            if (read_json_str_copy(json, ts, te, tok, sizeof tok) && tok[0]) {
                snprintf(out, cap, "%s", tok);
                break;
            }
        }
        /* Advance only past the opening brace so nested continuationCommand objects are visited */
        pos = p + 1;
    }
}

/* Appends one page of YouTube WEB browse playlist JSON (supports both 2026
 * lockupViewModel and classic playlistVideoRenderer items) into out.
 * Returns the number of newly added items and optionally extracts the next
 * continuationCommand.token into out_cont. */
static int yt_parse_playlist_append(const char *json, size_t len, YtSearchResult *out, char *out_cont,
                                    size_t out_cont_cap)
{
    if (out_cont && out_cont_cap > 0)
        out_cont[0] = 0;
    if (!json || len == 0 || !out)
        return 0;

    int before = out->count;

    /* Pass 1: 2026 WEB lockupViewModel items */
    const char *needle = "\"lockupViewModel\"";
    size_t nlen = strlen(needle);
    size_t pos = 0;
    while (pos + nlen < len && out->count < YT_MAX_RESULTS) {
        const char *hit = NULL;
        for (size_t i = pos; i + nlen <= len; i++) {
            if (json[i] == '"' && memcmp(json + i, needle, nlen) == 0) {
                hit = json + i;
                break;
            }
        }
        if (!hit)
            break;
        size_t p = skip_ws(json, (size_t)(hit - json) + nlen, len);
        if (p >= len || json[p] != ':') {
            pos = p;
            continue;
        }
        p = skip_ws(json, p + 1, len);
        size_t oend = skip_json_val(json, p, len);
        if (!oend)
            break;
        pos = oend;

        size_t vs = 0, ve = 0;
        char ctype[48] = {0};
        if (json_obj_get(json, p, oend, "contentType", &vs, &ve))
            read_json_str_copy(json, vs, ve, ctype, sizeof ctype);
        if (ctype[0] && strcmp(ctype, "LOCKUP_CONTENT_TYPE_VIDEO") != 0)
            continue;

        char vid[16] = {0};
        if (!json_obj_get(json, p, oend, "contentId", &vs, &ve) ||
            !read_json_str_copy(json, vs, ve, vid, sizeof vid) || strlen(vid) != 11 || has_dup_vid(out, vid))
            continue;

        YtSearchItem *it = &out->items[out->count];
        memset(it, 0, sizeof *it);
        snprintf(it->video_id, sizeof it->video_id, "%s", vid);

        /* metadata.lockupMetadataViewModel.title.content + author */
        size_t ms = 0, me = 0;
        if (json_obj_get(json, p, oend, "metadata", &ms, &me)) {
            size_t ls = 0, le = 0;
            if (json_obj_get(json, ms, me, "lockupMetadataViewModel", &ls, &le)) {
                size_t ts = 0, te = 0;
                if (json_obj_get(json, ls, le, "title", &ts, &te)) {
                    size_t cs = 0, ce = 0;
                    if (json_obj_get(json, ts, te, "content", &cs, &ce))
                        read_json_str_copy(json, cs, ce, it->title, sizeof it->title);
                }
                size_t m2s = 0, m2e = 0;
                if (json_obj_get(json, ls, le, "metadata", &m2s, &m2e)) {
                    size_t cms = 0, cme = 0;
                    if (json_obj_get(json, m2s, m2e, "contentMetadataViewModel", &cms, &cme)) {
                        size_t rs = 0, re = 0;
                        if (json_obj_get(json, cms, cme, "metadataRows", &rs, &re)) {
                            size_t rp = skip_ws(json, rs, re);
                            if (rp < re && json[rp] == '[') {
                                rp = skip_ws(json, rp + 1, re);
                                size_t row_end = skip_json_val(json, rp, re);
                                size_t ps = 0, pe = 0;
                                if (row_end && json_obj_get(json, rp, row_end, "metadataParts", &ps, &pe)) {
                                    size_t pp = skip_ws(json, ps, pe);
                                    if (pp < pe && json[pp] == '[') {
                                        pp = skip_ws(json, pp + 1, pe);
                                        size_t part_end = skip_json_val(json, pp, pe);
                                        size_t txs = 0, txe = 0, cs = 0, ce = 0;
                                        if (part_end && json_obj_get(json, pp, part_end, "text", &txs, &txe) &&
                                            json_obj_get(json, txs, txe, "content", &cs, &ce))
                                            read_json_str_copy(json, cs, ce, it->author, sizeof it->author);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!it->title[0])
            snprintf(it->title, sizeof it->title, "%s", vid);

        /* Duration badge inside contentImage ("text":"5:22") */
        size_t is = 0, ie = 0;
        if (json_obj_get(json, p, oend, "contentImage", &is, &ie)) {
            const char *tk = "\"text\"";
            size_t tkl = 6;
            for (size_t i = is; i + tkl < ie; i++) {
                if (json[i] == '"' && memcmp(json + i, tk, tkl) == 0) {
                    size_t q = skip_ws(json, i + tkl, ie);
                    if (q < ie && json[q] == ':') {
                        q = skip_ws(json, q + 1, ie);
                        char dtmp[16] = {0};
                        if (read_json_str_copy(json, q, ie, dtmp, sizeof dtmp) && looks_like_duration(dtmp)) {
                            snprintf(it->duration, sizeof it->duration, "%s", dtmp);
                            break;
                        }
                    }
                }
            }
        }
        out->count++;
    }

    /* Pass 2: Fallback for classic playlistVideoRenderer */
    if (out->count == before) {
        const char *pn = "\"playlistVideoRenderer\"";
        size_t pnl = strlen(pn);
        pos = 0;
        while (pos + pnl < len && out->count < YT_MAX_RESULTS) {
            const char *hit = NULL;
            for (size_t i = pos; i + pnl <= len; i++) {
                if (json[i] == '"' && memcmp(json + i, pn, pnl) == 0) {
                    hit = json + i;
                    break;
                }
            }
            if (!hit)
                break;
            size_t p = skip_ws(json, (size_t)(hit - json) + pnl, len);
            if (p >= len || json[p] != ':') {
                pos = p;
                continue;
            }
            p = skip_ws(json, p + 1, len);
            size_t oend = skip_json_val(json, p, len);
            if (!oend)
                break;
            pos = oend;

            size_t vs = 0, ve = 0;
            char vid[16] = {0};
            if (!json_obj_get(json, p, oend, "videoId", &vs, &ve) ||
                !read_json_str_copy(json, vs, ve, vid, sizeof vid) || strlen(vid) != 11 || has_dup_vid(out, vid))
                continue;

            YtSearchItem *it = &out->items[out->count];
            memset(it, 0, sizeof *it);
            snprintf(it->video_id, sizeof it->video_id, "%s", vid);
            if (json_obj_get(json, p, oend, "title", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->title, sizeof it->title);
            if (!it->title[0])
                snprintf(it->title, sizeof it->title, "%s", vid);
            if (json_obj_get(json, p, oend, "shortBylineText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->author, sizeof it->author);
            if (json_obj_get(json, p, oend, "lengthText", &vs, &ve))
                yt_extract_text_obj(json, vs, ve, it->duration, sizeof it->duration);
            out->count++;
        }
    }

    if (out_cont && out_cont_cap > 0 && out->count > before)
        extract_continuation_token(json, len, out_cont, out_cont_cap);

    return out->count - before;
}

void yt_parse_playlist_json(const char *json, size_t len, YtSearchResult *out)
{
    memset(out, 0, sizeof *out);
    out->is_playlist = true;
    if (!json || len == 0) {
        snprintf(out->error, sizeof out->error, "Empty playlist response");
        return;
    }
    yt_parse_playlist_append(json, len, out, NULL, 0);
    if (out->count == 0) {
        snprintf(out->error, sizeof out->error, "No videos found in playlist");
        return;
    }
    out->ok = true;
}

static int audio_rank(int itag, const char *mime)
{
    if (itag == 140)
        return 100; /* 128k AAC-LC M4A (ideal for QuickTime 6) */
    if (itag == 139)
        return 80; /* 48k HE-AAC M4A */
    if (mime && strstr(mime, "audio/mp4"))
        return 60;
    return 0;
}

static int opus_rank(int itag, const char *mime)
{
    if (!mime || !strstr(mime, "audio/webm") || !strstr(mime, "opus"))
        return 0;
    if (itag == 249)
        return 100; /* ~48k low-bandwidth Opus */
    if (itag == 250)
        return 85; /* ~70k Opus */
    if (itag == 600)
        return 75; /* ~33k ultra-low Opus */
    if (itag == 251)
        return 60; /* ~128k Opus */
    return 40;
}

static int video_rank(int itag, const char *mime)
{
    if (itag == 18)
        return 110; /* 360p H.264+AAC progressive muxed MP4 */
    if (itag == 133)
        return 100; /* 240p H.264 DASH (smooth on PPC G3/G4) */
    if (itag == 134)
        return 90; /* 360p H.264 DASH */
    if (itag == 160)
        return 75; /* 144p H.264 DASH */
    if (itag == 135)
        return 50; /* 480p H.264 DASH */
    if (mime && strstr(mime, "video/mp4") && strstr(mime, "avc1"))
        return 30;
    return 0;
}

static int itag_default_height(int itag)
{
    switch (itag) {
    case 160: return 144;
    case 133: return 240;
    case 134:
    case 18:  return 360;
    case 135: return 480;
    case 136: return 720;
    case 137: return 1080;
    default:  return 0;
    }
}

static bool is_h264_mp4(int itag, const char *mime)
{
    if (itag == 18 || itag == 160 || itag == 133 || itag == 134 || itag == 135 || itag == 136)
        return true;
    return mime && strstr(mime, "video/mp4") && strstr(mime, "avc1");
}

static void record_video_fmt(YtMediaInfo *out, int itag, int width, int height, const char *label, uint64_t clen,
                             bool is_muxed, const char *url, size_t url_len)
{
    if (height <= 0)
        height = itag_default_height(itag);
    if (height <= 0 || height > 720)
        return; /* cap at 720p for Classic Mac OS 9 */
    for (int i = 0; i < out->video_fmt_count; i++) {
        if (out->video_fmts[i].height == height) {
            /* Prefer muxed itag 18 or smaller bitrate/duplicate replacement */
            if (is_muxed && !out->video_fmts[i].is_muxed) {
                au_free(out->video_fmts[i].url);
                out->video_fmts[i].url = au_strndup(url, url_len);
                out->video_fmts[i].len = clen;
                out->video_fmts[i].itag = itag;
                out->video_fmts[i].width = width;
                out->video_fmts[i].is_muxed = true;
                snprintf(out->video_fmts[i].label, sizeof out->video_fmts[i].label, "%s",
                         label[0] ? label : "360p");
            }
            return;
        }
    }
    if (out->video_fmt_count >= YT_MAX_VID_FORMATS)
        return;
    YtVideoFmt *vf = &out->video_fmts[out->video_fmt_count++];
    memset(vf, 0, sizeof *vf);
    vf->url = au_strndup(url, url_len);
    vf->len = clen;
    vf->itag = itag;
    vf->width = width;
    vf->height = height;
    vf->is_muxed = is_muxed;
    if (label && label[0])
        snprintf(vf->label, sizeof vf->label, "%s", label);
    else
        snprintf(vf->label, sizeof vf->label, "%dp", height);
}

static void scan_formats_array(const char *json, size_t arr_start, size_t arr_end, bool is_muxed_array,
                               int *best_audio_rank, int *best_opus_rank, int *best_video_rank, YtMediaInfo *out)
{
    size_t pos = skip_ws(json, arr_start, arr_end);
    if (pos >= arr_end || json[pos] != '[')
        return;
    pos++;
    while (pos < arr_end) {
        pos = skip_ws(json, pos, arr_end);
        if (pos >= arr_end || json[pos] == ']')
            break;
        if (json[pos] == ',') {
            pos++;
            continue;
        }
        size_t oend = skip_json_val(json, pos, arr_end);
        if (!oend)
            break;

        size_t vs = 0, ve = 0;
        int itag = 0, width = 0, height = 0;
        char mime[96] = {0};
        char qlabel[24] = {0};
        uint64_t clen = 0;
        AuBuf urlb;
        au_buf_init(&urlb);

        if (json_obj_get(json, pos, oend, "itag", &vs, &ve))
            itag = (int)parse_u64_val(json, vs, ve);
        if (json_obj_get(json, pos, oend, "width", &vs, &ve))
            width = (int)parse_u64_val(json, vs, ve);
        if (json_obj_get(json, pos, oend, "height", &vs, &ve))
            height = (int)parse_u64_val(json, vs, ve);
        if (json_obj_get(json, pos, oend, "mimeType", &vs, &ve))
            read_json_str_copy(json, vs, ve, mime, sizeof mime);
        if (json_obj_get(json, pos, oend, "qualityLabel", &vs, &ve))
            read_json_str_copy(json, vs, ve, qlabel, sizeof qlabel);
        if (json_obj_get(json, pos, oend, "contentLength", &vs, &ve))
            clen = parse_u64_val(json, vs, ve);
        if (json_obj_get(json, pos, oend, "url", &vs, &ve))
            read_json_str_buf(json, vs, ve, &urlb);

        if (urlb.len > 8) {
            int ar = audio_rank(itag, mime);
            if (ar > *best_audio_rank) {
                *best_audio_rank = ar;
                au_free(out->audio_url);
                out->audio_url = au_strndup(urlb.data, urlb.len);
                out->audio_len = clen;
                out->audio_itag = itag;
            }
            if (itag == 139 && !out->low_audio_url) {
                out->low_audio_url = au_strndup(urlb.data, urlb.len);
                out->low_audio_len = clen;
                out->low_audio_itag = itag;
            }
            int opr = opus_rank(itag, mime);
            if (opr > *best_opus_rank) {
                *best_opus_rank = opr;
                au_free(out->opus_url);
                out->opus_url = au_strndup(urlb.data, urlb.len);
                out->opus_len = clen;
                out->opus_itag = itag;
            }
            if (is_h264_mp4(itag, mime)) {
                bool muxed = is_muxed_array || (itag == 18);
                record_video_fmt(out, itag, width, height, qlabel, clen, muxed, urlb.data, urlb.len);
            }
            int vr = video_rank(itag, mime);
            if (vr > *best_video_rank) {
                *best_video_rank = vr;
                au_free(out->video_url);
                out->video_url = au_strndup(urlb.data, urlb.len);
                out->video_len = clen;
                out->video_itag = itag;
                out->video_is_muxed = is_muxed_array || (itag == 18);
                snprintf(out->video_label, sizeof out->video_label, "%s", qlabel[0] ? qlabel : "MP4");
            }
        }

        au_buf_free(&urlb);
        pos = oend;
    }
}

void yt_parse_player_json(const char *video_id, const char *json, size_t len, YtMediaInfo *out)
{
    memset(out, 0, sizeof *out);
    if (video_id)
        snprintf(out->video_id, sizeof out->video_id, "%s", video_id);
    if (!json || len == 0) {
        snprintf(out->error, sizeof out->error, "Empty YouTube player response");
        return;
    }

    size_t ps = 0, pe = 0;
    if (json_obj_get(json, 0, len, "playabilityStatus", &ps, &pe)) {
        size_t ss = 0, se = 0;
        char status[32] = {0};
        if (json_obj_get(json, ps, pe, "status", &ss, &se))
            read_json_str_copy(json, ss, se, status, sizeof status);
        if (status[0] && strcmp(status, "OK") != 0) {
            char reason[128] = {0};
            if (json_obj_get(json, ps, pe, "reason", &ss, &se))
                read_json_str_copy(json, ss, se, reason, sizeof reason);
            snprintf(out->error, sizeof out->error, "YouTube %s: %s", status,
                     reason[0] ? reason : "Video unavailable");
            return;
        }
    }

    size_t ds = 0, de = 0;
    if (json_obj_get(json, 0, len, "videoDetails", &ds, &de)) {
        size_t vs = 0, ve = 0;
        if (json_obj_get(json, ds, de, "title", &vs, &ve))
            read_json_str_copy(json, vs, ve, out->title, sizeof out->title);
        if (json_obj_get(json, ds, de, "author", &vs, &ve))
            read_json_str_copy(json, vs, ve, out->author, sizeof out->author);
        if (json_obj_get(json, ds, de, "lengthSeconds", &vs, &ve))
            out->length_sec = (uint32_t)parse_u64_val(json, vs, ve);
    }
    if (!out->title[0])
        snprintf(out->title, sizeof out->title, "%s", out->video_id[0] ? out->video_id : "YouTube Track");

    size_t sds = 0, sde = 0;
    if (!json_obj_get(json, 0, len, "streamingData", &sds, &sde)) {
        snprintf(out->error, sizeof out->error, "YouTube returned no streamingData");
        return;
    }

    int best_audio = 0, best_opus = 0, best_video = 0;
    size_t fs = 0, fe = 0;
    if (json_obj_get(json, sds, sde, "formats", &fs, &fe))
        scan_formats_array(json, fs, fe, true, &best_audio, &best_opus, &best_video, out);
    if (json_obj_get(json, sds, sde, "adaptiveFormats", &fs, &fe))
        scan_formats_array(json, fs, fe, false, &best_audio, &best_opus, &best_video, out);

    if (!out->audio_url && !out->opus_url && !out->video_url) {
        snprintf(out->error, sizeof out->error, "No direct M4A/MP4 stream URL found");
        return;
    }
    out->ok = true;
}

/* ---- Async HTTP client ---- */

typedef enum {
    YT_OP_NONE = 0,
    YT_OP_SEARCH,
    YT_OP_PLAYLIST,
    YT_OP_VISITOR_PREFETCH,
    YT_OP_VISITOR_ID,
    YT_OP_PLAYER_ANDROID,
    YT_OP_PLAYER_ANDROID_VR,
    YT_OP_PLAYER_IOS,
    YT_OP_PLAYER_IOS_STD
} YtOpKind;

struct YtClient {
    AuNet *net;
    AuHttpTransfer *xfer;
    YtOpKind op;
    AuBuf resp;
    int http_status;
    char req_vid[16];
    char visitor_data[1024];
    char last_client_id[16];
    bool fallback_to_ios;
    YtForceClient force_client;

    bool pending_done;
    bool pending_fail;
    char err_msg[160];

    YtSearchDoneFn search_cb;
    YtPlayerDoneFn player_cb;
    void *cb_ctx;

    /* Multi-page playlist accumulator */
    YtSearchResult *pl_accum;
    int pl_pages;
};

static void append_json_escaped(AuBuf *b, const char *s)
{
    au_buf_putc(b, '"');
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            au_buf_putc(b, '\\');
            au_buf_putc(b, (char)c);
        } else if (c == '\n') {
            au_buf_puts(b, "\\n");
        } else if (c == '\r') {
            au_buf_puts(b, "\\r");
        } else if (c == '\t') {
            au_buf_puts(b, "\\t");
        } else if (c >= 0x20) {
            au_buf_putc(b, (char)c);
        }
    }
    au_buf_putc(b, '"');
}

YtClient *yt_client_new(AuNet *net)
{
    YtClient *yt = au_calloc(sizeof *yt);
    yt->net = net;
    return yt;
}

const char *yt_force_client_name(YtForceClient mode)
{
    switch (mode) {
    case YT_CLIENT_IOS_PRODUCER:
        return "IOS_PRODUCER";
    case YT_CLIENT_IOS_OPUS:
        return "VISIONOS 1.00 (Opus)";
    case YT_CLIENT_ANDROID:
        return "ANDROID (360p Muxed)";
    default:
        return "Auto";
    }
}

void yt_client_set_force(YtClient *yt, YtForceClient mode)
{
    if (yt)
        yt->force_client = mode;
}

YtForceClient yt_client_get_force(const YtClient *yt) { return yt ? yt->force_client : YT_CLIENT_AUTO; }

void yt_client_cancel(YtClient *yt)
{
    if (!yt)
        return;
    if (yt->xfer) {
        au_http_cancel(yt->xfer);
        yt->xfer = NULL;
    }
    au_buf_free(&yt->resp);
    yt->op = YT_OP_NONE;
    yt->http_status = 0;
    yt->fallback_to_ios = false;
    yt->pending_done = false;
    yt->pending_fail = false;
    yt->err_msg[0] = 0;
    yt->search_cb = NULL;
    yt->player_cb = NULL;
    yt->cb_ctx = NULL;
    if (yt->pl_accum) {
        au_free(yt->pl_accum);
        yt->pl_accum = NULL;
    }
    yt->pl_pages = 0;
}

void yt_client_free(YtClient *yt)
{
    if (!yt)
        return;
    yt_client_cancel(yt);
    au_free(yt);
}

bool yt_client_busy(const YtClient *yt)
{
    return yt && (yt->xfer != NULL || yt->pending_done || yt->pending_fail);
}

static void yt_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    YtClient *yt = ctx;
    if (!yt || t != yt->xfer)
        return;
    yt->http_status = r->status;
    if (r->status < 200 || r->status >= 300) {
        snprintf(yt->err_msg, sizeof yt->err_msg, "YouTube API HTTP %d", r->status);
        yt->pending_fail = true;
        yt->xfer = NULL;
        au_http_cancel(t);
    }
}

static void yt_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    YtClient *yt = ctx;
    if (!yt || t != yt->xfer || yt->pending_fail || len == 0)
        return;
    if (yt->resp.len + len > (size_t)YT_MAX_RESP_BYTES) {
        snprintf(yt->err_msg, sizeof yt->err_msg, "YouTube API response exceeded 2 MB limit");
        yt->pending_fail = true;
        yt->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    au_buf_append(&yt->resp, data, len);
}

static void yt_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    YtClient *yt = ctx;
    if (!yt || t != yt->xfer)
        return;
    yt->xfer = NULL;
    if (yt->pending_fail)
        return;
    if (err != AU_NET_OK) {
        snprintf(yt->err_msg, sizeof yt->err_msg, "Network error: %s", au_net_error_name(err));
        yt->pending_fail = true;
        return;
    }
    yt->pending_done = true;
}

static bool start_post_ex(YtClient *yt, const char *url, const char *ua, const char *client_id,
                          const char *client_ver, const char *visitor_id, const char *body, size_t body_len)
{
    /* Never reuse a keep-alive TCP/TLS socket across different YouTube client
     * identities (e.g. WEB search -> VISIONOS -> IOS_PRODUCER), because Google
     * Front End flags mid-connection client-identity switches as LOGIN_REQUIRED. */
    if (client_id && client_id[0]) {
        if (yt->last_client_id[0] && strcmp(yt->last_client_id, client_id) != 0) {
            au_net_close_idle(yt->net);
            if (dbg_verbose())
                dbg_log("YT", "Client switch %s -> %s: closed idle conns", yt->last_client_id, client_id);
        }
        snprintf(yt->last_client_id, sizeof yt->last_client_id, "%s", client_id);
    }

    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.method = "POST";
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.no_fetch_meta = true;
    rq.body = au_body_from_bytes(body, body_len, "application/json");
    if (ua && ua[0])
        au_headers_set(&rq.headers, "User-Agent", ua);
    if (client_id && client_id[0])
        au_headers_set(&rq.headers, "X-YouTube-Client-Name", client_id);
    if (client_ver && client_ver[0])
        au_headers_set(&rq.headers, "X-YouTube-Client-Version", client_ver);
    if (visitor_id && visitor_id[0])
        au_headers_set(&rq.headers, "X-Goog-Visitor-Id", visitor_id);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = yt;
    cb.response = yt_cb_response;
    cb.data = yt_cb_data;
    cb.done = yt_cb_done;

    yt->xfer = au_http_start(yt->net, &rq, &cb);
    au_http_request_free(&rq);
    return yt->xfer != NULL;
}

static bool start_post(YtClient *yt, const char *url, const char *ua, const char *client_id, const char *client_ver,
                       const char *body, size_t body_len)
{
    return start_post_ex(yt, url, ua, client_id, client_ver, NULL, body, body_len);
}

bool yt_client_search(YtClient *yt, const char *query, YtSearchDoneFn cb, void *ctx)
{
    if (!yt || !yt->net || !query || !query[0])
        return false;
    yt_client_cancel(yt);
    yt->op = YT_OP_SEARCH;
    yt->search_cb = cb;
    yt->cb_ctx = ctx;

    AuBuf body;
    au_buf_init(&body);
    au_buf_puts(&body, "{\"query\":");
    append_json_escaped(&body, query);
    au_buf_puts(&body, ",\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20260708.00.00\","
                       "\"hl\":\"en\",\"gl\":\"US\"}}}");

    bool ok = start_post(yt, "https://www.youtube.com/youtubei/v1/search?prettyPrint=false", "Mozilla/5.0", "1",
                         "2.20260708.00.00", body.data, body.len);
    au_buf_free(&body);
    if (!ok) {
        yt_client_cancel(yt);
        return false;
    }
    return true;
}

bool yt_client_playlist(YtClient *yt, const char *playlist_id, YtSearchDoneFn cb, void *ctx)
{
    if (!yt || !yt->net || !playlist_id || !playlist_id[0])
        return false;
    yt_client_cancel(yt);
    yt->op = YT_OP_PLAYLIST;
    yt->search_cb = cb;
    yt->cb_ctx = ctx;
    yt->pl_accum = au_calloc(sizeof *yt->pl_accum);
    yt->pl_accum->is_playlist = true;
    yt->pl_pages = 0;

    char body[384];
    int n = snprintf(body, sizeof body,
                     "{\"browseId\":\"VL%s\",\"context\":{\"client\":{\"clientName\":\"WEB\","
                     "\"clientVersion\":\"2.20260708.00.00\",\"hl\":\"en\",\"gl\":\"US\"}}}",
                     playlist_id);
    if (n <= 0 || (size_t)n >= sizeof body) {
        yt_client_cancel(yt);
        return false;
    }
    if (!start_post(yt, "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false", "Mozilla/5.0", "1",
                    "2.20260708.00.00", body, (size_t)n)) {
        yt_client_cancel(yt);
        return false;
    }
    return true;
}

static bool start_player_ios(YtClient *yt, const char *video_id, bool allow_std_fallback)
{
    yt->op = YT_OP_PLAYER_IOS;
    yt->fallback_to_ios = allow_std_fallback;
    char body[512];
    int n = snprintf(body, sizeof body,
                     "{\"videoId\":\"%s\",\"context\":{\"client\":{\"clientName\":\"IOS_PRODUCER\","
                     "\"clientVersion\":\"0.147.945\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
                     "\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\",\"hl\":\"en\",\"gl\":\"US\"}},"
                     "\"contentCheckOk\":true,\"racyCheckOk\":true}",
                     video_id);
    if (n <= 0 || (size_t)n >= sizeof body)
        return false;
    return start_post(yt, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", YT_IOS_UA, "92", "0.147.945",
                      body, (size_t)n);
}

static bool start_player_ios_std(YtClient *yt, const char *video_id)
{
    yt->op = YT_OP_PLAYER_IOS_STD;
    yt->fallback_to_ios = false;
    char body[512];
    int n = snprintf(body, sizeof body,
                     "{\"videoId\":\"%s\",\"context\":{\"client\":{\"clientName\":\"IOS\","
                     "\"clientVersion\":\"20.10.4\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
                     "\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\",\"hl\":\"en\",\"gl\":\"US\"}},"
                     "\"contentCheckOk\":true,\"racyCheckOk\":true}",
                     video_id);
    if (n <= 0 || (size_t)n >= sizeof body)
        return false;
    return start_post(yt, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", YT_IOS_STD_UA, "5", "20.10.4",
                      body, (size_t)n);
}

static bool start_player_android(YtClient *yt, const char *video_id)
{
    yt->op = YT_OP_PLAYER_ANDROID;
    yt->fallback_to_ios = true;
    char body[512];
    int n = snprintf(body, sizeof body,
                     "{\"videoId\":\"%s\",\"context\":{\"client\":{\"clientName\":\"ANDROID\","
                     "\"clientVersion\":\"21.26.364\",\"osName\":\"Android\",\"osVersion\":\"11\","
                     "\"androidSdkVersion\":30,\"hl\":\"en\",\"gl\":\"US\"}}}",
                     video_id);
    if (n <= 0 || (size_t)n >= sizeof body)
        return false;
    return start_post(yt, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", YT_ANDROID_UA, "3",
                      "21.26.364", body, (size_t)n);
}

static bool start_fetch_visitor_id(YtClient *yt, bool allow_fallback)
{
    yt->op = YT_OP_VISITOR_ID;
    yt->fallback_to_ios = allow_fallback;
    const char *body =
        "{\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.00\",\"hl\":\"en\",\"gl\":\"US\"}}}";
    dbg_log("YT", "Fetching VISIONOS visitorData...");
    return start_post_ex(yt, "https://www.youtube.com/youtubei/v1/visitor_id?prettyPrint=false", YT_IOS_OPUS_UA, "101",
                         "1.00", NULL, body, strlen(body));
}

bool yt_client_prefetch_visitor(YtClient *yt)
{
    if (!yt || !yt->net || yt->visitor_data[0] || yt_client_busy(yt))
        return false;
    yt->op = YT_OP_VISITOR_PREFETCH;
    yt->fallback_to_ios = false;
    const char *body =
        "{\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.00\",\"hl\":\"en\",\"gl\":\"US\"}}}";
    if (!start_post_ex(yt, "https://www.youtube.com/youtubei/v1/visitor_id?prettyPrint=false", YT_IOS_OPUS_UA, "101",
                       "1.00", NULL, body, strlen(body))) {
        yt->op = YT_OP_NONE;
        return false;
    }
    return true;
}

static bool start_player_visionos(YtClient *yt, const char *video_id, bool allow_fallback)
{
    if (!yt->visitor_data[0])
        return start_fetch_visitor_id(yt, allow_fallback);

    yt->op = YT_OP_PLAYER_ANDROID_VR;
    yt->fallback_to_ios = allow_fallback;

    AuBuf body;
    au_buf_init(&body);
    au_buf_puts(&body, "{\"videoId\":");
    append_json_escaped(&body, video_id);
    au_buf_puts(&body,
                ",\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.00\","
                "\"deviceMake\":\"Apple\",\"deviceModel\":\"RealityDevice17,1\","
                "\"osName\":\"visionOS\",\"osVersion\":\"26.5.23O471\",\"hl\":\"en\",\"gl\":\"US\",\"visitorData\":");
    append_json_escaped(&body, yt->visitor_data);
    au_buf_puts(&body, "}},\"contentCheckOk\":true,\"racyCheckOk\":true}");

    bool ok = start_post_ex(yt, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", YT_IOS_OPUS_UA, "101",
                            "1.00", yt->visitor_data, body.data, body.len);
    au_buf_free(&body);
    return ok;
}

bool yt_client_resolve(YtClient *yt, const char *video_id, bool prefer_muxed_360, bool prefer_opus, YtPlayerDoneFn cb,
                       void *ctx)
{
    if (!yt || !yt->net || !video_id || strlen(video_id) != 11)
        return false;
    yt_client_cancel(yt);
    yt->player_cb = cb;
    yt->cb_ctx = ctx;
    snprintf(yt->req_vid, sizeof yt->req_vid, "%s", video_id);

    bool ok = false;
    if (yt->force_client == YT_CLIENT_IOS_PRODUCER) {
        dbg_log("YT", "Resolve %s via forced IOS_PRODUCER", video_id);
        ok = start_player_ios(yt, video_id, false);
    } else if (yt->force_client == YT_CLIENT_IOS_OPUS) {
        dbg_log("YT", "Resolve %s via forced VISIONOS 1.00", video_id);
        ok = start_player_visionos(yt, video_id, false);
    } else if (yt->force_client == YT_CLIENT_ANDROID) {
        dbg_log("YT", "Resolve %s via forced ANDROID", video_id);
        ok = start_player_android(yt, video_id);
        yt->fallback_to_ios = false;
    } else {
        dbg_log("YT", "Resolve %s (auto: opus=%d mux360=%d)", video_id, prefer_opus ? 1 : 0, prefer_muxed_360 ? 1 : 0);
        ok = prefer_opus ? start_player_visionos(yt, video_id, true)
                         : (prefer_muxed_360 ? start_player_android(yt, video_id)
                                             : start_player_ios(yt, video_id, true));
    }
    if (!ok) {
        yt_client_cancel(yt);
        return false;
    }
    return true;
}

bool yt_client_resolve_visionos(YtClient *yt, const char *video_id, YtPlayerDoneFn cb, void *ctx)
{
    if (!yt || !yt->net || !video_id || strlen(video_id) != 11)
        return false;
    yt_client_cancel(yt);
    yt->player_cb = cb;
    yt->cb_ctx = ctx;
    snprintf(yt->req_vid, sizeof yt->req_vid, "%s", video_id);
    yt->visitor_data[0] = 0; /* force fresh visitorData + fresh CDN edge URL */
    dbg_log("YT", "Refresh %s directly via VISIONOS 1.00", video_id);
    if (!start_player_visionos(yt, video_id, false)) {
        yt_client_cancel(yt);
        return false;
    }
    return true;
}

bool yt_client_resolve_producer(YtClient *yt, const char *video_id, YtPlayerDoneFn cb, void *ctx)
{
    if (!yt || !yt->net || !video_id || strlen(video_id) != 11)
        return false;
    yt_client_cancel(yt);
    yt->player_cb = cb;
    yt->cb_ctx = ctx;
    snprintf(yt->req_vid, sizeof yt->req_vid, "%s", video_id);
    dbg_log("YT", "Resolve %s directly via IOS_PRODUCER (seek-safe)", video_id);
    if (!start_player_ios(yt, video_id, false)) {
        yt_client_cancel(yt);
        return false;
    }
    return true;
}

void yt_client_idle(YtClient *yt)
{
    if (!yt || (!yt->pending_done && !yt->pending_fail))
        return;

    YtOpKind op = yt->op;
    bool failed = yt->pending_fail;
    bool can_fb = yt->fallback_to_ios;
    char err[160];
    snprintf(err, sizeof err, "%s", yt->err_msg);
    YtSearchDoneFn scb = yt->search_cb;
    YtPlayerDoneFn pcb = yt->player_cb;
    void *cctx = yt->cb_ctx;
    char vid[16];
    snprintf(vid, sizeof vid, "%s", yt->req_vid);

    AuBuf resp = yt->resp;
    au_buf_init(&yt->resp);
    yt->op = YT_OP_NONE;
    yt->fallback_to_ios = false;
    yt->pending_done = false;
    yt->pending_fail = false;
    yt->err_msg[0] = 0;

    if (op == YT_OP_VISITOR_PREFETCH) {
        if (!failed && resp.data && resp.len > 0) {
            size_t rcs = 0, rce = 0, vs = 0, ve = 0;
            if (json_obj_get(resp.data, 0, resp.len, "responseContext", &rcs, &rce) &&
                json_obj_get(resp.data, rcs, rce, "visitorData", &vs, &ve) &&
                read_json_str_copy(resp.data, vs, ve, yt->visitor_data, sizeof yt->visitor_data) &&
                yt->visitor_data[0]) {
                dbg_log("YT", "Prefetched VISIONOS visitorData (%lu B)", (unsigned long)strlen(yt->visitor_data));
            }
        }
        au_buf_free(&resp);
        return;
    }

    if (op == YT_OP_VISITOR_ID) {
        bool got_vd = false;
        if (!failed && resp.data && resp.len > 0) {
            size_t rcs = 0, rce = 0, vs = 0, ve = 0;
            if (json_obj_get(resp.data, 0, resp.len, "responseContext", &rcs, &rce) &&
                json_obj_get(resp.data, rcs, rce, "visitorData", &vs, &ve) &&
                read_json_str_copy(resp.data, vs, ve, yt->visitor_data, sizeof yt->visitor_data) &&
                yt->visitor_data[0]) {
                got_vd = true;
            }
        }
        au_buf_free(&resp);
        if (got_vd) {
            dbg_log("YT", "Got VISIONOS visitorData (%lu B)", (unsigned long)strlen(yt->visitor_data));
            yt->player_cb = pcb;
            yt->cb_ctx = cctx;
            if (start_player_visionos(yt, vid, can_fb))
                return;
        } else {
            dbg_log("YT", "visitorData fetch failed (%s)", err[0] ? err : "missing field");
        }
        if (can_fb) {
            yt->player_cb = pcb;
            yt->cb_ctx = cctx;
            if (start_player_ios(yt, vid, true))
                return;
        }
        yt->player_cb = NULL;
        yt->cb_ctx = NULL;
        if (pcb) {
            YtMediaInfo info;
            memset(&info, 0, sizeof info);
            snprintf(info.error, sizeof info.error, "%s", err[0] ? err : "Could not obtain YouTube visitorData");
            pcb(cctx, &info);
        }
        return;
    }

    if ((op == YT_OP_PLAYER_ANDROID || op == YT_OP_PLAYER_ANDROID_VR) && can_fb) {
        /* ANDROID -> require muxed 360p itag 18; VISIONOS -> require direct WebM Opus.
         * If unavailable (e.g. LOGIN_REQUIRED), fall back cleanly to IOS_PRODUCER. */
        YtMediaInfo info;
        memset(&info, 0, sizeof info);
        bool usable = false;
        if (!failed) {
            yt_parse_player_json(vid, resp.data, resp.len, &info);
            if (op == YT_OP_PLAYER_ANDROID_VR) {
                if (info.ok && info.opus_url && info.opus_url[0])
                    usable = true;
            } else {
                const YtVideoFmt *vf = yt_media_pick_video(&info, 360);
                if (info.ok && vf && vf->is_muxed && vf->url && vf->url[0])
                    usable = true;
            }
        }
        au_buf_free(&resp);
        if (usable) {
            snprintf(info.stream_ua, sizeof info.stream_ua, "%s",
                     op == YT_OP_PLAYER_ANDROID_VR ? YT_IOS_OPUS_UA : YT_ANDROID_UA);
            snprintf(info.client_used, sizeof info.client_used, "%s",
                     op == YT_OP_PLAYER_ANDROID_VR ? "VISIONOS 1.00" : "ANDROID");
            dbg_log("YT", "Resolved %s via %s (fmts=%d opus=%d aud=%d)", vid, info.client_used, info.video_fmt_count,
                    info.opus_itag, info.audio_itag);
            yt->player_cb = NULL;
            yt->cb_ctx = NULL;
            if (pcb)
                pcb(cctx, &info);
            else
                yt_media_info_free(&info);
            return;
        }
        if (op == YT_OP_PLAYER_ANDROID_VR)
            yt->visitor_data[0] = 0; /* refresh visitorData next time */
        dbg_log("YT", "%s unusable for %s (%s) -> fallback to IOS_PRODUCER",
                op == YT_OP_PLAYER_ANDROID_VR ? "VISIONOS 1.00" : "ANDROID", vid,
                info.error[0] ? info.error : (err[0] ? err : "no matching format"));
        yt_media_info_free(&info);
        if (start_player_ios(yt, vid, true))
            return;
        /* Fallback start failed */
        yt->player_cb = NULL;
        yt->cb_ctx = NULL;
        if (pcb) {
            memset(&info, 0, sizeof info);
            snprintf(info.error, sizeof info.error, "Could not start fallback stream lookup");
            pcb(cctx, &info);
        }
        return;
    }

    if (op == YT_OP_PLAYER_IOS && can_fb) {
        YtMediaInfo info;
        memset(&info, 0, sizeof info);
        if (!failed)
            yt_parse_player_json(vid, resp.data, resp.len, &info);
        au_buf_free(&resp);
        if (info.ok) {
            snprintf(info.stream_ua, sizeof info.stream_ua, "%s", YT_IOS_UA);
            snprintf(info.client_used, sizeof info.client_used, "IOS_PRODUCER");
            dbg_log("YT", "Resolved %s via IOS_PRODUCER (ok=1 fmts=%d aud=%d low=%d opus=%d)", vid,
                    info.video_fmt_count, info.audio_itag, info.low_audio_itag, info.opus_itag);
            yt->player_cb = NULL;
            yt->cb_ctx = NULL;
            if (pcb)
                pcb(cctx, &info);
            else
                yt_media_info_free(&info);
            return;
        }
        dbg_log("YT", "IOS_PRODUCER unusable for %s (%s) -> fallback to IOS 20.10.4", vid,
                info.error[0] ? info.error : (err[0] ? err : "no stream"));
        yt_media_info_free(&info);
        if (start_player_ios_std(yt, vid))
            return;
        yt->player_cb = NULL;
        yt->cb_ctx = NULL;
        if (pcb) {
            memset(&info, 0, sizeof info);
            snprintf(info.error, sizeof info.error, "Could not start IOS 20.10.4 fallback");
            pcb(cctx, &info);
        }
        return;
    }

    yt->search_cb = NULL;
    yt->player_cb = NULL;
    yt->cb_ctx = NULL;

    if (op == YT_OP_PLAYLIST && scb) {
        YtSearchResult *acc = yt->pl_accum;
        if (!acc) {
            acc = au_calloc(sizeof *acc);
            acc->is_playlist = true;
            yt->pl_accum = acc;
        }
        char cont_tok[512] = {0};
        int added = 0;
        if (!failed)
            added = yt_parse_playlist_append(resp.data, resp.len, acc, cont_tok, sizeof cont_tok);
        yt->pl_pages++;
        au_buf_free(&resp);

        if (!failed && cont_tok[0] && added > 0 && acc->count < YT_MAX_RESULTS && yt->pl_pages < 12) {
            AuBuf cbody;
            au_buf_init(&cbody);
            au_buf_puts(&cbody, "{\"continuation\":");
            append_json_escaped(&cbody, cont_tok);
            au_buf_puts(&cbody, ",\"context\":{\"client\":{\"clientName\":\"WEB\","
                                "\"clientVersion\":\"2.20260708.00.00\",\"hl\":\"en\",\"gl\":\"US\"}}}");
            yt->op = YT_OP_PLAYLIST;
            yt->search_cb = scb;
            yt->cb_ctx = cctx;
            bool ok = start_post(yt, "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false", "Mozilla/5.0", "1",
                                 "2.20260708.00.00", cbody.data, cbody.len);
            au_buf_free(&cbody);
            if (ok)
                return;
            yt->op = YT_OP_NONE;
            yt->search_cb = NULL;
            yt->cb_ctx = NULL;
        }

        yt->pl_accum = NULL;
        yt->pl_pages = 0;
        if (acc->count > 0) {
            acc->ok = true;
        } else {
            acc->ok = false;
            snprintf(acc->error, sizeof acc->error, "%s",
                     failed && err[0] ? err : "No videos found in playlist");
        }
        scb(cctx, acc);
        au_free(acc);
        return;
    }

    if (op == YT_OP_SEARCH && scb) {
        YtSearchResult *res = au_calloc(sizeof *res);
        if (failed)
            snprintf(res->error, sizeof res->error, "%s", err[0] ? err : "Request failed");
        else
            yt_parse_search_json(resp.data, resp.len, res);
        scb(cctx, res);
        au_free(res);
    } else if ((op == YT_OP_PLAYER_IOS || op == YT_OP_PLAYER_IOS_STD || op == YT_OP_PLAYER_ANDROID ||
                op == YT_OP_PLAYER_ANDROID_VR) &&
               pcb) {
        YtMediaInfo info;
        memset(&info, 0, sizeof info);
        if (failed)
            snprintf(info.error, sizeof info.error, "%s", err[0] ? err : "Player lookup failed");
        else
            yt_parse_player_json(vid, resp.data, resp.len, &info);
        if (op == YT_OP_PLAYER_ANDROID_VR) {
            snprintf(info.stream_ua, sizeof info.stream_ua, "%s", YT_IOS_OPUS_UA);
            snprintf(info.client_used, sizeof info.client_used, "VISIONOS 1.00");
        } else if (op == YT_OP_PLAYER_ANDROID) {
            snprintf(info.stream_ua, sizeof info.stream_ua, "%s", YT_ANDROID_UA);
            snprintf(info.client_used, sizeof info.client_used, "ANDROID");
        } else if (op == YT_OP_PLAYER_IOS_STD) {
            snprintf(info.stream_ua, sizeof info.stream_ua, "%s", YT_IOS_STD_UA);
            snprintf(info.client_used, sizeof info.client_used, "IOS 20.10.4");
        } else {
            snprintf(info.stream_ua, sizeof info.stream_ua, "%s", YT_IOS_UA);
            snprintf(info.client_used, sizeof info.client_used, "IOS_PRODUCER");
        }
        dbg_log("YT", "Resolved %s via %s (ok=%d fmts=%d aud=%d low=%d opus=%d%s%s)", vid, info.client_used,
                info.ok ? 1 : 0, info.video_fmt_count, info.audio_itag, info.low_audio_itag, info.opus_itag,
                info.error[0] ? " err=" : "", info.error);
        pcb(cctx, &info);
    }
    au_buf_free(&resp);
}
