#include "penyu_launcher_video.h"
#include "launcher/hmbtn_scaler.h"

#include <SDL2/SDL.h>
#include <orbis/Pad.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    vout_width = 1280,
    vout_height = 720,
    vout_buffer_count = 3,
    fallback_width = 1920,
    fallback_height = 1080,
    max_output_width = 1920,
    fps_log_interval_us = 5000000,
    fps_hud_interval_us = 500000,
    stick_low_threshold = 64,
    stick_high_threshold = 192,
    wide_frame_grace = 16,
};

typedef enum {
    SCREEN_WIDE_16_9 = 0,
    SCREEN_STRETCH_16_9 = 1,
    SCREEN_NORMAL_4_3 = 2,
    SCREEN_MODE_COUNT = 3,
} ScreenMode;

enum {
    MENU_PAGE_MAIN = 0,
    MENU_PAGE_CHEATS = 1,
    MENU_PAGE_STATES = 2,
    MAIN_IDX_STATES = 0,
    MAIN_IDX_RES = 1,
    MAIN_IDX_TEX = 2,
    MAIN_IDX_FPS = 3,
    MAIN_IDX_VOLUME = 4,
    MAIN_IDX_CHEATS = 5,
    MAIN_IDX_MENU_LANG = 6,
    MAIN_IDX_GAME_LANG = 7,
    MAIN_IDX_AUTO_OTA = 8,
    MAIN_IDX_RESUME = 9,
    MAIN_IDX_QUIT = 10,
    MAIN_ITEM_COUNT = 11,
    CHEAT_ITEM_COUNT = 9,
    STATE_ITEM_COUNT = 4,
    STATE_SLOT_COUNT = 5,
    RES_MODE_COUNT = 3, /* 0=2X HD, 1=3X HD, 2=1X ASLI */
    TEX_MODE_COUNT = 3, /* 0=HALUS TAJAM, 1=BILINEAR, 2=MATI */
};

struct PenyuLauncherVideo {
    PenyuHost *host;
    /* Direct triple-buffered sceVideoOut state (preferred fast path) */
    int32_t vout_handle;
    OrbisKernelEqueue flip_queue;
    off_t vout_phy_addr;
    uint8_t *vout_map_addr;
    size_t vout_mem_size;
    size_t vout_buf_stride_bytes;
    uint32_t *vout_buffers[vout_buffer_count];
    int vout_curr;
    uint8_t vout_clear_mask;
    bool vout_active;
    bool flip_queue_created;
    bool vout_registered;
    /* SDL fallback path */
    SDL_Window *window;
    SDL_Surface *surface;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    int texture_width;
    int texture_height;
    bool video_initialized;
    /* Input & telemetry */
    int32_t pad_handle;
    bool user_service_owned;
    bool pad_owned;
    bool frame_error_logged;
    bool fps_started;
    unsigned int fps_frames;
    uint64_t fps_start_us;
    uint64_t blit_us_accum;
    bool hud_fps_started;
    unsigned int hud_fps_frames;
    uint64_t hud_fps_start_us;
    double live_fps;
    /* Fast blitting buffers (L1-friendly row_buf prevents WC reads) */
    uint32_t *frame_buf;
    uint32_t *scale_buf;
    uint32_t *rgb555_lut;
    uint32_t row_buf[max_output_width];
    uint32_t row_buf_b[max_output_width];
    uint32_t row_buf_mid[max_output_width];
    uint16_t x_lut[max_output_width];
    int x_lut_src_w;
    int x_lut_dst_w;
    int ui_scale;
    SDL_Rect last_dest;
    bool last_dest_valid;
    bool status_frame_active;
    uint8_t r_shift;
    uint8_t g_shift;
    uint8_t b_shift;
    uint32_t a_mask;
    /* Menu & settings state */
    PenyuLauncherMenuCallbacks callbacks;
    uint32_t raw_held;
    bool swallow_until_release;
    bool menu_visible;
    int menu_page;
    int menu_cursor;
    int screen_mode;
    int res_mode;
    int tex_mode;
    bool show_fps;
    int volume_percent;
    bool english;
    bool auto_ota;
    int variant;
    int cheat_feedback_row;
    unsigned int cheat_feedback_frames;
    int state_slot;
    bool state_slot_used[STATE_SLOT_COUNT];
    char toast_text[64];
    bool toast_error;
    unsigned int toast_frames;
};

static FILE *diagnostics(const PenyuLauncherVideo *video) {
    return video->host->diagnostics ? video->host->diagnostics : stderr;
}

static uint32_t pack_rgb(const PenyuLauncherVideo *video, uint8_t r, uint8_t g, uint8_t b) {
    return video->a_mask | ((uint32_t)r << video->r_shift) |
           ((uint32_t)g << video->g_shift) | ((uint32_t)b << video->b_shift);
}

static uint32_t blend_pixel(const PenyuLauncherVideo *video, uint32_t dst,
                            uint8_t sr, uint8_t sg, uint8_t sb, unsigned int alpha) {
    const unsigned int inv = 255u - alpha;
    const uint8_t dr = (uint8_t)((dst >> video->r_shift) & 0xffu);
    const uint8_t dg = (uint8_t)((dst >> video->g_shift) & 0xffu);
    const uint8_t db = (uint8_t)((dst >> video->b_shift) & 0xffu);
    const uint8_t r = (uint8_t)((sr * alpha + dr * inv) / 255u);
    const uint8_t g = (uint8_t)((sg * alpha + dg * inv) / 255u);
    const uint8_t b = (uint8_t)((sb * alpha + db * inv) / 255u);
    return pack_rgb(video, r, g, b);
}

static void init_pixel_format_shifts(PenyuLauncherVideo *video, uint8_t rs, uint8_t gs,
                                     uint8_t bs, uint32_t amask) {
    video->r_shift = rs;
    video->g_shift = gs;
    video->b_shift = bs;
    video->a_mask = amask;
    if (video->rgb555_lut) {
        for (uint32_t i = 0; i < 32768u; ++i) {
            const uint32_t r5 = i & 31u;
            const uint32_t g5 = (i >> 5u) & 31u;
            const uint32_t b5 = (i >> 10u) & 31u;
            const uint8_t r8 = (uint8_t)((r5 << 3u) | (r5 >> 2u));
            const uint8_t g8 = (uint8_t)((g5 << 3u) | (g5 >> 2u));
            const uint8_t b8 = (uint8_t)((b5 << 3u) | (b5 >> 2u));
            video->rgb555_lut[i] = pack_rgb(video, r8, g8, b8);
        }
    }
}

static void apply_screen_mode(PenyuLauncherVideo *video) {
    if (!video || !video->host) {
        return;
    }
    if (video->screen_mode == SCREEN_WIDE_16_9 && video->host->wide_vram &&
        video->host->wide_vram_word_count >= PENYU_WIDE_VRAM_WORDS) {
        video->host->config.widescreen_margin = PENYU_WIDE_MARGIN;
    } else {
        video->host->config.widescreen_margin = 0;
    }
    video->vout_clear_mask = (uint8_t)((1u << vout_buffer_count) - 1u);
    video->last_dest_valid = false;
}

static void apply_filter_mode(PenyuLauncherVideo *video) {
    if (!video) {
        return;
    }
    if (video->res_mode < 0 || video->res_mode >= RES_MODE_COUNT) {
        video->res_mode = 0;
    }
    if (video->tex_mode < 0 || video->tex_mode >= TEX_MODE_COUNT) {
        video->tex_mode = 0;
    }
    if (video->host) {
        const uint8_t prev_scale = video->host->config.hd_scale;
        uint8_t next_scale = 2u;
        if (video->res_mode == 1) {
            next_scale = 3u;
        } else if (video->res_mode == 2) {
            next_scale = 1u;
        }
        uint8_t next_tex = 1u; /* 0=off, 1=sharp-smooth, 2=bilinear */
        if (video->tex_mode == 1) {
            next_tex = 2u;
        } else if (video->tex_mode == 2) {
            next_tex = 0u;
        }
        video->host->config.hd_scale = next_scale;
        video->host->config.tex_filter = next_tex;
        video->host->config.bilinear_3d = (next_tex == 2u);
        video->host->config.disable_dither = (next_scale > 1u || next_tex > 0u);
        if (next_scale > 1u && next_scale != prev_scale) {
            penyu_gpu_sync_hd_from_wide(video->host);
        }
    }
}

static const char *res_mode_label(int mode, bool english) {
    switch (mode) {
    case 0:  return "< 2X HD (480P) >";
    case 1:  return "< 3X HD (720P) >";
    case 2:  return english ? "< 1X NATIVE >" : "< 1X ASLI >";
    default: return "< 2X HD (480P) >";
    }
}

static const char *tex_mode_label(int mode, bool english) {
    switch (mode) {
    case 0:  return english ? "< CHARACTERS >" : "< KARAKTER >";
    case 1:  return english ? "< ALL (3D+2D) >" : "< SEMUA >";
    case 2:  return english ? "< OFF (CRISP) >" : "< MATI (ASLI) >";
    default: return english ? "< CHARACTERS >" : "< KARAKTER >";
    }
}

static void apply_volume(PenyuLauncherVideo *video) {
    if (!video) {
        return;
    }
    if (video->host) {
        video->host->config.music_muted = (video->volume_percent <= 0);
    }
    if (video->callbacks.set_volume) {
        video->callbacks.set_volume(video->callbacks.context, video->volume_percent);
    }
}

static void save_settings(const PenyuLauncherVideo *video) {
    if (!video || !video->callbacks.settings_path || !video->callbacks.settings_path[0]) {
        return;
    }
    FILE *file = fopen(video->callbacks.settings_path, "w");
    if (!file) {
        return;
    }
    fprintf(file, "screen=0\nres=%d\ntex=%d\nfps=%d\nvolume=%d\nlang=%d\nota=%d\n",
            video->res_mode, video->tex_mode,
            video->show_fps ? 1 : 0,
            video->volume_percent, video->english ? 1 : 0,
            video->auto_ota ? 1 : 0);
    if (video->variant == 0 || video->variant == 1) {
        fprintf(file, "variant=%s\n", video->variant == 0 ? "en" : "id");
    }
    fclose(file);
}

static void load_settings(PenyuLauncherVideo *video) {
    if (!video || !video->callbacks.settings_path || !video->callbacks.settings_path[0]) {
        return;
    }
    FILE *file = fopen(video->callbacks.settings_path, "r");
    if (!file) {
        return;
    }
    char line[64];
    while (fgets(line, sizeof line, file)) {
        int val = 0;
        if (sscanf(line, "res=%d", &val) == 1 && val >= 0 && val < RES_MODE_COUNT) {
            video->res_mode = val;
        } else if (sscanf(line, "tex=%d", &val) == 1 && val >= 0 && val < TEX_MODE_COUNT) {
            video->tex_mode = val;
        } else if (sscanf(line, "fps=%d", &val) == 1) {
            video->show_fps = (val != 0);
        } else if (sscanf(line, "volume=%d", &val) == 1 && val >= 0 && val <= 100) {
            video->volume_percent = (val / 20) * 20;
        } else if (sscanf(line, "lang=%d", &val) == 1) {
            video->english = (val != 0);
        } else if (sscanf(line, "ota=%d", &val) == 1) {
            video->auto_ota = (val != 0);
        } else if (strncmp(line, "variant=en", 10) == 0 || strncmp(line, "variant=EN", 10) == 0) {
            video->variant = 0;
        } else if (strncmp(line, "variant=id", 10) == 0 || strncmp(line, "variant=ID", 10) == 0) {
            video->variant = 1;
        } else if (sscanf(line, "variant=%d", &val) == 1 && (val == 0 || val == 1)) {
            video->variant = val;
        }
    }
    fclose(file);
    video->screen_mode = SCREEN_WIDE_16_9;
    apply_screen_mode(video);
    apply_filter_mode(video);
    apply_volume(video);
}

