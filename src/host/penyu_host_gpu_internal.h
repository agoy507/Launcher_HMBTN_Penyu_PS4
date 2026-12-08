#ifndef PENYU_HOST_GPU_INTERNAL_H
#define PENYU_HOST_GPU_INTERNAL_H

#include "penyu_host_memory.h"

enum {
    VRAM_MASK_BIT = 0x8000,
    VRAM_X_MASK = PENYU_VRAM_WIDTH - 1,
    VRAM_Y_MASK = PENYU_VRAM_BANK_HEIGHT - 1,
};

uint16_t *penyu_gpu_require_vram(PenyuHost *host);
void penyu_gpu_copy_vram(PenyuHost *host, uint32_t source, uint32_t destination, uint32_t size);
void penyu_gpu_fill_base(PenyuHost *host, int x, int y, unsigned width, unsigned height, uint16_t color);

static inline uint16_t penyu_gpu_rgb555(uint32_t rgb)
{
    return (uint16_t)((rgb >> 3 & 0x001f) | (rgb >> 6 & 0x03e0) | (rgb >> 9 & 0x7c00));
}

static inline int penyu_gpu_wide_margin(const PenyuHost *host)
{
    if (!host->wide_vram || host->config.widescreen_margin == 0 ||
        host->config.widescreen_margin > PENYU_WIDE_MARGIN)
        return 0;
    const int margin = (int)host->config.widescreen_margin;
    const size_t wide_width = (size_t)(320 + margin * 2);
    if (host->wide_vram_word_count < wide_width * PENYU_VRAM_BANK_HEIGHT)
        return 0;
    return margin;
}

static inline int penyu_gpu_hd_scale(const PenyuHost *host)
{
    const int s = (int)host->config.hd_scale;
    if (s < 2 || s > PENYU_HD_MAX_SCALE || !host->hd_vram)
        return 1;
    const int margin = penyu_gpu_wide_margin(host);
    const size_t hd_w = (size_t)(320 + margin * 2) * (size_t)s;
    const size_t hd_h = (size_t)PENYU_VRAM_BANK_HEIGHT * (size_t)s;
    if (host->hd_vram_word_count < hd_w * hd_h)
        return 1;
    return s;
}

#endif
