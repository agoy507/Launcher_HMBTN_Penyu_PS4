#ifndef PORT_BASE_PENYU_HOST_H
#define PORT_BASE_PENYU_HOST_H

#include <stddef.h>
#include <stdio.h>
#include "port_base/input.h"
#include "port_base/penyu_disc.h"
#include "port_base/penyu_host_video.h"
#include "port_base/penyu_pcm_mixer.h"
#include "port_base/penyu_sound_assets.h"
#include "port_base/penyu_spu.h"
#include "port_base/penyu_xa.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *data;
    size_t size;
} PenyuGuestMemory;

typedef struct {
    int16_t x;
    int16_t y;
    int16_t width;
    int16_t height;
    uint8_t rgb24;
} PenyuDisplayEnv;

enum {
    PENYU_VRAM_WIDTH = 1024,
    PENYU_VRAM_BANK_HEIGHT = 512,
    PENYU_VRAM_BANK_COUNT = 4,
    PENYU_VRAM_WORDS = PENYU_VRAM_WIDTH * PENYU_VRAM_BANK_HEIGHT * PENYU_VRAM_BANK_COUNT,
    PENYU_WIDE_MARGIN = 53,
    PENYU_WIDE_WIDTH = 320 + PENYU_WIDE_MARGIN * 2,
    PENYU_WIDE_VRAM_WORDS = PENYU_WIDE_WIDTH * PENYU_VRAM_BANK_HEIGHT,
    PENYU_HD_MAX_SCALE = 3,
    PENYU_HD_MAX_WIDTH = PENYU_WIDE_WIDTH * PENYU_HD_MAX_SCALE,
    PENYU_HD_VRAM_WORDS = PENYU_HD_MAX_WIDTH * (PENYU_VRAM_BANK_HEIGHT * PENYU_HD_MAX_SCALE),
};

typedef struct {
    uint16_t left;
    uint16_t top;
    uint16_t right;
    uint16_t bottom;
    int16_t offset_x;
    int16_t offset_y;
    uint16_t texture_page;
    uint8_t texture_mask_x;
    uint8_t texture_mask_y;
    uint8_t texture_offset_x;
    uint8_t texture_offset_y;
} PenyuDrawEnv;

typedef struct {
    int32_t area;
    int32_t tool;
    int32_t width;
    int32_t depth;
    int32_t delta_x;
    int32_t delta_z;
    int32_t rotation_y;
    int32_t actor;
    int32_t camera;
    int32_t debug;
} PenyuHostTestOptions;

typedef struct {
    uint32_t widescreen_margin;
    uint32_t world_frame;
    uint32_t enabled_cheats;
    uint32_t pending_cheats;
    int32_t startup_test;
    void (*service_requests)(void *context);
    void *service_context;
    const PenyuHostTestOptions *test_options;
    void (*set_music_muted)(void *context, bool muted);
    void (*record_route)(void *context, unsigned scene, int32_t x, int32_t y, int32_t value);
    int32_t route_x;
    int32_t route_y;
    uint8_t route_scene;
    bool guest_skip;
    bool music_muted;
    bool bilinear_3d;
    bool disable_dither;
    uint8_t hd_scale;   /* 1=native, 2=2x HD (852x480), 3=3x HD (1278x720) */
    uint8_t tex_filter; /* 0=off/nearest, 1=characters/sprites only, 2=all sharp-smooth */
} PenyuHostConfig;

struct PenyuGameIdBootImage;
struct PenyuMemoryCards;

