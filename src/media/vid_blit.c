/* Fast integer BT.601 YUV420 -> Mac RGB555 (16-bit) & xRGB8888 (32-bit) blitter.
 *
 * Optimized for PowerPC G3/G4:
 *   - Pre-shifted BT.601 tables (zero inner-loop shifts, zero clip offset adds).
 *   - 32-bit word-packed stores (2 RGB555 pixels per store) on the 1:1 2x2 path. */
#include "vid_blit.h"

#include <stdbool.h>
#include <stdint.h>

static bool g_blit_ready = false;
static int32_t g_y_tab[256];
static int32_t g_cr_r[256];
static int32_t g_cr_g[256];
static int32_t g_cb_g[256];
static int32_t g_cb_b[256];

/* Clamped lookup tables indexed by (y_pre + delta) covering [-384, +639] -> [0, 255] */
static uint8_t g_clip8[1024];
static uint32_t g_clip8_r[1024]; /* c << 16 */
static uint32_t g_clip8_g[1024]; /* c << 8 */
static uint16_t g_clip5_r[1024]; /* (c >> 3) << 10 */
static uint16_t g_clip5_g[1024]; /* (c >> 3) << 5 */
static uint16_t g_clip5_b[1024]; /* (c >> 3) */

enum { kClipOff = 384 };

static int32_t div256_round(int32_t x)
{
    return (x >= 0) ? ((x + 128) >> 8) : -(((-x) + 128) >> 8);
}

void vid_blit_init(void)
{
    if (g_blit_ready)
        return;
    for (int i = 0; i < 256; i++) {
        g_y_tab[i] = div256_round((i - 16) * 298) + kClipOff;
        g_cr_r[i] = div256_round((i - 128) * 409);
        g_cr_g[i] = div256_round((i - 128) * (-208));
        g_cb_g[i] = div256_round((i - 128) * (-100));
        g_cb_b[i] = div256_round((i - 128) * 516);
    }
    for (int i = 0; i < 1024; i++) {
        int v = i - kClipOff;
        if (v < 0)
            v = 0;
        else if (v > 255)
            v = 255;
        g_clip8[i] = (uint8_t)v;
        g_clip8_r[i] = (uint32_t)v << 16;
        g_clip8_g[i] = (uint32_t)v << 8;
        uint16_t c5 = (uint16_t)(v >> 3);
        g_clip5_r[i] = (uint16_t)(c5 << 10);
        g_clip5_g[i] = (uint16_t)(c5 << 5);
        g_clip5_b[i] = c5;
    }
    g_blit_ready = true;
}

