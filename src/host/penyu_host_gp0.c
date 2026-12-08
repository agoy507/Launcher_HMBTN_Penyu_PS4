#include "penyu_host_gpu_internal.h"

#include <stdlib.h>
#include <string.h>

#ifdef HMBTN_PS4
#include <orbis/libkernel.h>
#define HMBTN_GP0_USE_ORBIS_THREADS 1
#endif

enum {
    OT_END = 0xffffff,
    OT_MAX_NODES = 200000,
    GP0_MAX_WORKERS = 6,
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
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    unsigned tr = ((texel & 31u) * (unsigned)r) >> 7u;
    unsigned tg = (((texel >> 5u) & 31u) * (unsigned)g) >> 7u;
    unsigned tb = (((texel >> 10u) & 31u) * (unsigned)b) >> 7u;
    if (tr > 31u) tr = 31u;
    if (tg > 31u) tg = 31u;
    if (tb > 31u) tb = 31u;
    return (uint16_t)((texel & VRAM_MASK_BIT) | tr | (tg << 5u) | (tb << 10u));
}

static inline uint16_t pack_clamped_rgb555(int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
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
    uint16_t result = color & VRAM_MASK_BIT;
    for (unsigned shift = 0; shift < 15; shift += 5) {
        const int back = background >> shift & 31;
        const int front = color >> shift & 31;
        int component;
        switch (mode) {
        case 0: component = (back + front) >> 1; break;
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
    if (count == 4 && style.textured) {
        int qx0 = min_int(min_int(vertices[0].x, vertices[1].x), min_int(vertices[2].x, vertices[3].x));
        int qx1 = max_int(max_int(vertices[0].x, vertices[1].x), max_int(vertices[2].x, vertices[3].x));
        int qy0 = min_int(min_int(vertices[0].y, vertices[1].y), min_int(vertices[2].y, vertices[3].y));
        int qy1 = max_int(max_int(vertices[0].y, vertices[1].y), max_int(vertices[2].y, vertices[3].y));
        int qu0 = min_int(min_int(vertices[0].u, vertices[1].u), min_int(vertices[2].u, vertices[3].u));
        int qu1 = max_int(max_int(vertices[0].u, vertices[1].u), max_int(vertices[2].u, vertices[3].u));
        int qv0 = min_int(min_int(vertices[0].v, vertices[1].v), min_int(vertices[2].v, vertices[3].v));
        int qv1 = max_int(max_int(vertices[0].v, vertices[1].v), max_int(vertices[2].v, vertices[3].v));
        /* Character, villager, animal, and crop billboard quads are compact sprites (<=68x88 px). */
        style.is_sprite_quad = ((qx1 - qx0) <= 68 && (qy1 - qy0) <= 88 &&
                                (qu1 - qu0) <= 64 && (qv1 - qv0) <= 64);
    }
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
 *  4-Core Band-Parallel GP0 Worker Pool (PS4 scePthread pinned to cores 1..3)
 * ============================================================================ */

typedef enum {
    GP0_JOB_BAND = 0,
    GP0_JOB_ROWS = 1,
} Gp0JobKind;

typedef struct {
    Gp0RecordedCmd *cmds;
    size_t cmd_cap;

    Gp0JobKind job_kind;

    /* Current parallel GP0 band batch descriptor */
    PenyuHost *job_host;
    const Gp0RecordedCmd *job_cmds;
    size_t job_count;
    PenyuDrawEnv job_init_draw;
    bool job_init_force_mask;
    bool job_init_skip_masked;
    int job_min_hy;
    int job_max_hy;
    int thread_count;

    /* Generic parallel row-slice job descriptor (used by 720p convert/blit) */
    PenyuParallelRowFn row_fn;
    void *row_ctx;
    int row_total;
    int row_granularity;

    /* Band 0 final draw state (copied back to host after batch finishes) */
    PenyuDrawEnv out_draw;
    bool out_force_mask;
    bool out_skip_masked;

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

    const int span = p->job_max_hy - p->job_min_hy;
    const int y0 = p->job_min_hy + (span * band_idx) / n;
    const int y1 = p->job_min_hy + (span * (band_idx + 1)) / n;

    Gp0BandCtx ctx = {
        .host = p->job_host,
        .draw = p->job_init_draw,
        .force_mask = p->job_init_force_mask,
        .skip_masked = p->job_init_skip_masked,
        .hd_band_only = true,
        .band_y0 = y0,
        .band_y1 = y1,
        .band_idx = band_idx,
    };
    for (size_t i = 0; i < p->job_count; ++i) {
        execute_draw_cmd_band(&ctx, &p->job_cmds[i]);
    }
    if (band_idx == 0) {
        p->out_draw = ctx.draw;
        p->out_force_mask = ctx.force_mask;
        p->out_skip_masked = ctx.skip_masked;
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
            /* Pin each GP0 worker to its own Jaguar CPU core (cores 1, 2, 3). */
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

    /* Find the active HD vertical clip range for balanced 6-band splitting across PS1 double-buffers. */
    int min_top = host->draw.top;
    int max_bot = min_int(host->draw.bottom, VRAM_Y_MASK) + 1;
    size_t draw_ops = 0;
    for (size_t i = 0; i < count; ++i) {
        const unsigned op = cmds[i].op;
        if (op == 0xe3u) {
            const int t = (int)((cmds[i].word >> 10) & VRAM_Y_MASK);
            if (t < min_top) min_top = t;
        } else if (op == 0xe4u) {
            const int b = min_int((int)((cmds[i].word >> 10) & VRAM_Y_MASK), VRAM_Y_MASK) + 1;
            if (b > max_bot) max_bot = b;
        } else if (op >= 0x20u && op <= 0x7fu) {
            ++draw_ops;
        }
    }
    if (min_top < 0) min_top = 0;
    if (max_bot > PENYU_VRAM_BANK_HEIGHT) max_bot = PENYU_VRAM_BANK_HEIGHT;
    if (min_top >= max_bot) {
        min_top = 0;
        max_bot = PENYU_VRAM_BANK_HEIGHT;
    }

    Gp0Pool *p = &g_gp0_pool;
    p->job_kind = GP0_JOB_BAND;
    p->job_host = host;
    p->job_cmds = cmds;
    p->job_count = count;
    p->job_init_draw = host->draw;
    p->job_init_force_mask = host->vram_force_mask_bit;
    p->job_init_skip_masked = host->vram_skip_masked;
    p->job_min_hy = min_top * s;
    p->job_max_hy = max_bot * s;

#ifdef HMBTN_GP0_USE_ORBIS_THREADS
    gp0_pool_ensure_init(host);
    if (p->pool_ready && p->thread_count > 1 && draw_ops >= 8u &&
        (p->job_max_hy - p->job_min_hy) >= p->thread_count * 4) {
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

        host->draw = p->out_draw;
        host->vram_force_mask_bit = p->out_force_mask;
        host->vram_skip_masked = p->out_skip_masked;
        return;
    }
#endif

    (void)draw_ops;
    const int saved = p->thread_count;
    p->thread_count = 1;
    run_gp0_band(0);
    p->thread_count = saved;
    host->draw = p->out_draw;
    host->vram_force_mask_bit = p->out_force_mask;
    host->vram_skip_masked = p->out_skip_masked;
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
    size_t batch_start = 0;
    for (size_t i = 0; i < rec_len; ++i) {
        if (is_barrier_op(g_gp0_pool.cmds[i].op)) {
            if (i > batch_start)
                flush_hd_batch(host, g_gp0_pool.cmds + batch_start, i - batch_start, s);
            execute_barrier_cmd(host, &g_gp0_pool.cmds[i]);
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
