#ifndef HMBTN_LAUNCHER_OTA_H
#define HMBTN_LAUNCHER_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HMBTN_OTA_MANIFEST_URL "https://sipenyu.attractively.site/files/hmbtn-loader.json"
#define HMBTN_OTA_BASE_URL     "https://sipenyu.attractively.site/files/"

typedef struct {
    uint32_t version;
    char file[128];
    char sha256[65];
    bool present;
} HmbtnOtaEntry;

typedef struct {
    char version_name[32];
    char changelog[128];
    HmbtnOtaEntry win_x64;
    HmbtnOtaEntry patch_id;
    HmbtnOtaEntry patch_en;
} HmbtnOtaManifest;

typedef enum {
    HMBTN_OTA_UP_TO_DATE = 0,
    HMBTN_OTA_UPDATED = 1,
    HMBTN_OTA_SKIPPED_OFFLINE = 2,
    HMBTN_OTA_CANCELLED = 3,
} HmbtnOtaResult;

typedef void (*HmbtnOtaProgressFn)(void *ctx, const char *line1, const char *line2, int percent);
typedef bool (*HmbtnOtaCancelFn)(void *ctx);

/* Pure-C SHA-256 helpers (also unit-tested on Linux/WSL). */
bool hmbtn_sha256_bytes_hex(const uint8_t *data, size_t size, char out_hex[65]);
bool hmbtn_sha256_file_hex(const char *path, char out_hex[65]);

/* Fast local (size + mtime) -> SHA-256 cache to skip re-hashing unchanged files on boot. */
#define HMBTN_OTA_HASH_CACHE_MAX 8u

typedef struct {
    char name[64];
    uint64_t size;
    int64_t mtime;
    char sha256[65];
} HmbtnOtaHashCacheEntry;

typedef struct {
    HmbtnOtaHashCacheEntry entries[HMBTN_OTA_HASH_CACHE_MAX];
    size_t count;
    bool dirty;
} HmbtnOtaHashCache;

void hmbtn_ota_hash_cache_load(const char *cache_path, HmbtnOtaHashCache *cache);
bool hmbtn_ota_hash_cache_save(const char *cache_path, const HmbtnOtaHashCache *cache);
bool hmbtn_ota_hash_cache_get_or_compute(HmbtnOtaHashCache *cache,
                                         const char *local_name,
                                         const char *file_path,
                                         char out_hex[65],
                                         bool *out_from_cache);
void hmbtn_ota_hash_cache_record(HmbtnOtaHashCache *cache,
                                 const char *local_name,
                                 const char *file_path,
                                 const char sha256_hex[65]);

/* Parse hmbtn-loader.json text into HmbtnOtaManifest (ignores remote kill-switch fields). */
bool hmbtn_ota_parse_manifest(const char *json_text, size_t json_len, HmbtnOtaManifest *out);

/*
 * Check for updates on PS4 using libSceHttp/libSceSsl/libSceNet and download any
 * missing or outdated hmgame.dll / patch_id.hmp / patch_en.hmp into data_root.
 * Always fails soft (returns HMBTN_OTA_SKIPPED_OFFLINE) if network is unavailable.
 */
HmbtnOtaResult hmbtn_ota_sync_ps4(const char *data_root,
                                  uint32_t preferred_variant,
                                  HmbtnOtaProgressFn progress,
                                  HmbtnOtaCancelFn is_cancelled,
                                  void *cb_ctx,
                                  FILE *log);

#ifdef __cplusplus
}
#endif

#endif
