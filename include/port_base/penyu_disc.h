#ifndef PORT_BASE_PENYU_DISC_H
#define PORT_BASE_PENYU_DISC_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    PENYU_DISC_USER_BYTES = 2048,
    PENYU_DISC_RAW_BYTES = 2340,
    PENYU_DISC_MAX_ASSETS = 64,
};

typedef struct {
    uint32_t lba;
    uint32_t size;
} PenyuDiscEntry;

typedef struct {
    const char *path;
    PenyuDiscEntry entry;
    uint32_t sector_count;
    uint32_t sector_size;
} PenyuDiscAsset;

typedef struct {
    FILE *image;
    uint32_t sectors;
    PenyuDiscEntry root;
    const PenyuDiscAsset *assets;
    FILE *asset_files[PENYU_DISC_MAX_ASSETS];
    uint64_t asset_file_sizes[PENYU_DISC_MAX_ASSETS];
    size_t asset_count;
} PenyuDisc;

/* The caller owns the single-track raw Mode 2 image and serializes access. */
bool penyu_disc_open(PenyuDisc *disc, FILE *image);
/* Close asset streams before remounting. Keep the supplied layout valid until close. */
bool penyu_disc_open_assets(PenyuDisc *disc, const char *directory,
                           const PenyuDiscAsset *assets, size_t asset_count);
void penyu_disc_close_assets(PenyuDisc *disc);
bool penyu_gameid_open_disc_assets(PenyuDisc *disc, const char *directory);
bool penyu_disc_find(PenyuDisc *disc, const char *path, PenyuDiscEntry *result);
bool penyu_disc_read(PenyuDisc *disc, uint32_t lba, uint32_t count, bool raw,
                     uint8_t *destination, size_t destination_size);

#ifdef __cplusplus
}
#endif

#endif
