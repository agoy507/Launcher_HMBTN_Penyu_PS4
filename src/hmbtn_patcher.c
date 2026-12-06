#include "launcher/hmbtn_patcher.h"
#include "launcher/tinfl.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
    MAX_PATCH_VARIANTS = 8,
    MAX_PATCH_SOURCES = 8,
    MAX_PATCH_TARGETS = PENYU_DISC_MAX_ASSETS,
    MAX_PATCH_CHUNKS = 100000,
    MAX_PATCH_TARGET_BYTES = 512u * 1024u * 1024u,
    MAX_PATCH_LITERAL_BYTES = 64u * 1024u * 1024u,
    SOURCE_RECORD_BYTES = 48,
    TARGET_RECORD_BYTES = 56,
    CHUNK_RECORD_BYTES = 12,
    COPY_BUF_BYTES = 256u * 1024u,
};

typedef struct {
    char name[33];
    uint32_t size;
    uint32_t sector_count;
    uint32_t sector_size;
    uint32_t crc32;
} PatchSource;

typedef struct {
    char name[33];
    uint32_t logical_lba;
    uint32_t target_size;
    uint32_t sector_count;
    uint32_t sector_size;
    uint32_t bundle_offset;
    uint32_t flags;
} PatchTarget;

typedef struct {
    uint32_t selector;
    uint32_t sector_count;
    uint32_t source_sector;
} PatchChunk;

typedef struct {
    bool is_disc_bin;
    FILE *file;
    uint32_t disc_lba;
    uint32_t sector_size;
    uint64_t logical_size;
    uint32_t sector_count;
} OpenSource;

static void set_error(char *buf, size_t cap, FILE *log, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char msg[512];
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    if (buf && cap > 0)
        snprintf(buf, cap, "%s", msg);
    if (log) {
        fprintf(log, "HMBTN patcher: %s\n", msg);
        fflush(log);
    }
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static uint64_t rd_u64(const uint8_t *p)
{
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32u);
}

static bool safe_patch_name(const uint8_t raw[32], char out[33])
{
    size_t len = 0;
    while (len < 32 && raw[len] != 0)
        ++len;
    if (len == 0)
        return false;
    for (size_t i = len; i < 32; ++i) {
        if (raw[i] != 0)
            return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const uint8_t c = raw[i];
        if (c < 0x20 || c > 0x7e || c == '\\' || c == ':')
            return false;
    }
    if (raw[0] == '/' || strstr((const char *)raw, "..") != NULL)
        return false;
    memcpy(out, raw, len);
    out[len] = '\0';
    return true;
}

static bool valid_logical_size(uint32_t size, uint32_t sector_count)
{
    if (size == 0 || size > MAX_PATCH_TARGET_BYTES || sector_count == 0)
        return false;
    const uint64_t max_bytes = (uint64_t)sector_count * 2048u;
    const uint64_t min_bytes = (uint64_t)(sector_count - 1u) * 2048u;
    return size <= max_bytes && size > min_bytes;
}

static bool mkdir_p(const char *path)
{
    char tmp[512];
    const size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp)
        return false;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return false;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return false;
    struct stat st;
    return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool ensure_parent_dir(const char *filepath)
{
    char parent[512];
    const char *slash = strrchr(filepath, '/');
    if (!slash || slash == filepath)
        return true;
    const size_t len = (size_t)(slash - filepath);
    if (len >= sizeof parent)
        return false;
    memcpy(parent, filepath, len);
    parent[len] = '\0';
    return mkdir_p(parent);
}

static bool has_bin_ext(const char *name)
{
    const size_t len = strlen(name);
    if (len < 4)
        return false;
    const char *ext = name + len - 4;
    return ext[0] == '.' &&
           tolower((unsigned char)ext[1]) == 'b' &&
           tolower((unsigned char)ext[2]) == 'i' &&
           tolower((unsigned char)ext[3]) == 'n';
}

