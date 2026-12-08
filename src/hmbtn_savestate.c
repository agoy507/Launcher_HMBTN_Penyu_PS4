#include "launcher/hmbtn_savestate.h"
#include "launcher/msabi_bridge.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define HMBTN_SAVESTATE_MAGIC   "HMBTNPS4"
#define HMBTN_SAVESTATE_VERSION 1u
#define HMBTN_SAVESTATE_MAX_PAYLOAD (64u * 1024u * 1024u)
#define HMBTN_SAVESTATE_PENDING_TTL 90u

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t variant_id;
    uint32_t pack_crc32;
    uint32_t guest_ram_size;
    uint32_t guest_sp;
    uint32_t frame_no;
    uint32_t world_frame;
    uint32_t guest_skip;
    uint32_t flags;
    uint32_t vram_bytes;
    uint32_t wide_vram_bytes;
    uint32_t payload_bytes;
    uint32_t payload_crc32;
} HmbtnSaveStateHeader;

typedef struct {
    uint64_t header_bytes;
    uint64_t sample_bytes;
    uint64_t transferred;
    uint64_t generation;
    uint32_t has_data;
    uint32_t reserved;
} SavedVabBankMeta;

typedef struct {
    uint32_t reserved;
    uint32_t mono;
    uint64_t sequence_context;
    PenyuSpuVoice voices[PENYU_SPU_VOICES];
} SavedSpuPod;

typedef struct {
    uint32_t file;
    uint32_t channel;
    uint32_t lba;
    uint32_t next_sector;
    uint32_t sector_fraction;
    int32_t previous[2];
    int32_t previous2[2];
    uint32_t active;
    uint32_t source_ended;
} SavedXaPod;

typedef struct {
    uint32_t source_step;
    uint32_t source_phase;
    uint32_t frame_fraction;
    int16_t master[2];
    int16_t serial[2];
} SavedMixerPod;

static uint32_t ss_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        for (unsigned b = 0; b < 8u; ++b)
            c = (c >> 1u) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static bool ensure_states_dir(const char *path)
{
    if (!path || !path[0])
        return false;
    if (mkdir(path, 0777) == 0)
        return true;
    if (errno == EEXIST) {
        struct stat st;
        return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
}

static bool build_slot_path(const HmbtnSaveStateCtx *ctx, int slot, char out[560])
{
    if (!ctx || !ctx->states_dir[0] || slot < 1 || slot > HMBTN_SAVESTATE_SLOTS)
        return false;
    snprintf(out, 560, "%s/slot%d.hst", ctx->states_dir, slot);
    return true;
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} ByteWriter;

static bool bw_reserve(ByteWriter *w, size_t add)
{
    if (w->oom || add > HMBTN_SAVESTATE_MAX_PAYLOAD || w->len > HMBTN_SAVESTATE_MAX_PAYLOAD - add) {
        w->oom = true;
        return false;
    }
    const size_t need = w->len + add;
    if (need <= w->cap)
        return true;
    size_t new_cap = w->cap ? w->cap : (24u * 1024u * 1024u);
    while (new_cap < need)
        new_cap *= 2u;
    if (new_cap > HMBTN_SAVESTATE_MAX_PAYLOAD)
        new_cap = HMBTN_SAVESTATE_MAX_PAYLOAD;
    uint8_t *p = realloc(w->data, new_cap);
    if (!p) {
        w->oom = true;
        return false;
    }
    w->data = p;
    w->cap = new_cap;
    return true;
}

static void bw_write(ByteWriter *w, const void *src, size_t n)
{
    if (n == 0)
        return;
    if (!bw_reserve(w, n))
        return;
    memcpy(w->data + w->len, src, n);
    w->len += n;
}

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    bool err;
} ByteReader;

static bool br_read(ByteReader *r, void *dst, size_t n)
{
    if (r->err || n > r->len - r->pos) {
        r->err = true;
        return false;
    }
    if (n > 0) {
        memcpy(dst, r->data + r->pos, n);
        r->pos += n;
    }
    return true;
}

static const uint8_t *br_slice(ByteReader *r, size_t n)
{
    if (r->err || n > r->len - r->pos) {
        r->err = true;
        return NULL;
    }
    const uint8_t *p = r->data + r->pos;
    r->pos += n;
    return p;
}

void hmbtn_savestate_init(HmbtnSaveStateCtx *ctx,
                          const char *states_dir,
                          uint32_t variant_id,
                          uint32_t pack_crc32,
                          FILE *log)
{
    if (!ctx)
        return;
    memset(ctx, 0, sizeof *ctx);
    if (states_dir && states_dir[0]) {
        snprintf(ctx->states_dir, sizeof ctx->states_dir, "%s", states_dir);
        ensure_states_dir(ctx->states_dir);
    }
    ctx->variant_id = variant_id;
    ctx->pack_crc32 = pack_crc32;
    ctx->log = log;
}

void hmbtn_savestate_set_notify(HmbtnSaveStateCtx *ctx,
                                HmbtnSaveStateNotifyFn notify,
                                void *notify_context)
{
    if (!ctx)
        return;
    ctx->notify = notify;
    ctx->notify_context = notify_context;
}

bool hmbtn_savestate_slot_exists(const HmbtnSaveStateCtx *ctx, int slot)
{
    char path[560];
    if (!build_slot_path(ctx, slot, path))
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    HmbtnSaveStateHeader hdr;
    const bool ok = fread(&hdr, sizeof hdr, 1u, f) == 1u;
    fclose(f);
    if (!ok)
        return false;
    return memcmp(hdr.magic, HMBTN_SAVESTATE_MAGIC, 8u) == 0 &&
           hdr.version == HMBTN_SAVESTATE_VERSION &&
           hdr.variant_id == ctx->variant_id &&
           hdr.pack_crc32 == ctx->pack_crc32 &&
           hdr.payload_bytes > 0u &&
           hdr.payload_bytes <= HMBTN_SAVESTATE_MAX_PAYLOAD;
}

void hmbtn_savestate_request(HmbtnSaveStateCtx *ctx, HmbtnSaveStateOp op, int slot)
{
    if (!ctx || slot < 1 || slot > HMBTN_SAVESTATE_SLOTS || op == HMBTN_SS_OP_NONE)
        return;
    ctx->pending_op = op;
    ctx->pending_slot = slot;
    ctx->pending_ttl = HMBTN_SAVESTATE_PENDING_TTL;
}

static void emit_notify(const HmbtnSaveStateCtx *ctx, HmbtnSaveStateStatus st, int slot)
{
    if (ctx && ctx->notify)
        ctx->notify(ctx->notify_context, st, slot);
}

