#include "penyu_host_gpu_internal.h"

#include <stdlib.h>
#include <string.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifdef HMBTN_PS4
#include <orbis/libkernel.h>
#define HMBTN_GP0_USE_ORBIS_THREADS 1
#endif

enum {
    OT_END = 0xffffff,
    OT_MAX_NODES = 200000,
    GP0_MAX_WORKERS = 6,
    GP0_MAX_STRIPS = 24,
};

typedef struct {
    unsigned x;
    unsigned y;
    unsigned clut_x;
    unsigned clut_y;
    unsigned depth;
} Gp0Texture;

typedef struct {
    PenyuHost *host;
    PenyuDrawEnv draw;
    bool force_mask;
    bool skip_masked;
    bool hd_band_only; /* true during parallel HD band execution (writes only hd_vram in [band_y0, band_y1)) */
    int band_y0;       /* inclusive HD Y */
    int band_y1;       /* exclusive HD Y */
    int band_idx;      /* 0 = main thread */
} Gp0BandCtx;

typedef struct {
    const uint8_t *bytes;
    uint32_t word;
    uint16_t words;
    uint8_t op;
} Gp0RecordedCmd;

static uint32_t read_word(const uint8_t *bytes)
{
    return (uint32_t)read_u16_le(bytes) | (uint32_t)read_u16_le(bytes + 2) << 16;
}

static inline int signed_coord(uint32_t value)
{
    const int coordinate = (int)(value & 0x7ff);
    return coordinate >= 0x400 ? coordinate - 0x800 : coordinate;
}

static inline int min_int(int first, int second)
{
    return first < second ? first : second;
}

static inline int max_int(int first, int second)
{
    return first > second ? first : second;
}

static inline int abs_int(int value)
{
    return value < 0 ? -value : value;
}

static inline bool clip_edge_span(int val, int step, int *d_min, int *d_max)
{
    if (step == 0)
        return val >= 0;
    if (step > 0) {
        if (val < 0) {
            const int need = (-val + step - 1) / step;
            if (need > *d_min)
                *d_min = need;
        }
    } else {
        if (val < 0)
            return false;
        const int allow = val / (-step);
        if (allow < *d_max)
            *d_max = allow;
    }
    return *d_min <= *d_max;
}

static inline unsigned wrap_uv(int coordinate, unsigned mask, unsigned offset)
{
    return ((unsigned)coordinate & 255u & ~(mask << 3)) | ((mask & offset) << 3);
}

static inline uint16_t sample_tex_fast(const uint16_t *vram, const uint16_t *palette,
                                       Gp0Texture texture, unsigned u, unsigned v)
{
    const uint16_t *line = vram + (texture.y + v) * PENYU_VRAM_WIDTH;
    if (texture.depth == 0u) {
        const uint16_t packed = line[(texture.x + (u >> 2u)) & VRAM_X_MASK];
        return palette[(texture.clut_x + ((packed >> ((u & 3u) << 2u)) & 15u)) & VRAM_X_MASK];
    }
    if (texture.depth == 1u) {
        const uint16_t packed = line[(texture.x + (u >> 1u)) & VRAM_X_MASK];
        return palette[(texture.clut_x + ((packed >> ((u & 1u) << 3u)) & 255u)) & VRAM_X_MASK];
    }
    return line[(texture.x + u) & VRAM_X_MASK];
}

/* Division-free (in 98% opaque case) Sharp-Bilinear / Bilinear 16.16 fixed-point texel sampler.
   - Clamps u0,u1,v0,v1 strictly inside [u_min..u_max, v_min..v_max] to prevent PS1 atlas seam bleed.
   - mode == 1 (SHARP): keeps texel centers 100% crisp, anti-aliases only the outer boundary zone.
   - mode == 2 (BILINEAR): full smooth DuckStation-style 4-texel bilinear interpolation.
   - Alpha-safe: excludes transparent (0x0000) texels so character sprites/foliage never get black halos. */
static inline uint16_t sample_tex_filtered_fp(const uint16_t *vram, const uint16_t *palette,
                                              Gp0Texture tex, int32_t u_fp, int32_t v_fp,
                                              int u_min, int u_max, int v_min, int v_max,
                                              unsigned t_mask_x, unsigned t_off_x,
                                              unsigned t_mask_y, unsigned t_off_y,
                                              uint8_t mode)
{
    const int32_t u_lo = u_min << 16;
    const int32_t u_hi = u_max << 16;
    const int32_t v_lo = v_min << 16;
    const int32_t v_hi = v_max << 16;

    /* Center texel sampling by -0.5 texel so transition lands right at texel boundaries. */
    int32_t uc = u_fp - 32768;
    int32_t vc = v_fp - 32768;
    if (uc < u_lo) uc = u_lo; else if (uc > u_hi) uc = u_hi;
    if (vc < v_lo) vc = v_lo; else if (vc > v_hi) vc = v_hi;

    int u0 = uc >> 16;
    int v0 = vc >> 16;
    uint32_t fu = (uint32_t)((uc >> 8) & 255);
    uint32_t fv = (uint32_t)((vc >> 8) & 255);

    if (mode == 1u) {
        /* Sharp-Bilinear S-ramp: crisp 50% texel center, smooth anti-aliased boundary! */
        fu = (fu <= 64u) ? 0u : ((fu >= 192u) ? 256u : ((fu - 64u) << 1u));
        fv = (fv <= 64u) ? 0u : ((fv >= 192u) ? 256u : ((fv - 64u) << 1u));
    }

    if (fu == 256u) {
        if (u0 < u_max) ++u0;
        fu = 0u;
    }
    if (fv == 256u) {
        if (v0 < v_max) ++v0;
        fv = 0u;
    }

    const unsigned wu0 = wrap_uv(u0, t_mask_x, t_off_x);
    const unsigned wv0 = wrap_uv(v0, t_mask_y, t_off_y);
    if ((fu | fv) == 0u)
        return sample_tex_fast(vram, palette, tex, wu0, wv0);

    /* Fast 2-texel 1D path when only horizontal or vertical axis crosses a texel boundary. */
    if (fv == 0u) {
        const int u1 = (u0 < u_max) ? (u0 + 1) : u0;
        const uint16_t t0 = sample_tex_fast(vram, palette, tex, wu0, wv0);
        const uint16_t t1 = sample_tex_fast(vram, palette, tex, wrap_uv(u1, t_mask_x, t_off_x), wv0);
        if (t0 == t1)
            return t0;
        if (t0 && t1) {
            const uint32_t inv = 256u - fu;
            const uint32_t r = ((t0 & 31u) * inv + (t1 & 31u) * fu + 128u) >> 8u;
            const uint32_t g = (((t0 >> 5u) & 31u) * inv + ((t1 >> 5u) & 31u) * fu + 128u) >> 8u;
            const uint32_t b = (((t0 >> 10u) & 31u) * inv + ((t1 >> 10u) & 31u) * fu + 128u) >> 8u;
            uint16_t out = (uint16_t)(r | (g << 5u) | (b << 10u));
            if (((t0 & VRAM_MASK_BIT) ? inv : 0u) + ((t1 & VRAM_MASK_BIT) ? fu : 0u) >= 128u)
                out |= VRAM_MASK_BIT;
            return out ? out : 1u;
        }
        return (t0 && fu < 128u) ? t0 : ((t1 && fu >= 128u) ? t1 : 0u);
    }
    if (fu == 0u) {
        const int v1 = (v0 < v_max) ? (v0 + 1) : v0;
        const uint16_t t0 = sample_tex_fast(vram, palette, tex, wu0, wv0);
        const uint16_t t1 = sample_tex_fast(vram, palette, tex, wu0, wrap_uv(v1, t_mask_y, t_off_y));
        if (t0 == t1)
            return t0;
        if (t0 && t1) {
            const uint32_t inv = 256u - fv;
            const uint32_t r = ((t0 & 31u) * inv + (t1 & 31u) * fv + 128u) >> 8u;
            const uint32_t g = (((t0 >> 5u) & 31u) * inv + ((t1 >> 5u) & 31u) * fv + 128u) >> 8u;
            const uint32_t b = (((t0 >> 10u) & 31u) * inv + ((t1 >> 10u) & 31u) * fv + 128u) >> 8u;
            uint16_t out = (uint16_t)(r | (g << 5u) | (b << 10u));
            if (((t0 & VRAM_MASK_BIT) ? inv : 0u) + ((t1 & VRAM_MASK_BIT) ? fv : 0u) >= 128u)
                out |= VRAM_MASK_BIT;
            return out ? out : 1u;
        }
        return (t0 && fv < 128u) ? t0 : ((t1 && fv >= 128u) ? t1 : 0u);
    }

    const int u1 = (u0 < u_max) ? (u0 + 1) : u0;
    const int v1 = (v0 < v_max) ? (v0 + 1) : v0;
    const unsigned wu1 = wrap_uv(u1, t_mask_x, t_off_x);
    const unsigned wv1 = wrap_uv(v1, t_mask_y, t_off_y);

    const uint16_t t00 = sample_tex_fast(vram, palette, tex, wu0, wv0);
    const uint16_t t10 = sample_tex_fast(vram, palette, tex, wu1, wv0);
    const uint16_t t01 = sample_tex_fast(vram, palette, tex, wu0, wv1);
    const uint16_t t11 = sample_tex_fast(vram, palette, tex, wu1, wv1);

    if (t00 == t10 && t00 == t01 && t00 == t11)
        return t00;

    const uint32_t inv_u = 256u - fu;
    const uint32_t inv_v = 256u - fv;
    const uint32_t w00 = (inv_u * inv_v) >> 8u;
    const uint32_t w10 = (fu    * inv_v) >> 8u;
    const uint32_t w01 = (inv_u * fv)    >> 8u;
    const uint32_t w11 = 256u - w00 - w10 - w01;

    /* Ultra-fast division-free opaque path (98% of pixels). */
    if (t00 && t10 && t01 && t11) {
        const uint32_t r = ((t00 & 31u) * w00 + (t10 & 31u) * w10 +
                            (t01 & 31u) * w01 + (t11 & 31u) * w11 + 128u) >> 8u;
        const uint32_t g = (((t00 >> 5u) & 31u) * w00 + ((t10 >> 5u) & 31u) * w10 +
                            ((t01 >> 5u) & 31u) * w01 + ((t11 >> 5u) & 31u) * w11 + 128u) >> 8u;
        const uint32_t b = (((t00 >> 10u) & 31u) * w00 + ((t10 >> 10u) & 31u) * w10 +
                            ((t01 >> 10u) & 31u) * w01 + ((t11 >> 10u) & 31u) * w11 + 128u) >> 8u;
        const uint32_t semi_w = ((t00 & VRAM_MASK_BIT) ? w00 : 0u) +
                                ((t10 & VRAM_MASK_BIT) ? w10 : 0u) +
                                ((t01 & VRAM_MASK_BIT) ? w01 : 0u) +
                                ((t11 & VRAM_MASK_BIT) ? w11 : 0u);
        uint16_t out = (uint16_t)(r | (g << 5u) | (b << 10u));
        if (semi_w >= 128u)
            out |= VRAM_MASK_BIT;
        return out ? out : 1u;
    }

    /* Alpha-safe sprite silhouette edge path (avoids black halo around transparent 0x0000). */
    uint32_t opaque_w = 0u, semi_w = 0u;
    uint32_t r_sum = 0u, g_sum = 0u, b_sum = 0u;
    const uint16_t ts[4] = {t00, t10, t01, t11};
    const uint32_t ws[4] = {w00, w10, w01, w11};
    for (int k = 0; k < 4; ++k) {
        const uint16_t t = ts[k];
        const uint32_t w = ws[k];
        if (t && w) {
            opaque_w += w;
            if (t & VRAM_MASK_BIT)
                semi_w += w;
            r_sum += (uint32_t)(t & 31u) * w;
            g_sum += (uint32_t)((t >> 5u) & 31u) * w;
            b_sum += (uint32_t)((t >> 10u) & 31u) * w;
        }
    }
    if (opaque_w < 128u)
        return 0u;
    const uint32_t half = opaque_w >> 1u;
    uint32_t r = (r_sum + half) / opaque_w;
    uint32_t g = (g_sum + half) / opaque_w;
    uint32_t b = (b_sum + half) / opaque_w;
    if (r > 31u) r = 31u;
    if (g > 31u) g = 31u;
    if (b > 31u) b = 31u;
    uint16_t out = (uint16_t)(r | (g << 5u) | (b << 10u));
    if (semi_w * 2u >= opaque_w)
        out |= VRAM_MASK_BIT;
    return out ? out : 1u;
}

static inline uint16_t modulate(uint16_t texel, uint32_t rgb)
{
    uint16_t color = texel & VRAM_MASK_BIT;
    for (unsigned channel = 0; channel < 3; ++channel) {
        const unsigned t = texel >> (channel * 5) & 31;
        const unsigned c = rgb >> (channel * 8) & 255;
        color |= (uint16_t)(min_int((int)(t * c >> 7), 31) << (channel * 5));
    }
    return color;
}

static inline uint16_t modulate_channels(uint16_t texel, int r, int g, int b)
{
    const unsigned ur = (unsigned)r > 255u ? (r < 0 ? 0u : 255u) : (unsigned)r;
    const unsigned ug = (unsigned)g > 255u ? (g < 0 ? 0u : 255u) : (unsigned)g;
    const unsigned ub = (unsigned)b > 255u ? (b < 0 ? 0u : 255u) : (unsigned)b;
    unsigned tr = ((texel & 31u) * ur) >> 7u;
    unsigned tg = (((texel >> 5u) & 31u) * ug) >> 7u;
    unsigned tb = (((texel >> 10u) & 31u) * ub) >> 7u;
    if (tr > 31u) tr = 31u;
    if (tg > 31u) tg = 31u;
    if (tb > 31u) tb = 31u;
    return (uint16_t)((texel & VRAM_MASK_BIT) | tr | (tg << 5u) | (tb << 10u));
}

static inline uint16_t pack_clamped_rgb555(int r, int g, int b)
{
    const unsigned ur = (unsigned)r > 255u ? (r < 0 ? 0u : 255u) : (unsigned)r;
    const unsigned ug = (unsigned)g > 255u ? (g < 0 ? 0u : 255u) : (unsigned)g;
    const unsigned ub = (unsigned)b > 255u ? (b < 0 ? 0u : 255u) : (unsigned)b;
    return (uint16_t)((ur >> 3u) | ((ug >> 3u) << 5u) | ((ub >> 3u) << 10u));
}

static inline uint16_t blend_rgb555_weight(uint16_t a, uint16_t b, uint32_t w256)
{
    if (a == b)
        return a;
    const uint32_t inv = 256u - w256;
    const uint32_t r = ((a & 31u) * inv + (b & 31u) * w256 + 128u) >> 8u;
    const uint32_t g = (((a >> 5u) & 31u) * inv + ((b >> 5u) & 31u) * w256 + 128u) >> 8u;
    const uint32_t bl = (((a >> 10u) & 31u) * inv + ((b >> 10u) & 31u) * w256 + 128u) >> 8u;
    return (uint16_t)((a & VRAM_MASK_BIT) | r | (g << 5u) | (bl << 10u));
}

static inline uint16_t blend(uint16_t background, uint16_t color, unsigned mode)
{
    if (mode == 0u) {
        return (uint16_t)((color & VRAM_MASK_BIT) |
                          ((((background & 0x7bdeu) + (color & 0x7bdeu)) >> 1u) +
                           ((background & color) & 0x0421u)));
    }
    uint16_t result = color & VRAM_MASK_BIT;
    for (unsigned shift = 0; shift < 15; shift += 5) {
        const int back = background >> shift & 31;
        const int front = color >> shift & 31;
        int component;
        switch (mode) {
        case 1: component = back + front; break;
        case 2: component = back - front; break;
        default: component = back + (front >> 2); break;
        }
        result |= (uint16_t)(max_int(0, min_int(component, 31)) << shift);
    }
    return result;
}

