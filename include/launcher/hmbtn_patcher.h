#ifndef HMBTN_LAUNCHER_PATCHER_H
#define HMBTN_LAUNCHER_PATCHER_H

#include "port_base/penyu_disc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    PenyuDiscAsset assets[PENYU_DISC_MAX_ASSETS];
    char names[PENYU_DISC_MAX_ASSETS][36];
    size_t count;
    uint32_t variant_id;
    uint32_t pack_crc32;
    bool from_cache;
} HmbtnPatchedLayout;

typedef void (*HmbtnPatchProgressFn)(void *context, const char *status_line, unsigned percent);

/*
 * Parse the HMBTNHPS patch container embedded at the end of exe_path, validate
 * or rebuild the patched game assets in cache_dir using the original retail
 * PS1 disc data in disc_dir (supports both raw Mode 2/2352 .bin images and
 * extracted retail files), and populate out_layout for penyu_disc_open_assets.
 */
bool hmbtn_patcher_prepare(const char *exe_path,
                           const char *disc_dir,
                           const char *cache_dir,
                           uint32_t preferred_variant_id,
                           HmbtnPatchedLayout *out_layout,
                           HmbtnPatchProgressFn progress,
                           void *progress_ctx,
                           FILE *log,
                           char *err_buf,
                           size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif
