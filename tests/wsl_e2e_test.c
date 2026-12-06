#include "launcher/hmbtn_patcher.h"
#include "launcher/msabi_bridge.h"
#include "launcher/pe64_loader.h"
#include "port_base/penyu_host.h"
#include "port_base/penyu_memory_card.h"

#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

static Pe64Image *g_diag_img = NULL;
static uint64_t g_now_calls = 0;
static uint64_t g_poll_calls = 0;
static uint64_t g_present_calls = 0;

static void on_alarm(int sig, siginfo_t *info, void *uctx)
{
    (void)sig; (void)info;
    const ucontext_t *uc = (const ucontext_t *)uctx;
    const uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    const uintptr_t base = g_diag_img ? (uintptr_t)g_diag_img->base : 0;
    const uint64_t rva = (base && rip >= base && rip < base + g_diag_img->image_size)
                             ? (uint64_t)(rip - base)
                             : 0;
    fprintf(stderr, "\n[WATCHDOG] RIP=0x%" PRIxPTR " PE_RVA=0x%" PRIx64 " PE_VA=0x%" PRIx64
            " now=%" PRIu64 " poll=%" PRIu64 " present=%" PRIu64 "\n",
            rip, rva, rva ? (UINT64_C(0x140000000) + rva) : 0,
            g_now_calls, g_poll_calls, g_present_calls);
    if (g_diag_img && rva) {
        const char *best = "?";
        uint32_t best_rva = 0;
        for (size_t i = 0; i < g_diag_img->symbol_count; ++i) {
            if (g_diag_img->symbols[i].rva <= rva && g_diag_img->symbols[i].rva >= best_rva) {
                best_rva = g_diag_img->symbols[i].rva;
                best = g_diag_img->symbols[i].name;
            }
        }
        fprintf(stderr, "[WATCHDOG] nearest symbol: %s + 0x%" PRIx64 "\n", best, rva - best_rva);
    }
    _exit(124);
}

typedef struct {
    PenyuHost *host;
    uint64_t virtual_us;
    uint32_t presented_frames;
    uint32_t non_black_frames;
    uint32_t max_frames;
    uint32_t pcm_frames_total;
    bool scripted_new_game;
} HeadlessCtx;

static uint64_t hl_now_us(void *ctx)
{
    ++g_now_calls;
    HeadlessCtx *c = (HeadlessCtx *)ctx;
    /* Advance 2ms per clock read so pending VBlanks drain cleanly (1 VBlank = ~16.68ms) */
    c->virtual_us += 2000u;
    return c->virtual_us;
}

static void hl_sleep_us(void *ctx, uint32_t us)
{
    HeadlessCtx *c = (HeadlessCtx *)ctx;
    c->virtual_us += us;
}

static void hl_poll_input(void *ctx)
{
    ++g_poll_calls;
    HeadlessCtx *c = (HeadlessCtx *)ctx;
    const uint32_t f = c->presented_frames;
    uint32_t held = 0;

    if (c->scripted_new_game) {
        /*
         * Scripted inputs to advance through:
         * - Logos / Title screen -> New Game (Cross)
         * - Name / Birthday / Farm / Dog confirmation -> Opening Cutscene -> Live Farm
         */
        if (f >= 60 && f < 66) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 100 && f < 106) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 150 && f < 156) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 200 && f < 206) held = PORT_BASE_BUTTON_OPTIONS;
        else if (f >= 240 && f < 246) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 280 && f < 286) held = PORT_BASE_BUTTON_OPTIONS;
        else if (f >= 320 && f < 326) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 360 && f < 366) held = PORT_BASE_BUTTON_OPTIONS;
        else if (f >= 400 && f < 406) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 440 && f < 446) held = PORT_BASE_BUTTON_CROSS;
        else if (f >= 480 && (f % 30) < 4) held = PORT_BASE_BUTTON_CROSS;
    }

    const uint32_t prev = c->host->input.held;
    c->host->input = (PortBaseInputState){
        .held = held,
        .pressed = held & ~prev,
        .released = prev & ~held,
    };
}

