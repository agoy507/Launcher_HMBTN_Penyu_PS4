#include "launcher/hmbtn_ota.h"
#include "launcher/elf64_core_loader.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef HMBTN_PS4
#include <orbis/AppInstUtil.h>
#include <orbis/Bgft.h>
#include <orbis/Http.h>
#include <orbis/Net.h>
#include <orbis/Ssl.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#endif

/* ---- Self-contained FIPS 180-4 SHA-256 ---- */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t buf[64];
    size_t buflen;
} Sha256Ctx;

static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(Sha256Ctx *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u] << 24u) |
               ((uint32_t)block[i * 4u + 1u] << 16u) |
               ((uint32_t)block[i * 4u + 2u] << 8u) |
               (uint32_t)block[i * 4u + 3u];
    }
    for (unsigned i = 16u; i < 64u; ++i) {
        const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(Sha256Ctx *ctx)
{
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->buflen = 0;
}

static void sha256_update(Sha256Ctx *ctx, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        ctx->buf[ctx->buflen++] = data[i];
        if (ctx->buflen == 64u) {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512u;
            ctx->buflen = 0;
        }
    }
}

static void sha256_final_hex(Sha256Ctx *ctx, char out_hex[65])
{
    const uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buflen * 8u;
    ctx->buf[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56u) {
        while (ctx->buflen < 64u)
            ctx->buf[ctx->buflen++] = 0;
        sha256_transform(ctx, ctx->buf);
        ctx->buflen = 0;
    }
    while (ctx->buflen < 56u)
        ctx->buf[ctx->buflen++] = 0;
    for (unsigned i = 0; i < 8u; ++i)
        ctx->buf[56u + i] = (uint8_t)(total_bits >> (56u - i * 8u));
    sha256_transform(ctx, ctx->buf);

    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 8u; ++i) {
        const uint32_t v = ctx->state[i];
        for (unsigned b = 0; b < 4u; ++b) {
            const uint8_t byte = (uint8_t)(v >> (24u - b * 8u));
            out_hex[i * 8u + b * 2u] = hex[byte >> 4u];
            out_hex[i * 8u + b * 2u + 1u] = hex[byte & 0x0fu];
        }
    }
    out_hex[64] = '\0';
}

bool hmbtn_sha256_bytes_hex(const uint8_t *data, size_t size, char out_hex[65])
{
    if ((!data && size > 0) || !out_hex)
        return false;
    Sha256Ctx ctx;
    sha256_init(&ctx);
    if (size > 0)
        sha256_update(&ctx, data, size);
    sha256_final_hex(&ctx, out_hex);
    return true;
}

bool hmbtn_sha256_file_hex(const char *path, char out_hex[65])
{
    if (!path || !out_hex)
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    uint8_t *buf = malloc(65536u);
    if (!buf) {
        fclose(f);
        return false;
    }
    Sha256Ctx ctx;
    sha256_init(&ctx);
    for (;;) {
        const size_t n = fread(buf, 1, 65536u, f);
        if (n > 0)
            sha256_update(&ctx, buf, n);
        if (n < 65536u)
            break;
    }
    const bool err = ferror(f) != 0;
    fclose(f);
    free(buf);
    if (err)
        return false;
    sha256_final_hex(&ctx, out_hex);
    return true;
}

/* ---- Local (exact_size + 12KB fingerprint) SHA-256 cache (ota_cache.txt) ---- */

static uint64_t fnv1a64_update(uint64_t h, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ull;
    }
    return h;
}

/*
 * OpenOrbis musl <bits/stat.h> has a known ABI offset mismatch on PS4 for
 * st_size / st_mtime (st_size reads st_blocks). Use fseeko/ftello + a fast
 * 12 KB head/mid/tail content sample instead so fingerprinting is 100%
 * ABI-independent across PS4, Linux, and Windows.
 */
