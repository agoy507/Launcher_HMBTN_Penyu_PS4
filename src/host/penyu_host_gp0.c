#include "penyu_host_gpu_internal.h"

enum { OT_END = 0xffffff, OT_MAX_NODES = 200000 };

typedef struct {
    unsigned x;
    unsigned y;
    unsigned clut_x;
    unsigned clut_y;
    unsigned depth;
} Gp0Texture;

static uint32_t read_word(const uint8_t *bytes)
{
    return (uint32_t)read_u16_le(bytes) | (uint32_t)read_u16_le(bytes + 2) << 16;
}

static int signed_coord(uint32_t value)
{
    const int coordinate = (int)(value & 0x7ff);
    return coordinate >= 0x400 ? coordinate - 0x800 : coordinate;
}

static int min_int(int first, int second)
{
    return first < second ? first : second;
}

static int max_int(int first, int second)
{
    return first > second ? first : second;
}

static unsigned wrap_uv(int coordinate, unsigned mask, unsigned offset)
{
    return ((unsigned)coordinate & 255u & ~(mask << 3)) | ((mask & offset) << 3);
}

static uint16_t sample_texture(const uint16_t *vram, Gp0Texture texture, unsigned u, unsigned v)
{
    const uint16_t *line = vram + (texture.y + v) * PENYU_VRAM_WIDTH;
    if (texture.depth >= 2)
        return line[(texture.x + u) & VRAM_X_MASK];

    const unsigned bits = 4u << texture.depth;
    const unsigned per_word = 16 / bits;
    const uint16_t packed = line[(texture.x + u / per_word) & VRAM_X_MASK];
    const unsigned index = (packed >> (u % per_word * bits)) & ((1u << bits) - 1);
    const uint16_t *palette = vram + texture.clut_y * PENYU_VRAM_WIDTH;
    return palette[(texture.clut_x + index) & VRAM_X_MASK];
}