static void draw_rectangle_band(Gp0BandCtx *ctx, const uint8_t *bytes, uint32_t command)
{
    static const int fixed_size[] = {0, 1, 8, 16};
    PenyuHost *host = ctx->host;
    const PenyuDrawEnv draw = ctx->draw;
    const unsigned op = command >> 24;
    const unsigned mode = op >> 3 & 3;
    const bool textured = (op & 4) != 0;
    const uint32_t xy = read_word(bytes + 4);
    const int x = signed_coord(xy) + draw.offset_x;
    const int y = signed_coord(xy >> 16) + draw.offset_y;
    const uint32_t uv = textured ? read_word(bytes + 8) : 0;
    const uint32_t size = mode == 0 ? read_word(bytes + (textured ? 12 : 8)) : 0;
    const int width = mode == 0 ? (int)(size & VRAM_X_MASK) : fixed_size[mode];
    const int height = mode == 0 ? (int)(size >> 16 & VRAM_Y_MASK) : fixed_size[mode];
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int s = penyu_gpu_hd_scale(host);
    const int hd_width = wide_width * s;
    const bool wide_clip = margin > 0 && draw.left == 0 && draw.right == 319;
    const int x_draw = (wide_clip && !textured && x == 0 && width == 320 && height >= 200) ? -margin : x;
    const int w_draw = (wide_clip && !textured && x == 0 && width == 320 && height >= 200) ? wide_width : width;
    const int clip_left = wide_clip ? -margin : (int)draw.left;
    const int clip_right = wide_clip ? (320 + margin) : (min_int(draw.right, VRAM_X_MASK) + 1);
    const int left = max_int(x_draw, clip_left);
    const int right = min_int(x_draw + w_draw, clip_right);
    int top = max_int(y, draw.top);
    int bottom = min_int(y + height, min_int(draw.bottom, VRAM_Y_MASK) + 1);
    if (left >= right || top >= bottom)
        return;

    const bool offscreen_only = !wide_clip && clip_left >= 320;
    if (ctx->hd_band_only && offscreen_only) {
        /* Offscreen VRAM rectangle draws run once on band 0 only. */
        if (ctx->band_idx != 0)
            return;
    }

    const int band_y0 = ctx->hd_band_only ? ctx->band_y0 : 0;
    const int band_y1 = ctx->hd_band_only ? ctx->band_y1 : (PENYU_VRAM_BANK_HEIGHT * s);
    if (ctx->hd_band_only && !offscreen_only) {
        const int r_top = max_int(top, band_y0 / s);
        const int r_bot = min_int(bottom, (band_y1 + s - 1) / s);
        if (r_top >= r_bot)
            return;
        top = r_top;
        bottom = r_bot;
    }

    const unsigned page = draw.texture_page;
    const Gp0Texture texture = {
        .x = (page & 15) << 6,
        .y = (page & 16) << 4 | (page >> 2 & 512),
        .clut_x = uv >> 12 & 0x3f0,
        .clut_y = uv >> 22,
        .depth = page >> 7 & 3,
    };
    const int u_start = (int)(uv & 255);
    const int v_start = (int)(uv >> 8 & 255);
    const int u_step = (page & 0x1000) ? -1 : 1;
    const int v_step = (page & 0x2000) ? -1 : 1;
    const bool semi_transparent = (op & 2) != 0;
    const uint16_t solid = penyu_gpu_rgb555(command);
    const uint16_t force = ctx->force_mask ? VRAM_MASK_BIT : 0;
    const unsigned blend_mode = page >> 5 & 3;
    const uint8_t tex_filter = host->config.tex_filter;
    const bool smooth_sprite = textured && s > 1 && tex_filter > 0u && !offscreen_only;
    const uint32_t edge_w = 64u;
    uint16_t *vram = penyu_gpu_require_vram(host);
    const uint16_t *palette = vram + texture.clut_y * PENYU_VRAM_WIDTH;
    const bool write_1x = !ctx->hd_band_only || offscreen_only;

    /* Fast path for solid opaque untextured HD rectangles (e.g. screen clears / solid bars). */
    if (!textured && !semi_transparent && !ctx->skip_masked && !write_1x && (s > 1) && !offscreen_only) {
        const int col_l = max_int(left, -margin);
        const int col_r = min_int(right, 320 + margin);
        const int hy0 = max_int(top * s, band_y0);
        const int hy1 = min_int(bottom * s, band_y1);
        if (col_l < col_r && hy0 < hy1) {
            const int hx0 = (col_l + margin) * s;
            const int hx1 = (col_r + margin) * s;
            const uint16_t out_pixel = solid | force;
            for (int hy = hy0; hy < hy1; ++hy) {
                uint16_t *hl = host->hd_vram + (size_t)hy * (size_t)hd_width;
                for (int hx = hx0; hx < hx1; ++hx)
                    hl[hx] = out_pixel;
            }
        }
        return;
    }

    /* Fast 64-bit SWAR path for untextured 50/50 semi-transparent HD rectangles (tints / fog / UI shade). */
    if (!textured && semi_transparent && blend_mode == 0u && !ctx->skip_masked && !write_1x && (s > 1) && !offscreen_only) {
        const int col_l = max_int(left, -margin);
        const int col_r = min_int(right, 320 + margin);
        const int hy0 = max_int(top * s, band_y0);
        const int hy1 = min_int(bottom * s, band_y1);
        if (col_l < col_r && hy0 < hy1) {
            const int hx0 = (col_l + margin) * s;
            const int hx1 = (col_r + margin) * s;
            const uint16_t fg1 = solid;
            const uint64_t fg4 = (uint64_t)fg1 * UINT64_C(0x0001000100010001);
            const uint64_t m_half = UINT64_C(0x7bde7bde7bde7bde);
            const uint64_t m_lsb = UINT64_C(0x0421042104210421);
            const uint64_t m_force = force ? UINT64_C(0x8000800080008000) : (fg4 & UINT64_C(0x8000800080008000));
            const uint64_t fg_half = fg4 & m_half;
            for (int hy = hy0; hy < hy1; ++hy) {
                uint16_t *hl = host->hd_vram + (size_t)hy * (size_t)hd_width;
                int hx = hx0;
                for (; hx + 4 <= hx1; hx += 4) {
                    uint64_t bg4;
                    memcpy(&bg4, hl + hx, sizeof bg4);
                    const uint64_t out4 = m_force | ((((bg4 & m_half) + fg_half) >> 1u) + ((bg4 & fg4) & m_lsb));
                    memcpy(hl + hx, &out4, sizeof out4);
                }
                for (; hx < hx1; ++hx)
                    hl[hx] = blend(hl[hx], fg1, 0u) | force;
            }
        }
        return;
    }

    /* Fast path for 4-bit CLUT opaque HD rectangles (sprites, fonts, dialog boxes, 2D backgrounds). */
    if (textured && !semi_transparent && !ctx->skip_masked && !write_1x && (s > 1) && !offscreen_only &&
        texture.depth == 0u && (draw.texture_mask_x | draw.texture_mask_y) == 0u) {
        uint16_t clut16[16];
        uint16_t clut_mask = 0u;
        for (unsigned i = 0u; i < 16u; ++i) {
            const uint16_t raw = palette[(texture.clut_x + i) & VRAM_X_MASK];
            if (raw) {
                clut_mask |= (uint16_t)(1u << i);
                clut16[i] = ((op & 1u) ? raw : modulate(raw, command)) | force;
            } else {
                clut16[i] = 0u;
            }
        }
        if (clut_mask == 0u)
            return;

        const uint16_t *vram_page = vram + (size_t)texture.y * PENYU_VRAM_WIDTH;
        const unsigned tex_x = texture.x;
        const int col_l = max_int(left, -margin);
        const int col_r = min_int(right, 320 + margin);
        if (col_l >= col_r)
            return;

        for (int row = top; row < bottom; ++row) {
            const int hy_base = row * s;
            const int sy_begin = max_int(0, band_y0 - hy_base);
            const int sy_end = min_int(s, band_y1 - hy_base);
            if (sy_begin >= sy_end)
                continue;
            const unsigned v = (unsigned)(v_start + (row - y) * v_step) & 255u;
            const uint16_t *line_c = vram_page + (size_t)v * PENYU_VRAM_WIDTH;

            if (!smooth_sprite) {
                for (int column = col_l; column < col_r; ++column) {
                    const unsigned u = (unsigned)(u_start + (column - x) * u_step) & 255u;
                    const uint16_t packed = line_c[(tex_x + (u >> 2u)) & VRAM_X_MASK];
                    const unsigned nib = (packed >> ((u & 3u) << 2u)) & 15u;
                    if (((clut_mask >> nib) & 1u) == 0u)
                        continue;
                    const uint16_t out_pixel = clut16[nib];
                    const int hx = (column + margin) * s;
                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        for (int sx = 0; sx < s; ++sx)
                            hl[sx] = out_pixel;
                    }
                }
            } else {
                const unsigned v_up = (row > y) ? ((unsigned)(v_start + (row - 1 - y) * v_step) & 255u) : v;
                const unsigned v_dn = (row + 1 < y + height) ? ((unsigned)(v_start + (row + 1 - y) * v_step) & 255u) : v;
                const uint16_t *line_u = vram_page + (size_t)v_up * PENYU_VRAM_WIDTH;
                const uint16_t *line_d = vram_page + (size_t)v_dn * PENYU_VRAM_WIDTH;
                for (int column = col_l; column < col_r; ++column) {
                    const unsigned u = (unsigned)(u_start + (column - x) * u_step) & 255u;
                    const uint16_t packed_c = line_c[(tex_x + (u >> 2u)) & VRAM_X_MASK];
                    const unsigned nib_c = (packed_c >> ((u & 3u) << 2u)) & 15u;
                    if (((clut_mask >> nib_c) & 1u) == 0u)
                        continue;
                    const uint16_t base_c = clut16[nib_c];
                    const unsigned u_lt = (column > x) ? ((unsigned)(u_start + (column - 1 - x) * u_step) & 255u) : u;
                    const unsigned u_rt = (column + 1 < x + width) ? ((unsigned)(u_start + (column + 1 - x) * u_step) & 255u) : u;
                    const unsigned n_lt = (column > x)
                        ? ((line_c[(tex_x + (u_lt >> 2u)) & VRAM_X_MASK] >> ((u_lt & 3u) << 2u)) & 15u) : 0u;
                    const unsigned n_rt = (column + 1 < x + width)
                        ? ((line_c[(tex_x + (u_rt >> 2u)) & VRAM_X_MASK] >> ((u_rt & 3u) << 2u)) & 15u) : 0u;
                    const unsigned n_up = (row > y)
                        ? ((line_u[(tex_x + (u >> 2u)) & VRAM_X_MASK] >> ((u & 3u) << 2u)) & 15u) : 0u;
                    const unsigned n_dn = (row + 1 < y + height)
                        ? ((line_d[(tex_x + (u >> 2u)) & VRAM_X_MASK] >> ((u & 3u) << 2u)) & 15u) : 0u;
                    const uint16_t t_lt = ((column > x) && ((clut_mask >> n_lt) & 1u)) ? clut16[n_lt] : 0u;
                    const uint16_t t_rt = ((column + 1 < x + width) && ((clut_mask >> n_rt) & 1u)) ? clut16[n_rt] : 0u;
                    const uint16_t t_up = ((row > y) && ((clut_mask >> n_up) & 1u)) ? clut16[n_up] : 0u;
                    const uint16_t t_dn = ((row + 1 < y + height) && ((clut_mask >> n_dn) & 1u)) ? clut16[n_dn] : 0u;

                    const int hx = (column + margin) * s;
                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        const uint16_t v_nb = (sy == 0) ? t_up : ((sy == s - 1) ? t_dn : 0u);
                        const uint16_t c_v = v_nb ? blend_rgb555_weight(base_c, v_nb, edge_w) : base_c;
                        for (int sx = 0; sx < s; ++sx) {
                            const uint16_t h_nb = (sx == 0) ? t_lt : ((sx == s - 1) ? t_rt : 0u);
                            hl[sx] = h_nb ? blend_rgb555_weight(c_v, h_nb, edge_w) : c_v;
                        }
                    }
                }
            }
        }
        return;
    }

    /* Fast path for 8-bit CLUT opaque HD rectangles (portraits, 2D backgrounds, HUD/menus). */
    if (textured && !semi_transparent && !ctx->skip_masked && !write_1x && (s > 1) && !offscreen_only &&
        texture.depth == 1u && (draw.texture_mask_x | draw.texture_mask_y) == 0u) {
        uint16_t clut256[256];
        bool any_opaque = false;
        for (unsigned i = 0u; i < 256u; ++i) {
            const uint16_t raw = palette[(texture.clut_x + i) & VRAM_X_MASK];
            if (raw) {
                clut256[i] = ((op & 1u) ? raw : modulate(raw, command)) | force;
                any_opaque = true;
            } else {
                clut256[i] = 0u;
            }
        }
        if (!any_opaque)
            return;

        const uint16_t *vram_page = vram + (size_t)texture.y * PENYU_VRAM_WIDTH;
        const unsigned tex_x = texture.x;
        const int col_l = max_int(left, -margin);
        const int col_r = min_int(right, 320 + margin);
        if (col_l >= col_r)
            return;

        for (int row = top; row < bottom; ++row) {
            const int hy_base = row * s;
            const int sy_begin = max_int(0, band_y0 - hy_base);
            const int sy_end = min_int(s, band_y1 - hy_base);
            if (sy_begin >= sy_end)
                continue;
            const unsigned v = (unsigned)(v_start + (row - y) * v_step) & 255u;
            const uint16_t *line_c = vram_page + (size_t)v * PENYU_VRAM_WIDTH;

            if (!smooth_sprite) {
                for (int column = col_l; column < col_r; ++column) {
                    const unsigned u = (unsigned)(u_start + (column - x) * u_step) & 255u;
                    const uint16_t packed = line_c[(tex_x + (u >> 1u)) & VRAM_X_MASK];
                    const uint16_t out_pixel = clut256[(packed >> ((u & 1u) << 3u)) & 255u];
                    if (!out_pixel)
                        continue;
                    const int hx = (column + margin) * s;
                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        for (int sx = 0; sx < s; ++sx)
                            hl[sx] = out_pixel;
                    }
                }
            } else {
                const unsigned v_up = (row > y) ? ((unsigned)(v_start + (row - 1 - y) * v_step) & 255u) : v;
                const unsigned v_dn = (row + 1 < y + height) ? ((unsigned)(v_start + (row + 1 - y) * v_step) & 255u) : v;
                const uint16_t *line_u = vram_page + (size_t)v_up * PENYU_VRAM_WIDTH;
                const uint16_t *line_d = vram_page + (size_t)v_dn * PENYU_VRAM_WIDTH;
                for (int column = col_l; column < col_r; ++column) {
                    const unsigned u = (unsigned)(u_start + (column - x) * u_step) & 255u;
                    const unsigned word_idx = (tex_x + (u >> 1u)) & VRAM_X_MASK;
                    const unsigned sh = (u & 1u) << 3u;
                    const uint16_t base_c = clut256[(line_c[word_idx] >> sh) & 255u];
                    if (!base_c)
                        continue;
                    const bool has_lt = (column > x), has_rt = (column + 1 < x + width);
                    const unsigned u_lt = has_lt ? ((unsigned)(u_start + (column - 1 - x) * u_step) & 255u) : u;
                    const unsigned u_rt = has_rt ? ((unsigned)(u_start + (column + 1 - x) * u_step) & 255u) : u;
                    const uint16_t t_lt = has_lt ? clut256[(line_c[(tex_x + (u_lt >> 1u)) & VRAM_X_MASK] >> ((u_lt & 1u) << 3u)) & 255u] : 0u;
                    const uint16_t t_rt = has_rt ? clut256[(line_c[(tex_x + (u_rt >> 1u)) & VRAM_X_MASK] >> ((u_rt & 1u) << 3u)) & 255u] : 0u;
                    const uint16_t t_up = (row > y) ? clut256[(line_u[word_idx] >> sh) & 255u] : 0u;
                    const uint16_t t_dn = (row + 1 < y + height) ? clut256[(line_d[word_idx] >> sh) & 255u] : 0u;

                    const int hx = (column + margin) * s;
                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        const uint16_t v_nb = (sy == 0) ? t_up : ((sy == s - 1) ? t_dn : 0u);
                        const uint16_t c_v = v_nb ? blend_rgb555_weight(base_c, v_nb, edge_w) : base_c;
                        for (int sx = 0; sx < s; ++sx) {
                            const uint16_t h_nb = (sx == 0) ? t_lt : ((sx == s - 1) ? t_rt : 0u);
                            hl[sx] = h_nb ? blend_rgb555_weight(c_v, h_nb, edge_w) : c_v;
                        }
                    }
                }
            }
        }
        return;
    }

    for (int row = top; row < bottom; ++row) {
        uint16_t *line = write_1x ? (vram + (size_t)row * PENYU_VRAM_WIDTH) : NULL;
        uint16_t *wide_line = (write_1x && margin > 0) ? (host->wide_vram + (size_t)row * (size_t)wide_width) : NULL;
        const unsigned v = wrap_uv(v_start + (row - y) * v_step, draw.texture_mask_y, draw.texture_offset_y);
        const unsigned v_up = (row > y)
            ? wrap_uv(v_start + (row - 1 - y) * v_step, draw.texture_mask_y, draw.texture_offset_y) : v;
        const unsigned v_dn = (row + 1 < y + height)
            ? wrap_uv(v_start + (row + 1 - y) * v_step, draw.texture_mask_y, draw.texture_offset_y) : v;

        for (int column = left; column < right; ++column) {
            const bool in_vram = write_1x && (wide_clip ? (column >= 0 && column < 320) : (column >= 0 && column <= VRAM_X_MASK));
            const bool in_wide = wide_line != NULL && column >= -margin && column < 320 + margin;
            const bool in_hd = (s > 1) && !offscreen_only && column >= -margin && column < 320 + margin;

            uint16_t color = solid;
            bool mix = semi_transparent;
            unsigned u = 0;
            if (textured) {
                u = wrap_uv(u_start + (column - x) * u_step, draw.texture_mask_x, draw.texture_offset_x);
                const uint16_t texel = sample_tex_fast(vram, palette, texture, u, v);
                if (!texel)
                    continue;
                color = (op & 1) ? texel : modulate(texel, command);
                mix &= (texel & VRAM_MASK_BIT) != 0;
            }
            const uint16_t base_color = color;

            if (in_wide || in_vram) {
                uint16_t *primary = in_wide ? (wide_line + column + margin) : (line + column);
                if (!ctx->skip_masked || (*primary & VRAM_MASK_BIT) == 0) {
                    const uint16_t out_pixel = (mix ? blend(*primary, base_color, blend_mode) : base_color) | force;
                    if (in_wide)
                        wide_line[column + margin] = out_pixel;
                    if (in_vram)
                        line[column] = out_pixel;
                }
            }

            if (in_hd) {
                const int hx = (column + margin) * s;
                const int hy_base = row * s;
                const int sy_begin = max_int(0, band_y0 - hy_base);
                const int sy_end = min_int(s, band_y1 - hy_base);
                if (sy_begin >= sy_end)
                    continue;

                if (smooth_sprite && !mix) {
                    /* Gentle alpha-safe sub-pixel smoothing on 2D sprites (zero halo, zero blur). */
                    const unsigned u_lt = (column > x)
                        ? wrap_uv(u_start + (column - 1 - x) * u_step, draw.texture_mask_x, draw.texture_offset_x) : u;
                    const unsigned u_rt = (column + 1 < x + width)
                        ? wrap_uv(u_start + (column + 1 - x) * u_step, draw.texture_mask_x, draw.texture_offset_x) : u;
                    uint16_t t_lt = (column > x) ? sample_tex_fast(vram, palette, texture, u_lt, v) : 0u;
                    uint16_t t_rt = (column + 1 < x + width) ? sample_tex_fast(vram, palette, texture, u_rt, v) : 0u;
                    uint16_t t_up = (row > y) ? sample_tex_fast(vram, palette, texture, u, v_up) : 0u;
                    uint16_t t_dn = (row + 1 < y + height) ? sample_tex_fast(vram, palette, texture, u, v_dn) : 0u;
                    if (t_lt && !(op & 1)) t_lt = modulate(t_lt, command);
                    if (t_rt && !(op & 1)) t_rt = modulate(t_rt, command);
                    if (t_up && !(op & 1)) t_up = modulate(t_up, command);
                    if (t_dn && !(op & 1)) t_dn = modulate(t_dn, command);

                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        const uint16_t v_nb = (sy == 0) ? t_up : ((sy == s - 1) ? t_dn : 0u);
                        const uint16_t c_v = v_nb ? blend_rgb555_weight(base_color, v_nb, edge_w) : base_color;
                        for (int sx = 0; sx < s; ++sx) {
                            if (ctx->skip_masked && (hl[sx] & VRAM_MASK_BIT))
                                continue;
                            const uint16_t h_nb = (sx == 0) ? t_lt : ((sx == s - 1) ? t_rt : 0u);
                            const uint16_t c_out = h_nb ? blend_rgb555_weight(c_v, h_nb, edge_w) : c_v;
                            hl[sx] = c_out | force;
                        }
                    }
                } else if (!mix) {
                    const uint16_t out_pixel = base_color | force;
                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        if (!ctx->skip_masked) {
                            for (int sx = 0; sx < s; ++sx)
                                hl[sx] = out_pixel;
                        } else {
                            for (int sx = 0; sx < s; ++sx) {
                                if ((hl[sx] & VRAM_MASK_BIT) == 0)
                                    hl[sx] = out_pixel;
                            }
                        }
                    }
                } else {
                    for (int sy = sy_begin; sy < sy_end; ++sy) {
                        uint16_t *hl = host->hd_vram + (size_t)(hy_base + sy) * (size_t)hd_width + hx;
                        for (int sx = 0; sx < s; ++sx) {
                            if (!ctx->skip_masked || (hl[sx] & VRAM_MASK_BIT) == 0)
                                hl[sx] = blend(hl[sx], base_color, blend_mode) | force;
                        }
                    }
                }
            }
        }
    }
}

static void set_draw_state_ctx(Gp0BandCtx *ctx, unsigned op, uint32_t word)
{
    PenyuDrawEnv *draw = &ctx->draw;
    switch (op) {
    case 0xe1:
        draw->texture_page = (uint16_t)(word & 0x3fff);
        break;
    case 0xe2:
        draw->texture_mask_x = word & 31;
        draw->texture_mask_y = word >> 5 & 31;
        draw->texture_offset_x = word >> 10 & 31;
        draw->texture_offset_y = word >> 15 & 31;
        break;
    case 0xe3:
        draw->left = word & VRAM_X_MASK;
        draw->top = word >> 10 & VRAM_Y_MASK;
        break;
    case 0xe4:
        draw->right = word & VRAM_X_MASK;
        draw->bottom = word >> 10 & VRAM_Y_MASK;
        break;
    case 0xe5:
        draw->offset_x = (int16_t)signed_coord(word);
        draw->offset_y = (int16_t)signed_coord(word >> 11);
        break;
    case 0xe6:
        ctx->force_mask = (word & 1) != 0;
        ctx->skip_masked = (word & 2) != 0;
        break;
    }
}

typedef struct {
    int x;
    int y;
    uint32_t rgb;
    int u;
    int v;
} Gp0Vertex;

typedef struct {
    bool smooth;
    bool textured;
    bool raw;
    bool semi;
    bool dither;
    bool is_sprite_quad;
    unsigned blend_mode;
    Gp0Texture texture;
} Gp0Polygon;

static inline Gp0Vertex vertex(const PenyuDrawEnv *draw, uint32_t xy, uint32_t rgb, uint32_t uv)
{
    return (Gp0Vertex){
        .x = signed_coord(xy) + draw->offset_x,
        .y = signed_coord(xy >> 16) + draw->offset_y,
        .rgb = rgb & 0xffffff,
        .u = uv & 255,
        .v = uv >> 8 & 255,
    };
}

static inline int dither_at(int x, int y)
{
    static const int8_t values[] = {-4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2};
    return values[(y & 3) * 4 + (x & 3)];
}

static inline uint16_t dither_rgb555(uint32_t rgb, int dither)
{
    if (!dither)
        return penyu_gpu_rgb555(rgb);
    uint16_t color = 0;
    for (unsigned channel = 0; channel < 3; ++channel) {
        const int component = (int)(rgb >> (channel * 8) & 255) + dither;
        color |= (uint16_t)((max_int(0, min_int(component, 255)) >> 3) << (channel * 5));
    }
    return color;
}

static inline void write_geometry_pixel_ctx(const Gp0BandCtx *ctx, uint16_t *pixel,
                                            uint16_t color, bool semi, unsigned mode)
{
    if (ctx->skip_masked && (*pixel & VRAM_MASK_BIT))
        return;
    if (semi)
        color = blend(*pixel, color, mode);
    *pixel = color | (ctx->force_mask ? VRAM_MASK_BIT : 0);
}

static inline int edge(Gp0Vertex a, Gp0Vertex b, int x, int y)
{
    return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

static inline int edge_bias(Gp0Vertex a, Gp0Vertex b)
{
    return b.y < a.y || (b.y == a.y && b.x > a.x) ? 0 : -1;
}

static inline uint32_t interpolate_rgb(Gp0Vertex a, Gp0Vertex b, Gp0Vertex c, float wa, float wb, float wc)
{
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const float component = (float)(b.rgb >> shift & 255) * wb + (float)(a.rgb >> shift & 255) * wa +
                                (float)(c.rgb >> shift & 255) * wc;
        rgb |= (uint32_t)component << shift;
    }
    return rgb;
}

static void draw_triangle_band(Gp0BandCtx *ctx, const Gp0Polygon *style, Gp0Vertex a, Gp0Vertex b, Gp0Vertex c)
{
    const int y0 = min_int(a.y, min_int(b.y, c.y));
    const int y1 = max_int(a.y, max_int(b.y, c.y));
    if (y1 - y0 >= PENYU_VRAM_BANK_HEIGHT)
        return;

    PenyuHost *host = ctx->host;
    const PenyuDrawEnv draw = ctx->draw;
    const int top = max_int(y0, draw.top);
    const int bottom = min_int(y1, min_int(draw.bottom, VRAM_Y_MASK) + 1);
    if (top >= bottom)
        return;

    const int s = penyu_gpu_hd_scale(host);
    if (ctx->hd_band_only && s > 1) {
        if (bottom * s <= ctx->band_y0 || top * s >= ctx->band_y1)
            return;
    }

    const int x0 = min_int(a.x, min_int(b.x, c.x));
    const int x1 = max_int(a.x, max_int(b.x, c.x));
    if (x1 - x0 >= PENYU_VRAM_WIDTH)
        return;
    int area = edge(a, b, c.x, c.y);
    if (!area)
        return;
    if (area < 0) {
        const Gp0Vertex previous = b;
        b = c;
        c = previous;
        area = -area;
    }

    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const bool wide_clip = margin > 0 && draw.left == 0 && draw.right == 319;
    const int clip_left = wide_clip ? -margin : (int)draw.left;
    const int clip_right = wide_clip ? (320 + margin) : (min_int(draw.right, VRAM_X_MASK) + 1);
    const int left = max_int(x0, clip_left);
    const int right = min_int(x1, clip_right);
    if (left >= right)
        return;

    const bool hd_target = (s > 1) && (wide_clip || clip_left < 320);
    const bool need_bary = style->smooth || style->textured;
    const uint8_t tex_filter = host->config.tex_filter;
    const bool filter_tex = (tex_filter == 2u) || (tex_filter == 1u && style->is_sprite_quad);
    const bool use_dither = style->dither && !host->config.disable_dither;
    const int u_min = min_int(a.u, min_int(b.u, c.u));
    const int u_max = max_int(a.u, max_int(b.u, c.u));
    const int v_min = min_int(a.v, min_int(b.v, c.v));
    const int v_max = max_int(a.v, max_int(b.v, c.v));
    const uint16_t flat_rgb555 = penyu_gpu_rgb555(a.rgb);
    uint16_t *vram = penyu_gpu_require_vram(host);

    if (hd_target) {
        const int h_top_raw = top * s;
        const int h_bot_raw = bottom * s;
        const int h_top = ctx->hd_band_only ? max_int(h_top_raw, ctx->band_y0) : h_top_raw;
        const int h_bottom = ctx->hd_band_only ? min_int(h_bot_raw, ctx->band_y1) : h_bot_raw;
        if (h_top >= h_bottom)
            return;

        Gp0Vertex ha = a, hb = b, hc = c;
        ha.x *= s; ha.y *= s;
        hb.x *= s; hb.y *= s;
        hc.x *= s; hc.y *= s;

        const int hd_width = wide_width * s;
        const int h_margin = margin * s;
        const int h_left = max_int(left * s, -h_margin);
        const int h_right = min_int(right * s, (320 + margin) * s);
        if (h_left >= h_right)
            return;

        const int h_bias_a = edge_bias(hb, hc);
        const int h_bias_b = edge_bias(hc, ha);
        const int h_bias_c = edge_bias(ha, hb);
        const int h_step_ea = hb.y - hc.y;
        const int h_step_eb = hc.y - ha.y;
        const int h_step_ec = ha.y - hb.y;
        const float h_inv_area = 1.0f / (float)((int64_t)area * (int64_t)(s * s));

        const float dwa_dx = (float)h_step_ea * h_inv_area;
        const float dwb_dx = (float)h_step_eb * h_inv_area;
        const float dwc_dx = (float)h_step_ec * h_inv_area;
        const int32_t du_fp = (int32_t)(((float)a.u * dwa_dx + (float)b.u * dwb_dx + (float)c.u * dwc_dx) * 65536.0f);
        const int32_t dv_fp = (int32_t)(((float)a.v * dwa_dx + (float)b.v * dwb_dx + (float)c.v * dwc_dx) * 65536.0f);
        const float a_r = (float)(a.rgb & 255u), a_g = (float)(a.rgb >> 8 & 255u), a_b = (float)(a.rgb >> 16 & 255u);
        const float b_r = (float)(b.rgb & 255u), b_g = (float)(b.rgb >> 8 & 255u), b_b = (float)(b.rgb >> 16 & 255u);
        const float c_r = (float)(c.rgb & 255u), c_g = (float)(c.rgb >> 8 & 255u), c_b = (float)(c.rgb >> 16 & 255u);
        const int32_t dr_fp = (int32_t)((a_r * dwa_dx + b_r * dwb_dx + c_r * dwc_dx) * 65536.0f);
        const int32_t dg_fp = (int32_t)((a_g * dwa_dx + b_g * dwb_dx + c_g * dwc_dx) * 65536.0f);
        const int32_t db_fp = (int32_t)((a_b * dwa_dx + b_b * dwb_dx + c_b * dwc_dx) * 65536.0f);
        const int flat_r = (int)(a.rgb & 255u);
        const int flat_g = (int)((a.rgb >> 8u) & 255u);
        const int flat_b = (int)((a.rgb >> 16u) & 255u);

        const bool is_textured = style->textured;
        const bool is_smooth = style->smooth;
        const bool is_raw = style->raw;
        const bool is_semi = style->semi;
        const bool fast_opaque = !is_semi && !ctx->skip_masked && !ctx->force_mask;
        const unsigned blend_mode = style->blend_mode;
        const unsigned t_mask_x = draw.texture_mask_x;
        const unsigned t_off_x = draw.texture_offset_x;
        const unsigned t_mask_y = draw.texture_mask_y;
        const unsigned t_off_y = draw.texture_offset_y;
        const Gp0Texture tex = style->texture;
        const uint16_t *palette = vram + tex.clut_y * PENYU_VRAM_WIDTH;

        for (int hy = h_top; hy < h_bottom; ++hy) {
            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
            int ea = edge(hb, hc, h_left, hy);
            int eb = edge(hc, ha, h_left, hy);
            int ec = edge(ha, hb, h_left, hy);

            /* Fast integer skip to first inside pixel on this scanline. */
            int hx = h_left;
            while (hx < h_right && (ea + h_bias_a < 0 || eb + h_bias_b < 0 || ec + h_bias_c < 0)) {
                ++hx;
                ea += h_step_ea;
                eb += h_step_eb;
                ec += h_step_ec;
            }
            if (hx >= h_right)
                continue;

            int32_t u_fp = 0, v_fp = 0;
            int32_t r_fp = flat_r << 16, g_fp = flat_g << 16, b_fp = flat_b << 16;
            if (need_bary) {
                const float wa = (float)ea * h_inv_area;
                const float wb = (float)eb * h_inv_area;
                const float wc = (float)ec * h_inv_area;
                if (is_textured) {
                    u_fp = (int32_t)(((float)a.u * wa + (float)b.u * wb + (float)c.u * wc) * 65536.0f);
                    v_fp = (int32_t)(((float)a.v * wa + (float)b.v * wb + (float)c.v * wc) * 65536.0f);
                }
                if (is_smooth) {
                    r_fp = (int32_t)((a_r * wa + b_r * wb + c_r * wc) * 65536.0f);
                    g_fp = (int32_t)((a_g * wa + b_g * wb + c_g * wc) * 65536.0f);
                    b_fp = (int32_t)((a_b * wa + b_b * wb + c_b * wc) * 65536.0f);
                }
            }

            /* Fast specialized branchless opaque textured loop (handles 85%+ of 3D world & sprites). */
            if (is_textured && fast_opaque) {
                if (!filter_tex) {
                    for (; hx < h_right; ++hx, ea += h_step_ea, eb += h_step_eb, ec += h_step_ec) {
                        if (ea + h_bias_a < 0 || eb + h_bias_b < 0 || ec + h_bias_c < 0)
                            break;
                        int ui = u_fp >> 16;
                        int vi = v_fp >> 16;
                        if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                        if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                        const uint16_t texel = sample_tex_fast(vram, palette, tex,
                                                               wrap_uv(ui, t_mask_x, t_off_x),
                                                               wrap_uv(vi, t_mask_y, t_off_y));
                        u_fp += du_fp;
                        v_fp += dv_fp;
                        if (texel) {
                            if (is_raw) {
                                hd_line[hx] = texel;
                            } else if (is_smooth) {
                                hd_line[hx] = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            } else {
                                hd_line[hx] = modulate_channels(texel, flat_r, flat_g, flat_b);
                            }
                        }
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                    }
                } else {
                    for (; hx < h_right; ++hx, ea += h_step_ea, eb += h_step_eb, ec += h_step_ec) {
                        if (ea + h_bias_a < 0 || eb + h_bias_b < 0 || ec + h_bias_c < 0)
                            break;
                        const uint16_t texel = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                                      u_min, u_max, v_min, v_max,
                                                                      t_mask_x, t_off_x, t_mask_y, t_off_y, 1u);
                        u_fp += du_fp;
                        v_fp += dv_fp;
                        if (texel) {
                            if (is_raw) {
                                hd_line[hx] = texel;
                            } else if (is_smooth) {
                                hd_line[hx] = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            } else {
                                hd_line[hx] = modulate_channels(texel, flat_r, flat_g, flat_b);
                            }
                        }
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                    }
                }
                continue;
            }

            /* General HD triangle loop (semi-transparent, flat, Gouraud untextured, masked). */
            for (; hx < h_right; ++hx, ea += h_step_ea, eb += h_step_eb, ec += h_step_ec) {
                if (ea + h_bias_a < 0 || eb + h_bias_b < 0 || ec + h_bias_c < 0)
                    break;

                uint16_t color;
                bool semi = is_semi;
                if (is_textured) {
                    uint16_t texel;
                    if (filter_tex) {
                        texel = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                       u_min, u_max, v_min, v_max,
                                                       t_mask_x, t_off_x, t_mask_y, t_off_y, 1u);
                    } else {
                        int ui = u_fp >> 16;
                        int vi = v_fp >> 16;
                        if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                        if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                        texel = sample_tex_fast(vram, palette, tex,
                                                wrap_uv(ui, t_mask_x, t_off_x),
                                                wrap_uv(vi, t_mask_y, t_off_y));
                    }
                    u_fp += du_fp;
                    v_fp += dv_fp;
                    if (!texel) {
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                        continue;
                    }
                    semi &= (texel & VRAM_MASK_BIT) != 0;
                    if (is_raw) {
                        color = texel;
                    } else if (is_smooth) {
                        color = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                        r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                    } else {
                        color = modulate_channels(texel, flat_r, flat_g, flat_b);
                    }
                } else if (is_smooth) {
                    if (use_dither) {
                        const int d = dither_at(hx, hy);
                        color = pack_clamped_rgb555((r_fp >> 16) + d, (g_fp >> 16) + d, (b_fp >> 16) + d);
                    } else {
                        color = pack_clamped_rgb555(r_fp >> 16, g_fp >> 16, b_fp >> 16);
                    }
                    r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                } else {
                    color = flat_rgb555;
                }

                write_geometry_pixel_ctx(ctx, hd_line + hx, color, semi, blend_mode);
            }
        }
        return;
    }

    /* 1x native or offscreen VRAM draw (run once on band 0 when called from parallel batch). */
    if (ctx->hd_band_only && ctx->band_idx != 0)
        return;

    const int bias_a = edge_bias(b, c);
    const int bias_b = edge_bias(c, a);
    const int bias_c = edge_bias(a, b);
    const int step_ea = b.y - c.y;
    const int step_eb = c.y - a.y;
    const int step_ec = a.y - b.y;
    const float inverse_area = 1.0f / (float)area;
    const uint16_t *palette = vram + style->texture.clut_y * PENYU_VRAM_WIDTH;
    for (int y = top; y < bottom; ++y) {
        uint16_t *line = vram + (size_t)y * PENYU_VRAM_WIDTH;
        uint16_t *wide_line = margin > 0 ? host->wide_vram + (size_t)y * (size_t)wide_width : NULL;
        int ea = edge(b, c, left, y), eb = edge(c, a, left, y), ec = edge(a, b, left, y);
        bool entered = false;
        for (int x = left; x < right; ++x, ea += step_ea, eb += step_eb, ec += step_ec) {
            if (ea + bias_a < 0 || eb + bias_b < 0 || ec + bias_c < 0) {
                if (entered)
                    break;
                continue;
            }
            entered = true;
            uint16_t color;
            bool semi = style->semi;
            if (need_bary) {
                const float wa = (float)ea * inverse_area;
                const float wb = (float)eb * inverse_area;
                const float wc = (float)ec * inverse_area;
                const uint32_t rgb = style->smooth ? interpolate_rgb(a, b, c, wa, wb, wc) : a.rgb;
                if (style->textured) {
                    const float uf = (float)a.u * wa + (float)b.u * wb + (float)c.u * wc;
                    const float vf = (float)a.v * wa + (float)b.v * wb + (float)c.v * wc;
                    uint16_t texel;
                    if (filter_tex) {
                        texel = sample_tex_filtered_fp(vram, palette, style->texture,
                                                       (int32_t)(uf * 65536.0f), (int32_t)(vf * 65536.0f),
                                                       u_min, u_max, v_min, v_max,
                                                       draw.texture_mask_x, draw.texture_offset_x,
                                                       draw.texture_mask_y, draw.texture_offset_y, 1u);
                    } else {
                        const unsigned u = wrap_uv((int)uf, draw.texture_mask_x, draw.texture_offset_x);
                        const unsigned v = wrap_uv((int)vf, draw.texture_mask_y, draw.texture_offset_y);
                        texel = sample_tex_fast(vram, palette, style->texture, u, v);
                    }
                    if (!texel)
                        continue;
                    semi &= (texel & VRAM_MASK_BIT) != 0;
                    color = style->raw ? texel : modulate(texel, rgb);
                } else {
                    color = dither_rgb555(rgb, use_dither ? dither_at(x, y) : 0);
                }
            } else {
                color = flat_rgb555;
            }
            if (wide_line && x >= -margin && x < 320 + margin)
                write_geometry_pixel_ctx(ctx, wide_line + x + margin, color, semi, style->blend_mode);
            if (wide_clip ? (x >= 0 && x < 320) : (x >= 0 && x <= VRAM_X_MASK))
                write_geometry_pixel_ctx(ctx, line + x, color, semi, style->blend_mode);
        }
    }
}

static inline bool gp0_is_sprite_quad(const Gp0Vertex vertices[4])
{
    const int qx0 = min_int(min_int(vertices[0].x, vertices[1].x), min_int(vertices[2].x, vertices[3].x));
    const int qx1 = max_int(max_int(vertices[0].x, vertices[1].x), max_int(vertices[2].x, vertices[3].x));
    const int qy0 = min_int(min_int(vertices[0].y, vertices[1].y), min_int(vertices[2].y, vertices[3].y));
    const int qy1 = max_int(max_int(vertices[0].y, vertices[1].y), max_int(vertices[2].y, vertices[3].y));
    const int qu0 = min_int(min_int(vertices[0].u, vertices[1].u), min_int(vertices[2].u, vertices[3].u));
    const int qu1 = max_int(max_int(vertices[0].u, vertices[1].u), max_int(vertices[2].u, vertices[3].u));
    const int qv0 = min_int(min_int(vertices[0].v, vertices[1].v), min_int(vertices[2].v, vertices[3].v));
    const int qv1 = max_int(max_int(vertices[0].v, vertices[1].v), max_int(vertices[2].v, vertices[3].v));
    const int dw = qx1 - qx0;
    const int dh = qy1 - qy0;
    if (dw < 4 || dh < 4 || dw > 84 || dh > 96 || (qu1 - qu0) > 64 || (qv1 - qv0) > 64)
        return false;
    /* Characters, villagers, animals, and floating sprites are upright camera-facing billboards.
       Isometric 3D ground tiles, walls, roofs, and fences are angled/skewed, so keep them fast nearest. */
    const bool aligned_01 = (abs_int(vertices[0].y - vertices[1].y) <= 2 &&
                             abs_int(vertices[2].y - vertices[3].y) <= 2 &&
                             abs_int(vertices[0].x - vertices[2].x) <= 2 &&
                             abs_int(vertices[1].x - vertices[3].x) <= 2);
    const bool aligned_02 = (abs_int(vertices[0].x - vertices[1].x) <= 2 &&
                             abs_int(vertices[2].x - vertices[3].x) <= 2 &&
                             abs_int(vertices[0].y - vertices[2].y) <= 2 &&
                             abs_int(vertices[1].y - vertices[3].y) <= 2);
    return aligned_01 || aligned_02;
}

static void draw_polygon_band(Gp0BandCtx *ctx, const uint8_t *bytes, uint32_t command)
{
    const unsigned op = command >> 24;
    const unsigned count = (op & 8) ? 4 : 3;
    Gp0Polygon style = {
        .smooth = (op & 16) != 0,
        .textured = (op & 4) != 0,
        .raw = (op & 1) != 0,
        .semi = (op & 2) != 0,
    };
    const uint32_t flat_color = command & 0xffffff;
    Gp0Vertex vertices[4];
    unsigned cursor = style.smooth ? 0 : 1;
    unsigned page = ctx->draw.texture_page;
    for (unsigned index = 0; index < count; ++index) {
        const uint32_t rgb = style.smooth ? read_word(bytes + cursor++ * 4) : flat_color;
        const uint32_t xy = read_word(bytes + cursor++ * 4);
        const uint32_t uv = style.textured ? read_word(bytes + cursor++ * 4) : 0;
        vertices[index] = vertex(&ctx->draw, xy, rgb, uv);
        if (style.textured && index == 0) {
            style.texture.clut_x = uv >> 12 & 0x3f0;
            style.texture.clut_y = uv >> 22;
        }
        if (style.textured && index == 1)
            page = uv >> 16;
    }
    if (style.textured) {
        ctx->draw.texture_page = (uint16_t)((ctx->draw.texture_page & 0x3400) | (page & 0x09ff));
        style.texture.x = (page & 15) << 6;
        style.texture.y = (page & 16) << 4 | (page >> 2 & 0x600);
        style.texture.depth = page >> 7 & 3;
    }
    style.blend_mode = page >> 5 & 3;
    style.dither = style.smooth && (ctx->draw.texture_page & 0x200) != 0;
    if (count == 4 && style.textured)
        style.is_sprite_quad = gp0_is_sprite_quad(vertices);
    draw_triangle_band(ctx, &style, vertices[0], vertices[1], vertices[2]);
    if (count == 4)
        draw_triangle_band(ctx, &style, vertices[1], vertices[2], vertices[3]);
}

static uint32_t line_color(Gp0Vertex first, Gp0Vertex next, int step, int steps)
{
    if (!steps || first.rgb == next.rgb)
        return first.rgb;
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const int a = (int)(first.rgb >> shift & 255);
        const int b = (int)(next.rgb >> shift & 255);
        rgb |= (uint32_t)(a + (b - a) * step / steps) << shift;
    }
    return rgb;
}

static void draw_line_segment_band(Gp0BandCtx *ctx, Gp0Vertex first, Gp0Vertex next, bool semi)
{
    const int dx = next.x - first.x;
    const int dy = next.y - first.y;
    const int width = dx < 0 ? -dx : dx;
    const int height = dy < 0 ? -dy : dy;
    if (width >= PENYU_VRAM_WIDTH || height >= PENYU_VRAM_BANK_HEIGHT)
        return;

    PenyuHost *host = ctx->host;
    const int steps = max_int(width, height);
    const int bias_x = dx < 0 ? -steps / 2 : steps / 2;
    const int bias_y = dy < 0 ? -steps / 2 : steps / 2;
    const PenyuDrawEnv draw = ctx->draw;
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int s = penyu_gpu_hd_scale(host);
    const bool wide_clip = margin > 0 && draw.left == 0 && draw.right == 319;
    const int clip_left = wide_clip ? -margin : (int)draw.left;
    const int right = wide_clip ? (319 + margin) : min_int(draw.right, VRAM_X_MASK);
    const int bottom = min_int(draw.bottom, VRAM_Y_MASK);
    const bool use_dither = (draw.texture_page & 0x200) != 0 && !host->config.disable_dither;
    const unsigned blend_mode = draw.texture_page >> 5 & 3;
    uint16_t *vram = penyu_gpu_require_vram(host);

    if (!ctx->hd_band_only || (ctx->band_idx == 0 && !wide_clip && clip_left >= 320)) {
        for (int step = 0; step <= steps; ++step) {
            const int x = first.x + (steps ? (step * dx + bias_x) / steps : 0);
            const int y = first.y + (steps ? (step * dy + bias_y) / steps : 0);
            if (x < clip_left || x > right || y < draw.top || y > bottom)
                continue;
            const uint32_t rgb = line_color(first, next, step, steps);
            const uint16_t color = dither_rgb555(rgb, use_dither ? dither_at(x, y) : 0);
            if (margin > 0 && x >= -margin && x < 320 + margin)
                write_geometry_pixel_ctx(ctx, host->wide_vram + (size_t)y * (size_t)wide_width + (x + margin),
                                         color, semi, blend_mode);
            if (wide_clip ? (x >= 0 && x < 320) : (x >= 0 && x <= VRAM_X_MASK))
                write_geometry_pixel_ctx(ctx, vram + (size_t)y * PENYU_VRAM_WIDTH + x, color, semi, blend_mode);
        }
    }
    if (s > 1 && (wide_clip || clip_left < 320)) {
        const int hd_width = wide_width * s;
        const int h_margin = margin * s;
        const int hdx = dx * s;
        const int hdy = dy * s;
        const int hsteps = steps * s;
        const int hbx = hdx < 0 ? -hsteps / 2 : hsteps / 2;
        const int hby = hdy < 0 ? -hsteps / 2 : hsteps / 2;
        const int h_cleft = clip_left * s;
        const int h_cright = (right + 1) * s - 1;
        const int h_ctop = ctx->hd_band_only ? max_int(draw.top * s, ctx->band_y0) : (draw.top * s);
        const int h_cbot = ctx->hd_band_only ? min_int((bottom + 1) * s - 1, ctx->band_y1 - 1) : ((bottom + 1) * s - 1);
        if (h_ctop > h_cbot)
            return;
        for (int step = 0; step <= hsteps; ++step) {
            const int hx = first.x * s + (hsteps ? (step * hdx + hbx) / hsteps : 0);
            const int hy = first.y * s + (hsteps ? (step * hdy + hby) / hsteps : 0);
            if (hx < h_cleft || hx > h_cright || hy < h_ctop || hy > h_cbot)
                continue;
            if (hx < -h_margin || hx >= (320 + margin) * s)
                continue;
            const uint32_t rgb = line_color(first, next, step, hsteps);
            const uint16_t color = penyu_gpu_rgb555(rgb);
            write_geometry_pixel_ctx(ctx, host->hd_vram + (size_t)hy * (size_t)hd_width + (hx + h_margin),
                                     color, semi, blend_mode);
        }
    }
}

static bool line_terminator(uint32_t word)
{
    return (word & 0xf000f000) == 0x50005000;
}

static void draw_lines_band(Gp0BandCtx *ctx, const uint8_t *bytes, uint32_t command, size_t words)
{
    const unsigned op = command >> 24;
    const bool smooth = (op & 16) != 0;
    const bool polyline = (op & 8) != 0;
    Gp0Vertex first = vertex(&ctx->draw, read_word(bytes + 4), command, 0);
    for (size_t index = 2; index < words;) {
        const uint32_t candidate = read_word(bytes + index * 4);
        if (polyline && index > 2 && line_terminator(candidate))
            break;
        const uint32_t rgb = smooth ? candidate : first.rgb;
        if (smooth)
            ++index;
        const Gp0Vertex next = vertex(&ctx->draw, read_word(bytes + index++ * 4), rgb, 0);
        draw_line_segment_band(ctx, first, next, (op & 2) != 0);
        first = next;
    }
}

static size_t line_words(unsigned op, const uint8_t *bytes, size_t available)
{
    const unsigned stride = (op & 16) ? 2 : 1;
    size_t words = 2 + stride;
    if (!(op & 8))
        return words;
    while (words < available) {
        if (line_terminator(read_word(bytes + words * 4)))
            return words + 1;
        if (stride > available - words)
            wasm_rt_trap(WASM_RT_TRAP_OOB);
        words += stride;
    }
    return words;
}

static void upload_vram_rect(PenyuHost *host, const uint8_t *bytes, size_t words)
{
    if (words < 3)
        return;
    const uint32_t xy = read_word(bytes + 4);
    const uint32_t wh = read_word(bytes + 8);
    const unsigned dst_x = xy & VRAM_X_MASK;
    const unsigned dst_y = (xy >> 16) & VRAM_Y_MASK;
    const unsigned width = wh & 0xffffu;
    const unsigned height = (wh >> 16) & 0xffffu;
    if (width == 0 || height == 0)
        return;

    const uint64_t total_pixels = (uint64_t)width * (uint64_t)height;
    const uint64_t avail_pixels = (uint64_t)(words - 3) * 2u;
    const uint64_t count = total_pixels < avail_pixels ? total_pixels : avail_pixels;
    uint16_t *vram = penyu_gpu_require_vram(host);
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int s = penyu_gpu_hd_scale(host);
    const int hd_width = wide_width * s;
    const uint8_t *src = bytes + 12;

    unsigned col = 0;
    unsigned row = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const uint16_t pixel = read_u16_le(src + i * 2u);
        const unsigned vx = (dst_x + col) & VRAM_X_MASK;
        const unsigned vy = (dst_y + row) & VRAM_Y_MASK;
        vram[(size_t)vy * PENYU_VRAM_WIDTH + vx] = pixel;
        if (vx < 320) {
            if (margin > 0)
                host->wide_vram[(size_t)vy * (size_t)wide_width + vx + (unsigned)margin] = pixel;
            if (s > 1) {
                uint16_t *hd_base = host->hd_vram + (size_t)(vy * (unsigned)s) * (size_t)hd_width +
                                    ((int)vx + margin) * s;
                for (int sy = 0; sy < s; ++sy) {
                    uint16_t *hl = hd_base + (size_t)sy * (size_t)hd_width;
                    for (int sx = 0; sx < s; ++sx)
                        hl[sx] = pixel;
                }
            }
        }
        if (++col == width) {
            col = 0;
            ++row;
        }
    }
}

static size_t command_words(unsigned opcode, const uint8_t *bytes, size_t available)
{
    if (opcode <= 1 || (opcode >= 0xe1 && opcode <= 0xe6))
        return 1;
    if (opcode == 2)
        return 3;
    if (opcode >= 0x20 && opcode < 0x40) {
        const unsigned vertices = 3 + ((opcode >> 3) & 1);
        return vertices * (1 + ((opcode >> 2) & 1)) + ((opcode & 16) ? vertices : 1);
    }
    if (opcode >= 0x40 && opcode < 0x60)
        return line_words(opcode, bytes, available);
    if (opcode >= 0x60 && opcode <= 0x7f)
        return 2 + ((opcode >> 2) & 1) + ((opcode & 0x18) == 0);
    if (opcode >= 0x80 && opcode <= 0x9f)
        return 4;
    if (opcode >= 0xa0 && opcode <= 0xbf) {
        if (available < 3)
            return available;
        const uint32_t wh = read_word(bytes + 8);
        const uint64_t width = wh & 0xffffu;
        const uint64_t height = (wh >> 16) & 0xffffu;
        const uint64_t data_words = (width * height + 1u) / 2u;
        const uint64_t total = 3u + data_words;
        return total > available ? available : (size_t)total;
    }
    if (opcode >= 0xc0 && opcode <= 0xdf)
        return available < 3 ? available : 3;
    return 0;
}

static inline bool is_barrier_op(unsigned op)
{
    return op == 2u || (op >= 0x80u && op <= 0xbfu);
}

static void execute_draw_cmd_band(Gp0BandCtx *ctx, const Gp0RecordedCmd *cmd)
{
    const unsigned op = cmd->op;
    if (op >= 0xe1 && op <= 0xe6) {
        set_draw_state_ctx(ctx, op, cmd->word);
    } else if (op >= 0x60 && op <= 0x7f) {
        draw_rectangle_band(ctx, cmd->bytes, cmd->word);
    } else if (op >= 0x40 && op < 0x60) {
        draw_lines_band(ctx, cmd->bytes, cmd->word, cmd->words);
    } else if (op >= 0x20 && op < 0x40) {
        draw_polygon_band(ctx, cmd->bytes, cmd->word);
    }
}

static void execute_barrier_cmd(PenyuHost *host, const Gp0RecordedCmd *cmd)
{
    const unsigned op = cmd->op;
    if (op >= 0xa0 && op <= 0xbf) {
        upload_vram_rect(host, cmd->bytes, cmd->words);
    } else if (op >= 0x80 && op <= 0x9f) {
        penyu_gpu_copy_vram(host, read_word(cmd->bytes + 4), read_word(cmd->bytes + 8), read_word(cmd->bytes + 12));
    } else if (op == 2) {
        const uint32_t xy = read_word(cmd->bytes + 4);
        const uint32_t size = read_word(cmd->bytes + 8);
        const unsigned width = ((size & VRAM_X_MASK) + 15) & ~15u;
        penyu_gpu_fill_base(host, (int)(xy & 0x3f0), (int)(xy >> 16 & VRAM_Y_MASK),
                            width, size >> 16 & VRAM_Y_MASK, penyu_gpu_rgb555(cmd->word));
    }
}

/* ============================================================================
 *  Pre-parsed Strip-Binned 6-Core Dynamic Work-Stealing GP0 Rasterizer
 * ============================================================================ */

enum {
    GP0_F_TEXTURED    = 1u << 0,
    GP0_F_SMOOTH      = 1u << 1,
    GP0_F_RAW         = 1u << 2,
    GP0_F_SEMI        = 1u << 3,
    GP0_F_FILTER_TEX  = 1u << 4,
    GP0_F_DITHER      = 1u << 5,
    GP0_F_FAST_OPAQUE = 1u << 6,
    GP0_F_MOD_CLUT4   = 1u << 7,
    GP0_F_RAW_CLUT4   = 1u << 8,
};

typedef enum {
    GP0_OP_TRI = 0,
    GP0_OP_RECT = 1,
    GP0_OP_LINE = 2,
} Gp0OpKind;

typedef struct {
    Gp0OpKind kind;
    int h_top;     /* inclusive HD Y */
    int h_bottom;  /* exclusive HD Y */

    /* Snapshot for GP0_OP_RECT / GP0_OP_LINE (and mask bits for general GP0_OP_TRI) */
    Gp0RecordedCmd raw_cmd;
    PenyuDrawEnv draw;
    bool force_mask;
    bool skip_masked;

    /* Precomputed HD triangle setup (computed once per triangle on main thread) */
    int h_left;
    int h_right;
    int ha_x, ha_y, hb_x, hb_y, hc_x, hc_y;
    int h_bias_a, h_bias_b, h_bias_c;
    int h_step_ea, h_step_eb, h_step_ec;
    int h_step_ea_y, h_step_eb_y, h_step_ec_y;
    int64_t u0_32, v0_32, r0_32, g0_32, b0_32;
    int64_t du_dx_32, dv_dx_32, dr_dx_32, dg_dx_32, db_dx_32;
    int64_t du_dy_32, dv_dy_32, dr_dy_32, dg_dy_32, db_dy_32;
    int32_t du_fp, dv_fp;
    int32_t dr_fp, dg_fp, db_fp;
    int u_min, u_max, v_min, v_max;
    int flat_r, flat_g, flat_b;
    uint16_t flat_rgb555;
    Gp0Texture tex;
    unsigned blend_mode;
    unsigned t_mask_x, t_off_x, t_mask_y, t_off_y;
    uint16_t flags;
    uint8_t tex_mode;
    uint16_t mod_clut[16];
    uint16_t mod_clut_mask; /* bit i = 1 iff raw 4-bit CLUT entry i != 0 */
    uint64_t swar_clut[16]; /* pre-unpacked r|(g<<16)|(b<<32)|(semi<<48) for 4-tap/2-tap SWAR */
} Gp0PreparedOp;

typedef enum {
    GP0_JOB_BAND = 0,
    GP0_JOB_ROWS = 1,
} Gp0JobKind;

typedef struct {
    Gp0RecordedCmd *cmds;
    size_t cmd_cap;

    /* Pre-parsed HD ops and per-strip CSR bin lists (reused across frames, zero steady-state alloc) */
    Gp0PreparedOp *ops;
    size_t ops_cap;
    size_t ops_len;
    uint32_t *strip_items;
    size_t strip_items_cap;
    uint32_t strip_offsets[GP0_MAX_STRIPS + 1];
    int strip_y0[GP0_MAX_STRIPS];
    int strip_y1[GP0_MAX_STRIPS];
    int num_strips;
    int next_strip;

    Gp0JobKind job_kind;

    /* Current parallel GP0 batch host & scale */
    PenyuHost *job_host;
    int job_hd_scale;
    int thread_count;

    /* Generic parallel row-slice job descriptor (used by 720p convert/blit) */
    PenyuParallelRowFn row_fn;
    void *row_ctx;
    int row_total;
    int row_granularity;

#ifdef HMBTN_GP0_USE_ORBIS_THREADS
    OrbisPthread workers[GP0_MAX_WORKERS - 1];
    int worker_indices[GP0_MAX_WORKERS - 1];
    OrbisPthreadMutex mutex;
    OrbisPthreadCond cond_start;
    OrbisPthreadCond cond_done;
    uint32_t generation;
    int pending_workers;
    bool shutdown;
    bool pool_init_attempted;
    bool pool_ready;
#endif
} Gp0Pool;

static Gp0Pool g_gp0_pool = { .thread_count = 1 };
static uint32_t g_gp0_tris_accum = 0;
static uint32_t g_gp0_filt_tris_accum = 0;
static uint64_t g_gp0_walk_us_accum = 0;
static uint64_t g_gp0_bar_us_accum = 0;
static uint64_t g_gp0_prep_us_accum = 0;
static uint64_t g_gp0_band_us_accum = 0;
static uint32_t g_gp0_bar_cnt_accum = 0;
static uint32_t g_gp0_rect_cnt_accum = 0;

static inline uint64_t rgb555_to_swar64(uint16_t c)
{
    return (uint64_t)(c & 31u) |
           ((uint64_t)((c >> 5u) & 31u) << 16u) |
           ((uint64_t)((c >> 10u) & 31u) << 32u) |
           ((uint64_t)((c >> 15u) & 1u) << 48u);
}

static inline uint16_t swar64_combine4(uint64_t s00, uint64_t s10, uint64_t s01, uint64_t s11,
                                       uint32_t w00, uint32_t w10, uint32_t w01, uint32_t w11)
{
    const uint64_t sum = s00 * w00 + s10 * w10 + s01 * w01 + s11 * w11 + UINT64_C(0x0000008000800080);
    uint16_t out = (uint16_t)(((sum >> 8u) & 31u) | (((sum >> 24u) & 31u) << 5u) | (((sum >> 40u) & 31u) << 10u));
    if ((sum >> 48u) >= 128u)
        out |= VRAM_MASK_BIT;
    return out ? out : 1u;
}

static inline uint16_t swar64_combine2(uint64_t s0, uint64_t s1, uint32_t w)
{
    const uint64_t sum = s0 * (256u - w) + s1 * w + UINT64_C(0x0000008000800080);
    uint16_t out = (uint16_t)(((sum >> 8u) & 31u) | (((sum >> 24u) & 31u) << 5u) | (((sum >> 40u) & 31u) << 10u));
    if ((sum >> 48u) >= 128u)
        out |= VRAM_MASK_BIT;
    return out ? out : 1u;
}

static inline int fetch_clut4_cell_swar64(const uint16_t *l0, const uint16_t *l1,
                                          const uint16_t clut16[16], const uint64_t swar_clut[16],
                                          uint16_t clut_mask, unsigned tex_x,
                                          int u0, int u_max,
                                          uint64_t *s00, uint64_t *s10, uint64_t *s01, uint64_t *s11,
                                          uint16_t *flat_c)
{
    const int u1 = u0 + (u0 < u_max);
    const unsigned ux0 = (tex_x + ((unsigned)u0 >> 2u)) & VRAM_X_MASK;
    const unsigned ux1 = (tex_x + ((unsigned)u1 >> 2u)) & VRAM_X_MASK;
    const unsigned sh0 = ((unsigned)u0 & 3u) << 2u;
    const unsigned sh1 = ((unsigned)u1 & 3u) << 2u;
    const unsigned n00 = (l0[ux0] >> sh0) & 15u;
    const unsigned n10 = (l0[ux1] >> sh1) & 15u;
    const unsigned n01 = (l1[ux0] >> sh0) & 15u;
    const unsigned n11 = (l1[ux1] >> sh1) & 15u;
    if (n00 == n10 && n00 == n01 && n00 == n11) {
        if ((clut_mask >> n00) & 1u) {
            const uint64_t sw = swar_clut[n00];
            *flat_c = clut16[n00];
            *s00 = sw; *s10 = sw; *s01 = sw; *s11 = sw;
            return 1;
        }
        return 0;
    }
    if (((clut_mask >> n00) & (clut_mask >> n10) &
         (clut_mask >> n01) & (clut_mask >> n11) & 1u)) {
        *s00 = swar_clut[n00]; *s10 = swar_clut[n10];
        *s01 = swar_clut[n01]; *s11 = swar_clut[n11];
        return 2;
    }
    return 3;
}

static inline int fetch_clut8_cell_swar64(const uint16_t *l0, const uint16_t *l1,
                                          const uint16_t *palette, unsigned tex_x, unsigned clut_x,
                                          int u0, int u_max,
                                          uint64_t *s00, uint64_t *s10, uint64_t *s01, uint64_t *s11,
                                          uint16_t *flat_c)
{
    const int u1 = u0 + (u0 < u_max);
    const unsigned ux0 = (tex_x + ((unsigned)u0 >> 1u)) & VRAM_X_MASK;
    const unsigned ux1 = (tex_x + ((unsigned)u1 >> 1u)) & VRAM_X_MASK;
    const unsigned sh0 = ((unsigned)u0 & 1u) << 3u;
    const unsigned sh1 = ((unsigned)u1 & 1u) << 3u;
    const uint16_t c00 = palette[(clut_x + ((l0[ux0] >> sh0) & 255u)) & VRAM_X_MASK];
    const uint16_t c10 = palette[(clut_x + ((l0[ux1] >> sh1) & 255u)) & VRAM_X_MASK];
    const uint16_t c01 = palette[(clut_x + ((l1[ux0] >> sh0) & 255u)) & VRAM_X_MASK];
    const uint16_t c11 = palette[(clut_x + ((l1[ux1] >> sh1) & 255u)) & VRAM_X_MASK];
    if (c00 == c10 && c00 == c01 && c00 == c11) {
        *flat_c = c00;
        if (c00) {
            const uint64_t sw = rgb555_to_swar64(c00);
            *s00 = sw; *s10 = sw; *s01 = sw; *s11 = sw;
            return 1;
        }
        return 0;
    }
    if (c00 && c10 && c01 && c11) {
        *s00 = rgb555_to_swar64(c00); *s10 = rgb555_to_swar64(c10);
        *s01 = rgb555_to_swar64(c01); *s11 = rgb555_to_swar64(c11);
        return 2;
    }
    return 3;
}

static inline int fetch_tex_cell_swar64(const uint16_t *vram, const uint16_t *palette,
                                        Gp0Texture tex, unsigned t_mask_x, unsigned t_off_x,
                                        unsigned t_mask_y, unsigned t_off_y,
                                        int u0, int v0, int u_max, int v_max,
                                        uint64_t *s00, uint64_t *s10, uint64_t *s01, uint64_t *s11,
                                        uint16_t *flat_c)
{
    const int u1 = u0 + (u0 < u_max);
    const int v1 = v0 + (v0 < v_max);
    const unsigned wu0 = wrap_uv(u0, t_mask_x, t_off_x);
    const unsigned wu1 = wrap_uv(u1, t_mask_x, t_off_x);
    const unsigned wv0 = wrap_uv(v0, t_mask_y, t_off_y);
    const unsigned wv1 = wrap_uv(v1, t_mask_y, t_off_y);
    const uint16_t t00 = sample_tex_fast(vram, palette, tex, wu0, wv0);
    const uint16_t t10 = sample_tex_fast(vram, palette, tex, wu1, wv0);
    const uint16_t t01 = sample_tex_fast(vram, palette, tex, wu0, wv1);
    const uint16_t t11 = sample_tex_fast(vram, palette, tex, wu1, wv1);
    if (t00 == t10 && t00 == t01 && t00 == t11) {
        *flat_c = t00;
        return t00 ? 1 : 0;
    }
    if (t00 && t10 && t01 && t11) {
        *s00 = rgb555_to_swar64(t00);
        *s10 = rgb555_to_swar64(t10);
        *s01 = rgb555_to_swar64(t01);
        *s11 = rgb555_to_swar64(t11);
        return 2;
    }
    return 3;
}

#if defined(__SSE2__)
static inline uint32_t sse2_combine4_modulate_2px(uint64_t a00, uint64_t a10, uint64_t a01, uint64_t a11,
                                                  uint64_t b00, uint64_t b10, uint64_t b01, uint64_t b11,
                                                  uint32_t fu0, uint32_t fv0, uint32_t fu1, uint32_t fv1,
                                                  int r0, int g0, int b0, int r1, int g1, int b1)
{
    const uint32_t iu0 = 256u - fu0, iv0 = 256u - fv0;
    const uint32_t iu1 = 256u - fu1, iv1 = 256u - fv1;
    const uint16_t w00_0 = (uint16_t)((iu0 * iv0) >> 8u);
    const uint16_t w10_0 = (uint16_t)((fu0 * iv0) >> 8u);
    const uint16_t w01_0 = (uint16_t)((iu0 * fv0) >> 8u);
    const uint16_t w11_0 = (uint16_t)(256u - w00_0 - w10_0 - w01_0);
    const uint16_t w00_1 = (uint16_t)((iu1 * iv1) >> 8u);
    const uint16_t w10_1 = (uint16_t)((fu1 * iv1) >> 8u);
    const uint16_t w01_1 = (uint16_t)((iu1 * fv1) >> 8u);
    const uint16_t w11_1 = (uint16_t)(256u - w00_1 - w10_1 - w01_1);

    const __m128i vw00 = _mm_set_epi64x((int64_t)((uint64_t)w00_1 * UINT64_C(0x0001000100010001)),
                                        (int64_t)((uint64_t)w00_0 * UINT64_C(0x0001000100010001)));
    const __m128i vw10 = _mm_set_epi64x((int64_t)((uint64_t)w10_1 * UINT64_C(0x0001000100010001)),
                                        (int64_t)((uint64_t)w10_0 * UINT64_C(0x0001000100010001)));
    const __m128i vw01 = _mm_set_epi64x((int64_t)((uint64_t)w01_1 * UINT64_C(0x0001000100010001)),
                                        (int64_t)((uint64_t)w01_0 * UINT64_C(0x0001000100010001)));
    const __m128i vw11 = _mm_set_epi64x((int64_t)((uint64_t)w11_1 * UINT64_C(0x0001000100010001)),
                                        (int64_t)((uint64_t)w11_0 * UINT64_C(0x0001000100010001)));

    const __m128i vs00 = _mm_set_epi64x((int64_t)b00, (int64_t)a00);
    const __m128i vs10 = _mm_set_epi64x((int64_t)b10, (int64_t)a10);
    const __m128i vs01 = _mm_set_epi64x((int64_t)b01, (int64_t)a01);
    const __m128i vs11 = _mm_set_epi64x((int64_t)b11, (int64_t)a11);

    const __m128i v_128 = _mm_setr_epi16(128, 128, 128, 0, 128, 128, 128, 0);
    const __m128i v_semi_thresh = _mm_setr_epi16(0, 0, 0, 127, 0, 0, 0, 127);
    const __m128i v_semi_mask = _mm_setr_epi16(0, 0, 0, 1, 0, 0, 0, 1);
    const __m128i v_r1 = _mm_setr_epi16(1, 0, 0, 0, 1, 0, 0, 0);
    const __m128i v_31 = _mm_setr_epi16(31, 31, 31, 0, 31, 31, 31, 0);
    const __m128i v_255 = _mm_set1_epi16(255);
    const __m128i v_zero = _mm_setzero_si128();
    const __m128i v_pack_mul = _mm_setr_epi16(1, 32, 1024, (int16_t)0x8000, 1, 32, 1024, (int16_t)0x8000);

    const __m128i sum = _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(vs00, vw00), _mm_mullo_epi16(vs10, vw10)),
                                      _mm_add_epi16(_mm_mullo_epi16(vs01, vw01), _mm_mullo_epi16(vs11, vw11)));
    __m128i rgb = _mm_srli_epi16(_mm_add_epi16(sum, v_128), 8);
    const __m128i semi_flag = _mm_and_si128(_mm_cmpgt_epi16(sum, v_semi_thresh), v_semi_mask);
    const __m128i comb_pre = _mm_or_si128(rgb, semi_flag);
    const __m128i nz_fix = _mm_and_si128(_mm_cmpeq_epi16(_mm_sad_epu8(comb_pre, v_zero), v_zero), v_r1);
    rgb = _mm_or_si128(rgb, nz_fix);

    const __m128i vrgb_raw = _mm_setr_epi16(
        (int16_t)(r0 < -1 ? -1 : (r0 > 256 ? 256 : r0)),
        (int16_t)(g0 < -1 ? -1 : (g0 > 256 ? 256 : g0)),
        (int16_t)(b0 < -1 ? -1 : (b0 > 256 ? 256 : b0)), 0,
        (int16_t)(r1 < -1 ? -1 : (r1 > 256 ? 256 : r1)),
        (int16_t)(g1 < -1 ? -1 : (g1 > 256 ? 256 : g1)),
        (int16_t)(b1 < -1 ? -1 : (b1 > 256 ? 256 : b1)), 0);
    const __m128i vrgb = _mm_min_epi16(v_255, _mm_max_epi16(v_zero, vrgb_raw));
    const __m128i mod_rgb = _mm_min_epi16(v_31, _mm_srli_epi16(_mm_mullo_epi16(rgb, vrgb), 7));
    const __m128i final_lanes = _mm_or_si128(mod_rgb, semi_flag);
    const __m128i sh = _mm_mullo_epi16(final_lanes, v_pack_mul);
    const __m128i h1 = _mm_or_si128(sh, _mm_srli_epi32(sh, 16));
    const __m128i h2 = _mm_or_si128(h1, _mm_srli_epi64(h1, 32));
    const __m128i packed = _mm_unpacklo_epi16(h2, _mm_srli_si128(h2, 8));
    return (uint32_t)_mm_cvtsi128_si32(packed);
}
#endif

