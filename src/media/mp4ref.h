/* Portable MP4 box scanner and QuickTime 6 reference movie (.mov) rewriter.
 *
 * Scans top-level ISO BMFF / MP4 boxes from a streaming HTTP response so
 * Aura can download ONLY the 'moov' box (jumping over 'mdat' with an HTTP
 * Range request when 'mdat' comes first), then rewrites 'moov' into a
 * QuickTime 6 reference movie whose 'dref' entries point at the remote
 * http:// URL and whose ISO AAC 'mp4a' sample descriptions are converted
 * to QuickTime's version-1 'wave'+'esds' layout.
 *
 * H.264 'avc1' + 'avcC' sample descriptions are preserved verbatim so
 * H264 Decoder 1.0 + AVCDecLib (h264-classic) decodes them inside
 * QuickTime 6 on Mac OS 9.
 *
 * Based on the MIT-licensed H264Stream.c / MP4Fix.c transform from
 * smithwicks-red/h264-classic. */
#ifndef AURA_MEDIA_MP4REF_H
#define AURA_MEDIA_MP4REF_H

#include "core/core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    AU_MP4_MORE = 0,       /* feed more bytes from the current stream */
    AU_MP4_NEED_RANGE = 1, /* skip forward: reopen stream at Range: bytes=next_offset- */
    AU_MP4_HAVE_MOOV = 2,  /* complete raw 'moov' box is ready in scan->moov */
    AU_MP4_ERROR = -1      /* not an MP4, truncated, or exceeds limits */
} AuMp4ScanStatus;

typedef struct AuMp4MoovScan {
    uint64_t pos;         /* current byte offset in the remote file */
    uint64_t box_end;     /* end offset of the box currently being skipped/read */
    uint64_t next_offset; /* target offset when AU_MP4_NEED_RANGE is returned */
    uint64_t total_size;  /* optional Content-Length from HTTP response (0 if unknown) */
    uint8_t hdr[16];      /* partial top-level box header */
    size_t hdr_len;       /* bytes currently in hdr[] */
    size_t hdr_need;      /* 8 or 16 */
    int state;            /* internal parser state */
    int boxes_seen;       /* guard against malicious zero-progress streams */
    bool is_mov_hint;     /* saw ftyp brand 'qt  ' */
    AuBuf moov;           /* collected raw 'moov' box (including its 8/16-byte header) */
    uint64_t moov_target; /* expected byte length of moov */

    /* Fragmented DASH MP4 ('mvex' + 'moof'/'trun') flattening state */
    bool dash_mode;
    bool sequential_mode; /* skip mdat in-stream instead of returning AU_MP4_NEED_RANGE */
    uint32_t dash_track_id;
    uint32_t dash_trex_dur;
    uint32_t dash_trex_size;
    uint32_t dash_trex_flags;
    uint32_t dash_mvhd_ts;
    uint32_t dash_mdhd_ts;
    AuBuf frag;           /* current 'moof' box bytes */
    uint64_t frag_pos;    /* remote byte offset where current 'moof' started */
    uint64_t frag_target; /* expected byte length of current 'moof' */

    /* Streaming WebM / Matroska Opus ('A_OPUS') state */
    bool webm_mode;
    int webm_state;
    uint32_t webm_elem_id;
    uint64_t webm_elem_size;
    uint64_t webm_elem_rem;
    uint8_t webm_vint[8];
    size_t webm_vint_len;
    size_t webm_vint_need;
    uint8_t webm_leaf[256];
    size_t webm_leaf_len;
    uint32_t webm_cur_track;
    uint32_t webm_cur_type;
    bool webm_cur_is_opus;
    uint8_t webm_cur_priv[64];
    size_t webm_cur_priv_len;
    uint32_t webm_cur_ch;
    uint32_t webm_opus_track;
    uint8_t webm_opus_priv[64];
    size_t webm_opus_priv_len;
    uint32_t webm_opus_ch;
    uint8_t webm_blk[24];
    size_t webm_blk_len;
    uint64_t webm_blk_start;

    /* Optional pure-packet sink for WebM Opus: when non-NULL, strips all EBML
     * framing and emits contiguous Opus packets grouped into ~1s (50-sample)
     * QuickTime chunks starting at byte 0 of the emitted payload stream. */
    void (*webm_pkt_write)(void *ctx, const uint8_t *data, size_t len);
    void *webm_pkt_ctx;
    uint64_t webm_pkt_out_pos;
    uint32_t webm_chunk_samples;
    bool webm_emit_payload;

    /* Shared flattened sample tables (DASH MP4 chunks / WebM Opus packets) */
    AuBuf chunk_offs;     /* array of uint32_t remote file offsets */
    AuBuf chunk_counts;   /* array of uint32_t sample counts per chunk */
    AuBuf sample_sizes;   /* array of uint32_t per-sample byte sizes */
    AuBuf stts_runs;      /* array of {uint32_t count, uint32_t delta} */
    AuBuf ctts_runs;      /* array of {uint32_t count, uint32_t offset} */
    AuBuf sync_samples;   /* array of 1-based uint32_t keyframe indices */
    bool has_ctts;
    bool ctts_signed;
    bool has_non_sync;
    uint32_t sample_count;
    uint64_t total_dur;

    char error[128];
} AuMp4MoovScan;

