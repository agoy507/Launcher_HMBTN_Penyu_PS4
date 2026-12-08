#include "penyu_host_gpu_internal.h"

#include <string.h>

typedef struct {
    int16_t x;
    int16_t y;
    int16_t width;
    int16_t height;
} VramRect;

enum {
    VRAM_BANK_MASK = (PENYU_VRAM_BANK_COUNT - 1) * PENYU_VRAM_BANK_HEIGHT,
};

static VramRect read_rect(const uint8_t *bytes)
{
    return (VramRect){
        read_i16_le(bytes),
        read_i16_le(bytes + 2),
        read_i16_le(bytes + 4),
        read_i16_le(bytes + 6),
    };
}

uint16_t *penyu_gpu_require_vram(PenyuHost *host)
{
    if (!host->vram || host->vram_word_count < PENYU_VRAM_WORDS)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    return host->vram;
}

void penyu_gpu_sync_hd_from_wide(PenyuHost *host)
{
    if (!host)
        return;
    const int s = penyu_gpu_hd_scale(host);
    if (s <= 1)
        return;
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int hd_width = wide_width * s;
    const uint16_t *vram = host->vram;
    const uint16_t *wide = host->wide_vram;
    if (!vram)
        return;
    for (int y = 0; y < PENYU_VRAM_BANK_HEIGHT; ++y) {
        const uint16_t *src = (margin > 0 && wide)
            ? (wide + (size_t)y * (size_t)wide_width)
            : (vram + (size_t)y * PENYU_VRAM_WIDTH);
        uint16_t *dst_base = host->hd_vram + (size_t)(y * s) * (size_t)hd_width;
        for (int x = 0; x < wide_width; ++x) {
            const uint16_t px = src[x];
            for (int sx = 0; sx < s; ++sx)
                dst_base[x * s + sx] = px;
        }
        for (int sy = 1; sy < s; ++sy)
            memcpy(dst_base + (size_t)sy * (size_t)hd_width, dst_base,
                   (size_t)hd_width * sizeof(uint16_t));
    }
}

void penyu_gpu_fill_base(PenyuHost *host, int x, int y, unsigned width, unsigned height, uint16_t color)
{
    if (width == 0 || height == 0)
        return;
    uint16_t *vram = penyu_gpu_require_vram(host);
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int s = penyu_gpu_hd_scale(host);
    const int hd_width = wide_width * s;
    const bool full_wide = margin > 0 && ((unsigned)x & VRAM_X_MASK) == 0 && width == 320;
    for (unsigned row = 0; row < height; ++row) {
        const unsigned wrapped_y = ((unsigned)y + row) & VRAM_Y_MASK;
        uint16_t *line = vram + wrapped_y * PENYU_VRAM_WIDTH;
        uint16_t *wide_line = margin > 0 ? host->wide_vram + (size_t)wrapped_y * (size_t)wide_width : NULL;
        uint16_t *hd_base = s > 1 ? host->hd_vram + (size_t)(wrapped_y * (unsigned)s) * (size_t)hd_width : NULL;
        for (unsigned column = 0; column < width; ++column) {
            const unsigned vx = ((unsigned)x + column) & VRAM_X_MASK;
            line[vx] = color;
            if (wide_line && !full_wide && vx < 320)
                wide_line[vx + (unsigned)margin] = color;
            if (hd_base && !full_wide && vx < 320) {
                const int hx = ((int)vx + margin) * s;
                for (int sy = 0; sy < s; ++sy) {
                    uint16_t *hl = hd_base + (size_t)sy * (size_t)hd_width + hx;
                    for (int sx = 0; sx < s; ++sx)
                        hl[sx] = color;
                }
            }
        }
        if (wide_line && full_wide) {
            for (int column = 0; column < wide_width; ++column)
                wide_line[column] = color;
        }
        if (hd_base && full_wide) {
            if (color == 0u) {
                memset(hd_base, 0, (size_t)hd_width * (size_t)s * sizeof(uint16_t));
            } else {
                for (int column = 0; column < hd_width; ++column)
                    hd_base[column] = color;
                for (int sy = 1; sy < s; ++sy)
                    memcpy(hd_base + (size_t)sy * (size_t)hd_width, hd_base,
                           (size_t)hd_width * sizeof(uint16_t));
            }
        }
    }
}

static void clear_image(PenyuHost *host, VramRect rect, uint32_t red, uint32_t green, uint32_t blue)
{
    if (rect.width <= 0 || rect.height <= 0)
        return;
    const unsigned width = rect.width > PENYU_VRAM_WIDTH ? PENYU_VRAM_WIDTH : rect.width;
    const unsigned height = rect.height > PENYU_VRAM_BANK_HEIGHT ? PENYU_VRAM_BANK_HEIGHT : rect.height;
    const uint32_t rgb = (red & 255) | (green & 255) << 8 | (blue & 255) << 16;
    penyu_gpu_fill_base(host, rect.x, rect.y, width, height, penyu_gpu_rgb555(rgb));
}

void w2c_host_gpu_clear_image(uint64_t context, uint32_t rect_offset,
                             uint32_t red, uint32_t green, uint32_t blue)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const VramRect rect = read_rect(guest_span(guest_memory(host), rect_offset, 8));
    clear_image(host, rect, red, green, blue);
}

static size_t bank_row(int y, int row)
{
    const unsigned bank = (unsigned)y & VRAM_BANK_MASK;
    return (bank | ((unsigned)(y + row) & VRAM_Y_MASK)) * PENYU_VRAM_WIDTH;
}

void w2c_host_gpu_load_image(uint64_t context, uint32_t rect_offset, uint32_t pixels_offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const PenyuGuestMemory memory = guest_memory(host);
    const VramRect rect = read_rect(guest_span(memory, rect_offset, 8));
    if (rect.width <= 0 || rect.height <= 0)
        return;

    const size_t bytes = (size_t)rect.width * (size_t)rect.height * 2;
    const uint8_t *source = guest_span(memory, pixels_offset, bytes);
    uint16_t *vram = penyu_gpu_require_vram(host);
    const unsigned x = (unsigned)rect.x & VRAM_X_MASK;

    /* The upload wraps within the bank selected by the initial Y coordinate. */
    const bool bank0 = ((unsigned)rect.y & VRAM_BANK_MASK) == 0;
    const int margin = bank0 ? penyu_gpu_wide_margin(host) : 0;
    const int wide_width = 320 + margin * 2;
    const int s = bank0 ? penyu_gpu_hd_scale(host) : 1;
    const int hd_width = wide_width * s;
    for (int row = 0; row < rect.height; ++row) {
        uint16_t *line = vram + bank_row(rect.y, row);
        const unsigned wy = ((unsigned)(rect.y + row)) & VRAM_Y_MASK;
        uint16_t *wide_line = margin > 0
            ? host->wide_vram + (size_t)wy * (size_t)wide_width
            : NULL;
        uint16_t *hd_base = s > 1
            ? host->hd_vram + (size_t)(wy * (unsigned)s) * (size_t)hd_width
            : NULL;
        for (int column = 0; column < rect.width; ++column) {
            const uint16_t pixel = read_u16_le(source);
            const unsigned vx = (x + (unsigned)column) & VRAM_X_MASK;
            line[vx] = pixel;
            if (wide_line && vx < 320)
                wide_line[vx + (unsigned)margin] = pixel;
            if (hd_base && vx < 320) {
                const int hx = ((int)vx + margin) * s;
                for (int sy = 0; sy < s; ++sy) {
                    uint16_t *hl = hd_base + (size_t)sy * (size_t)hd_width + hx;
                    for (int sx = 0; sx < s; ++sx)
                        hl[sx] = pixel;
                }
            }
            source += 2;
        }
    }
}

void w2c_host_gpu_store_image(uint64_t context, uint32_t rect_offset, uint32_t pixels_offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const PenyuGuestMemory memory = guest_memory(host);
    const VramRect rect = read_rect(guest_span(memory, rect_offset, 8));
    if (rect.width <= 0 || rect.height <= 0)
        return;

    const size_t bytes = (size_t)rect.width * (size_t)rect.height * 2;
    uint8_t *destination = guest_span(memory, pixels_offset, bytes);
    const uint16_t *vram = penyu_gpu_require_vram(host);
    const unsigned x = (unsigned)rect.x & VRAM_X_MASK;
    for (int row = 0; row < rect.height; ++row) {
        const uint16_t *line = vram + bank_row(rect.y, row);
        for (int column = 0; column < rect.width; ++column) {
            const uint16_t color = line[(x + (unsigned)column) & VRAM_X_MASK];
            destination[0] = (uint8_t)color;
            destination[1] = (uint8_t)(color >> 8);
            destination += 2;
        }
    }
}

static unsigned row_head(unsigned x, unsigned width)
{
    const unsigned room = PENYU_VRAM_WIDTH - x;
    return width < room ? width : room;
}

