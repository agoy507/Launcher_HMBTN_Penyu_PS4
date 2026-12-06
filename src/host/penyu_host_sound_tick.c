#include "port_base/penyu_host.h"

void penyu_host_sound_tick(uint64_t context)
{
    penyu_host_xa_tick(context);
    penyu_host_xa_mix_tick(context);
}