/* Fast 4-bit CLUT pre-modulated filtered sampler for character billboards with constant scanline V. */
static inline bool sample_clut4_filtered_const_v(const uint16_t *line0, const uint16_t *line1,
                                                 const uint16_t mod_clut[16], const uint64_t swar_clut[16],
                                                 uint16_t clut_mask, unsigned tex_x, int32_t u_fp,
                                                 int u_min, int u_max, uint32_t fv, uint8_t mode,
                                                 uint16_t *out_color)
{
    const int32_t u_lo = u_min << 16;
    const int32_t u_hi = u_max << 16;
    int32_t uc = u_fp - 32768;
    if (uc < u_lo) uc = u_lo; else if (uc > u_hi) uc = u_hi;

    int u0 = uc >> 16;
    uint32_t fu = (uint32_t)((uc >> 8) & 255);
    if (mode == 1u)
        fu = (fu <= 64u) ? 0u : ((fu >= 192u) ? 256u : ((fu - 64u) << 1u));
    if (fu == 256u) {
        if (u0 < u_max) ++u0;
        fu = 0u;
    }

    const unsigned ux0 = (tex_x + ((unsigned)u0 >> 2u)) & VRAM_X_MASK;
    const unsigned sh0 = ((unsigned)u0 & 3u) << 2u;
    const unsigned n00 = (line0[ux0] >> sh0) & 15u;
    const bool o00 = ((clut_mask >> n00) & 1u) != 0u;

    if ((fu | fv) == 0u) {
        if (!o00)
            return false;
        *out_color = mod_clut[n00];
        return true;
    }

    if (fv == 0u) {
        const int u1 = (u0 < u_max) ? (u0 + 1) : u0;
        const unsigned ux1 = (tex_x + ((unsigned)u1 >> 2u)) & VRAM_X_MASK;
        const unsigned n10 = (line0[ux1] >> (((unsigned)u1 & 3u) << 2u)) & 15u;
        const bool o10 = ((clut_mask >> n10) & 1u) != 0u;
        if (n00 == n10) {
            if (!o00) return false;
            *out_color = mod_clut[n00];
            return true;
        }
        if (o00 && o10) {
            *out_color = swar64_combine2(swar_clut[n00], swar_clut[n10], fu);
            return true;
        }
        if (o00 && fu < 128u) { *out_color = mod_clut[n00]; return true; }
        if (o10 && fu >= 128u) { *out_color = mod_clut[n10]; return true; }
        return false;
    }

    const unsigned n01 = (line1[ux0] >> sh0) & 15u;
    const bool o01 = ((clut_mask >> n01) & 1u) != 0u;
    if (fu == 0u) {
        if (n00 == n01) {
            if (!o00) return false;
            *out_color = mod_clut[n00];
            return true;
        }
        if (o00 && o01) {
            *out_color = swar64_combine2(swar_clut[n00], swar_clut[n01], fv);
            return true;
        }
        if (o00 && fv < 128u) { *out_color = mod_clut[n00]; return true; }
        if (o01 && fv >= 128u) { *out_color = mod_clut[n01]; return true; }
        return false;
    }

    const int u1 = (u0 < u_max) ? (u0 + 1) : u0;
    const unsigned ux1 = (tex_x + ((unsigned)u1 >> 2u)) & VRAM_X_MASK;
    const unsigned sh1 = ((unsigned)u1 & 3u) << 2u;
    const unsigned n10 = (line0[ux1] >> sh1) & 15u;
    const unsigned n11 = (line1[ux1] >> sh1) & 15u;
    const bool o10 = ((clut_mask >> n10) & 1u) != 0u;
    const bool o11 = ((clut_mask >> n11) & 1u) != 0u;

    if (n00 == n10 && n00 == n01 && n00 == n11) {
        if (!o00) return false;
        *out_color = mod_clut[n00];
        return true;
    }

    const uint32_t inv_u = 256u - fu;
    const uint32_t inv_v = 256u - fv;
    const uint32_t w00 = (inv_u * inv_v) >> 8u;
    const uint32_t w10 = (fu    * inv_v) >> 8u;
    const uint32_t w01 = (inv_u * fv)    >> 8u;
    const uint32_t w11 = 256u - w00 - w10 - w01;

    if (o00 && o10 && o01 && o11) {
        *out_color = swar64_combine4(swar_clut[n00], swar_clut[n10], swar_clut[n01], swar_clut[n11],
                                     w00, w10, w01, w11);
        return true;
    }

    uint32_t opaque_w = 0u, semi_w = 0u;
    uint32_t r_sum = 0u, g_sum = 0u, b_sum = 0u;
    const bool os[4] = {o00, o10, o01, o11};
    const uint16_t ts[4] = {mod_clut[n00], mod_clut[n10], mod_clut[n01], mod_clut[n11]};
    const uint32_t ws[4] = {w00, w10, w01, w11};
    for (int k = 0; k < 4; ++k) {
        if (os[k] && ws[k]) {
            const uint16_t t = ts[k];
            const uint32_t w = ws[k];
            opaque_w += w;
            if (t & VRAM_MASK_BIT) semi_w += w;
            r_sum += (uint32_t)(t & 31u) * w;
            g_sum += (uint32_t)((t >> 5u) & 31u) * w;
            b_sum += (uint32_t)((t >> 10u) & 31u) * w;
        }
    }
    if (opaque_w < 128u)
        return false;
    const uint32_t half = opaque_w >> 1u;
    uint32_t r = (r_sum + half) / opaque_w;
    uint32_t g = (g_sum + half) / opaque_w;
    uint32_t b = (b_sum + half) / opaque_w;
    if (r > 31u) r = 31u;
    if (g > 31u) g = 31u;
    if (b > 31u) b = 31u;
    uint16_t out = (uint16_t)(r | (g << 5u) | (b << 10u));
    if (semi_w * 2u >= opaque_w)
        out |= VRAM_MASK_BIT;
    *out_color = out ? out : 1u;
    return true;
}

/* Cell-cached Path 2 scanline rasterizer for constant-V character billboards. */
static inline void rasterize_clut4_const_v_span(const uint16_t *line0, const uint16_t *line1,
                                                const uint16_t mod_clut[16], const uint64_t swar_clut[16],
                                                uint16_t clut_mask, unsigned tex_x,
                                                int32_t u_fp, int32_t du_fp,
                                                int u_min, int u_max, uint32_t fv, uint8_t mode,
                                                uint16_t *hd_line, int hx_start, int hx_end)
{
    const int32_t u_lo = u_min << 16;
    const int32_t u_hi = u_max << 16;
    const uint32_t inv_v = 256u - fv;
    int prev_u0 = -1;
    uint64_t s00 = 0u, s10 = 0u, s01 = 0u, s11 = 0u;
    uint16_t flat_c = 0u;
    uint16_t base00_c = 0u;
    int cell_state = 0;

    for (int hx = hx_start; hx < hx_end; ++hx, u_fp += du_fp) {
        int32_t uc = u_fp - 32768;
        if (uc < u_lo) uc = u_lo; else if (uc > u_hi) uc = u_hi;
        int u0 = uc >> 16;
        uint32_t fu = (uint32_t)((uc >> 8) & 255);
        if (mode == 1u) {
            fu = (fu <= 64u) ? 0u : ((fu >= 192u) ? 256u : ((fu - 64u) << 1u));
            if (fu == 256u) {
                if (u0 < u_max) ++u0;
                fu = 0u;
            }
        }
        if (u0 != prev_u0) {
            prev_u0 = u0;
            const unsigned n00 = (line0[(tex_x + ((unsigned)u0 >> 2u)) & VRAM_X_MASK] >> (((unsigned)u0 & 3u) << 2u)) & 15u;
            base00_c = mod_clut[n00];
            cell_state = fetch_clut4_cell_swar64(line0, line1, mod_clut, swar_clut, clut_mask,
                                                 tex_x, u0, u_max, &s00, &s10, &s01, &s11, &flat_c);
        }
        if (cell_state == 0)
            continue;
        if (cell_state == 1) {
            hd_line[hx] = flat_c;
            continue;
        }
        if (cell_state == 2) {
            if (fu == 0u) {
                hd_line[hx] = (fv == 0u) ? base00_c : swar64_combine2(s00, s01, fv);
                continue;
            }
            const uint32_t inv_u = 256u - fu;
            const uint32_t w00 = (inv_u * inv_v) >> 8u;
            const uint32_t w10 = (fu    * inv_v) >> 8u;
            const uint32_t w01 = (inv_u * fv)    >> 8u;
            hd_line[hx] = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, 256u - w00 - w10 - w01);
        } else {
            uint16_t c;
            if (sample_clut4_filtered_const_v(line0, line1, mod_clut, swar_clut, clut_mask,
                                              tex_x, u_fp, u_min, u_max, fv, mode, &c)) {
                hd_line[hx] = c;
            }
        }
    }
}

static inline bool sample_clut4_filtered_2d(const uint16_t *vram_page,
                                             const uint16_t clut16[16], const uint64_t swar_clut[16],
                                             uint16_t clut_mask, unsigned tex_x, int32_t u_fp, int32_t v_fp,
                                             int u_min, int u_max, int v_min, int v_max,
                                             uint8_t mode, uint16_t *out_color)
{
    const int32_t v_lo = v_min << 16;
    const int32_t v_hi = v_max << 16;
    int32_t vc = v_fp - 32768;
    if (vc < v_lo) vc = v_lo; else if (vc > v_hi) vc = v_hi;
    int v0 = vc >> 16;
    uint32_t fv = (uint32_t)((vc >> 8) & 255);
    if (mode == 1u)
        fv = (fv <= 64u) ? 0u : ((fv >= 192u) ? 256u : ((fv - 64u) << 1u));
    if (fv == 256u) {
        if (v0 < v_max) ++v0;
        fv = 0u;
    }
    const int v1 = (v0 < v_max) ? (v0 + 1) : v0;
    const uint16_t *line0 = vram_page + (size_t)(unsigned)v0 * PENYU_VRAM_WIDTH;
    const uint16_t *line1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
    return sample_clut4_filtered_const_v(line0, line1, clut16, swar_clut, clut_mask, tex_x,
                                         u_fp, u_min, u_max, fv, mode, out_color);
}