/* Open a raw PS1 Mode 2/2352 disc image in disc_dir if one exists. */
static FILE *find_and_open_disc_bin(const char *disc_dir, PenyuDisc *disc_out, FILE *log)
{
    static const char *const preferred[] = {
        "disc.bin",
        "HMBTN.bin",
        "HarvestMoonBTN.bin",
        "Harvest Moon - Back to Nature (USA).bin",
    };
    char path[512];
    for (size_t i = 0; i < sizeof preferred / sizeof preferred[0]; ++i) {
        snprintf(path, sizeof path, "%s/%s", disc_dir, preferred[i]);
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;
        if (penyu_disc_open(disc_out, f)) {
            if (log)
                fprintf(log, "HMBTN patcher: using retail BIN image %s (%u sectors)\n",
                        path, disc_out->sectors);
            return f;
        }
        fclose(f);
    }

    DIR *dir = opendir(disc_dir);
    if (!dir)
        return NULL;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.' || !has_bin_ext(ent->d_name))
            continue;
        /* Skip A_FILE.BIN which is an extracted 2048-byte file, not a full disc image */
        if (strcasecmp(ent->d_name, "A_FILE.BIN") == 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", disc_dir, ent->d_name);
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;
        if (penyu_disc_open(disc_out, f)) {
            if (log)
                fprintf(log, "HMBTN patcher: using retail BIN image %s (%u sectors)\n",
                        path, disc_out->sectors);
            closedir(dir);
            return f;
        }
        fclose(f);
    }
    closedir(dir);
    return NULL;
}

static bool read_source_sectors(const OpenSource *src, uint32_t first_sector,
                                uint32_t sector_count, uint8_t *dst, size_t max_bytes)
{
    if (!src->is_disc_bin) {
        const uint64_t off = (uint64_t)first_sector * src->sector_size;
        const size_t total = (size_t)sector_count * src->sector_size;
        const size_t want = total < max_bytes ? total : max_bytes;
        if (fseeko(src->file, (off_t)off, SEEK_SET) != 0)
            return false;
        return fread(dst, 1, want, src->file) == want;
    }

    size_t written = 0;
    for (uint32_t s = 0; s < sector_count && written < max_bytes; ++s) {
        const uint64_t lba = (uint64_t)src->disc_lba + first_sector + s;
        const uint64_t off = lba * 2352u + (src->sector_size == 2048u ? 24u : 0u);
        size_t take = src->sector_size;
        if (take > max_bytes - written)
            take = max_bytes - written;
        if (fseeko(src->file, (off_t)off, SEEK_SET) != 0)
            return false;
        if (fread(dst + written, 1, take, src->file) != take)
            return false;
        written += take;
    }
    return true;
}

static bool validate_open_source(const OpenSource *src, const PatchSource *spec,
                                 uint8_t *scratch, size_t scratch_bytes)
{
    const uint64_t expected_bytes = spec->sector_size == 2048u
                                        ? (uint64_t)spec->size
                                        : (uint64_t)spec->sector_count * spec->sector_size;
    if (src->sector_size != spec->sector_size)
        return false;
    if (!src->is_disc_bin && src->logical_size != expected_bytes)
        return false;
    if (src->is_disc_bin && spec->sector_size == 2048u && src->logical_size != spec->size)
        return false;

    const uint32_t batch_sectors = (uint32_t)(scratch_bytes / spec->sector_size);
    if (batch_sectors == 0)
        return false;

    uint32_t crc = 0;
    uint64_t remaining = expected_bytes;
    uint32_t sector = 0;
    while (sector < spec->sector_count && remaining > 0) {
        uint32_t take_sectors = spec->sector_count - sector;
        if (take_sectors > batch_sectors)
            take_sectors = batch_sectors;
        uint64_t want_bytes = (uint64_t)take_sectors * spec->sector_size;
        if (want_bytes > remaining)
            want_bytes = remaining;
        if (!read_source_sectors(src, sector, take_sectors, scratch, (size_t)want_bytes))
            return false;
        if (spec->sector_size == 2352u) {
            for (uint32_t i = 0; i < take_sectors; ++i) {
                const uint8_t *sec = scratch + (size_t)i * 2352u;
                crc = hmbtn_crc32_update(crc, sec + 16u, 2352u - 16u);
            }
        } else {
            crc = hmbtn_crc32_update(crc, scratch, (size_t)want_bytes);
        }
        sector += take_sectors;
        remaining -= want_bytes;
    }
    return crc == spec->crc32;
}

/*
 * OpenOrbis musl <bits/stat.h> misaligns st_size on PS4 (reading st_blocks).
 * Use fseeko/ftello so exact byte size is verified reliably on every platform.
 */
