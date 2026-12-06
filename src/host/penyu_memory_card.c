#include "port_base/penyu_memory_card.h"
#include "penyu_host_memory.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    CARD_FRAME = 128,
    CARD_BLOCK = 8192,
    CARD_BLOCKS = 15,
    CARD_NAME = 20,
    CARD_DIR_RECORD = 24,
    CARD_FIRST = 0x51,
    CARD_MIDDLE = 0x52,
    CARD_LAST = 0x53,
    CARD_FREE = 0xa0,
    CARD_END = 0xffff,
    CARD_OK = 0,
    CARD_ERROR = 1,
    CARD_FILE_MISSING = 5,
    CARD_FILE_EXISTS = 6,
    CARD_NO_SPACE = 7,
};

static void put_word(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static void put_size(uint8_t *bytes, uint32_t value)
{
    put_word(bytes, (uint16_t)value);
    put_word(bytes + 2, (uint16_t)(value >> 16));
}

static void seal_frame(uint8_t *frame)
{
    uint8_t checksum = 0;
    for (size_t index = 0; index < CARD_FRAME - 1; ++index)
        checksum ^= frame[index];
    frame[CARD_FRAME - 1] = checksum;
}

static void format_image(uint8_t *image)
{
    memset(image, 0, PENYU_MEMORY_CARD_BYTES);
    image[0] = 'M';
    image[1] = 'C';
    seal_frame(image);
    for (unsigned number = 1; number <= CARD_BLOCKS; ++number) {
        uint8_t *frame = image + number * CARD_FRAME;
        frame[0] = CARD_FREE;
        put_word(frame + 8, CARD_END);
        seal_frame(frame);
    }
    for (unsigned number = 16; number < 36; ++number) {
        uint8_t *frame = image + number * CARD_FRAME;
        put_size(frame, UINT32_MAX);
        put_word(frame + 8, CARD_END);
        seal_frame(frame);
    }
    memcpy(image + CARD_BLOCK - CARD_FRAME, image, CARD_FRAME);
}

static bool load_image(uint8_t *image, const char *path)
{
    if (!path[0]) {
        format_image(image);
        return true;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        if (errno != ENOENT)
            return false;
        format_image(image);
        return true;
    }
    const bool raw_image = fread(image, 1, PENYU_MEMORY_CARD_BYTES, file) == PENYU_MEMORY_CARD_BYTES &&
                           fgetc(file) == EOF && !ferror(file);
    const int closed = fclose(file);
    return raw_image && closed == 0;
}

void penyu_memory_cards_close(PenyuMemoryCards *cards)
{
    if (!cards)
        return;
    for (unsigned port = 0; port < PENYU_MEMORY_CARD_PORTS; ++port)
        free(cards->ports[port].image);
    *cards = (PenyuMemoryCards){0};
}

bool penyu_memory_cards_open(PenyuMemoryCards *cards, const char *port0, const char *port1)
{
    if (!cards || cards->ports[0].image || cards->ports[1].image ||
        (port0 && port0[0] && port1 && strcmp(port0, port1) == 0))
        return false;

    PenyuMemoryCards pending = {0};
    const char *paths[] = {port0, port1};
    for (unsigned port = 0; port < PENYU_MEMORY_CARD_PORTS; ++port) {
        if (!paths[port])
            continue;
        PenyuMemoryCard *card = &pending.ports[port];
        card->path = paths[port];
        card->image = malloc(PENYU_MEMORY_CARD_BYTES);
        if (!card->image || !load_image(card->image, card->path)) {
            penyu_memory_cards_close(&pending);
            return false;
        }
    }
    *cards = pending;
    return true;
}

static bool persist_image(const char *path, const uint8_t *image)
{
    if (!path[0])
        return true;
    static const char suffix[] = ".tmp-XXXXXX";
    const size_t length = strlen(path);
    if (length > SIZE_MAX - sizeof suffix)
        return false;
    char *temporary = malloc(length + sizeof suffix);
    if (!temporary)
        return false;
    memcpy(temporary, path, length);
    memcpy(temporary + length, suffix, sizeof suffix);

    const int fd = mkstemp(temporary);
    FILE *file = fd < 0 ? NULL : fdopen(fd, "wb");
    bool success = false;
    if (file) {
        const bool written = fwrite(image, 1, PENYU_MEMORY_CARD_BYTES, file) == PENYU_MEMORY_CARD_BYTES &&
                             fflush(file) == 0 && fsync(fd) == 0;
        const int closed = fclose(file);
        success = written && closed == 0 && rename(temporary, path) == 0;
    } else if (fd >= 0) {
        close(fd);
    }
    if (fd >= 0 && !success)
        unlink(temporary);
    free(temporary);
    return success;
}

static uint32_t commit_image(PenyuMemoryCard *card, uint8_t *image)
{
    if (!persist_image(card->path, image)) {
        free(image);
        return CARD_ERROR;
    }
    free(card->image);
    card->image = image;
    return CARD_OK;
}

static PenyuMemoryCard *card_at(PenyuHost *host, uint32_t port)
{
    if (!host || !host->memory_cards || port >= PENYU_MEMORY_CARD_PORTS)
        return NULL;
    PenyuMemoryCard *card = &host->memory_cards->ports[port];
    return card->image ? card : NULL;
}

static void guest_name(PenyuGuestMemory memory, uint32_t offset, char name[CARD_NAME])
{
    const char *source = (const char *)guest_span(memory, offset, 1);
    const size_t available = memory.size - offset;
    const size_t limit = available < CARD_NAME ? available : CARD_NAME;
    const char *end = memchr(source, 0, limit);
    if (!end && limit < CARD_NAME)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    memset(name, 0, CARD_NAME);
    memcpy(name, source, end ? (size_t)(end - source) : CARD_NAME);
}

static unsigned find_file(const uint8_t *image, const char name[CARD_NAME])
{
    for (unsigned number = 1; number <= CARD_BLOCKS; ++number) {
        const uint8_t *frame = image + number * CARD_FRAME;
        if (frame[0] == CARD_FIRST && strncmp((const char *)frame + 10, name, CARD_NAME) == 0)
            return number;
    }
    return 0;
}

uint32_t w2c_host_mc_exists(uint64_t context, uint32_t port)
{
    const PenyuMemoryCard *card = card_at((PenyuHost *)(uintptr_t)context, port);
    return card ? (card->image[0] == 'M' ? 1u : 2u) : 0u;
}

int32_t w2c_host_mc_dir(uint64_t context, uint32_t port, uint64_t destination, int32_t limit)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const PenyuMemoryCard *card = card_at(host, port);
    if (!card)
        return -1;
    if (limit <= 0)
        return 0;

    const uint8_t *entries[CARD_BLOCKS];
    unsigned count = 0;
    for (unsigned number = 1; number <= CARD_BLOCKS && count < (uint32_t)limit; ++number) {
        const uint8_t *frame = card->image + number * CARD_FRAME;
        if (frame[0] == CARD_FIRST)
            entries[count++] = frame;
    }
    if (count) {
        uint8_t *output = guest_span(guest_memory(host), (uint32_t)destination, count * CARD_DIR_RECORD);
        for (unsigned index = 0; index < count; ++index, output += CARD_DIR_RECORD) {
            memcpy(output, entries[index] + 10, CARD_NAME - 1);
            output[CARD_NAME - 1] = 0;
            memcpy(output + CARD_NAME, entries[index] + 4, 4);
        }
    }
    return (int32_t)count;
}