/* Compact 5x7 uppercase/symbol bitmap font (each byte = 5-bit row, MSB = left). */
static const uint8_t *glyph_5x7(char ch) {
    static const uint8_t blank[7] = {0, 0, 0, 0, 0, 0, 0};
    if (ch >= 'a' && ch <= 'z') {
        ch = (char)(ch - 'a' + 'A');
    }
    switch (ch) {
    case 'A': { static const uint8_t g[7] = {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}; return g; }
    case 'B': { static const uint8_t g[7] = {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}; return g; }
    case 'C': { static const uint8_t g[7] = {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}; return g; }
    case 'D': { static const uint8_t g[7] = {0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}; return g; }
    case 'E': { static const uint8_t g[7] = {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}; return g; }
    case 'F': { static const uint8_t g[7] = {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}; return g; }
    case 'G': { static const uint8_t g[7] = {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}; return g; }
    case 'H': { static const uint8_t g[7] = {0x11,0x11,0x11,0x1f,0x11,0x11,0x11}; return g; }
    case 'I': { static const uint8_t g[7] = {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}; return g; }
    case 'J': { static const uint8_t g[7] = {0x07,0x02,0x02,0x02,0x12,0x12,0x0c}; return g; }
    case 'K': { static const uint8_t g[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11}; return g; }
    case 'L': { static const uint8_t g[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1f}; return g; }
    case 'M': { static const uint8_t g[7] = {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}; return g; }
    case 'N': { static const uint8_t g[7] = {0x11,0x19,0x15,0x13,0x11,0x11,0x11}; return g; }
    case 'O': { static const uint8_t g[7] = {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}; return g; }
    case 'P': { static const uint8_t g[7] = {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}; return g; }
    case 'Q': { static const uint8_t g[7] = {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}; return g; }
    case 'R': { static const uint8_t g[7] = {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}; return g; }
    case 'S': { static const uint8_t g[7] = {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}; return g; }
    case 'T': { static const uint8_t g[7] = {0x1f,0x04,0x04,0x04,0x04,0x04,0x04}; return g; }
    case 'U': { static const uint8_t g[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}; return g; }
    case 'V': { static const uint8_t g[7] = {0x11,0x11,0x11,0x11,0x11,0x0a,0x04}; return g; }
    case 'W': { static const uint8_t g[7] = {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}; return g; }
    case 'X': { static const uint8_t g[7] = {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}; return g; }
    case 'Y': { static const uint8_t g[7] = {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}; return g; }
    case 'Z': { static const uint8_t g[7] = {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}; return g; }
    case '0': { static const uint8_t g[7] = {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}; return g; }
    case '1': { static const uint8_t g[7] = {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}; return g; }
    case '2': { static const uint8_t g[7] = {0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}; return g; }
    case '3': { static const uint8_t g[7] = {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}; return g; }
    case '4': { static const uint8_t g[7] = {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}; return g; }
    case '5': { static const uint8_t g[7] = {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}; return g; }
    case '6': { static const uint8_t g[7] = {0x0e,0x10,0x1e,0x11,0x11,0x11,0x0e}; return g; }
    case '7': { static const uint8_t g[7] = {0x1f,0x01,0x02,0x04,0x08,0x08,0x08}; return g; }
    case '8': { static const uint8_t g[7] = {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}; return g; }
    case '9': { static const uint8_t g[7] = {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}; return g; }
    case ':': { static const uint8_t g[7] = {0x00,0x04,0x04,0x00,0x04,0x04,0x00}; return g; }
    case '.': { static const uint8_t g[7] = {0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}; return g; }
    case ',': { static const uint8_t g[7] = {0x00,0x00,0x00,0x00,0x04,0x04,0x08}; return g; }
    case '+': { static const uint8_t g[7] = {0x00,0x04,0x04,0x1f,0x04,0x04,0x00}; return g; }
    case '-': { static const uint8_t g[7] = {0x00,0x00,0x00,0x1f,0x00,0x00,0x00}; return g; }
    case '/': { static const uint8_t g[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10}; return g; }
    case '%': { static const uint8_t g[7] = {0x19,0x19,0x02,0x04,0x08,0x13,0x13}; return g; }
    case '<': { static const uint8_t g[7] = {0x02,0x04,0x08,0x10,0x08,0x04,0x02}; return g; }
    case '>': { static const uint8_t g[7] = {0x08,0x04,0x02,0x01,0x02,0x04,0x08}; return g; }
    case '!': { static const uint8_t g[7] = {0x04,0x04,0x04,0x04,0x04,0x00,0x04}; return g; }
    case '&': { static const uint8_t g[7] = {0x0c,0x12,0x14,0x08,0x15,0x12,0x0d}; return g; }
    case '[': { static const uint8_t g[7] = {0x0e,0x08,0x08,0x08,0x08,0x08,0x0e}; return g; }
    case ']': { static const uint8_t g[7] = {0x0e,0x02,0x02,0x02,0x02,0x02,0x0e}; return g; }
    case '(': { static const uint8_t g[7] = {0x02,0x04,0x08,0x08,0x08,0x04,0x02}; return g; }
    case ')': { static const uint8_t g[7] = {0x08,0x04,0x02,0x02,0x02,0x04,0x08}; return g; }
    case '_': { static const uint8_t g[7] = {0x00,0x00,0x00,0x00,0x00,0x00,0x1f}; return g; }
    case '=': { static const uint8_t g[7] = {0x00,0x00,0x1f,0x00,0x1f,0x00,0x00}; return g; }
    default:  return blank;
    }
}

static void draw_rect_alpha(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh,
                            int x, int y, int w, int h,
                            uint8_t r, uint8_t g, uint8_t b, unsigned int alpha) {
    const int sc = video->ui_scale > 1 ? video->ui_scale : 1;
    const int pbw = bw * sc;
    const int x0 = (x < 0 ? 0 : x) * sc;
    const int y0 = (y < 0 ? 0 : y) * sc;
    const int x1 = ((x + w > bw) ? bw : (x + w)) * sc;
    const int y1 = ((y + h > bh) ? bh : (y + h)) * sc;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    const uint32_t solid = pack_rgb(video, r, g, b);
    for (int row = y0; row < y1; ++row) {
        uint32_t *line = buf + (size_t)row * (size_t)pbw;
        if (alpha >= 255u) {
            for (int col = x0; col < x1; ++col) {
                line[col] = solid;
            }
        } else {
            for (int col = x0; col < x1; ++col) {
                line[col] = blend_pixel(video, line[col], r, g, b, alpha);
            }
        }
    }
}

static void draw_border(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh,
                        int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    draw_rect_alpha(video, buf, bw, bh, x, y, w, 1, r, g, b, 255u);
    draw_rect_alpha(video, buf, bw, bh, x, y + h - 1, w, 1, r, g, b, 255u);
    draw_rect_alpha(video, buf, bw, bh, x, y, 1, h, r, g, b, 255u);
    draw_rect_alpha(video, buf, bw, bh, x + w - 1, y, 1, h, r, g, b, 255u);
}

static void draw_text(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh,
                      int x, int y, const char *text, uint8_t r, uint8_t g, uint8_t b) {
    const int sc = video->ui_scale > 1 ? video->ui_scale : 1;
    const int pbw = bw * sc;
    const uint32_t fg = pack_rgb(video, r, g, b);
    const uint32_t shadow = pack_rgb(video, 10, 12, 16);
    int cx = x;
    for (const char *p = text; *p; ++p, cx += 6) {
        const uint8_t *rows = glyph_5x7(*p);
        for (int gy = 0; gy < 7; ++gy) {
            const int py = y + gy;
            if (py < 0 || py >= bh) {
                continue;
            }
            const uint8_t bits = rows[gy];
            for (int gx = 0; gx < 5; ++gx) {
                if ((bits & (0x10u >> gx)) == 0) {
                    continue;
                }
                const int px = cx + gx;
                if (px + 1 >= 0 && px + 1 < bw && py + 1 < bh) {
                    for (int sy = 0; sy < sc; ++sy) {
                        uint32_t *sl = buf + (size_t)((py + 1) * sc + sy) * (size_t)pbw + (size_t)((px + 1) * sc);
                        for (int sx = 0; sx < sc; ++sx) sl[sx] = shadow;
                    }
                }
                if (px >= 0 && px < bw) {
                    for (int sy = 0; sy < sc; ++sy) {
                        uint32_t *fl = buf + (size_t)(py * sc + sy) * (size_t)pbw + (size_t)(px * sc);
                        for (int sx = 0; sx < sc; ++sx) fl[sx] = fg;
                    }
                }
            }
        }
    }
}

static void draw_text_right(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh,
                            int right_x, int y, const char *text, uint8_t r, uint8_t g, uint8_t b) {
    const int width = (int)strlen(text) * 6;
    draw_text(video, buf, bw, bh, right_x - width, y, text, r, g, b);
}

static void draw_fps_hud(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh) {
    if (!video->show_fps) {
        return;
    }
    char label[24];
    snprintf(label, sizeof label, "FPS: %.1f", video->live_fps);
    const int pad_w = (int)strlen(label) * 6 + 8;
    draw_rect_alpha(video, buf, bw, bh, 6, 6, pad_w, 13, 12, 16, 22, 200u);
    draw_border(video, buf, bw, bh, 6, 6, pad_w, 13, 90, 210, 110);
    draw_text(video, buf, bw, bh, 10, 9, label, 130, 255, 140);
}

static void draw_toast_hud(PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh) {
    if (video->toast_frames == 0u || !video->toast_text[0]) {
        return;
    }
    --video->toast_frames;
    const int pad_w = (int)strlen(video->toast_text) * 6 + 10;
    const int tx = bw - pad_w - 6;
    const int ty = 6;
    draw_rect_alpha(video, buf, bw, bh, tx, ty, pad_w, 13, 14, 18, 26, 215u);
    if (video->toast_error) {
        draw_border(video, buf, bw, bh, tx, ty, pad_w, 13, 235, 110, 95);
        draw_text(video, buf, bw, bh, tx + 5, ty + 3, video->toast_text, 255, 160, 140);
    } else {
        draw_border(video, buf, bw, bh, tx, ty, pad_w, 13, 95, 220, 130);
        draw_text(video, buf, bw, bh, tx + 5, ty + 3, video->toast_text, 150, 255, 170);
    }
}

static void refresh_state_slots(PenyuLauncherVideo *video) {
    for (int i = 0; i < STATE_SLOT_COUNT; ++i) {
        video->state_slot_used[i] = video->callbacks.state_slot_exists
            ? video->callbacks.state_slot_exists(video->callbacks.context, i + 1)
            : false;
    }
}