void vid_blit_rgb16(const VidFrame *f, uint16_t *dst, int dst_stride_bytes, int dst_w, int dst_h)
{
    if (!f || !f->y || !f->u || !f->v || !dst || dst_w <= 0 || dst_h <= 0 || f->width <= 0 || f->height <= 0 ||
        f->y_stride < f->width || f->uv_stride < (f->width >> 1) || dst_stride_bytes < dst_w * 2)
        return;
    if (!g_blit_ready)
        vid_blit_init();

    const int32_t *ytab = g_y_tab;
    const int32_t *crr = g_cr_r;
    const int32_t *crg = g_cr_g;
    const int32_t *cbg = g_cb_g;
    const int32_t *cbb = g_cb_b;
    const uint16_t *cr5 = g_clip5_r;
    const uint16_t *cg5 = g_clip5_g;
    const uint16_t *cb5 = g_clip5_b;

    int dst_step = dst_stride_bytes >> 1;

    /* Fast 1:1 2x2 unrolled path: zero shifts, shared chroma, 32-bit word stores on aligned rows */
    if (dst_w == f->width && dst_h == f->height) {
        int w2 = dst_w & ~1;
        int h2 = dst_h & ~1;
        bool word_ok = ((((uintptr_t)dst) & 3u) == 0 && (dst_stride_bytes & 3) == 0);
        for (int y = 0; y < h2; y += 2) {
            const uint8_t *y0 = f->y + y * f->y_stride;
            const uint8_t *y1 = y0 + f->y_stride;
            const uint8_t *up = f->u + (y >> 1) * f->uv_stride;
            const uint8_t *vp = f->v + (y >> 1) * f->uv_stride;
            uint16_t *d0 = dst + y * dst_step;
            uint16_t *d1 = d0 + dst_step;

            if (word_ok) {
                uint32_t *dw0 = (uint32_t *)d0;
                uint32_t *dw1 = (uint32_t *)d1;
                int pairs = w2 >> 1;
                for (int px = 0; px < pairs; px++) {
                    int cb = up[px];
                    int cr = vp[px];
                    int dr = crr[cr];
                    int dg = cbg[cb] + crg[cr];
                    int db = cbb[cb];

                    int x = px << 1;
                    int ya = ytab[y0[x]];
                    int yb = ytab[y0[x + 1]];
                    uint32_t p0 = (uint32_t)(cr5[ya + dr] | cg5[ya + dg] | cb5[ya + db]);
                    uint32_t p1 = (uint32_t)(cr5[yb + dr] | cg5[yb + dg] | cb5[yb + db]);
#if defined(__BIG_ENDIAN__) || defined(__powerpc__) || defined(__ppc__)
                    dw0[px] = (p0 << 16) | p1;
#else
                    dw0[px] = p0 | (p1 << 16);
#endif

                    int yc = ytab[y1[x]];
                    int yd = ytab[y1[x + 1]];
                    uint32_t p2 = (uint32_t)(cr5[yc + dr] | cg5[yc + dg] | cb5[yc + db]);
                    uint32_t p3 = (uint32_t)(cr5[yd + dr] | cg5[yd + dg] | cb5[yd + db]);
#if defined(__BIG_ENDIAN__) || defined(__powerpc__) || defined(__ppc__)
                    dw1[px] = (p2 << 16) | p3;
#else
                    dw1[px] = p2 | (p3 << 16);
#endif
                }
            } else {
                for (int x = 0; x < w2; x += 2) {
                    int cb = up[x >> 1];
                    int cr = vp[x >> 1];
                    int dr = crr[cr];
                    int dg = cbg[cb] + crg[cr];
                    int db = cbb[cb];

                    int ya = ytab[y0[x]];
                    d0[x] = (uint16_t)(cr5[ya + dr] | cg5[ya + dg] | cb5[ya + db]);
                    int yb = ytab[y0[x + 1]];
                    d0[x + 1] = (uint16_t)(cr5[yb + dr] | cg5[yb + dg] | cb5[yb + db]);
                    int yc = ytab[y1[x]];
                    d1[x] = (uint16_t)(cr5[yc + dr] | cg5[yc + dg] | cb5[yc + db]);
                    int yd = ytab[y1[x + 1]];
                    d1[x + 1] = (uint16_t)(cr5[yd + dr] | cg5[yd + dg] | cb5[yd + db]);
                }
            }
        }
        return;
    }

    /* Fast nearest-neighbor scaled path (used only when downscaling into small preview box) */
    uint32_t x_step = ((uint32_t)f->width << 16) / (uint32_t)dst_w;
    uint32_t y_step = ((uint32_t)f->height << 16) / (uint32_t)dst_h;
    uint32_t sy_fp = 0;
    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= f->height)
            sy = f->height - 1;
        const uint8_t *yp = f->y + sy * f->y_stride;
        const uint8_t *up = f->u + (sy >> 1) * f->uv_stride;
        const uint8_t *vp = f->v + (sy >> 1) * f->uv_stride;
        uint16_t *dp = dst + y * dst_step;
        uint32_t sx_fp = 0;
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(sx_fp >> 16);
            if (sx >= f->width)
                sx = f->width - 1;
            int cb = up[sx >> 1];
            int cr = vp[sx >> 1];
            int yv = ytab[yp[sx]];
            dp[x] = (uint16_t)(cr5[yv + crr[cr]] | cg5[yv + cbg[cb] + crg[cr]] | cb5[yv + cbb[cb]]);
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }
}