static void hl_present(void *ctx, bool enabled)
{
    ++g_present_calls;
    HeadlessCtx *c = (HeadlessCtx *)ctx;
    ++c->presented_frames;

    if (enabled && c->host->vram && c->host->display.width > 0 && c->host->display.height > 0) {
        const PenyuDisplayEnv d = c->host->display;
        uint32_t non_zero = 0;
        const int x0 = d.x >= 0 ? d.x : 0;
        const int y0 = d.y >= 0 ? d.y : 0;
        const int w = d.width;
        const int h = d.height;
        for (int y = 0; y < h && y0 + y < PENYU_VRAM_BANK_HEIGHT; y += 8) {
            for (int x = 0; x < w && x0 + x < PENYU_VRAM_WIDTH; x += 8) {
                if (c->host->vram[(size_t)(y0 + y) * PENYU_VRAM_WIDTH + (size_t)(x0 + x)] != 0)
                    ++non_zero;
            }
        }
        if (non_zero > 0)
            ++c->non_black_frames;
    }

    if (c->presented_frames % 100u == 0u) {
        fprintf(stderr, "[E2E] frame=%u non_black=%u disp=%dx%d@(%d,%d) pcm=%u\n",
                c->presented_frames, c->non_black_frames,
                c->host->display.width, c->host->display.height,
                c->host->display.x, c->host->display.y,
                c->pcm_frames_total);
    }

    if (c->presented_frames >= c->max_frames) {
        /* Clean test stop via wasm_rt_trap(WASM_RT_TRAP_EXHAUSTION) */
        wasm_rt_trap(WASM_RT_TRAP_EXHAUSTION);
    }
}

static bool hl_pcm_submit(void *ctx, const int16_t *stereo, size_t frames)
{
    (void)stereo;
    HeadlessCtx *c = (HeadlessCtx *)ctx;
    c->pcm_frames_total += (uint32_t)frames;
    return true;
}