static void draw_menu_overlay(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh) {
    if (!video->menu_visible) {
        return;
    }
    const bool en = video->english;
    const int item_count = (video->menu_page == MENU_PAGE_MAIN)
        ? MAIN_ITEM_COUNT
        : ((video->menu_page == MENU_PAGE_CHEATS) ? CHEAT_ITEM_COUNT : STATE_ITEM_COUNT);
    const int box_w = bw >= 320 ? 292 : (bw - 16);
    const int row_h = (video->menu_page == MENU_PAGE_MAIN) ? 14 : 15;
    const int header_h = 20;
    const int footer_h = 16;
    const int extra_h = (video->menu_page == MENU_PAGE_STATES) ? 16 : 0;
    const int box_h = header_h + item_count * row_h + extra_h + footer_h + 10;
    const int bx = (bw - box_w) / 2;
    const int by = (bh - box_h) / 2;

    draw_rect_alpha(video, buf, bw, bh, 0, 0, bw, bh, 0, 0, 0, 96u);
    draw_rect_alpha(video, buf, bw, bh, bx, by, box_w, box_h, 16, 22, 34, 232u);
    draw_border(video, buf, bw, bh, bx, by, box_w, box_h, 230, 190, 90);
    draw_rect_alpha(video, buf, bw, bh, bx + 1, by + 1, box_w - 2, header_h - 2, 34, 52, 78, 240u);

    const char *title = (video->menu_page == MENU_PAGE_MAIN)
        ? (en ? "HMBTN MENU - PS4" : "MENU HMBTN - PS4")
        : ((video->menu_page == MENU_PAGE_CHEATS)
            ? (en ? "HMBTN CHEATS" : "MENU CHEAT HMBTN")
            : (en ? "SAVE / LOAD STATE" : "SIMPAN / MUAT STATE"));
    draw_text(video, buf, bw, bh, bx + 10, by + 7, title, 255, 225, 120);

    const int list_y = by + header_h + 4;
    if (video->menu_page == MENU_PAGE_MAIN) {
        char vol_val[24];
        if (video->volume_percent <= 0) {
            snprintf(vol_val, sizeof vol_val, en ? "< MUTED >" : "< SENYAP >");
        } else {
            snprintf(vol_val, sizeof vol_val, "< %d%% >", video->volume_percent);
        }
        const bool game_en = (video->variant == 0);
        const char *labels[MAIN_ITEM_COUNT] = {
            en ? "SAVE / LOAD STATE" : "SIMPAN / MUAT STATE",
            en ? "3D RESOLUTION" : "RESOLUSI 3D",
            en ? "SMOOTH TEXTURE" : "HALUS TEKSTUR",
            en ? "SHOW FPS" : "TAMPILKAN FPS",
            "VOLUME",
            en ? "CHEATS" : "CHEAT",
            en ? "MENU LANGUAGE" : "BAHASA MENU",
            en ? "GAME LANGUAGE" : "BAHASA GAME",
            en ? "AUTO UPDATE" : "AUTO-CEK UPDATE",
            en ? "RESUME GAME" : "LANJUTKAN GAME",
            en ? "QUIT GAME" : "KELUAR GAME",
        };
        const char *values[MAIN_ITEM_COUNT] = {
            ">",
            res_mode_label(video->res_mode, en),
            tex_mode_label(video->tex_mode, en),
            video->show_fps ? (en ? "< ON >" : "< NYALA >") : (en ? "< OFF >" : "< MATI >"),
            vol_val,
            ">",
            en ? "< ENGLISH >" : "< INDONESIA >",
            game_en ? "< ENGLISH >" : "< INDONESIA >",
            video->auto_ota ? (en ? "< ON >" : "< NYALA >") : (en ? "< OFF >" : "< MATI >"),
            "",
            "",
        };
        for (int i = 0; i < MAIN_ITEM_COUNT; ++i) {
            const int ry = list_y + i * row_h;
            const bool sel = (i == video->menu_cursor);
            if (sel) {
                draw_rect_alpha(video, buf, bw, bh, bx + 6, ry - 1, box_w - 12, row_h - 1,
                                60, 108, 168, 220u);
            }
            draw_text(video, buf, bw, bh, bx + 12, ry + 3, labels[i],
                      sel ? 255 : 220, sel ? 245 : 225, sel ? 160 : 235);
            if (values[i][0]) {
                draw_text_right(video, buf, bw, bh, bx + box_w - 12, ry + 3, values[i],
                                sel ? 140 : 170, sel ? 255 : 210, sel ? 170 : 240);
            }
        }
    } else if (video->menu_page == MENU_PAGE_STATES) {
        const int slot = (video->state_slot >= 1 && video->state_slot <= STATE_SLOT_COUNT)
                             ? video->state_slot : 1;
        const bool used = video->state_slot_used[slot - 1];
        char slot_val[32];
        snprintf(slot_val, sizeof slot_val, "< SLOT %d > %s", slot,
                 used ? (en ? "[USED]" : "[ADA]") : (en ? "[EMPTY]" : "[KOSONG]"));
        const char *labels[STATE_ITEM_COUNT] = {
            "SLOT",
            en ? "SAVE STATE" : "SIMPAN STATE",
            en ? "LOAD STATE" : "MUAT STATE",
            en ? "BACK" : "KEMBALI",
        };
        const char *values[STATE_ITEM_COUNT] = {
            slot_val,
            "[X]",
            used ? "[X]" : (en ? "[EMPTY]" : "[KOSONG]"),
            "",
        };
        for (int i = 0; i < STATE_ITEM_COUNT; ++i) {
            const int ry = list_y + i * row_h;
            const bool sel = (i == video->menu_cursor);
            if (sel) {
                draw_rect_alpha(video, buf, bw, bh, bx + 6, ry - 1, box_w - 12, row_h - 1,
                                60, 108, 168, 220u);
            }
            draw_text(video, buf, bw, bh, bx + 12, ry + 3, labels[i],
                      sel ? 255 : 220, sel ? 245 : 225, sel ? 160 : 235);
            if (values[i][0]) {
                const bool dim = (i == 2 && !used);
                draw_text_right(video, buf, bw, bh, bx + box_w - 12, ry + 3, values[i],
                                dim ? 150 : (sel ? 140 : 170),
                                dim ? 155 : (sel ? 255 : 210),
                                dim ? 165 : (sel ? 170 : 240));
            }
        }
        char summary[48];
        snprintf(summary, sizeof summary, "SLOTS: 1:%s 2:%s 3:%s 4:%s 5:%s",
                 video->state_slot_used[0] ? "OK" : "--",
                 video->state_slot_used[1] ? "OK" : "--",
                 video->state_slot_used[2] ? "OK" : "--",
                 video->state_slot_used[3] ? "OK" : "--",
                 video->state_slot_used[4] ? "OK" : "--");
        draw_text(video, buf, bw, bh, bx + 12, list_y + STATE_ITEM_COUNT * row_h + 4,
                  summary, 185, 220, 195);
    } else {
        const uint32_t enabled = video->host->config.enabled_cheats;
        const char *labels[CHEAT_ITEM_COUNT] = {
            en ? "NO TIREDNESS" : "STAMINA ANTI LELAH",
            en ? "MAX TOOL EXP (100%)" : "EXP ALAT PENUH (100%)",
            "+50.000 G",
            en ? "+100 LUMBER" : "+100 KAYU",
            en ? "MAX BACHELORETTE HEARTS" : "HATI BACHELORETTE PENUH",
            en ? "+100 ANIMAL FEED" : "+100 PAKAN TERNAK",
            en ? "MAX SPRITE HEARTS" : "HATI KURCACI PENUH",
            en ? "MAX ANIMAL HEARTS" : "HATI HEWAN PENUH",
            en ? "BACK" : "KEMBALI",
        };
        for (int i = 0; i < CHEAT_ITEM_COUNT; ++i) {
            const int ry = list_y + i * row_h;
            const bool sel = (i == video->menu_cursor);
            if (sel) {
                draw_rect_alpha(video, buf, bw, bh, bx + 6, ry - 1, box_w - 12, row_h - 1,
                                60, 108, 168, 220u);
            }
            draw_text(video, buf, bw, bh, bx + 12, ry + 3, labels[i],
                      sel ? 255 : 220, sel ? 245 : 225, sel ? 160 : 235);
            if (i == 0 || i == 1) {
                const bool on = (enabled & (1u << i)) != 0u;
                const char *tag = on ? (en ? "[ON]" : "[NYALA]") : (en ? "[OFF]" : "[MATI]");
                draw_text_right(video, buf, bw, bh, bx + box_w - 12, ry + 3, tag,
                                on ? 120 : 170, on ? 255 : 170, on ? 130 : 185);
            } else if (i < 8) {
                const bool flashed = video->cheat_feedback_frames > 0 && video->cheat_feedback_row == i;
                const char *tag = flashed ? "[OK!]" : (en ? "[APPLY]" : "[PAKAI]");
                draw_text_right(video, buf, bw, bh, bx + box_w - 12, ry + 3, tag,
                                flashed ? 120 : 240, flashed ? 255 : 205, flashed ? 130 : 110);
            }
        }
    }

    const char *footer = en
        ? "DPAD:MOVE  X:OK  O:BACK  L3+R3:CLOSE"
        : "DPAD:PILIH X:OK  O:KEMBALI L3+R3:TUTUP";
    draw_text(video, buf, bw, bh, bx + 10, by + box_h - 12, footer, 175, 190, 210);
}

static void menu_step_main(PenyuLauncherVideo *video, uint32_t pressed) {
    const int delta = (pressed & PORT_BASE_BUTTON_RIGHT) ? 1
                    : ((pressed & PORT_BASE_BUTTON_LEFT) ? -1 : 0);
    const bool ok = (pressed & PORT_BASE_BUTTON_CROSS) != 0u;

    if ((pressed & PORT_BASE_BUTTON_UP) != 0u) {
        video->menu_cursor = (video->menu_cursor + MAIN_ITEM_COUNT - 1) % MAIN_ITEM_COUNT;
        return;
    }
    if ((pressed & PORT_BASE_BUTTON_DOWN) != 0u) {
        video->menu_cursor = (video->menu_cursor + 1) % MAIN_ITEM_COUNT;
        return;
    }
    if ((pressed & PORT_BASE_BUTTON_CIRCLE) != 0u) {
        video->menu_visible = false;
        video->swallow_until_release = true;
        return;
    }
    if (delta == 0 && !ok) {
        return;
    }

    switch (video->menu_cursor) {
    case MAIN_IDX_STATES:
        if (ok || delta > 0) {
            refresh_state_slots(video);
            video->menu_page = MENU_PAGE_STATES;
            video->menu_cursor = 0;
        }
        break;
    case MAIN_IDX_RES: {
        const int step = delta < 0 ? -1 : 1;
        video->res_mode = (video->res_mode + RES_MODE_COUNT + step) % RES_MODE_COUNT;
        apply_filter_mode(video);
        save_settings(video);
        break;
    }
    case MAIN_IDX_TEX: {
        const int step = delta < 0 ? -1 : 1;
        video->tex_mode = (video->tex_mode + TEX_MODE_COUNT + step) % TEX_MODE_COUNT;
        apply_filter_mode(video);
        save_settings(video);
        break;
    }
    case MAIN_IDX_FPS:
        video->show_fps = !video->show_fps;
        save_settings(video);
        break;
    case MAIN_IDX_VOLUME:
        if (delta < 0) {
            video->volume_percent = video->volume_percent <= 0 ? 100 : video->volume_percent - 20;
        } else {
            video->volume_percent = video->volume_percent >= 100 ? 0 : video->volume_percent + 20;
        }
        apply_volume(video);
        save_settings(video);
        break;
    case MAIN_IDX_CHEATS:
        if (ok || delta > 0) {
            video->menu_page = MENU_PAGE_CHEATS;
            video->menu_cursor = 0;
        }
        break;
    case MAIN_IDX_MENU_LANG:
        video->english = !video->english;
        save_settings(video);
        break;
    case MAIN_IDX_GAME_LANG:
        video->variant = (video->variant == 0) ? 1 : 0;
        save_settings(video);
        penyu_launcher_video_show_toast(
            video,
            video->english ? "RESTART FOR NEW GAME LANGUAGE" : "BUKA ULANG UNTUK BAHASA BARU",
            false);
        break;
    case MAIN_IDX_AUTO_OTA:
        video->auto_ota = !video->auto_ota;
        save_settings(video);
        break;
    case MAIN_IDX_RESUME:
        if (ok) {
            video->menu_visible = false;
            video->swallow_until_release = true;
        }
        break;
    case MAIN_IDX_QUIT:
        if (ok) {
            save_settings(video);
            if (video->callbacks.request_quit) {
                video->callbacks.request_quit(video->callbacks.context);
            }
            sceSystemServiceLoadExec("exit", NULL);
            _Exit(0);
        }
        break;
    default:
        break;
    }
}

static void menu_step_states(PenyuLauncherVideo *video, uint32_t pressed) {
    const int delta = (pressed & PORT_BASE_BUTTON_RIGHT) ? 1
                    : ((pressed & PORT_BASE_BUTTON_LEFT) ? -1 : 0);
    const bool ok = (pressed & PORT_BASE_BUTTON_CROSS) != 0u;

    if ((pressed & PORT_BASE_BUTTON_UP) != 0u) {
        video->menu_cursor = (video->menu_cursor + STATE_ITEM_COUNT - 1) % STATE_ITEM_COUNT;
        return;
    }
    if ((pressed & PORT_BASE_BUTTON_DOWN) != 0u) {
        video->menu_cursor = (video->menu_cursor + 1) % STATE_ITEM_COUNT;
        return;
    }
    if ((pressed & PORT_BASE_BUTTON_CIRCLE) != 0u) {
        video->menu_page = MENU_PAGE_MAIN;
        video->menu_cursor = 0;
        return;
    }
    if (delta == 0 && !ok) {
        return;
    }
    if (video->state_slot < 1 || video->state_slot > STATE_SLOT_COUNT) {
        video->state_slot = 1;
    }
    switch (video->menu_cursor) {
    case 0: {
        const int step = delta != 0 ? delta : 1;
        video->state_slot = ((video->state_slot - 1 + STATE_SLOT_COUNT + step) % STATE_SLOT_COUNT) + 1;
        break;
    }
    case 1:
        if (ok && video->callbacks.request_state_save) {
            video->callbacks.request_state_save(video->callbacks.context, video->state_slot);
            video->menu_visible = false;
            video->swallow_until_release = true;
        }
        break;
    case 2:
        if (ok) {
            if (!video->state_slot_used[video->state_slot - 1]) {
                char msg[48];
                snprintf(msg, sizeof msg, video->english ? "SLOT %d IS EMPTY" : "SLOT %d KOSONG",
                         video->state_slot);
                penyu_launcher_video_show_toast(video, msg, true);
            } else if (video->callbacks.request_state_load) {
                video->callbacks.request_state_load(video->callbacks.context, video->state_slot);
                video->menu_visible = false;
                video->swallow_until_release = true;
            }
        }
        break;
    case 3:
        if (ok) {
            video->menu_page = MENU_PAGE_MAIN;
            video->menu_cursor = 0;
        }
        break;
    default:
        break;
    }
}