static bool get_exact_file_size(const char *path, uint64_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    if (fseeko(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    const off_t len = ftello(f);
    fclose(f);
    if (len < 0)
        return false;
    *out_size = (uint64_t)len;
    return true;
}

static bool check_cache_valid(const char *cache_dir, uint64_t exe_size,
                              uint64_t pack_offset, uint32_t pack_crc32,
                              uint32_t variant_id, const PatchTarget *targets,
                              size_t target_count)
{
    char state_path[512];
    snprintf(state_path, sizeof state_path, "%s/cache_state.txt", cache_dir);
    FILE *f = fopen(state_path, "r");
    if (!f)
        return false;
    uint64_t c_exe_size = 0, c_pack_off = 0;
    uint32_t c_pack_crc = 0, c_variant = 0, c_targets = 0;
    const int parsed = fscanf(f,
                              "exe_size=%" SCNu64 "\n"
                              "pack_offset=%" SCNu64 "\n"
                              "pack_crc32=%" SCNx32 "\n"
                              "variant_id=%" SCNu32 "\n"
                              "target_count=%" SCNu32 "\n",
                              &c_exe_size, &c_pack_off, &c_pack_crc, &c_variant, &c_targets);
    fclose(f);
    if (parsed != 5 || c_exe_size != exe_size || c_pack_off != pack_offset ||
        c_pack_crc != pack_crc32 || c_variant != variant_id || c_targets != target_count)
        return false;

    for (size_t i = 0; i < target_count; ++i) {
        char target_path[512];
        snprintf(target_path, sizeof target_path, "%s/%.32s", cache_dir, targets[i].name);
        uint64_t actual_size = 0;
        if (!get_exact_file_size(target_path, &actual_size))
            return false;
        const uint64_t expected_size = targets[i].sector_size == 2352u
                                           ? (uint64_t)targets[i].sector_count * 2352u
                                           : (uint64_t)targets[i].target_size;
        if (actual_size != expected_size)
            return false;
    }
    return true;
}

static bool write_cache_state(const char *cache_dir, uint64_t exe_size,
                              uint64_t pack_offset, uint32_t pack_crc32,
                              uint32_t variant_id, size_t target_count)
{
    char state_path[512];
    snprintf(state_path, sizeof state_path, "%s/cache_state.txt", cache_dir);
    FILE *f = fopen(state_path, "w");
    if (!f)
        return false;
    fprintf(f,
            "exe_size=%" PRIu64 "\n"
            "pack_offset=%" PRIu64 "\n"
            "pack_crc32=%08" PRIx32 "\n"
            "variant_id=%" PRIu32 "\n"
            "target_count=%zu\n",
            exe_size, pack_offset, pack_crc32, variant_id, target_count);
    return fclose(f) == 0;
}

bool hmbtn_patcher_prepare(const char *exe_path,
                           const char *disc_dir,
                           const char *cache_dir,
                           uint32_t preferred_variant_id,
                           HmbtnPatchedLayout *out_layout,
                           HmbtnPatchProgressFn progress,
                           void *progress_ctx,
                           FILE *log,
                           char *err_buf,
                           size_t err_cap)
{
    if (!exe_path || !disc_dir || !cache_dir || !out_layout) {
        set_error(err_buf, err_cap, log, "invalid arguments to patcher");
        return false;
    }
    memset(out_layout, 0, sizeof *out_layout);

    FILE *exe = fopen(exe_path, "rb");
    if (!exe) {
        set_error(err_buf, err_cap, log, "cannot open EXE: %s", exe_path);
        return false;
    }
    if (fseeko(exe, 0, SEEK_END) != 0) {
        fclose(exe);
        set_error(err_buf, err_cap, log, "cannot seek EXE: %s", exe_path);
        return false;
    }
    const off_t file_len_signed = ftello(exe);
    if (file_len_signed < 36) {
        fclose(exe);
        set_error(err_buf, err_cap, log, "EXE is too small: %s", exe_path);
        return false;
    }
    const uint64_t exe_size = (uint64_t)file_len_signed;

    /* 1. Detect either standalone HMBTNHP1 (.hmp v2.0+) or appended HMBTNHPS (EXE v1.x) */
    uint8_t head8[8];
    if (fseeko(exe, 0, SEEK_SET) != 0 || fread(head8, 1, 8, exe) != 8) {
        fclose(exe);
        set_error(err_buf, err_cap, log, "cannot read patch header");
        return false;
    }

    uint64_t pack_offset = 0;
    uint8_t *pack = NULL;
    size_t pack_size = 0;
    uint32_t chosen_id = 0;
    uint64_t item_offset = 0;
    uint32_t item_size = 0;

    if (memcmp(head8, "HMBTNHP1", 8) == 0) {
        /* Standalone v2.0+ .hmp file: entire file is a single HMBTNHP1 variant item */
        if (exe_size < 24u || exe_size > 64u * 1024u * 1024u) {
            fclose(exe);
            set_error(err_buf, err_cap, log, "invalid standalone HMBTNHP1 file size");
            return false;
        }
        pack_size = (size_t)exe_size;
        pack = malloc(pack_size);
        if (!pack) {
            fclose(exe);
            set_error(err_buf, err_cap, log, "out of memory reading HMP (%zu bytes)", pack_size);
            return false;
        }
        if (fseeko(exe, 0, SEEK_SET) != 0 || fread(pack, 1, pack_size, exe) != pack_size) {
            free(pack);
            fclose(exe);
            set_error(err_buf, err_cap, log, "cannot read standalone HMP payload");
            return false;
        }
        fclose(exe);
        exe = NULL;
        chosen_id = rd_u32(pack + 12);
        item_offset = 0;
        item_size = (uint32_t)pack_size;
    } else {
        /* Monolithic v1.x EXE with 16-byte HMBTNHPS footer */
        uint8_t footer[16];
        if (fseeko(exe, (off_t)(exe_size - 16u), SEEK_SET) != 0 ||
            fread(footer, 1, 16, exe) != 16) {
            fclose(exe);
            set_error(err_buf, err_cap, log, "cannot read HMBTNHPS footer");
            return false;
        }
        if (memcmp(footer, "HMBTNHPS", 8) != 0) {
            fclose(exe);
            set_error(err_buf, err_cap, log, "file has neither HMBTNHP1 header nor HMBTNHPS footer");
            return false;
        }
        pack_offset = rd_u64(footer + 8);
        const uint64_t footer_offset = exe_size - 16u;
        if (pack_offset >= footer_offset || footer_offset - pack_offset < 20u ||
            footer_offset - pack_offset > 64u * 1024u * 1024u) {
            fclose(exe);
            set_error(err_buf, err_cap, log, "invalid HMBTNHPS pack offset %" PRIu64, pack_offset);
            return false;
        }

        pack_size = (size_t)(footer_offset - pack_offset);
        pack = malloc(pack_size);
        if (!pack) {
            fclose(exe);
            set_error(err_buf, err_cap, log, "out of memory reading patch pack (%zu bytes)", pack_size);
            return false;
        }
        if (fseeko(exe, (off_t)pack_offset, SEEK_SET) != 0 ||
            fread(pack, 1, pack_size, exe) != pack_size) {
            free(pack);
            fclose(exe);
            set_error(err_buf, err_cap, log, "cannot read HMBTNHPS pack payload");
            return false;
        }
        fclose(exe);
        exe = NULL;

        const uint32_t variant_count = rd_u32(pack);
        if (variant_count == 0 || variant_count > MAX_PATCH_VARIANTS ||
            4u + (size_t)variant_count * 16u > pack_size) {
            free(pack);
            set_error(err_buf, err_cap, log, "invalid variant count %u in patch pack", variant_count);
            return false;
        }

        /* 2. Locate preferred variant (or fallback to first variant) */
        bool found_variant = false;
        for (uint32_t i = 0; i < variant_count; ++i) {
            const uint8_t *rec = pack + 4u + (size_t)i * 16u;
            const uint32_t vid = rd_u32(rec);
            const uint64_t ioff = rd_u64(rec + 4);
            const uint32_t isz = rd_u32(rec + 12);
            if (vid == preferred_variant_id || !found_variant) {
                chosen_id = vid;
                item_offset = ioff;
                item_size = isz;
                found_variant = true;
                if (vid == preferred_variant_id)
                    break;
            }
        }
        if (!found_variant || item_size < 24u || item_offset > pack_size ||
            item_size > pack_size - item_offset) {
            free(pack);
            set_error(err_buf, err_cap, log, "patch variant table range invalid");
            return false;
        }
    }

    const uint32_t pack_crc32 = hmbtn_crc32(pack, pack_size);

    const uint8_t *item = pack + item_offset;
    if (memcmp(item, "HMBTNHP1", 8) != 0) {
        free(pack);
        set_error(err_buf, err_cap, log, "missing HMBTNHP1 variant header");
        return false;
    }
    const uint32_t version = rd_u32(item + 8);
    const uint32_t emb_vid = rd_u32(item + 12);
    const uint32_t item_crc = rd_u32(item + 16);
    const uint32_t source_count = rd_u32(item + 20);
    if (version != 1u || emb_vid != chosen_id) {
        free(pack);
        set_error(err_buf, err_cap, log, "unsupported HMBTNHP1 header version=%u", version);
        return false;
    }
    if (hmbtn_crc32(item + 20u, item_size - 20u) != item_crc) {
        free(pack);
        set_error(err_buf, err_cap, log, "HMBTNHP1 variant CRC32 mismatch");
        return false;
    }
    if (source_count == 0 || source_count > MAX_PATCH_SOURCES) {
        free(pack);
        set_error(err_buf, err_cap, log, "invalid patch source count %u", source_count);
        return false;
    }

    const size_t sources_end = 24u + (size_t)source_count * SOURCE_RECORD_BYTES;
    if (sources_end + 12u > item_size) {
        free(pack);
        set_error(err_buf, err_cap, log, "patch source table truncated");
        return false;
    }
    PatchSource sources[MAX_PATCH_SOURCES];
    for (uint32_t i = 0; i < source_count; ++i) {
        const uint8_t *rec = item + 24u + (size_t)i * SOURCE_RECORD_BYTES;
        if (!safe_patch_name(rec, sources[i].name)) {
            free(pack);
            set_error(err_buf, err_cap, log, "invalid patch source name at index %u", i);
            return false;
        }
        sources[i].size = rd_u32(rec + 32);
        sources[i].sector_count = rd_u32(rec + 36);
        sources[i].sector_size = rd_u32(rec + 40);
        sources[i].crc32 = rd_u32(rec + 44);
        if (!valid_logical_size(sources[i].size, sources[i].sector_count) ||
            (sources[i].sector_size != 2048u && sources[i].sector_size != 2352u)) {
            free(pack);
            set_error(err_buf, err_cap, log, "invalid patch source metadata: %s", sources[i].name);
            return false;
        }
    }

    const uint64_t bundle_size = rd_u64(item + sources_end);
    const uint32_t target_table_size = rd_u32(item + sources_end + 8);
    const size_t target_table_off = sources_end + 12u;
    if (bundle_size == 0 || target_table_off + 12u > item_size ||
        memcmp(item + target_table_off, "HMBTNPK1", 8) != 0) {
        free(pack);
        set_error(err_buf, err_cap, log, "missing HMBTNPK1 target table");
        return false;
    }
    const uint32_t target_count = rd_u32(item + target_table_off + 8);
    if (target_count == 0 || target_count > MAX_PATCH_TARGETS ||
        target_table_size != 12u + target_count * TARGET_RECORD_BYTES ||
        target_table_off + target_table_size > item_size) {
        free(pack);
        set_error(err_buf, err_cap, log, "invalid HMBTNPK1 target table");
        return false;
    }

    PatchTarget targets[MAX_PATCH_TARGETS];
    uint64_t total_target_sectors = 0;
    for (uint32_t i = 0; i < target_count; ++i) {
        const uint8_t *rec = item + target_table_off + 12u + (size_t)i * TARGET_RECORD_BYTES;
        if (!safe_patch_name(rec, targets[i].name)) {
            free(pack);
            set_error(err_buf, err_cap, log, "invalid patch target name at index %u", i);
            return false;
        }
        targets[i].logical_lba = rd_u32(rec + 32);
        targets[i].target_size = rd_u32(rec + 36);
        targets[i].sector_count = rd_u32(rec + 40);
        targets[i].sector_size = rd_u32(rec + 44);
        targets[i].bundle_offset = rd_u32(rec + 48);
        targets[i].flags = rd_u32(rec + 52);
        if (!valid_logical_size(targets[i].target_size, targets[i].sector_count) ||
            (targets[i].sector_size != 2048u && targets[i].sector_size != 2352u) ||
            targets[i].flags != 0u) {
            free(pack);
            set_error(err_buf, err_cap, log, "invalid target metadata: %s", targets[i].name);
            return false;
        }
        total_target_sectors += targets[i].sector_count;
    }

    /* Populate out_layout right now so both cached and freshly built paths share it */
    out_layout->count = target_count;
    out_layout->variant_id = chosen_id;
    out_layout->pack_crc32 = pack_crc32;
    for (uint32_t i = 0; i < target_count; ++i) {
        memcpy(out_layout->names[i], targets[i].name, sizeof targets[i].name);
        out_layout->names[i][sizeof targets[i].name] = '\0';
        out_layout->assets[i] = (PenyuDiscAsset){
            .path = out_layout->names[i],
            .entry = { .lba = targets[i].logical_lba, .size = targets[i].target_size },
            .sector_count = targets[i].sector_count,
            .sector_size = targets[i].sector_size,
        };
    }

    /* 3. Fast path: cache matches EXE size + pack CRC32 + variant + all target files */
    if (check_cache_valid(cache_dir, exe_size, pack_offset, pack_crc32,
                          chosen_id, targets, target_count)) {
        free(pack);
        out_layout->from_cache = true;
        if (log) {
            fprintf(log, "HMBTN patcher: cache HIT (variant=%u, crc=%08x, %u targets)\n",
                    chosen_id, pack_crc32, target_count);
            fflush(log);
        }
        return true;
    }

    /* 4. Parse chunks and decompress literal stream */
    const size_t target_records_end = target_table_off + target_table_size;
    if (target_records_end + 4u > item_size) {
        free(pack);
        set_error(err_buf, err_cap, log, "chunk count truncated");
        return false;
    }
    const uint32_t chunk_count = rd_u32(item + target_records_end);
    const size_t chunks_off = target_records_end + 4u;
    const size_t chunks_end = chunks_off + (size_t)chunk_count * CHUNK_RECORD_BYTES;
    if (chunk_count == 0 || chunk_count > MAX_PATCH_CHUNKS || chunks_end + 12u > item_size) {
        free(pack);
        set_error(err_buf, err_cap, log, "invalid patch chunk table (%u chunks)", chunk_count);
        return false;
    }

    PatchChunk *chunks = malloc((size_t)chunk_count * sizeof *chunks);
    if (!chunks) {
        free(pack);
        set_error(err_buf, err_cap, log, "out of memory allocating chunks");
        return false;
    }
    uint64_t chunk_sector_sum = 0;
    uint64_t literal_sector_sum = 0;
    bool source_needed[MAX_PATCH_SOURCES] = {false};
    for (uint32_t i = 0; i < chunk_count; ++i) {
        const uint8_t *rec = item + chunks_off + (size_t)i * CHUNK_RECORD_BYTES;
        chunks[i].selector = rd_u32(rec);
        chunks[i].sector_count = rd_u32(rec + 4);
        chunks[i].source_sector = rd_u32(rec + 8);
        const uint32_t mode = chunks[i].selector & 0xffu;
        const uint32_t sidx = chunks[i].selector >> 8u;
        if (chunks[i].sector_count == 0) {
            free(chunks);
            free(pack);
            set_error(err_buf, err_cap, log, "zero-length patch chunk");
            return false;
        }
        if (mode == 0u) {
            if (sidx >= source_count ||
                (uint64_t)chunks[i].source_sector + chunks[i].sector_count > sources[sidx].sector_count) {
                free(chunks);
                free(pack);
                set_error(err_buf, err_cap, log, "copy chunk references out-of-range source");
                return false;
            }
            source_needed[sidx] = true;
        } else if (mode == 1u) {
            if (chunks[i].selector != 1u || chunks[i].source_sector != 0u) {
                free(chunks);
                free(pack);
                set_error(err_buf, err_cap, log, "malformed literal patch chunk");
                return false;
            }
            literal_sector_sum += chunks[i].sector_count;
        } else {
            free(chunks);
            free(pack);
            set_error(err_buf, err_cap, log, "unsupported patch chunk mode %u", mode);
            return false;
        }
        chunk_sector_sum += chunks[i].sector_count;
    }
    if (chunk_sector_sum != total_target_sectors) {
        free(chunks);
        free(pack);
        set_error(err_buf, err_cap, log, "chunk sector sum mismatch");
        return false;
    }

    const uint64_t literal_size = rd_u64(item + chunks_end);
    const uint32_t compressed_size = rd_u32(item + chunks_end + 8);
    const size_t literal_off = chunks_end + 12u;
    if (literal_size != literal_sector_sum * 2048u || literal_size > MAX_PATCH_LITERAL_BYTES ||
        compressed_size == 0 || literal_off + compressed_size != item_size) {
        free(chunks);
        free(pack);
        set_error(err_buf, err_cap, log, "invalid literal stream dimensions");
        return false;
    }

    if (progress)
        progress(progress_ctx, "DECOMPRESSING PATCH DATA...", 10);

    uint8_t *literals = literal_size > 0 ? malloc((size_t)literal_size) : NULL;
    if (literal_size > 0 && !literals) {
        free(chunks);
        free(pack);
        set_error(err_buf, err_cap, log, "out of memory for literals (%" PRIu64 " bytes)", literal_size);
        return false;
    }
    if (!hmbtn_zlib_decompress(item + literal_off, compressed_size, literals, (size_t)literal_size)) {
        free(literals);
        free(chunks);
        free(pack);
        set_error(err_buf, err_cap, log, "zlib decompression of patch literals failed");
        return false;
    }
    free(pack);
    pack = NULL;

    /* 5. Open and verify original retail disc sources from disc_dir */
    if (progress)
        progress(progress_ctx, "VERIFYING RETAIL DISC...", 25);

    uint8_t *copy_buf = malloc(COPY_BUF_BYTES);
    if (!copy_buf) {
        free(literals);
        free(chunks);
        set_error(err_buf, err_cap, log, "out of memory for copy buffer");
        return false;
    }

    PenyuDisc retail_disc = {0};
    FILE *retail_bin = find_and_open_disc_bin(disc_dir, &retail_disc, log);
    OpenSource open_sources[MAX_PATCH_SOURCES];
    memset(open_sources, 0, sizeof open_sources);
    bool ok = true;

    for (uint32_t i = 0; i < source_count; ++i) {
        if (!source_needed[i])
            continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", disc_dir, sources[i].name);
        FILE *f = fopen(path, "rb");
        if (f) {
            off_t flen = -1;
            if (fseeko(f, 0, SEEK_END) == 0)
                flen = ftello(f);
            if (flen > 0 && fseeko(f, 0, SEEK_SET) == 0) {
                open_sources[i] = (OpenSource){
                    .is_disc_bin = false,
                    .file = f,
                    .sector_size = sources[i].sector_size,
                    .logical_size = (uint64_t)flen,
                    .sector_count = sources[i].sector_count,
                };
            } else {
                fclose(f);
                f = NULL;
            }
        }
        if (!open_sources[i].file && retail_bin) {
            PenyuDiscEntry entry;
            if (penyu_disc_find(&retail_disc, sources[i].name, &entry)) {
                open_sources[i] = (OpenSource){
                    .is_disc_bin = true,
                    .file = retail_bin,
                    .disc_lba = entry.lba,
                    .sector_size = sources[i].sector_size,
                    .logical_size = entry.size,
                    .sector_count = sources[i].sector_count,
                };
            }
        }
        if (!open_sources[i].file) {
            set_error(err_buf, err_cap, log,
                      "missing retail source %s in %s (need disc.bin or extracted files)",
                      sources[i].name, disc_dir);
            ok = false;
            break;
        }
        if (!validate_open_source(&open_sources[i], &sources[i], copy_buf, COPY_BUF_BYTES)) {
            set_error(err_buf, err_cap, log,
                      "retail source CRC32 mismatch for %s (ensure USA retail disc)",
                      sources[i].name);
            ok = false;
            break;
        }
    }

    /* 6. Stream all patched targets into cache_dir */
    if (ok && !mkdir_p(cache_dir)) {
        set_error(err_buf, err_cap, log, "cannot create cache directory %s", cache_dir);
        ok = false;
    }

    if (ok) {
        if (progress)
            progress(progress_ctx, "APPLYING PATCH TO CACHE...", 45);

        uint32_t target_idx = 0;
        uint32_t target_rem = targets[0].sector_count;
        uint64_t target_written = 0;
        uint64_t target_out_size = targets[0].sector_size == 2352u
                                       ? (uint64_t)targets[0].sector_count * 2352u
                                       : (uint64_t)targets[0].target_size;
        uint64_t literal_cursor = 0;
        FILE *out_file = NULL;

        char out_path[512];
        snprintf(out_path, sizeof out_path, "%s/%s", cache_dir, targets[0].name);
        if (!ensure_parent_dir(out_path) || !(out_file = fopen(out_path, "wb"))) {
            set_error(err_buf, err_cap, log, "cannot create target file %s", out_path);
            ok = false;
        }

        uint64_t sectors_done = 0;
        for (uint32_t c = 0; ok && c < chunk_count; ++c) {
            const uint32_t mode = chunks[c].selector & 0xffu;
            const uint32_t sidx = chunks[c].selector >> 8u;
            uint32_t chunk_rem = chunks[c].sector_count;
            uint32_t chunk_off = 0;

            while (ok && chunk_rem > 0) {
                if (target_idx >= target_count) {
                    set_error(err_buf, err_cap, log, "chunk stream exceeded targets");
                    ok = false;
                    break;
                }
                const uint32_t take = chunk_rem < target_rem ? chunk_rem : target_rem;
                const uint32_t sec_sz = targets[target_idx].sector_size;
                uint64_t byte_count = (uint64_t)take * sec_sz;
                const uint64_t rem_bytes = target_out_size - target_written;
                if (byte_count > rem_bytes)
                    byte_count = rem_bytes;

                if (mode == 1u) {
                    if (sec_sz != 2048u || literal_cursor + (uint64_t)take * 2048u > literal_size) {
                        set_error(err_buf, err_cap, log, "literal bounds error during apply");
                        ok = false;
                        break;
                    }
                    if (fwrite(literals + literal_cursor, 1, (size_t)byte_count, out_file) != (size_t)byte_count) {
                        set_error(err_buf, err_cap, log, "write error on %s", targets[target_idx].name);
                        ok = false;
                        break;
                    }
                    literal_cursor += (uint64_t)take * 2048u;
                } else {
                    if (sources[sidx].sector_size != sec_sz) {
                        set_error(err_buf, err_cap, log, "sector size mismatch on %s", targets[target_idx].name);
                        ok = false;
                        break;
                    }
                    const uint32_t batch = (uint32_t)(COPY_BUF_BYTES / sec_sz);
                    uint32_t left_s = take;
                    uint32_t src_s = chunks[c].source_sector + chunk_off;
                    uint64_t left_b = byte_count;
                    while (left_s > 0 && left_b > 0) {
                        const uint32_t step_s = left_s < batch ? left_s : batch;
                        uint64_t step_b = (uint64_t)step_s * sec_sz;
                        if (step_b > left_b)
                            step_b = left_b;
                        if (!read_source_sectors(&open_sources[sidx], src_s, step_s, copy_buf, (size_t)step_b) ||
                            fwrite(copy_buf, 1, (size_t)step_b, out_file) != (size_t)step_b) {
                            set_error(err_buf, err_cap, log, "copy I/O error on %s", targets[target_idx].name);
                            ok = false;
                            break;
                        }
                        src_s += step_s;
                        left_s -= step_s;
                        left_b -= step_b;
                    }
                }

                target_written += byte_count;
                chunk_off += take;
                chunk_rem -= take;
                target_rem -= take;
                sectors_done += take;

                if (target_rem == 0) {
                    if (fclose(out_file) != 0 || target_written != target_out_size) {
                        out_file = NULL;
                        set_error(err_buf, err_cap, log, "target size mismatch on %s", targets[target_idx].name);
                        ok = false;
                        break;
                    }
                    out_file = NULL;
                    ++target_idx;
                    if (progress && total_target_sectors > 0) {
                        const unsigned pct = 45u + (unsigned)((sectors_done * 50u) / total_target_sectors);
                        progress(progress_ctx, "APPLYING PATCH TO CACHE...", pct);
                    }
                    if (target_idx < target_count) {
                        target_rem = targets[target_idx].sector_count;
                        target_written = 0;
                        target_out_size = targets[target_idx].sector_size == 2352u
                                              ? (uint64_t)targets[target_idx].sector_count * 2352u
                                              : (uint64_t)targets[target_idx].target_size;
                        snprintf(out_path, sizeof out_path, "%s/%s", cache_dir, targets[target_idx].name);
                        if (!ensure_parent_dir(out_path) || !(out_file = fopen(out_path, "wb"))) {
                            set_error(err_buf, err_cap, log, "cannot create target file %s", out_path);
                            ok = false;
                            break;
                        }
                    }
                }
            }
        }
        if (out_file)
            fclose(out_file);
        if (ok && (target_idx != target_count || literal_cursor != literal_size)) {
            set_error(err_buf, err_cap, log, "incomplete patch application");
            ok = false;
        }
    }

    for (uint32_t i = 0; i < source_count; ++i) {
        if (open_sources[i].file && !open_sources[i].is_disc_bin)
            fclose(open_sources[i].file);
    }
    if (retail_bin)
        fclose(retail_bin);
    free(copy_buf);
    free(literals);
    free(chunks);

    if (!ok)
        return false;

    if (!write_cache_state(cache_dir, exe_size, pack_offset, pack_crc32, chosen_id, target_count)) {
        set_error(err_buf, err_cap, log, "failed writing cache_state.txt");
        return false;
    }
    if (log) {
        fprintf(log, "HMBTN patcher: built cache successfully (variant=%u, crc=%08x, %u targets)\n",
                chosen_id, pack_crc32, target_count);
        fflush(log);
    }
    if (progress)
        progress(progress_ctx, "PATCH COMPLETE", 100);
    return true;
}