void penyu_gpu_copy_vram(PenyuHost *host, uint32_t source, uint32_t destination, uint32_t size)
{
    uint16_t *vram = penyu_gpu_require_vram(host);
    const unsigned sx = source & VRAM_X_MASK;
    const unsigned sy = (source >> 16) & VRAM_Y_MASK;
    const unsigned dx = destination & VRAM_X_MASK;
    const unsigned dy = (destination >> 16) & VRAM_Y_MASK;
    const unsigned packed_width = (uint16_t)size;
    const unsigned packed_height = size >> 16;
    const unsigned width = packed_width == 0 || packed_width > PENYU_VRAM_WIDTH ? PENYU_VRAM_WIDTH : packed_width;
    const unsigned height = packed_height == 0 ? PENYU_VRAM_BANK_HEIGHT : packed_height;
    const unsigned source_head = row_head(sx, width);
    const unsigned destination_head = row_head(dx, width);
    const uint16_t force_mask = host->vram_force_mask_bit ? VRAM_MASK_BIT : 0;
    const int margin = penyu_gpu_wide_margin(host);
    const int wide_width = 320 + margin * 2;
    const int s = penyu_gpu_hd_scale(host);
    const int hd_width = wide_width * s;
    const bool full_wide_copy = margin > 0 && sx == 0 && dx == 0 && width == 320;
    uint16_t snapshot[PENYU_VRAM_WIDTH];
    uint16_t wide_snapshot[PENYU_WIDE_WIDTH];
    uint16_t hd_snapshot[PENYU_HD_MAX_WIDTH];

    /* Snapshot each row, since writes may overlap later source rows. */
    for (unsigned row = 0; row < height; ++row) {
        const unsigned src_y = (sy + row) & VRAM_Y_MASK;
        const unsigned dst_y = (dy + row) & VRAM_Y_MASK;
        const uint16_t *from = vram + src_y * PENYU_VRAM_WIDTH;
        uint16_t *to = vram + dst_y * PENYU_VRAM_WIDTH;
        memcpy(snapshot, from + sx, source_head * sizeof(*snapshot));
        memcpy(snapshot + source_head, from, (width - source_head) * sizeof(*snapshot));
        if (!host->vram_skip_masked && !force_mask) {
            memcpy(to + dx, snapshot, destination_head * sizeof(*snapshot));
            memcpy(to, snapshot + destination_head, (width - destination_head) * sizeof(*snapshot));
        } else {
            for (unsigned column = 0; column < width; ++column) {
                uint16_t *pixel = to + ((dx + column) & VRAM_X_MASK);
                if (!host->vram_skip_masked || (*pixel & VRAM_MASK_BIT) == 0)
                    *pixel = snapshot[column] | force_mask;
            }
        }
        if (margin > 0) {
            uint16_t *wide_to = host->wide_vram + (size_t)dst_y * (size_t)wide_width;
            if (full_wide_copy) {
                const uint16_t *wide_from = host->wide_vram + (size_t)src_y * (size_t)wide_width;
                memcpy(wide_snapshot, wide_from, (size_t)wide_width * sizeof(*wide_snapshot));
                if (!host->vram_skip_masked && !force_mask) {
                    memcpy(wide_to, wide_snapshot, (size_t)wide_width * sizeof(*wide_snapshot));
                } else {
                    for (int column = 0; column < wide_width; ++column) {
                        if (!host->vram_skip_masked || (wide_to[column] & VRAM_MASK_BIT) == 0)
                            wide_to[column] = wide_snapshot[column] | force_mask;
                    }
                }
            } else {
                for (unsigned column = 0; column < width; ++column) {
                    const unsigned vx = (dx + column) & VRAM_X_MASK;
                    if (vx < 320) {
                        uint16_t *pixel = wide_to + vx + (unsigned)margin;
                        if (!host->vram_skip_masked || (*pixel & VRAM_MASK_BIT) == 0)
                            *pixel = snapshot[column] | force_mask;
                    }
                }
            }
        }
        if (s > 1) {
            if (full_wide_copy) {
                for (int sy_sub = 0; sy_sub < s; ++sy_sub) {
                    const uint16_t *hd_from = host->hd_vram + (size_t)(src_y * (unsigned)s + (unsigned)sy_sub) * (size_t)hd_width;
                    uint16_t *hd_to = host->hd_vram + (size_t)(dst_y * (unsigned)s + (unsigned)sy_sub) * (size_t)hd_width;
                    memcpy(hd_snapshot, hd_from, (size_t)hd_width * sizeof(*hd_snapshot));
                    if (!host->vram_skip_masked && !force_mask) {
                        memcpy(hd_to, hd_snapshot, (size_t)hd_width * sizeof(*hd_snapshot));
                    } else {
                        for (int col = 0; col < hd_width; ++col) {
                            if (!host->vram_skip_masked || (hd_to[col] & VRAM_MASK_BIT) == 0)
                                hd_to[col] = hd_snapshot[col] | force_mask;
                        }
                    }
                }
            } else {
                for (int sy_sub = 0; sy_sub < s; ++sy_sub) {
                    const uint16_t *hd_from = host->hd_vram + (size_t)(src_y * (unsigned)s + (unsigned)sy_sub) * (size_t)hd_width;
                    uint16_t *hd_to = host->hd_vram + (size_t)(dst_y * (unsigned)s + (unsigned)sy_sub) * (size_t)hd_width;
                    if (sx < 320)
                        memcpy(hd_snapshot, hd_from, (size_t)hd_width * sizeof(*hd_snapshot));
                    for (unsigned column = 0; column < width; ++column) {
                        const unsigned vx = (dx + column) & VRAM_X_MASK;
                        if (vx >= 320)
                            continue;
                        const unsigned svx = (sx + column) & VRAM_X_MASK;
                        const int dhx = ((int)vx + margin) * s;
                        if (svx < 320 && sx < 320) {
                            const int shx = ((int)svx + margin) * s;
                            for (int sx_sub = 0; sx_sub < s; ++sx_sub) {
                                uint16_t *p = hd_to + dhx + sx_sub;
                                if (!host->vram_skip_masked || (*p & VRAM_MASK_BIT) == 0)
                                    *p = hd_snapshot[shx + sx_sub] | force_mask;
                            }
                        } else {
                            const uint16_t px = snapshot[column] | force_mask;
                            for (int sx_sub = 0; sx_sub < s; ++sx_sub) {
                                uint16_t *p = hd_to + dhx + sx_sub;
                                if (!host->vram_skip_masked || (*p & VRAM_MASK_BIT) == 0)
                                    *p = px;
                            }
                        }
                    }
                }
            }
        }
    }
}