static void rasterize_prepared_tri_strip(PenyuHost *host, const Gp0PreparedOp *op,
                                         int band_y0, int band_y1, int s)
{
    const int h_top = max_int(op->h_top, band_y0);
    const int h_bottom = min_int(op->h_bottom, band_y1);
    if (h_top >= h_bottom)
        return;

    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int hd_width = wide_width * s;
    const int h_margin = margin * s;
    const int h_left = op->h_left;
    const int h_right = op->h_right;
    const int max_d = h_right - h_left - 1;

    const int h_bias_a = op->h_bias_a;
    const int h_bias_b = op->h_bias_b;
    const int h_bias_c = op->h_bias_c;
    const int h_step_ea = op->h_step_ea;
    const int h_step_eb = op->h_step_eb;
    const int h_step_ec = op->h_step_ec;
    const int h_step_ea_y = op->h_step_ea_y;
    const int h_step_eb_y = op->h_step_eb_y;
    const int h_step_ec_y = op->h_step_ec_y;

    int ea_row = (op->hc_x - op->hb_x) * (h_top - op->hb_y) - (op->hc_y - op->hb_y) * (h_left - op->hb_x);
    int eb_row = (op->ha_x - op->hc_x) * (h_top - op->hc_y) - (op->ha_y - op->hc_y) * (h_left - op->hc_x);
    int ec_row = (op->hb_x - op->ha_x) * (h_top - op->ha_y) - (op->hb_y - op->ha_y) * (h_left - op->ha_x);

    const int dy0 = h_top - op->h_top;
    int64_t u_row = op->u0_32 + (int64_t)dy0 * op->du_dy_32;
    int64_t v_row = op->v0_32 + (int64_t)dy0 * op->dv_dy_32;
    int64_t r_row = op->r0_32 + (int64_t)dy0 * op->dr_dy_32;
    int64_t g_row = op->g0_32 + (int64_t)dy0 * op->dg_dy_32;
    int64_t b_row = op->b0_32 + (int64_t)dy0 * op->db_dy_32;

    const uint16_t flags = op->flags;
    const bool is_textured = (flags & GP0_F_TEXTURED) != 0u;
    const bool is_smooth = (flags & GP0_F_SMOOTH) != 0u;
    const bool is_raw = (flags & GP0_F_RAW) != 0u;
    const bool is_semi = (flags & GP0_F_SEMI) != 0u;
    const bool filter_tex = (flags & GP0_F_FILTER_TEX) != 0u;
    const bool use_dither = (flags & GP0_F_DITHER) != 0u;
    const bool fast_opaque = (flags & GP0_F_FAST_OPAQUE) != 0u;
    const bool use_mod_clut4 = (flags & GP0_F_MOD_CLUT4) != 0u;
    const bool use_raw_clut4 = (flags & GP0_F_RAW_CLUT4) != 0u;

    const uint16_t *vram = host->vram;
    const Gp0Texture tex = op->tex;
    const uint16_t *palette = vram + tex.clut_y * PENYU_VRAM_WIDTH;
    const int u_min = op->u_min, u_max = op->u_max;
    const int v_min = op->v_min, v_max = op->v_max;
    const int32_t du_fp = op->du_fp, dv_fp = op->dv_fp;
    const int32_t dr_fp = op->dr_fp, dg_fp = op->dg_fp, db_fp = op->db_fp;
    const unsigned t_mask_x = op->t_mask_x, t_off_x = op->t_off_x;
    const unsigned t_mask_y = op->t_mask_y, t_off_y = op->t_off_y;
    const bool no_tex_mask = (t_mask_x | t_mask_y) == 0u;
    const int flat_r = op->flat_r, flat_g = op->flat_g, flat_b = op->flat_b;
    const uint8_t tex_mode = op->tex_mode;

    /* Specialized Path 1: Ultra-fast 4-bit CLUT opaque unfiltered (no tex_mask, pre-modulated LUT). */
    if (is_textured && fast_opaque && !filter_tex && use_mod_clut4 && no_tex_mask) {
        const uint16_t *clut16 = op->mod_clut;
        const uint16_t clut_mask = op->mod_clut_mask;
        const uint16_t *vram_page = vram + (size_t)tex.y * PENYU_VRAM_WIDTH;
        const unsigned tex_x = tex.x;
        const bool no_x_wrap = (tex_x + ((unsigned)u_max >> 2u)) <= VRAM_X_MASK;

        for (int hy = h_top; hy < h_bottom;
             ++hy, ea_row += h_step_ea_y, eb_row += h_step_eb_y, ec_row += h_step_ec_y,
                   u_row += op->du_dy_32, v_row += op->dv_dy_32) {
            int d_min = 0, d_max = max_d;
            if (!clip_edge_span(ea_row + h_bias_a, h_step_ea, &d_min, &d_max) ||
                !clip_edge_span(eb_row + h_bias_b, h_step_eb, &d_min, &d_max) ||
                !clip_edge_span(ec_row + h_bias_c, h_step_ec, &d_min, &d_max)) {
                continue;
            }
            int32_t u_fp = (int32_t)((u_row + (int64_t)d_min * op->du_dx_32) >> 16);
            int32_t v_fp = (int32_t)((v_row + (int64_t)d_min * op->dv_dx_32) >> 16);

            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
            const int hx_end = h_left + d_max + 1;
            if (no_x_wrap) {
                const uint16_t *vram_base = vram_page + tex_x;
                for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                    int ui = u_fp >> 16;
                    int vi = v_fp >> 16;
                    if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                    if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                    const uint16_t packed = vram_base[(size_t)(unsigned)vi * PENYU_VRAM_WIDTH + ((unsigned)ui >> 2u)];
                    const unsigned nib = (packed >> (((unsigned)ui & 3u) << 2u)) & 15u;
                    if ((clut_mask >> nib) & 1u)
                        hd_line[hx] = clut16[nib];
                    u_fp += du_fp;
                    v_fp += dv_fp;
                }
            } else {
                for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                    int ui = u_fp >> 16;
                    int vi = v_fp >> 16;
                    if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                    if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                    const uint16_t packed = vram_page[(size_t)(unsigned)vi * PENYU_VRAM_WIDTH +
                                                      ((tex_x + ((unsigned)ui >> 2u)) & VRAM_X_MASK)];
                    const unsigned nib = (packed >> (((unsigned)ui & 3u) << 2u)) & 15u;
                    if ((clut_mask >> nib) & 1u)
                        hd_line[hx] = clut16[nib];
                    u_fp += du_fp;
                    v_fp += dv_fp;
                }
            }
        }
        return;
    }

    /* Specialized Path 2: Fast 4-bit CLUT character billboard (filtered, constant V per scanline!). */
    if (is_textured && fast_opaque && filter_tex && use_mod_clut4 && no_tex_mask && abs_int(dv_fp) <= 64) {
        const uint16_t *clut16 = op->mod_clut;
        const uint64_t *swar_clut = op->swar_clut;
        const uint16_t clut_mask = op->mod_clut_mask;
        const int32_t v_lo = v_min << 16;
        const int32_t v_hi = v_max << 16;

        for (int hy = h_top; hy < h_bottom;
             ++hy, ea_row += h_step_ea_y, eb_row += h_step_eb_y, ec_row += h_step_ec_y,
                   u_row += op->du_dy_32, v_row += op->dv_dy_32) {
            int d_min = 0, d_max = max_d;
            if (!clip_edge_span(ea_row + h_bias_a, h_step_ea, &d_min, &d_max) ||
                !clip_edge_span(eb_row + h_bias_b, h_step_eb, &d_min, &d_max) ||
                !clip_edge_span(ec_row + h_bias_c, h_step_ec, &d_min, &d_max)) {
                continue;
            }
            int32_t u_fp = (int32_t)((u_row + (int64_t)d_min * op->du_dx_32) >> 16);
            const int32_t v_fp = (int32_t)((v_row + (int64_t)d_min * op->dv_dx_32) >> 16);

            int32_t vc = v_fp - 32768;
            if (vc < v_lo) vc = v_lo; else if (vc > v_hi) vc = v_hi;
            int v0 = vc >> 16;
            uint32_t fv = (uint32_t)((vc >> 8) & 255);
            if (tex_mode == 1u)
                fv = (fv <= 64u) ? 0u : ((fv >= 192u) ? 256u : ((fv - 64u) << 1u));
            if (fv == 256u) {
                if (v0 < v_max) ++v0;
                fv = 0u;
            }
            const int v1 = (v0 < v_max) ? (v0 + 1) : v0;
            const uint16_t *line0 = vram + (size_t)(tex.y + (unsigned)v0) * PENYU_VRAM_WIDTH;
            const uint16_t *line1 = vram + (size_t)(tex.y + (unsigned)v1) * PENYU_VRAM_WIDTH;

            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
            const int hx_end = h_left + d_max + 1;
            const int hx_start = h_left + d_min;
            if (tex_mode == 2u) {
                rasterize_clut4_const_v_span(line0, line1, clut16, swar_clut, clut_mask, tex.x,
                                             u_fp, du_fp, u_min, u_max, fv, 2u, hd_line, hx_start, hx_end);
            } else {
                rasterize_clut4_const_v_span(line0, line1, clut16, swar_clut, clut_mask, tex.x,
                                             u_fp, du_fp, u_min, u_max, fv, 1u, hd_line, hx_start, hx_end);
            }
        }
        return;
    }

    /* Specialized Path 3: Opaque textured triangles (Gouraud CLUT4/8 LUT, or filtered). */
    if (is_textured && fast_opaque) {
        const uint16_t *clut16 = op->mod_clut;
        const uint64_t *swar_clut = op->swar_clut;
        const uint16_t clut_mask = op->mod_clut_mask;
        const uint16_t *vram_page = vram + (size_t)tex.y * PENYU_VRAM_WIDTH;
        const unsigned tex_x = tex.x;
        const int32_t u_lo = u_min << 16, u_hi = u_max << 16;
        const int32_t v_lo = v_min << 16, v_hi = v_max << 16;

        for (int hy = h_top; hy < h_bottom;
             ++hy, ea_row += h_step_ea_y, eb_row += h_step_eb_y, ec_row += h_step_ec_y,
                   u_row += op->du_dy_32, v_row += op->dv_dy_32,
                   r_row += op->dr_dy_32, g_row += op->dg_dy_32, b_row += op->db_dy_32) {
            int d_min = 0, d_max = max_d;
            if (!clip_edge_span(ea_row + h_bias_a, h_step_ea, &d_min, &d_max) ||
                !clip_edge_span(eb_row + h_bias_b, h_step_eb, &d_min, &d_max) ||
                !clip_edge_span(ec_row + h_bias_c, h_step_ec, &d_min, &d_max)) {
                continue;
            }
            int32_t u_fp = (int32_t)((u_row + (int64_t)d_min * op->du_dx_32) >> 16);
            int32_t v_fp = (int32_t)((v_row + (int64_t)d_min * op->dv_dx_32) >> 16);
            int32_t r_fp = flat_r << 16, g_fp = flat_g << 16, b_fp = flat_b << 16;
            if (is_smooth) {
                r_fp = (int32_t)((r_row + (int64_t)d_min * op->dr_dx_32) >> 16);
                g_fp = (int32_t)((g_row + (int64_t)d_min * op->dg_dx_32) >> 16);
                b_fp = (int32_t)((b_row + (int64_t)d_min * op->db_dx_32) >> 16);
            }

            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
            const int hx_end = h_left + d_max + 1;
            if (!filter_tex) {
                if (use_raw_clut4 && no_tex_mask && is_smooth) {
                    for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                        int ui = u_fp >> 16;
                        int vi = v_fp >> 16;
                        if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                        if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                        const uint16_t packed = vram_page[(size_t)(unsigned)vi * PENYU_VRAM_WIDTH +
                                                          ((tex_x + ((unsigned)ui >> 2u)) & VRAM_X_MASK)];
                        const unsigned nib = (packed >> (((unsigned)ui & 3u) << 2u)) & 15u;
                        if ((clut_mask >> nib) & 1u) {
                            const uint16_t texel = clut16[nib];
                            hd_line[hx] = is_raw ? texel
                                : modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                        }
                        u_fp += du_fp; v_fp += dv_fp;
                        r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                    }
                } else if (tex.depth == 1u && no_tex_mask) {
                    const unsigned clut_x = tex.clut_x;
                    for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                        int ui = u_fp >> 16;
                        int vi = v_fp >> 16;
                        if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                        if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                        const uint16_t packed = vram_page[(size_t)(unsigned)vi * PENYU_VRAM_WIDTH +
                                                          ((tex_x + ((unsigned)ui >> 1u)) & VRAM_X_MASK)];
                        const uint16_t texel = palette[(clut_x + ((packed >> (((unsigned)ui & 1u) << 3u)) & 255u)) & VRAM_X_MASK];
                        if (texel) {
                            if (is_raw) hd_line[hx] = texel;
                            else if (is_smooth) hd_line[hx] = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            else hd_line[hx] = modulate_channels(texel, flat_r, flat_g, flat_b);
                        }
                        u_fp += du_fp; v_fp += dv_fp;
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                    }
                } else {
                    for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                        int ui = u_fp >> 16;
                        int vi = v_fp >> 16;
                        if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                        if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                        const uint16_t texel = sample_tex_fast(vram, palette, tex,
                                                               wrap_uv(ui, t_mask_x, t_off_x),
                                                               wrap_uv(vi, t_mask_y, t_off_y));
                        u_fp += du_fp; v_fp += dv_fp;
                        if (texel) {
                            if (is_raw) hd_line[hx] = texel;
                            else if (is_smooth) hd_line[hx] = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            else hd_line[hx] = modulate_channels(texel, flat_r, flat_g, flat_b);
                        }
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                    }
                }
            } else if ((use_mod_clut4 || use_raw_clut4) && no_tex_mask) {
                if (tex_mode == 2u) {
                    /* True 4-tap 2D bilinear with (u0, v0) cell-cache + 64-bit SWAR / 2-px SSE2 Gouraud. */
                    int prev_u0 = -1, prev_v0 = -1;
                    uint64_t s00 = 0u, s10 = 0u, s01 = 0u, s11 = 0u;
                    uint16_t flat_c = 0u;
                    int cell_state = 0; /* 0=empty, 1=flat, 2=all_opaque, 3=alpha_edge */
                    int hx = h_left + d_min;
#if defined(__SSE2__)
                    if (is_smooth && !is_raw) {
                        for (; hx + 1 < hx_end; hx += 2, u_fp += du_fp * 2, v_fp += dv_fp * 2,
                                                r_fp += dr_fp * 2, g_fp += dg_fp * 2, b_fp += db_fp * 2) {
                            const int32_t uc0 = u_fp - 32768, vc0 = v_fp - 32768;
                            const int32_t uc1 = u_fp + du_fp - 32768, vc1 = v_fp + dv_fp - 32768;
                            const int32_t c_u0 = uc0 < u_lo ? u_lo : (uc0 > u_hi ? u_hi : uc0);
                            const int32_t c_v0 = vc0 < v_lo ? v_lo : (vc0 > v_hi ? v_hi : vc0);
                            const int32_t c_u1 = uc1 < u_lo ? u_lo : (uc1 > u_hi ? u_hi : uc1);
                            const int32_t c_v1 = vc1 < v_lo ? v_lo : (vc1 > v_hi ? v_hi : vc1);

                            const int u0a = c_u0 >> 16, v0a = c_v0 >> 16;
                            if (u0a != prev_u0 || v0a != prev_v0) {
                                prev_u0 = u0a; prev_v0 = v0a;
                                const int v1 = v0a + (v0a < v_max);
                                const uint16_t *l0 = vram_page + (size_t)(unsigned)v0a * PENYU_VRAM_WIDTH;
                                const uint16_t *l1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
                                cell_state = fetch_clut4_cell_swar64(l0, l1, clut16, swar_clut, clut_mask,
                                                                     tex_x, u0a, u_max, &s00, &s10, &s01, &s11, &flat_c);
                            }
                            const int st_a = cell_state;
                            const uint64_t a00 = s00, a10 = s10, a01 = s01, a11 = s11;

                            const int u0b = c_u1 >> 16, v0b = c_v1 >> 16;
                            if (u0b != prev_u0 || v0b != prev_v0) {
                                prev_u0 = u0b; prev_v0 = v0b;
                                const int v1 = v0b + (v0b < v_max);
                                const uint16_t *l0 = vram_page + (size_t)(unsigned)v0b * PENYU_VRAM_WIDTH;
                                const uint16_t *l1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
                                cell_state = fetch_clut4_cell_swar64(l0, l1, clut16, swar_clut, clut_mask,
                                                                     tex_x, u0b, u_max, &s00, &s10, &s01, &s11, &flat_c);
                            }
                            const int st_b = cell_state;
                            if (st_a == 0 && st_b == 0)
                                continue;
                            if ((st_a == 1 || st_a == 2) && (st_b == 1 || st_b == 2)) {
                                const uint32_t out32 = sse2_combine4_modulate_2px(
                                    a00, a10, a01, a11, s00, s10, s01, s11,
                                    (uint32_t)((c_u0 >> 8) & 255), (uint32_t)((c_v0 >> 8) & 255),
                                    (uint32_t)((c_u1 >> 8) & 255), (uint32_t)((c_v1 >> 8) & 255),
                                    r_fp >> 16, g_fp >> 16, b_fp >> 16,
                                    (r_fp + dr_fp) >> 16, (g_fp + dg_fp) >> 16, (b_fp + db_fp) >> 16);
                                memcpy(hd_line + hx, &out32, sizeof out32);
                                continue;
                            }
                            uint16_t c;
                            if (st_a == 1 || st_a == 2) {
                                const uint32_t fu = (uint32_t)((c_u0 >> 8) & 255), fv = (uint32_t)((c_v0 >> 8) & 255);
                                const uint32_t iu = 256u - fu, iv = 256u - fv;
                                const uint32_t w00 = (iu * iv) >> 8u, w10 = (fu * iv) >> 8u, w01 = (iu * fv) >> 8u;
                                c = swar64_combine4(a00, a10, a01, a11, w00, w10, w01, 256u - w00 - w10 - w01);
                                hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            } else if (st_a == 3 && sample_clut4_filtered_2d(vram_page, clut16, swar_clut, clut_mask, tex_x,
                                                                               u_fp, v_fp, u_min, u_max, v_min, v_max, 2u, &c)) {
                                hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            }
                            if (st_b == 1 || st_b == 2) {
                                const uint32_t fu = (uint32_t)((c_u1 >> 8) & 255), fv = (uint32_t)((c_v1 >> 8) & 255);
                                const uint32_t iu = 256u - fu, iv = 256u - fv;
                                const uint32_t w00 = (iu * iv) >> 8u, w10 = (fu * iv) >> 8u, w01 = (iu * fv) >> 8u;
                                c = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, 256u - w00 - w10 - w01);
                                hd_line[hx + 1] = modulate_channels(c, (r_fp + dr_fp) >> 16, (g_fp + dg_fp) >> 16, (b_fp + db_fp) >> 16);
                            } else if (st_b == 3 && sample_clut4_filtered_2d(vram_page, clut16, swar_clut, clut_mask, tex_x,
                                                                               u_fp + du_fp, v_fp + dv_fp, u_min, u_max, v_min, v_max, 2u, &c)) {
                                hd_line[hx + 1] = modulate_channels(c, (r_fp + dr_fp) >> 16, (g_fp + dg_fp) >> 16, (b_fp + db_fp) >> 16);
                            }
                        }
                    }
#endif
                    for (; hx < hx_end; ++hx, u_fp += du_fp, v_fp += dv_fp) {
                        const int32_t uc0 = u_fp - 32768;
                        const int32_t vc0 = v_fp - 32768;
                        const int32_t cuc = uc0 < u_lo ? u_lo : (uc0 > u_hi ? u_hi : uc0);
                        const int32_t cvc = vc0 < v_lo ? v_lo : (vc0 > v_hi ? v_hi : vc0);
                        const int u0 = cuc >> 16;
                        const int v0 = cvc >> 16;
                        if (u0 != prev_u0 || v0 != prev_v0) {
                            prev_u0 = u0;
                            prev_v0 = v0;
                            const int v1 = v0 + (v0 < v_max);
                            const uint16_t *l0 = vram_page + (size_t)(unsigned)v0 * PENYU_VRAM_WIDTH;
                            const uint16_t *l1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
                            cell_state = fetch_clut4_cell_swar64(l0, l1, clut16, swar_clut, clut_mask,
                                                                 tex_x, u0, u_max, &s00, &s10, &s01, &s11, &flat_c);
                        }
                        if (cell_state == 0) {
                            if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                            continue;
                        }
                        uint16_t c;
                        if (cell_state == 1) {
                            c = flat_c;
                        } else if (cell_state == 2) {
                            const uint32_t fu = (uint32_t)((cuc >> 8) & 255);
                            const uint32_t fv = (uint32_t)((cvc >> 8) & 255);
                            const uint32_t inv_u = 256u - fu, inv_v = 256u - fv;
                            const uint32_t w00 = (inv_u * inv_v) >> 8u;
                            const uint32_t w10 = (fu    * inv_v) >> 8u;
                            const uint32_t w01 = (inv_u * fv)    >> 8u;
                            const uint32_t w11 = 256u - w00 - w10 - w01;
                            c = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, w11);
                        } else if (!sample_clut4_filtered_2d(vram_page, clut16, swar_clut, clut_mask, tex_x,
                                                             u_fp, v_fp, u_min, u_max, v_min, v_max, tex_mode, &c)) {
                            if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                            continue;
                        }
                        if (!is_smooth || is_raw) {
                            hd_line[hx] = c;
                        } else {
                            hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                            r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                        }
                    }
                } else if (!is_smooth || is_raw) {
                    for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                        uint16_t c;
                        if (sample_clut4_filtered_2d(vram_page, clut16, swar_clut, clut_mask, tex_x,
                                                     u_fp, v_fp, u_min, u_max, v_min, v_max, tex_mode, &c)) {
                            hd_line[hx] = c;
                        }
                        u_fp += du_fp; v_fp += dv_fp;
                    }
                } else {
                    for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                        uint16_t c;
                        if (sample_clut4_filtered_2d(vram_page, clut16, swar_clut, clut_mask, tex_x,
                                                     u_fp, v_fp, u_min, u_max, v_min, v_max, tex_mode, &c)) {
                            hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                        }
                        u_fp += du_fp; v_fp += dv_fp;
                        r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                    }
                }
            } else if (tex.depth == 1u && no_tex_mask && tex_mode == 2u) {
                /* True 4-tap 2D bilinear for 8-bit CLUT with (u0, v0) cell-cache + 64-bit SWAR / 2-px SSE2 Gouraud. */
                const unsigned clut_x = tex.clut_x;
                int prev_u0 = -1, prev_v0 = -1;
                uint64_t s00 = 0u, s10 = 0u, s01 = 0u, s11 = 0u;
                uint16_t flat_c = 0u;
                int cell_state = 0;
                int hx = h_left + d_min;
#if defined(__SSE2__)
                if (is_smooth && !is_raw) {
                    for (; hx + 1 < hx_end; hx += 2, u_fp += du_fp * 2, v_fp += dv_fp * 2,
                                            r_fp += dr_fp * 2, g_fp += dg_fp * 2, b_fp += db_fp * 2) {
                        const int32_t uc0 = u_fp - 32768, vc0 = v_fp - 32768;
                        const int32_t uc1 = u_fp + du_fp - 32768, vc1 = v_fp + dv_fp - 32768;
                        const int32_t c_u0 = uc0 < u_lo ? u_lo : (uc0 > u_hi ? u_hi : uc0);
                        const int32_t c_v0 = vc0 < v_lo ? v_lo : (vc0 > v_hi ? v_hi : vc0);
                        const int32_t c_u1 = uc1 < u_lo ? u_lo : (uc1 > u_hi ? u_hi : uc1);
                        const int32_t c_v1 = vc1 < v_lo ? v_lo : (vc1 > v_hi ? v_hi : vc1);

                        const int u0a = c_u0 >> 16, v0a = c_v0 >> 16;
                        if (u0a != prev_u0 || v0a != prev_v0) {
                            prev_u0 = u0a; prev_v0 = v0a;
                            const int v1 = v0a + (v0a < v_max);
                            const uint16_t *l0 = vram_page + (size_t)(unsigned)v0a * PENYU_VRAM_WIDTH;
                            const uint16_t *l1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
                            cell_state = fetch_clut8_cell_swar64(l0, l1, palette, tex_x, clut_x,
                                                                 u0a, u_max, &s00, &s10, &s01, &s11, &flat_c);
                        }
                        const int st_a = cell_state;
                        const uint64_t a00 = s00, a10 = s10, a01 = s01, a11 = s11;

                        const int u0b = c_u1 >> 16, v0b = c_v1 >> 16;
                        if (u0b != prev_u0 || v0b != prev_v0) {
                            prev_u0 = u0b; prev_v0 = v0b;
                            const int v1 = v0b + (v0b < v_max);
                            const uint16_t *l0 = vram_page + (size_t)(unsigned)v0b * PENYU_VRAM_WIDTH;
                            const uint16_t *l1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
                            cell_state = fetch_clut8_cell_swar64(l0, l1, palette, tex_x, clut_x,
                                                                 u0b, u_max, &s00, &s10, &s01, &s11, &flat_c);
                        }
                        const int st_b = cell_state;
                        if (st_a == 0 && st_b == 0)
                            continue;
                        if ((st_a == 1 || st_a == 2) && (st_b == 1 || st_b == 2)) {
                            const uint32_t out32 = sse2_combine4_modulate_2px(
                                a00, a10, a01, a11, s00, s10, s01, s11,
                                (uint32_t)((c_u0 >> 8) & 255), (uint32_t)((c_v0 >> 8) & 255),
                                (uint32_t)((c_u1 >> 8) & 255), (uint32_t)((c_v1 >> 8) & 255),
                                r_fp >> 16, g_fp >> 16, b_fp >> 16,
                                (r_fp + dr_fp) >> 16, (g_fp + dg_fp) >> 16, (b_fp + db_fp) >> 16);
                            memcpy(hd_line + hx, &out32, sizeof out32);
                            continue;
                        }
                        uint16_t c;
                        if (st_a == 1 || st_a == 2) {
                            const uint32_t fu = (uint32_t)((c_u0 >> 8) & 255), fv = (uint32_t)((c_v0 >> 8) & 255);
                            const uint32_t iu = 256u - fu, iv = 256u - fv;
                            const uint32_t w00 = (iu * iv) >> 8u, w10 = (fu * iv) >> 8u, w01 = (iu * fv) >> 8u;
                            c = swar64_combine4(a00, a10, a01, a11, w00, w10, w01, 256u - w00 - w10 - w01);
                            hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                        } else if (st_a == 3) {
                            c = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                       u_min, u_max, v_min, v_max, 0u, 0u, 0u, 0u, 2u);
                            if (c)
                                hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                        }
                        if (st_b == 1 || st_b == 2) {
                            const uint32_t fu = (uint32_t)((c_u1 >> 8) & 255), fv = (uint32_t)((c_v1 >> 8) & 255);
                            const uint32_t iu = 256u - fu, iv = 256u - fv;
                            const uint32_t w00 = (iu * iv) >> 8u, w10 = (fu * iv) >> 8u, w01 = (iu * fv) >> 8u;
                            c = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, 256u - w00 - w10 - w01);
                            hd_line[hx + 1] = modulate_channels(c, (r_fp + dr_fp) >> 16, (g_fp + dg_fp) >> 16, (b_fp + db_fp) >> 16);
                        } else if (st_b == 3) {
                            c = sample_tex_filtered_fp(vram, palette, tex, u_fp + du_fp, v_fp + dv_fp,
                                                       u_min, u_max, v_min, v_max, 0u, 0u, 0u, 0u, 2u);
                            if (c)
                                hd_line[hx + 1] = modulate_channels(c, (r_fp + dr_fp) >> 16, (g_fp + dg_fp) >> 16, (b_fp + db_fp) >> 16);
                        }
                    }
                }
#endif
                for (; hx < hx_end; ++hx, u_fp += du_fp, v_fp += dv_fp) {
                    const int32_t uc0 = u_fp - 32768;
                    const int32_t vc0 = v_fp - 32768;
                    const int32_t cuc = uc0 < u_lo ? u_lo : (uc0 > u_hi ? u_hi : uc0);
                    const int32_t cvc = vc0 < v_lo ? v_lo : (vc0 > v_hi ? v_hi : vc0);
                    const int u0 = cuc >> 16;
                    const int v0 = cvc >> 16;
                    if (u0 != prev_u0 || v0 != prev_v0) {
                        prev_u0 = u0;
                        prev_v0 = v0;
                        const int v1 = v0 + (v0 < v_max);
                        const uint16_t *l0 = vram_page + (size_t)(unsigned)v0 * PENYU_VRAM_WIDTH;
                        const uint16_t *l1 = vram_page + (size_t)(unsigned)v1 * PENYU_VRAM_WIDTH;
                        cell_state = fetch_clut8_cell_swar64(l0, l1, palette, tex_x, clut_x,
                                                             u0, u_max, &s00, &s10, &s01, &s11, &flat_c);
                    }
                    if (cell_state == 0) {
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                        continue;
                    }
                    uint16_t c;
                    if (cell_state == 1) {
                        c = flat_c;
                    } else if (cell_state == 2) {
                        const uint32_t fu = (uint32_t)((cuc >> 8) & 255);
                        const uint32_t fv = (uint32_t)((cvc >> 8) & 255);
                        const uint32_t inv_u = 256u - fu, inv_v = 256u - fv;
                        const uint32_t w00 = (inv_u * inv_v) >> 8u;
                        const uint32_t w10 = (fu    * inv_v) >> 8u;
                        const uint32_t w01 = (inv_u * fv)    >> 8u;
                        const uint32_t w11 = 256u - w00 - w10 - w01;
                        c = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, w11);
                    } else {
                        c = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                   u_min, u_max, v_min, v_max,
                                                   0u, 0u, 0u, 0u, tex_mode);
                        if (!c) {
                            if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                            continue;
                        }
                    }
                    if (is_raw) hd_line[hx] = c;
                    else if (is_smooth) hd_line[hx] = modulate_channels(c, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                    else hd_line[hx] = modulate_channels(c, flat_r, flat_g, flat_b);
                    if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                }
            } else if (tex_mode == 2u) {
                /* True 4-tap 2D bilinear with cell-cache + SWAR64 for texture-window / 15-bit triangles. */
                int prev_u0 = -1, prev_v0 = -1;
                uint64_t s00 = 0u, s10 = 0u, s01 = 0u, s11 = 0u;
                uint16_t flat_c = 0u;
                int cell_state = 0;
                for (int hx = h_left + d_min; hx < hx_end; ++hx, u_fp += du_fp, v_fp += dv_fp) {
                    const int32_t uc0 = u_fp - 32768;
                    const int32_t vc0 = v_fp - 32768;
                    const int32_t cuc = uc0 < u_lo ? u_lo : (uc0 > u_hi ? u_hi : uc0);
                    const int32_t cvc = vc0 < v_lo ? v_lo : (vc0 > v_hi ? v_hi : vc0);
                    const int u0 = cuc >> 16;
                    const int v0 = cvc >> 16;
                    if (u0 != prev_u0 || v0 != prev_v0) {
                        prev_u0 = u0;
                        prev_v0 = v0;
                        cell_state = fetch_tex_cell_swar64(vram, palette, tex,
                                                           t_mask_x, t_off_x, t_mask_y, t_off_y,
                                                           u0, v0, u_max, v_max,
                                                           &s00, &s10, &s01, &s11, &flat_c);
                    }
                    if (cell_state == 0) {
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                        continue;
                    }
                    uint16_t texel;
                    if (cell_state == 1) {
                        texel = flat_c;
                    } else if (cell_state == 2) {
                        const uint32_t fu = (uint32_t)((cuc >> 8) & 255);
                        const uint32_t fv = (uint32_t)((cvc >> 8) & 255);
                        const uint32_t inv_u = 256u - fu, inv_v = 256u - fv;
                        const uint32_t w00 = (inv_u * inv_v) >> 8u;
                        const uint32_t w10 = (fu    * inv_v) >> 8u;
                        const uint32_t w01 = (inv_u * fv)    >> 8u;
                        texel = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, 256u - w00 - w10 - w01);
                    } else {
                        texel = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                       u_min, u_max, v_min, v_max,
                                                       t_mask_x, t_off_x, t_mask_y, t_off_y, 2u);
                        if (!texel) {
                            if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                            continue;
                        }
                    }
                    if (is_raw) hd_line[hx] = texel;
                    else if (is_smooth) hd_line[hx] = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                    else hd_line[hx] = modulate_channels(texel, flat_r, flat_g, flat_b);
                    if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                }
            } else {
                for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                    const uint16_t texel = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                                  u_min, u_max, v_min, v_max,
                                                                  t_mask_x, t_off_x, t_mask_y, t_off_y, tex_mode);
                    u_fp += du_fp; v_fp += dv_fp;
                    if (texel) {
                        if (is_raw) hd_line[hx] = texel;
                        else if (is_smooth) hd_line[hx] = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                        else hd_line[hx] = modulate_channels(texel, flat_r, flat_g, flat_b);
                    }
                    if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                }
            }
        }
        return;
    }

    /* Specialized Path 4: Fast untextured flat opaque triangle (sky / shadows / UI polygons). */
    if (!is_textured && !is_smooth && fast_opaque) {
        const uint16_t flat_c = op->flat_rgb555;
        for (int hy = h_top; hy < h_bottom;
             ++hy, ea_row += h_step_ea_y, eb_row += h_step_eb_y, ec_row += h_step_ec_y) {
            int d_min = 0, d_max = max_d;
            if (!clip_edge_span(ea_row + h_bias_a, h_step_ea, &d_min, &d_max) ||
                !clip_edge_span(eb_row + h_bias_b, h_step_eb, &d_min, &d_max) ||
                !clip_edge_span(ec_row + h_bias_c, h_step_ec, &d_min, &d_max)) {
                continue;
            }
            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
            const int hx_end = h_left + d_max + 1;
            for (int hx = h_left + d_min; hx < hx_end; ++hx)
                hd_line[hx] = flat_c;
        }
        return;
    }

    /* Specialized Path 4b: Fast untextured Gouraud opaque triangle (sky gradients / hills). */
    if (!is_textured && is_smooth && fast_opaque && !use_dither) {
        for (int hy = h_top; hy < h_bottom;
             ++hy, ea_row += h_step_ea_y, eb_row += h_step_eb_y, ec_row += h_step_ec_y,
                   r_row += op->dr_dy_32, g_row += op->dg_dy_32, b_row += op->db_dy_32) {
            int d_min = 0, d_max = max_d;
            if (!clip_edge_span(ea_row + h_bias_a, h_step_ea, &d_min, &d_max) ||
                !clip_edge_span(eb_row + h_bias_b, h_step_eb, &d_min, &d_max) ||
                !clip_edge_span(ec_row + h_bias_c, h_step_ec, &d_min, &d_max)) {
                continue;
            }
            int32_t r_fp = (int32_t)((r_row + (int64_t)d_min * op->dr_dx_32) >> 16);
            int32_t g_fp = (int32_t)((g_row + (int64_t)d_min * op->dg_dx_32) >> 16);
            int32_t b_fp = (int32_t)((b_row + (int64_t)d_min * op->db_dx_32) >> 16);
            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
            const int hx_end = h_left + d_max + 1;
            for (int hx = h_left + d_min; hx < hx_end; ++hx) {
                hd_line[hx] = pack_clamped_rgb555(r_fp >> 16, g_fp >> 16, b_fp >> 16);
                r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
            }
        }
        return;
    }

    /* General path: semi-transparent, dithered Gouraud untextured, or masked triangles. */
    Gp0BandCtx bctx = {
        .host = host,
        .draw = op->draw,
        .force_mask = op->force_mask,
        .skip_masked = op->skip_masked,
        .hd_band_only = true,
        .band_y0 = band_y0,
        .band_y1 = band_y1,
        .band_idx = 1,
    };
    const unsigned blend_mode = op->blend_mode;
    const uint16_t flat_rgb555 = op->flat_rgb555;
    for (int hy = h_top; hy < h_bottom;
         ++hy, ea_row += h_step_ea_y, eb_row += h_step_eb_y, ec_row += h_step_ec_y,
               u_row += op->du_dy_32, v_row += op->dv_dy_32,
               r_row += op->dr_dy_32, g_row += op->dg_dy_32, b_row += op->db_dy_32) {
        int d_min = 0, d_max = max_d;
        if (!clip_edge_span(ea_row + h_bias_a, h_step_ea, &d_min, &d_max) ||
            !clip_edge_span(eb_row + h_bias_b, h_step_eb, &d_min, &d_max) ||
            !clip_edge_span(ec_row + h_bias_c, h_step_ec, &d_min, &d_max)) {
            continue;
        }
        int32_t u_fp = 0, v_fp = 0;
        int32_t r_fp = flat_r << 16, g_fp = flat_g << 16, b_fp = flat_b << 16;
        if (is_textured) {
            u_fp = (int32_t)((u_row + (int64_t)d_min * op->du_dx_32) >> 16);
            v_fp = (int32_t)((v_row + (int64_t)d_min * op->dv_dx_32) >> 16);
        }
        if (is_smooth) {
            r_fp = (int32_t)((r_row + (int64_t)d_min * op->dr_dx_32) >> 16);
            g_fp = (int32_t)((g_row + (int64_t)d_min * op->dg_dx_32) >> 16);
            b_fp = (int32_t)((b_row + (int64_t)d_min * op->db_dx_32) >> 16);
        }
        uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width + h_margin;
        const int hx_end = h_left + d_max + 1;
        if (is_textured && filter_tex && tex_mode == 2u) {
            const int32_t u_lo = u_min << 16, u_hi = u_max << 16;
            const int32_t v_lo = v_min << 16, v_hi = v_max << 16;
            int prev_u0 = -1, prev_v0 = -1;
            uint64_t s00 = 0u, s10 = 0u, s01 = 0u, s11 = 0u;
            uint16_t flat_c = 0u;
            int cell_state = 0;
            for (int hx = h_left + d_min; hx < hx_end; ++hx, u_fp += du_fp, v_fp += dv_fp) {
                const int32_t uc0 = u_fp - 32768;
                const int32_t vc0 = v_fp - 32768;
                const int32_t cuc = uc0 < u_lo ? u_lo : (uc0 > u_hi ? u_hi : uc0);
                const int32_t cvc = vc0 < v_lo ? v_lo : (vc0 > v_hi ? v_hi : vc0);
                const int u0 = cuc >> 16;
                const int v0 = cvc >> 16;
                if (u0 != prev_u0 || v0 != prev_v0) {
                    prev_u0 = u0;
                    prev_v0 = v0;
                    cell_state = fetch_tex_cell_swar64(vram, palette, tex,
                                                       t_mask_x, t_off_x, t_mask_y, t_off_y,
                                                       u0, v0, u_max, v_max,
                                                       &s00, &s10, &s01, &s11, &flat_c);
                }
                if (cell_state == 0) {
                    if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                    continue;
                }
                uint16_t texel;
                if (cell_state == 1) {
                    texel = flat_c;
                } else if (cell_state == 2) {
                    const uint32_t fu = (uint32_t)((cuc >> 8) & 255);
                    const uint32_t fv = (uint32_t)((cvc >> 8) & 255);
                    const uint32_t inv_u = 256u - fu, inv_v = 256u - fv;
                    const uint32_t w00 = (inv_u * inv_v) >> 8u;
                    const uint32_t w10 = (fu    * inv_v) >> 8u;
                    const uint32_t w01 = (inv_u * fv)    >> 8u;
                    texel = swar64_combine4(s00, s10, s01, s11, w00, w10, w01, 256u - w00 - w10 - w01);
                } else {
                    texel = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                   u_min, u_max, v_min, v_max,
                                                   t_mask_x, t_off_x, t_mask_y, t_off_y, 2u);
                    if (!texel) {
                        if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                        continue;
                    }
                }
                bool semi = is_semi && ((texel & VRAM_MASK_BIT) != 0);
                uint16_t color;
                if (is_raw) {
                    color = texel;
                } else if (is_smooth) {
                    color = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                    r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                } else {
                    color = modulate_channels(texel, flat_r, flat_g, flat_b);
                }
                write_geometry_pixel_ctx(&bctx, hd_line + hx, color, semi, blend_mode);
            }
            continue;
        }
        for (int hx = h_left + d_min; hx < hx_end; ++hx) {
            uint16_t color;
            bool semi = is_semi;
            if (is_textured) {
                uint16_t texel;
                if (filter_tex) {
                    texel = sample_tex_filtered_fp(vram, palette, tex, u_fp, v_fp,
                                                   u_min, u_max, v_min, v_max,
                                                   t_mask_x, t_off_x, t_mask_y, t_off_y, tex_mode);
                } else {
                    int ui = u_fp >> 16;
                    int vi = v_fp >> 16;
                    if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                    if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                    texel = sample_tex_fast(vram, palette, tex,
                                            wrap_uv(ui, t_mask_x, t_off_x),
                                            wrap_uv(vi, t_mask_y, t_off_y));
                }
                u_fp += du_fp; v_fp += dv_fp;
                if (!texel) {
                    if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                    continue;
                }
                semi &= (texel & VRAM_MASK_BIT) != 0;
                if (is_raw) {
                    color = texel;
                } else if (is_smooth) {
                    color = modulate_channels(texel, r_fp >> 16, g_fp >> 16, b_fp >> 16);
                    r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
                } else {
                    color = modulate_channels(texel, flat_r, flat_g, flat_b);
                }
            } else if (is_smooth) {
                if (use_dither) {
                    const int d = dither_at(hx, hy);
                    color = pack_clamped_rgb555((r_fp >> 16) + d, (g_fp >> 16) + d, (b_fp >> 16) + d);
                } else {
                    color = pack_clamped_rgb555(r_fp >> 16, g_fp >> 16, b_fp >> 16);
                }
                r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp;
            } else {
                color = flat_rgb555;
            }
            write_geometry_pixel_ctx(&bctx, hd_line + hx, color, semi, blend_mode);
        }
    }
}

