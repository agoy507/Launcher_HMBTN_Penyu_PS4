#include "launcher/hmbtn_scaler.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

#ifdef HMBTN_PS4
#include <orbis/libkernel.h>
#define HMBTN_SCALER_USE_ORBIS_THREADS 1
#endif

/* ============================================================================
 *  xBRZ 3x perceptual pixel-art & texture smoothing engine + Bilinear scaler
 *  - Exact 5x5 neighborhood analysis with BT.601 YCbCr perceptual distance
 *  - 4-direction rotation-invariant slope (2:1 shallow/steep, 45-deg, corner)
 *  - SWAR 0x00ff00ff / 0x0000ff00 channel blending (division-free)
 *  - Optional persistent worker threads on PS4 (scePthread) for 60 FPS @ 720p
 * ============================================================================ */

enum {
    BLEND_NONE = 0,
    BLEND_NORMAL = 1,
    BLEND_DOMINANT = 2,
    MAX_WORKERS = 4,
};

typedef enum {
    JOB_NONE = 0,
    JOB_XBRZ_PREPROCESS = 1,
    JOB_XBRZ_SCALE = 2,
    JOB_BILINEAR = 3,
} ScalerJobKind;

typedef struct {
    HmbtnScaler *owner;
    int worker_index;
} WorkerArg;

struct HmbtnScaler {
    int max_src_w;
    int max_src_h;
    uint8_t r_shift;
    uint8_t g_shift;
    uint8_t b_shift;
    uint32_t a_mask;

    uint8_t *blend_info;
    size_t blend_cap;

    /* Cached horizontal bilinear LUT (rebuilt only when src_w/dst_w changes) */
    int bl_lut_src_w;
    int bl_lut_dst_w;
    uint16_t bl_sx0[2048];
    uint16_t bl_sx1[2048];
    uint16_t bl_wx[2048];

    int thread_count; /* total active participants including main thread (1..MAX_WORKERS) */

    /* Current parallel job descriptor */
    ScalerJobKind job_kind;
    const uint32_t *job_src;
    uint32_t *job_dst;
    int job_src_w;
    int job_src_h;
    int job_dst_w;
    int job_dst_h;
    int job_dst_stride;
    int job_total_rows;

#ifdef HMBTN_SCALER_USE_ORBIS_THREADS
    OrbisPthread workers[MAX_WORKERS - 1];
    WorkerArg worker_args[MAX_WORKERS - 1];
    OrbisPthreadMutex mutex;
    OrbisPthreadCond cond_start;
    OrbisPthreadCond cond_done;
    uint32_t generation;
    int pending_workers;
    bool shutdown;
    bool pool_ready;
#endif
};

static inline int clamp_i(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float exact_sqrtf(float x) {
#if defined(__SSE__) || defined(__x86_64__)
    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x)));
#else
    return sqrtf(x);
#endif
}

/* Exact integer BT.601 YCbCr squared distance (scaled by 16^2 = 256).
   Ratio-identical to Zenju distYCbCr; avoids 9 float conversions/muls per call. */
static inline int32_t dist_ycbcr_sq16(uint32_t c1, uint32_t c2,
                                      uint8_t rs, uint8_t gs, uint8_t bs) {
    if (c1 == c2) {
        return 0;
    }
    int dr, dg, db;
    if (rs == 0u && gs == 8u && bs == 16u) {
        dr = (int)(c1 & 0xffu) - (int)(c2 & 0xffu);
        dg = (int)((c1 >> 8u) & 0xffu) - (int)((c2 >> 8u) & 0xffu);
        db = (int)((c1 >> 16u) & 0xffu) - (int)((c2 >> 16u) & 0xffu);
    } else {
        dr = (int)((c1 >> rs) & 0xffu) - (int)((c2 >> rs) & 0xffu);
        dg = (int)((c1 >> gs) & 0xffu) - (int)((c2 >> gs) & 0xffu);
        db = (int)((c1 >> bs) & 0xffu) - (int)((c2 >> bs) & 0xffu);
    }
    const int y  = (77 * dr + 150 * dg + 29 * db) >> 4;
    const int cb = (-43 * dr - 85 * dg + 128 * db) >> 4;
    const int cr = (128 * dr - 107 * dg - 21 * db) >> 4;
    return y * y + cb * cb + cr * cr;
}

static inline float dist_ycbcr(uint32_t c1, uint32_t c2,
                               uint8_t rs, uint8_t gs, uint8_t bs) {
    if (c1 == c2) {
        return 0.0f;
    }
    return exact_sqrtf((float)dist_ycbcr_sq16(c1, c2, rs, gs, bs));
}