HmbtnSaveStateStatus hmbtn_savestate_save_now(HmbtnSaveStateCtx *ctx, PenyuHost *host, int slot)
{
    char path[560], part_path[576];
    if (!ctx || !host || !host->guest_memory || !build_slot_path(ctx, slot, path))
        return HMBTN_SS_STATUS_ERROR;

    const PenyuGuestMemory mem = host->guest_memory(host->guest_context);
    uint32_t guest_sp = 0;
    if (!mem.data || mem.size == 0 || mem.size > 32u * 1024u * 1024u ||
        !hmbtn_pe64_get_guest_sp(host, &guest_sp)) {
        if (ctx->log) {
            fprintf(ctx->log, "HMBTN savestate: save slot %d failed (invalid guest memory/sp)\n", slot);
            fflush(ctx->log);
        }
        return HMBTN_SS_STATUS_ERROR;
    }

    if (!ensure_states_dir(ctx->states_dir))
        return HMBTN_SS_STATUS_ERROR;

    const uint32_t vram_bytes = (host->vram && host->vram_word_count > 0)
                                    ? (uint32_t)(host->vram_word_count * sizeof(uint16_t))
                                    : 0u;
    const uint32_t wide_vram_bytes = (host->wide_vram && host->wide_vram_word_count > 0)
                                         ? (uint32_t)(host->wide_vram_word_count * sizeof(uint16_t))
                                         : 0u;

    ByteWriter w = {0};
    bw_write(&w, mem.data, mem.size);
    if (vram_bytes > 0u)
        bw_write(&w, host->vram, vram_bytes);
    if (wide_vram_bytes > 0u)
        bw_write(&w, host->wide_vram, wide_vram_bytes);
    bw_write(&w, &host->display, sizeof host->display);
    bw_write(&w, &host->draw, sizeof host->draw);

    /* Sound assets: 16 VAB banks + 32 sequence slots */
    const uint32_t has_sound = host->sound_assets ? 1u : 0u;
    bw_write(&w, &has_sound, sizeof has_sound);
    if (host->sound_assets) {
        for (size_t i = 0; i < PENYU_VAB_SLOT_COUNT; ++i) {
            const PenyuVabBank *b = &host->sound_assets->banks[i];
            const size_t total = b->header_bytes + b->sample_bytes;
            const SavedVabBankMeta meta = {
                .header_bytes = (uint64_t)b->header_bytes,
                .sample_bytes = (uint64_t)b->sample_bytes,
                .transferred = (uint64_t)b->transferred,
                .generation = b->generation,
                .has_data = (b->data && total > 0u) ? 1u : 0u,
                .reserved = 0u,
            };
            bw_write(&w, &meta, sizeof meta);
            if (meta.has_data)
                bw_write(&w, b->data, total);
        }
        bw_write(&w, host->sound_assets->sequences, sizeof host->sound_assets->sequences);
    }

    /* SPU state */
    const uint32_t has_spu = host->spu ? 1u : 0u;
    bw_write(&w, &has_spu, sizeof has_spu);
    if (host->spu) {
        SavedSpuPod spu_pod = {
            .reserved = host->spu->reserved,
            .mono = host->spu->mono ? 1u : 0u,
            .sequence_context = host->spu->sequence_context,
        };
        memcpy(spu_pod.voices, host->spu->voices, sizeof spu_pod.voices);
        bw_write(&w, &spu_pod, sizeof spu_pod);
    }

    /* XA stream state */
    const uint32_t has_xa = host->xa ? 1u : 0u;
    bw_write(&w, &has_xa, sizeof has_xa);
    if (host->xa) {
        const SavedXaPod xa_pod = {
            .file = host->xa->file,
            .channel = host->xa->channel,
            .lba = host->xa->lba,
            .next_sector = host->xa->next_sector,
            .sector_fraction = host->xa->sector_fraction,
            .previous = { host->xa->previous[0], host->xa->previous[1] },
            .previous2 = { host->xa->previous2[0], host->xa->previous2[1] },
            .active = host->xa->active ? 1u : 0u,
            .source_ended = host->xa->source_ended ? 1u : 0u,
        };
        bw_write(&w, &xa_pod, sizeof xa_pod);
    }

    /* PCM mixer scalar state */
    const uint32_t has_mixer = host->pcm_mixer ? 1u : 0u;
    bw_write(&w, &has_mixer, sizeof has_mixer);
    if (host->pcm_mixer) {
        const SavedMixerPod mix_pod = {
            .source_step = host->pcm_mixer->source_step,
            .source_phase = host->pcm_mixer->source_phase,
            .frame_fraction = host->pcm_mixer->frame_fraction,
            .master = { host->pcm_mixer->master[0], host->pcm_mixer->master[1] },
            .serial = { host->pcm_mixer->serial[0], host->pcm_mixer->serial[1] },
        };
        bw_write(&w, &mix_pod, sizeof mix_pod);
    }

    if (w.oom || !w.data || w.len == 0u) {
        free(w.data);
        return HMBTN_SS_STATUS_ERROR;
    }

    HmbtnSaveStateHeader hdr;
    memset(&hdr, 0, sizeof hdr);
    memcpy(hdr.magic, HMBTN_SAVESTATE_MAGIC, 8u);
    hdr.version = HMBTN_SAVESTATE_VERSION;
    hdr.variant_id = ctx->variant_id;
    hdr.pack_crc32 = ctx->pack_crc32;
    hdr.guest_ram_size = (uint32_t)mem.size;
    hdr.guest_sp = guest_sp;
    hdr.frame_no = host->video.frame_no;
    hdr.world_frame = host->config.world_frame;
    hdr.guest_skip = host->config.guest_skip ? 1u : 0u;
    hdr.flags = (host->vram_force_mask_bit ? 1u : 0u) |
                (host->vram_skip_masked ? 2u : 0u) |
                (host->config.music_muted ? 4u : 0u) |
                (host->video.display_enabled ? 8u : 0u);
    hdr.vram_bytes = vram_bytes;
    hdr.wide_vram_bytes = wide_vram_bytes;
    hdr.payload_bytes = (uint32_t)w.len;
    hdr.payload_crc32 = ss_crc32_update(0u, w.data, w.len);

    snprintf(part_path, sizeof part_path, "%s.part", path);
    FILE *f = fopen(part_path, "wb");
    if (!f) {
        free(w.data);
        return HMBTN_SS_STATUS_ERROR;
    }
    const bool wrote = fwrite(&hdr, sizeof hdr, 1u, f) == 1u &&
                       fwrite(w.data, 1u, w.len, f) == w.len &&
                       fflush(f) == 0;
    const bool closed = (fclose(f) == 0);
    free(w.data);

    if (!wrote || !closed) {
        remove(part_path);
        return HMBTN_SS_STATUS_ERROR;
    }
    remove(path);
    if (rename(part_path, path) != 0) {
        remove(part_path);
        return HMBTN_SS_STATUS_ERROR;
    }

    if (ctx->log) {
        fprintf(ctx->log,
                "HMBTN savestate: saved slot %d (%u bytes, sp=0x%x, frame=%u, crc=%08x)\n",
                slot, hdr.payload_bytes, hdr.guest_sp, hdr.frame_no, hdr.payload_crc32);
        fflush(ctx->log);
    }
    return HMBTN_SS_STATUS_SAVED;
}

HmbtnSaveStateStatus hmbtn_savestate_load_now(HmbtnSaveStateCtx *ctx, PenyuHost *host, int slot)
{
    char path[560];
    if (!ctx || !host || !host->guest_memory || !build_slot_path(ctx, slot, path))
        return HMBTN_SS_STATUS_ERROR;

    const PenyuGuestMemory mem = host->guest_memory(host->guest_context);
    uint32_t current_sp = 0;
    if (!mem.data || mem.size == 0 || !hmbtn_pe64_get_guest_sp(host, &current_sp))
        return HMBTN_SS_STATUS_ERROR;

    FILE *f = fopen(path, "rb");
    if (!f)
        return HMBTN_SS_STATUS_EMPTY;

    HmbtnSaveStateHeader hdr;
    if (fread(&hdr, sizeof hdr, 1u, f) != 1u) {
        fclose(f);
        return HMBTN_SS_STATUS_ERROR;
    }
    if (memcmp(hdr.magic, HMBTN_SAVESTATE_MAGIC, 8u) != 0 ||
        hdr.version != HMBTN_SAVESTATE_VERSION ||
        hdr.variant_id != ctx->variant_id ||
        hdr.pack_crc32 != ctx->pack_crc32 ||
        hdr.guest_ram_size != (uint32_t)mem.size ||
        hdr.guest_sp != current_sp ||
        hdr.payload_bytes == 0u ||
        hdr.payload_bytes > HMBTN_SAVESTATE_MAX_PAYLOAD) {
        if (ctx->log) {
            fprintf(ctx->log,
                    "HMBTN savestate: slot %d incompatible (ver=%u var=%u/%u crc=%08x/%08x sp=0x%x/0x%x)\n",
                    slot, hdr.version, hdr.variant_id, ctx->variant_id,
                    hdr.pack_crc32, ctx->pack_crc32, hdr.guest_sp, current_sp);
            fflush(ctx->log);
        }
        fclose(f);
        return HMBTN_SS_STATUS_INCOMPATIBLE;
    }

    const uint32_t expected_vram = (host->vram && host->vram_word_count > 0)
                                       ? (uint32_t)(host->vram_word_count * sizeof(uint16_t))
                                       : 0u;
    const uint32_t expected_wide = (host->wide_vram && host->wide_vram_word_count > 0)
                                       ? (uint32_t)(host->wide_vram_word_count * sizeof(uint16_t))
                                       : 0u;
    if (hdr.vram_bytes > expected_vram || hdr.wide_vram_bytes > expected_wide) {
        fclose(f);
        return HMBTN_SS_STATUS_INCOMPATIBLE;
    }

    uint8_t *payload = malloc(hdr.payload_bytes);
    if (!payload) {
        fclose(f);
        return HMBTN_SS_STATUS_ERROR;
    }
    const bool read_ok = fread(payload, 1u, hdr.payload_bytes, f) == hdr.payload_bytes;
    fclose(f);
    if (!read_ok || ss_crc32_update(0u, payload, hdr.payload_bytes) != hdr.payload_crc32) {
        if (ctx->log) {
            fprintf(ctx->log, "HMBTN savestate: slot %d payload truncated or CRC mismatch\n", slot);
            fflush(ctx->log);
        }
        free(payload);
        return HMBTN_SS_STATUS_ERROR;
    }

    /* Stage and validate the entire payload BEFORE mutating live game state */
    ByteReader r = { .data = payload, .len = hdr.payload_bytes, .pos = 0u, .err = false };
    const uint8_t *saved_ram = br_slice(&r, hdr.guest_ram_size);
    const uint8_t *saved_vram = hdr.vram_bytes ? br_slice(&r, hdr.vram_bytes) : NULL;
    const uint8_t *saved_wide = hdr.wide_vram_bytes ? br_slice(&r, hdr.wide_vram_bytes) : NULL;

    PenyuDisplayEnv saved_display;
    PenyuDrawEnv saved_draw;
    br_read(&r, &saved_display, sizeof saved_display);
    br_read(&r, &saved_draw, sizeof saved_draw);

    uint32_t has_sound = 0;
    br_read(&r, &has_sound, sizeof has_sound);
    SavedVabBankMeta bank_metas[PENYU_VAB_SLOT_COUNT];
    uint8_t *new_banks[PENYU_VAB_SLOT_COUNT];
    memset(bank_metas, 0, sizeof bank_metas);
    memset(new_banks, 0, sizeof new_banks);
    size_t new_allocated = 0u;
    PenyuSoundSequence saved_seqs[PENYU_SEQ_SLOT_COUNT];
    memset(saved_seqs, 0, sizeof saved_seqs);

    if (!r.err && has_sound) {
        const size_t budget = host->sound_assets ? host->sound_assets->limit : (64u * 1024u * 1024u);
        for (size_t i = 0; i < PENYU_VAB_SLOT_COUNT && !r.err; ++i) {
            br_read(&r, &bank_metas[i], sizeof bank_metas[i]);
            if (r.err)
                break;
            if (bank_metas[i].has_data) {
                if (bank_metas[i].header_bytes > budget ||
                    bank_metas[i].sample_bytes > budget - bank_metas[i].header_bytes) {
                    r.err = true;
                    break;
                }
                const size_t total = (size_t)(bank_metas[i].header_bytes + bank_metas[i].sample_bytes);
                if (total == 0u || total > budget - new_allocated) {
                    r.err = true;
                    break;
                }
                const uint8_t *bank_slice = br_slice(&r, total);
                if (!bank_slice)
                    break;
                new_banks[i] = malloc(total);
                if (!new_banks[i]) {
                    r.err = true;
                    break;
                }
                memcpy(new_banks[i], bank_slice, total);
                new_allocated += total;
            }
        }
        br_read(&r, saved_seqs, sizeof saved_seqs);
    }

    uint32_t has_spu = 0;
    SavedSpuPod spu_pod;
    memset(&spu_pod, 0, sizeof spu_pod);
    br_read(&r, &has_spu, sizeof has_spu);
    if (!r.err && has_spu)
        br_read(&r, &spu_pod, sizeof spu_pod);

    uint32_t has_xa = 0;
    SavedXaPod xa_pod;
    memset(&xa_pod, 0, sizeof xa_pod);
    br_read(&r, &has_xa, sizeof has_xa);
    if (!r.err && has_xa)
        br_read(&r, &xa_pod, sizeof xa_pod);

    uint32_t has_mixer = 0;
    SavedMixerPod mix_pod;
    memset(&mix_pod, 0, sizeof mix_pod);
    br_read(&r, &has_mixer, sizeof has_mixer);
    if (!r.err && has_mixer)
        br_read(&r, &mix_pod, sizeof mix_pod);

    if (r.err || r.pos != r.len) {
        for (size_t i = 0; i < PENYU_VAB_SLOT_COUNT; ++i)
            free(new_banks[i]);
        free(payload);
        return HMBTN_SS_STATUS_ERROR;
    }

    /* All checks and allocations succeeded: commit atomically to live host state */
    memcpy(mem.data, saved_ram, hdr.guest_ram_size);
    if (saved_vram && host->vram)
        memcpy(host->vram, saved_vram, hdr.vram_bytes);
    if (saved_wide && host->wide_vram)
        memcpy(host->wide_vram, saved_wide, hdr.wide_vram_bytes);
    penyu_gpu_sync_hd_from_wide(host);
    host->display = saved_display;
    host->draw = saved_draw;
    host->config.world_frame = host->video.frame_no;
    host->config.guest_skip = (hdr.guest_skip != 0u);
    host->vram_force_mask_bit = (hdr.flags & 1u) != 0u;
    host->vram_skip_masked = (hdr.flags & 2u) != 0u;
    host->video.display_enabled = (hdr.flags & 8u) != 0u;
    if (host->video.ops.now_us) {
        host->video.next_vblank_us = host->video.ops.now_us(host->video.context) + 16683u;
        host->video.period_remainder = 0u;
    }

    if (has_sound && host->sound_assets) {
        for (size_t i = 0; i < PENYU_VAB_SLOT_COUNT; ++i) {
            free(host->sound_assets->banks[i].data);
            host->sound_assets->banks[i].data = new_banks[i];
            new_banks[i] = NULL;
            host->sound_assets->banks[i].header_bytes = (size_t)bank_metas[i].header_bytes;
            host->sound_assets->banks[i].sample_bytes = (size_t)bank_metas[i].sample_bytes;
            host->sound_assets->banks[i].transferred = (size_t)bank_metas[i].transferred;
            host->sound_assets->banks[i].generation = bank_metas[i].generation;
        }
        host->sound_assets->allocated = new_allocated;
        memcpy(host->sound_assets->sequences, saved_seqs, sizeof saved_seqs);
    } else {
        for (size_t i = 0; i < PENYU_VAB_SLOT_COUNT; ++i)
            free(new_banks[i]);
    }

    if (has_spu && host->spu) {
        host->spu->reserved = spu_pod.reserved;
        host->spu->mono = (spu_pod.mono != 0u);
        /* Rebind live host pointer (never restore stale PenyuHost* from a previous boot/core load address). */
        host->spu->sequence_context = spu_pod.sequence_context ? (uint64_t)(uintptr_t)host : 0u;
        memcpy(host->spu->voices, spu_pod.voices, sizeof host->spu->voices);
    }

    if (has_xa && host->xa) {
        host->xa->file = xa_pod.file;
        host->xa->channel = xa_pod.channel;
        host->xa->lba = xa_pod.lba;
        host->xa->next_sector = xa_pod.next_sector;
        host->xa->sector_fraction = xa_pod.sector_fraction;
        host->xa->previous[0] = xa_pod.previous[0];
        host->xa->previous[1] = xa_pod.previous[1];
        host->xa->previous2[0] = xa_pod.previous2[0];
        host->xa->previous2[1] = xa_pod.previous2[1];
        host->xa->active = (xa_pod.active != 0u);
        host->xa->source_ended = (xa_pod.source_ended != 0u);
    }

    if (has_mixer && host->pcm_mixer) {
        host->pcm_mixer->read_frame = 0u;
        host->pcm_mixer->queued_frames = 0u;
        host->pcm_mixer->source_step = mix_pod.source_step;
        host->pcm_mixer->source_phase = mix_pod.source_phase;
        host->pcm_mixer->frame_fraction = mix_pod.frame_fraction;
        host->pcm_mixer->master[0] = mix_pod.master[0];
        host->pcm_mixer->master[1] = mix_pod.master[1];
        host->pcm_mixer->serial[0] = mix_pod.serial[0];
        host->pcm_mixer->serial[1] = mix_pod.serial[1];
    }

    free(payload);

    if (ctx->log) {
        fprintf(ctx->log,
                "HMBTN savestate: loaded slot %d (%u bytes, sp=0x%x, frame=%u)\n",
                slot, hdr.payload_bytes, hdr.guest_sp, hdr.frame_no);
        fflush(ctx->log);
    }
    return HMBTN_SS_STATUS_LOADED;
}

