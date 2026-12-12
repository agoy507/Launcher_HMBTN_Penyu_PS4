#ifndef HMBTN_LAUNCHER_OTA_H
#define HMBTN_LAUNCHER_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HMBTN_OTA_MANIFEST_URL       "https://sipenyu.attractively.site/files/hmbtn-loader.json"
#define HMBTN_OTA_BASE_URL           "https://sipenyu.attractively.site/files/"
#define HMBTN_GITHUB_RELEASE_API_URL "https://api.github.com/repos/agoy507/Launcher_HMBTN_Penyu_PS4/releases/latest"
#define HMBTN_PKG_CONTENT_ID         "UP0000-HMBT00003_00-HMBTNLAUNCHER001"
#define HMBTN_PKG_TITLE_ID           "HMBT00003"
#define HMBTN_PKG_FILENAME           "UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg"
#define HMBTN_PKG_DEST_PATH          "/data/pkg/" HMBTN_PKG_FILENAME
#define HMBTN_CORE_FILENAME          "hmbtn_core.elf"
#define HMBTN_CORE_DEST_PATH         "/data/HMBTN_Launcher/" HMBTN_CORE_FILENAME
#define HMBTN_CORE_VER_PATH          "/data/HMBTN_Launcher/hmbtn_core.ver"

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
    HMBTN_OTA_DEFERRED = 4,
} HmbtnOtaResult;

typedef struct {
    char tag_name[32];
    char asset_name[128];
    char asset_url[512];
    uint64_t asset_size;
    char expected_sha256[65]; /* Optional 64-hex SHA-256 from asset digest or release body */
    bool valid;
    /* Optional hot-updatable dynamic ELF64 core (zero-PKG instant self-update!) */
    char core_url[512];
    uint64_t core_size;
    char core_sha256[65];
    bool has_core;
} HmbtnGithubRelease;

typedef enum {
    HMBTN_SELFUPDATE_FAILED = 0,
    HMBTN_SELFUPDATE_CANCELLED = 1,
    HMBTN_SELFUPDATE_SAVED_TO_DATA_PKG = 2,
    HMBTN_SELFUPDATE_BGFT_STARTED = 3,
} HmbtnSelfUpdateResult;

typedef void (*HmbtnOtaProgressFn)(void *ctx, const char *line1, const char *line2, int percent);
typedef bool (*HmbtnOtaCancelFn)(void *ctx);
typedef bool (*HmbtnOtaConfirmFn)(void *ctx, const HmbtnOtaManifest *manifest,
                                  bool dll_update, bool patch_update);

/* Pure-C SHA-256 helpers (also unit-tested on Linux/WSL). */
bool hmbtn_sha256_bytes_hex(const uint8_t *data, size_t size, char out_hex[65]);
bool hmbtn_sha256_file_hex(const char *path, char out_hex[65]);

/* Fast local (exact_size + 12KB head/mid/tail fingerprint) -> SHA-256 cache. */
#define HMBTN_OTA_HASH_CACHE_MAX 8u

typedef struct {
    char name[64];
    uint64_t size;
    uint64_t quick_sig;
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

/* GitHub Releases self-updater parsing & semver helpers (unit-tested on Linux/WSL). */
bool hmbtn_ota_parse_semver(const char *tag, uint32_t *major, uint32_t *minor, uint32_t *patch);
bool hmbtn_ota_is_newer_version(const char *remote_tag, const char *local_tag);
bool hmbtn_ota_parse_github_release(const char *json_text, size_t json_len, HmbtnGithubRelease *out);

/*
 * Check GitHub Releases for a newer launcher PKG. Returns true only if a valid
 * newer release with a .pkg asset is found (always fails soft if offline).
 */
bool hmbtn_ota_check_github_release_ps4(const char *current_tag,
                                        HmbtnGithubRelease *out_release,
                                        FILE *log);

/*
 * Download the release PKG (following GitHub 302 redirects), verify PS4 \x7fCNT
 * magic + size + optional SHA-256 into /data/pkg/, and try libSceBgft auto-install.
 */
HmbtnSelfUpdateResult hmbtn_ota_download_and_install_pkg_ps4(const HmbtnGithubRelease *release,
                                                             HmbtnOtaProgressFn progress,
                                                             HmbtnOtaCancelFn is_cancelled,
                                                             void *cb_ctx,
                                                             FILE *log);

/*
 * Download hot-updatable hmbtn_core.elf (~300 KB) from GitHub Releases, verify
 * ELF64 x86-64 ET_DYN header + exact size + SHA-256, atomically save to
 * /data/HMBTN_Launcher/hmbtn_core.elf and record tag in hmbtn_core.ver.
 */
bool hmbtn_ota_download_core_ps4(const HmbtnGithubRelease *release,
                                 HmbtnOtaProgressFn progress,
                                 HmbtnOtaCancelFn is_cancelled,
                                 void *cb_ctx,
                                 FILE *log);

/*
 * Check for updates on PS4 using libSceHttp/libSceSsl/libSceNet and download any
 * missing or outdated hmgame.dll / patch_id.hmp / patch_en.hmp into data_root.
 * When confirm != NULL and runnable local game files already exist, asks the
 * user before downloading updates so in-progress Save States are not invalidated.
 * Always fails soft (returns HMBTN_OTA_SKIPPED_OFFLINE) if network is unavailable.
 */
HmbtnOtaResult hmbtn_ota_sync_ps4(const char *data_root,
                                  uint32_t preferred_variant,
                                  HmbtnOtaProgressFn progress,
                                  HmbtnOtaCancelFn is_cancelled,
                                  HmbtnOtaConfirmFn confirm,
                                  void *cb_ctx,
                                  FILE *log);

#ifdef __cplusplus
}
#endif

#endif