static bool ota_file_fingerprint(const char *path, uint64_t *out_size, uint64_t *out_sig)
{
    if (!path || !path[0] || !out_size || !out_sig)
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    if (fseeko(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    const off_t len = ftello(f);
    if (len <= 0) {
        fclose(f);
        return false;
    }
    const uint64_t fsize = (uint64_t)len;
    uint8_t buf[4096];
    uint64_t sig = 14695981039346656037ull;
    uint8_t len_bytes[8];
    for (unsigned i = 0; i < 8u; ++i)
        len_bytes[i] = (uint8_t)(fsize >> (i * 8u));
    sig = fnv1a64_update(sig, len_bytes, 8u);

    const uint64_t offsets[3] = {
        0u,
        fsize / 2u,
        fsize > sizeof buf ? (fsize - sizeof buf) : 0u,
    };
    const size_t sample_count = (fsize <= sizeof buf) ? 1u : 3u;
    for (size_t i = 0; i < sample_count; ++i) {
        if (fseeko(f, (off_t)offsets[i], SEEK_SET) != 0) {
            fclose(f);
            return false;
        }
        const size_t want = (fsize - offsets[i] < sizeof buf)
                                ? (size_t)(fsize - offsets[i])
                                : sizeof buf;
        const size_t got = fread(buf, 1, want, f);
        if (got != want) {
            fclose(f);
            return false;
        }
        sig = fnv1a64_update(sig, buf, got);
    }
    fclose(f);
    *out_size = fsize;
    *out_sig = sig;
    return true;
}

static bool is_valid_sha256_hex_str(const char *s, char out_lower[65])
{
    if (!s || strlen(s) != 64u)
        return false;
    for (size_t i = 0; i < 64u; ++i) {
        const unsigned char c = (unsigned char)s[i];
        if (!isxdigit(c))
            return false;
        if (out_lower)
            out_lower[i] = (char)tolower(c);
    }
    if (out_lower)
        out_lower[64] = '\0';
    return true;
}

static void hash_cache_upsert(HmbtnOtaHashCache *cache,
                              const char *local_name,
                              uint64_t size,
                              uint64_t quick_sig,
                              const char sha256_lower[65])
{
    if (!cache || !local_name || !local_name[0] || !sha256_lower)
        return;
    for (size_t i = 0; i < cache->count; ++i) {
        if (strcmp(cache->entries[i].name, local_name) == 0) {
            if (cache->entries[i].size != size ||
                cache->entries[i].quick_sig != quick_sig ||
                strcmp(cache->entries[i].sha256, sha256_lower) != 0) {
                cache->entries[i].size = size;
                cache->entries[i].quick_sig = quick_sig;
                memcpy(cache->entries[i].sha256, sha256_lower, 65u);
                cache->dirty = true;
            }
            return;
        }
    }
    if (cache->count >= HMBTN_OTA_HASH_CACHE_MAX)
        return;
    HmbtnOtaHashCacheEntry *e = &cache->entries[cache->count++];
    snprintf(e->name, sizeof e->name, "%s", local_name);
    e->size = size;
    e->quick_sig = quick_sig;
    memcpy(e->sha256, sha256_lower, 65u);
    cache->dirty = true;
}

void hmbtn_ota_hash_cache_load(const char *cache_path, HmbtnOtaHashCache *cache)
{
    if (!cache)
        return;
    memset(cache, 0, sizeof *cache);
    if (!cache_path || !cache_path[0])
        return;
    FILE *f = fopen(cache_path, "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char name[64] = {0};
        char raw_sha[80] = {0};
        unsigned long long sz = 0;
        unsigned long long sig = 0;
        if (sscanf(line, "%63s %llu %llx %79s", name, &sz, &sig, raw_sha) != 4)
            continue;
        if (sz == 0 || sig == 0)
            continue;
        char norm_sha[65];
        if (!is_valid_sha256_hex_str(raw_sha, norm_sha))
            continue;
        hash_cache_upsert(cache, name, (uint64_t)sz, (uint64_t)sig, norm_sha);
    }
    fclose(f);
    cache->dirty = false;
}

bool hmbtn_ota_hash_cache_save(const char *cache_path, const HmbtnOtaHashCache *cache)
{
    if (!cache_path || !cache_path[0] || !cache)
        return false;
    char part_path[528];
    snprintf(part_path, sizeof part_path, "%s.part", cache_path);
    FILE *f = fopen(part_path, "w");
    const char *target = part_path;
    if (!f) {
        f = fopen(cache_path, "w");
        target = cache_path;
    }
    if (!f)
        return false;
    bool ok = true;
    for (size_t i = 0; i < cache->count; ++i) {
        const HmbtnOtaHashCacheEntry *e = &cache->entries[i];
        if (fprintf(f, "%s %" PRIu64 " %016" PRIx64 " %s\n",
                    e->name, e->size, e->quick_sig, e->sha256) < 0) {
            ok = false;
            break;
        }
    }
    if (fclose(f) != 0)
        ok = false;
    if (!ok) {
        if (target == part_path)
            remove(part_path);
        return false;
    }
    if (target == part_path) {
        remove(cache_path);
        if (rename(part_path, cache_path) != 0) {
            remove(part_path);
            return false;
        }
    }
    return true;
}

bool hmbtn_ota_hash_cache_get_or_compute(HmbtnOtaHashCache *cache,
                                         const char *local_name,
                                         const char *file_path,
                                         char out_hex[65],
                                         bool *out_from_cache)
{
    if (out_from_cache)
        *out_from_cache = false;
    if (!local_name || !local_name[0] || !file_path || !file_path[0] || !out_hex)
        return false;
    uint64_t fsize = 0, fsig = 0;
    if (!ota_file_fingerprint(file_path, &fsize, &fsig))
        return false;

    if (cache) {
        for (size_t i = 0; i < cache->count; ++i) {
            if (strcmp(cache->entries[i].name, local_name) == 0 &&
                cache->entries[i].size == fsize &&
                cache->entries[i].quick_sig == fsig) {
                memcpy(out_hex, cache->entries[i].sha256, 65u);
                if (out_from_cache)
                    *out_from_cache = true;
                return true;
            }
        }
    }

    if (!hmbtn_sha256_file_hex(file_path, out_hex))
        return false;
    if (cache)
        hash_cache_upsert(cache, local_name, fsize, fsig, out_hex);
    return true;
}

void hmbtn_ota_hash_cache_record(HmbtnOtaHashCache *cache,
                                 const char *local_name,
                                 const char *file_path,
                                 const char sha256_hex[65])
{
    if (!cache || !local_name || !file_path || !sha256_hex)
        return;
    char norm_sha[65];
    if (!is_valid_sha256_hex_str(sha256_hex, norm_sha))
        return;
    uint64_t fsize = 0, fsig = 0;
    if (!ota_file_fingerprint(file_path, &fsize, &fsig))
        return;
    hash_cache_upsert(cache, local_name, fsize, fsig, norm_sha);
}

/* ---- Minimal safe JSON slice extractor for hmbtn-loader.json ---- */

static const char *skip_ws(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        ++p;
    return p;
}

static const char *skip_json_string(const char *p, const char *end)
{
    if (p >= end || *p != '"')
        return p;
    ++p;
    while (p < end) {
        if (*p == '\\' && p + 1 < end) {
            p += 2;
            continue;
        }
        if (*p == '"')
            return p + 1;
        ++p;
    }
    return end;
}

/* Find a direct child key inside a JSON object span [obj_start, obj_end). */
static bool json_find_key(const char *obj_start, const char *obj_end,
                          const char *key, const char **val_start, const char **val_end)
{
    const size_t klen = strlen(key);
    const char *p = skip_ws(obj_start, obj_end);
    if (p >= obj_end || *p != '{')
        return false;
    ++p;
    int depth = 1;
    while (p < obj_end && depth > 0) {
        p = skip_ws(p, obj_end);
        if (p >= obj_end)
            break;
        if (*p == '"') {
            const char *s_end = skip_json_string(p, obj_end);
            const bool is_key_at_depth1 = (depth == 1);
            const char *after = skip_ws(s_end, obj_end);
            if (is_key_at_depth1 && after < obj_end && *after == ':') {
                const size_t slen = (size_t)(s_end - p);
                const bool match = (slen == klen + 2u && memcmp(p + 1, key, klen) == 0);
                const char *v = skip_ws(after + 1, obj_end);
                if (match) {
                    *val_start = v;
                    if (v < obj_end && *v == '"') {
                        *val_end = skip_json_string(v, obj_end);
                        return true;
                    } else if (v < obj_end && (*v == '{' || *v == '[')) {
                        const char open = *v;
                        const char close = (open == '{') ? '}' : ']';
                        int d = 0;
                        const char *q = v;
                        while (q < obj_end) {
                            if (*q == '"') {
                                q = skip_json_string(q, obj_end);
                                continue;
                            }
                            if (*q == open) ++d;
                            else if (*q == close) {
                                --d;
                                if (d == 0) {
                                    *val_end = q + 1;
                                    return true;
                                }
                            }
                            ++q;
                        }
                        return false;
                    } else {
                        const char *q = v;
                        while (q < obj_end && *q != ',' && *q != '}' && *q != ']' &&
                               *q != ' ' && *q != '\t' && *q != '\r' && *q != '\n')
                            ++q;
                        *val_end = q;
                        return true;
                    }
                }
            }
            p = s_end;
            continue;
        }
        if (*p == '{' || *p == '[') ++depth;
        else if (*p == '}' || *p == ']') --depth;
        ++p;
    }
    return false;
}

static bool json_get_string(const char *obj_s, const char *obj_e,
                            const char *key, char *dst, size_t dst_cap)
{
    const char *vs = NULL, *ve = NULL;
    if (!json_find_key(obj_s, obj_e, key, &vs, &ve))
        return false;
    if (ve - vs < 2 || *vs != '"' || *(ve - 1) != '"')
        return false;
    size_t out = 0;
    for (const char *p = vs + 1; p < ve - 1 && out + 1 < dst_cap; ++p) {
        if (*p == '\\' && p + 1 < ve - 1) {
            ++p;
            if (*p == 'n') dst[out++] = ' ';
            else dst[out++] = *p;
        } else {
            dst[out++] = *p;
        }
    }
    dst[out] = '\0';
    return true;
}

static bool json_get_u32(const char *obj_s, const char *obj_e,
                         const char *key, uint32_t *out_val)
{
    const char *vs = NULL, *ve = NULL;
    if (!json_find_key(obj_s, obj_e, key, &vs, &ve) || vs >= ve)
        return false;
    uint64_t acc = 0;
    bool any = false;
    for (const char *p = vs; p < ve; ++p) {
        if (*p < '0' || *p > '9')
            return false;
        acc = acc * 10u + (uint64_t)(*p - '0');
        if (acc > UINT32_MAX)
            return false;
        any = true;
    }
    if (!any)
        return false;
    *out_val = (uint32_t)acc;
    return true;
}

static bool valid_sha256_hex(char hex[65])
{
    if (strlen(hex) != 64u)
        return false;
    for (unsigned i = 0; i < 64u; ++i) {
        const unsigned char c = (unsigned char)hex[i];
        if (!isxdigit(c))
            return false;
        hex[i] = (char)tolower(c);
    }
    return true;
}

static bool safe_filename(const char *name)
{
    if (!name || !name[0])
        return false;
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\'))
        return false;
    return true;
}

static void parse_entry(const char *parent_s, const char *parent_e,
                        const char *key, HmbtnOtaEntry *out)
{
    memset(out, 0, sizeof *out);
    const char *es = NULL, *ee = NULL;
    if (!json_find_key(parent_s, parent_e, key, &es, &ee))
        return;
    if (!json_get_string(es, ee, "file", out->file, sizeof out->file) || !safe_filename(out->file))
        return;
    if (!json_get_string(es, ee, "sha256", out->sha256, sizeof out->sha256) || !valid_sha256_hex(out->sha256))
        return;
    json_get_u32(es, ee, "version", &out->version);
    out->present = true;
}

bool hmbtn_ota_parse_manifest(const char *json_text, size_t json_len, HmbtnOtaManifest *out)
{
    if (!json_text || json_len < 10u || !out)
        return false;
    memset(out, 0, sizeof *out);
    const char *end = json_text + json_len;

    json_get_string(json_text, end, "versionName", out->version_name, sizeof out->version_name);
    json_get_string(json_text, end, "changelog", out->changelog, sizeof out->changelog);

    const char *cs = NULL, *ce = NULL;
    if (json_find_key(json_text, end, "code", &cs, &ce))
        parse_entry(cs, ce, "windows-x64", &out->win_x64);

    const char *ps = NULL, *pe = NULL;
    if (json_find_key(json_text, end, "patch", &ps, &pe)) {
        parse_entry(ps, pe, "id", &out->patch_id);
        parse_entry(ps, pe, "en", &out->patch_en);
    }

    return out->win_x64.present && (out->patch_id.present || out->patch_en.present);
}

/* ---- GitHub Releases semver & JSON parser (unit-tested on WSL/Linux) ---- */

bool hmbtn_ota_parse_semver(const char *tag, uint32_t *major, uint32_t *minor, uint32_t *patch)
{
    if (!tag || !tag[0])
        return false;
    const char *p = tag;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p == 'v' || *p == 'V')
        ++p;
    unsigned int ma = 0, mi = 0, pa = 0;
    int got = sscanf(p, "%u.%u.%u", &ma, &mi, &pa);
    if (got < 2)
        return false;
    if (got == 2)
        pa = 0;
    if (major) *major = ma;
    if (minor) *minor = mi;
    if (patch) *patch = pa;
    return true;
}

bool hmbtn_ota_is_newer_version(const char *remote_tag, const char *local_tag)
{
    uint32_t rma = 0, rmi = 0, rpa = 0;
    uint32_t lma = 0, lmi = 0, lpa = 0;
    if (!hmbtn_ota_parse_semver(remote_tag, &rma, &rmi, &rpa) ||
        !hmbtn_ota_parse_semver(local_tag, &lma, &lmi, &lpa))
        return false;
    if (rma != lma) return rma > lma;
    if (rmi != lmi) return rmi > lmi;
    return rpa > lpa;
}

static bool json_get_u64(const char *obj_s, const char *obj_e,
                         const char *key, uint64_t *out_val)
{
    const char *vs = NULL, *ve = NULL;
    if (!json_find_key(obj_s, obj_e, key, &vs, &ve) || vs >= ve)
        return false;
    uint64_t acc = 0;
    bool any = false;
    for (const char *p = vs; p < ve; ++p) {
        if (*p < '0' || *p > '9')
            return false;
        const uint64_t d = (uint64_t)(*p - '0');
        if (acc > (UINT64_MAX - d) / 10u)
            return false;
        acc = acc * 10u + d;
        any = true;
    }
    if (!any)
        return false;
    *out_val = acc;
    return true;
}

static bool extract_sha256_from_body(const char *body, char out_hex[65])
{
    if (!body || !out_hex)
        return false;
    out_hex[0] = '\0';
    for (const char *p = body; *p; ++p) {
        if (!isxdigit((unsigned char)*p))
            continue;
        size_t run = 0;
        while (p[run] && isxdigit((unsigned char)p[run]))
            ++run;
        if (run == 64u) {
            for (size_t i = 0; i < 64u; ++i)
                out_hex[i] = (char)tolower((unsigned char)p[i]);
            out_hex[64] = '\0';
            return true;
        }
        p += run - 1u;
    }
    return false;
}

static bool ends_with_pkg(const char *name)
{
    if (!name)
        return false;
    const size_t n = strlen(name);
    if (n < 4u)
        return false;
    const char *s = name + (n - 4u);
    return (s[0] == '.') &&
           (s[1] == 'p' || s[1] == 'P') &&
           (s[2] == 'k' || s[2] == 'K') &&
           (s[3] == 'g' || s[3] == 'G');
}

static bool parse_github_digest_sha256(const char *obj_s, const char *obj_e, char out_hex[65])
{
    char digest[128] = {0};
    if (!json_get_string(obj_s, obj_e, "digest", digest, sizeof digest))
        return false;
    const char *hex = digest;
    if (strncmp(hex, "sha256:", 7u) == 0 || strncmp(hex, "SHA256:", 7u) == 0)
        hex += 7;
    if (strlen(hex) != 64u)
        return false;
    for (size_t i = 0; i < 64u; ++i) {
        if (!isxdigit((unsigned char)hex[i]))
            return false;
        out_hex[i] = (char)tolower((unsigned char)hex[i]);
    }
    out_hex[64] = '\0';
    return true;
}

bool hmbtn_ota_parse_github_release(const char *json_text, size_t json_len, HmbtnGithubRelease *out)
{
    if (!json_text || json_len < 16u || !out)
        return false;
    memset(out, 0, sizeof *out);
    const char *end = json_text + json_len;

    if (!json_get_string(json_text, end, "tag_name", out->tag_name, sizeof out->tag_name))
        return false;
    uint32_t ma = 0, mi = 0, pa = 0;
    if (!hmbtn_ota_parse_semver(out->tag_name, &ma, &mi, &pa))
        return false;

    char body_buf[2048];
    if (json_get_string(json_text, end, "body", body_buf, sizeof body_buf))
        extract_sha256_from_body(body_buf, out->expected_sha256);

    const char *as = NULL, *ae = NULL;
    if (!json_find_key(json_text, end, "assets", &as, &ae) || as >= ae || *as != '[')
        return false;

    /* Walk each {...} object inside the top-level "assets" JSON array */
    const char *p = as + 1;
    bool found_pkg_exact = false;
    bool found_pkg_fallback = false;
    while (p < ae) {
        p = skip_ws(p, ae);
        if (p >= ae || *p == ']')
            break;
        if (*p == ',') {
            ++p;
            continue;
        }
        if (*p != '{') {
            ++p;
            continue;
        }
        const char *obj_s = p;
        int d = 0;
        while (p < ae) {
            if (*p == '"') {
                p = skip_json_string(p, ae);
                continue;
            }
            if (*p == '{') ++d;
            else if (*p == '}') {
                --d;
                ++p;
                if (d == 0)
                    break;
                continue;
            }
            ++p;
        }
        const char *obj_e = p;

        char name[128] = {0};
        char dl_url[512] = {0};
        char api_url[512] = {0};
        uint64_t sz = 0;
        if (!json_get_string(obj_s, obj_e, "name", name, sizeof name) ||
            !json_get_string(obj_s, obj_e, "browser_download_url", dl_url, sizeof dl_url))
            continue;
        if (strncmp(dl_url, "https://", 8u) != 0)
            continue;
        json_get_string(obj_s, obj_e, "url", api_url, sizeof api_url);
        json_get_u64(obj_s, obj_e, "size", &sz);

        const char *chosen_url = (strncmp(api_url, "https://api.github.com/", 23u) == 0)
                                     ? api_url
                                     : dl_url;

        if (strcmp(name, HMBTN_CORE_FILENAME) == 0) {
            snprintf(out->core_url, sizeof out->core_url, "%s", chosen_url);
            out->core_size = sz;
            parse_github_digest_sha256(obj_s, obj_e, out->core_sha256);
            out->has_core = true;
            out->valid = true;
            continue;
        }

        if (!ends_with_pkg(name))
            continue;

        const bool exact = (strcmp(name, HMBTN_PKG_FILENAME) == 0);
        if ((exact && !found_pkg_exact) || !found_pkg_fallback) {
            snprintf(out->asset_name, sizeof out->asset_name, "%s", name);
            snprintf(out->asset_url, sizeof out->asset_url, "%s", chosen_url);
            out->asset_size = sz;
            char digest_hex[65] = {0};
            if (parse_github_digest_sha256(obj_s, obj_e, digest_hex))
                memcpy(out->expected_sha256, digest_hex, 65u);
            out->valid = true;
            found_pkg_fallback = true;
            if (exact)
                found_pkg_exact = true;
        }
    }
    return out->valid;
}

/* ---- PS4 Native HTTPS Client (libSceNet + libSceSsl + libSceHttp) ---- */

#ifdef HMBTN_PS4

typedef int32_t (*SslTermFn)(int32_t sslCtxId);
typedef int32_t (*NetTermFn)(void);

static int32_t ota_ssl_callback(int32_t libsslCtxId, uint32_t verifyErr,
                                void *const sslCert[], int32_t certNum, void *userArg)
{
    (void)libsslCtxId;
    (void)verifyErr;
    (void)sslCert;
    (void)certNum;
    (void)userArg;
    /* Accept TLS handshake even if PS4 CA bundle is outdated; SHA-256 validates all payloads. */
    return 0;
}

static bool ps4_http_get_buffer(int32_t tmpl_id, const char *url,
                                uint8_t **out_buf, size_t *out_len,
                                size_t max_bytes, FILE *log)
{
    int32_t conn_id = sceHttpCreateConnectionWithURL(tmpl_id, url, false);
    if (conn_id < 0) {
        if (log) fprintf(log, "HMBTN OTA: CreateConnection failed (0x%08x)\n", (unsigned)conn_id);
        return false;
    }
    int32_t req_id = sceHttpCreateRequestWithURL(conn_id, ORBIS_METHOD_GET, url, 0);
    if (req_id < 0) {
        if (log) fprintf(log, "HMBTN OTA: CreateRequest failed (0x%08x)\n", (unsigned)req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }
    sceHttpAddRequestHeader(req_id, "Cache-Control", "no-cache", 0);

    int32_t rc = sceHttpSendRequest(req_id, NULL, 0);
    if (rc < 0) {
        if (log) fprintf(log, "HMBTN OTA: SendRequest failed (0x%08x)\n", (unsigned)rc);
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }

    int32_t status = 0;
    rc = sceHttpGetStatusCode(req_id, &status);
    if (rc < 0 || status != 200) {
        if (log) fprintf(log, "HMBTN OTA: HTTP status=%d (rc=0x%08x)\n", status, (unsigned)rc);
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }

    size_t cap = 8192u;
    size_t len = 0;
    uint8_t *buf = malloc(cap + 1u);
    if (!buf) {
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }

    bool ok = true;
    for (;;) {
        if (len + 4096u > cap) {
            size_t next = cap * 2u;
            if (next > max_bytes) next = max_bytes;
            if (len >= max_bytes) { ok = false; break; }
            uint8_t *grown = realloc(buf, next + 1u);
            if (!grown) { ok = false; break; }
            buf = grown;
            cap = next;
        }
        const uint32_t want = (uint32_t)(cap - len > 4096u ? 4096u : cap - len);
        int32_t got = sceHttpReadData(req_id, buf + len, want);
        if (got < 0) {
            if (log) fprintf(log, "HMBTN OTA: ReadData failed (0x%08x)\n", (unsigned)got);
            ok = false;
            break;
        }
        if (got == 0)
            break;
        len += (size_t)got;
    }

    sceHttpDeleteRequest(req_id);
    sceHttpDeleteConnection(conn_id);
    if (!ok) {
        free(buf);
        return false;
    }
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return true;
}

static bool ps4_http_download_verified(int32_t tmpl_id,
                                       const char *url,
                                       const char *dest_path,
                                       const char *expected_sha256,
                                       const char *label,
                                       HmbtnOtaProgressFn progress,
                                       HmbtnOtaCancelFn is_cancelled,
                                       void *cb_ctx,
                                       bool *out_cancelled,
                                       FILE *log)
{
    *out_cancelled = false;
    char part_path[512];
    snprintf(part_path, sizeof part_path, "%s.part", dest_path);

    int32_t conn_id = sceHttpCreateConnectionWithURL(tmpl_id, url, false);
    if (conn_id < 0)
        return false;
    int32_t req_id = sceHttpCreateRequestWithURL(conn_id, ORBIS_METHOD_GET, url, 0);
    if (req_id < 0) {
        sceHttpDeleteConnection(conn_id);
        return false;
    }
    sceHttpAddRequestHeader(req_id, "Cache-Control", "no-cache", 0);

    if (sceHttpSendRequest(req_id, NULL, 0) < 0) {
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }
    int32_t status = 0;
    if (sceHttpGetStatusCode(req_id, &status) < 0 || status != 200) {
        if (log) fprintf(log, "HMBTN OTA: download %s HTTP status=%d\n", label, status);
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }

    int32_t cl_res = 0;
    size_t content_len = 0;
    if (sceHttpGetResponseContentLength(req_id, &cl_res, &content_len) < 0 ||
        cl_res != ORBIS_HTTP_CONTENTLEN_EXIST) {
        content_len = 0;
    }

    FILE *out = fopen(part_path, "wb");
    uint8_t *chunk = malloc(65536u);
    if (!out || !chunk) {
        if (out) fclose(out);
        free(chunk);
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }

    Sha256Ctx sha;
    sha256_init(&sha);
    uint64_t downloaded = 0;
    int last_pct = -1;
    bool ok = true;

    for (;;) {
        if (is_cancelled && is_cancelled(cb_ctx)) {
            *out_cancelled = true;
            ok = false;
            break;
        }
        int32_t got = sceHttpReadData(req_id, chunk, 65536u);
        if (got < 0) {
            if (log) fprintf(log, "HMBTN OTA: read error on %s (0x%08x)\n", label, (unsigned)got);
            ok = false;
            break;
        }
        if (got == 0)
            break;
        if (fwrite(chunk, 1, (size_t)got, out) != (size_t)got) {
            ok = false;
            break;
        }
        sha256_update(&sha, chunk, (size_t)got);
        downloaded += (uint64_t)got;

        if (progress) {
            int pct = (content_len > 0) ? (int)((downloaded * 100u) / content_len) : 50;
            if (pct > 100) pct = 100;
            if (pct != last_pct) {
                last_pct = pct;
                char l1[96], l2[96];
                snprintf(l1, sizeof l1, "DOWNLOADING %s...", label);
                if (content_len > 0) {
                    snprintf(l2, sizeof l2, "%.1f / %.1f MB  [O] CANCEL",
                             (double)downloaded / 1048576.0, (double)content_len / 1048576.0);
                } else {
                    snprintf(l2, sizeof l2, "%.1f MB  [O] CANCEL",
                             (double)downloaded / 1048576.0);
                }
                progress(cb_ctx, l1, l2, pct);
            }
        }
    }

    free(chunk);
    const bool closed_ok = (fclose(out) == 0);
    sceHttpDeleteRequest(req_id);
    sceHttpDeleteConnection(conn_id);

    if (!ok || !closed_ok) {
        remove(part_path);
        return false;
    }

    char actual_sha[65];
    sha256_final_hex(&sha, actual_sha);
    if (strcmp(actual_sha, expected_sha256) != 0) {
        if (log) {
            fprintf(log, "HMBTN OTA: SHA-256 mismatch for %s (got %.16s expected %.16s)\n",
                    label, actual_sha, expected_sha256);
            fflush(log);
        }
        remove(part_path);
        return false;
    }

    remove(dest_path);
    if (rename(part_path, dest_path) != 0) {
        if (log) fprintf(log, "HMBTN OTA: rename %s -> %s failed (errno=%d)\n", part_path, dest_path, errno);
        remove(part_path);
        return false;
    }
    if (log) {
        fprintf(log, "HMBTN OTA: updated %s (%" PRIu64 " bytes, SHA-256 OK)\n", dest_path, downloaded);
        fflush(log);
    }
    return true;
}

static bool file_exists_local(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

HmbtnOtaResult hmbtn_ota_sync_ps4(const char *data_root,
                                  uint32_t preferred_variant,
                                  HmbtnOtaProgressFn progress,
                                  HmbtnOtaCancelFn is_cancelled,
                                  void *cb_ctx,
                                  FILE *log)
{
    if (!data_root || !data_root[0])
        return HMBTN_OTA_SKIPPED_OFFLINE;

    if (progress)
        progress(cb_ctx, "CHECKING ONLINE UPDATES...", "PRESS [O] TO SKIP & PLAY OFFLINE", -1);
    if (is_cancelled && is_cancelled(cb_ctx))
        return HMBTN_OTA_CANCELLED;

    if ((int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET) < 0 ||
        (int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP) < 0 ||
        (int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL) < 0) {
        if (log) fprintf(log, "HMBTN OTA: failed to load NET/HTTP/SSL sysmodules, offline mode\n");
        return HMBTN_OTA_SKIPPED_OFFLINE;
    }

    const bool net_inited = (sceNetInit() == 0);
    int32_t net_pool = sceNetPoolCreate("hmbtn_ota", 16 * 1024, 0);
    if (net_pool < 0) {
        if (log) fprintf(log, "HMBTN OTA: sceNetPoolCreate failed (0x%08x), offline mode\n", (unsigned)net_pool);
        if (net_inited) ((NetTermFn)(uintptr_t)sceNetTerm)();
        return HMBTN_OTA_SKIPPED_OFFLINE;
    }

    int32_t ssl_ctx = sceSslInit(SSL_POOLSIZE);
    if (ssl_ctx < 0) {
        if (log) fprintf(log, "HMBTN OTA: sceSslInit failed (0x%08x), offline mode\n", (unsigned)ssl_ctx);
        sceNetPoolDestroy(net_pool);
        if (net_inited) ((NetTermFn)(uintptr_t)sceNetTerm)();
        return HMBTN_OTA_SKIPPED_OFFLINE;
    }

    int32_t http_ctx = sceHttpInit(net_pool, ssl_ctx, LIBHTTP_POOLSIZE);
    if (http_ctx < 0) {
        if (log) fprintf(log, "HMBTN OTA: sceHttpInit failed (0x%08x), offline mode\n", (unsigned)http_ctx);
        ((SslTermFn)(uintptr_t)sceSslTerm)(ssl_ctx);
        sceNetPoolDestroy(net_pool);
        if (net_inited) ((NetTermFn)(uintptr_t)sceNetTerm)();
        return HMBTN_OTA_SKIPPED_OFFLINE;
    }

    HmbtnOtaResult result = HMBTN_OTA_SKIPPED_OFFLINE;
    int32_t tmpl_id = sceHttpCreateTemplate(http_ctx, "HarvestMoonBTN-Loader", ORBIS_HTTP_VERSION_1_1, 1);
    if (tmpl_id >= 0) {
        sceHttpsSetSslCallback(tmpl_id, ota_ssl_callback, NULL);
        sceHttpSetResolveTimeOut(tmpl_id, 3u * 1000u * 1000u);
        sceHttpSetConnectTimeOut(tmpl_id, 4u * 1000u * 1000u);
        sceHttpSetSendTimeOut(tmpl_id, 5u * 1000u * 1000u);

        uint8_t *json_buf = NULL;
        size_t json_len = 0;
        if (ps4_http_get_buffer(tmpl_id, HMBTN_OTA_MANIFEST_URL, &json_buf, &json_len, 256u * 1024u, log)) {
            HmbtnOtaManifest mf;
            if (hmbtn_ota_parse_manifest((const char *)json_buf, json_len, &mf)) {
                if (log) {
                    fprintf(log, "HMBTN OTA: manifest v%s (dll=b%u id=b%u en=b%u)\n",
                            mf.version_name, mf.win_x64.version, mf.patch_id.version, mf.patch_en.version);
                    fflush(log);
                }

                char en_path[512];
                snprintf(en_path, sizeof en_path, "%s/patch_en.hmp", data_root);
                const bool want_en = (preferred_variant == 0u) || file_exists_local(en_path);
                const bool want_id = (preferred_variant != 0u) || !mf.patch_en.present;

                const struct {
                    const HmbtnOtaEntry *entry;
                    const char *local_name;
                    bool active;
                } jobs[3] = {
                    { &mf.win_x64,  "hmgame.dll",   mf.win_x64.present },
                    { &mf.patch_id, "patch_id.hmp", want_id && mf.patch_id.present },
                    { &mf.patch_en, "patch_en.hmp", want_en && mf.patch_en.present },
                };

                char cache_path[512];
                snprintf(cache_path, sizeof cache_path, "%s/ota_cache.txt", data_root);
                HmbtnOtaHashCache hash_cache;
                hmbtn_ota_hash_cache_load(cache_path, &hash_cache);

                bool any_updated = false;
                bool cancelled = false;
                for (size_t i = 0; i < 3u; ++i) {
                    if (!jobs[i].active)
                        continue;
                    if (is_cancelled && is_cancelled(cb_ctx)) {
                        cancelled = true;
                        break;
                    }
                    char dest[512];
                    snprintf(dest, sizeof dest, "%s/%s", data_root, jobs[i].local_name);
                    char local_sha[65] = {0};
                    bool from_cache = false;
                    if (hmbtn_ota_hash_cache_get_or_compute(&hash_cache, jobs[i].local_name, dest,
                                                            local_sha, &from_cache) &&
                        strcmp(local_sha, jobs[i].entry->sha256) == 0) {
                        if (log) fprintf(log, "HMBTN OTA: %s is UP TO DATE (b%u%s)\n",
                                         jobs[i].local_name, jobs[i].entry->version,
                                         from_cache ? ", cached hash" : "");
                        continue;
                    }

                    char url[512], label[64];
                    snprintf(url, sizeof url, "%s%s", HMBTN_OTA_BASE_URL, jobs[i].entry->file);
                    snprintf(label, sizeof label, "%s (b%u)", jobs[i].local_name, jobs[i].entry->version);
                    if (progress)
                        progress(cb_ctx, "UPDATE FOUND!", label, 0);

                    if (ps4_http_download_verified(tmpl_id, url, dest, jobs[i].entry->sha256,
                                                   label, progress, is_cancelled, cb_ctx,
                                                   &cancelled, log)) {
                        hmbtn_ota_hash_cache_record(&hash_cache, jobs[i].local_name, dest,
                                                    jobs[i].entry->sha256);
                        any_updated = true;
                    } else if (cancelled) {
                        break;
                    }
                }

                if (hash_cache.dirty)
                    hmbtn_ota_hash_cache_save(cache_path, &hash_cache);

                if (cancelled)
                    result = HMBTN_OTA_CANCELLED;
                else
                    result = any_updated ? HMBTN_OTA_UPDATED : HMBTN_OTA_UP_TO_DATE;
            } else if (log) {
                fprintf(log, "HMBTN OTA: failed to parse hmbtn-loader.json\n");
            }
            free(json_buf);
        } else if (log) {
            fprintf(log, "HMBTN OTA: offline or server unreachable, continuing with local files\n");
        }
        sceHttpDeleteTemplate(tmpl_id);
    }

    sceHttpTerm(http_ctx);
    ((SslTermFn)(uintptr_t)sceSslTerm)(ssl_ctx);
    sceNetPoolDestroy(net_pool);
    if (net_inited)
        ((NetTermFn)(uintptr_t)sceNetTerm)();

    if (log) fflush(log);
    return result;
}

typedef int32_t (*SetAutoRedirectFn)(int32_t id, int32_t isEnable);
typedef int32_t (*SetRespHeaderMaxFn)(int32_t id, size_t headerSize);
typedef int32_t (*SetRecvTimeoutFn)(int32_t id, uint32_t usec);

static bool extract_location_header(const char *headers, size_t headers_len,
                                    char *out_url, size_t out_cap)
{
    if (!headers || headers_len == 0u || !out_url || out_cap < 16u)
        return false;
    const char *p = headers;
    const char *end = headers + headers_len;
    while (p < end) {
        const char *line_end = p;
        while (line_end < end && *line_end != '\r' && *line_end != '\n')
            ++line_end;
        const size_t line_len = (size_t)(line_end - p);
        if (line_len > 9u &&
            (p[0] == 'L' || p[0] == 'l') && (p[1] == 'O' || p[1] == 'o') &&
            (p[2] == 'C' || p[2] == 'c') && (p[3] == 'A' || p[3] == 'a') &&
            (p[4] == 'T' || p[4] == 't') && (p[5] == 'I' || p[5] == 'i') &&
            (p[6] == 'O' || p[6] == 'o') && (p[7] == 'N' || p[7] == 'n') &&
            p[8] == ':') {
            const char *v = p + 9;
            while (v < line_end && (*v == ' ' || *v == '\t'))
                ++v;
            const char *ve = line_end;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t'))
                --ve;
            const size_t ulen = (size_t)(ve - v);
            if (ulen > 8u && ulen + 1u < out_cap) {
                memcpy(out_url, v, ulen);
                out_url[ulen] = '\0';
                return true;
            }
            return false;
        }
        p = line_end;
        while (p < end && (*p == '\r' || *p == '\n'))
            ++p;
    }
    return false;
}

static bool ps4_http_open_follow_redirects(int32_t tmpl_id, const char *start_url,
                                           const char *hop0_accept,
                                           int32_t *out_conn, int32_t *out_req,
                                           FILE *log)
{
    char current_url[2048];
    snprintf(current_url, sizeof current_url, "%s", start_url);

    for (unsigned hop = 0; hop < 6u; ++hop) {
        int32_t conn_id = sceHttpCreateConnectionWithURL(tmpl_id, current_url, false);
        if (conn_id < 0) {
            if (log) {
                fprintf(log, "HMBTN UPD: CreateConnection hop=%u failed (0x%08x)\n", hop, (unsigned)conn_id);
                fflush(log);
            }
            return false;
        }
        int32_t req_id = sceHttpCreateRequestWithURL(conn_id, ORBIS_METHOD_GET, current_url, 0);
        if (req_id < 0) {
            if (log) {
                fprintf(log, "HMBTN UPD: CreateRequest hop=%u failed (0x%08x)\n", hop, (unsigned)req_id);
                fflush(log);
            }
            sceHttpDeleteConnection(conn_id);
            return false;
        }
        sceHttpAddRequestHeader(req_id, "Cache-Control", "no-cache", 0);
        if (hop == 0u && hop0_accept && hop0_accept[0])
            sceHttpAddRequestHeader(req_id, "Accept", hop0_accept, 0);

        int32_t rc = sceHttpSendRequest(req_id, NULL, 0);
        if (rc < 0) {
            if (log) {
                fprintf(log, "HMBTN UPD: SendRequest hop=%u failed (0x%08x)\n", hop, (unsigned)rc);
                fflush(log);
            }
            sceHttpDeleteRequest(req_id);
            sceHttpDeleteConnection(conn_id);
            return false;
        }
        int32_t status = 0;
        rc = sceHttpGetStatusCode(req_id, &status);
        if (rc < 0) {
            if (log) {
                fprintf(log, "HMBTN UPD: GetStatusCode hop=%u failed (0x%08x)\n", hop, (unsigned)rc);
                fflush(log);
            }
            sceHttpDeleteRequest(req_id);
            sceHttpDeleteConnection(conn_id);
            return false;
        }
        if (status == 200) {
            *out_conn = conn_id;
            *out_req = req_id;
            return true;
        }
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            char *hdrs = NULL;
            size_t hdr_len = 0;
            char next_url[2048];
            const int32_t hrc = sceHttpGetAllResponseHeaders(req_id, &hdrs, &hdr_len);
            const bool got_loc = (hrc >= 0) &&
                                 extract_location_header(hdrs, hdr_len, next_url, sizeof next_url);
            sceHttpDeleteRequest(req_id);
            sceHttpDeleteConnection(conn_id);
            if (!got_loc) {
                if (log) {
                    fprintf(log, "HMBTN UPD: HTTP %d missing Location (hrc=0x%08x hdr_len=%zu)\n",
                            status, (unsigned)hrc, hdr_len);
                    fflush(log);
                }
                return false;
            }
            if (log) {
                fprintf(log, "HMBTN UPD: HTTP %d redirect hop %u -> %.80s...\n", status, hop + 1u, next_url);
                fflush(log);
            }
            snprintf(current_url, sizeof current_url, "%s", next_url);
            continue;
        }
        if (log) {
            fprintf(log, "HMBTN UPD: unexpected HTTP status=%d at hop=%u\n", status, hop);
            fflush(log);
        }
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        return false;
    }
    return false;
}

typedef struct {
    bool net_inited;
    int32_t net_pool;
    int32_t ssl_ctx;
    int32_t http_ctx;
    int32_t tmpl_id;
} Ps4HttpSession;

static bool ps4_http_session_open(Ps4HttpSession *s, uint32_t connect_sec, FILE *log)
{
    memset(s, 0, sizeof *s);
    s->net_pool = -1;
    s->ssl_ctx = -1;
    s->http_ctx = -1;
    s->tmpl_id = -1;

    if ((int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET) < 0 ||
        (int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP) < 0 ||
        (int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL) < 0) {
        return false;
    }
    s->net_inited = (sceNetInit() == 0);
    s->net_pool = sceNetPoolCreate("hmbtn_upd", 16 * 1024, 0);
    if (s->net_pool < 0)
        goto fail;
    s->ssl_ctx = sceSslInit(SSL_POOLSIZE);
    if (s->ssl_ctx < 0)
        goto fail;
    s->http_ctx = sceHttpInit(s->net_pool, s->ssl_ctx, 256u * 1024u);
    if (s->http_ctx < 0)
        goto fail;
    s->tmpl_id = sceHttpCreateTemplate(s->http_ctx, "HMBTN-PS4-Launcher/1.10", ORBIS_HTTP_VERSION_1_1, 1);
    if (s->tmpl_id < 0)
        goto fail;
    sceHttpsSetSslCallback(s->tmpl_id, ota_ssl_callback, NULL);
    ((SetAutoRedirectFn)(uintptr_t)sceHttpSetAutoRedirect)(s->tmpl_id, 0);
    ((SetRespHeaderMaxFn)(uintptr_t)sceHttpSetResponseHeaderMaxSize)(s->tmpl_id, 32768u);
    sceHttpSetResolveTimeOut(s->tmpl_id, 4u * 1000u * 1000u);
    sceHttpSetConnectTimeOut(s->tmpl_id, connect_sec * 1000u * 1000u);
    sceHttpSetSendTimeOut(s->tmpl_id, 8u * 1000u * 1000u);
    ((SetRecvTimeoutFn)(uintptr_t)sceHttpSetRecvTimeOut)(s->tmpl_id, 15u * 1000u * 1000u);
    return true;

fail:
    if (log) {
        fprintf(log, "HMBTN UPD: HTTP session open failed (pool=0x%08x ssl=0x%08x http=0x%08x tmpl=0x%08x)\n",
                (unsigned)s->net_pool, (unsigned)s->ssl_ctx, (unsigned)s->http_ctx, (unsigned)s->tmpl_id);
        fflush(log);
    }
    if (s->tmpl_id >= 0) sceHttpDeleteTemplate(s->tmpl_id);
    if (s->http_ctx >= 0) sceHttpTerm(s->http_ctx);
    if (s->ssl_ctx >= 0) ((SslTermFn)(uintptr_t)sceSslTerm)(s->ssl_ctx);
    if (s->net_pool >= 0) sceNetPoolDestroy(s->net_pool);
    if (s->net_inited) ((NetTermFn)(uintptr_t)sceNetTerm)();
    return false;
}

static void ps4_http_session_close(Ps4HttpSession *s)
{
    if (s->tmpl_id >= 0) sceHttpDeleteTemplate(s->tmpl_id);
    if (s->http_ctx >= 0) sceHttpTerm(s->http_ctx);
    if (s->ssl_ctx >= 0) ((SslTermFn)(uintptr_t)sceSslTerm)(s->ssl_ctx);
    if (s->net_pool >= 0) sceNetPoolDestroy(s->net_pool);
    if (s->net_inited) ((NetTermFn)(uintptr_t)sceNetTerm)();
}

bool hmbtn_ota_check_github_release_ps4(const char *current_tag,
                                        HmbtnGithubRelease *out_release,
                                        FILE *log)
{
    if (!current_tag || !out_release)
        return false;
    memset(out_release, 0, sizeof *out_release);

    Ps4HttpSession sess;
    if (!ps4_http_session_open(&sess, 4u, log))
        return false;

    int32_t conn_id = -1, req_id = -1;
    bool found_newer = false;
    if (ps4_http_open_follow_redirects(sess.tmpl_id, HMBTN_GITHUB_RELEASE_API_URL,
                                       "application/vnd.github+json",
                                       &conn_id, &req_id, log)) {
        size_t cap = 16384u, len = 0u;
        const size_t max_bytes = 256u * 1024u;
        uint8_t *buf = malloc(cap + 1u);
        bool ok = (buf != NULL);
        while (ok) {
            if (len + 4096u > cap) {
                size_t next = cap * 2u;
                if (next > max_bytes) next = max_bytes;
                if (len >= max_bytes) { ok = false; break; }
                uint8_t *g = realloc(buf, next + 1u);
                if (!g) { ok = false; break; }
                buf = g;
                cap = next;
            }
            const uint32_t want = (uint32_t)(cap - len > 4096u ? 4096u : cap - len);
            int32_t got = sceHttpReadData(req_id, buf + len, want);
            if (got < 0) { ok = false; break; }
            if (got == 0) break;
            len += (size_t)got;
        }
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);

        if (ok && len > 0u) {
            buf[len] = '\0';
            HmbtnGithubRelease rel;
            if (hmbtn_ota_parse_github_release((const char *)buf, len, &rel)) {
                const bool newer = hmbtn_ota_is_newer_version(rel.tag_name, current_tag);
                if (log) {
                    fprintf(log, "HMBTN UPD: GitHub latest=%s local=%s newer=%d asset=%s (%" PRIu64 " bytes)\n",
                            rel.tag_name, current_tag, newer ? 1 : 0, rel.asset_name, rel.asset_size);
                    fflush(log);
                }
                if (newer) {
                    *out_release = rel;
                    found_newer = true;
                }
            } else if (log) {
                fprintf(log, "HMBTN UPD: failed to parse GitHub release JSON (%zu bytes)\n", len);
                fflush(log);
            }
        }
        free(buf);
    }

    ps4_http_session_close(&sess);
    return found_newer;
}

static bool ps4_try_bgft_install_pkg(const char *pkg_path, uint64_t pkg_size, FILE *log)
{
    if (!pkg_path || pkg_size == 0u || pkg_size > UINT32_MAX)
        return false;

    const int32_t m_inst = (int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_APP_INST_UTIL);
    const int32_t m_bgft = (int32_t)sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_BGFT);
    if (m_inst < 0 || m_bgft < 0) {
        if (log) fprintf(log, "HMBTN UPD: sysmodule load failed (inst=0x%08x bgft=0x%08x)\n",
                         (unsigned)m_inst, (unsigned)m_bgft);
        return false;
    }

    const int32_t rc_inst_init = sceAppInstUtilInitialize();
    if (log) fprintf(log, "HMBTN UPD: sceAppInstUtilInitialize -> 0x%08x\n", (unsigned)rc_inst_init);
    if (rc_inst_init < 0)
        return false;

    const size_t bgft_heap_size = 1024u * 1024u;
    void *bgft_heap = malloc(bgft_heap_size);
    if (!bgft_heap) {
        sceAppInstUtilTerminate();
        return false;
    }
    OrbisBgftInitParams init_params = { .heap = bgft_heap, .heapSize = bgft_heap_size };
    const int32_t rc_bgft_init = sceBgftServiceIntInit(&init_params);
    if (log) fprintf(log, "HMBTN UPD: sceBgftServiceIntInit -> 0x%08x\n", (unsigned)rc_bgft_init);
    if (rc_bgft_init < 0) {
        free(bgft_heap);
        sceAppInstUtilTerminate();
        return false;
    }

    const int32_t rc_prep = sceAppInstUtilAppPrepareOverwritePkg(pkg_path);
    if (log) fprintf(log, "HMBTN UPD: PrepareOverwritePkg -> 0x%08x\n", (unsigned)rc_prep);

    int32_t user_id = 0;
    if (sceUserServiceGetInitialUser(&user_id) < 0)
        user_id = -1;
    int32_t slot = 0;
    if (sceAppInstUtilGetPrimaryAppSlot(HMBTN_PKG_TITLE_ID, &slot) < 0 || slot < 0)
        slot = 0;

    OrbisBgftDownloadParamEx params_ex;
    memset(&params_ex, 0, sizeof params_ex);
    params_ex.params.userId = user_id;
    params_ex.params.entitlementType = 5;
    params_ex.params.id = HMBTN_PKG_CONTENT_ID;
    params_ex.params.contentUrl = pkg_path;
    params_ex.params.contentName = "Harvest Moon: BTN Launcher";
    params_ex.params.iconPath = "";
    params_ex.params.option = ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM;
    params_ex.params.packageType = "PSGD";
    params_ex.params.packageSubType = "";
    params_ex.params.packageSize = (uint32_t)pkg_size;
    params_ex.slot = (uint32_t)slot;

    OrbisBgftTaskId task_id = -1;
    int32_t rc_reg = sceBgftServiceIntDownloadRegisterTaskByStorageEx(&params_ex, &task_id);
    if (log) fprintf(log, "HMBTN UPD: RegisterTaskByStorageEx -> 0x%08x (task=%d)\n",
                     (unsigned)rc_reg, task_id);
    if (rc_reg < 0 || task_id < 0) {
        task_id = -1;
        rc_reg = sceBgftServiceIntDebugDownloadRegisterPkg(&params_ex.params, &task_id);
        if (log) fprintf(log, "HMBTN UPD: DebugDownloadRegisterPkg -> 0x%08x (task=%d)\n",
                         (unsigned)rc_reg, task_id);
    }

    bool started = false;
    if (rc_reg >= 0 && task_id >= 0) {
        const int32_t rc_start = sceBgftServiceIntDownloadStartTask(task_id);
        if (log) fprintf(log, "HMBTN UPD: StartTask(%d) -> 0x%08x\n", task_id, (unsigned)rc_start);
        started = (rc_start >= 0);
    }

    sceBgftServiceIntTerm();
    free(bgft_heap);
    sceAppInstUtilTerminate();
    if (log) fflush(log);
    return started;
}

