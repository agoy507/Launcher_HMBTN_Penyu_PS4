#include "penyu_host_memory.h"

#include <string.h>

static void write_le32(uint8_t *destination, uint32_t value)
{
    for (unsigned byte = 0; byte < 4; ++byte)
        destination[byte] = (uint8_t)(value >> (byte * 8));
}

uint64_t w2c_host_cd_search(uint64_t context, uint32_t path_offset, uint64_t lba_offset, uint32_t size_offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->disc)
        return 0;

    const PenyuGuestMemory memory = guest_memory(host);
    const char *path = (const char *)guest_span(memory, path_offset, 1);
    if (!memchr(path, '\0', memory.size - path_offset))
        wasm_rt_trap(WASM_RT_TRAP_OOB);

    PenyuDiscEntry entry;
    if (!penyu_disc_find(host->disc, path, &entry))
        return 0;

    uint8_t *lba = guest_span(memory, (uint32_t)lba_offset, 4);
    uint8_t *size = guest_span(memory, size_offset, 4);
    write_le32(lba, entry.lba);
    write_le32(size, entry.size);
    return 1;
}

void w2c_host_cd_read(uint64_t context, uint32_t lba, uint32_t count, uint64_t destination, uint32_t mode)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->disc || count == 0 || count > INT32_MAX)
        return;

    const bool raw = (mode & 0x20u) != 0;
    const size_t bytes = raw ? PENYU_DISC_RAW_BYTES : PENYU_DISC_USER_BYTES;
    if (count > SIZE_MAX / bytes)
        wasm_rt_trap(WASM_RT_TRAP_OOB);

    const size_t length = count * bytes;
    uint8_t *target = guest_span(guest_memory(host), (uint32_t)destination, length);
    penyu_disc_read(host->disc, lba, count, raw, target, length);
}