static unsigned block_chain(const uint8_t *image, unsigned first, uint8_t blocks[CARD_BLOCKS])
{
    unsigned seen = 0;
    for (unsigned count = 0, block = first; count < CARD_BLOCKS; ++count) {
        if (seen & (1u << block))
            return 0;
        seen |= 1u << block;
        blocks[count] = (uint8_t)block;
        const uint8_t *frame = image + block * CARD_FRAME;
        const uint16_t next = read_u16_le(frame + 8);
        const unsigned expected = count == 0 ? CARD_FIRST : (next == CARD_END ? CARD_LAST : CARD_MIDDLE);
        if (frame[0] != expected)
            return 0;
        if (next == CARD_END)
            return count + 1;
        if (next >= CARD_BLOCKS)
            return 0;
        block = next + 1;
    }
    return 0;
}

static bool valid_card_chains(const uint8_t *image)
{
    unsigned owned = 0;
    for (unsigned first = 1; first <= CARD_BLOCKS; ++first) {
        if (image[first * CARD_FRAME] != CARD_FIRST)
            continue;
        uint8_t blocks[CARD_BLOCKS];
        const unsigned count = block_chain(image, first, blocks);
        if (!count)
            return false;
        for (unsigned index = 0; index < count; ++index) {
            const unsigned bit = 1u << blocks[index];
            if (owned & bit)
                return false;
            owned |= bit;
        }
    }
    return true;
}

static void allocate_file(uint8_t *image, const char name[CARD_NAME], const uint8_t *blocks, unsigned count)
{
    for (unsigned index = 0; index < count; ++index) {
        const unsigned number = blocks[index];
        uint8_t *frame = image + number * CARD_FRAME;
        memset(frame, 0, CARD_FRAME);
        frame[0] = index == 0 ? CARD_FIRST : (index + 1 == count ? CARD_LAST : CARD_MIDDLE);
        if (index == 0) {
            put_size(frame + 4, count * CARD_BLOCK);
            memcpy(frame + 10, name, CARD_NAME);
        }
        put_word(frame + 8, index + 1 == count ? CARD_END : (uint16_t)(blocks[index + 1] - 1));
        seal_frame(frame);
        memset(image + number * CARD_BLOCK, 0, CARD_BLOCK);
    }
}