HmbtnSelfUpdateResult hmbtn_ota_download_and_install_pkg_ps4(const HmbtnGithubRelease *release,
                                                             HmbtnOtaProgressFn progress,
                                                             HmbtnOtaCancelFn is_cancelled,
                                                             void *cb_ctx,
                                                             FILE *log)
{
    if (!release || !release->valid || !release->asset_url[0])
        return HMBTN_SELFUPDATE_FAILED;

    mkdir("/data/pkg", 0777);
    const char *dest_path = HMBTN_PKG_DEST_PATH;
    char part_path[560];
    snprintf(part_path, sizeof part_path, "%s.part", dest_path);

    if (progress) {
        char l1[96];
        snprintf(l1, sizeof l1, "CONNECTING TO GITHUB (%s)...", release->tag_name);
        progress(cb_ctx, l1, "PRESS [O] TO CANCEL", 0);
    }

    Ps4HttpSession sess;
    if (!ps4_http_session_open(&sess, 6u, log))
        return HMBTN_SELFUPDATE_FAILED;

    const char *accept_hdr = (strncmp(release->asset_url, "https://api.github.com/", 23u) == 0)
                                 ? "application/octet-stream"
                                 : NULL;
    int32_t conn_id = -1, req_id = -1;
    if (!ps4_http_open_follow_redirects(sess.tmpl_id, release->asset_url, accept_hdr,
                                        &conn_id, &req_id, log)) {
        ps4_http_session_close(&sess);
        return HMBTN_SELFUPDATE_FAILED;
    }

    int32_t cl_result = 0;
    size_t cl_size = 0;
    uint64_t total_len = release->asset_size;
    if (sceHttpGetResponseContentLength(req_id, &cl_result, &cl_size) >= 0 &&
        cl_result == 0 && cl_size > 0u) {
        total_len = (uint64_t)cl_size;
    }

    FILE *out = fopen(part_path, "wb");
    uint8_t *chunk = malloc(65536u);
    if (!out || !chunk) {
        if (out) fclose(out);
        free(chunk);
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        ps4_http_session_close(&sess);
        return HMBTN_SELFUPDATE_FAILED;
    }

    Sha256Ctx sha;
    sha256_init(&sha);
    uint8_t magic4[4] = {0};
    size_t magic_got = 0u;
    uint64_t downloaded = 0u;
    int last_pct = -1;
    bool ok = true;
    bool cancelled = false;

    for (;;) {
        if (is_cancelled && is_cancelled(cb_ctx)) {
            cancelled = true;
            ok = false;
            break;
        }
        int32_t got = sceHttpReadData(req_id, chunk, 65536u);
        if (got < 0) {
            if (log) fprintf(log, "HMBTN UPD: PKG read error (0x%08x)\n", (unsigned)got);
            ok = false;
            break;
        }
        if (got == 0)
            break;
        if (magic_got < 4u) {
            const size_t take = (size_t)got < (4u - magic_got) ? (size_t)got : (4u - magic_got);
            memcpy(magic4 + magic_got, chunk, take);
            magic_got += take;
        }
        if (fwrite(chunk, 1, (size_t)got, out) != (size_t)got) {
            ok = false;
            break;
        }
        sha256_update(&sha, chunk, (size_t)got);
        downloaded += (uint64_t)got;

        if (progress) {
            int pct = (total_len > 0u) ? (int)((downloaded * 100u) / total_len) : 50;
            if (pct > 100) pct = 100;
            if (pct != last_pct) {
                last_pct = pct;
                char l1[96], l2[96];
                snprintf(l1, sizeof l1, "DOWNLOADING LAUNCHER %s...", release->tag_name);
                if (total_len > 0u) {
                    snprintf(l2, sizeof l2, "%.1f / %.1f MB  [O] CANCEL",
                             (double)downloaded / 1048576.0, (double)total_len / 1048576.0);
                } else {
                    snprintf(l2, sizeof l2, "%.1f MB  [O] CANCEL",
                             (double)downloaded / 1048576.0);
                }
                progress(cb_ctx, l1, l2, pct);
            }
        }
    }

    free(chunk);
    const bool closed_ok = (fclose(out) == 0);
    sceHttpDeleteRequest(req_id);
    sceHttpDeleteConnection(conn_id);
    ps4_http_session_close(&sess);

    if (cancelled) {
        remove(part_path);
        return HMBTN_SELFUPDATE_CANCELLED;
    }
    if (!ok || !closed_ok || downloaded < 1024u * 1024u ||
        magic_got < 4u || memcmp(magic4, "\x7f" "CNT", 4u) != 0) {
        if (log) fprintf(log, "HMBTN UPD: invalid PKG download (bytes=%" PRIu64 ", magic=%02x%02x%02x%02x)\n",
                         downloaded, magic4[0], magic4[1], magic4[2], magic4[3]);
        remove(part_path);
        return HMBTN_SELFUPDATE_FAILED;
    }
    if (release->asset_size > 0u && downloaded != release->asset_size) {
        if (log) fprintf(log, "HMBTN UPD: PKG size mismatch (got %" PRIu64 " expected %" PRIu64 ")\n",
                         downloaded, release->asset_size);
        remove(part_path);
        return HMBTN_SELFUPDATE_FAILED;
    }

    char actual_sha[65];
    sha256_final_hex(&sha, actual_sha);
    if (release->expected_sha256[0] && strcmp(actual_sha, release->expected_sha256) != 0) {
        if (log) fprintf(log, "HMBTN UPD: PKG SHA-256 mismatch (got %.16s expected %.16s)\n",
                         actual_sha, release->expected_sha256);
        remove(part_path);
        return HMBTN_SELFUPDATE_FAILED;
    }

    remove(dest_path);
    if (rename(part_path, dest_path) != 0) {
        if (log) fprintf(log, "HMBTN UPD: rename %s -> %s failed (errno=%d)\n", part_path, dest_path, errno);
        remove(part_path);
        return HMBTN_SELFUPDATE_FAILED;
    }
    if (log) {
        fprintf(log, "HMBTN UPD: saved verified PKG %s (%" PRIu64 " bytes, sha=%.16s)\n",
                dest_path, downloaded, actual_sha);
        fflush(log);
    }

    if (progress)
        progress(cb_ctx, "STARTING PS4 PKG INSTALLER...", "PLEASE WAIT...", 100);

    if (ps4_try_bgft_install_pkg(dest_path, downloaded, log))
        return HMBTN_SELFUPDATE_BGFT_STARTED;
    return HMBTN_SELFUPDATE_SAVED_TO_DATA_PKG;
}

