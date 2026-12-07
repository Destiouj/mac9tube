/* Portable MP4 keyframe segment slicer & DASH 'sidx' parser. See mp4slice.h. */
#include "media/mp4slice.h"

#include "core/core.h"
#include "media/mp4ref.h"

#include <string.h>

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t rd64(const uint8_t *p) { return ((uint64_t)rd32(p) << 32) | (uint64_t)rd32(p + 4); }

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put32(AuBuf *b, uint32_t v)
{
    uint8_t t[4];
    wr32(t, v);
    au_buf_append(b, t, 4);
}

static void put16(AuBuf *b, uint16_t v)
{
    uint8_t t[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    au_buf_append(b, t, 2);
}

static void put_zeros(AuBuf *b, size_t n)
{
    uint8_t z[32];
    memset(z, 0, sizeof z);
    while (n > 0) {
        size_t c = n > sizeof(z) ? sizeof(z) : n;
        au_buf_append(b, z, c);
        n -= c;
    }
}

static bool is_type(const uint8_t *p, const char t[4])
{
    return p[0] == (uint8_t)t[0] && p[1] == (uint8_t)t[1] && p[2] == (uint8_t)t[2] && p[3] == (uint8_t)t[3];
}

static bool box_at(const uint8_t *buf, size_t off, size_t end, size_t *hdr_out, size_t *size_out)
{
    if (off + 8 > end)
        return false;
    uint64_t sz = rd32(buf + off);
    size_t hdr = 8;
    if (sz == 1) {
        if (off + 16 > end)
            return false;
        sz = rd64(buf + off + 8);
        hdr = 16;
    } else if (sz == 0) {
        sz = end - off;
    }
    if (sz < hdr || off + sz > end)
        return false;
    *hdr_out = hdr;
    *size_out = (size_t)sz;
    return true;
}

static bool find_child(const uint8_t *buf, size_t start, size_t end, const char t[4], size_t *off_out, size_t *len_out)
{
    size_t p = start;
    while (p < end) {
        size_t h = 0, sz = 0;
        if (!box_at(buf, p, end, &h, &sz))
            return false;
        if (is_type(buf + p + 4, t)) {
            *off_out = p;
            *len_out = sz;
            return true;
        }
        p += sz;
    }
    return false;
}

static void free_track_tbl(AuMp4TrackTbl *t)
{
    au_free(t->stsd);
    au_free(t->offsets);
    au_free(t->sizes);
    au_free(t->deltas);
    au_free(t->dts);
    au_free(t->ctts);
    au_free(t->sync);
    memset(t, 0, sizeof *t);
}

static bool parse_trak(const uint8_t *buf, size_t trak_off, size_t trak_len, AuMp4TrackTbl *v_out,
                       AuMp4TrackTbl *a_out)
{
    size_t th = 0, ts = 0;
    if (!box_at(buf, trak_off, trak_off + trak_len, &th, &ts))
        return false;
    size_t body = trak_off + th, end = trak_off + ts;

    size_t tkhd_o = 0, tkhd_l = 0, mdia_o = 0, mdia_l = 0;
    if (!find_child(buf, body, end, "tkhd", &tkhd_o, &tkhd_l) ||
        !find_child(buf, body, end, "mdia", &mdia_o, &mdia_l))
        return false;

    size_t kh = 0, ks = 0;
    if (!box_at(buf, tkhd_o, tkhd_o + tkhd_l, &kh, &ks) || ks < kh + 84)
        return false;
    const uint8_t *tk = buf + tkhd_o + kh;
    uint8_t tk_ver = tk[0];
    uint32_t track_id = (tk_ver == 1 && ks >= kh + 96) ? rd32(tk + 20) : rd32(tk + 12);
    size_t wh_off = (tk_ver == 1) ? 88u : 76u;
    uint32_t w_fp = (ks >= kh + wh_off + 8) ? rd32(tk + wh_off) : 0;
    uint32_t h_fp = (ks >= kh + wh_off + 8) ? rd32(tk + wh_off + 4) : 0;

    size_t mh = 0, ms = 0;
    if (!box_at(buf, mdia_o, mdia_o + mdia_l, &mh, &ms))
        return false;
    size_t mb = mdia_o + mh, me = mdia_o + ms;

    size_t mdhd_o = 0, mdhd_l = 0, hdlr_o = 0, hdlr_l = 0, minf_o = 0, minf_l = 0;
    if (!find_child(buf, mb, me, "mdhd", &mdhd_o, &mdhd_l) ||
        !find_child(buf, mb, me, "hdlr", &hdlr_o, &hdlr_l) ||
        !find_child(buf, mb, me, "minf", &minf_o, &minf_l))
        return false;

    size_t hh = 0, hs = 0;
    if (!box_at(buf, hdlr_o, hdlr_o + hdlr_l, &hh, &hs) || hs < hh + 12)
        return false;
    const uint8_t *htype = buf + hdlr_o + hh + 8;
    bool is_video = is_type(htype, "vide");
    bool is_audio = is_type(htype, "soun");
    if (!is_video && !is_audio)
        return true;

    AuMp4TrackTbl *dst = is_video ? v_out : a_out;
    if (dst->present)
        return true;

    size_t dh = 0, ds = 0;
    if (!box_at(buf, mdhd_o, mdhd_o + mdhd_l, &dh, &ds) || ds < dh + 20)
        return false;
    const uint8_t *md = buf + mdhd_o + dh;
    uint32_t timescale = 0;
    uint64_t duration = 0;
    if (md[0] == 1 && ds >= dh + 32) {
        timescale = rd32(md + 20);
        duration = rd64(md + 24);
    } else {
        timescale = rd32(md + 12);
        duration = rd32(md + 16);
    }
    if (timescale == 0)
        return false;

    size_t ih = 0, isz = 0;
    if (!box_at(buf, minf_o, minf_o + minf_l, &ih, &isz))
        return false;
    size_t stbl_o = 0, stbl_l = 0;
    if (!find_child(buf, minf_o + ih, minf_o + isz, "stbl", &stbl_o, &stbl_l))
        return false;
    size_t bh = 0, bs = 0;
    if (!box_at(buf, stbl_o, stbl_o + stbl_l, &bh, &bs))
        return false;
    size_t sb = stbl_o + bh, se = stbl_o + bs;

    size_t stsd_o = 0, stsd_l = 0, stts_o = 0, stts_l = 0, stsc_o = 0, stsc_l = 0, stsz_o = 0, stsz_l = 0;
    size_t stco_o = 0, stco_l = 0;
    bool is_co64 = false;
    if (!find_child(buf, sb, se, "stsd", &stsd_o, &stsd_l) ||
        !find_child(buf, sb, se, "stts", &stts_o, &stts_l) ||
        !find_child(buf, sb, se, "stsc", &stsc_o, &stsc_l) ||
        !find_child(buf, sb, se, "stsz", &stsz_o, &stsz_l))
        return false;
    if (!find_child(buf, sb, se, "stco", &stco_o, &stco_l)) {
        if (!find_child(buf, sb, se, "co64", &stco_o, &stco_l))
            return false;
        is_co64 = true;
    }

    /* stsz */
    size_t szh = 0, szs = 0;
    if (!box_at(buf, stsz_o, stsz_o + stsz_l, &szh, &szs) || szs < szh + 12)
        return false;
    const uint8_t *szp = buf + stsz_o + szh;
    uint32_t const_sz = rd32(szp + 4);
    uint32_t scount = rd32(szp + 8);
    if (scount == 0 || scount > 2000000u)
        return false;
    if (const_sz == 0 && szs < szh + 12 + (size_t)scount * 4u)
        return false;

    /* stco / co64 */
    size_t coh = 0, cosz = 0;
    if (!box_at(buf, stco_o, stco_o + stco_l, &coh, &cosz) || cosz < coh + 8)
        return false;
    const uint8_t *cop = buf + stco_o + coh;
    uint32_t chunk_cnt = rd32(cop + 4);
    size_t co_stride = is_co64 ? 8u : 4u;
    if (chunk_cnt == 0 || cosz < coh + 8 + (size_t)chunk_cnt * co_stride)
        return false;

    /* stsc */
    size_t sch = 0, scs = 0;
    if (!box_at(buf, stsc_o, stsc_o + stsc_l, &sch, &scs) || scs < sch + 8)
        return false;
    const uint8_t *scp = buf + stsc_o + sch;
    uint32_t stsc_cnt = rd32(scp + 4);
    if (stsc_cnt == 0 || scs < sch + 8 + (size_t)stsc_cnt * 12u)
        return false;

    /* stts */
    size_t tsh = 0, tss = 0;
    if (!box_at(buf, stts_o, stts_o + stts_l, &tsh, &tss) || tss < tsh + 8)
        return false;
    const uint8_t *tsp = buf + stts_o + tsh;
    uint32_t stts_cnt = rd32(tsp + 4);
    if (tss < tsh + 8 + (size_t)stts_cnt * 8u)
        return false;

    dst->present = true;
    dst->is_video = is_video;
    dst->track_id = track_id ? track_id : (is_video ? 1u : 2u);
    dst->timescale = timescale;
    dst->duration = duration;
    dst->width_fp = w_fp;
    dst->height_fp = h_fp;
    dst->sample_count = scount;
    dst->stsd = au_alloc(stsd_l);
    memcpy(dst->stsd, buf + stsd_o, stsd_l);
    dst->stsd_len = stsd_l;

    dst->sizes = au_alloc((size_t)scount * sizeof(uint32_t));
    dst->offsets = au_alloc((size_t)scount * sizeof(uint64_t));
    dst->deltas = au_calloc((size_t)scount * sizeof(uint32_t));
    dst->dts = au_calloc((size_t)scount * sizeof(uint64_t));

    for (uint32_t i = 0; i < scount; i++)
        dst->sizes[i] = const_sz ? const_sz : rd32(szp + 12 + (size_t)i * 4u);

    /* Expand stsc + stco -> per-sample byte offsets in O(n) */
    uint32_t si = 0;
    for (uint32_t e = 0; e < stsc_cnt && si < scount; e++) {
        uint32_t first_chunk = rd32(scp + 8 + (size_t)e * 12u);
        uint32_t spc = rd32(scp + 12 + (size_t)e * 12u);
        uint32_t next_first = (e + 1 < stsc_cnt) ? rd32(scp + 8 + (size_t)(e + 1) * 12u) : (chunk_cnt + 1u);
        if (first_chunk == 0 || spc == 0)
            continue;
        if (next_first > chunk_cnt + 1u)
            next_first = chunk_cnt + 1u;
        for (uint32_t c = first_chunk; c < next_first && si < scount; c++) {
            const uint8_t *ce = cop + 8 + (size_t)(c - 1u) * co_stride;
            uint64_t off = is_co64 ? rd64(ce) : (uint64_t)rd32(ce);
            for (uint32_t k = 0; k < spc && si < scount; k++) {
                dst->offsets[si] = off;
                off += dst->sizes[si];
                si++;
            }
        }
    }
    if (si < scount) {
        free_track_tbl(dst);
        return false;
    }

    /* Expand stts -> per-sample delta + cumulative dts */
    uint32_t ti = 0;
    uint64_t cur_dts = 0;
    for (uint32_t e = 0; e < stts_cnt && ti < scount; e++) {
        uint32_t cnt = rd32(tsp + 8 + (size_t)e * 8u);
        uint32_t del = rd32(tsp + 12 + (size_t)e * 8u);
        for (uint32_t k = 0; k < cnt && ti < scount; k++) {
            dst->deltas[ti] = del;
            dst->dts[ti] = cur_dts;
            cur_dts += del;
            ti++;
        }
    }
    if (dst->duration == 0)
        dst->duration = cur_dts;

    /* Optional ctts */
    size_t ctts_o = 0, ctts_l = 0;
    if (find_child(buf, sb, se, "ctts", &ctts_o, &ctts_l)) {
        size_t ch = 0, cs = 0;
        if (box_at(buf, ctts_o, ctts_o + ctts_l, &ch, &cs) && cs >= ch + 8) {
            const uint8_t *cp = buf + ctts_o + ch;
            uint32_t ccnt = rd32(cp + 4);
            if (cs >= ch + 8 + (size_t)ccnt * 8u) {
                dst->ctts = au_calloc((size_t)scount * sizeof(int32_t));
                dst->has_ctts = true;
                dst->ctts_signed = (cp[0] == 1);
                uint32_t ci = 0;
                for (uint32_t e = 0; e < ccnt && ci < scount; e++) {
                    uint32_t cnt = rd32(cp + 8 + (size_t)e * 8u);
                    int32_t off = (int32_t)rd32(cp + 12 + (size_t)e * 8u);
                    for (uint32_t k = 0; k < cnt && ci < scount; k++)
                        dst->ctts[ci++] = off;
                }
            }
        }
    }

    /* Optional stss */
    size_t stss_o = 0, stss_l = 0;
    if (find_child(buf, sb, se, "stss", &stss_o, &stss_l)) {
        size_t sh = 0, ss = 0;
        if (box_at(buf, stss_o, stss_o + stss_l, &sh, &ss) && ss >= sh + 8) {
            const uint8_t *sp = buf + stss_o + sh;
            uint32_t kcnt = rd32(sp + 4);
            if (kcnt > 0 && ss >= sh + 8 + (size_t)kcnt * 4u) {
                dst->sync = au_alloc((size_t)kcnt * sizeof(uint32_t));
                dst->sync_count = kcnt;
                for (uint32_t i = 0; i < kcnt; i++)
                    dst->sync[i] = rd32(sp + 8 + (size_t)i * 4u);
            }
        }
    }

    return true;
}

static uint32_t find_sample_at_time(const AuMp4TrackTbl *t, uint64_t num, uint64_t den)
{
    /* Binary search for first sample i with dts[i] * den >= num * t->timescale */
    if (!t->present || t->sample_count == 0)
        return 0;
    uint32_t lo = 0, hi = t->sample_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint64_t lhs = t->dts[mid] * den;
        uint64_t rhs = num * (uint64_t)t->timescale;
        if (lhs < rhs)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

bool au_mp4_slice_plan_init(AuMp4SlicePlan *plan, const uint8_t *moov, size_t moov_len, uint32_t target_sec)
{
    memset(plan, 0, sizeof *plan);
    if (!moov || moov_len < 16)
        return false;
    if (target_sec < 5)
        target_sec = 5;
    if (target_sec > 60)
        target_sec = 60;

    size_t mh = 0, ms = 0;
    if (!box_at(moov, 0, moov_len, &mh, &ms) || !is_type(moov + 4, "moov"))
        return false;

    /* Reject fragmented DASH moov ('mvex') — those use au_mp4_parse_sidx. */
    size_t mvex_o = 0, mvex_l = 0;
    if (find_child(moov, mh, ms, "mvex", &mvex_o, &mvex_l))
        return false;

    plan->mvhd_timescale = 1000u;
    size_t mvhd_o = 0, mvhd_l = 0;
    if (find_child(moov, mh, ms, "mvhd", &mvhd_o, &mvhd_l)) {
        size_t vh = 0, vs = 0;
        if (box_at(moov, mvhd_o, mvhd_o + mvhd_l, &vh, &vs) && vs >= vh + 20) {
            const uint8_t *mp = moov + mvhd_o + vh;
            uint32_t mts = (mp[0] == 1 && vs >= vh + 28) ? rd32(mp + 20) : rd32(mp + 12);
            if (mts > 0)
                plan->mvhd_timescale = mts;
        }
    }

    size_t p = mh;
    while (p < ms) {
        size_t ch = 0, cs = 0;
        if (!box_at(moov, p, ms, &ch, &cs))
            break;
        if (is_type(moov + p + 4, "trak"))
            (void)parse_trak(moov, p, cs, &plan->video, &plan->audio);
        p += cs;
    }

    if (!plan->video.present && !plan->audio.present) {
        au_mp4_slice_plan_free(plan);
        return false;
    }
    if (plan->video.present) {
        plan->width = (int)(plan->video.width_fp >> 16);
        plan->height = (int)(plan->video.height_fp >> 16);
    }

    /* Plan keyframe-aligned segments */
    int cap = 32;
    plan->segs = au_calloc((size_t)cap * sizeof(AuMp4Seg));

    if (plan->video.present) {
        const AuMp4TrackTbl *v = &plan->video;
        uint64_t step = (uint64_t)target_sec * (uint64_t)v->timescale;
        uint32_t cur_v = 0;
        uint32_t k_idx = 0;
        while (cur_v < v->sample_count) {
            uint32_t next_v = v->sample_count;
            uint64_t target_dts = v->dts[cur_v] + step;
            if (v->sync && v->sync_count > 0) {
                while (k_idx < v->sync_count && v->sync[k_idx] <= cur_v + 1u)
                    k_idx++;
                for (uint32_t j = k_idx; j < v->sync_count; j++) {
                    uint32_t s0 = v->sync[j] - 1u;
                    if (s0 >= v->sample_count)
                        break;
                    if (v->dts[s0] >= target_dts) {
                        /* Merge tiny <4s tail into this segment */
                        uint64_t rem = (v->duration > v->dts[s0]) ? (v->duration - v->dts[s0]) : 0;
                        if (rem < (uint64_t)4u * (uint64_t)v->timescale)
                            next_v = v->sample_count;
                        else
                            next_v = s0;
                        k_idx = j;
                        break;
                    }
                }
            } else {
                uint32_t s0 = find_sample_at_time(v, target_dts, v->timescale);
                if (s0 > cur_v && s0 < v->sample_count)
                    next_v = s0;
            }
            if (next_v <= cur_v)
                next_v = v->sample_count;

            if (plan->seg_count == cap) {
                cap *= 2;
                plan->segs = au_realloc(plan->segs, (size_t)cap * sizeof(AuMp4Seg));
            }
            AuMp4Seg *sg = &plan->segs[plan->seg_count++];
            memset(sg, 0, sizeof *sg);
            sg->v_start = cur_v;
            sg->v_end = next_v;
            uint64_t vt0 = v->dts[cur_v];
            uint64_t vt1 = (next_v < v->sample_count) ? v->dts[next_v] : v->duration;
            sg->dur_ms = (uint32_t)(((vt1 > vt0 ? (vt1 - vt0) : 0) * 1000u) / v->timescale);

            if (plan->audio.present) {
                sg->a_start = (plan->seg_count == 1) ? 0 : plan->segs[plan->seg_count - 2].a_end;
                sg->a_end = (next_v == v->sample_count) ? plan->audio.sample_count
                                                        : find_sample_at_time(&plan->audio, vt1, v->timescale);
                if (sg->a_end < sg->a_start)
                    sg->a_end = sg->a_start;
            }
            cur_v = next_v;
        }
    } else {
        const AuMp4TrackTbl *a = &plan->audio;
        uint64_t step = (uint64_t)target_sec * (uint64_t)a->timescale;
        uint32_t cur_a = 0;
        while (cur_a < a->sample_count) {
            uint64_t target_dts = a->dts[cur_a] + step;
            uint32_t next_a = find_sample_at_time(a, target_dts, a->timescale);
            if (next_a <= cur_a || next_a > a->sample_count)
                next_a = a->sample_count;
            if (next_a < a->sample_count) {
                uint64_t rem = (a->duration > a->dts[next_a]) ? (a->duration - a->dts[next_a]) : 0;
                if (rem < (uint64_t)4u * (uint64_t)a->timescale)
                    next_a = a->sample_count;
            }
            if (plan->seg_count == cap) {
                cap *= 2;
                plan->segs = au_realloc(plan->segs, (size_t)cap * sizeof(AuMp4Seg));
            }
            AuMp4Seg *sg = &plan->segs[plan->seg_count++];
            memset(sg, 0, sizeof *sg);
            sg->a_start = cur_a;
            sg->a_end = next_a;
            uint64_t at0 = a->dts[cur_a];
            uint64_t at1 = (next_a < a->sample_count) ? a->dts[next_a] : a->duration;
            sg->dur_ms = (uint32_t)(((at1 > at0 ? (at1 - at0) : 0) * 1000u) / a->timescale);
            cur_a = next_a;
        }
    }

    /* Compute tight [byte_start, byte_end) for every segment */
    for (int i = 0; i < plan->seg_count; i++) {
        AuMp4Seg *sg = &plan->segs[i];
        uint64_t lo = UINT64_MAX, hi = 0;
        if (plan->video.present) {
            for (uint32_t s = sg->v_start; s < sg->v_end; s++) {
                uint64_t o = plan->video.offsets[s];
                uint64_t e = o + plan->video.sizes[s];
                if (o < lo)
                    lo = o;
                if (e > hi)
                    hi = e;
            }
        }
        if (plan->audio.present) {
            for (uint32_t s = sg->a_start; s < sg->a_end; s++) {
                uint64_t o = plan->audio.offsets[s];
                uint64_t e = o + plan->audio.sizes[s];
                if (o < lo)
                    lo = o;
                if (e > hi)
                    hi = e;
            }
        }
        if (lo >= hi) {
            au_mp4_slice_plan_free(plan);
            return false;
        }
        sg->byte_start = lo;
        sg->byte_end = hi;
    }

    plan->ok = (plan->seg_count > 0);
    return plan->ok;
}

void au_mp4_slice_plan_free(AuMp4SlicePlan *plan)
{
    if (!plan)
        return;
    free_track_tbl(&plan->video);
    free_track_tbl(&plan->audio);
    au_free(plan->segs);
    memset(plan, 0, sizeof *plan);
}

static size_t begin_box(AuBuf *b, const char tag[4])
{
    size_t pos = b->len;
    put32(b, 0);
    au_buf_append(b, tag, 4);
    return pos;
}

static void end_box(AuBuf *b, size_t pos) { wr32((uint8_t *)b->data + pos, (uint32_t)(b->len - pos)); }

static void emit_trak(AuBuf *out, const AuMp4TrackTbl *t, uint32_t s0, uint32_t s1, uint64_t byte_start,
                      uint32_t mvhd_ts, uint32_t mvhd_dur)
{
    if (!t->present || s1 <= s0)
        return;
    uint32_t n = s1 - s0;
    uint64_t tr_dur = 0;
    for (uint32_t i = s0; i < s1; i++)
        tr_dur += t->deltas[i];

    size_t trak_p = begin_box(out, "trak");

    /* tkhd (version 0, 92 bytes) */
    size_t tkhd_p = begin_box(out, "tkhd");
    put32(out, 0x00000003u); /* flags: enabled | in_movie */
    put32(out, 0);           /* creation */
    put32(out, 0);           /* modification */
    put32(out, t->track_id);
    put32(out, 0);           /* reserved */
    put32(out, mvhd_dur);
    put_zeros(out, 8);       /* reserved */
    put16(out, 0);           /* layer */
    put16(out, 0);           /* alt group */
    put16(out, t->is_video ? 0 : 0x0100u); /* volume */
    put16(out, 0);           /* reserved */
    /* Identity matrix */
    put32(out, 0x00010000u);
    put32(out, 0);
    put32(out, 0);
    put32(out, 0);
    put32(out, 0x00010000u);
    put32(out, 0);
    put32(out, 0);
    put32(out, 0);
    put32(out, 0x40000000u);
    put32(out, t->is_video ? t->width_fp : 0);
    put32(out, t->is_video ? t->height_fp : 0);
    end_box(out, tkhd_p);

    /* mdia */
    size_t mdia_p = begin_box(out, "mdia");

    /* mdhd */
    size_t mdhd_p = begin_box(out, "mdhd");
    put32(out, 0);
    put32(out, 0);
    put32(out, 0);
    put32(out, t->timescale);
    put32(out, (uint32_t)tr_dur);
    put16(out, 0x55C4u); /* und */
    put16(out, 0);
    end_box(out, mdhd_p);

    /* hdlr */
    size_t hdlr_p = begin_box(out, "hdlr");
    put32(out, 0);
    au_buf_append(out, "mhlr", 4);
    au_buf_append(out, t->is_video ? "vide" : "soun", 4);
    put_zeros(out, 12);
    uint8_t zero = 0;
    au_buf_append(out, &zero, 1);
    end_box(out, hdlr_p);

    /* minf */
    size_t minf_p = begin_box(out, "minf");
    if (t->is_video) {
        size_t vm = begin_box(out, "vmhd");
        put32(out, 1u);
        put_zeros(out, 8);
        end_box(out, vm);
    } else {
        size_t sm = begin_box(out, "smhd");
        put32(out, 0);
        put_zeros(out, 4);
        end_box(out, sm);
    }

    /* dinf -> dref -> url (flags=1 self-contained) */
    size_t dinf_p = begin_box(out, "dinf");
    size_t dref_p = begin_box(out, "dref");
    put32(out, 0);
    put32(out, 1u);
    size_t url_p = begin_box(out, "url ");
    put32(out, 1u);
    end_box(out, url_p);
    end_box(out, dref_p);
    end_box(out, dinf_p);

    /* stbl */
    size_t stbl_p = begin_box(out, "stbl");
    au_buf_append(out, t->stsd, t->stsd_len);

    /* stts (RLE) */
    size_t stts_p = begin_box(out, "stts");
    put32(out, 0);
    size_t stts_cnt_pos = out->len;
    put32(out, 0);
    uint32_t stts_entries = 0;
    uint32_t i = s0;
    while (i < s1) {
        uint32_t d = t->deltas[i];
        uint32_t run = 1;
        while (i + run < s1 && t->deltas[i + run] == d)
            run++;
        put32(out, run);
        put32(out, d);
        stts_entries++;
        i += run;
    }
    wr32((uint8_t *)out->data + stts_cnt_pos, stts_entries);
    end_box(out, stts_p);

    /* ctts (if present) */
    if (t->has_ctts && t->ctts) {
        size_t ctts_p = begin_box(out, "ctts");
        put32(out, t->ctts_signed ? 0x01000000u : 0u);
        size_t ctts_cnt_pos = out->len;
        put32(out, 0);
        uint32_t ctts_entries = 0;
        i = s0;
        while (i < s1) {
            int32_t c = t->ctts[i];
            uint32_t run = 1;
            while (i + run < s1 && t->ctts[i + run] == c)
                run++;
            put32(out, run);
            put32(out, (uint32_t)c);
            ctts_entries++;
            i += run;
        }
        wr32((uint8_t *)out->data + ctts_cnt_pos, ctts_entries);
        end_box(out, ctts_p);
    }

    /* stss (rebased 1-based keyframes) */
    if (t->is_video && t->sync && t->sync_count > 0) {
        size_t stss_p = begin_box(out, "stss");
        put32(out, 0);
        size_t stss_cnt_pos = out->len;
        put32(out, 0);
        uint32_t kcnt = 0;
        for (uint32_t j = 0; j < t->sync_count; j++) {
            uint32_t s = t->sync[j]; /* 1-based */
            if (s >= s0 + 1u && s <= s1) {
                put32(out, s - s0);
                kcnt++;
            }
        }
        if (kcnt == 0) {
            put32(out, 1u);
            kcnt = 1;
        }
        wr32((uint8_t *)out->data + stss_cnt_pos, kcnt);
        end_box(out, stss_p);
    }

    /* stsc: 1 sample per chunk (simple, exact, tiny) */
    size_t stsc_p = begin_box(out, "stsc");
    put32(out, 0);
    put32(out, 1u);
    put32(out, 1u);
    put32(out, 1u);
    put32(out, 1u);
    end_box(out, stsc_p);

    /* stsz */
    size_t stsz_p = begin_box(out, "stsz");
    put32(out, 0);
    put32(out, 0);
    put32(out, n);
    for (uint32_t k = s0; k < s1; k++)
        put32(out, t->sizes[k]);
    end_box(out, stsz_p);

    /* stco (rebased into [28B hdr + raw slice]) */
    size_t stco_p = begin_box(out, "stco");
    put32(out, 0);
    put32(out, n);
    for (uint32_t k = s0; k < s1; k++) {
        uint64_t rel = (uint64_t)AU_MP4_SELF_MOV_HDR_LEN + (t->offsets[k] - byte_start);
        put32(out, (uint32_t)rel);
    }
    end_box(out, stco_p);

    end_box(out, stbl_p);
    end_box(out, minf_p);
    end_box(out, mdia_p);
    end_box(out, trak_p);
    (void)mvhd_ts;
}

uint8_t *au_mp4_slice_build_moov(const AuMp4SlicePlan *plan, int seg_idx, size_t *out_len)
{
    if (!plan || !plan->ok || seg_idx < 0 || seg_idx >= plan->seg_count || !out_len)
        return NULL;
    *out_len = 0;

    const AuMp4Seg *sg = &plan->segs[seg_idx];
    uint32_t mvhd_ts = plan->mvhd_timescale ? plan->mvhd_timescale : 1000u;
    uint64_t mvhd_dur = 0;
    if (plan->video.present && sg->v_end > sg->v_start) {
        uint64_t vd = 0;
        for (uint32_t i = sg->v_start; i < sg->v_end; i++)
            vd += plan->video.deltas[i];
        mvhd_dur = (vd * (uint64_t)mvhd_ts) / (uint64_t)plan->video.timescale;
    } else if (plan->audio.present && sg->a_end > sg->a_start) {
        uint64_t ad = 0;
        for (uint32_t i = sg->a_start; i < sg->a_end; i++)
            ad += plan->audio.deltas[i];
        mvhd_dur = (ad * (uint64_t)mvhd_ts) / (uint64_t)plan->audio.timescale;
    }

    AuBuf raw;
    au_buf_init(&raw);
    size_t moov_p = begin_box(&raw, "moov");

    /* mvhd (version 0, 108 bytes) */
    size_t mvhd_p = begin_box(&raw, "mvhd");
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, mvhd_ts);
    put32(&raw, (uint32_t)mvhd_dur);
    put32(&raw, 0x00010000u); /* rate 1.0 */
    put16(&raw, 0x0100u);     /* volume 1.0 */
    put_zeros(&raw, 10);
    put32(&raw, 0x00010000u);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0x00010000u);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0x40000000u);
    put_zeros(&raw, 24);
    put32(&raw, 3u); /* next_track_ID */
    end_box(&raw, mvhd_p);

    if (plan->video.present && sg->v_end > sg->v_start)
        emit_trak(&raw, &plan->video, sg->v_start, sg->v_end, sg->byte_start, mvhd_ts, (uint32_t)mvhd_dur);
    if (plan->audio.present && sg->a_end > sg->a_start)
        emit_trak(&raw, &plan->audio, sg->a_start, sg->a_end, sg->byte_start, mvhd_ts, (uint32_t)mvhd_dur);

    end_box(&raw, moov_p);

    /* Run through au_mp4_build_self_mov (+0 offset) to convert mp4a -> QT6 v1 wave+esds */
    size_t qt_len = 0;
    uint8_t *qt_moov = au_mp4_build_self_mov((const uint8_t *)raw.data, raw.len, 0, &qt_len, NULL);
    au_buf_free(&raw);
    if (!qt_moov || qt_len < 16) {
        au_free(qt_moov);
        return NULL;
    }

    if (plan->video.present) {
        size_t rl = 0;
        uint8_t *reord = au_mp4_apply_avc_reorder(qt_moov, qt_len, &rl);
        if (reord && rl >= 16) {
            au_free(qt_moov);
            qt_moov = reord;
            qt_len = rl;
        }
    }

    *out_len = qt_len;
    return qt_moov;
}

