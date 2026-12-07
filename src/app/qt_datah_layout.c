/* Portable virtual .mov region mapper for M9DhSource (host-testable). */
#include "qt_datah.h"

#include "media/mp4ref.h"

void m9_virt_layout_init(M9VirtLayout *l, uint64_t trk0_len, uint64_t trk1_len, uint64_t moov_len)
{
    l->track0_len = trk0_len;
    l->track1_len = trk1_len;
    l->moov_off = (uint64_t)AU_MP4_SELF_MOV_HDR_LEN + trk0_len + trk1_len;
    l->moov_len = moov_len;
    l->total_size = l->moov_off + moov_len;
}

M9VirtRegion m9_virt_layout_locate(const M9VirtLayout *l, uint64_t off, uint64_t *rel_off, uint64_t *avail)
{
    if (!l || off >= l->total_size) {
        if (rel_off)
            *rel_off = 0;
        if (avail)
            *avail = 0;
        return M9_REG_EOF;
    }
    if (off < (uint64_t)AU_MP4_SELF_MOV_HDR_LEN) {
        if (rel_off)
            *rel_off = off;
        if (avail)
            *avail = (uint64_t)AU_MP4_SELF_MOV_HDR_LEN - off;
        return M9_REG_HDR;
    }
    uint64_t t0_end = (uint64_t)AU_MP4_SELF_MOV_HDR_LEN + l->track0_len;
    if (off < t0_end) {
        if (rel_off)
            *rel_off = off - (uint64_t)AU_MP4_SELF_MOV_HDR_LEN;
        if (avail)
            *avail = t0_end - off;
        return M9_REG_TRK0;
    }
    uint64_t t1_end = t0_end + l->track1_len;
    if (off < t1_end) {
        if (rel_off)
            *rel_off = off - t0_end;
        if (avail)
            *avail = t1_end - off;
        return M9_REG_TRK1;
    }
    if (rel_off)
        *rel_off = off - l->moov_off;
    if (avail)
        *avail = l->total_size - off;
    return M9_REG_MOOV;
}