static bool pool_push_op(Gp0Pool *p, const Gp0PreparedOp *op)
{
    if (p->ops_len >= p->ops_cap) {
        const size_t next = (p->ops_cap == 0u) ? 1024u : (p->ops_cap * 2u);
        Gp0PreparedOp *grown = realloc(p->ops, next * sizeof(*grown));
        if (!grown)
            return false;
        p->ops = grown;
        p->ops_cap = next;
    }
    p->ops[p->ops_len++] = *op;
    return true;
}

static void prepare_triangle_hd(Gp0Pool *p, PenyuHost *host, const PenyuDrawEnv *draw,
                                bool force_mask, bool skip_masked,
                                const Gp0Polygon *style, Gp0Vertex a, Gp0Vertex b, Gp0Vertex c,
                                int s, int margin, int h_margin)
{
    const int y0 = min_int(a.y, min_int(b.y, c.y));
    const int y1 = max_int(a.y, max_int(b.y, c.y));
    if (y1 - y0 >= PENYU_VRAM_BANK_HEIGHT)
        return;
    const int top = max_int(y0, draw->top);
    const int bottom = min_int(y1, min_int(draw->bottom, VRAM_Y_MASK) + 1);
    if (top >= bottom)
        return;
    const int x0 = min_int(a.x, min_int(b.x, c.x));
    const int x1 = max_int(a.x, max_int(b.x, c.x));
    if (x1 - x0 >= PENYU_VRAM_WIDTH)
        return;
    int area = edge(a, b, c.x, c.y);
    if (!area)
        return;
    if (area < 0) {
        const Gp0Vertex tmp = b;
        b = c;
        c = tmp;
        area = -area;
    }
    const bool wide_clip = margin > 0 && draw->left == 0 && draw->right == 319;
    const int clip_left = wide_clip ? -margin : (int)draw->left;
    const int clip_right = wide_clip ? (320 + margin) : (min_int(draw->right, VRAM_X_MASK) + 1);
    const int left = max_int(x0, clip_left);
    const int right = min_int(x1, clip_right);
    if (left >= right)
        return;

    const int h_left = max_int(left * s, -h_margin);
    const int h_right = min_int(right * s, (320 + margin) * s);
    if (h_left >= h_right)
        return;

    Gp0PreparedOp op;
    memset(&op, 0, sizeof op);
    op.kind = GP0_OP_TRI;
    op.h_top = top * s;
    op.h_bottom = bottom * s;
    op.h_left = h_left;
    op.h_right = h_right;
    op.draw = *draw;
    op.force_mask = force_mask;
    op.skip_masked = skip_masked;

    Gp0Vertex ha = a, hb = b, hc = c;
    ha.x *= s; ha.y *= s;
    hb.x *= s; hb.y *= s;
    hc.x *= s; hc.y *= s;
    op.ha_x = ha.x; op.ha_y = ha.y;
    op.hb_x = hb.x; op.hb_y = hb.y;
    op.hc_x = hc.x; op.hc_y = hc.y;
    op.h_bias_a = edge_bias(hb, hc);
    op.h_bias_b = edge_bias(hc, ha);
    op.h_bias_c = edge_bias(ha, hb);
    op.h_step_ea = hb.y - hc.y;
    op.h_step_eb = hc.y - ha.y;
    op.h_step_ec = ha.y - hb.y;
    op.h_step_ea_y = hc.x - hb.x;
    op.h_step_eb_y = ha.x - hc.x;
    op.h_step_ec_y = hb.x - ha.x;

    const double inv_area_d = 1.0 / (double)((int64_t)area * (int64_t)(s * s));
    const double dwa_dx = (double)op.h_step_ea * inv_area_d;
    const double dwb_dx = (double)op.h_step_eb * inv_area_d;
    const double dwc_dx = (double)op.h_step_ec * inv_area_d;
    const double dwa_dy = (double)op.h_step_ea_y * inv_area_d;
    const double dwb_dy = (double)op.h_step_eb_y * inv_area_d;
    const double dwc_dy = (double)op.h_step_ec_y * inv_area_d;

    const int64_t ea0 = (int64_t)(hc.x - hb.x) * (op.h_top - hb.y) - (int64_t)(hc.y - hb.y) * (h_left - hb.x);
    const int64_t eb0 = (int64_t)(ha.x - hc.x) * (op.h_top - hc.y) - (int64_t)(ha.y - hc.y) * (h_left - hc.x);
    const int64_t ec0 = (int64_t)(hb.x - ha.x) * (op.h_top - ha.y) - (int64_t)(hb.y - ha.y) * (h_left - ha.x);
    const double wa0 = (double)ea0 * inv_area_d;
    const double wb0 = (double)eb0 * inv_area_d;
    const double wc0 = (double)ec0 * inv_area_d;
    const double step_scale = 4294967296.0;

    const double a_u = (double)a.u, b_u = (double)b.u, c_u = (double)c.u;
    const double a_v = (double)a.v, b_v = (double)b.v, c_v = (double)c.v;
    op.u0_32 = (int64_t)((a_u * wa0 + b_u * wb0 + c_u * wc0) * step_scale);
    op.v0_32 = (int64_t)((a_v * wa0 + b_v * wb0 + c_v * wc0) * step_scale);
    op.du_dx_32 = (int64_t)((a_u * dwa_dx + b_u * dwb_dx + c_u * dwc_dx) * step_scale);
    op.dv_dx_32 = (int64_t)((a_v * dwa_dx + b_v * dwb_dx + c_v * dwc_dx) * step_scale);
    op.du_dy_32 = (int64_t)((a_u * dwa_dy + b_u * dwb_dy + c_u * dwc_dy) * step_scale);
    op.dv_dy_32 = (int64_t)((a_v * dwa_dy + b_v * dwb_dy + c_v * dwc_dy) * step_scale);
    op.du_fp = (int32_t)(op.du_dx_32 >> 16);
    op.dv_fp = (int32_t)(op.dv_dx_32 >> 16);

    const bool use_dither = style->dither && !host->config.disable_dither;
    bool eff_smooth = style->smooth;
    if (eff_smooth && a.rgb == b.rgb && b.rgb == c.rgb && !use_dither)
        eff_smooth = false;

    if (eff_smooth) {
        const double a_r = (double)(a.rgb & 255u), a_g = (double)(a.rgb >> 8 & 255u), a_b = (double)(a.rgb >> 16 & 255u);
        const double b_r = (double)(b.rgb & 255u), b_g = (double)(b.rgb >> 8 & 255u), b_b = (double)(b.rgb >> 16 & 255u);
        const double c_r = (double)(c.rgb & 255u), c_g = (double)(c.rgb >> 8 & 255u), c_b = (double)(c.rgb >> 16 & 255u);
        op.r0_32 = (int64_t)((a_r * wa0 + b_r * wb0 + c_r * wc0) * step_scale);
        op.g0_32 = (int64_t)((a_g * wa0 + b_g * wb0 + c_g * wc0) * step_scale);
        op.b0_32 = (int64_t)((a_b * wa0 + b_b * wb0 + c_b * wc0) * step_scale);
        op.dr_dx_32 = (int64_t)((a_r * dwa_dx + b_r * dwb_dx + c_r * dwc_dx) * step_scale);
        op.dg_dx_32 = (int64_t)((a_g * dwa_dx + b_g * dwb_dx + c_g * dwc_dx) * step_scale);
        op.db_dx_32 = (int64_t)((a_b * dwa_dx + b_b * dwb_dx + c_b * dwc_dx) * step_scale);
        op.dr_dy_32 = (int64_t)((a_r * dwa_dy + b_r * dwb_dy + c_r * dwc_dy) * step_scale);
        op.dg_dy_32 = (int64_t)((a_g * dwa_dy + b_g * dwb_dy + c_g * dwc_dy) * step_scale);
        op.db_dy_32 = (int64_t)((a_b * dwa_dy + b_b * dwb_dy + c_b * dwc_dy) * step_scale);
        op.dr_fp = (int32_t)(op.dr_dx_32 >> 16);
        op.dg_fp = (int32_t)(op.dg_dx_32 >> 16);
        op.db_fp = (int32_t)(op.db_dx_32 >> 16);
    }

    op.u_min = min_int(a.u, min_int(b.u, c.u));
    op.u_max = max_int(a.u, max_int(b.u, c.u));
    op.v_min = min_int(a.v, min_int(b.v, c.v));
    op.v_max = max_int(a.v, max_int(b.v, c.v));
    op.flat_r = (int)(a.rgb & 255u);
    op.flat_g = (int)((a.rgb >> 8u) & 255u);
    op.flat_b = (int)((a.rgb >> 16u) & 255u);
    op.flat_rgb555 = penyu_gpu_rgb555(a.rgb);
    op.tex = style->texture;
    op.blend_mode = style->blend_mode;
    op.t_mask_x = draw->texture_mask_x;
    op.t_off_x = draw->texture_offset_x;
    op.t_mask_y = draw->texture_mask_y;
    op.t_off_y = draw->texture_offset_y;

    const uint8_t tex_filter = host->config.tex_filter;
    const bool filter_tex = style->textured &&
                            ((tex_filter == 2u) || (tex_filter == 1u && style->is_sprite_quad));
    const bool fast_opaque = !style->semi && !skip_masked && !force_mask;

    uint16_t flags = 0u;
    if (style->textured) flags |= GP0_F_TEXTURED;
    if (eff_smooth) flags |= GP0_F_SMOOTH;
    if (style->raw) flags |= GP0_F_RAW;
    if (style->semi) flags |= GP0_F_SEMI;
    if (filter_tex) flags |= GP0_F_FILTER_TEX;
    if (use_dither) flags |= GP0_F_DITHER;
    if (fast_opaque) flags |= GP0_F_FAST_OPAQUE;

    if (style->textured && fast_opaque && style->texture.depth == 0u) {
        const uint16_t *vram = penyu_gpu_require_vram(host);
        const uint16_t *palette = vram + style->texture.clut_y * PENYU_VRAM_WIDTH;
        uint16_t mask = 0u;
        const bool premod = !eff_smooth;
        for (unsigned i = 0u; i < 16u; ++i) {
            const uint16_t raw = palette[(style->texture.clut_x + i) & VRAM_X_MASK];
            if (raw) {
                mask |= (uint16_t)(1u << i);
                op.mod_clut[i] = (!premod || style->raw)
                    ? raw : modulate_channels(raw, op.flat_r, op.flat_g, op.flat_b);
                op.swar_clut[i] = rgb555_to_swar64(op.mod_clut[i]);
            } else {
                op.mod_clut[i] = 0u;
                op.swar_clut[i] = 0u;
            }
        }
        op.mod_clut_mask = mask;
        flags |= premod ? GP0_F_MOD_CLUT4 : GP0_F_RAW_CLUT4;
    }

    op.flags = flags;
    op.tex_mode = (tex_filter == 2u) ? 2u : 1u;
    ++g_gp0_tris_accum;
    if (filter_tex)
        ++g_gp0_filt_tris_accum;
    pool_push_op(p, &op);
}

static void run_gp0_strip(int s_idx)
{
    Gp0Pool *p = &g_gp0_pool;
    PenyuHost *host = p->job_host;
    const int s = p->job_hd_scale;
    const int y0 = p->strip_y0[s_idx];
    const int y1 = p->strip_y1[s_idx];
    const uint32_t begin = p->strip_offsets[s_idx];
    const uint32_t end = p->strip_offsets[s_idx + 1];

    for (uint32_t k = begin; k < end; ++k) {
        const Gp0PreparedOp *op = &p->ops[p->strip_items[k]];
        if (op->kind == GP0_OP_TRI) {
            rasterize_prepared_tri_strip(host, op, y0, y1, s);
        } else {
            Gp0BandCtx ctx = {
                .host = host,
                .draw = op->draw,
                .force_mask = op->force_mask,
                .skip_masked = op->skip_masked,
                .hd_band_only = true,
                .band_y0 = y0,
                .band_y1 = y1,
                .band_idx = 1,
            };
            if (op->kind == GP0_OP_RECT) {
                draw_rectangle_band(&ctx, op->raw_cmd.bytes, op->raw_cmd.word);
            } else {
                draw_lines_band(&ctx, op->raw_cmd.bytes, op->raw_cmd.word, op->raw_cmd.words);
            }
        }
    }
}

static void run_gp0_band(int band_idx)
{
    Gp0Pool *p = &g_gp0_pool;
    const int n = p->thread_count;
    if (p->job_kind == GP0_JOB_ROWS) {
        const int g = p->row_granularity > 1 ? p->row_granularity : 1;
        const int blocks = p->row_total / g;
        const int b0 = (blocks * band_idx) / n;
        const int b1 = (band_idx + 1 == n) ? blocks : ((blocks * (band_idx + 1)) / n);
        const int y0 = b0 * g;
        const int y1 = (band_idx + 1 == n) ? p->row_total : (b1 * g);
        if (y0 < y1 && p->row_fn)
            p->row_fn(p->row_ctx, y0, y1);
        return;
    }

    (void)band_idx;
    const int num_strips = p->num_strips;
    for (;;) {
        const int s_idx = __atomic_fetch_add(&p->next_strip, 1, __ATOMIC_RELAXED);
        if (s_idx >= num_strips)
            break;
        run_gp0_strip(s_idx);
    }
}

#ifdef HMBTN_GP0_USE_ORBIS_THREADS
static void *gp0_worker_main(void *arg)
{
    const int idx = *(const int *)arg;
    Gp0Pool *p = &g_gp0_pool;
    uint32_t seen_gen = 0u;

    for (;;) {
        scePthreadMutexLock(&p->mutex);
        while (!p->shutdown && p->generation == seen_gen) {
            scePthreadCondWait(&p->cond_start, &p->mutex);
        }
        if (p->shutdown) {
            scePthreadMutexUnlock(&p->mutex);
            break;
        }
        seen_gen = p->generation;
        scePthreadMutexUnlock(&p->mutex);

        run_gp0_band(idx);

        scePthreadMutexLock(&p->mutex);
        if (--p->pending_workers == 0) {
            scePthreadCondSignal(&p->cond_done);
        }
        scePthreadMutexUnlock(&p->mutex);
    }
    return NULL;
}

static void gp0_pool_ensure_init(PenyuHost *host)
{
    (void)host;
    Gp0Pool *p = &g_gp0_pool;
    if (p->pool_init_attempted)
        return;
    p->pool_init_attempted = true;
    p->thread_count = 1;

    if (scePthreadMutexInit(&p->mutex, NULL, "gp0PoolMtx") != 0 ||
        scePthreadCondInit(&p->cond_start, NULL, "gp0PoolGo") != 0 ||
        scePthreadCondInit(&p->cond_done, NULL, "gp0PoolDone") != 0) {
        return;
    }

    int created = 0;
    for (int i = 0; i < GP0_MAX_WORKERS - 1; ++i) {
        char name[16];
        name[0] = 'g'; name[1] = 'p'; name[2] = '0'; name[3] = '_';
        name[4] = (char)('1' + i); name[5] = '\0';
        p->worker_indices[i] = i + 1;

        OrbisPthreadAttr attr;
        const bool have_attr = (scePthreadAttrInit(&attr) == 0);
        if (have_attr) {
            scePthreadAttrSetstacksize(&attr, 256u * 1024u);
            /* Pin each GP0 worker to its own Jaguar CPU core (cores 1..5). */
            scePthreadAttrSetaffinity(&attr, UINT64_C(1) << (unsigned)(i + 1));
        }
        int32_t rc = scePthreadCreate(&p->workers[i], have_attr ? &attr : NULL,
                                      gp0_worker_main, &p->worker_indices[i], name);
        if (rc != 0 && have_attr) {
            /* Retry without explicit affinity if kernel rejected core mask. */
            rc = scePthreadCreate(&p->workers[i], NULL, gp0_worker_main, &p->worker_indices[i], name);
        }
        if (have_attr)
            scePthreadAttrDestroy(&attr);
        if (rc == 0) {
            ++created;
        } else {
            break;
        }
    }
    if (created > 0) {
        p->thread_count = created + 1;
        p->pool_ready = true;
    } else {
        scePthreadCondDestroy(&p->cond_done);
        scePthreadCondDestroy(&p->cond_start);
        scePthreadMutexDestroy(&p->mutex);
    }
}
#endif

int penyu_gpu_worker_count(void)
{
    return g_gp0_pool.thread_count;
}