/* ---- DASH 'sidx' parser ---- */

bool au_mp4_parse_sidx(const uint8_t *data, size_t len, AuDashSidx *out)
{
    memset(out, 0, sizeof *out);
    if (!data || len < 32)
        return false;

    size_t p = 0;
    bool have_moov = false;
    while (p < len) {
        size_t h = 0, sz = 0;
        if (!box_at(data, p, len, &h, &sz))
            break;
        if (is_type(data + p + 4, "moov")) {
            have_moov = true;
            out->init_end = p + sz;
        } else if (is_type(data + p + 4, "sidx") && have_moov) {
            const uint8_t *sp = data + p + h;
            size_t slen = sz - h;
            if (slen < 24)
                return false;
            uint8_t ver = sp[0];
            uint32_t ts = rd32(sp + 8);
            if (ts == 0)
                return false;
            size_t off = (ver == 0) ? 20u : 28u;
            if (slen < off + 4)
                return false;
            uint64_t first_off = (ver == 0) ? (uint64_t)rd32(sp + 16) : rd64(sp + 20);
            uint16_t ref_cnt = rd16(sp + off + 2);
            off += 4;
            if (ref_cnt == 0 || slen < off + (size_t)ref_cnt * 12u)
                return false;

            out->timescale = ts;
            out->segs = au_calloc((size_t)ref_cnt * sizeof(AuDashSidxSeg));
            out->seg_count = (int)ref_cnt;
            uint64_t cur_off = (uint64_t)(p + sz) + first_off;
            uint64_t cur_pts = 0;
            for (int i = 0; i < (int)ref_cnt; i++) {
                uint32_t w0 = rd32(sp + off + (size_t)i * 12u);
                uint32_t dur = rd32(sp + off + (size_t)i * 12u + 4u);
                uint32_t ref_sz = w0 & 0x7FFFFFFFu;
                out->segs[i].offset = cur_off;
                out->segs[i].size = ref_sz;
                out->segs[i].duration = dur;
                out->segs[i].pts = cur_pts;
                cur_off += ref_sz;
                cur_pts += dur;
            }
            out->ok = true;
            return true;
        }
        p += sz;
    }
    return false;
}