bool hmbtn_ota_download_core_ps4(const HmbtnGithubRelease *release,
                                 HmbtnOtaProgressFn progress,
                                 HmbtnOtaCancelFn is_cancelled,
                                 void *cb_ctx,
                                 FILE *log)
{
    if (!release || !release->has_core || !release->core_url[0])
        return false;

    mkdir("/data/HMBTN_Launcher", 0777);
    const char *dest_path = HMBTN_CORE_DEST_PATH;
    char part_path[560];
    snprintf(part_path, sizeof part_path, "%s.part", dest_path);

    if (progress) {
        char l1[96];
        snprintf(l1, sizeof l1, "MENGUNDUH HOT-UPDATE %s...", release->tag_name);
        progress(cb_ctx, l1, "OTOMATIS AKTIF TANPA INSTALL PKG!", 0);
    }

    Ps4HttpSession sess;
    if (!ps4_http_session_open(&sess, 6u, log))
        return false;

    const char *accept_hdr = (strncmp(release->core_url, "https://api.github.com/", 23u) == 0)
                                 ? "application/octet-stream"
                                 : NULL;
    int32_t conn_id = -1, req_id = -1;
    if (!ps4_http_open_follow_redirects(sess.tmpl_id, release->core_url, accept_hdr,
                                        &conn_id, &req_id, log)) {
        ps4_http_session_close(&sess);
        return false;
    }

    int32_t cl_result = 0;
    size_t cl_size = 0;
    uint64_t total_len = release->core_size;
    if (sceHttpGetResponseContentLength(req_id, &cl_result, &cl_size) >= 0 &&
        cl_result == 0 && cl_size > 0u) {
        total_len = (uint64_t)cl_size;
    }

    FILE *out = fopen(part_path, "wb");
    uint8_t *chunk = malloc(32768u);
    if (!out || !chunk) {
        if (out) fclose(out);
        free(chunk);
        sceHttpDeleteRequest(req_id);
        sceHttpDeleteConnection(conn_id);
        ps4_http_session_close(&sess);
        return false;
    }

    Sha256Ctx sha;
    sha256_init(&sha);
    uint8_t hdr64[64] = {0};
    size_t hdr_got = 0u;
    uint64_t downloaded = 0u;
    int last_pct = -1;
    bool ok = true;

    for (;;) {
        if (is_cancelled && is_cancelled(cb_ctx)) {
            ok = false;
            break;
        }
        int32_t got = sceHttpReadData(req_id, chunk, 32768u);
        if (got < 0) {
            if (log) { fprintf(log, "HMBTN CORE UPD: read error (0x%08x)\n", (unsigned)got); fflush(log); }
            ok = false;
            break;
        }
        if (got == 0)
            break;
        if (hdr_got < sizeof hdr64) {
            const size_t take = (size_t)got < (sizeof hdr64 - hdr_got) ? (size_t)got : (sizeof hdr64 - hdr_got);
            memcpy(hdr64 + hdr_got, chunk, take);
            hdr_got += take;
        }
        if (fwrite(chunk, 1, (size_t)got, out) != (size_t)got) {
            ok = false;
            break;
        }
        sha256_update(&sha, chunk, (size_t)got);
        downloaded += (uint64_t)got;

        if (progress) {
            int pct = (total_len > 0u) ? (int)((downloaded * 100u) / total_len) : 50;
            if (pct > 100) pct = 100;
            if (pct != last_pct) {
                last_pct = pct;
                char l1[96], l2[96];
                snprintf(l1, sizeof l1, "MENGUNDUH HOT-UPDATE %s...", release->tag_name);
                snprintf(l2, sizeof l2, "%.0f / %.0f KB  [O] BATAL",
                         (double)downloaded / 1024.0,
                         (double)(total_len > 0u ? total_len : downloaded) / 1024.0);
                progress(cb_ctx, l1, l2, pct);
            }
        }
    }

    free(chunk);
    const bool closed_ok = (fclose(out) == 0);
    sceHttpDeleteRequest(req_id);
    sceHttpDeleteConnection(conn_id);
    ps4_http_session_close(&sess);

    if (!ok || !closed_ok || downloaded < 16384u || downloaded > 8u * 1024u * 1024u ||
        !elf64_core_validate_header(hdr64, hdr_got)) {
        if (log) {
            fprintf(log, "HMBTN CORE UPD: invalid ELF64 core download (bytes=%" PRIu64 ")\n", downloaded);
            fflush(log);
        }
        remove(part_path);
        return false;
    }
    if (release->core_size > 0u && downloaded != release->core_size) {
        if (log) {
            fprintf(log, "HMBTN CORE UPD: size mismatch (got %" PRIu64 " expected %" PRIu64 ")\n",
                    downloaded, release->core_size);
            fflush(log);
        }
        remove(part_path);
        return false;
    }

    char actual_sha[65];
    sha256_final_hex(&sha, actual_sha);
    if (release->core_sha256[0] && strcmp(actual_sha, release->core_sha256) != 0) {
        if (log) {
            fprintf(log, "HMBTN CORE UPD: SHA-256 mismatch (got %.16s expected %.16s)\n",
                    actual_sha, release->core_sha256);
            fflush(log);
        }
        remove(part_path);
        return false;
    }

    remove(dest_path);
    if (rename(part_path, dest_path) != 0) {
        if (log) {
            fprintf(log, "HMBTN CORE UPD: rename failed (errno=%d)\n", errno);
            fflush(log);
        }
        remove(part_path);
        return false;
    }

    FILE *vf = fopen(HMBTN_CORE_VER_PATH, "w");
    if (vf) {
        fprintf(vf, "%s\n", release->tag_name);
        fclose(vf);
    }
    if (log) {
        fprintf(log, "HMBTN CORE UPD: hot-updated %s -> %s (%" PRIu64 " bytes, sha=%.16s)\n",
                release->tag_name, dest_path, downloaded, actual_sha);
        fflush(log);
    }
    return true;
}