void w2c_host_gpu_move_image(uint64_t context, uint32_t rect_offset, uint32_t destination_x, uint32_t destination_y)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const VramRect rect = read_rect(guest_span(guest_memory(host), rect_offset, 8));
    /* MoveImage packs these arguments as GP0 coordinates and dimensions. */
    const uint32_t source = ((uint32_t)rect.y << 16) | (uint32_t)rect.x;
    const uint32_t destination = (destination_y << 16) | destination_x;
    const uint32_t size = ((uint32_t)rect.height << 16) | (uint32_t)rect.width;
    penyu_gpu_copy_vram(host, source, destination, size);
}

static uint16_t clip_coordinate(int coordinate, uint16_t limit)
{
    if (coordinate < 0)
        return 0;
    return coordinate > limit ? limit : (uint16_t)coordinate;
}

static uint8_t texture_window_bits(int value)
{
    return (uint8_t)(((uint32_t)value >> 3) & 0x1fu);
}

void w2c_host_gpu_drawenv(uint64_t context, uint32_t offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const uint8_t *bytes = guest_span(guest_memory(host), offset, 28);
    const VramRect clip = read_rect(bytes);
    const VramRect window = read_rect(bytes + 12);

    PenyuDrawEnv draw = {
        .left = clip_coordinate(clip.x, VRAM_X_MASK),
        .top = clip_coordinate(clip.y, VRAM_Y_MASK),
        .right = clip_coordinate(clip.x + clip.width - 1, VRAM_X_MASK),
        .bottom = clip_coordinate(clip.y + clip.height - 1, VRAM_Y_MASK),
        .offset_x = read_i16_le(bytes + 8),
        .offset_y = read_i16_le(bytes + 10),
        .texture_page = (uint16_t)((read_u16_le(bytes + 20) & 0x09ffu) |
                                   ((bytes[22] != 0) << 9) | ((bytes[23] != 0) << 10)),
    };

    if (window.width != 0 || window.height != 0) {
        draw.texture_mask_x = texture_window_bits(-window.width);
        draw.texture_mask_y = texture_window_bits(-window.height);
        draw.texture_offset_x = texture_window_bits(window.x);
        draw.texture_offset_y = texture_window_bits(window.y);
    }

    if (bytes[24] != 0)
        clear_image(host, clip, bytes[25], bytes[26], bytes[27]);
    host->draw = draw;
}
