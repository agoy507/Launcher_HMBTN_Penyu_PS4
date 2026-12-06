#include "port_base/penyu_host_video.h"

#include <sched.h>
#include <orbis/libkernel.h>
#include <stdlib.h>

static uint64_t process_time_us(void *context)
{
    (void)context;
    return sceKernelGetProcessTime();
}

static void sleep_us(void *context, uint32_t duration_us)
{
    (void)context;
    if (sceKernelUsleep(duration_us) < 0)
        abort();
}

bool penyu_host_video_init_ps4(PenyuHostVideo *video, void *context,
                              void (*poll_input)(void *), void (*present)(void *, bool))
{
    const PenyuHostVideoOps ops = { process_time_us, sleep_us, poll_input, present };
    return penyu_host_video_init(video, ops, context);
}