static uint16_t sample_texture_bilinear(const uint16_t *vram, Gp0Texture texture,
                                        float uf, float vf,
                                        int u_min, int u_max, int v_min, int v_max,
                                        const PenyuDrawEnv *draw)
{
    /* Clamp fractional UV inside the triangle's UV bounds to prevent PS1 atlas seam bleed. */
    if (uf < (float)u_min) uf = (float)u_min;
    if (uf > (float)u_max) uf = (float)u_max;
    if (vf < (float)v_min) vf = (float)v_min;
    if (vf > (float)v_max) vf = (float)v_max;

    const int u_fix = (int)(uf * 256.0f);
    const int v_fix = (int)(vf * 256.0f);
    const int u0 = u_fix >> 8;
    const int v0 = v_fix >> 8;
    const uint32_t fu = (uint32_t)(u_fix & 255);
    const uint32_t fv = (uint32_t)(v_fix & 255);

    const unsigned wu0 = wrap_uv(u0, draw->texture_mask_x, draw->texture_offset_x);
    const unsigned wv0 = wrap_uv(v0, draw->texture_mask_y, draw->texture_offset_y);
    if ((fu | fv) == 0u)
        return sample_texture(vram, texture, wu0, wv0);

    const int u1 = (u0 < u_max) ? (u0 + 1) : u0;
    const int v1 = (v0 < v_max) ? (v0 + 1) : v0;
    const unsigned wu1 = wrap_uv(u1, draw->texture_mask_x, draw->texture_offset_x);
    const unsigned wv1 = wrap_uv(v1, draw->texture_mask_y, draw->texture_offset_y);

    const uint16_t t00 = sample_texture(vram, texture, wu0, wv0);
    const uint16_t t10 = sample_texture(vram, texture, wu1, wv0);
    const uint16_t t01 = sample_texture(vram, texture, wu0, wv1);
    const uint16_t t11 = sample_texture(vram, texture, wu1, wv1);

    if (t00 == t10 && t00 == t01 && t00 == t11)
        return t00;

    const uint32_t inv_u = 256u - fu;
    const uint32_t inv_v = 256u - fv;
    const uint32_t weights[4] = {
        (inv_u * inv_v) >> 8u,
        (fu    * inv_v) >> 8u,
        (inv_u * fv)    >> 8u,
        (fu    * fv)    >> 8u,
    };
    const uint16_t texels[4] = {t00, t10, t01, t11};

    uint32_t opaque_w = 0u, semi_w = 0u;
    uint32_t r_sum = 0u, g_sum = 0u, b_sum = 0u;
    for (int k = 0; k < 4; ++k) {
        const uint16_t t = texels[k];
        const uint32_t w = weights[k];
        if (t != 0u && w != 0u) {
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
    if (out == 0u)
        out = 1u;
    return out;
}

static uint16_t modulate(uint16_t texel, uint32_t rgb)
{
    uint16_t color = texel & VRAM_MASK_BIT;
    for (unsigned channel = 0; channel < 3; ++channel) {
        const unsigned t = texel >> (channel * 5) & 31;
        const unsigned c = rgb >> (channel * 8) & 255;
        color |= (uint16_t)(min_int((int)(t * c >> 7), 31) << (channel * 5));
    }
    return color;
}

static uint16_t blend(uint16_t background, uint16_t color, unsigned mode)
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

static void draw_rectangle(PenyuHost *host, const uint8_t *bytes, uint32_t command)
{
    static const int fixed_size[] = {0, 1, 8, 16};
    const PenyuDrawEnv draw = host->draw;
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
    const int top = max_int(y, draw.top);
    const int bottom = min_int(y + height, min_int(draw.bottom, VRAM_Y_MASK) + 1);
    if (left >= right || top >= bottom)
        return;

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
    const uint16_t force = host->vram_force_mask_bit ? VRAM_MASK_BIT : 0;
    const unsigned blend_mode = page >> 5 & 3;
    uint16_t *vram = penyu_gpu_require_vram(host);

    for (int row = top; row < bottom; ++row) {
        uint16_t *line = vram + (size_t)row * PENYU_VRAM_WIDTH;
        uint16_t *wide_line = margin > 0 ? host->wide_vram + (size_t)row * (size_t)wide_width : NULL;
        uint16_t *hd_base = s > 1 ? host->hd_vram + (size_t)(row * s) * (size_t)hd_width : NULL;
        const unsigned v = wrap_uv(v_start + (row - y) * v_step, draw.texture_mask_y, draw.texture_offset_y);
        for (int column = left; column < right; ++column) {
            const bool in_vram = wide_clip ? (column >= 0 && column < 320) : (column >= 0 && column <= VRAM_X_MASK);
            const bool in_wide = wide_line != NULL && column >= -margin && column < 320 + margin;
            const bool in_hd = hd_base != NULL && column >= -margin && column < 320 + margin;
            uint16_t *primary = in_wide ? (wide_line + column + margin) : (line + column);
            if (host->vram_skip_masked && (*primary & VRAM_MASK_BIT))
                continue;
            uint16_t color = solid;
            bool mix = semi_transparent;
            if (textured) {
                const unsigned u = wrap_uv(u_start + (column - x) * u_step, draw.texture_mask_x, draw.texture_offset_x);
                const uint16_t texel = sample_texture(vram, texture, u, v);
                if (!texel)
                    continue;
                color = (op & 1) ? texel : modulate(texel, command);
                mix &= (texel & VRAM_MASK_BIT) != 0;
            }
            const uint16_t base_color = color;
            if (mix)
                color = blend(*primary, color, blend_mode);
            const uint16_t out_pixel = color | force;
            if (in_wide)
                wide_line[column + margin] = out_pixel;
            if (in_vram)
                line[column] = out_pixel;
            if (in_hd) {
                const int hx = (column + margin) * s;
                if (!mix) {
                    for (int sy = 0; sy < s; ++sy) {
                        uint16_t *hl = hd_base + (size_t)sy * (size_t)hd_width + hx;
                        for (int sx = 0; sx < s; ++sx)
                            hl[sx] = out_pixel;
                    }
                } else {
                    for (int sy = 0; sy < s; ++sy) {
                        uint16_t *hl = hd_base + (size_t)sy * (size_t)hd_width + hx;
                        for (int sx = 0; sx < s; ++sx) {
                            if (!host->vram_skip_masked || (hl[sx] & VRAM_MASK_BIT) == 0)
                                hl[sx] = blend(hl[sx], base_color, blend_mode) | force;
                        }
                    }
                }
            }
        }
    }
}

static void set_draw_state(PenyuHost *host, unsigned op, uint32_t word)
{
    PenyuDrawEnv *draw = &host->draw;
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
        host->vram_force_mask_bit = (word & 1) != 0;
        host->vram_skip_masked = (word & 2) != 0;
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
    unsigned blend_mode;
    Gp0Texture texture;
} Gp0Polygon;

static Gp0Vertex vertex(const PenyuDrawEnv *draw, uint32_t xy, uint32_t rgb, uint32_t uv)
{
    return (Gp0Vertex){
        .x = signed_coord(xy) + draw->offset_x,
        .y = signed_coord(xy >> 16) + draw->offset_y,
        .rgb = rgb & 0xffffff,
        .u = uv & 255,
        .v = uv >> 8 & 255,
    };
}

static int dither_at(int x, int y)
{
    static const int8_t values[] = {-4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2};
    return values[(y & 3) * 4 + (x & 3)];
}

static uint16_t dither_rgb555(uint32_t rgb, int dither)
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

static void write_geometry_pixel(const PenyuHost *host, uint16_t *pixel, uint16_t color, bool semi, unsigned mode)
{
    if (host->vram_skip_masked && (*pixel & VRAM_MASK_BIT))
        return;
    if (semi)
        color = blend(*pixel, color, mode);
    *pixel = color | (host->vram_force_mask_bit ? VRAM_MASK_BIT : 0);
}

static int edge(Gp0Vertex a, Gp0Vertex b, int x, int y)
{
    return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

static int edge_bias(Gp0Vertex a, Gp0Vertex b)
{
    return b.y < a.y || (b.y == a.y && b.x > a.x) ? 0 : -1;
}

static uint32_t interpolate_rgb(Gp0Vertex a, Gp0Vertex b, Gp0Vertex c, float wa, float wb, float wc)
{
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const float component = (float)(b.rgb >> shift & 255) * wb + (float)(a.rgb >> shift & 255) * wa +
                                (float)(c.rgb >> shift & 255) * wc;
        rgb |= (uint32_t)component << shift;
    }
    return rgb;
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

static void draw_triangle(PenyuHost *host, const Gp0Polygon *style, Gp0Vertex a, Gp0Vertex b, Gp0Vertex c)
{
    const int x0 = min_int(a.x, min_int(b.x, c.x));
    const int y0 = min_int(a.y, min_int(b.y, c.y));
    const int x1 = max_int(a.x, max_int(b.x, c.x));
    const int y1 = max_int(a.y, max_int(b.y, c.y));
    if (x1 - x0 >= PENYU_VRAM_WIDTH || y1 - y0 >= PENYU_VRAM_BANK_HEIGHT)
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

    const PenyuDrawEnv draw = host->draw;
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const bool wide_clip = margin > 0 && draw.left == 0 && draw.right == 319;
    const int clip_left = wide_clip ? -margin : (int)draw.left;
    const int clip_right = wide_clip ? (320 + margin) : (min_int(draw.right, VRAM_X_MASK) + 1);
    const int left = max_int(x0, clip_left);
    const int top = max_int(y0, draw.top);
    const int right = min_int(x1, clip_right);
    const int bottom = min_int(y1, min_int(draw.bottom, VRAM_Y_MASK) + 1);
    if (left >= right || top >= bottom)
        return;

    const int s = penyu_gpu_hd_scale(host);
    const bool hd_target = (s > 1) && (wide_clip || clip_left < 320);
    const bool need_bary = style->smooth || style->textured;
    const bool bilinear_3d = host->config.bilinear_3d && style->textured;
    const bool use_dither = style->dither && !host->config.disable_dither;
    const int u_min = min_int(a.u, min_int(b.u, c.u));
    const int u_max = max_int(a.u, max_int(b.u, c.u));
    const int v_min = min_int(a.v, min_int(b.v, c.v));
    const int v_max = max_int(a.v, max_int(b.v, c.v));
    const uint16_t flat_rgb555 = penyu_gpu_rgb555(a.rgb);
    uint16_t *vram = penyu_gpu_require_vram(host);

    if (hd_target) {
        /* True Sx HD Internal Resolution rasterizer (2x=852x480 or 3x=1278x720)
           with incremental per-scanline UV/RGB stepping for high FPS on PS4 Jaguar. */
        Gp0Vertex ha = a, hb = b, hc = c;
        ha.x *= s; ha.y *= s;
        hb.x *= s; hb.y *= s;
        hc.x *= s; hc.y *= s;

        const int hd_width = wide_width * s;
        const int h_margin = margin * s;
        const int h_left = left * s;
        const int h_right = right * s;
        const int h_top = top * s;
        const int h_bottom = bottom * s;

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

        const int hd_min_x = -h_margin;
        const int hd_max_x = (320 + margin) * s;
        const int vram_max_x = wide_clip ? (320 * s) : ((VRAM_X_MASK + 1) * s);
        const bool is_textured = style->textured;
        const bool is_smooth = style->smooth;
        const bool is_raw = style->raw;
        const bool is_semi = style->semi;
        const unsigned blend_mode = style->blend_mode;
        const unsigned t_mask_x = draw.texture_mask_x;
        const unsigned t_off_x = draw.texture_offset_x;
        const unsigned t_mask_y = draw.texture_mask_y;
        const unsigned t_off_y = draw.texture_offset_y;
        const Gp0Texture tex = style->texture;
        const uint16_t *palette = vram + tex.clut_y * PENYU_VRAM_WIDTH;

        int sub_y = h_top % s;
        int y1x = h_top / s;
        for (int hy = h_top; hy < h_bottom; ++hy) {
            const bool write_1x_row = (sub_y == 0);
            uint16_t *hd_line = host->hd_vram + (size_t)hy * (size_t)hd_width;
            uint16_t *line1x = write_1x_row ? (vram + (size_t)y1x * PENYU_VRAM_WIDTH) : NULL;
            uint16_t *wide1x = (write_1x_row && margin > 0)
                ? (host->wide_vram + (size_t)y1x * (size_t)wide_width) : NULL;

            int ea = edge(hb, hc, h_left, hy);
            int eb = edge(hc, ha, h_left, hy);
            int ec = edge(ha, hb, h_left, hy);

            /* Fast integer skip to the first pixel inside the triangle on this scanline. */
            int hx = h_left;
            while (hx < h_right && (ea + h_bias_a < 0 || eb + h_bias_b < 0 || ec + h_bias_c < 0)) {
                ++hx;
                ea += h_step_ea;
                eb += h_step_eb;
                ec += h_step_ec;
            }
            if (hx < h_right) {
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
                int x1x = (hx >= 0) ? (hx / s) : -((-hx + s - 1) / s);
                int sub_x = hx - x1x * s;

                for (; hx < h_right; ++hx, ea += h_step_ea, eb += h_step_eb, ec += h_step_ec) {
                    if (ea + h_bias_a < 0 || eb + h_bias_b < 0 || ec + h_bias_c < 0)
                        break;

                    uint16_t color;
                    bool semi = is_semi;
                    if (is_textured) {
                        int ui = u_fp >> 16;
                        int vi = v_fp >> 16;
                        if (ui < u_min) ui = u_min; else if (ui > u_max) ui = u_max;
                        if (vi < v_min) vi = v_min; else if (vi > v_max) vi = v_max;
                        const unsigned u = wrap_uv(ui, t_mask_x, t_off_x);
                        const unsigned v = wrap_uv(vi, t_mask_y, t_off_y);
                        const uint16_t *tline = vram + (tex.y + v) * PENYU_VRAM_WIDTH;
                        uint16_t texel;
                        if (tex.depth == 0u) {
                            const uint16_t packed = tline[(tex.x + (u >> 2u)) & VRAM_X_MASK];
                            texel = palette[(tex.clut_x + ((packed >> ((u & 3u) << 2u)) & 15u)) & VRAM_X_MASK];
                        } else if (tex.depth == 1u) {
                            const uint16_t packed = tline[(tex.x + (u >> 1u)) & VRAM_X_MASK];
                            texel = palette[(tex.clut_x + ((packed >> ((u & 1u) << 3u)) & 255u)) & VRAM_X_MASK];
                        } else {
                            texel = tline[(tex.x + u) & VRAM_X_MASK];
                        }
                        u_fp += du_fp;
                        v_fp += dv_fp;
                        if (!texel) {
                            if (is_smooth) { r_fp += dr_fp; g_fp += dg_fp; b_fp += db_fp; }
                            if (++sub_x == s) { sub_x = 0; ++x1x; }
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

                    if (hx >= hd_min_x && hx < hd_max_x)
                        write_geometry_pixel(host, hd_line + hx + h_margin, color, semi, blend_mode);
                    if (write_1x_row && sub_x == 0) {
                        if (wide1x && x1x >= -margin && x1x < 320 + margin)
                            write_geometry_pixel(host, wide1x + x1x + margin, color, semi, blend_mode);
                        if (hx >= 0 && hx < vram_max_x)
                            write_geometry_pixel(host, line1x + x1x, color, semi, blend_mode);
                    }
                    if (++sub_x == s) { sub_x = 0; ++x1x; }
                }
            }
            if (++sub_y == s) { sub_y = 0; ++y1x; }
        }
        return;
    }

    const int bias_a = edge_bias(b, c);
    const int bias_b = edge_bias(c, a);
    const int bias_c = edge_bias(a, b);
    const int step_ea = b.y - c.y;
    const int step_eb = c.y - a.y;
    const int step_ec = a.y - b.y;
    const float inverse_area = 1.0f / (float)area;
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
                    if (bilinear_3d) {
                        texel = sample_texture_bilinear(vram, style->texture, uf, vf,
                                                        u_min, u_max, v_min, v_max, &draw);
                    } else {
                        const unsigned u = wrap_uv((int)uf, draw.texture_mask_x, draw.texture_offset_x);
                        const unsigned v = wrap_uv((int)vf, draw.texture_mask_y, draw.texture_offset_y);
                        texel = sample_texture(vram, style->texture, u, v);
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
                write_geometry_pixel(host, wide_line + x + margin, color, semi, style->blend_mode);
            if (wide_clip ? (x >= 0 && x < 320) : (x >= 0 && x <= VRAM_X_MASK))
                write_geometry_pixel(host, line + x, color, semi, style->blend_mode);
        }
    }
}

static void draw_polygon(PenyuHost *host, const uint8_t *bytes, uint32_t command)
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
    unsigned page = host->draw.texture_page;
    for (unsigned index = 0; index < count; ++index) {
        const uint32_t rgb = style.smooth ? read_word(bytes + cursor++ * 4) : flat_color;
        const uint32_t xy = read_word(bytes + cursor++ * 4);
        const uint32_t uv = style.textured ? read_word(bytes + cursor++ * 4) : 0;
        vertices[index] = vertex(&host->draw, xy, rgb, uv);
        if (style.textured && index == 0) {
            style.texture.clut_x = uv >> 12 & 0x3f0;
            style.texture.clut_y = uv >> 22;
        }
        if (style.textured && index == 1)
            page = uv >> 16;
    }
    if (style.textured) {
        host->draw.texture_page = (uint16_t)((host->draw.texture_page & 0x3400) | (page & 0x09ff));
        style.texture.x = (page & 15) << 6;
        style.texture.y = (page & 16) << 4 | (page >> 2 & 0x600);
        style.texture.depth = page >> 7 & 3;
    }
    style.blend_mode = page >> 5 & 3;
    style.dither = style.smooth && (host->draw.texture_page & 0x200) != 0;
    draw_triangle(host, &style, vertices[0], vertices[1], vertices[2]);
    if (count == 4)
        draw_triangle(host, &style, vertices[1], vertices[2], vertices[3]);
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

static void draw_line_segment(PenyuHost *host, Gp0Vertex first, Gp0Vertex next, bool semi)
{
    const int dx = next.x - first.x;
    const int dy = next.y - first.y;
    const int width = dx < 0 ? -dx : dx;
    const int height = dy < 0 ? -dy : dy;
    if (width >= PENYU_VRAM_WIDTH || height >= PENYU_VRAM_BANK_HEIGHT)
        return;

    const int steps = max_int(width, height);
    const int bias_x = dx < 0 ? -steps / 2 : steps / 2;
    const int bias_y = dy < 0 ? -steps / 2 : steps / 2;
    const PenyuDrawEnv draw = host->draw;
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
    for (int step = 0; step <= steps; ++step) {
        const int x = first.x + (steps ? (step * dx + bias_x) / steps : 0);
        const int y = first.y + (steps ? (step * dy + bias_y) / steps : 0);
        if (x < clip_left || x > right || y < draw.top || y > bottom)
            continue;
        const uint32_t rgb = line_color(first, next, step, steps);
        const uint16_t color = dither_rgb555(rgb, use_dither ? dither_at(x, y) : 0);
        if (margin > 0 && x >= -margin && x < 320 + margin)
            write_geometry_pixel(host, host->wide_vram + (size_t)y * (size_t)wide_width + (x + margin),
                                 color, semi, blend_mode);
        if (wide_clip ? (x >= 0 && x < 320) : (x >= 0 && x <= VRAM_X_MASK))
            write_geometry_pixel(host, vram + (size_t)y * PENYU_VRAM_WIDTH + x, color, semi, blend_mode);
    }
    if (s > 1) {
        const int hd_width = wide_width * s;
        const int h_margin = margin * s;
        const int hdx = dx * s;
        const int hdy = dy * s;
        const int hsteps = steps * s;
        const int hbx = hdx < 0 ? -hsteps / 2 : hsteps / 2;
        const int hby = hdy < 0 ? -hsteps / 2 : hsteps / 2;
        const int h_cleft = clip_left * s;
        const int h_cright = (right + 1) * s - 1;
        const int h_ctop = draw.top * s;
        const int h_cbot = (bottom + 1) * s - 1;
        for (int step = 0; step <= hsteps; ++step) {
            const int hx = first.x * s + (hsteps ? (step * hdx + hbx) / hsteps : 0);
            const int hy = first.y * s + (hsteps ? (step * hdy + hby) / hsteps : 0);
            if (hx < h_cleft || hx > h_cright || hy < h_ctop || hy > h_cbot)
                continue;
            if (hx < -h_margin || hx >= (320 + margin) * s)
                continue;
            const uint32_t rgb = line_color(first, next, step, hsteps);
            const uint16_t color = penyu_gpu_rgb555(rgb);
            write_geometry_pixel(host, host->hd_vram + (size_t)hy * (size_t)hd_width + (hx + h_margin),
                                 color, semi, blend_mode);
        }
    }
}

static bool line_terminator(uint32_t word)
{
    return (word & 0xf000f000) == 0x50005000;
}

static void draw_lines(PenyuHost *host, const uint8_t *bytes, uint32_t command, size_t words)
{
    const unsigned op = command >> 24;
    const bool smooth = (op & 16) != 0;
    const bool polyline = (op & 8) != 0;
    Gp0Vertex first = vertex(&host->draw, read_word(bytes + 4), command, 0);
    for (size_t index = 2; index < words;) {
        const uint32_t candidate = read_word(bytes + index * 4);
        if (polyline && index > 2 && line_terminator(candidate))
            break;
        const uint32_t rgb = smooth ? candidate : first.rgb;
        if (smooth)
            ++index;
        const Gp0Vertex next = vertex(&host->draw, read_word(bytes + index++ * 4), rgb, 0);
        draw_line_segment(host, first, next, (op & 2) != 0);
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

static void execute_command(PenyuHost *host, const uint8_t *bytes, uint32_t word, unsigned op, size_t words)
{
    if (op >= 0xe1 && op <= 0xe6) {
        set_draw_state(host, op, word);
    } else if (op >= 0xc0 && op <= 0xdf) {
        /* Copy Rectangle (VRAM -> CPU) header in GP0 stream; ignored like Penyu host. */
    } else if (op >= 0xa0 && op <= 0xbf) {
        upload_vram_rect(host, bytes, words);
    } else if (op >= 0x80) {
        penyu_gpu_copy_vram(host, read_word(bytes + 4), read_word(bytes + 8), read_word(bytes + 12));
    } else if (op >= 0x60) {
        draw_rectangle(host, bytes, word);
    } else if (op >= 0x40) {
        draw_lines(host, bytes, word, words);
    } else if (op >= 0x20) {
        draw_polygon(host, bytes, word);
    } else if (op == 2) {
        const uint32_t xy = read_word(bytes + 4);
        const uint32_t size = read_word(bytes + 8);
        const unsigned width = ((size & VRAM_X_MASK) + 15) & ~15u;
        penyu_gpu_fill_base(host, (int)(xy & 0x3f0), (int)(xy >> 16 & VRAM_Y_MASK),
                            width, size >> 16 & VRAM_Y_MASK, penyu_gpu_rgb555(word));
    }
}

static void process_packet(PenyuHost *host, const uint8_t *bytes, size_t count, bool execute)
{
    static uint64_t seen_unknown[4] = {0};
    for (size_t offset = 0; offset < count;) {
        const uint8_t *command = bytes + offset * 4;
        const uint32_t word = read_word(command);
        const unsigned op = word >> 24;
        const size_t words = command_words(op, command, count - offset);
        if (!words) {
            const uint64_t bit = UINT64_C(1) << (op & 63u);
            if (execute && (seen_unknown[op >> 6] & bit) == 0u) {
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
        if (execute)
            execute_command(host, command, word, op, words);
        offset += words;
    }
}

static uint32_t process_node(PenyuHost *host, PenyuGuestMemory memory, uint32_t offset, bool execute)
{
    const uint32_t tag = read_word(guest_span(memory, offset, 4));
    const size_t count = tag >> 24;
    if (count != 0) {
        const uint8_t *bytes = guest_span(memory, offset + 4, count * 4);
        process_packet(host, bytes, count, execute);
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
        offset = process_node(host, memory, offset, false);
        if (offset == anchor)
            wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
        if (++distance == power) {
            anchor = offset;
            power *= 2;
            distance = 0;
        }
    }
}

void w2c_host_gpu_draw_ot(uint64_t context, uint32_t offset)
{
    offset &= OT_END;
    if (offset == OT_END)
        return;
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const PenyuGuestMemory memory = guest_memory(host);
    validate_ordering_table(host, memory, offset);
    while (offset != OT_END)
        offset = process_node(host, memory, offset, true);
}

void w2c_host_gpu_command(uint64_t context, uint64_t offset, uint32_t count)
{
    if (count == 0 || count > INT32_MAX)
        return;
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const uint8_t *bytes = guest_span(guest_memory(host), (uint32_t)offset, (size_t)count * 4);
    process_packet(host, bytes, count, false);
    process_packet(host, bytes, count, true);
}