typedef struct AuMp4RefInfo {
    int dref_count;
    int audio_converted;
    int heaac_downgraded;
    int iods_dropped;
    int width;  /* visual track width in pixels, or 0 if unknown */
    int height; /* visual track height in pixels, or 0 if unknown */
} AuMp4RefInfo;

/* Starts or resets a top-level box scan beginning at remote byte offset start_pos. */
void au_mp4_scan_init(AuMp4MoovScan *s, uint64_t start_pos);
/* Continues scanning after opening a new HTTP Range response at range_start. */
void au_mp4_scan_seek(AuMp4MoovScan *s, uint64_t range_start);
/* Releases internal buffers owned by the scanner. */
void au_mp4_scan_free(AuMp4MoovScan *s);

/* Feeds a chunk of HTTP response body bytes into the scanner. */
AuMp4ScanStatus au_mp4_scan_feed(AuMp4MoovScan *s, const uint8_t *data, size_t len);
/* Signals end-of-stream on the current HTTP response (resolves size==0 boxes). */
AuMp4ScanStatus au_mp4_scan_eof(AuMp4MoovScan *s);

/* Rewrites a raw 'moov' box into a QuickTime 6 reference movie (.mov)
 * pointing at stream_url. Returns an au_alloc()-allocated buffer of *out_len
 * bytes, or NULL on error. info may be NULL. */
uint8_t *au_mp4_build_ref_mov(const uint8_t *moov, size_t moov_len, const char *stream_url, size_t *out_len,
                              AuMp4RefInfo *info);

/* Header size prepended before raw media bytes in a self-contained QuickTime 6
 * .mov: 20-byte 'ftyp'('qt  ') + 8-byte 'mdat' header = 28 bytes. */
#define AU_MP4_SELF_MOV_HDR_LEN 28u

/* Writes the 28-byte 'ftyp'('qt  ') + 'mdat' header for a self-contained .mov
 * whose 'mdat' payload holds mdat_payload_len bytes of raw media data. */
void au_mp4_write_self_mov_hdr(uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN], uint32_t mdat_payload_len);

/* Rewrites a raw 'moov' box into a self-contained QuickTime 6 'moov' box
 * (dref url flags=1, stco/co64 chunk offsets shifted by +mdat_data_off,
 * QuickTime v1 mp4a/Opus audio descriptions). Appending this after the
 * 28-byte header + raw media bytes produces an offline QuickTime 6 .mov. */
uint8_t *au_mp4_build_self_mov(const uint8_t *moov, size_t moov_len, uint64_t mdat_data_off, size_t *out_len,
                               AuMp4RefInfo *info);

/* Merges two self-contained QuickTime 6 'moov' boxes (e.g. H.264 video + AAC
 * audio whose chunk offsets already point into one combined 'mdat') into a
 * single 2-track QuickTime 6 'moov' box. Returns au_alloc()'d buffer or NULL. */
uint8_t *au_mp4_merge_two_moovs(const uint8_t *primary_moov, size_t primary_len, const uint8_t *secondary_moov,
                                size_t secondary_len, size_t *out_len);

/* Runs H.264 Classic's B-frame reorder transform (AVCReorder) on a flattened
 * QuickTime 6 'moov' so QuickTime 6 + H.264 Classic 1.1 displays B-frames in
 * smooth presentation order via the 'rdly' atom. Returns a new au_alloc()'d
 * moov when rewritten, or NULL when unchanged / not applicable. */
uint8_t *au_mp4_apply_avc_reorder(const uint8_t *moov, size_t moov_len, size_t *out_len);

/* Returns true when mime or url looks like an MP4/MOV video Aura can stream
 * through QuickTime 6. */
bool au_mp4_is_video_type(const char *mime, const char *url);

#endif
