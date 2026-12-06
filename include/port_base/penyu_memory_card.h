#ifndef PORT_BASE_PENYU_MEMORY_CARD_H
#define PORT_BASE_PENYU_MEMORY_CARD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PENYU_MEMORY_CARD_BYTES = 0x20000, PENYU_MEMORY_CARD_PORTS = 2 };

typedef struct {
    uint8_t *image;
    const char *path;
} PenyuMemoryCard;

typedef struct PenyuMemoryCards {
    PenyuMemoryCard ports[PENYU_MEMORY_CARD_PORTS];
} PenyuMemoryCards;

/* Zero-initialize the store. Keep paths valid and give each backing image one owner.
 * A null path disconnects that port. An empty path provides a volatile card. */
bool penyu_memory_cards_open(PenyuMemoryCards *cards, const char *port0, const char *port1);
void penyu_memory_cards_close(PenyuMemoryCards *cards);

uint32_t w2c_host_mc_exists(uint64_t context, uint32_t port);
int32_t w2c_host_mc_dir(uint64_t context, uint32_t port, uint64_t destination, int32_t limit);
uint32_t w2c_host_mc_create(uint64_t context, uint32_t port, uint64_t name, int32_t blocks);
uint32_t w2c_host_mc_read(uint64_t context, uint32_t port, uint64_t name, uint64_t buffer,
                          int32_t offset, int32_t count);
uint32_t w2c_host_mc_write(uint64_t context, uint32_t port, uint64_t name, uint64_t buffer,
                           int32_t offset, int32_t count);
uint32_t w2c_host_mc_format(uint64_t context, uint32_t port);

#ifdef __cplusplus
}
#endif

#endif