void hmbtn_savestate_service(HmbtnSaveStateCtx *ctx, PenyuHost *host)
{
    if (!ctx || ctx->pending_op == HMBTN_SS_OP_NONE)
        return;
    const HmbtnSaveStateOp op = ctx->pending_op;
    const int slot = ctx->pending_slot;
    ctx->pending_op = HMBTN_SS_OP_NONE;
    ctx->pending_slot = 0;
    ctx->pending_ttl = 0u;

    HmbtnSaveStateStatus st = HMBTN_SS_STATUS_ERROR;
    if (op == HMBTN_SS_OP_SAVE)
        st = hmbtn_savestate_save_now(ctx, host, slot);
    else if (op == HMBTN_SS_OP_LOAD)
        st = hmbtn_savestate_load_now(ctx, host, slot);
    emit_notify(ctx, st, slot);
}

void hmbtn_savestate_tick_frame(HmbtnSaveStateCtx *ctx)
{
    if (!ctx || ctx->pending_op == HMBTN_SS_OP_NONE)
        return;
    if (ctx->pending_ttl > 0u) {
        --ctx->pending_ttl;
        if (ctx->pending_ttl == 0u) {
            const int slot = ctx->pending_slot;
            ctx->pending_op = HMBTN_SS_OP_NONE;
            ctx->pending_slot = 0;
            emit_notify(ctx, HMBTN_SS_STATUS_UNAVAILABLE, slot);
        }
    }
}
