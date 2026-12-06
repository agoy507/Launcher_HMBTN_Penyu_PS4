#include "port_base/penyu_host.h"
#include "port_base/penyu_host_video.h"

/* 59.94 Hz = 2997 VBlanks per 50 seconds. */
#define VBLANKS_PER_INTERVAL UINT32_C(2997)
#define INTERVAL_US UINT32_C(50000000)
#define VBLANK_US (INTERVAL_US / VBLANKS_PER_INTERVAL)
#define MAX_LATE_VBLANKS UINT32_C(4)

static void advance_deadline(PenyuHostVideo *video)
{
    const uint32_t remainder = video->period_remainder + INTERVAL_US % VBLANKS_PER_INTERVAL;
    video->next_vblank_us += VBLANK_US + remainder / VBLANKS_PER_INTERVAL;
    video->period_remainder = remainder % VBLANKS_PER_INTERVAL;
}

bool penyu_host_video_init(PenyuHostVideo *video, PenyuHostVideoOps ops, void *context)
{
    if (!video || !ops.now_us || !ops.sleep_us || !ops.poll_input || !ops.present)
        return false;

    *video = (PenyuHostVideo){
        .ops = ops,
        .context = context,
        .next_vblank_us = ops.now_us(context),
    };
    advance_deadline(video);
    return true;
}

uint64_t w2c_host_vsync_pending(uint64_t context)
{
    PenyuHostVideo *video = (PenyuHostVideo *)(uintptr_t)context;
    const uint64_t now = video->ops.now_us(video->context);
    if (now < video->next_vblank_us)
        return 0;

    advance_deadline(video);
    if (now > video->next_vblank_us && now - video->next_vblank_us > MAX_LATE_VBLANKS * VBLANK_US) {
        video->next_vblank_us = now;
        video->period_remainder = 0;
        advance_deadline(video);
    }
    ++video->frame_no;
    video->ops.poll_input(video->context);
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (host && host->xa && host->pcm_mixer)
        penyu_host_sound_tick(context);
    return 1;
}

uint64_t w2c_host_vsync_wait(uint64_t context)
{
    PenyuHostVideo *video = (PenyuHostVideo *)(uintptr_t)context;
    uint64_t now = video->ops.now_us(video->context);
    while (now < video->next_vblank_us) {
        video->ops.sleep_us(video->context, (uint32_t)(video->next_vblank_us - now));
        now = video->ops.now_us(video->context);
    }
    video->ops.present(video->context, video->display_enabled);
    return 0;
}

void w2c_host_gpu_display(uint64_t context, int32_t enabled)
{
    PenyuHostVideo *video = (PenyuHostVideo *)(uintptr_t)context;
    video->display_enabled = enabled != 0;
}