void au_mp4_sidx_free(AuDashSidx *s)
{
    if (!s)
        return;
    au_free(s->segs);
    memset(s, 0, sizeof *s);
}

uint8_t *au_mp4_trim_audio_moov(const uint8_t *moov, size_t moov_len, uint64_t start_ms, uint64_t dur_ms,
                                size_t *out_len)
{
    if (!moov || moov_len < 16 || !out_len)
        return NULL;
    *out_len = 0;

    AuMp4SlicePlan tmp;
    if (!au_mp4_slice_plan_init(&tmp, moov, moov_len, 60) || !tmp.audio.present) {
        au_mp4_slice_plan_free(&tmp);
        return NULL;
    }

    const AuMp4TrackTbl *a = &tmp.audio;
    uint32_t s0 = find_sample_at_time(a, start_ms, 1000u);
    uint32_t s1 = dur_ms > 0 ? find_sample_at_time(a, start_ms + dur_ms, 1000u) : a->sample_count;
    if (s0 >= a->sample_count)
        s0 = a->sample_count > 0 ? a->sample_count - 1u : 0;
    if (s1 <= s0)
        s1 = s0 + 1u;
    if (s1 > a->sample_count)
        s1 = a->sample_count;

    /* Preserve original stco offsets verbatim by setting byte_start = AU_MP4_SELF_MOV_HDR_LEN
     * so emit_trak computes AU_MP4_SELF_MOV_HDR_LEN + (offsets[k] - AU_MP4_SELF_MOV_HDR_LEN) = offsets[k]. */
    uint32_t mvhd_ts = tmp.mvhd_timescale ? tmp.mvhd_timescale : 1000u;
    uint64_t ad = 0;
    for (uint32_t i = s0; i < s1; i++)
        ad += a->deltas[i];
    uint32_t mvhd_dur = (uint32_t)((ad * (uint64_t)mvhd_ts) / (uint64_t)a->timescale);

    AuBuf raw;
    au_buf_init(&raw);
    size_t moov_p = begin_box(&raw, "moov");
    size_t mvhd_p = begin_box(&raw, "mvhd");
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, mvhd_ts);
    put32(&raw, mvhd_dur);
    put32(&raw, 0x00010000u);
    put16(&raw, 0x0100u);
    put_zeros(&raw, 10);
    put32(&raw, 0x00010000u);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0x00010000u);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0);
    put32(&raw, 0x40000000u);
    put_zeros(&raw, 24);
    put32(&raw, 3u);
    end_box(&raw, mvhd_p);

    emit_trak(&raw, a, s0, s1, AU_MP4_SELF_MOV_HDR_LEN, mvhd_ts, mvhd_dur);
    end_box(&raw, moov_p);

    size_t qt_len = 0;
    uint8_t *qt_moov = au_mp4_build_self_mov((const uint8_t *)raw.data, raw.len, 0, &qt_len, NULL);
    au_buf_free(&raw);
    au_mp4_slice_plan_free(&tmp);
    if (!qt_moov || qt_len < 16) {
        au_free(qt_moov);
        return NULL;
    }
    *out_len = qt_len;
    return qt_moov;
}