static void menu_step_cheats(PenyuLauncherVideo *video, uint32_t pressed) {
    static const uint32_t cheat_bits[8] = {
        0x0001u, 0x0002u, 0x0100u, 0x0200u,
        0x0400u, 0x0800u, 0x1000u, 0x2000u,
    };

    if ((pressed & PORT_BASE_BUTTON_UP) != 0u) {
        video->menu_cursor = (video->menu_cursor + CHEAT_ITEM_COUNT - 1) % CHEAT_ITEM_COUNT;
        return;
    }
    if ((pressed & PORT_BASE_BUTTON_DOWN) != 0u) {
        video->menu_cursor = (video->menu_cursor + 1) % CHEAT_ITEM_COUNT;
        return;
    }
    if ((pressed & PORT_BASE_BUTTON_CIRCLE) != 0u) {
        video->menu_page = MENU_PAGE_MAIN;
        video->menu_cursor = MAIN_IDX_CHEATS;
        return;
    }
    const bool activate = (pressed & (PORT_BASE_BUTTON_CROSS | PORT_BASE_BUTTON_LEFT |
                                      PORT_BASE_BUTTON_RIGHT)) != 0u;
    if (!activate) {
        return;
    }
    if (video->menu_cursor == 8) {
        video->menu_page = MENU_PAGE_MAIN;
        video->menu_cursor = MAIN_IDX_CHEATS;
        return;
    }
    if (video->menu_cursor == 0 || video->menu_cursor == 1) {
        video->host->config.enabled_cheats ^= cheat_bits[video->menu_cursor];
    } else if (video->menu_cursor >= 2 && video->menu_cursor < 8 &&
               (pressed & PORT_BASE_BUTTON_CROSS) != 0u) {
        video->host->config.pending_cheats |= cheat_bits[video->menu_cursor];
        video->cheat_feedback_row = video->menu_cursor;
        video->cheat_feedback_frames = 90;
    }
}

static void open_pad(PenyuLauncherVideo *video) {
    video->user_service_owned = sceUserServiceInitialize(NULL) == 0;

    int32_t user_id;
    if (sceUserServiceGetInitialUser(&user_id) < 0) {
        fprintf(diagnostics(video), "Penyu could not obtain the PS4 pad user\n");
        return;
    }

    scePadInit();
    video->pad_handle = scePadOpen(user_id, 0, 0, NULL);
    video->pad_owned = video->pad_handle >= 0;
    if (!video->pad_owned) {
        video->pad_handle = scePadGetHandle(user_id, 0, 0);
    }
    if (video->pad_handle < 0) {
        fprintf(diagnostics(video), "Penyu could not open the PS4 pad (0x%08x)\n",
                (unsigned int)video->pad_handle);
    }
}

static uint32_t map_pad_state(const OrbisPadData *pad) {
    static const struct {
        uint32_t ps4;
        uint32_t port;
    } mapping[] = {
        {ORBIS_PAD_BUTTON_UP, PORT_BASE_BUTTON_UP},
        {ORBIS_PAD_BUTTON_DOWN, PORT_BASE_BUTTON_DOWN},
        {ORBIS_PAD_BUTTON_LEFT, PORT_BASE_BUTTON_LEFT},
        {ORBIS_PAD_BUTTON_RIGHT, PORT_BASE_BUTTON_RIGHT},
        {ORBIS_PAD_BUTTON_CROSS, PORT_BASE_BUTTON_CROSS},
        {ORBIS_PAD_BUTTON_CIRCLE, PORT_BASE_BUTTON_CIRCLE},
        {ORBIS_PAD_BUTTON_SQUARE, PORT_BASE_BUTTON_SQUARE},
        {ORBIS_PAD_BUTTON_TRIANGLE, PORT_BASE_BUTTON_TRIANGLE},
        {ORBIS_PAD_BUTTON_L1, PORT_BASE_BUTTON_L1},
        {ORBIS_PAD_BUTTON_R1, PORT_BASE_BUTTON_R1},
        {ORBIS_PAD_BUTTON_L2, PORT_BASE_BUTTON_L2},
        {ORBIS_PAD_BUTTON_R2, PORT_BASE_BUTTON_R2},
        {ORBIS_PAD_BUTTON_L3, PORT_BASE_BUTTON_L3},
        {ORBIS_PAD_BUTTON_R3, PORT_BASE_BUTTON_R3},
        {ORBIS_PAD_BUTTON_OPTIONS, PORT_BASE_BUTTON_OPTIONS},
        {ORBIS_PAD_BUTTON_TOUCH_PAD, PORT_BASE_BUTTON_TOUCH_PAD},
    };
    uint32_t held = 0;
    for (size_t i = 0; i < sizeof(mapping) / sizeof(mapping[0]); ++i) {
        if ((pad->buttons & mapping[i].ps4) != 0u) {
            held |= mapping[i].port;
        }
    }
    if (pad->leftStick.x < stick_low_threshold) {
        held |= PORT_BASE_BUTTON_LEFT;
    } else if (pad->leftStick.x > stick_high_threshold) {
        held |= PORT_BASE_BUTTON_RIGHT;
    }
    if (pad->leftStick.y < stick_low_threshold) {
        held |= PORT_BASE_BUTTON_UP;
    } else if (pad->leftStick.y > stick_high_threshold) {
        held |= PORT_BASE_BUTTON_DOWN;
    }
    return held;
}

static bool menu_chord_triggered(uint32_t held, uint32_t pressed) {
    const uint32_t primary = PORT_BASE_BUTTON_L3 | PORT_BASE_BUTTON_R3;
    const uint32_t secondary = PORT_BASE_BUTTON_L1 | PORT_BASE_BUTTON_R1 | PORT_BASE_BUTTON_TOUCH_PAD;
    if ((held & primary) == primary && (pressed & primary) != 0u) {
        return true;
    }
    if ((held & secondary) == secondary && (pressed & secondary) != 0u) {
        return true;
    }
    return false;
}

static void poll_input(void *context) {
    PenyuLauncherVideo *video = context;
    if (video->video_initialized) {
        SDL_PumpEvents();
    }
    OrbisPadData pad = {0};
    uint32_t held = 0;
    if (video->pad_handle >= 0 && scePadReadState(video->pad_handle, &pad) >= 0 && pad.connected) {
        held = map_pad_state(&pad);
    }

    const uint32_t previous_raw = video->raw_held;
    const uint32_t pressed_raw = held & ~previous_raw;
    video->raw_held = held;

    if (video->cheat_feedback_frames > 0) {
        --video->cheat_feedback_frames;
    }

    if (menu_chord_triggered(held, pressed_raw)) {
        video->menu_visible = !video->menu_visible;
        if (video->menu_visible) {
            video->menu_page = MENU_PAGE_MAIN;
            video->menu_cursor = 0;
        } else {
            video->swallow_until_release = true;
        }
        video->host->input = (PortBaseInputState){0};
        return;
    }

    if (video->menu_visible) {
        if (video->menu_page == MENU_PAGE_MAIN) {
            menu_step_main(video, pressed_raw);
        } else if (video->menu_page == MENU_PAGE_STATES) {
            menu_step_states(video, pressed_raw);
        } else {
            menu_step_cheats(video, pressed_raw);
        }
        video->host->input = (PortBaseInputState){0};
        return;
    }

    if (video->swallow_until_release) {
        if (held == 0u) {
            video->swallow_until_release = false;
        }
        video->host->input = (PortBaseInputState){0};
        return;
    }

    const uint32_t previous_game = video->host->input.held;
    video->host->input = (PortBaseInputState){
        .held = held,
        .pressed = held & ~previous_game,
        .released = previous_game & ~held,
    };
}

static SDL_Rect fit_rectangle(SDL_Rect bounds, int width, int height) {
    int fitted_width = bounds.w;
    int fitted_height = bounds.h;
    if ((int64_t)bounds.w * height <= (int64_t)bounds.h * width) {
        fitted_height = (int)((int64_t)bounds.w * height / width);
    } else {
        fitted_width = (int)((int64_t)bounds.h * width / height);
    }
    return (SDL_Rect){
        bounds.x + (bounds.w - fitted_width) / 2,
        bounds.y + (bounds.h - fitted_height) / 2,
        fitted_width,
        fitted_height,
    };
}

static void convert_row_standard(const PenyuLauncherVideo *video, const uint16_t *row,
                                 uint32_t *out, PenyuDisplayEnv display) {
    if (!display.rgb24) {
        const uint32_t *lut = video->rgb555_lut;
        for (int x = 0; x < display.width; ++x) {
            const uint16_t px = row[(unsigned int)(display.x + x) % PENYU_VRAM_WIDTH];
            out[x] = lut[px & 0x7fffu];
        }
        return;
    }

    const uint8_t *bytes = (const uint8_t *)row;
    const unsigned int row_bytes = PENYU_VRAM_WIDTH * sizeof(*row);
    for (int x = 0; x < display.width; ++x) {
        const unsigned int offset = (unsigned int)(display.x * 2 + x * 3);
        const uint8_t red = bytes[offset % row_bytes];
        const uint8_t green = bytes[(offset + 1u) % row_bytes];
        const uint8_t blue = bytes[(offset + 2u) % row_bytes];
        out[x] = pack_rgb(video, red, green, blue);
    }
}

static bool wide_frame_active(const PenyuLauncherVideo *video, PenyuDisplayEnv display) {
    if (video->screen_mode != SCREEN_WIDE_16_9 || display.rgb24 ||
        display.x != 0 || display.width != 320 || !video->host->wide_vram ||
        video->host->config.widescreen_margin != PENYU_WIDE_MARGIN ||
        video->host->wide_vram_word_count < PENYU_WIDE_VRAM_WORDS) {
        return false;
    }
    const uint32_t world = video->host->config.world_frame;
    const uint32_t frame = video->host->video.frame_no;
    return world != 0u && frame >= world && (frame - world) <= wide_frame_grace;
}

typedef struct {
    const uint16_t *hd_vram;
    const uint32_t *lut;
    uint32_t *frame_buf;
    int hd_stride;
    int x_off;
    int w;
    int base_y;
    unsigned int bank_h;
} HdConvertJob;

static void convert_hd_vram_rows(void *ctx_ptr, int y_begin, int y_end) {
    const HdConvertJob *j = (const HdConvertJob *)ctx_ptr;
    const uint32_t *lut = j->lut;
    for (int hy = y_begin; hy < y_end; ++hy) {
        const unsigned int sy = (unsigned int)(j->base_y + hy) % j->bank_h;
        const uint16_t *src = j->hd_vram + (size_t)sy * (size_t)j->hd_stride + j->x_off;
        uint32_t *dst = j->frame_buf + (size_t)hy * (size_t)j->w;
        for (int hx = 0; hx < j->w; ++hx) {
            dst[hx] = lut[src[hx] & 0x7fffu];
        }
    }
}