void vid_blit_rgb32(const VidFrame *f, uint32_t *dst, int dst_stride_bytes, int dst_w, int dst_h)
{
    if (!f || !f->y || !f->u || !f->v || !dst || dst_w <= 0 || dst_h <= 0 || f->width <= 0 || f->height <= 0 ||
        f->y_stride < f->width || f->uv_stride < (f->width >> 1) || dst_stride_bytes < dst_w * 4)
        return;
    if (!g_blit_ready)
        vid_blit_init();

    const int32_t *ytab = g_y_tab;
    const int32_t *crr = g_cr_r;
    const int32_t *crg = g_cr_g;
    const int32_t *cbg = g_cb_g;
    const int32_t *cbb = g_cb_b;
    const uint8_t *c8 = g_clip8;
    const uint32_t *c8r = g_clip8_r;
    const uint32_t *c8g = g_clip8_g;

    int dst_step = dst_stride_bytes >> 2;

    if (dst_w == f->width && dst_h == f->height) {
        int w2 = dst_w & ~1;
        int h2 = dst_h & ~1;
        for (int y = 0; y < h2; y += 2) {
            const uint8_t *y0 = f->y + y * f->y_stride;
            const uint8_t *y1 = y0 + f->y_stride;
            const uint8_t *up = f->u + (y >> 1) * f->uv_stride;
            const uint8_t *vp = f->v + (y >> 1) * f->uv_stride;
            uint32_t *d0 = dst + y * dst_step;
            uint32_t *d1 = d0 + dst_step;

            for (int x = 0; x < w2; x += 2) {
                int cb = up[x >> 1];
                int cr = vp[x >> 1];
                int dr = crr[cr];
                int dg = cbg[cb] + crg[cr];
                int db = cbb[cb];

                int ya = ytab[y0[x]];
                d0[x] = c8r[ya + dr] | c8g[ya + dg] | (uint32_t)c8[ya + db];

                int yb = ytab[y0[x + 1]];
                d0[x + 1] = c8r[yb + dr] | c8g[yb + dg] | (uint32_t)c8[yb + db];

                int yc = ytab[y1[x]];
                d1[x] = c8r[yc + dr] | c8g[yc + dg] | (uint32_t)c8[yc + db];

                int yd = ytab[y1[x + 1]];
                d1[x + 1] = c8r[yd + dr] | c8g[yd + dg] | (uint32_t)c8[yd + db];
            }
        }
        return;
    }

    uint32_t x_step = ((uint32_t)f->width << 16) / (uint32_t)dst_w;
    uint32_t y_step = ((uint32_t)f->height << 16) / (uint32_t)dst_h;
    uint32_t sy_fp = 0;
    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= f->height)
            sy = f->height - 1;
        const uint8_t *yp = f->y + sy * f->y_stride;
        const uint8_t *up = f->u + (sy >> 1) * f->uv_stride;
        const uint8_t *vp = f->v + (sy >> 1) * f->uv_stride;
        uint32_t *dp = dst + y * dst_step;
        uint32_t sx_fp = 0;
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(sx_fp >> 16);
            if (sx >= f->width)
                sx = f->width - 1;
            int cb = up[sx >> 1];
            int cr = vp[sx >> 1];
            int yv = ytab[yp[sx]];
            dp[x] = c8r[yv + crr[cr]] | c8g[yv + cbg[cb] + crg[cr]] | (uint32_t)c8[yv + cbb[cb]];
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }
}