uint64_t penyu_gpu_consume_draw_ot_us(uint32_t *out_calls)
{
    extern uint64_t g_gp0_ot_us_accum;
    extern uint32_t g_gp0_ot_calls_accum;
    const uint64_t us = g_gp0_ot_us_accum;
    if (out_calls) *out_calls = g_gp0_ot_calls_accum;
    g_gp0_ot_us_accum = 0;
    g_gp0_ot_calls_accum = 0;
    return us;
}

void penyu_gpu_consume_tri_stats(uint32_t *out_tris, uint32_t *out_filtered_tris)
{
    if (out_tris) *out_tris = g_gp0_tris_accum;
    if (out_filtered_tris) *out_filtered_tris = g_gp0_filt_tris_accum;
    g_gp0_tris_accum = 0;
    g_gp0_filt_tris_accum = 0;
}

void penyu_gpu_consume_ot_stats(PenyuGpuOtStats *out)
{
    if (out) {
        out->walk_us = g_gp0_walk_us_accum;
        out->bar_us = g_gp0_bar_us_accum;
        out->prep_us = g_gp0_prep_us_accum;
        out->band_us = g_gp0_band_us_accum;
        out->barriers = g_gp0_bar_cnt_accum;
        out->rects = g_gp0_rect_cnt_accum;
    }
    g_gp0_walk_us_accum = 0;
    g_gp0_bar_us_accum = 0;
    g_gp0_prep_us_accum = 0;
    g_gp0_band_us_accum = 0;
    g_gp0_bar_cnt_accum = 0;
    g_gp0_rect_cnt_accum = 0;
}

void penyu_gpu_shutdown_workers(void)
{
    Gp0Pool *p = &g_gp0_pool;
#ifdef HMBTN_GP0_USE_ORBIS_THREADS
    if (p->pool_ready) {
        scePthreadMutexLock(&p->mutex);
        p->shutdown = true;
        ++p->generation;
        scePthreadCondBroadcast(&p->cond_start);
        scePthreadMutexUnlock(&p->mutex);

        for (int i = 0; i < p->thread_count - 1; ++i) {
            scePthreadJoin(p->workers[i], NULL);
        }
        scePthreadCondDestroy(&p->cond_done);
        scePthreadCondDestroy(&p->cond_start);
        scePthreadMutexDestroy(&p->mutex);
        p->pool_ready = false;
        p->pool_init_attempted = false;
        p->shutdown = false;
        p->thread_count = 1;
    }
#endif
    free(p->cmds);
    p->cmds = NULL;
    p->cmd_cap = 0;
    free(p->ops);
    p->ops = NULL;
    p->ops_cap = 0;
    p->ops_len = 0;
    free(p->strip_items);
    p->strip_items = NULL;
    p->strip_items_cap = 0;
}

void penyu_gpu_parallel_for_rows(int total_rows, int row_granularity,
                                 PenyuParallelRowFn fn, void *ctx)
{
    if (total_rows <= 0 || !fn)
        return;
    Gp0Pool *p = &g_gp0_pool;
#ifdef HMBTN_GP0_USE_ORBIS_THREADS
    gp0_pool_ensure_init(NULL);
    if (p->pool_ready && p->thread_count > 1 && total_rows >= p->thread_count * (row_granularity > 1 ? row_granularity : 1)) {
        p->job_kind = GP0_JOB_ROWS;
        p->row_fn = fn;
        p->row_ctx = ctx;
        p->row_total = total_rows;
        p->row_granularity = row_granularity > 1 ? row_granularity : 1;

        scePthreadMutexLock(&p->mutex);
        p->pending_workers = p->thread_count - 1;
        ++p->generation;
        scePthreadCondBroadcast(&p->cond_start);
        scePthreadMutexUnlock(&p->mutex);

        run_gp0_band(0);

        scePthreadMutexLock(&p->mutex);
        while (p->pending_workers > 0) {
            scePthreadCondWait(&p->cond_done, &p->mutex);
        }
        scePthreadMutexUnlock(&p->mutex);
        return;
    }
#endif
    (void)row_granularity;
    (void)p;
    fn(ctx, 0, total_rows);
}

static void flush_hd_batch(PenyuHost *host, const Gp0RecordedCmd *cmds, size_t count, int s)
{
    if (count == 0)
        return;

#ifdef HMBTN_PS4
    const uint64_t prep_t0 = sceKernelGetProcessTime();
#endif

    Gp0Pool *p = &g_gp0_pool;
    p->ops_len = 0;

    const int margin = penyu_gpu_wide_margin(host);
    const int h_margin = margin * s;

    /* Single-pass pre-parse: separates offscreen 1x VRAM draws (executed immediately) from
       onscreen HD ops (precomputed once and binned into 24 horizontal strips for work-stealing). */
    Gp0BandCtx cur = {
        .host = host,
        .draw = host->draw,
        .force_mask = host->vram_force_mask_bit,
        .skip_masked = host->vram_skip_masked,
        .hd_band_only = false,
        .band_y0 = 0,
        .band_y1 = PENYU_VRAM_BANK_HEIGHT * s,
        .band_idx = 0,
    };

    for (size_t i = 0; i < count; ++i) {
        const Gp0RecordedCmd *cmd = &cmds[i];
        const unsigned op = cmd->op;
        if (op >= 0xe1u && op <= 0xe6u) {
            set_draw_state_ctx(&cur, op, cmd->word);
            continue;
        }

        const bool wide_clip = margin > 0 && cur.draw.left == 0 && cur.draw.right == 319;
        const bool offscreen_only = !wide_clip && (int)cur.draw.left >= 320;
        if (offscreen_only) {
            execute_draw_cmd_band(&cur, cmd);
            continue;
        }

        if (op >= 0x20u && op < 0x40u) {
            const uint8_t *bytes = cmd->bytes;
            const uint32_t command = cmd->word;
            const unsigned vcount = (op & 8u) ? 4u : 3u;
            Gp0Polygon style = {
                .smooth = (op & 16u) != 0u,
                .textured = (op & 4u) != 0u,
                .raw = (op & 1u) != 0u,
                .semi = (op & 2u) != 0u,
            };
            const uint32_t flat_color = command & 0xffffffu;
            Gp0Vertex vertices[4];
            unsigned cursor = style.smooth ? 0u : 1u;
            unsigned page = cur.draw.texture_page;
            for (unsigned idx = 0u; idx < vcount; ++idx) {
                const uint32_t rgb = style.smooth ? read_word(bytes + cursor++ * 4u) : flat_color;
                const uint32_t xy = read_word(bytes + cursor++ * 4u);
                const uint32_t uv = style.textured ? read_word(bytes + cursor++ * 4u) : 0u;
                vertices[idx] = vertex(&cur.draw, xy, rgb, uv);
                if (style.textured && idx == 0u) {
                    style.texture.clut_x = (uv >> 12u) & 0x3f0u;
                    style.texture.clut_y = uv >> 22u;
                }
                if (style.textured && idx == 1u)
                    page = uv >> 16u;
            }
            if (style.textured) {
                cur.draw.texture_page = (uint16_t)((cur.draw.texture_page & 0x3400u) | (page & 0x09ffu));
                style.texture.x = (page & 15u) << 6u;
                style.texture.y = ((page & 16u) << 4u) | ((page >> 2u) & 0x600u);
                style.texture.depth = (page >> 7u) & 3u;
            }
            style.blend_mode = (page >> 5u) & 3u;
            style.dither = style.smooth && (cur.draw.texture_page & 0x200u) != 0u;
            if (vcount == 4u && style.textured)
                style.is_sprite_quad = gp0_is_sprite_quad(vertices);

            prepare_triangle_hd(p, host, &cur.draw, cur.force_mask, cur.skip_masked,
                                &style, vertices[0], vertices[1], vertices[2], s, margin, h_margin);
            if (vcount == 4u) {
                prepare_triangle_hd(p, host, &cur.draw, cur.force_mask, cur.skip_masked,
                                    &style, vertices[1], vertices[2], vertices[3], s, margin, h_margin);
            }
        } else if (op >= 0x60u && op <= 0x7fu) {
            static const int fixed_size[] = {0, 1, 8, 16};
            const unsigned mode = (op >> 3u) & 3u;
            const bool textured = (op & 4u) != 0u;
            const uint32_t xy = read_word(cmd->bytes + 4);
            const int y = signed_coord(xy >> 16) + cur.draw.offset_y;
            const uint32_t size = (mode == 0u) ? read_word(cmd->bytes + (textured ? 12 : 8)) : 0u;
            const int height = (mode == 0u) ? (int)((size >> 16) & VRAM_Y_MASK) : fixed_size[mode];
            const int top = max_int(y, cur.draw.top);
            const int bottom = min_int(y + height, min_int(cur.draw.bottom, VRAM_Y_MASK) + 1);
            if (top < bottom) {
                Gp0PreparedOp rop;
                memset(&rop, 0, sizeof rop);
                rop.kind = GP0_OP_RECT;
                rop.h_top = top * s;
                rop.h_bottom = bottom * s;
                rop.raw_cmd = *cmd;
                rop.draw = cur.draw;
                rop.force_mask = cur.force_mask;
                rop.skip_masked = cur.skip_masked;
                ++g_gp0_rect_cnt_accum;
                pool_push_op(p, &rop);
            }
        } else if (op >= 0x40u && op < 0x60u) {
            const int top = cur.draw.top;
            const int bottom = min_int(cur.draw.bottom, VRAM_Y_MASK) + 1;
            if (top < bottom) {
                Gp0PreparedOp lop;
                memset(&lop, 0, sizeof lop);
                lop.kind = GP0_OP_LINE;
                lop.h_top = top * s;
                lop.h_bottom = bottom * s;
                lop.raw_cmd = *cmd;
                lop.draw = cur.draw;
                lop.force_mask = cur.force_mask;
                lop.skip_masked = cur.skip_masked;
                pool_push_op(p, &lop);
            }
        }
    }

    host->draw = cur.draw;
    host->vram_force_mask_bit = cur.force_mask;
    host->vram_skip_masked = cur.skip_masked;

    if (p->ops_len == 0u)
        return;

    /* Compute tight active HD Y range strictly from actual onscreen ops (fixes PS1 double-buffer 50% idle bug). */
    int min_hy = PENYU_VRAM_BANK_HEIGHT * s;
    int max_hy = 0;
    for (size_t i = 0; i < p->ops_len; ++i) {
        if (p->ops[i].h_top < min_hy) min_hy = p->ops[i].h_top;
        if (p->ops[i].h_bottom > max_hy) max_hy = p->ops[i].h_bottom;
    }
    if (min_hy < 0) min_hy = 0;
    if (max_hy > PENYU_VRAM_BANK_HEIGHT * s) max_hy = PENYU_VRAM_BANK_HEIGHT * s;
    const int span = max_hy - min_hy;
    if (span <= 0)
        return;

    int num_strips = (span + 23) / 24;
    if (num_strips > GP0_MAX_STRIPS) num_strips = GP0_MAX_STRIPS;
    if (num_strips < 1) num_strips = 1;
    p->num_strips = num_strips;
    for (int k = 0; k < num_strips; ++k) {
        p->strip_y0[k] = min_hy + (span * k) / num_strips;
        p->strip_y1[k] = min_hy + (span * (k + 1)) / num_strips;
    }

    /* Count ops per strip and build CSR strip bin list preserving exact PS1 painter's order. */
    uint32_t counts[GP0_MAX_STRIPS];
    memset(counts, 0, sizeof counts);
    size_t total_refs = 0u;
    for (size_t i = 0; i < p->ops_len; ++i) {
        const int ht = max_int(p->ops[i].h_top, min_hy);
        const int hb = min_int(p->ops[i].h_bottom, max_hy);
        if (ht >= hb)
            continue;
        int s0 = ((ht - min_hy) * num_strips) / span;
        int s1 = (((hb - 1) - min_hy) * num_strips) / span;
        if (s0 < 0) s0 = 0;
        if (s1 >= num_strips) s1 = num_strips - 1;
        while (s0 > 0 && p->strip_y1[s0 - 1] > ht) --s0;
        while (s0 < num_strips && p->strip_y1[s0] <= ht) ++s0;
        while (s1 + 1 < num_strips && p->strip_y0[s1 + 1] < hb) ++s1;
        while (s1 >= 0 && p->strip_y0[s1] >= hb) --s1;
        for (int k = s0; k <= s1; ++k) {
            ++counts[k];
            ++total_refs;
        }
    }
    if (total_refs == 0u)
        return;

    if (total_refs > p->strip_items_cap) {
        size_t next = p->strip_items_cap ? p->strip_items_cap : 4096u;
        while (next < total_refs) next *= 2u;
        uint32_t *grown = realloc(p->strip_items, next * sizeof(*grown));
        if (!grown)
            return;
        p->strip_items = grown;
        p->strip_items_cap = next;
    }

    uint32_t write_pos[GP0_MAX_STRIPS];
    uint32_t acc = 0u;
    for (int k = 0; k < num_strips; ++k) {
        p->strip_offsets[k] = acc;
        write_pos[k] = acc;
        acc += counts[k];
    }
    p->strip_offsets[num_strips] = acc;

    for (size_t i = 0; i < p->ops_len; ++i) {
        const int ht = max_int(p->ops[i].h_top, min_hy);
        const int hb = min_int(p->ops[i].h_bottom, max_hy);
        if (ht >= hb)
            continue;
        int s0 = ((ht - min_hy) * num_strips) / span;
        int s1 = (((hb - 1) - min_hy) * num_strips) / span;
        if (s0 < 0) s0 = 0;
        if (s1 >= num_strips) s1 = num_strips - 1;
        while (s0 > 0 && p->strip_y1[s0 - 1] > ht) --s0;
        while (s0 < num_strips && p->strip_y1[s0] <= ht) ++s0;
        while (s1 + 1 < num_strips && p->strip_y0[s1 + 1] < hb) ++s1;
        while (s1 >= 0 && p->strip_y0[s1] >= hb) --s1;
        for (int k = s0; k <= s1; ++k) {
            p->strip_items[write_pos[k]++] = (uint32_t)i;
        }
    }

    p->job_kind = GP0_JOB_BAND;
    p->job_host = host;
    p->job_hd_scale = s;
    p->next_strip = 0;

#ifdef HMBTN_PS4
    const uint64_t band_t0 = sceKernelGetProcessTime();
    g_gp0_prep_us_accum += band_t0 - prep_t0;
#endif

#ifdef HMBTN_GP0_USE_ORBIS_THREADS
    gp0_pool_ensure_init(host);
    if (p->pool_ready && p->thread_count > 1 && p->ops_len >= 8u && num_strips >= 2) {
        scePthreadMutexLock(&p->mutex);
        p->pending_workers = p->thread_count - 1;
        ++p->generation;
        scePthreadCondBroadcast(&p->cond_start);
        scePthreadMutexUnlock(&p->mutex);

        run_gp0_band(0);

        scePthreadMutexLock(&p->mutex);
        while (p->pending_workers > 0) {
            scePthreadCondWait(&p->cond_done, &p->mutex);
        }
        scePthreadMutexUnlock(&p->mutex);
#ifdef HMBTN_PS4
        g_gp0_band_us_accum += sceKernelGetProcessTime() - band_t0;
#endif
        return;
    }
#endif

    run_gp0_band(0);
#ifdef HMBTN_PS4
    g_gp0_band_us_accum += sceKernelGetProcessTime() - band_t0;
#endif
}

static bool record_cmd(Gp0RecordedCmd **buf, size_t *len, size_t *cap,
                       const uint8_t *bytes, uint32_t word, unsigned op, size_t words)
{
    if (*len >= *cap) {
        const size_t next = (*cap == 0u) ? 2048u : (*cap * 2u);
        Gp0RecordedCmd *grown = realloc(*buf, next * sizeof(*grown));
        if (!grown)
            return false;
        *buf = grown;
        *cap = next;
    }
    (*buf)[(*len)++] = (Gp0RecordedCmd){
        .bytes = bytes,
        .word = word,
        .words = (uint16_t)(words > UINT16_MAX ? UINT16_MAX : words),
        .op = (uint8_t)op,
    };
    return true;
}

static void execute_command_1x(PenyuHost *host, const uint8_t *bytes, uint32_t word, unsigned op, size_t words)
{
    Gp0RecordedCmd cmd = {
        .bytes = bytes,
        .word = word,
        .words = (uint16_t)(words > UINT16_MAX ? UINT16_MAX : words),
        .op = (uint8_t)op,
    };
    if (is_barrier_op(op)) {
        execute_barrier_cmd(host, &cmd);
        return;
    }
    Gp0BandCtx ctx = {
        .host = host,
        .draw = host->draw,
        .force_mask = host->vram_force_mask_bit,
        .skip_masked = host->vram_skip_masked,
        .hd_band_only = false,
        .band_y0 = 0,
        .band_y1 = PENYU_VRAM_BANK_HEIGHT * PENYU_HD_MAX_SCALE,
        .band_idx = 0,
    };
    execute_draw_cmd_band(&ctx, &cmd);
    host->draw = ctx.draw;
    host->vram_force_mask_bit = ctx.force_mask;
    host->vram_skip_masked = ctx.skip_masked;
}

static void process_packet(PenyuHost *host, const uint8_t *bytes, size_t count,
                           bool execute, bool record_for_hd, size_t *rec_len)
{
    static uint64_t seen_unknown[4] = {0};
    for (size_t offset = 0; offset < count;) {
        const uint8_t *command = bytes + offset * 4;
        const uint32_t word = read_word(command);
        const unsigned op = word >> 24;
        const size_t words = command_words(op, command, count - offset);
        if (!words) {
            const uint64_t bit = UINT64_C(1) << (op & 63u);
            if ((execute || record_for_hd) && (seen_unknown[op >> 6] & bit) == 0u) {
                seen_unknown[op >> 6] |= bit;
                if (host->diagnostics) {
                    fprintf(host->diagnostics, "HMBTN gpu: ignoring GP0 opcode 0x%02x (word=0x%08x)\n", op, word);
                    fflush(host->diagnostics);
                }
            }
            offset += 1;
            continue;
        }
        if (words > count - offset)
            return;
        if (record_for_hd) {
            if (!record_cmd(&g_gp0_pool.cmds, rec_len, &g_gp0_pool.cmd_cap, command, word, op, words)) {
                /* Out of memory fallback: execute immediately. */
                execute_command_1x(host, command, word, op, words);
            }
        } else if (execute) {
            execute_command_1x(host, command, word, op, words);
        }
        offset += words;
    }
}

static uint32_t process_node(PenyuHost *host, PenyuGuestMemory memory, uint32_t offset,
                             bool execute, bool record_for_hd, size_t *rec_len)
{
    const uint32_t tag = read_word(guest_span(memory, offset, 4));
    const size_t count = tag >> 24;
    if (count != 0) {
        const uint8_t *bytes = guest_span(memory, offset + 4, count * 4);
        process_packet(host, bytes, count, execute, record_for_hd, rec_len);
    }
    return tag & OT_END;
}

static void validate_ordering_table(PenyuHost *host, PenyuGuestMemory memory, uint32_t offset)
{
    /* Brent cycle detection keeps one anchor and visits each traversed tag once. */
    uint32_t anchor = offset;
    unsigned power = 1;
    unsigned distance = 0;
    for (unsigned nodes = 0; offset != OT_END; ++nodes) {
        if (nodes == OT_MAX_NODES)
            wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
        offset = process_node(host, memory, offset, false, false, NULL);
        if (offset == anchor)
            wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
        if (++distance == power) {
            anchor = offset;
            power *= 2;
            distance = 0;
        }
    }
}

uint64_t g_gp0_ot_us_accum = 0;
uint32_t g_gp0_ot_calls_accum = 0;

void w2c_host_gpu_draw_ot(uint64_t context, uint32_t offset)
{
    offset &= OT_END;
    if (offset == OT_END)
        return;
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const PenyuGuestMemory memory = guest_memory(host);

#ifdef HMBTN_PS4
    const uint64_t t0 = sceKernelGetProcessTime();
#endif

    const int s = penyu_gpu_hd_scale(host);
    if (s <= 1) {
        validate_ordering_table(host, memory, offset);
        while (offset != OT_END)
            offset = process_node(host, memory, offset, true, false, NULL);
#ifdef HMBTN_PS4
        g_gp0_ot_us_accum += sceKernelGetProcessTime() - t0;
        ++g_gp0_ot_calls_accum;
#endif
        return;
    }

    /* Single-pass Brent cycle check + command recording (avoids walking the OT twice). */
    size_t rec_len = 0;
    uint32_t anchor = offset;
    unsigned power = 1;
    unsigned distance = 0;
    for (unsigned nodes = 0; offset != OT_END; ++nodes) {
        if (nodes == OT_MAX_NODES)
            wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
        offset = process_node(host, memory, offset, false, true, &rec_len);
        if (offset == anchor)
            wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
        if (++distance == power) {
            anchor = offset;
            power *= 2;
            distance = 0;
        }
    }

    /* Execute recorded commands in parallel HD batches split at any VRAM-mutating barrier. */
#ifdef HMBTN_PS4
    const uint64_t walk_done = sceKernelGetProcessTime();
    g_gp0_walk_us_accum += walk_done - t0;
#endif
    size_t batch_start = 0;
    for (size_t i = 0; i < rec_len; ++i) {
        if (is_barrier_op(g_gp0_pool.cmds[i].op)) {
            if (i > batch_start)
                flush_hd_batch(host, g_gp0_pool.cmds + batch_start, i - batch_start, s);
#ifdef HMBTN_PS4
            const uint64_t bar_t0 = sceKernelGetProcessTime();
#endif
            execute_barrier_cmd(host, &g_gp0_pool.cmds[i]);
#ifdef HMBTN_PS4
            g_gp0_bar_us_accum += sceKernelGetProcessTime() - bar_t0;
            ++g_gp0_bar_cnt_accum;
#endif
            batch_start = i + 1;
        }
    }
    if (rec_len > batch_start)
        flush_hd_batch(host, g_gp0_pool.cmds + batch_start, rec_len - batch_start, s);

#ifdef HMBTN_PS4
    g_gp0_ot_us_accum += sceKernelGetProcessTime() - t0;
    ++g_gp0_ot_calls_accum;
#endif
}

void w2c_host_gpu_command(uint64_t context, uint64_t offset, uint32_t count)
{
    if (count == 0 || count > INT32_MAX)
        return;
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const uint8_t *bytes = guest_span(guest_memory(host), (uint32_t)offset, (size_t)count * 4);
    process_packet(host, bytes, count, false, false, NULL);
    process_packet(host, bytes, count, true, false, NULL);
}