typedef struct {
    /* The guest host argument also addresses this initial video member. */
    PenyuHostVideo video;
    PenyuGuestMemory (*guest_memory)(void *context);
    void *guest_context;
    PortBaseInputState input;
    PenyuDisplayEnv display;
    PenyuDisc *disc;
    uint16_t *vram;
    size_t vram_word_count;
    PenyuDrawEnv draw;
    FILE *diagnostics;
    PenyuXaStream *xa;
    PenyuHostConfig config;
    PenyuSoundAssets *sound_assets;
    PenyuPcmMixer *pcm_mixer;
    PenyuSpu *spu;
    bool vram_force_mask_bit;
    bool vram_skip_masked;
    const struct PenyuGameIdBootImage *gameid_boot_image;
    struct PenyuMemoryCards *memory_cards;
    /* Appended at the end to preserve binary layout for cached host objects. */
    uint16_t *wide_vram;
    size_t wide_vram_word_count;
    uint16_t *hd_vram;
    size_t hd_vram_word_count;
} PenyuHost;

void penyu_gpu_sync_hd_from_wide(PenyuHost *host);
void penyu_gpu_shutdown_workers(void);

/* Run a parallel row-slice job across the GP0 6-core worker pool (for fast 720p convert/blit). */
typedef void (*PenyuParallelRowFn)(void *ctx, int y_begin, int y_end);
void penyu_gpu_parallel_for_rows(int total_rows, int row_granularity,
                                 PenyuParallelRowFn fn, void *ctx);
int penyu_gpu_worker_count(void);
uint64_t penyu_gpu_consume_draw_ot_us(uint32_t *out_calls);
void penyu_gpu_consume_tri_stats(uint32_t *out_tris, uint32_t *out_filtered_tris);
typedef struct {
    uint64_t walk_us;
    uint64_t bar_us;
    uint64_t prep_us;
    uint64_t band_us;
    uint32_t barriers;
    uint32_t rects;
} PenyuGpuOtStats;
void penyu_gpu_consume_ot_stats(PenyuGpuOtStats *out);

uint64_t w2c_host_cd_search(uint64_t context, uint32_t path_offset, uint64_t lba_offset, uint32_t size_offset);
void w2c_host_cd_read(uint64_t context, uint32_t lba, uint32_t count, uint64_t destination, uint32_t mode);
double w2c_host_math1(uint64_t context, int32_t operation, double value);
double w2c_host_math2(uint64_t context, uint32_t operation, double y, double x);
uint64_t penyu_host_sound_assets(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                 int32_t c, uint32_t d);
uint32_t penyu_host_config(uint64_t context, uint64_t operation);
uint32_t w2c_host_config(uint64_t context, uint64_t operation);
uint64_t penyu_host_sound_mix_control(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                      int32_t c, uint32_t d);
uint64_t penyu_host_spu_control(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                int32_t c, uint32_t d);
uint64_t penyu_host_seq_control(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                int32_t c, uint32_t d);
void penyu_host_xa_mix_tick(uint64_t context);
void penyu_host_xa_tick(uint64_t context);
void penyu_host_sound_tick(uint64_t context);
void penyu_host_cd_xa_play(uint64_t context, uint32_t lba, uint32_t file, uint32_t channel);
int32_t penyu_host_cd_xa_pos(uint64_t context);
void penyu_host_cd_xa_stop(uint64_t context);
void w2c_host_print(uint64_t context, uint64_t message_offset);
void w2c_host_abort(uint64_t context, uint64_t message_offset);
void w2c_host_pad_read(uint64_t context, int32_t port, uint32_t offset);
void w2c_host_gpu_clear_image(uint64_t context, uint32_t rect_offset,
                             uint32_t red, uint32_t green, uint32_t blue);
void w2c_host_gpu_load_image(uint64_t context, uint32_t rect_offset, uint32_t pixels_offset);
void w2c_host_gpu_store_image(uint64_t context, uint32_t rect_offset, uint32_t pixels_offset);
void w2c_host_gpu_move_image(uint64_t context, uint32_t rect_offset, uint32_t x, uint32_t y);
void w2c_host_gpu_draw_ot(uint64_t context, uint32_t offset);
void w2c_host_gpu_command(uint64_t context, uint64_t offset, uint32_t count);
void w2c_host_gpu_drawenv(uint64_t context, uint32_t offset);
void w2c_host_gpu_dispenv(uint64_t context, uint32_t offset);

#ifdef __cplusplus
}
#endif

#endif