static void progress_cb(void *ctx, const char *line, unsigned pct)
{
    (void)ctx;
    fprintf(stderr, "[PATCH %3u%%] %s\n", pct, line);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <pe_path> <disc_dir> <cache_dir> [variant_id] [frames] [patch_path]\n", argv[0]);
        return 2;
    }
    const char *exe_path = argv[1];
    const char *disc_dir = argv[2];
    const char *cache_dir = argv[3];
    const uint32_t variant_id = argc >= 5 ? (uint32_t)strtoul(argv[4], NULL, 10) : 1u;
    const uint32_t max_frames = argc >= 6 ? (uint32_t)strtoul(argv[5], NULL, 10) : 300u;
    const char *patch_path = argc >= 7 ? argv[6] : exe_path;

    char err[512] = {0};
    HmbtnPatchedLayout layout;

    fprintf(stderr, "=== Phase 1: HMBTNHPS/HMBTNHP1 Patcher (cold build) ===\n");
    if (!hmbtn_patcher_prepare(patch_path, disc_dir, cache_dir, variant_id,
                               &layout, progress_cb, NULL, stderr, err, sizeof err)) {
        fprintf(stderr, "PATCH FAILED: %s\n", err);
        return 1;
    }
    fprintf(stderr, "Patch OK: variant=%u targets=%zu from_cache=%d\n",
            layout.variant_id, layout.count, layout.from_cache ? 1 : 0);

    fprintf(stderr, "=== Phase 2: HMBTNHPS/HMBTNHP1 Patcher (warm cache HIT check) ===\n");
    HmbtnPatchedLayout layout2;
    if (!hmbtn_patcher_prepare(patch_path, disc_dir, cache_dir, variant_id,
                               &layout2, progress_cb, NULL, stderr, err, sizeof err) ||
        !layout2.from_cache) {
        fprintf(stderr, "CACHE HIT CHECK FAILED: %s\n", err);
        return 1;
    }

    fprintf(stderr, "=== Phase 3: PE64 Load + Reloc + IAT + ms_abi Hooks ===\n");
    Pe64Image img;
    if (!pe64_load_file(exe_path, &img, hmbtn_pe64_resolve_import, NULL, stderr, err, sizeof err)) {
        fprintf(stderr, "PE64 LOAD FAILED: %s\n", err);
        return 1;
    }
    if (!hmbtn_pe64_install_hooks(&img, stderr, err, sizeof err) ||
        !pe64_finalize_protections(&img, stderr, err, sizeof err)) {
        fprintf(stderr, "PE64 HOOK/PROTECT FAILED: %s\n", err);
        pe64_unload(&img);
        return 1;
    }

    fprintf(stderr, "=== Phase 4: Live PE64 Native Execution (%u frames, variant=%u) ===\n",
            max_frames, layout.variant_id);
    PenyuHost host = {0};
    PenyuDisc disc = {0};
    PenyuMemoryCards cards = {0};
    PenyuSoundAssets sound = {0};
    PenyuPcmMixer mixer = {0};
    PenyuSpu spu = {0};
    PenyuXaStream xa = {0};

    host.diagnostics = stderr;
    if (!penyu_disc_open_assets(&disc, cache_dir, layout.assets, layout.count)) {
        fprintf(stderr, "DISC MOUNT FAILED\n");
        pe64_unload(&img);
        return 1;
    }
    host.disc = &disc;
    host.vram = calloc(PENYU_VRAM_WORDS, sizeof *host.vram);
    host.vram_word_count = PENYU_VRAM_WORDS;
    host.wide_vram = calloc(PENYU_WIDE_VRAM_WORDS, sizeof *host.wide_vram);
    host.wide_vram_word_count = PENYU_WIDE_VRAM_WORDS;
    host.config.widescreen_margin = PENYU_WIDE_MARGIN;
    host.draw.right = PENYU_VRAM_WIDTH - 1;
    host.draw.bottom = PENYU_VRAM_BANK_HEIGHT - 1;

    if (!penyu_memory_cards_open(&cards, "", "")) {
        fprintf(stderr, "MC INIT FAILED\n");
        return 1;
    }
    host.memory_cards = &cards;

    HeadlessCtx hl = {
        .host = &host,
        .max_frames = max_frames,
        .scripted_new_game = true,
    };
    const PenyuHostVideoOps vops = {
        .now_us = hl_now_us,
        .sleep_us = hl_sleep_us,
        .poll_input = hl_poll_input,
        .present = hl_present,
    };
    if (!penyu_host_video_init(&host.video, vops, &hl)) {
        fprintf(stderr, "VIDEO INIT FAILED\n");
        return 1;
    }
    penyu_sound_assets_init(&sound, 64u * 1024u * 1024u);
    if (!penyu_pcm_mixer_init(&mixer, hl_pcm_submit, &hl) ||
        !penyu_spu_init(&spu, &sound, &mixer) ||
        !penyu_xa_init(&xa, penyu_pcm_mixer_xa_output(), &mixer)) {
        fprintf(stderr, "AUDIO INIT FAILED\n");
        return 1;
    }
    host.sound_assets = &sound;
    host.pcm_mixer = &mixer;
    host.spu = &spu;
    host.xa = &xa;

    g_diag_img = &img;
    struct sigaction sa = {0};
    sa.sa_sigaction = on_alarm;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGALRM, &sa, NULL);
    alarm(30);

    const wasm_rt_trap_t trap = hmbtn_pe64_run_module(&img, &host, layout.variant_id, stderr, err, sizeof err);
    alarm(0);
    fprintf(stderr, "=== Result: trap=%d presented=%u non_black=%u pcm_frames=%u ===\n",
            (int)trap, hl.presented_frames, hl.non_black_frames, hl.pcm_frames_total);

    penyu_sound_assets_destroy(&sound);
    penyu_memory_cards_close(&cards);
    penyu_disc_close_assets(&disc);
    free(host.wide_vram);
    free(host.vram);
    pe64_unload(&img);

    if (trap != WASM_RT_TRAP_EXHAUSTION || hl.presented_frames < max_frames || hl.non_black_frames == 0) {
        fprintf(stderr, "E2E VERIFICATION FAILED (trap=%d, frames=%u, non_black=%u)\n",
                (int)trap, hl.presented_frames, hl.non_black_frames);
        return 1;
    }
    fprintf(stderr, "E2E VERIFICATION PASSED!\n");
    return 0;
}