static inline bool eq_color(uint32_t c1, uint32_t c2,
                            uint8_t rs, uint8_t gs, uint8_t bs) {
    /* Zenju equalColorTolerance = 30.0 -> (30 * 16)^2 = 480^2 = 230400 */
    return dist_ycbcr_sq16(c1, c2, rs, gs, bs) < 230400;
}

/* Channel-order-independent SWAR alpha blends (dst*(M-N) + src*N + M/2) / M. */
static inline uint32_t blend_1_4(uint32_t dst, uint32_t src, uint32_t a_mask) {
    const uint32_t rb = (((dst & 0x00ff00ffu) * 3u + (src & 0x00ff00ffu) + 0x00020002u) >> 2u) & 0x00ff00ffu;
    const uint32_t g  = (((dst & 0x0000ff00u) * 3u + (src & 0x0000ff00u) + 0x00000200u) >> 2u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static inline uint32_t blend_3_4(uint32_t dst, uint32_t src, uint32_t a_mask) {
    const uint32_t rb = (((dst & 0x00ff00ffu) + (src & 0x00ff00ffu) * 3u + 0x00020002u) >> 2u) & 0x00ff00ffu;
    const uint32_t g  = (((dst & 0x0000ff00u) + (src & 0x0000ff00u) * 3u + 0x00000200u) >> 2u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static inline uint32_t blend_1_8(uint32_t dst, uint32_t src, uint32_t a_mask) {
    const uint32_t rb = (((dst & 0x00ff00ffu) * 7u + (src & 0x00ff00ffu) + 0x00040004u) >> 3u) & 0x00ff00ffu;
    const uint32_t g  = (((dst & 0x0000ff00u) * 7u + (src & 0x0000ff00u) + 0x00000400u) >> 3u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static inline uint32_t blend_7_8(uint32_t dst, uint32_t src, uint32_t a_mask) {
    const uint32_t rb = (((dst & 0x00ff00ffu) + (src & 0x00ff00ffu) * 7u + 0x00040004u) >> 3u) & 0x00ff00ffu;
    const uint32_t g  = (((dst & 0x0000ff00u) + (src & 0x0000ff00u) * 7u + 0x00000400u) >> 3u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static inline uint32_t blend_corner_45(uint32_t dst, uint32_t src, uint32_t a_mask) {
    /* 45/100 ~= 115/256 */
    const uint32_t rb = (((dst & 0x00ff00ffu) * 141u + (src & 0x00ff00ffu) * 115u + 0x00800080u) >> 8u) & 0x00ff00ffu;
    const uint32_t g  = (((dst & 0x0000ff00u) * 141u + (src & 0x0000ff00u) * 115u + 0x00008000u) >> 8u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static inline uint32_t lerp_px(uint32_t c0, uint32_t c1, uint32_t w, uint32_t a_mask) {
    const uint32_t inv = 256u - w;
    const uint32_t rb = (((c0 & 0x00ff00ffu) * inv + (c1 & 0x00ff00ffu) * w + 0x00800080u) >> 8u) & 0x00ff00ffu;
    const uint32_t g  = (((c0 & 0x0000ff00u) * inv + (c1 & 0x0000ff00u) * w + 0x00008000u) >> 8u) & 0x0000ff00u;
    return a_mask | rb | g;
}

/* Pack 4 corner blend tags per pixel:
   bits 0..1 = TL, bits 2..3 = TR, bits 4..5 = BR, bits 6..7 = BL */
static inline uint8_t corner_eval(const uint32_t *src, int w, int h,
                                  int x, int y,
                                  uint8_t rs, uint8_t gs, uint8_t bs,
                                  uint8_t *out_f_br, uint8_t *out_g_bl,
                                  uint8_t *out_j_tr, uint8_t *out_k_tl) {
    const int ym1 = clamp_i(y - 1, 0, h - 1);
    const int y0  = clamp_i(y,     0, h - 1);
    const int y1  = clamp_i(y + 1, 0, h - 1);
    const int y2  = clamp_i(y + 2, 0, h - 1);

    const int xm1 = clamp_i(x - 1, 0, w - 1);
    const int x0  = clamp_i(x,     0, w - 1);
    const int x1  = clamp_i(x + 1, 0, w - 1);
    const int x2  = clamp_i(x + 2, 0, w - 1);

    const uint32_t *r0 = src + (size_t)y0 * (size_t)w;
    const uint32_t *r1 = src + (size_t)y1 * (size_t)w;

    const uint32_t f = r0[x0];
    const uint32_t g = r0[x1];
    const uint32_t j = r1[x0];
    const uint32_t k = r1[x1];

    *out_f_br = BLEND_NONE;
    *out_g_bl = BLEND_NONE;
    *out_j_tr = BLEND_NONE;
    *out_k_tl = BLEND_NONE;

    if ((f == g && j == k) || (f == j && g == k)) {
        return 0u;
    }

    const uint32_t *rm1 = src + (size_t)ym1 * (size_t)w;
    const uint32_t *r2  = src + (size_t)y2  * (size_t)w;

    const uint32_t b = rm1[x0];
    const uint32_t c = rm1[x1];
    const uint32_t e = r0[xm1];
    const uint32_t hh = r0[x2];
    const uint32_t i = r1[xm1];
    const uint32_t l = r1[x2];
    const uint32_t n = r2[x0];
    const uint32_t o = r2[x1];

    const float jg = dist_ycbcr(i, f, rs, gs, bs) + dist_ycbcr(f, c, rs, gs, bs)
                   + dist_ycbcr(n, k, rs, gs, bs) + dist_ycbcr(k, hh, rs, gs, bs)
                   + 4.0f * dist_ycbcr(j, g, rs, gs, bs);

    const float fk = dist_ycbcr(e, j, rs, gs, bs) + dist_ycbcr(j, o, rs, gs, bs)
                   + dist_ycbcr(b, g, rs, gs, bs) + dist_ycbcr(g, l, rs, gs, bs)
                   + 4.0f * dist_ycbcr(f, k, rs, gs, bs);

    if (jg < fk) {
        const uint8_t tag = (fk > 3.6f * jg) ? BLEND_DOMINANT : BLEND_NORMAL;
        if (f != g && f != j) {
            *out_f_br = tag;
        }
        if (k != j && k != g) {
            *out_k_tl = tag;
        }
        return 1u;
    } else if (fk < jg) {
        const uint8_t tag = (jg > 3.6f * fk) ? BLEND_DOMINANT : BLEND_NORMAL;
        if (j != f && j != k) {
            *out_j_tr = tag;
        }
        if (g != f && g != k) {
            *out_g_bl = tag;
        }
        return 1u;
    }
    return 0u;
}

/* Compute exact blend_info for every pixel in rows [y_begin, y_end).
   Each row y is independent because we evaluate the 2x2 corners at (x-1,y-1), (x,y-1),
   (x-1,y), (x,y) without cross-row write races across worker threads! */
void hmbtn_xbrz3x_preprocess_slice(const uint32_t *src, int src_w, int src_h,
                                   uint8_t *blend_info, int y_begin, int y_end,
                                   uint8_t r_shift, uint8_t g_shift, uint8_t b_shift) {
    if (!src || !blend_info || src_w <= 0 || src_h <= 0) {
        return;
    }
    if (y_begin < 0) y_begin = 0;
    if (y_end > src_h) y_end = src_h;
    if (y_begin >= y_end) {
        return;
    }

    /* Zero only this slice's rows; write cross-row (j_tr, k_tl) only inside [y_begin, y_end). */
    memset(blend_info + (size_t)y_begin * (size_t)src_w, 0,
           (size_t)(y_end - y_begin) * (size_t)src_w);

    if (y_begin > 0) {
        uint8_t *first_row = blend_info + (size_t)y_begin * (size_t)src_w;
        for (int x = 0; x < src_w - 1; ++x) {
            uint8_t f_br, g_bl, j_tr, k_tl;
            if (corner_eval(src, src_w, src_h, x, y_begin - 1,
                            r_shift, g_shift, b_shift,
                            &f_br, &g_bl, &j_tr, &k_tl)) {
                first_row[x]     |= (uint8_t)(j_tr << 2u);
                first_row[x + 1] |= (uint8_t)(k_tl << 0u);
            }
        }
    }

    const int y_limit = (y_end < src_h) ? y_end : (src_h - 1);
    for (int y = y_begin; y < y_limit; ++y) {
        uint8_t *row_cur  = blend_info + (size_t)y * (size_t)src_w;
        uint8_t *row_next = (y + 1 < y_end) ? (row_cur + src_w) : NULL;
        for (int x = 0; x < src_w - 1; ++x) {
            uint8_t f_br, g_bl, j_tr, k_tl;
            if (corner_eval(src, src_w, src_h, x, y,
                            r_shift, g_shift, b_shift,
                            &f_br, &g_bl, &j_tr, &k_tl)) {
                row_cur[x]     |= (uint8_t)(f_br << 4u);
                row_cur[x + 1] |= (uint8_t)(g_bl << 6u);
                if (row_next) {
                    row_next[x]     |= (uint8_t)(j_tr << 2u);
                    row_next[x + 1] |= (uint8_t)(k_tl << 0u);
                }
            }
        }
    }
}

/* Rotate 3x3 local cell coordinates (r, c) by rot*90 deg clockwise. */
static inline uint32_t *rot_cell(uint32_t *base, int stride, int rot, int r, int c) {
    int rr, cc;
    switch (rot) {
    case 0:  rr = r;     cc = c;     break;
    case 1:  rr = c;     cc = 2 - r; break;
    case 2:  rr = 2 - r; cc = 2 - c; break;
    default: rr = 2 - c; cc = r;     break;
    }
    return base + (size_t)rr * (size_t)stride + cc;
}

static inline void blend_pixel_rot(uint32_t *base, int stride, int rot,
                                   uint8_t rot_bi,
                                   uint32_t b, uint32_t c,
                                   uint32_t d, uint32_t e, uint32_t f,
                                   uint32_t g, uint32_t h, uint32_t i,
                                   uint8_t rs, uint8_t gs, uint8_t bs,
                                   uint32_t a_mask) {
    const uint8_t br = (rot_bi >> 4u) & 3u;
    if (br == BLEND_NONE) {
        return;
    }

    bool do_line_blend;
    if (br >= BLEND_DOMINANT) {
        do_line_blend = true;
    } else if (((rot_bi >> 2u) & 3u) != BLEND_NONE && !eq_color(e, g, rs, gs, bs)) {
        do_line_blend = false;
    } else if (((rot_bi >> 6u) & 3u) != BLEND_NONE && !eq_color(e, c, rs, gs, bs)) {
        do_line_blend = false;
    } else if (eq_color(g, h, rs, gs, bs) && eq_color(h, i, rs, gs, bs) &&
               eq_color(i, f, rs, gs, bs) && eq_color(f, c, rs, gs, bs) &&
               !eq_color(e, i, rs, gs, bs)) {
        do_line_blend = false;
    } else {
        do_line_blend = true;
    }

    const uint32_t px = (dist_ycbcr(e, f, rs, gs, bs) <= dist_ycbcr(e, h, rs, gs, bs)) ? f : h;

    if (do_line_blend) {
        const float fg = dist_ycbcr(f, g, rs, gs, bs);
        const float hc = dist_ycbcr(h, c, rs, gs, bs);
        const bool have_shallow = (2.2f * fg <= hc) && (e != g) && (d != g);
        const bool have_steep   = (2.2f * hc <= fg) && (e != c) && (b != c);

        if (have_shallow) {
            if (have_steep) {
                uint32_t *p20 = rot_cell(base, stride, rot, 2, 0);
                uint32_t *p02 = rot_cell(base, stride, rot, 0, 2);
                uint32_t *p21 = rot_cell(base, stride, rot, 2, 1);
                uint32_t *p12 = rot_cell(base, stride, rot, 1, 2);
                uint32_t *p22 = rot_cell(base, stride, rot, 2, 2);
                *p20 = blend_1_4(*p20, px, a_mask);
                *p02 = blend_1_4(*p02, px, a_mask);
                *p21 = blend_3_4(*p21, px, a_mask);
                *p12 = blend_3_4(*p12, px, a_mask);
                *p22 = px;
            } else {
                uint32_t *p20 = rot_cell(base, stride, rot, 2, 0);
                uint32_t *p12 = rot_cell(base, stride, rot, 1, 2);
                uint32_t *p21 = rot_cell(base, stride, rot, 2, 1);
                uint32_t *p22 = rot_cell(base, stride, rot, 2, 2);
                *p20 = blend_1_4(*p20, px, a_mask);
                *p12 = blend_1_4(*p12, px, a_mask);
                *p21 = blend_3_4(*p21, px, a_mask);
                *p22 = px;
            }
        } else if (have_steep) {
            uint32_t *p02 = rot_cell(base, stride, rot, 0, 2);
            uint32_t *p21 = rot_cell(base, stride, rot, 2, 1);
            uint32_t *p12 = rot_cell(base, stride, rot, 1, 2);
            uint32_t *p22 = rot_cell(base, stride, rot, 2, 2);
            *p02 = blend_1_4(*p02, px, a_mask);
            *p21 = blend_1_4(*p21, px, a_mask);
            *p12 = blend_3_4(*p12, px, a_mask);
            *p22 = px;
        } else {
            uint32_t *p12 = rot_cell(base, stride, rot, 1, 2);
            uint32_t *p21 = rot_cell(base, stride, rot, 2, 1);
            uint32_t *p22 = rot_cell(base, stride, rot, 2, 2);
            *p12 = blend_1_8(*p12, px, a_mask);
            *p21 = blend_1_8(*p21, px, a_mask);
            *p22 = blend_7_8(*p22, px, a_mask);
        }
    } else {
        uint32_t *p22 = rot_cell(base, stride, rot, 2, 2);
        *p22 = blend_corner_45(*p22, px, a_mask);
    }
}

void hmbtn_xbrz3x_scale_slice(const uint32_t *src, int src_w, int src_h,
                              const uint8_t *blend_info,
                              uint32_t *dst, int dst_stride,
                              int y_begin, int y_end,
                              uint8_t r_shift, uint8_t g_shift, uint8_t b_shift,
                              uint32_t a_mask) {
    if (!src || !blend_info || !dst || src_w <= 0 || src_h <= 0) {
        return;
    }
    if (y_begin < 0) y_begin = 0;
    if (y_end > src_h) y_end = src_h;
    if (y_begin >= y_end) {
        return;
    }

    for (int y = y_begin; y < y_end; ++y) {
        const int ym1 = y > 0 ? y - 1 : 0;
        const int yp1 = (y + 1 < src_h) ? y + 1 : src_h - 1;
        const uint32_t *row_m1 = src + (size_t)ym1 * (size_t)src_w;
        const uint32_t *row_0  = src + (size_t)y   * (size_t)src_w;
        const uint32_t *row_p1 = src + (size_t)yp1 * (size_t)src_w;
        const uint8_t *bi_row  = blend_info + (size_t)y * (size_t)src_w;

        uint32_t *dst_y0 = dst + (size_t)(y * 3) * (size_t)dst_stride;
        uint32_t *dst_y1 = dst_y0 + dst_stride;
        uint32_t *dst_y2 = dst_y1 + dst_stride;

        for (int x = 0; x < src_w; ++x) {
            const uint32_t e = row_0[x];
            uint32_t *out0 = dst_y0 + x * 3;
            uint32_t *out1 = dst_y1 + x * 3;
            uint32_t *out2 = dst_y2 + x * 3;

            out0[0] = e; out0[1] = e; out0[2] = e;
            out1[0] = e; out1[1] = e; out1[2] = e;
            out2[0] = e; out2[1] = e; out2[2] = e;

            const uint8_t bi = bi_row[x];
            if (bi == 0u) {
                continue;
            }

            const int xm1 = x > 0 ? x - 1 : 0;
            const int xp1 = (x + 1 < src_w) ? x + 1 : src_w - 1;

            const uint32_t a = row_m1[xm1];
            const uint32_t b = row_m1[x];
            const uint32_t c = row_m1[xp1];
            const uint32_t d = row_0[xm1];
            const uint32_t f = row_0[xp1];
            const uint32_t g = row_p1[xm1];
            const uint32_t h = row_p1[x];
            const uint32_t i = row_p1[xp1];

            /* rot 0: BR */
            if (bi & 0x30u) {
                blend_pixel_rot(out0, dst_stride, 0, bi,
                                b, c, d, e, f, g, h, i,
                                r_shift, g_shift, b_shift, a_mask);
            }
            /* rot 1 (90 CW): BL */
            if (bi & 0xc0u) {
                const uint8_t r1 = (uint8_t)((bi >> 2u) | (bi << 6u));
                blend_pixel_rot(out0, dst_stride, 1, r1,
                                f, i, b, e, h, a, d, g,
                                r_shift, g_shift, b_shift, a_mask);
            }
            /* rot 2 (180): TL */
            if (bi & 0x03u) {
                const uint8_t r2 = (uint8_t)((bi >> 4u) | (bi << 4u));
                blend_pixel_rot(out0, dst_stride, 2, r2,
                                h, g, f, e, d, c, b, a,
                                r_shift, g_shift, b_shift, a_mask);
            }
            /* rot 3 (270 CW): TR */
            if (bi & 0x0cu) {
                const uint8_t r3 = (uint8_t)((bi >> 6u) | (bi << 2u));
                blend_pixel_rot(out0, dst_stride, 3, r3,
                                d, a, h, e, b, i, f, c,
                                r_shift, g_shift, b_shift, a_mask);
            }
        }
    }
}

static void update_bilinear_lut(HmbtnScaler *s, int src_w, int dst_w) {
    if (s->bl_lut_src_w == src_w && s->bl_lut_dst_w == dst_w) {
        return;
    }
    const int64_t step_x = ((int64_t)src_w << 16) / (int64_t)dst_w;
    int64_t sx_fp = (step_x >> 1) - 32768;
    const int max_x = src_w - 1;
    for (int dx = 0; dx < dst_w; ++dx, sx_fp += step_x) {
        const int64_t cfp = sx_fp < 0 ? 0 : sx_fp;
        int sx0 = (int)(cfp >> 16);
        int sx1 = sx0 + 1;
        uint16_t wx = (uint16_t)((cfp >> 8) & 0xff);
        if (sx0 >= max_x) {
            sx0 = max_x;
            sx1 = max_x;
            wx = 0u;
        } else if (sx1 > max_x) {
            sx1 = max_x;
        }
        s->bl_sx0[dx] = (uint16_t)sx0;
        s->bl_sx1[dx] = (uint16_t)sx1;
        s->bl_wx[dx]  = wx;
    }
    s->bl_lut_src_w = src_w;
    s->bl_lut_dst_w = dst_w;
}

static inline void hscale_row_bilinear(const uint32_t *src_row,
                                       const uint16_t *sx0, const uint16_t *sx1, const uint16_t *wx,
                                       uint32_t *dst_row, int dst_w, uint32_t a_mask) {
    for (int dx = 0; dx < dst_w; ++dx) {
        dst_row[dx] = lerp_px(src_row[sx0[dx]], src_row[sx1[dx]], wx[dx], a_mask);
    }
}

static void bilinear_slice(const HmbtnScaler *s,
                           const uint32_t *src, int src_w, int src_h,
                           uint32_t *dst, int dst_w, int dst_h, int dst_stride,
                           int y_begin, int y_end, uint32_t a_mask) {
    if (!s || !src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 || dst_w > 2048) {
        return;
    }
    if (y_begin < 0) y_begin = 0;
    if (y_end > dst_h) y_end = dst_h;
    if (y_begin >= y_end) {
        return;
    }

    const int64_t step_y = ((int64_t)src_h << 16) / (int64_t)dst_h;
    const int max_y = src_h - 1;
    const uint16_t *sx0 = s->bl_sx0;
    const uint16_t *sx1 = s->bl_sx1;
    const uint16_t *wx  = s->bl_wx;

    /* 2-row L1-cached horizontal-interpolated ring buffer: avoids re-lerping the same src row ~3x. */
    uint32_t hbuf[2][2048];
    int hsy[2] = {-1, -1};

    for (int dy = y_begin; dy < y_end; ++dy) {
        int64_t sy_fp = ((int64_t)dy * step_y) + (step_y >> 1) - 32768;
        if (sy_fp < 0) sy_fp = 0;
        int sy0 = (int)(sy_fp >> 16);
        int sy1 = sy0 + 1;
        uint32_t wy = (uint32_t)((sy_fp >> 8) & 0xff);
        if (sy0 >= max_y) {
            sy0 = max_y;
            sy1 = max_y;
            wy = 0u;
        } else if (sy1 > max_y) {
            sy1 = max_y;
        }

        const int slot0 = sy0 & 1;
        if (hsy[slot0] != sy0) {
            hscale_row_bilinear(src + (size_t)sy0 * (size_t)src_w, sx0, sx1, wx,
                                hbuf[slot0], dst_w, a_mask);
            hsy[slot0] = sy0;
        }
        uint32_t *out = dst + (size_t)dy * (size_t)dst_stride;
        if (wy == 0u || sy0 == sy1) {
            memcpy(out, hbuf[slot0], (size_t)dst_w * sizeof(uint32_t));
            continue;
        }
        const int slot1 = sy1 & 1;
        if (hsy[slot1] != sy1) {
            hscale_row_bilinear(src + (size_t)sy1 * (size_t)src_w, sx0, sx1, wx,
                                hbuf[slot1], dst_w, a_mask);
            hsy[slot1] = sy1;
        }
        const uint32_t *r0 = hbuf[slot0];
        const uint32_t *r1 = hbuf[slot1];
        const uint32_t inv_y = 256u - wy;
        for (int dx = 0; dx < dst_w; ++dx) {
            const uint32_t c0 = r0[dx];
            const uint32_t c1 = r1[dx];
            const uint32_t rb = (((c0 & 0x00ff00ffu) * inv_y + (c1 & 0x00ff00ffu) * wy + 0x00800080u) >> 8u) & 0x00ff00ffu;
            const uint32_t g  = (((c0 & 0x0000ff00u) * inv_y + (c1 & 0x0000ff00u) * wy + 0x00008000u) >> 8u) & 0x0000ff00u;
            out[dx] = a_mask | rb | g;
        }
    }
}

static void run_worker_slice(HmbtnScaler *s, int slice_index) {
    const int total = s->job_total_rows;
    const int n = s->thread_count;
    const int y0 = (total * slice_index) / n;
    const int y1 = (total * (slice_index + 1)) / n;
    if (y0 >= y1) {
        return;
    }
    switch (s->job_kind) {
    case JOB_XBRZ_PREPROCESS:
        hmbtn_xbrz3x_preprocess_slice(s->job_src, s->job_src_w, s->job_src_h,
                                      s->blend_info, y0, y1,
                                      s->r_shift, s->g_shift, s->b_shift);
        break;
    case JOB_XBRZ_SCALE:
        hmbtn_xbrz3x_scale_slice(s->job_src, s->job_src_w, s->job_src_h,
                                 s->blend_info, s->job_dst, s->job_dst_stride,
                                 y0, y1,
                                 s->r_shift, s->g_shift, s->b_shift, s->a_mask);
        break;
    case JOB_BILINEAR:
        bilinear_slice(s, s->job_src, s->job_src_w, s->job_src_h,
                       s->job_dst, s->job_dst_w, s->job_dst_h, s->job_dst_stride,
                       y0, y1, s->a_mask);
        break;
    default:
        break;
    }
}

#ifdef HMBTN_SCALER_USE_ORBIS_THREADS
static void *orbis_worker_main(void *arg_ptr) {
    WorkerArg *arg = (WorkerArg *)arg_ptr;
    HmbtnScaler *s = arg->owner;
    const int idx = arg->worker_index;
    uint32_t seen_gen = 0u;

    for (;;) {
        scePthreadMutexLock(&s->mutex);
        while (!s->shutdown && s->generation == seen_gen) {
            scePthreadCondWait(&s->cond_start, &s->mutex);
        }
        if (s->shutdown) {
            scePthreadMutexUnlock(&s->mutex);
            break;
        }
        seen_gen = s->generation;
        scePthreadMutexUnlock(&s->mutex);

        run_worker_slice(s, idx);

        scePthreadMutexLock(&s->mutex);
        if (--s->pending_workers == 0) {
            scePthreadCondSignal(&s->cond_done);
        }
        scePthreadMutexUnlock(&s->mutex);
    }
    return NULL;
}
#endif

static void dispatch_parallel(HmbtnScaler *s, ScalerJobKind kind, int total_rows) {
    s->job_kind = kind;
    s->job_total_rows = total_rows;

#ifdef HMBTN_SCALER_USE_ORBIS_THREADS
    if (s->pool_ready && s->thread_count > 1 && total_rows >= s->thread_count * 4) {
        scePthreadMutexLock(&s->mutex);
        s->pending_workers = s->thread_count - 1;
        ++s->generation;
        scePthreadCondBroadcast(&s->cond_start);
        scePthreadMutexUnlock(&s->mutex);

        /* Main thread executes slice 0 while workers execute slices 1..N-1. */
        run_worker_slice(s, 0);

        scePthreadMutexLock(&s->mutex);
        while (s->pending_workers > 0) {
            scePthreadCondWait(&s->cond_done, &s->mutex);
        }
        scePthreadMutexUnlock(&s->mutex);
        return;
    }
#endif

    const int saved = s->thread_count;
    s->thread_count = 1;
    run_worker_slice(s, 0);
    s->thread_count = saved;
}

HmbtnScaler *hmbtn_scaler_create(int max_src_w, int max_src_h,
                                 uint8_t r_shift, uint8_t g_shift, uint8_t b_shift,
                                 uint32_t a_mask, int thread_count) {
    if (max_src_w <= 0 || max_src_h <= 0) {
        return NULL;
    }
    HmbtnScaler *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->max_src_w = max_src_w;
    s->max_src_h = max_src_h;
    s->r_shift = r_shift;
    s->g_shift = g_shift;
    s->b_shift = b_shift;
    s->a_mask = a_mask;

    s->blend_cap = (size_t)max_src_w * (size_t)max_src_h;
    s->blend_info = calloc(s->blend_cap, 1u);
    if (!s->blend_info) {
        free(s);
        return NULL;
    }

    if (thread_count < 1) thread_count = 1;
    if (thread_count > MAX_WORKERS) thread_count = MAX_WORKERS;
    s->thread_count = 1;

#ifdef HMBTN_SCALER_USE_ORBIS_THREADS
    if (thread_count > 1) {
        if (scePthreadMutexInit(&s->mutex, NULL, "hmbtnScalerMtx") == 0 &&
            scePthreadCondInit(&s->cond_start, NULL, "hmbtnScalerGo") == 0 &&
            scePthreadCondInit(&s->cond_done, NULL, "hmbtnScalerDone") == 0) {
            int created = 0;
            for (int i = 0; i < thread_count - 1; ++i) {
                char name[24];
                name[0] = 'x'; name[1] = 'b'; name[2] = 'r'; name[3] = 'z';
                name[4] = (char)('1' + i); name[5] = '\0';
                s->worker_args[i].owner = s;
                s->worker_args[i].worker_index = i + 1;
                if (scePthreadCreate(&s->workers[i], NULL, orbis_worker_main,
                                     &s->worker_args[i], name) == 0) {
                    ++created;
                } else {
                    break;
                }
            }
            if (created > 0) {
                s->thread_count = created + 1;
                s->pool_ready = true;
            } else {
                scePthreadCondDestroy(&s->cond_done);
                scePthreadCondDestroy(&s->cond_start);
                scePthreadMutexDestroy(&s->mutex);
            }
        }
    }
#else
    (void)thread_count;
#endif

    return s;
}

void hmbtn_scaler_set_format(HmbtnScaler *scaler,
                             uint8_t r_shift, uint8_t g_shift, uint8_t b_shift,
                             uint32_t a_mask) {
    if (!scaler) {
        return;
    }
    scaler->r_shift = r_shift;
    scaler->g_shift = g_shift;
    scaler->b_shift = b_shift;
    scaler->a_mask = a_mask;
}

void hmbtn_scaler_destroy(HmbtnScaler *scaler) {
    if (!scaler) {
        return;
    }
#ifdef HMBTN_SCALER_USE_ORBIS_THREADS
    if (scaler->pool_ready) {
        scePthreadMutexLock(&scaler->mutex);
        scaler->shutdown = true;
        ++scaler->generation;
        scePthreadCondBroadcast(&scaler->cond_start);
        scePthreadMutexUnlock(&scaler->mutex);

        for (int i = 0; i < scaler->thread_count - 1; ++i) {
            scePthreadJoin(scaler->workers[i], NULL);
        }
        scePthreadCondDestroy(&scaler->cond_done);
        scePthreadCondDestroy(&scaler->cond_start);
        scePthreadMutexDestroy(&scaler->mutex);
        scaler->pool_ready = false;
    }
#endif
    free(scaler->blend_info);
    free(scaler);
}

bool hmbtn_scaler_xbrz3x(HmbtnScaler *scaler,
                         const uint32_t *src, int src_w, int src_h,
                         uint32_t *dst, int dst_stride) {
    if (!scaler || !src || !dst || src_w <= 0 || src_h <= 0 || dst_stride < src_w * 3) {
        return false;
    }
    const size_t needed = (size_t)src_w * (size_t)src_h;
    if (needed > scaler->blend_cap) {
        return false;
    }
    scaler->job_src = src;
    scaler->job_dst = dst;
    scaler->job_src_w = src_w;
    scaler->job_src_h = src_h;
    scaler->job_dst_stride = dst_stride;

    dispatch_parallel(scaler, JOB_XBRZ_PREPROCESS, src_h);
    dispatch_parallel(scaler, JOB_XBRZ_SCALE, src_h);
    return true;
}

bool hmbtn_scaler_bilinear(HmbtnScaler *scaler,
                           const uint32_t *src, int src_w, int src_h,
                           uint32_t *dst, int dst_w, int dst_h, int dst_stride) {
    if (!scaler || !src || !dst || src_w <= 0 || src_h <= 0 ||
        dst_w <= 0 || dst_h <= 0 || dst_w > 2048 || dst_stride < dst_w) {
        return false;
    }
    update_bilinear_lut(scaler, src_w, dst_w);
    scaler->job_src = src;
    scaler->job_dst = dst;
    scaler->job_src_w = src_w;
    scaler->job_src_h = src_h;
    scaler->job_dst_w = dst_w;
    scaler->job_dst_h = dst_h;
    scaler->job_dst_stride = dst_stride;

    dispatch_parallel(scaler, JOB_BILINEAR, dst_h);
    return true;
}