void vid_blit_uyvy(const VidFrame *f, uint8_t *dst, int dst_stride_bytes, bool yuv2_mode)
{
    if (!f || !f->y || !f->u || !f->v || !dst || f->width <= 0 || f->height <= 0 || f->y_stride < f->width ||
        f->uv_stride < (f->width >> 1) || dst_stride_bytes < f->width * 2)
        return;

    int w2 = f->width & ~1;
    int h2 = f->height & ~1;
    int pairs = w2 >> 1;
    bool word_ok = ((((uintptr_t)dst) & 3u) == 0 && (dst_stride_bytes & 3) == 0);

    for (int y = 0; y < h2; y += 2) {
        const uint8_t *y0 = f->y + y * f->y_stride;
        const uint8_t *y1 = y0 + f->y_stride;
        const uint8_t *up = f->u + (y >> 1) * f->uv_stride;
        const uint8_t *vp = f->v + (y >> 1) * f->uv_stride;
        uint8_t *d0 = dst + y * dst_stride_bytes;
        uint8_t *d1 = d0 + dst_stride_bytes;

        if (word_ok) {
            uint32_t *dw0 = (uint32_t *)d0;
            uint32_t *dw1 = (uint32_t *)d1;
            if (!yuv2_mode) {
                /* '2vuy': Cb Y0 Cr Y1 — 4-pixel word-load unrolled path when Y rows are 4-byte aligned */
                const uint8_t *py0 = y0;
                const uint8_t *py1 = y1;
                int px = 0;
#if defined(__BIG_ENDIAN__) || defined(__powerpc__) || defined(__ppc__)
                if ((((uintptr_t)py0 | (uintptr_t)py1) & 3u) == 0) {
                    const uint32_t *wy0 = (const uint32_t *)py0;
                    const uint32_t *wy1 = (const uint32_t *)py1;
                    int quads = pairs >> 1;
                    bool dcbz_ok = ((((uintptr_t)dw0 | (uintptr_t)dw1) & 31u) == 0);
                    bool uv_word_ok = ((((uintptr_t)up | (uintptr_t)vp) & 3u) == 0);
                    int q = 0;
                    /* 16-pixel (32-byte cache line) unrolled PPC G3/G4 loop with dcbz + dcbt +
                     * 32-bit U/V word loads to eliminate write-allocate misses & cut chroma loads 4x. */
                    if (dcbz_ok && uv_word_ok) {
                        const uint32_t *wu = (const uint32_t *)up;
                        const uint32_t *wv = (const uint32_t *)vp;
                        int lines32 = quads >> 2;
                        for (int cl = 0; cl < lines32; cl++) {
                            uint32_t *o0 = dw0 + px;
                            uint32_t *o1 = dw1 + px;
#if defined(__powerpc__) || defined(__ppc__)
                            __asm__ __volatile__("dcbz 0, %0" : : "r"(o0) : "memory");
                            __asm__ __volatile__("dcbz 0, %0" : : "r"(o1) : "memory");
                            if (cl + 1 < lines32) {
                                __asm__ __volatile__("dcbt 0, %0" : : "r"(wy0 + q + 4));
                                __asm__ __volatile__("dcbt 0, %0" : : "r"(wy1 + q + 4));
                            }
#endif
                            /* Half 0: pixels 0..7 (4 chroma pairs from 1 word of U and 1 word of V) */
                            uint32_t u4 = wu[cl * 2];
                            uint32_t v4 = wv[cl * 2];
                            uint32_t uv0 = (u4 & 0xFF000000u) | ((v4 >> 16) & 0x0000FF00u);
                            uint32_t uv1 = ((u4 << 8) & 0xFF000000u) | ((v4 >> 8) & 0x0000FF00u);
                            uint32_t uv2 = ((u4 << 16) & 0xFF000000u) | (v4 & 0x0000FF00u);
                            uint32_t uv3 = (u4 << 24) | ((v4 << 8) & 0x0000FF00u);
                            uint32_t ya0 = wy0[q];
                            uint32_t ya1 = wy0[q + 1];
                            uint32_t yb0 = wy1[q];
                            uint32_t yb1 = wy1[q + 1];
                            o0[0] = uv0 | ((ya0 >> 8) & 0x00FF0000u) | ((ya0 >> 16) & 0x000000FFu);
                            o0[1] = uv1 | ((ya0 << 8) & 0x00FF0000u) | (ya0 & 0x000000FFu);
                            o0[2] = uv2 | ((ya1 >> 8) & 0x00FF0000u) | ((ya1 >> 16) & 0x000000FFu);
                            o0[3] = uv3 | ((ya1 << 8) & 0x00FF0000u) | (ya1 & 0x000000FFu);
                            o1[0] = uv0 | ((yb0 >> 8) & 0x00FF0000u) | ((yb0 >> 16) & 0x000000FFu);
                            o1[1] = uv1 | ((yb0 << 8) & 0x00FF0000u) | (yb0 & 0x000000FFu);
                            o1[2] = uv2 | ((yb1 >> 8) & 0x00FF0000u) | ((yb1 >> 16) & 0x000000FFu);
                            o1[3] = uv3 | ((yb1 << 8) & 0x00FF0000u) | (yb1 & 0x000000FFu);

                            /* Half 1: pixels 8..15 */
                            u4 = wu[cl * 2 + 1];
                            v4 = wv[cl * 2 + 1];
                            uv0 = (u4 & 0xFF000000u) | ((v4 >> 16) & 0x0000FF00u);
                            uv1 = ((u4 << 8) & 0xFF000000u) | ((v4 >> 8) & 0x0000FF00u);
                            uv2 = ((u4 << 16) & 0xFF000000u) | (v4 & 0x0000FF00u);
                            uv3 = (u4 << 24) | ((v4 << 8) & 0x0000FF00u);
                            ya0 = wy0[q + 2];
                            ya1 = wy0[q + 3];
                            yb0 = wy1[q + 2];
                            yb1 = wy1[q + 3];
                            o0[4] = uv0 | ((ya0 >> 8) & 0x00FF0000u) | ((ya0 >> 16) & 0x000000FFu);
                            o0[5] = uv1 | ((ya0 << 8) & 0x00FF0000u) | (ya0 & 0x000000FFu);
                            o0[6] = uv2 | ((ya1 >> 8) & 0x00FF0000u) | ((ya1 >> 16) & 0x000000FFu);
                            o0[7] = uv3 | ((ya1 << 8) & 0x00FF0000u) | (ya1 & 0x000000FFu);
                            o1[4] = uv0 | ((yb0 >> 8) & 0x00FF0000u) | ((yb0 >> 16) & 0x000000FFu);
                            o1[5] = uv1 | ((yb0 << 8) & 0x00FF0000u) | (yb0 & 0x000000FFu);
                            o1[6] = uv2 | ((yb1 >> 8) & 0x00FF0000u) | ((yb1 >> 16) & 0x000000FFu);
                            o1[7] = uv3 | ((yb1 << 8) & 0x00FF0000u) | (yb1 & 0x000000FFu);

                            q += 4;
                            px += 8;
                        }
                    } else if (dcbz_ok) {
                        int lines32 = quads >> 2;
                        for (int cl = 0; cl < lines32; cl++) {
                            uint32_t *o0 = dw0 + px;
                            uint32_t *o1 = dw1 + px;
#if defined(__powerpc__) || defined(__ppc__)
                            __asm__ __volatile__("dcbz 0, %0" : : "r"(o0) : "memory");
                            __asm__ __volatile__("dcbz 0, %0" : : "r"(o1) : "memory");
#endif
                            for (int j = 0; j < 4; j++, q++, px += 2) {
                                uint32_t uv0 = ((uint32_t)up[px] << 24) | ((uint32_t)vp[px] << 8);
                                uint32_t uv1 = ((uint32_t)up[px + 1] << 24) | ((uint32_t)vp[px + 1] << 8);
                                uint32_t y4a = wy0[q];
                                o0[j * 2] = uv0 | ((y4a >> 8) & 0x00FF0000u) | ((y4a >> 16) & 0x000000FFu);
                                o0[j * 2 + 1] = uv1 | ((y4a << 8) & 0x00FF0000u) | (y4a & 0x000000FFu);
                                uint32_t y4b = wy1[q];
                                o1[j * 2] = uv0 | ((y4b >> 8) & 0x00FF0000u) | ((y4b >> 16) & 0x000000FFu);
                                o1[j * 2 + 1] = uv1 | ((y4b << 8) & 0x00FF0000u) | (y4b & 0x000000FFu);
                            }
                        }
                    }
                    for (; q < quads; q++) {
                        uint32_t u0 = up[px];
                        uint32_t v0 = vp[px];
                        uint32_t u1 = up[px + 1];
                        uint32_t v1 = vp[px + 1];
                        uint32_t uv0 = (u0 << 24) | (v0 << 8);
                        uint32_t uv1 = (u1 << 24) | (v1 << 8);

                        uint32_t y4a = wy0[q];
                        dw0[px] = uv0 | ((y4a >> 8) & 0x00FF0000u) | ((y4a >> 16) & 0x000000FFu);
                        dw0[px + 1] = uv1 | ((y4a << 8) & 0x00FF0000u) | (y4a & 0x000000FFu);

                        uint32_t y4b = wy1[q];
                        dw1[px] = uv0 | ((y4b >> 8) & 0x00FF0000u) | ((y4b >> 16) & 0x000000FFu);
                        dw1[px + 1] = uv1 | ((y4b << 8) & 0x00FF0000u) | (y4b & 0x000000FFu);
                        px += 2;
                    }
                    py0 += px << 1;
                    py1 += px << 1;
                }
#endif
                for (; px < pairs; px++) {
                    uint32_t u = up[px];
                    uint32_t v = vp[px];
#if defined(__BIG_ENDIAN__) || defined(__powerpc__) || defined(__ppc__)
                    uint32_t uv = (u << 24) | (v << 8);
                    dw0[px] = uv | ((uint32_t)py0[0] << 16) | (uint32_t)py0[1];
                    dw1[px] = uv | ((uint32_t)py1[0] << 16) | (uint32_t)py1[1];
#else
                    uint32_t uv = u | (v << 16);
                    dw0[px] = uv | ((uint32_t)py0[0] << 8) | ((uint32_t)py0[1] << 24);
                    dw1[px] = uv | ((uint32_t)py1[0] << 8) | ((uint32_t)py1[1] << 24);
#endif
                    py0 += 2;
                    py1 += 2;
                }
            } else {
                /* 'yuv2': Y0 (Cb^0x80) Y1 (Cr^0x80) */
                const uint8_t *py0 = y0;
                const uint8_t *py1 = y1;
                for (int px = 0; px < pairs; px++) {
                    uint32_t u = (uint32_t)up[px] ^ 0x80u;
                    uint32_t v = (uint32_t)vp[px] ^ 0x80u;
#if defined(__BIG_ENDIAN__) || defined(__powerpc__) || defined(__ppc__)
                    uint32_t uv = (u << 16) | v;
                    dw0[px] = uv | ((uint32_t)py0[0] << 24) | ((uint32_t)py0[1] << 8);
                    dw1[px] = uv | ((uint32_t)py1[0] << 24) | ((uint32_t)py1[1] << 8);
#else
                    uint32_t uv = (u << 8) | (v << 24);
                    dw0[px] = uv | (uint32_t)py0[0] | ((uint32_t)py0[1] << 16);
                    dw1[px] = uv | (uint32_t)py1[0] | ((uint32_t)py1[1] << 16);
#endif
                    py0 += 2;
                    py1 += 2;
                }
            }
        } else {
            for (int px = 0; px < pairs; px++) {
                uint8_t u = up[px];
                uint8_t v = vp[px];
                int x = px << 1;
                int o = px << 2;
                if (!yuv2_mode) {
                    d0[o] = u;
                    d0[o + 1] = y0[x];
                    d0[o + 2] = v;
                    d0[o + 3] = y0[x + 1];
                    d1[o] = u;
                    d1[o + 1] = y1[x];
                    d1[o + 2] = v;
                    d1[o + 3] = y1[x + 1];
                } else {
                    u ^= 0x80u;
                    v ^= 0x80u;
                    d0[o] = y0[x];
                    d0[o + 1] = u;
                    d0[o + 2] = y0[x + 1];
                    d0[o + 3] = v;
                    d1[o] = y1[x];
                    d1[o + 1] = u;
                    d1[o + 2] = y1[x + 1];
                    d1[o + 3] = v;
                }
            }
        }
    }
}
