#ifndef PENYU_HOST_MEMORY_H
#define PENYU_HOST_MEMORY_H

#include "port_base/penyu_host.h"
#include "wasm-rt.h"

static inline PenyuGuestMemory guest_memory(PenyuHost *host)
{
    if (!host || !host->guest_memory)
        wasm_rt_trap(WASM_RT_TRAP_OOB);

    return host->guest_memory(host->guest_context);
}

static inline uint8_t *guest_span(PenyuGuestMemory memory, uint32_t offset, size_t length)
{
    if (!memory.data || offset > memory.size || length > memory.size - offset)
        wasm_rt_trap(WASM_RT_TRAP_OOB);

    return memory.data + offset;
}

static inline uint16_t read_u16_le(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static inline int16_t signed_low_word(uint32_t value)
{
    const int32_t word = (uint16_t)value;
    return (int16_t)(word > INT16_MAX ? word - 65536 : word);
}

static inline int16_t read_i16_le(const uint8_t *bytes)
{
    return signed_low_word(read_u16_le(bytes));
}

static inline int16_t clamp_pcm16(int64_t value)
{
    if (value > INT16_MAX)
        return INT16_MAX;
    if (value < INT16_MIN)
        return INT16_MIN;
    return (int16_t)value;
}

#endif