uint32_t w2c_host_mc_create(uint64_t context, uint32_t port, uint64_t name_offset, int32_t blocks)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    PenyuMemoryCard *card = card_at(host, port);
    if (!card)
        return CARD_ERROR;
    char name[CARD_NAME];
    guest_name(guest_memory(host), (uint32_t)name_offset, name);
    if (find_file(card->image, name))
        return CARD_FILE_EXISTS;
    if (blocks < 1 || blocks > CARD_BLOCKS)
        return CARD_NO_SPACE;
    if (!valid_card_chains(card->image))
        return CARD_ERROR;

    uint8_t free_blocks[CARD_BLOCKS];
    unsigned available = 0;
    for (unsigned number = 1; number <= CARD_BLOCKS && available < (unsigned)blocks; ++number)
        if ((card->image[number * CARD_FRAME] & 0xf0) == CARD_FREE)
            free_blocks[available++] = (uint8_t)number;
    if (available != (unsigned)blocks)
        return CARD_NO_SPACE;
    uint8_t *image = malloc(PENYU_MEMORY_CARD_BYTES);
    if (!image)
        return CARD_ERROR;
    memcpy(image, card->image, PENYU_MEMORY_CARD_BYTES);
    allocate_file(image, name, free_blocks, available);
    return commit_image(card, image);
}

static void copy_blocks(uint8_t *image, const uint8_t *chain, uint8_t *buffer,
                        size_t offset, size_t length, bool write)
{
    while (length) {
        const size_t in_block = offset % CARD_BLOCK;
        const size_t room = CARD_BLOCK - in_block;
        const size_t bytes = length < room ? length : room;
        uint8_t *payload = image + chain[offset / CARD_BLOCK] * CARD_BLOCK + in_block;
        if (write)
            memcpy(payload, buffer, bytes);
        else
            memcpy(buffer, payload, bytes);
        offset += bytes;
        buffer += bytes;
        length -= bytes;
    }
}

static uint32_t card_transfer(uint64_t context, uint32_t port, uint64_t name_offset, uint64_t buffer_offset,
                              int32_t offset, int32_t count, bool write)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    PenyuMemoryCard *card = card_at(host, port);
    if (!card || offset < 0)
        return CARD_ERROR;
    const PenyuGuestMemory memory = guest_memory(host);
    char name[CARD_NAME];
    guest_name(memory, (uint32_t)name_offset, name);
    const unsigned first = find_file(card->image, name);
    if (!first)
        return CARD_FILE_MISSING;
    if (count <= 0)
        return CARD_OK;

    uint8_t chain[CARD_BLOCKS];
    const unsigned blocks = block_chain(card->image, first, chain);
    if (!blocks)
        return CARD_ERROR;
    const size_t end = blocks * CARD_BLOCK;
    if ((size_t)offset >= end)
        return CARD_OK;
    const size_t room = end - (size_t)offset;
    const size_t length = (size_t)count < room ? (size_t)count : room;
    if (write && !valid_card_chains(card->image))
        return CARD_ERROR;
    uint8_t *buffer = guest_span(memory, (uint32_t)buffer_offset, length);
    uint8_t *image = card->image;
    if (write) {
        image = malloc(PENYU_MEMORY_CARD_BYTES);
        if (!image)
            return CARD_ERROR;
        memcpy(image, card->image, PENYU_MEMORY_CARD_BYTES);
    }
    copy_blocks(image, chain, buffer, (size_t)offset, length, write);
    return write ? commit_image(card, image) : CARD_OK;
}

uint32_t w2c_host_mc_read(uint64_t context, uint32_t port, uint64_t name, uint64_t buffer,
                          int32_t offset, int32_t count)
{
    return card_transfer(context, port, name, buffer, offset, count, false);
}

uint32_t w2c_host_mc_write(uint64_t context, uint32_t port, uint64_t name, uint64_t buffer,
                           int32_t offset, int32_t count)
{
    return card_transfer(context, port, name, buffer, offset, count, true);
}

uint32_t w2c_host_mc_format(uint64_t context, uint32_t port)
{
    PenyuMemoryCard *card = card_at((PenyuHost *)(uintptr_t)context, port);
    if (!card)
        return CARD_ERROR;
    uint8_t *image = malloc(PENYU_MEMORY_CARD_BYTES);
    if (!image)
        return CARD_ERROR;
    format_image(image);
    return commit_image(card, image);
}
