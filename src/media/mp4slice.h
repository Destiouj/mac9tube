/* Portable MP4 keyframe segment slicer & DASH 'sidx' parser for Mac9Tube.
 *
 * Enables 100% local, zero-HDD, zero-loopback progressive RAM streaming on
 * Mac OS 9 QuickTime 6 (via NewMovieFromDataRef + HandleDataHandlerSubType):
 *   1. Progressive MP4 (e.g. YouTube 360p muxed itag 18): parses the initial
 *      ~100 KB 'moov' box once, plans ~15s keyframe-aligned byte ranges, and
 *      builds standalone QuickTime 6 'moov' boxes per segment.
 *   2. Fragmented DASH MP4 (e.g. YouTube itag 140 M4A, 133/134/135/136):
 *      parses the tiny ~300 B 'sidx' box from the first 4 KB to get exact
 *      byte offsets and durations of every ~5-10s fragment. */
#ifndef AURA_MEDIA_MP4SLICE_H
#define AURA_MEDIA_MP4SLICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Progressive MP4 keyframe segment planner ---- */

typedef struct AuMp4TrackTbl {
    bool present;
    bool is_video;
    uint32_t track_id;
    uint32_t timescale;
    uint64_t duration;
    uint32_t width_fp;  /* 16.16 fixed point from tkhd */
    uint32_t height_fp; /* 16.16 fixed point from tkhd */
    uint8_t *stsd;      /* raw 'stsd' box (including 8-byte header) */
    size_t stsd_len;

    uint32_t sample_count;
    uint64_t *offsets;  /* [sample_count] remote file byte offsets */
    uint32_t *sizes;    /* [sample_count] byte sizes */
    uint32_t *deltas;   /* [sample_count] decoding duration per sample */
    uint64_t *dts;      /* [sample_count] cumulative decoding timestamp */
    int32_t *ctts;      /* [sample_count] optional composition offset (NULL if absent) */
    bool has_ctts;
    bool ctts_signed;
    uint32_t *sync;     /* 1-based keyframe sample numbers (NULL if all sync) */
    uint32_t sync_count;
} AuMp4TrackTbl;

typedef struct AuMp4Seg {
    uint32_t v_start, v_end; /* half-open video sample range [v_start, v_end) */
    uint32_t a_start, a_end; /* half-open audio sample range [a_start, a_end) */
    uint64_t byte_start;     /* inclusive remote byte offset to fetch */
    uint64_t byte_end;       /* exclusive remote byte offset to fetch */
    uint32_t dur_ms;         /* approximate segment duration in milliseconds */
} AuMp4Seg;

typedef struct AuMp4SlicePlan {
    bool ok;
    uint32_t mvhd_timescale;
    AuMp4TrackTbl video;
    AuMp4TrackTbl audio;
    AuMp4Seg *segs;
    int seg_count;
    int width;
    int height;
} AuMp4SlicePlan;

/* Parses a non-fragmented 'moov' box and plans keyframe-aligned segments of
 * roughly target_sec seconds (clamped to [5, 60]). Returns true on success. */
bool au_mp4_slice_plan_init(AuMp4SlicePlan *plan, const uint8_t *moov, size_t moov_len, uint32_t target_sec);
void au_mp4_slice_plan_free(AuMp4SlicePlan *plan);

/* Builds a QuickTime 6 self-contained 'moov' box for segment seg_idx whose
 * sample chunk offsets are rebased for a .mov laid out as:
 *   [28-byte ftyp+mdat hdr] [raw bytes from byte_start..byte_end] [this moov]
 * Converts mp4a to QuickTime v1 wave+esds and applies AVCReorder for video. */
uint8_t *au_mp4_slice_build_moov(const AuMp4SlicePlan *plan, int seg_idx, size_t *out_len);

/* ---- Fragmented DASH 'sidx' segment index parser ---- */

typedef struct AuDashSidxSeg {
    uint64_t offset;   /* byte offset in remote file */
    uint32_t size;     /* byte size of this (moof+mdat) subsegment */
    uint32_t duration; /* duration in sidx timescale ticks */
    uint64_t pts;      /* cumulative start time in sidx timescale ticks */
} AuDashSidxSeg;

typedef struct AuDashSidx {
    bool ok;
    uint32_t timescale;
    uint64_t init_end; /* end of ftyp+moov init segment (bytes to feed before each fragment) */
    AuDashSidxSeg *segs;
    int seg_count;
} AuDashSidx;

/* Parses top-level boxes (ftyp, moov, sidx) from the first few KB of a DASH
 * MP4/M4A stream. Returns true when both init moov and sidx were found. */
bool au_mp4_parse_sidx(const uint8_t *data, size_t len, AuDashSidx *out);
void au_mp4_sidx_free(AuDashSidx *s);

/* Trims a single-track flattened audio self-contained 'moov' to the relative
 * time window [start_ms, start_ms + dur_ms) (in ms from the start of that
 * moov). Keeps existing stco byte offsets intact. Returns au_alloc()'d moov. */
uint8_t *au_mp4_trim_audio_moov(const uint8_t *moov, size_t moov_len, uint64_t start_ms, uint64_t dur_ms,
                                size_t *out_len);

#endif
