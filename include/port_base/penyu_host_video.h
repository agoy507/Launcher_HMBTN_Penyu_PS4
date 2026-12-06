#ifndef PORT_BASE_PENYU_HOST_VIDEO_H
#define PORT_BASE_PENYU_HOST_VIDEO_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Timing uses a monotonic microsecond clock. A sleep may wake early. */
typedef struct {
    uint64_t (*now_us)(void *context);
    void (*sleep_us)(void *context, uint32_t duration_us);
    void (*poll_input)(void *context);
    void (*present)(void *context, bool display_enabled);
} PenyuHostVideoOps;

typedef struct {
    PenyuHostVideoOps ops;
    void *context;
    uint64_t next_vblank_us;
    uint32_t period_remainder;
    uint32_t frame_no;
    bool display_enabled;
} PenyuHostVideo;

bool penyu_host_video_init(PenyuHostVideo *video, PenyuHostVideoOps ops, void *context);
bool penyu_host_video_init_ps4(PenyuHostVideo *video, void *context,
                              void (*poll_input)(void *), void (*present)(void *, bool));

/* The guest's host argument must point to an initialized PenyuHostVideo. */
uint64_t w2c_host_vsync_pending(uint64_t context);
uint64_t w2c_host_vsync_wait(uint64_t context);
void w2c_host_gpu_display(uint64_t context, int32_t enabled);

#ifdef __cplusplus
}
#endif

#endif
