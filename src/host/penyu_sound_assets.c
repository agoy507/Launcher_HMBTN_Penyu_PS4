#include "penyu_host_memory.h"

#include <stdlib.h>
#include <string.h>

enum {
    VAB_HEADER_FIXED = 0x820,
    VAB_PROGRAM_LIMIT = 128,
    VAB_TONE_BLOCK = 0x200,
    VAB_SAMPLE_ENTRIES = 256,
    SEQ_HEADER_BYTES = 15,
};

void penyu_sound_assets_init(PenyuSoundAssets *assets, size_t budget)
{
    *assets = (PenyuSoundAssets){ .limit = budget };
}

static void close_bank(PenyuSoundAssets *assets, unsigned slot)
{
    PenyuVabBank *bank = &assets->banks[slot];
    free(bank->data);
    assets->allocated -= bank->header_bytes + bank->sample_bytes;
    *bank = (PenyuVabBank){ .generation = bank->generation + 1 };
}

void penyu_sound_assets_destroy(PenyuSoundAssets *assets)
{
    for (unsigned slot = 0; slot < PENYU_VAB_SLOT_COUNT; ++slot)
        close_bank(assets, slot);
    *assets = (PenyuSoundAssets){0};
}

static uint32_t open_bank(PenyuSoundAssets *assets, PenyuGuestMemory memory,
                          uint32_t offset, uint16_t requested)
{
    const uint8_t *header = guest_span(memory, offset, 32);
    if (memcmp(header, "pBAV", 4) != 0)
        return UINT32_MAX;

    const unsigned programs = read_u16_le(header + 0x12);
    if (programs > VAB_PROGRAM_LIMIT)
        return UINT32_MAX;

    const size_t table_offset = VAB_HEADER_FIXED + programs * VAB_TONE_BLOCK;
    const size_t header_size = table_offset + VAB_SAMPLE_ENTRIES * 2;
    header = guest_span(memory, offset, header_size);

    unsigned slot = requested;
    if (slot >= PENYU_VAB_SLOT_COUNT) {
        for (slot = 0; slot < PENYU_VAB_SLOT_COUNT && assets->banks[slot].data; ++slot) {}
        if (slot == PENYU_VAB_SLOT_COUNT)
            return UINT32_MAX;
    }

    size_t sample_size = 0;
    for (unsigned sample = 0; sample < VAB_SAMPLE_ENTRIES; ++sample)
        sample_size += (size_t)read_u16_le(header + table_offset + sample * 2) * 8;

    PenyuVabBank *bank = &assets->banks[slot];
    const size_t retained = assets->allocated - (bank->header_bytes + bank->sample_bytes);
    const size_t new_bytes = header_size + sample_size;
    if (new_bytes > assets->limit - retained)
        return UINT32_MAX;

    uint8_t *data = calloc(new_bytes, 1);
    if (!data)
        return UINT32_MAX;

    memcpy(data, header, header_size);
    close_bank(assets, slot);
    *bank = (PenyuVabBank){
        .data = data, .header_bytes = header_size, .sample_bytes = sample_size,
        .generation = bank->generation,
    };
    assets->allocated += new_bytes;
    return slot;
}

static uint32_t transfer_bank(PenyuHost *host, uint32_t offset, uint32_t requested, int16_t id)
{
    if (id < 0 || id >= PENYU_VAB_SLOT_COUNT)
        return (uint32_t)(int32_t)id;

    PenyuVabBank *bank = &host->sound_assets->banks[(unsigned)id];
    const size_t left = bank->sample_bytes - bank->transferred;
    const size_t bytes = requested < left ? requested : left;
    if (bytes != 0) {
        const uint8_t *source = guest_span(guest_memory(host), offset, bytes);
        memcpy(bank->data + bank->header_bytes + bank->transferred, source, bytes);
        bank->transferred += bytes;
    }
    return (uint32_t)id;
}

static bool parse_sequence(PenyuGuestMemory memory, uint32_t offset, int16_t bank, PenyuSoundSequence *sequence)
{
    const uint8_t *header = guest_span(memory, offset, SEQ_HEADER_BYTES);
    if (memcmp(header, "pQES", 4) != 0)
        return false;

    const uint16_t resolution = (uint16_t)((uint16_t)header[8] << 8 | header[9]);
    const uint32_t tempo = (uint32_t)header[10] << 16 | (uint32_t)header[11] << 8 | header[12];
    const size_t available = memory.size - offset;
    uint32_t delta = 0;
    for (size_t cursor = SEQ_HEADER_BYTES; cursor < SEQ_HEADER_BYTES + 4 && cursor < available; ++cursor) {
        const uint8_t byte = header[cursor];
        delta = (delta << 7) | (byte & 0x7fu);
        if ((byte & 0x80u) == 0) {
            if (cursor + 1 >= available)
                return false;
            *sequence = (PenyuSoundSequence){
                .open = true, .bank = bank, .resolution = resolution ? resolution : 480,
                .tempo_us = tempo ? tempo : 500000, .first_delta = delta, .first_event = offset + cursor + 1,
            };
            return true;
        }
    }
    return false;
}

static uint32_t open_sequence(PenyuSoundAssets *assets, PenyuGuestMemory memory, uint32_t offset, int16_t bank)
{
    for (unsigned slot = 0; slot < PENYU_SEQ_SLOT_COUNT; ++slot) {
        PenyuSoundSequence *entry = &assets->sequences[slot];
        if (!entry->open) {
            PenyuSoundSequence sequence;
            if (!parse_sequence(memory, offset, bank, &sequence))
                return UINT32_MAX;
            sequence.generation = entry->generation + 1;
            sequence.left = sequence.right = 127;
            *entry = sequence;
            return slot;
        }
    }
    return UINT32_MAX;
}

uint64_t penyu_host_sound_assets(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                 int32_t c, uint32_t d)
{
    (void)d;
    if (operation == 6)
        return 1;

    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->sound_assets)
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);

    PenyuSoundAssets *assets = host->sound_assets;
    switch (operation) {
    case 4:
        return open_bank(assets, guest_memory(host), a, (uint16_t)b);
    case 5:
        return transfer_bank(host, a, b, signed_low_word((uint32_t)c));
    case 7:
        if ((uint16_t)a < PENYU_VAB_SLOT_COUNT)
            close_bank(assets, (uint16_t)a);
        return 0;
    case 8:
        return open_sequence(assets, guest_memory(host), a, signed_low_word(b));
    case 9:
        if (a < PENYU_SEQ_SLOT_COUNT) {
            PenyuSoundSequence *sequence = &assets->sequences[a];
            *sequence = (PenyuSoundSequence){ .generation = sequence->generation };
        }
        return 0;
    default:
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
    }
}