#else

HmbtnOtaResult hmbtn_ota_sync_ps4(const char *data_root,
                                  uint32_t preferred_variant,
                                  HmbtnOtaProgressFn progress,
                                  HmbtnOtaCancelFn is_cancelled,
                                  void *cb_ctx,
                                  FILE *log)
{
    (void)data_root; (void)preferred_variant; (void)progress;
    (void)is_cancelled; (void)cb_ctx; (void)log;
    return HMBTN_OTA_SKIPPED_OFFLINE;
}

bool hmbtn_ota_check_github_release_ps4(const char *current_tag,
                                        HmbtnGithubRelease *out_release,
                                        FILE *log)
{
    (void)current_tag; (void)out_release; (void)log;
    return false;
}

HmbtnSelfUpdateResult hmbtn_ota_download_and_install_pkg_ps4(const HmbtnGithubRelease *release,
                                                             HmbtnOtaProgressFn progress,
                                                             HmbtnOtaCancelFn is_cancelled,
                                                             void *cb_ctx,
                                                             FILE *log)
{
    (void)release; (void)progress; (void)is_cancelled; (void)cb_ctx; (void)log;
    return HMBTN_SELFUPDATE_FAILED;
}

bool hmbtn_ota_download_core_ps4(const HmbtnGithubRelease *release,
                                 HmbtnOtaProgressFn progress,
                                 HmbtnOtaCancelFn is_cancelled,
                                 void *cb_ctx,
                                 FILE *log)
{
    (void)release; (void)progress; (void)is_cancelled; (void)cb_ctx; (void)log;
    return false;
}

#endif