static void build_frame_buffer(PenyuLauncherVideo *video, PenyuDisplayEnv display,
                               bool has_frame, int *out_w, int *out_h) {
    if (!has_frame) {
        const int w = 320;
        const int h = 240;
        memset(video->frame_buf, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
        *out_w = w;
        *out_h = h;
        return;
    }

    const uint32_t *lut = video->rgb555_lut;
    const bool wide = wide_frame_active(video, display);
    const int hd_s = (video->host->hd_vram && !display.rgb24 &&
                      video->host->config.hd_scale >= 2u &&
                      video->host->config.hd_scale <= PENYU_HD_MAX_SCALE &&
                      display.x == 0 && display.width == 320 && display.height <= 240)
                         ? (int)video->host->config.hd_scale
                         : 1;

    if (hd_s > 1) {
        const int margin = (int)video->host->config.widescreen_margin;
        const int hd_stride = (320 + margin * 2) * hd_s;
        const int x_off = wide ? 0 : (margin * hd_s);
        const int w = wide ? hd_stride : (320 * hd_s);
        const int h = display.height * hd_s;
        if (w <= vout_width && h <= vout_height) {
            HdConvertJob job = {
                .hd_vram = video->host->hd_vram,
                .lut = lut,
                .frame_buf = video->frame_buf,
                .hd_stride = hd_stride,
                .x_off = x_off,
                .w = w,
                .base_y = display.y * hd_s,
                .bank_h = (unsigned int)(PENYU_VRAM_BANK_HEIGHT * hd_s),
            };
            penyu_gpu_parallel_for_rows(h, 1, convert_hd_vram_rows, &job);
            *out_w = w;
            *out_h = h;
            return;
        }
    }

    if (wide) {
        const int w = PENYU_WIDE_WIDTH;
        const int h = display.height;
        for (int y = 0; y < h; ++y) {
            const unsigned int sy = (unsigned int)(display.y + y) % PENYU_VRAM_BANK_HEIGHT;
            const uint16_t *src = video->host->wide_vram + (size_t)sy * (size_t)w;
            uint32_t *dst = video->frame_buf + (size_t)y * (size_t)w;
            for (int x = 0; x < w; ++x) {
                dst[x] = lut[src[x] & 0x7fffu];
            }
        }
        *out_w = w;
        *out_h = h;
        return;
    }

    const int w = display.width;
    const int h = display.height;
    for (int y = 0; y < h; ++y) {
        const unsigned int sy = (unsigned int)(display.y + y) % PENYU_VRAM_BANK_HEIGHT;
        const uint16_t *src = video->host->vram + (size_t)sy * PENYU_VRAM_WIDTH;
        uint32_t *dst = video->frame_buf + (size_t)y * (size_t)w;
        convert_row_standard(video, src, dst, display);
    }
    *out_w = w;
    *out_h = h;
}

static SDL_Rect choose_dest_rect(const PenyuLauncherVideo *video, int out_w, int out_h,
                                 int src_w, int src_h) {
    const SDL_Rect full = {0, 0, out_w, out_h};
    if (video->status_frame_active) {
        return full;
    }
    if (video->screen_mode == SCREEN_NORMAL_4_3) {
        return fit_rectangle(full, 4, 3);
    }
    /* Keep true 16:9 widescreen frames (426x240 / 852x480 / 1278x720) full-screen,
       and preserve 4:3 aspect ratio (centered pillarbox, zero stretch) on 2D/4:3 screens
       such as Map Mineral Town, title screen, menus, and FMVs. */
    if (src_w > 0 && src_h > 0 && (int64_t)src_w * 9 < (int64_t)src_h * 15) {
        return fit_rectangle(full, 4, 3);
    }
    return full;
}

static void update_x_lut(PenyuLauncherVideo *video, int src_w, int dst_w) {
    if (video->x_lut_src_w == src_w && video->x_lut_dst_w == dst_w) {
        return;
    }
    for (int dx = 0; dx < dst_w; ++dx) {
        video->x_lut[dx] = (uint16_t)(((int64_t)dx * src_w) / dst_w);
    }
    video->x_lut_src_w = src_w;
    video->x_lut_dst_w = dst_w;
}

static inline uint32_t lerp_row_px(uint32_t c0, uint32_t c1, uint32_t w, uint32_t a_mask) {
    const uint32_t inv = 256u - w;
    const uint32_t rb = (((c0 & 0x00ff00ffu) * inv + (c1 & 0x00ff00ffu) * w + 0x00800080u) >> 8u) & 0x00ff00ffu;
    const uint32_t g  = (((c0 & 0x0000ff00u) * inv + (c1 & 0x0000ff00u) * w + 0x00008000u) >> 8u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static void stretch_row_h_bilinear(const uint32_t *src_row, int src_w,
                                   uint32_t *dst_row, int dst_w, uint32_t a_mask) {
    const int64_t step_x = ((int64_t)src_w << 16) / (int64_t)dst_w;
    int64_t sx_fp = (step_x >> 1) - 32768;
    const int max_x = src_w - 1;
    for (int dx = 0; dx < dst_w; ++dx, sx_fp += step_x) {
        const int64_t cfp = sx_fp < 0 ? 0 : sx_fp;
        int sx0 = (int)(cfp >> 16);
        int sx1 = sx0 + 1;
        uint32_t wx = (uint32_t)((cfp >> 8) & 0xff);
        if (sx0 >= max_x) {
            sx0 = max_x;
            sx1 = max_x;
            wx = 0u;
        } else if (sx1 > max_x) {
            sx1 = max_x;
        }
        dst_row[dx] = lerp_row_px(src_row[sx0], src_row[sx1], wx, a_mask);
    }
}

static inline uint32_t avg50_px(uint32_t a, uint32_t b, uint32_t a_mask) {
    return a_mask | ((((a & 0x00fefefeu) + (b & 0x00fefefeu)) >> 1u) + ((a & b) & 0x00010101u));
}

/* Crisp 1.5x horizontal scale: maps every 2 source pixels [a, b] -> 3 output pixels [a, avg(a,b), b].
   Zero vaseline blur (2/3 pixels are 100% pure sharp) and zero uneven nearest wobble! */
static void crisp_1_5x_hrow(const uint32_t *src, int src_w, uint32_t *dst, int dst_w, uint32_t a_mask) {
    if (src_w == 852 && dst_w == 1280) {
        dst[0] = src[0];
        uint32_t *out = dst + 1;
        for (int sx = 0; sx < 852; sx += 2) {
            const uint32_t a = src[sx];
            const uint32_t b = src[sx + 1];
            out[0] = a;
            out[1] = avg50_px(a, b, a_mask);
            out[2] = b;
            out += 3;
        }
        dst[1279] = src[851];
        return;
    }
    if (src_w == 640 && dst_w == 960) {
        uint32_t *out = dst;
        for (int sx = 0; sx < 640; sx += 2) {
            const uint32_t a = src[sx];
            const uint32_t b = src[sx + 1];
            out[0] = a;
            out[1] = avg50_px(a, b, a_mask);
            out[2] = b;
            out += 3;
        }
        return;
    }
    if (src_w * 2 == dst_w) {
        for (int sx = 0; sx < src_w; ++sx) {
            const uint32_t p = src[sx];
            dst[sx * 2] = p;
            dst[sx * 2 + 1] = p;
        }
        return;
    }
    stretch_row_h_bilinear(src, src_w, dst, dst_w, a_mask);
}

/* Crisp Sharp-Bilinear 3x horizontal row: [A, A, avg(A,B)]? Better: 1px crisp center + gentle 25% edge
   so 240p->720p has slightly smoothed pixel transitions WITHOUT looking blurry. */
static inline uint32_t blend_25_px(uint32_t main_px, uint32_t edge_px, uint32_t a_mask) {
    const uint32_t rb = (((main_px & 0x00ff00ffu) * 3u + (edge_px & 0x00ff00ffu) + 0x00020002u) >> 2u) & 0x00ff00ffu;
    const uint32_t g  = (((main_px & 0x0000ff00u) * 3u + (edge_px & 0x0000ff00u) + 0x00000200u) >> 2u) & 0x0000ff00u;
    return a_mask | rb | g;
}

static void sharp_3x_hrow(const uint32_t *src, int src_w, uint32_t *dst, int dst_w, uint32_t a_mask) {
    if (src_w == 426 && dst_w == 1280) {
        dst[0] = src[0];
        uint32_t *out = dst + 1;
        for (int sx = 0; sx < 426; ++sx) {
            const uint32_t cur = src[sx];
            const uint32_t prev = (sx > 0) ? src[sx - 1] : cur;
            const uint32_t next = (sx + 1 < 426) ? src[sx + 1] : cur;
            out[0] = (prev == cur) ? cur : blend_25_px(cur, prev, a_mask);
            out[1] = cur;
            out[2] = (next == cur) ? cur : blend_25_px(cur, next, a_mask);
            out += 3;
        }
        dst[1279] = src[425];
        return;
    }
    stretch_row_h_bilinear(src, src_w, dst, dst_w, a_mask);
}

typedef struct {
    const uint32_t *frame_buf;
    uint32_t *fb;
    int src_w;
    int dest_x;
    int dest_y;
    int dest_w;
    uint32_t a_mask;
} HdBlitJob;

static void blit_hd3x_rows(void *ctx_ptr, int dy_begin, int dy_end) {
    const HdBlitJob *j = (const HdBlitJob *)ctx_ptr;
    if (j->src_w == j->dest_w) {
        const size_t row_bytes = (size_t)j->dest_w * sizeof(uint32_t);
        for (int dy = dy_begin; dy < dy_end; ++dy) {
            const uint32_t *srow = j->frame_buf + (size_t)dy * (size_t)j->src_w;
            memcpy(j->fb + (size_t)(j->dest_y + dy) * vout_width + j->dest_x, srow, row_bytes);
        }
        return;
    }
    uint32_t local_row[vout_width];
    const size_t row_bytes = (size_t)vout_width * sizeof(uint32_t);
    for (int dy = dy_begin; dy < dy_end; ++dy) {
        const uint32_t *srow = j->frame_buf + (size_t)dy * 1278u;
        local_row[0] = srow[0];
        memcpy(local_row + 1, srow, 1278u * sizeof(uint32_t));
        local_row[1279] = srow[1277];
        memcpy(j->fb + (size_t)(j->dest_y + dy) * vout_width + j->dest_x, local_row, row_bytes);
    }
}

static void blit_hd2x_rows(void *ctx_ptr, int sy_begin, int sy_end) {
    const HdBlitJob *j = (const HdBlitJob *)ctx_ptr;
    uint32_t row_a[vout_width];
    uint32_t row_b[vout_width];
    uint32_t row_m[vout_width];
    const size_t row_bytes = (size_t)j->dest_w * sizeof(uint32_t);
    for (int sy = sy_begin; sy < sy_end; sy += 2) {
        const int dy = (sy / 2) * 3;
        crisp_1_5x_hrow(j->frame_buf + (size_t)sy * (size_t)j->src_w, j->src_w, row_a, j->dest_w, j->a_mask);
        crisp_1_5x_hrow(j->frame_buf + (size_t)(sy + 1) * (size_t)j->src_w, j->src_w, row_b, j->dest_w, j->a_mask);
        for (int dx = 0; dx < j->dest_w; ++dx) {
            row_m[dx] = avg50_px(row_a[dx], row_b[dx], j->a_mask);
        }
        memcpy(j->fb + (size_t)(j->dest_y + dy + 0) * vout_width + j->dest_x, row_a, row_bytes);
        memcpy(j->fb + (size_t)(j->dest_y + dy + 1) * vout_width + j->dest_x, row_m, row_bytes);
        memcpy(j->fb + (size_t)(j->dest_y + dy + 2) * vout_width + j->dest_x, row_b, row_bytes);
    }
}

typedef struct {
    const uint16_t *hd_vram;
    const uint32_t *lut;
    uint32_t *fb;
    int hd_stride;
    int x_off;
    int src_w;
    int base_y;
    unsigned int bank_h;
    int dest_x;
    int dest_y;
    int dest_w;
    uint32_t a_mask;
} HdDirectBlitJob;

static void direct_blit_hd3x_rows(void *ctx_ptr, int dy_begin, int dy_end) {
    const HdDirectBlitJob *j = (const HdDirectBlitJob *)ctx_ptr;
    const uint32_t *lut = j->lut;
    uint32_t local_row[vout_width];
    if (j->src_w == j->dest_w) {
        const size_t row_bytes = (size_t)j->dest_w * sizeof(uint32_t);
        for (int dy = dy_begin; dy < dy_end; ++dy) {
            const unsigned int sy = (unsigned int)(j->base_y + dy) % j->bank_h;
            const uint16_t *srow = j->hd_vram + (size_t)sy * (size_t)j->hd_stride + j->x_off;
            for (int hx = 0; hx < j->src_w; ++hx) {
                local_row[hx] = lut[srow[hx] & 0x7fffu];
            }
            memcpy(j->fb + (size_t)(j->dest_y + dy) * vout_width + j->dest_x, local_row, row_bytes);
        }
        return;
    }
    const size_t row_bytes = (size_t)vout_width * sizeof(uint32_t);
    for (int dy = dy_begin; dy < dy_end; ++dy) {
        const unsigned int sy = (unsigned int)(j->base_y + dy) % j->bank_h;
        const uint16_t *srow = j->hd_vram + (size_t)sy * (size_t)j->hd_stride + j->x_off;
        uint32_t first = lut[srow[0] & 0x7fffu];
        local_row[0] = first;
        for (int hx = 0; hx < 1278; ++hx) {
            local_row[1 + hx] = lut[srow[hx] & 0x7fffu];
        }
        local_row[1279] = local_row[1278];
        memcpy(j->fb + (size_t)(j->dest_y + dy) * vout_width + j->dest_x, local_row, row_bytes);
    }
}

static void direct_blit_hd2x_rows(void *ctx_ptr, int sy_begin, int sy_end) {
    const HdDirectBlitJob *j = (const HdDirectBlitJob *)ctx_ptr;
    const uint32_t *lut = j->lut;
    uint32_t raw_a[852];
    uint32_t raw_b[852];
    uint32_t row_a[vout_width];
    uint32_t row_b[vout_width];
    uint32_t row_m[vout_width];
    const size_t row_bytes = (size_t)j->dest_w * sizeof(uint32_t);
    for (int sy = sy_begin; sy < sy_end; sy += 2) {
        const unsigned int ry0 = (unsigned int)(j->base_y + sy) % j->bank_h;
        const unsigned int ry1 = (unsigned int)(j->base_y + sy + 1) % j->bank_h;
        const uint16_t *s0 = j->hd_vram + (size_t)ry0 * (size_t)j->hd_stride + j->x_off;
        const uint16_t *s1 = j->hd_vram + (size_t)ry1 * (size_t)j->hd_stride + j->x_off;
        for (int hx = 0; hx < j->src_w; ++hx) {
            raw_a[hx] = lut[s0[hx] & 0x7fffu];
            raw_b[hx] = lut[s1[hx] & 0x7fffu];
        }
        crisp_1_5x_hrow(raw_a, j->src_w, row_a, j->dest_w, j->a_mask);
        crisp_1_5x_hrow(raw_b, j->src_w, row_b, j->dest_w, j->a_mask);
        for (int dx = 0; dx < j->dest_w; ++dx) {
            row_m[dx] = avg50_px(row_a[dx], row_b[dx], j->a_mask);
        }
        const int dy = (sy / 2) * 3;
        memcpy(j->fb + (size_t)(j->dest_y + dy + 0) * vout_width + j->dest_x, row_a, row_bytes);
        memcpy(j->fb + (size_t)(j->dest_y + dy + 1) * vout_width + j->dest_x, row_m, row_bytes);
        memcpy(j->fb + (size_t)(j->dest_y + dy + 2) * vout_width + j->dest_x, row_b, row_bytes);
    }
}

static void render_direct_hud_overlay(PenyuLauncherVideo *video, const HdDirectBlitJob *j,
                                      uint32_t *fb, const SDL_Rect *dest, int hd_s) {
    if (!video->frame_buf || (!video->show_fps && (video->toast_frames == 0u || !video->toast_text[0]))) {
        return;
    }
    const int ui_w = dest->w / 3; /* 426 (1278px) for 16:9 or 320 (960px) for 4:3 */
    const int pbw = ui_w * 3;
    const int x_adj = (dest->w == 1280) ? 1 : 0;
    const int y_beg = 18; /* UI y = 6..18 -> HD pixels 18..56 (inclusive 18..56 = 39 rows) */
    const int y_end = 57;

    if (hd_s == 3) {
        const size_t row_bytes = (size_t)pbw * sizeof(uint32_t);
        for (int dy = y_beg; dy < y_end; ++dy) {
            const unsigned int sy = (unsigned int)(j->base_y + dy) % j->bank_h;
            const uint16_t *srow = j->hd_vram + (size_t)sy * (size_t)j->hd_stride + j->x_off;
            uint32_t *dst = video->frame_buf + (size_t)dy * (size_t)pbw;
            if (j->src_w == pbw) {
                for (int hx = 0; hx < pbw; ++hx) {
                    dst[hx] = j->lut[srow[hx] & 0x7fffu];
                }
            } else {
                for (int hx = 0; hx < pbw; ++hx) {
                    dst[hx] = j->lut[srow[hx < j->src_w ? hx : (j->src_w - 1)] & 0x7fffu];
                }
            }
            (void)row_bytes;
        }
    } else {
        uint32_t raw_a[852];
        uint32_t raw_b[852];
        uint32_t row_a[vout_width];
        uint32_t row_b[vout_width];
        for (int sy = 12; sy < 38; sy += 2) {
            const unsigned int ry0 = (unsigned int)(j->base_y + sy) % j->bank_h;
            const unsigned int ry1 = (unsigned int)(j->base_y + sy + 1) % j->bank_h;
            const uint16_t *s0 = j->hd_vram + (size_t)ry0 * (size_t)j->hd_stride + j->x_off;
            const uint16_t *s1 = j->hd_vram + (size_t)ry1 * (size_t)j->hd_stride + j->x_off;
            for (int hx = 0; hx < j->src_w; ++hx) {
                raw_a[hx] = j->lut[s0[hx] & 0x7fffu];
                raw_b[hx] = j->lut[s1[hx] & 0x7fffu];
            }
            crisp_1_5x_hrow(raw_a, j->src_w, row_a, dest->w, j->a_mask);
            crisp_1_5x_hrow(raw_b, j->src_w, row_b, dest->w, j->a_mask);
            const int dy = (sy / 2) * 3;
            uint32_t *d0 = video->frame_buf + (size_t)(dy + 0) * (size_t)pbw;
            uint32_t *d1 = video->frame_buf + (size_t)(dy + 1) * (size_t)pbw;
            uint32_t *d2 = video->frame_buf + (size_t)(dy + 2) * (size_t)pbw;
            memcpy(d0, row_a + x_adj, (size_t)pbw * sizeof(uint32_t));
            for (int dx = 0; dx < pbw; ++dx) {
                d1[dx] = avg50_px(row_a[dx + x_adj], row_b[dx + x_adj], j->a_mask);
            }
            memcpy(d2, row_b + x_adj, (size_t)pbw * sizeof(uint32_t));
        }
    }

    const int prev_ui_scale = video->ui_scale;
    video->ui_scale = 3;
    const bool drew_fps = video->show_fps;
    const bool drew_toast = (video->toast_frames > 0u && video->toast_text[0] != '\0');
    draw_fps_hud(video, video->frame_buf, ui_w, 20);
    draw_toast_hud(video, video->frame_buf, ui_w, 20);
    video->ui_scale = prev_ui_scale;

    if (drew_fps) {
        char label[24];
        snprintf(label, sizeof label, "FPS: %.1f", video->live_fps);
        const int pad_w = (int)strlen(label) * 6 + 8;
        const int bx0 = 6 * 3;
        int bw_px = pad_w * 3;
        if (bx0 + bw_px > pbw) {
            bw_px = pbw - bx0;
        }
        if (bw_px > 0) {
            const size_t copy_bytes = (size_t)bw_px * sizeof(uint32_t);
            for (int dy = y_beg; dy < y_end; ++dy) {
                memcpy(fb + (size_t)(dest->y + dy) * vout_width + dest->x + x_adj + bx0,
                       video->frame_buf + (size_t)dy * (size_t)pbw + bx0, copy_bytes);
            }
        }
    }
    if (drew_toast) {
        const int pad_w = (int)strlen(video->toast_text) * 6 + 10;
        const int tx = ui_w - pad_w - 6;
        const int tx_px = tx > 0 ? (tx * 3) : 0;
        int tw_px = pad_w * 3;
        if (tx_px + tw_px > pbw) {
            tw_px = pbw - tx_px;
        }
        if (tw_px > 0) {
            const size_t copy_bytes = (size_t)tw_px * sizeof(uint32_t);
            for (int dy = y_beg; dy < y_end; ++dy) {
                memcpy(fb + (size_t)(dest->y + dy) * vout_width + dest->x + x_adj + tx_px,
                       video->frame_buf + (size_t)dy * (size_t)pbw + tx_px, copy_bytes);
            }
        }
    }
}

static bool try_direct_hd_vout_present(PenyuLauncherVideo *video, PenyuDisplayEnv display) {
    if (!video->vout_active || video->menu_visible ||
        video->status_frame_active || !video->host->hd_vram || display.rgb24 ||
        display.x != 0 || display.width != 320 || display.height != 240) {
        return false;
    }
    const int hd_s = (int)video->host->config.hd_scale;
    if (hd_s != 2 && hd_s != 3) {
        return false;
    }
    const bool wide = wide_frame_active(video, display);
    const int margin = (int)video->host->config.widescreen_margin;
    const int hd_stride = (320 + margin * 2) * hd_s;
    const int src_w = wide ? hd_stride : (320 * hd_s);
    const int src_h = 240 * hd_s;
    if (hd_s == 3 && src_w != 1278 && src_w != 960) {
        return false;
    }
    if (hd_s == 2 && src_w > 852) {
        return false;
    }
    const SDL_Rect dest = choose_dest_rect(video, vout_width, vout_height, src_w, src_h);
    if (dest.h != 720 || (dest.w != 1280 && dest.w != 960)) {
        return false;
    }

    while (sceVideoOutIsFlipPending(video->vout_handle) >= (vout_buffer_count - 1)) {
        int out = 0;
        OrbisKernelEvent ev;
        sceKernelWaitEqueue(video->flip_queue, &ev, 1, &out, NULL);
    }
    const int buf_idx = video->vout_curr;
    uint32_t *fb = video->vout_buffers[buf_idx];
    const uint8_t bit = (uint8_t)(1u << buf_idx);
    if (!video->last_dest_valid ||
        video->last_dest.x != dest.x || video->last_dest.y != dest.y ||
        video->last_dest.w != dest.w || video->last_dest.h != dest.h) {
        video->vout_clear_mask = (uint8_t)((1u << vout_buffer_count) - 1u);
        video->last_dest = dest;
        video->last_dest_valid = true;
    }
    if ((video->vout_clear_mask & bit) != 0u) {
        if (dest.x > 0 || dest.y > 0 || dest.w < vout_width || dest.h < vout_height) {
            memset(fb, 0, (size_t)vout_width * (size_t)vout_height * sizeof(uint32_t));
        }
        video->vout_clear_mask &= (uint8_t)~bit;
    }
    HdDirectBlitJob job = {
        .hd_vram = video->host->hd_vram,
        .lut = video->rgb555_lut,
        .fb = fb,
        .hd_stride = hd_stride,
        .x_off = wide ? 0 : (margin * hd_s),
        .src_w = src_w,
        .base_y = display.y * hd_s,
        .bank_h = (unsigned int)(PENYU_VRAM_BANK_HEIGHT * hd_s),
        .dest_x = dest.x,
        .dest_y = dest.y,
        .dest_w = dest.w,
        .a_mask = video->a_mask,
    };
    if (hd_s == 3) {
        penyu_gpu_parallel_for_rows(720, 1, direct_blit_hd3x_rows, &job);
    } else {
        penyu_gpu_parallel_for_rows(480, 2, direct_blit_hd2x_rows, &job);
    }
    if (video->show_fps || video->toast_frames > 0u) {
        render_direct_hud_overlay(video, &job, fb, &dest, hd_s);
    }
    const int32_t rc = sceVideoOutSubmitFlip(video->vout_handle, buf_idx,
                                             ORBIS_VIDEO_OUT_FLIP_VSYNC, 0);
    video->vout_curr = (buf_idx + 1) % vout_buffer_count;
    return rc >= 0;
}

static bool blit_to_vout(PenyuLauncherVideo *video, int src_w, int src_h) {
    const SDL_Rect dest = choose_dest_rect(video, vout_width, vout_height, src_w, src_h);
    if (dest.w <= 0 || dest.h <= 0 || dest.w > max_output_width) {
        return false;
    }

    /* Non-blocking triple buffer: wait only if 2 flips are already queued so curr is free. */
    while (sceVideoOutIsFlipPending(video->vout_handle) >= (vout_buffer_count - 1)) {
        int out = 0;
        OrbisKernelEvent ev;
        sceKernelWaitEqueue(video->flip_queue, &ev, 1, &out, NULL);
    }

    const int buf_idx = video->vout_curr;
    uint32_t *fb = video->vout_buffers[buf_idx];
    const uint8_t bit = (uint8_t)(1u << buf_idx);

    if (!video->last_dest_valid ||
        video->last_dest.x != dest.x || video->last_dest.y != dest.y ||
        video->last_dest.w != dest.w || video->last_dest.h != dest.h) {
        video->vout_clear_mask = (uint8_t)((1u << vout_buffer_count) - 1u);
        video->last_dest = dest;
        video->last_dest_valid = true;
    }

    if ((video->vout_clear_mask & bit) != 0u) {
        if (dest.x > 0 || dest.y > 0 || dest.w < vout_width || dest.h < vout_height) {
            memset(fb, 0, (size_t)vout_width * (size_t)vout_height * sizeof(uint32_t));
        }
        video->vout_clear_mask &= (uint8_t)~bit;
    }

    uint32_t *row_buf = video->row_buf;
    const size_t row_bytes = (size_t)dest.w * sizeof(uint32_t);
    bool blitted = false;

    if (!video->status_frame_active) {
        if ((((src_w == 1278 && dest.w == 1280) || src_w == dest.w) && src_h == 720 && dest.h == 720)) {
            /* HD 3x native 720p 6-core parallel direct copy (1278->1280 widescreen or 960->960 4:3). */
            HdBlitJob job = {
                .frame_buf = video->frame_buf, .fb = fb,
                .src_w = src_w, .dest_x = dest.x, .dest_y = dest.y,
                .dest_w = dest.w, .a_mask = video->a_mask,
            };
            penyu_gpu_parallel_for_rows(720, 1, blit_hd3x_rows, &job);
            blitted = true;
        } else if (src_h == 480 && dest.h == 720) {
            /* HD 2x exact 1.5x crisp 6-core parallel blit (852x480 or 640x480 -> 1280x720). */
            HdBlitJob job = {
                .frame_buf = video->frame_buf, .fb = fb,
                .src_w = src_w, .dest_x = dest.x, .dest_y = dest.y,
                .dest_w = dest.w, .a_mask = video->a_mask,
            };
            penyu_gpu_parallel_for_rows(480, 2, blit_hd2x_rows, &job);
            blitted = true;
        } else if (src_h == 720 && dest.h == 720) {
            /* HD 3x non-widescreen (960x720 -> 1280x720). */
            for (int dy = 0; dy < 720; ++dy) {
                const uint32_t *srow = video->frame_buf + (size_t)dy * (size_t)src_w;
                stretch_row_h_bilinear(srow, src_w, row_buf, dest.w, video->a_mask);
                memcpy(fb + (size_t)(dest.y + dy) * vout_width + dest.x, row_buf, row_bytes);
            }
            blitted = true;
        } else if (video->tex_mode != 2 && src_h == 240 && dest.h == 720) {
            /* 1x with smooth texture enabled: crisp pixel centers + gentle 25% edge transition. */
            uint32_t *cur = video->row_buf;
            uint32_t *prv = video->row_buf_b;
            uint32_t *out = video->row_buf_mid;
            uint32_t *nxt = video->scale_buf;
            if (nxt) {
                sharp_3x_hrow(video->frame_buf, src_w, cur, dest.w, video->a_mask);
                memcpy(prv, cur, row_bytes);
                for (int sy = 0, dy = 0; sy < 240; ++sy, dy += 3) {
                    if (sy + 1 < 240) {
                        sharp_3x_hrow(video->frame_buf + (size_t)(sy + 1) * (size_t)src_w,
                                      src_w, nxt, dest.w, video->a_mask);
                    } else {
                        memcpy(nxt, cur, row_bytes);
                    }
                    for (int dx = 0; dx < dest.w; ++dx) {
                        out[dx] = (prv[dx] == cur[dx]) ? cur[dx] : blend_25_px(cur[dx], prv[dx], video->a_mask);
                    }
                    memcpy(fb + (size_t)(dest.y + dy + 0) * vout_width + dest.x, out, row_bytes);
                    memcpy(fb + (size_t)(dest.y + dy + 1) * vout_width + dest.x, cur, row_bytes);
                    for (int dx = 0; dx < dest.w; ++dx) {
                        out[dx] = (nxt[dx] == cur[dx]) ? cur[dx] : blend_25_px(cur[dx], nxt[dx], video->a_mask);
                    }
                    memcpy(fb + (size_t)(dest.y + dy + 2) * vout_width + dest.x, out, row_bytes);
                    memcpy(prv, cur, row_bytes);
                    memcpy(cur, nxt, row_bytes);
                }
                blitted = true;
            }
        }
    }

    if (!blitted) {
        update_x_lut(video, src_w, dest.w);
        const uint16_t *xlut = video->x_lut;
        int prev_sy = -1;

        /* Build each unique row once in L1-cached row_buf, then burst-write into WC_GARLIC. */
        for (int dy = 0; dy < dest.h; ++dy) {
            const int sy = (int)(((int64_t)dy * src_h) / dest.h);
            if (sy != prev_sy) {
                const uint32_t *src_row = video->frame_buf + (size_t)sy * (size_t)src_w;
                for (int dx = 0; dx < dest.w; ++dx) {
                    row_buf[dx] = src_row[xlut[dx]];
                }
                prev_sy = sy;
            }
            uint32_t *dst_row = fb + (size_t)(dest.y + dy) * vout_width + dest.x;
            memcpy(dst_row, row_buf, row_bytes);
        }
    }

    const int32_t rc = sceVideoOutSubmitFlip(video->vout_handle, buf_idx,
                                             ORBIS_VIDEO_OUT_FLIP_VSYNC, 0);
    video->vout_curr = (buf_idx + 1) % vout_buffer_count;
    return rc >= 0;
}

static bool blit_to_surface(PenyuLauncherVideo *video, int src_w, int src_h) {
    SDL_Surface *surf = video->surface;
    if (!surf || !surf->pixels || surf->format->BytesPerPixel != 4) {
        return false;
    }
    const SDL_Rect dest = choose_dest_rect(video, surf->w, surf->h, src_w, src_h);
    if (dest.w <= 0 || dest.h <= 0 || dest.w > max_output_width) {
        return false;
    }

    if (!video->last_dest_valid ||
        video->last_dest.x != dest.x || video->last_dest.y != dest.y ||
        video->last_dest.w != dest.w || video->last_dest.h != dest.h) {
        if (dest.x > 0 || dest.y > 0 || dest.w < surf->w || dest.h < surf->h) {
            SDL_FillRect(surf, NULL, 0);
        }
        video->last_dest = dest;
        video->last_dest_valid = true;
    }

    update_x_lut(video, src_w, dest.w);
    uint8_t *base = (uint8_t *)surf->pixels;
    const size_t pitch = (size_t)surf->pitch;
    const size_t row_bytes = (size_t)dest.w * sizeof(uint32_t);
    int prev_sy = -1;
    uint32_t *prev_dst = NULL;

    for (int dy = 0; dy < dest.h; ++dy) {
        const int sy = (int)(((int64_t)dy * src_h) / dest.h);
        uint32_t *dst_row = (uint32_t *)(base + (size_t)(dest.y + dy) * pitch) + dest.x;
        if (sy == prev_sy && prev_dst) {
            memcpy(dst_row, prev_dst, row_bytes);
            continue;
        }
        const uint32_t *src_row = video->frame_buf + (size_t)sy * (size_t)src_w;
        const uint16_t *xlut = video->x_lut;
        for (int dx = 0; dx < dest.w; ++dx) {
            dst_row[dx] = src_row[xlut[dx]];
        }
        prev_sy = sy;
        prev_dst = dst_row;
    }
    return SDL_UpdateWindowSurface(video->window) == 0;
}

static bool blit_to_renderer(PenyuLauncherVideo *video, int src_w, int src_h) {
    if (!video->renderer) {
        return false;
    }
    if (!video->texture || video->texture_width != src_w || video->texture_height != src_h) {
        SDL_Texture *tex = SDL_CreateTexture(video->renderer, SDL_PIXELFORMAT_ARGB8888,
                                             SDL_TEXTUREACCESS_STREAMING, src_w, src_h);
        if (!tex) {
            return false;
        }
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
        if (video->texture) {
            SDL_DestroyTexture(video->texture);
        }
        video->texture = tex;
        video->texture_width = src_w;
        video->texture_height = src_h;
    }
    if (SDL_UpdateTexture(video->texture, NULL, video->frame_buf, src_w * (int)sizeof(uint32_t)) != 0) {
        return false;
    }
    int out_w = fallback_width;
    int out_h = fallback_height;
    SDL_GetRendererOutputSize(video->renderer, &out_w, &out_h);
    const SDL_Rect dest = choose_dest_rect(video, out_w, out_h, src_w, src_h);
    if (dest.x > 0 || dest.y > 0 || dest.w < out_w || dest.h < out_h) {
        SDL_RenderClear(video->renderer);
    }
    if (SDL_RenderCopy(video->renderer, video->texture, NULL, &dest) != 0) {
        return false;
    }
    SDL_RenderPresent(video->renderer);
    return true;
}

static void record_presentation(PenyuLauncherVideo *video) {
    const uint64_t now = video->host->video.ops.now_us(video);
    if (!video->hud_fps_started) {
        video->hud_fps_started = true;
        video->hud_fps_start_us = now;
    } else {
        ++video->hud_fps_frames;
        const uint64_t hud_elapsed = now - video->hud_fps_start_us;
        if (hud_elapsed >= fps_hud_interval_us) {
            video->live_fps = (double)video->hud_fps_frames * 1000000.0 / (double)hud_elapsed;
            video->hud_fps_frames = 0;
            video->hud_fps_start_us = now;
        }
    }

    if (!video->fps_started) {
        video->fps_started = true;
        video->fps_start_us = now;
        return;
    }
    ++video->fps_frames;
    const uint64_t elapsed_us = now - video->fps_start_us;
    if (elapsed_us >= fps_log_interval_us) {
        const double seconds = (double)elapsed_us / 1000000.0;
        uint32_t ot_calls = 0;
        const uint64_t ot_us = penyu_gpu_consume_draw_ot_us(&ot_calls);
        uint32_t total_tris = 0, filt_tris = 0;
        penyu_gpu_consume_tri_stats(&total_tris, &filt_tris);
        PenyuGpuOtStats ot_st = {0};
        penyu_gpu_consume_ot_stats(&ot_st);
        const double inv_frames = video->fps_frames ? (1.0 / (1000.0 * (double)video->fps_frames)) : 0.0;
        const double ot_ms = (double)ot_us * inv_frames;
        const double w_ms = (double)ot_st.walk_us * inv_frames;
        const double b_ms = (double)ot_st.bar_us * inv_frames;
        const double p_ms = (double)ot_st.prep_us * inv_frames;
        const double r_ms = (double)ot_st.band_us * inv_frames;
        const double bl_ms = (double)video->blit_us_accum * inv_frames;
        const uint32_t tri_pf = video->fps_frames ? (total_tris / video->fps_frames) : 0u;
        const uint32_t flt_pf = video->fps_frames ? (filt_tris / video->fps_frames) : 0u;
        const uint32_t rect_pf = video->fps_frames ? (ot_st.rects / video->fps_frames) : 0u;
        FILE *log = diagnostics(video);
        fprintf(log,
                "HMBTN PS4 presented %u frames in %.3f s (%.2f FPS | ot=%.1fms/%u [w=%.1f b=%.1f/%u p=%.1f r=%.1f] blit=%.1fms tri=%u/%u rect=%u thr=%d res=%d tex=%d)\n",
                video->fps_frames, seconds, video->fps_frames / seconds,
                ot_ms, ot_calls, w_ms, b_ms, ot_st.barriers, p_ms, r_ms,
                bl_ms, tri_pf, flt_pf, rect_pf, penyu_gpu_worker_count(),
                video->res_mode, video->tex_mode);
        fflush(log);
        video->fps_frames = 0;
        video->blit_us_accum = 0;
        video->fps_start_us = now;
    }
}

static void present(void *context, bool enabled) {
    PenyuLauncherVideo *video = context;
    const PenyuDisplayEnv display = video->host->display;
    const bool valid_display = display.width > 0 && display.width <= PENYU_VRAM_WIDTH &&
                               display.height > 0 && display.height <= PENYU_VRAM_BANK_HEIGHT;
    const bool has_vram = video->host->vram &&
                          video->host->vram_word_count >= PENYU_VRAM_WIDTH * PENYU_VRAM_BANK_HEIGHT;
    const bool has_frame = enabled && valid_display && has_vram;

    if (video->callbacks.tick_state_frame) {
        video->callbacks.tick_state_frame(video->callbacks.context);
    }

    const uint64_t b0 = sceKernelGetProcessTime();
    bool rendered = false;
    if (has_frame && try_direct_hd_vout_present(video, display)) {
        rendered = true;
    } else {
        int src_w = 320;
        int src_h = 240;
        build_frame_buffer(video, display, has_frame, &src_w, &src_h);
        video->ui_scale = (src_h >= 600) ? 3 : ((src_h >= 400) ? 2 : 1);
        const int ui_w = src_w / video->ui_scale;
        const int ui_h = src_h / video->ui_scale;
        draw_fps_hud(video, video->frame_buf, ui_w, ui_h);
        draw_toast_hud(video, video->frame_buf, ui_w, ui_h);
        draw_menu_overlay(video, video->frame_buf, ui_w, ui_h);

        if (video->vout_active) {
            rendered = blit_to_vout(video, src_w, src_h);
        } else if (video->surface) {
            rendered = blit_to_surface(video, src_w, src_h);
        } else {
            rendered = blit_to_renderer(video, src_w, src_h);
        }
    }
    video->blit_us_accum += sceKernelGetProcessTime() - b0;
    if (!rendered && !video->frame_error_logged) {
        fprintf(diagnostics(video), "HMBTN could not render the PS4 frame\n");
        fflush(diagnostics(video));
        video->frame_error_logged = true;
    }
    if (rendered && has_frame) {
        record_presentation(video);
    }
}

static bool open_direct_vout(PenyuLauncherVideo *video) {
    const int32_t handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
    if (handle < 0) {
        return false;
    }
    video->vout_handle = handle;

    if (sceKernelCreateEqueue(&video->flip_queue, "hmbtnFlipQ") != 0 ||
        sceVideoOutAddFlipEvent(video->flip_queue, handle, NULL) != 0) {
        return false;
    }
    video->flip_queue_created = true;

    const size_t align = 1024u * 1024u;
    const size_t raw_buf = (size_t)vout_width * (size_t)vout_height * sizeof(uint32_t);
    const size_t stride = (raw_buf + align - 1u) & ~(align - 1u);
    const size_t total = stride * vout_buffer_count;

    if (sceKernelAllocateDirectMemory(0, ORBIS_KERNEL_MAIN_DMEM_SIZE, total, align,
                                      ORBIS_KERNEL_WC_GARLIC, &video->vout_phy_addr) != 0) {
        return false;
    }
    video->vout_mem_size = total;
    video->vout_buf_stride_bytes = stride;

    if (sceKernelMapDirectMemory((void **)&video->vout_map_addr, total,
                                 ORBIS_KERNEL_PROT_CPU_RW | ORBIS_KERNEL_PROT_GPU_RW,
                                 0, video->vout_phy_addr, align) != 0) {
        return false;
    }

    void *addrs[vout_buffer_count];
    for (int i = 0; i < vout_buffer_count; ++i) {
        video->vout_buffers[i] = (uint32_t *)(video->vout_map_addr + (size_t)i * stride);
        memset(video->vout_buffers[i], 0, raw_buf);
        addrs[i] = video->vout_buffers[i];
    }

    OrbisVideoOutBufferAttribute attr;
    memset(&attr, 0, sizeof attr);
    sceVideoOutSetBufferAttribute(&attr,
                                  ORBIS_VIDEO_OUT_PIXEL_FORMAT_A8B8G8R8_SRGB,
                                  ORBIS_VIDEO_OUT_TILING_MODE_LINEAR,
                                  ORBIS_VIDEO_OUT_ASPECT_RATIO_16_9,
                                  vout_width, vout_height, vout_width);
    if (sceVideoOutRegisterBuffers(handle, 0, addrs, vout_buffer_count, &attr) != 0) {
        return false;
    }
    video->vout_registered = true;
    sceVideoOutSetFlipRate(handle, ORBIS_VIDEO_OUT_FLIP_60HZ);
    video->vout_active = true;
    video->vout_clear_mask = (uint8_t)((1u << vout_buffer_count) - 1u);
    /* A8B8G8R8_SRGB on little-endian: R=bits 0..7, G=8..15, B=16..23, A=24..31 */
    init_pixel_format_shifts(video, 0, 8, 16, 0xff000000u);
    sceSystemServiceHideSplashScreen();
    return true;
}

static void close_direct_vout(PenyuLauncherVideo *video) {
    if (video->vout_active && video->vout_handle >= 0) {
        for (int tries = 0; tries < 20 && sceVideoOutIsFlipPending(video->vout_handle) > 0; ++tries) {
            sceKernelUsleep(8000u);
        }
    }
    if (video->vout_registered && video->vout_handle >= 0) {
        sceVideoOutUnregisterBuffers(video->vout_handle, 0);
        video->vout_registered = false;
    }
    if (video->vout_map_addr && video->vout_mem_size > 0) {
        sceKernelMunmap(video->vout_map_addr, video->vout_mem_size);
        video->vout_map_addr = NULL;
    }
    if (video->vout_mem_size > 0) {
        sceKernelReleaseDirectMemory(video->vout_phy_addr, video->vout_mem_size);
        video->vout_mem_size = 0;
    }
    if (video->flip_queue_created) {
        sceKernelDeleteEqueue(video->flip_queue);
        video->flip_queue_created = false;
    }
    if (video->vout_handle >= 0) {
        sceVideoOutClose(video->vout_handle);
        video->vout_handle = -1;
    }
    video->vout_active = false;
}

static void log_display(const PenyuLauncherVideo *video) {
    FILE *log = diagnostics(video);
    if (video->vout_active) {
        fprintf(log, "HMBTN PS4 display %dx%d via direct VideoOut (triple-buffer wide=%u res=%d tex=%d)\n",
                vout_width, vout_height, (unsigned int)video->host->config.widescreen_margin,
                video->res_mode, video->tex_mode);
        fflush(log);
        return;
    }
    if (video->surface) {
        fprintf(log, "HMBTN PS4 display %dx%d via SDL surface (wide=%u)\n",
                video->surface->w, video->surface->h,
                (unsigned int)video->host->config.widescreen_margin);
        fflush(log);
        return;
    }
    SDL_RendererInfo info = {0};
    int width = fallback_width;
    int height = fallback_height;
    if (video->renderer && SDL_GetRendererInfo(video->renderer, &info) == 0 &&
        SDL_GetRendererOutputSize(video->renderer, &width, &height) == 0) {
        fprintf(log, "HMBTN PS4 display %dx%d via %s (wide=%u)\n",
                width, height, info.name ? info.name : "SDL",
                (unsigned int)video->host->config.widescreen_margin);
        fflush(log);
    }
}

void penyu_launcher_video_set_menu_callbacks(PenyuLauncherVideo *video,
                                             const PenyuLauncherMenuCallbacks *callbacks) {
    if (!video || !callbacks) {
        return;
    }
    video->callbacks = *callbacks;
    load_settings(video);
    apply_screen_mode(video);
    apply_filter_mode(video);
    apply_volume(video);
}

void penyu_launcher_video_show_toast(PenyuLauncherVideo *video, const char *text, bool is_error) {
    if (!video || !text || !text[0]) {
        return;
    }
    snprintf(video->toast_text, sizeof video->toast_text, "%s", text);
    video->toast_error = is_error;
    video->toast_frames = 150u;
}

bool penyu_launcher_video_is_english(const PenyuLauncherVideo *video) {
    return video ? video->english : false;
}

PenyuLauncherVideo *penyu_launcher_video_open(PenyuHost *host) {
    if (!host) {
        return NULL;
    }
    PenyuLauncherVideo *video = calloc(1, sizeof(*video));
    if (!video) {
        return NULL;
    }
    video->host = host;
    video->vout_handle = -1;
    video->pad_handle = -1;
    video->screen_mode = SCREEN_WIDE_16_9;
    video->res_mode = 0; /* 2X HD (480P) default */
    video->tex_mode = 0; /* HALUS TAJAM (Sharp-Bilinear) default */
    video->ui_scale = 1;
    video->volume_percent = 100;
    video->auto_ota = true;
    video->variant = -1;
    video->state_slot = 1;

    video->frame_buf = calloc((size_t)vout_width * (size_t)vout_height, sizeof(uint32_t));
    video->scale_buf = calloc((size_t)max_output_width, sizeof(uint32_t));
    video->rgb555_lut = calloc(32768u, sizeof(uint32_t));
    if (!video->frame_buf || !video->scale_buf || !video->rgb555_lut) {
        goto fail;
    }

    /* Try fast triple-buffered 1280x720 direct sceVideoOut first. */
    if (!open_direct_vout(video)) {
        close_direct_vout(video);
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
            goto fail;
        }
        video->video_initialized = true;
        video->window = SDL_CreateWindow("HMBTN", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                         fallback_width, fallback_height, 0);
        if (!video->window) {
            goto fail;
        }
        video->surface = SDL_GetWindowSurface(video->window);
        if (video->surface && video->surface->format && video->surface->format->BytesPerPixel == 4) {
            init_pixel_format_shifts(video, video->surface->format->Rshift,
                                     video->surface->format->Gshift,
                                     video->surface->format->Bshift,
                                     video->surface->format->Amask);
        } else {
            video->surface = NULL;
            video->renderer = SDL_CreateRenderer(video->window, -1, SDL_RENDERER_ACCELERATED);
            if (!video->renderer) {
                video->renderer = SDL_CreateRenderer(video->window, -1, 0);
            }
            if (!video->renderer || SDL_SetRenderDrawColor(video->renderer, 0, 0, 0, 255) != 0) {
                goto fail;
            }
            init_pixel_format_shifts(video, 16, 8, 0, 0xff000000u);
        }
    }

    apply_screen_mode(video);
    apply_filter_mode(video);

    if (!penyu_host_video_init_ps4(&host->video, video, poll_input, present)) {
        fprintf(diagnostics(video), "HMBTN could not initialize the PS4 VBlank clock\n");
        penyu_launcher_video_close(video);
        return NULL;
    }
    open_pad(video);
    log_display(video);
    return video;

fail:
    fprintf(diagnostics(video), "HMBTN could not open the PS4 display\n");
    penyu_launcher_video_close(video);
    return NULL;
}

static void draw_wrapped_text(const PenyuLauncherVideo *video, uint32_t *buf, int bw, int bh,
                              int x, int *y, int max_chars, const char *text,
                              uint8_t r, uint8_t g, uint8_t b) {
    if (!text || !text[0]) {
        return;
    }
    char line[64];
    if (max_chars > (int)(sizeof line - 1)) {
        max_chars = (int)(sizeof line - 1);
    }
    const char *p = text;
    while (*p) {
        int len = 0;
        while (p[len] && p[len] != '\n' && len < max_chars) {
            ++len;
        }
        int take = len;
        if (p[len] && p[len] != '\n' && len == max_chars) {
            int back = len - 1;
            while (back > 0 && p[back] != ' ' && p[back] != '/') {
                --back;
            }
            if (back > max_chars / 3) {
                take = (p[back] == '/') ? (back + 1) : back;
            }
        }
        memcpy(line, p, (size_t)take);
        line[take] = '\0';
        draw_text(video, buf, bw, bh, x, *y, line, r, g, b);
        *y += 11;
        p += take;
        if (*p == ' ' || *p == '\n') {
            ++p;
        }
    }
}

static void present_status_frame(PenyuLauncherVideo *video,
                                 const char *title,
                                 const char *line1,
                                 const char *line2,
                                 const char *line3,
                                 const char *footer,
                                 int percent) {
    if (!video || !video->frame_buf) {
        return;
    }
    video->ui_scale = 1;
    const int w = 320;
    const int h = 240;
    const uint32_t bg = pack_rgb(video, 10, 16, 26);
    for (int i = 0; i < w * h; ++i) {
        video->frame_buf[i] = bg;
    }
    draw_rect_alpha(video, video->frame_buf, w, h, 14, 16, w - 28, h - 32, 18, 28, 42, 255u);
    draw_border(video, video->frame_buf, w, h, 14, 16, w - 28, h - 32, 85, 195, 125);
    draw_rect_alpha(video, video->frame_buf, w, h, 15, 17, w - 30, 22, 24, 52, 46, 255u);
    draw_text(video, video->frame_buf, w, h, 24, 24, title ? title : "HMBTN LAUNCHER", 145, 255, 165);

    int y = 50;
    draw_wrapped_text(video, video->frame_buf, w, h, 24, &y, 44, line1, 235, 245, 255);
    y += 4;
    draw_wrapped_text(video, video->frame_buf, w, h, 24, &y, 44, line2, 200, 225, 210);
    y += 4;
    draw_wrapped_text(video, video->frame_buf, w, h, 24, &y, 44, line3, 185, 205, 225);

    if (percent >= 0) {
        int clamped = percent > 100 ? 100 : percent;
        const int bx = 24;
        const int by = h - 54;
        const int bw = w - 48;
        const int bh = 14;
        draw_rect_alpha(video, video->frame_buf, w, h, bx, by, bw, bh, 12, 18, 28, 255u);
        draw_border(video, video->frame_buf, w, h, bx, by, bw, bh, 90, 210, 130);
        const int fill = ((bw - 4) * clamped) / 100;
        if (fill > 0) {
            draw_rect_alpha(video, video->frame_buf, w, h, bx + 2, by + 2, fill, bh - 4, 80, 215, 120, 255u);
        }
        char pct_buf[16];
        snprintf(pct_buf, sizeof pct_buf, "%d%%", clamped);
        draw_text_right(video, video->frame_buf, w, h, bx + bw, by - 11, pct_buf, 160, 255, 175);
    }

    if (footer && footer[0]) {
        draw_text(video, video->frame_buf, w, h, 24, h - 32, footer, 255, 220, 110);
    }

    video->status_frame_active = true;
    if (video->vout_active) {
        blit_to_vout(video, w, h);
    } else if (video->surface) {
        blit_to_surface(video, w, h);
    } else {
        blit_to_renderer(video, w, h);
    }
    video->status_frame_active = false;
}

void penyu_launcher_video_show_status(PenyuLauncherVideo *video,
                                      const char *title,
                                      const char *line1,
                                      const char *line2,
                                      const char *line3,
                                      int percent) {
    present_status_frame(video, title, line1, line2, line3, NULL, percent);
}

int penyu_launcher_video_wait_prompt(PenyuLauncherVideo *video,
                                     const char *title,
                                     const char *line1,
                                     const char *line2,
                                     const char *line3,
                                     const char *footer) {
    if (!video) {
        return 0;
    }
    uint32_t prev = 0xffffffffu;
    for (;;) {
        present_status_frame(video, title, line1, line2, line3, footer, -1);
        OrbisPadData pad = {0};
        uint32_t held = 0;
        if (video->pad_handle >= 0 && scePadReadState(video->pad_handle, &pad) >= 0 && pad.connected) {
            held = map_pad_state(&pad);
        }
        const uint32_t pressed = held & ~prev;
        prev = held;
        if (pressed & PORT_BASE_BUTTON_CROSS) {
            return 1;
        }
        if (pressed & PORT_BASE_BUTTON_CIRCLE) {
            return 0;
        }
        sceKernelUsleep(33000u);
    }
}

bool penyu_launcher_video_cancel_pressed(PenyuLauncherVideo *video) {
    if (!video || video->pad_handle < 0) {
        return false;
    }
    OrbisPadData pad = {0};
    if (scePadReadState(video->pad_handle, &pad) >= 0 && pad.connected) {
        return (map_pad_state(&pad) & PORT_BASE_BUTTON_CIRCLE) != 0u;
    }
    return false;
}

void penyu_launcher_video_close(PenyuLauncherVideo *video) {
    if (!video) {
        return;
    }
    if (video->host->video.context == video) {
        video->host->video = (PenyuHostVideo){0};
        video->host->input = (PortBaseInputState){0};
    }
    if (video->pad_owned) {
        scePadClose(video->pad_handle);
    }
    if (video->user_service_owned) {
        sceUserServiceTerminate();
    }
    close_direct_vout(video);
    if (video->texture) {
        SDL_DestroyTexture(video->texture);
    }
    if (video->renderer) {
        SDL_DestroyRenderer(video->renderer);
    }
    if (video->window) {
        SDL_DestroyWindow(video->window);
    }
    if (video->video_initialized) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    free(video->scale_buf);
    free(video->rgb555_lut);
    free(video->frame_buf);
    free(video);
}
