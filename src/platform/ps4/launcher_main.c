#include "launcher/hmbtn_ota.h"
#include "launcher/hmbtn_patcher.h"
#include "launcher/hmbtn_savestate.h"
#include "launcher/msabi_bridge.h"
#include "launcher/pe64_loader.h"
#include "penyu_launcher_video.h"
#include "port_base/penyu_audio_ps4.h"
#include "port_base/penyu_memory_card.h"

#include <errno.h>
#include <orbis/SystemService.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define LAUNCHER_VERSION_TAG "v1.16.2"
#define DATA_ROOT "/data/HMBTN_Launcher"
#define DLL_V2_PATH DATA_ROOT "/hmgame.dll"
#define PATCH_ID_V2_PATH DATA_ROOT "/patch_id.hmp"
#define PATCH_EN_V2_PATH DATA_ROOT "/patch_en.hmp"
#define EXE_V1_PATH DATA_ROOT "/HarvestMoonBTN.exe"
#define DISC_DIRECTORY DATA_ROOT "/disc"
#define CACHE_DIRECTORY DATA_ROOT "/cache"
#define STATES_DIRECTORY DATA_ROOT "/states"
#define SETTINGS_PATH DATA_ROOT "/settings.cfg"

static bool file_exists(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static struct {
    PenyuHost host;
    PenyuDisc disc;
    PenyuMemoryCards cards;
    PenyuLauncherVideo *video;
    PenyuPs4Audio audio;
    PenyuSoundAssets sound;
    PenyuPcmMixer mixer;
    PenyuSpu spu;
    PenyuXaStream xa;
    Pe64Image pe;
    HmbtnSaveStateCtx savestate;
    FILE *log;
} launcher;

static void report(const char *message)
{
    FILE *out = launcher.host.diagnostics ? launcher.host.diagnostics : stderr;
    fprintf(out, "%s\n", message);
    fflush(out);
}

static void on_menu_volume(void *context, int percent)
{
    (void)context;
    penyu_ps4_audio_set_volume(&launcher.audio, percent);
}

static void cleanup_all(void)
{
    penyu_gpu_shutdown_workers();
    pe64_unload(&launcher.pe);
    penyu_sound_assets_destroy(&launcher.sound);
    penyu_ps4_audio_close(&launcher.audio);
    penyu_launcher_video_close(launcher.video);
    launcher.video = NULL;
    penyu_memory_cards_close(&launcher.cards);
    free(launcher.host.hd_vram);
    launcher.host.hd_vram = NULL;
    free(launcher.host.wide_vram);
    launcher.host.wide_vram = NULL;
    free(launcher.host.vram);
    launcher.host.vram = NULL;
    penyu_disc_close_assets(&launcher.disc);
    if (launcher.log) {
        fclose(launcher.log);
        launcher.log = NULL;
    }
}

static void on_menu_quit(void *context)
{
    (void)context;
    report("HMBTN Launcher: user requested quit from menu");
    cleanup_all();
    sceSystemServiceLoadExec("exit", NULL);
    _Exit(0);
}

static bool on_menu_state_exists(void *context, int slot)
{
    (void)context;
    return hmbtn_savestate_slot_exists(&launcher.savestate, slot);
}

static void on_menu_state_save(void *context, int slot)
{
    (void)context;
    hmbtn_savestate_request(&launcher.savestate, HMBTN_SS_OP_SAVE, slot);
}

static void on_menu_state_load(void *context, int slot)
{
    (void)context;
    hmbtn_savestate_request(&launcher.savestate, HMBTN_SS_OP_LOAD, slot);
}

static void on_menu_state_tick(void *context)
{
    (void)context;
    hmbtn_savestate_tick_frame(&launcher.savestate);
}

static void on_host_service_requests(void *context)
{
    (void)context;
    hmbtn_savestate_service(&launcher.savestate, &launcher.host);
}

static void on_savestate_notify(void *context, HmbtnSaveStateStatus status, int slot)
{
    (void)context;
    const bool en = penyu_launcher_video_is_english(launcher.video);
    char msg[64];
    switch (status) {
    case HMBTN_SS_STATUS_SAVED:
        snprintf(msg, sizeof msg, en ? "STATE %d SAVED!" : "STATE %d TERSIMPAN!", slot);
        penyu_launcher_video_show_toast(launcher.video, msg, false);
        break;
    case HMBTN_SS_STATUS_LOADED:
        snprintf(msg, sizeof msg, en ? "STATE %d LOADED!" : "STATE %d DIMUAT!", slot);
        penyu_launcher_video_show_toast(launcher.video, msg, false);
        break;
    case HMBTN_SS_STATUS_EMPTY:
        snprintf(msg, sizeof msg, en ? "SLOT %d IS EMPTY" : "SLOT %d KOSONG", slot);
        penyu_launcher_video_show_toast(launcher.video, msg, true);
        break;
    case HMBTN_SS_STATUS_INCOMPATIBLE:
        snprintf(msg, sizeof msg, en ? "STATE %d MISMATCH" : "STATE %d TIDAK COCOK", slot);
        penyu_launcher_video_show_toast(launcher.video, msg, true);
        break;
    case HMBTN_SS_STATUS_UNAVAILABLE:
        snprintf(msg, sizeof msg, en ? "CANNOT USE HERE" : "TIDAK BISA DI SCENE INI");
        penyu_launcher_video_show_toast(launcher.video, msg, true);
        break;
    default:
        snprintf(msg, sizeof msg, en ? "STATE %d ERROR" : "STATE %d GAGAL", slot);
        penyu_launcher_video_show_toast(launcher.video, msg, true);
        break;
    }
}

static bool discard_pcm(void *context, const int16_t *stereo, size_t frames)
{
    (void)context;
    (void)stereo;
    (void)frames;
    return true;
}

static bool ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0)
        return true;
    if (errno == EEXIST) {
        struct stat st;
        return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
}

static void ensure_card_file_exists(const char *path, const uint8_t *image)
{
    if (!path || !path[0] || !image)
        return;
    struct stat status;
    if (stat(path, &status) == 0 || errno != ENOENT)
        return;
    FILE *file = fopen(path, "wb");
    if (!file)
        return;
    const bool ok = fwrite(image, 1, PENYU_MEMORY_CARD_BYTES, file) == PENYU_MEMORY_CARD_BYTES &&
                    fflush(file) == 0;
    if (fclose(file) != 0 || !ok)
        remove(path);
}

static uint32_t load_preferred_variant(void)
{
    FILE *f = fopen(SETTINGS_PATH, "r");
    if (!f)
        return 1u; /* Default: Indonesian (gameid) */
    uint32_t variant = 1u;
    char line[64];
    while (fgets(line, sizeof line, f)) {
        int val = 0;
        if (strncmp(line, "variant=en", 10) == 0 || strncmp(line, "variant=EN", 10) == 0)
            variant = 0u;
        else if (strncmp(line, "variant=id", 10) == 0 || strncmp(line, "variant=ID", 10) == 0)
            variant = 1u;
        else if (sscanf(line, "variant=%d", &val) == 1 && (val == 0 || val == 1))
            variant = (uint32_t)val;
    }
    fclose(f);
    return variant;
}

static bool load_ota_enabled(void)
{
    FILE *f = fopen(SETTINGS_PATH, "r");
    if (!f)
        return true; /* Enabled by default; add ota=0 in settings.cfg to disable */
    bool enabled = true;
    char line[64];
    while (fgets(line, sizeof line, f)) {
        int val = 1;
        if (sscanf(line, "ota=%d", &val) == 1)
            enabled = (val != 0);
    }
    fclose(f);
    return enabled;
}

static void on_ota_progress(void *context, const char *line1, const char *line2, int percent)
{
    (void)context;
    penyu_launcher_video_show_status(
        launcher.video,
        "HMBTN DYNAMIC LAUNCHER " LAUNCHER_VERSION_TAG,
        line1,
        line2,
        "SERVER: sipenyu.attractively.site",
        percent);
}

static void on_selfupdate_progress(void *context, const char *line1, const char *line2, int percent)
{
    (void)context;
    penyu_launcher_video_show_status(
        launcher.video,
        "HMBTN LAUNCHER - SELF UPDATE",
        line1,
        line2,
        "GITHUB: agoy507/Launcher_HMBTN_Penyu_PS4",
        percent);
}

static bool on_ota_cancel_check(void *context)
{
    (void)context;
    return penyu_launcher_video_cancel_pressed(launcher.video);
}

static bool on_ota_confirm(void *context, const HmbtnOtaManifest *mf,
                           bool dll_update, bool patch_update)
{
    (void)context;
    const bool en = penyu_launcher_video_is_english(launcher.video);
    const unsigned dll_v = mf ? mf->win_x64.version : 0u;
    const unsigned patch_v = mf ? (mf->patch_id.present ? mf->patch_id.version : mf->patch_en.version) : 0u;

    char line1[96];
    if (dll_update && patch_update) {
        snprintf(line1, sizeof line1,
                 en ? "NEW PENYU GAME UPDATE: DLL B%u + PATCH B%u"
                    : "UPDATE GAME PENYU: DLL B%u + PATCH B%u",
                 dll_v, patch_v);
    } else if (dll_update) {
        snprintf(line1, sizeof line1,
                 en ? "NEW PENYU ENGINE UPDATE: HMGAME.DLL B%u"
                    : "UPDATE BARU PENYU: HMGAME.DLL B%u",
                 dll_v);
    } else {
        snprintf(line1, sizeof line1,
                 en ? "NEW PENYU PATCH UPDATE: PATCH B%u"
                    : "UPDATE BARU PENYU: PATCH B%u",
                 patch_v);
    }

    const char *title = en ? "PENYU GAME UPDATE AVAILABLE" : "UPDATE GAME PENYU TERSEDIA";
    const char *line2 = en ? "SAVE DIARY FIRST! OLD SAVE STATES MAY FAIL."
                           : "PERHATIAN: SAVE DIARY DULU SEBELUM UPDATE!";
    const char *line3 = en ? "PRESS [O] TO DEFER & PLAY YOUR LOCAL VERSION."
                           : "TEKAN [O] UNTUK TUNDA & MAIN VERSI SEKARANG.";
    const char *footer = en ? "[X] UPDATE NOW    [O] DEFER"
                            : "[X] UPDATE SEKARANG    [O] TUNDA DULU";
    return penyu_launcher_video_wait_prompt(launcher.video, title, line1, line2, line3, footer) != 0;
}

static void on_patch_progress(void *context, const char *status_line, unsigned percent)
{
    const char *patch_label = context ? (const char *)context : DATA_ROOT;
    penyu_launcher_video_show_status(
        launcher.video,
        "HMBTN DYNAMIC LAUNCHER " LAUNCHER_VERSION_TAG,
        status_line,
        patch_label,
        "DISC: " DISC_DIRECTORY,
        (int)percent);
}

static bool init_base_services(bool persistent_state)
{
    PenyuHost *host = &launcher.host;
    host->vram = calloc(PENYU_VRAM_WORDS, sizeof *host->vram);
    if (!host->vram) {
        report("HMBTN Launcher: cannot allocate VRAM");
        return false;
    }
    host->vram_word_count = PENYU_VRAM_WORDS;
    host->wide_vram = calloc(PENYU_WIDE_VRAM_WORDS, sizeof *host->wide_vram);
    if (host->wide_vram) {
        host->wide_vram_word_count = PENYU_WIDE_VRAM_WORDS;
        host->config.widescreen_margin = PENYU_WIDE_MARGIN;
    }
    host->hd_vram = calloc(PENYU_HD_VRAM_WORDS, sizeof *host->hd_vram);
    if (host->hd_vram) {
        host->hd_vram_word_count = PENYU_HD_VRAM_WORDS;
        host->config.hd_scale = 2;   /* Default: True 2x HD Internal Resolution (852x480) */
        host->config.tex_filter = 1; /* Default: Sharp-Bilinear anti-alias on 3D & 2D sprites */
    }
    host->draw.right = PENYU_VRAM_WIDTH - 1;
    host->draw.bottom = PENYU_VRAM_BANK_HEIGHT - 1;

    const char *slot1 = persistent_state ? DATA_ROOT "/slot1.mcr" : "";
    const char *slot2 = persistent_state ? DATA_ROOT "/slot2.mcr" : "";
    if (!penyu_memory_cards_open(&launcher.cards, slot1, slot2)) {
        report("HMBTN Launcher: cannot load memory cards");
        return false;
    }
    if (persistent_state) {
        ensure_card_file_exists(slot1, launcher.cards.ports[0].image);
        ensure_card_file_exists(slot2, launcher.cards.ports[1].image);
    }
    host->memory_cards = &launcher.cards;

    launcher.video = penyu_launcher_video_open(host);
    if (!launcher.video) {
        report("HMBTN Launcher: cannot initialize video/input");
        return false;
    }

    const bool audio_ready = penyu_ps4_audio_open(&launcher.audio);
    if (!audio_ready)
        report("HMBTN Launcher: AudioOut unavailable, continuing without sound");
    penyu_sound_assets_init(&launcher.sound, 64u * 1024u * 1024u);
    if (!penyu_pcm_mixer_init(&launcher.mixer, audio_ready ? penyu_ps4_audio_submit : discard_pcm,
                              &launcher.audio) ||
        !penyu_spu_init(&launcher.spu, &launcher.sound, &launcher.mixer) ||
        !penyu_xa_init(&launcher.xa, penyu_pcm_mixer_xa_output(), &launcher.mixer)) {
        report("HMBTN Launcher: cannot initialize sound mixer");
        return false;
    }
    host->sound_assets = &launcher.sound;
    host->pcm_mixer = &launcher.mixer;
    host->spu = &launcher.spu;
    host->xa = &launcher.xa;

    const PenyuLauncherMenuCallbacks menu_callbacks = {
        .set_volume = on_menu_volume,
        .request_quit = on_menu_quit,
        .state_slot_exists = on_menu_state_exists,
        .request_state_save = on_menu_state_save,
        .request_state_load = on_menu_state_load,
        .tick_state_frame = on_menu_state_tick,
        .context = NULL,
        .settings_path = persistent_state ? SETTINGS_PATH : NULL,
    };
    launcher.host.config.service_requests = on_host_service_requests;
    launcher.host.config.service_context = NULL;
    penyu_launcher_video_set_menu_callbacks(launcher.video, &menu_callbacks);
    return true;
}

__attribute__((visibility("default"))) int hmbtn_core_main(int skip_self_update)
{
    launcher.host.diagnostics = stderr;
    const bool persistent_state = ensure_dir(DATA_ROOT);
    if (persistent_state) {
        ensure_dir(DISC_DIRECTORY);
        ensure_dir(CACHE_DIRECTORY);
    }
    launcher.log = persistent_state ? fopen(DATA_ROOT "/launcher.log", skip_self_update ? "a" : "w") : NULL;
    if (launcher.log)
        launcher.host.diagnostics = launcher.log;

    report("HMBTN Launcher: core " LAUNCHER_VERSION_TAG " starting up");
    if (!init_base_services(persistent_state)) {
        cleanup_all();
        return EXIT_FAILURE;
    }

    const uint32_t preferred_variant = load_preferred_variant();
    const bool ota_enabled = load_ota_enabled();
    HmbtnPatchedLayout layout;
    char err[512] = {0};

    /* Loop allows user to FTP missing files and press X to retry without closing the app */
    for (;;) {
        err[0] = '\0';
        if (persistent_state && ota_enabled) {
            HmbtnGithubRelease gh_rel;
            if (!skip_self_update &&
                hmbtn_ota_check_github_release_ps4(LAUNCHER_VERSION_TAG, &gh_rel,
                                                   launcher.host.diagnostics)) {
                char l1[96], l2[96], l3[96];
                snprintf(l1, sizeof l1, "UPDATE LAUNCHER BARU: %s (LOKAL: %s)",
                         gh_rel.tag_name, LAUNCHER_VERSION_TAG);
                snprintf(l2, sizeof l2, "UNDUH & INSTALL OTOMATIS DARI GITHUB");
                if (gh_rel.asset_size > 0u) {
                    snprintf(l3, sizeof l3, "PKG: %.1f MB -> /data/pkg/",
                             (double)gh_rel.asset_size / 1048576.0);
                } else {
                    snprintf(l3, sizeof l3, "TARGET: " HMBTN_PKG_DEST_PATH);
                }
                const int do_update = penyu_launcher_video_wait_prompt(
                    launcher.video,
                    "HMBTN LAUNCHER - UPDATE TERSEDIA",
                    l1, l2, l3,
                    "[X] UPDATE SEKARANG    [O] LEWATI");
                if (do_update) {
                    const HmbtnSelfUpdateResult ures = hmbtn_ota_download_and_install_pkg_ps4(
                        &gh_rel, on_selfupdate_progress, on_ota_cancel_check, NULL,
                        launcher.host.diagnostics);
                    if (ures == HMBTN_SELFUPDATE_BGFT_STARTED) {
                        penyu_launcher_video_show_status(
                            launcher.video,
                            "HMBTN LAUNCHER - SELF UPDATE",
                            "INSTALL OTOMATIS DIMULAI (BGFT)!",
                            "KELUAR KE XMB UNTUK MENYELESAIKAN INSTALL...",
                            "BUKA ULANG LAUNCHER SETELAH NOTIFIKASI SELESAI",
                            100);
                        sceKernelUsleep(1800000u);
                        cleanup_all();
                        sceSystemServiceLoadExec("exit", NULL);
                        return 0;
                    } else if (ures == HMBTN_SELFUPDATE_SAVED_TO_DATA_PKG) {
                        const int cont = penyu_launcher_video_wait_prompt(
                            launcher.video,
                            "HMBTN LAUNCHER - PKG TERSIMPAN",
                            "PKG BARU SUDAH DISIMPAN DI /data/pkg/",
                            "INSTALL LEWAT GOLDHEN -> PACKAGE INSTALLER",
                            HMBTN_PKG_DEST_PATH,
                            "[X] LANJUT MAIN    [O] KELUAR KE XMB");
                        if (!cont) {
                            cleanup_all();
                            sceSystemServiceLoadExec("exit", NULL);
                            return 0;
                        }
                    } else if (ures == HMBTN_SELFUPDATE_FAILED) {
                        penyu_launcher_video_wait_prompt(
                            launcher.video,
                            "HMBTN LAUNCHER - UPDATE GAGAL",
                            "GAGAL MENGUNDUH PKG DARI GITHUB",
                            "CEK KONEKSI ATAU LOG DI /data/HMBTN_Launcher/",
                            "LANJUT MEMAKAI VERSI SAAT INI",
                            "[X] LANJUT MAIN    [O] LANJUT MAIN");
                    }
                }
            }

            const HmbtnOtaResult ota_res = hmbtn_ota_sync_ps4(
                DATA_ROOT, preferred_variant,
                on_ota_progress, on_ota_cancel_check, on_ota_confirm, NULL,
                launcher.host.diagnostics);
            fprintf(launcher.host.diagnostics, "HMBTN Launcher: OTA sync result=%d\n", (int)ota_res);
            fflush(launcher.host.diagnostics);
        }

        penyu_launcher_video_show_status(
            launcher.video,
            "HMBTN DYNAMIC LAUNCHER " LAUNCHER_VERSION_TAG,
            "CHECKING GAME FILES...",
            "V2.0: hmgame.dll + patch_id.hmp",
            "V1.X: HarvestMoonBTN.exe",
            -1);

        const char *pe_path = NULL;
        const char *patch_path = NULL;
        const char *mode_label = NULL;

        if (file_exists(DLL_V2_PATH)) {
            pe_path = DLL_V2_PATH;
            if (preferred_variant == 0u && file_exists(PATCH_EN_V2_PATH))
                patch_path = PATCH_EN_V2_PATH;
            else if (file_exists(PATCH_ID_V2_PATH))
                patch_path = PATCH_ID_V2_PATH;
            else if (file_exists(PATCH_EN_V2_PATH))
                patch_path = PATCH_EN_V2_PATH;
            mode_label = "MODE: V2.0 (hmgame.dll + .hmp)";
        } else if (file_exists(EXE_V1_PATH)) {
            pe_path = EXE_V1_PATH;
            patch_path = EXE_V1_PATH;
            mode_label = "MODE: V1.X (HarvestMoonBTN.exe)";
        }

        if (!pe_path || !patch_path) {
            report("HMBTN Launcher: missing game/patch files in " DATA_ROOT);
            const int retry = penyu_launcher_video_wait_prompt(
                launcher.video,
                "HMBTN LAUNCHER - SETUP REQUIRED",
                !pe_path
                    ? "UPLOAD hmgame.dll (V2.0) OR HarvestMoonBTN.exe (V1.X)"
                    : "FOUND hmgame.dll BUT MISSING patch_id.hmp / patch_en.hmp",
                "TARGET FOLDER: " DATA_ROOT "/",
                "DISC FOLDER: " DISC_DIRECTORY "/disc.bin",
                "[X] RETRY    [O] EXIT");
            if (retry)
                continue;
            cleanup_all();
            return EXIT_SUCCESS;
        }

        fprintf(launcher.host.diagnostics,
                "HMBTN Launcher: %s (pe=%s, patch=%s)\n", mode_label, pe_path, patch_path);
        fflush(launcher.host.diagnostics);

        if (!hmbtn_patcher_prepare(patch_path, DISC_DIRECTORY, CACHE_DIRECTORY,
                                   preferred_variant, &layout, on_patch_progress,
                                   (void *)mode_label,
                                   launcher.host.diagnostics, err, sizeof err)) {
            const int retry = penyu_launcher_video_wait_prompt(
                launcher.video,
                "HMBTN LAUNCHER - PATCH ERROR",
                err[0] ? err : "PATCH PREPARATION FAILED",
                "CHECK " DISC_DIRECTORY "/ (disc.bin OR A_FILE.BIN + STR/)",
                "LOG: " DATA_ROOT "/launcher.log",
                "[X] RETRY    [O] EXIT");
            if (retry)
                continue;
            cleanup_all();
            return EXIT_FAILURE;
        }

        penyu_launcher_video_show_status(
            launcher.video,
            "HMBTN DYNAMIC LAUNCHER " LAUNCHER_VERSION_TAG,
            "LOADING PE64 MODULE...",
            mode_label,
            layout.from_cache ? "ASSETS: CACHED" : "ASSETS: FRESHLY PATCHED",
            -1);

        if (!penyu_disc_open_assets(&launcher.disc, CACHE_DIRECTORY, layout.assets, layout.count)) {
            snprintf(err, sizeof err, "CANNOT MOUNT PATCHED ASSETS IN %s", CACHE_DIRECTORY);
            report(err);
            const int retry = penyu_launcher_video_wait_prompt(
                launcher.video,
                "HMBTN LAUNCHER - DISC ERROR",
                err,
                "DELETE " CACHE_DIRECTORY "/cache_state.txt AND RETRY",
                "LOG: " DATA_ROOT "/launcher.log",
                "[X] RETRY    [O] EXIT");
            if (retry)
                continue;
            cleanup_all();
            return EXIT_FAILURE;
        }
        launcher.host.disc = &launcher.disc;

        if (!pe64_load_file(pe_path, &launcher.pe, hmbtn_pe64_resolve_import, NULL,
                            launcher.host.diagnostics, err, sizeof err) ||
            !hmbtn_pe64_install_hooks(&launcher.pe, launcher.host.diagnostics, err, sizeof err) ||
            !pe64_finalize_protections(&launcher.pe, launcher.host.diagnostics, err, sizeof err)) {
            pe64_unload(&launcher.pe);
            penyu_disc_close_assets(&launcher.disc);
            launcher.host.disc = NULL;
            const int retry = penyu_launcher_video_wait_prompt(
                launcher.video,
                "HMBTN LAUNCHER - PE64 LOAD ERROR",
                err[0] ? err : "CANNOT LOAD PE64 MODULE",
                "SEE " DATA_ROOT "/launcher.log FOR EXACT CODE",
                "ENSURE GOLDHEN IS ACTIVE",
                "[X] RETRY    [O] EXIT");
            if (retry)
                continue;
            cleanup_all();
            return EXIT_FAILURE;
        }

        if (persistent_state) {
            hmbtn_savestate_init(&launcher.savestate, STATES_DIRECTORY,
                                 layout.variant_id, layout.pack_crc32,
                                 launcher.host.diagnostics);
            hmbtn_savestate_set_notify(&launcher.savestate, on_savestate_notify, NULL);
        }

        fprintf(launcher.host.diagnostics,
                "HMBTN Launcher: PE64 ready via %s, launching variant %u\n",
                pe64_backend_name(launcher.pe.backend), layout.variant_id);
        fflush(launcher.host.diagnostics);

        const wasm_rt_trap_t trap = hmbtn_pe64_run_module(
            &launcher.pe, &launcher.host, layout.variant_id,
            launcher.host.diagnostics, err, sizeof err);

        char trap_line[128];
        snprintf(trap_line, sizeof trap_line, "GUEST STOPPED (TRAP=%d) %s", (int)trap, err);
        report(trap_line);
        pe64_unload(&launcher.pe);
        penyu_disc_close_assets(&launcher.disc);
        launcher.host.disc = NULL;

        const int retry = penyu_launcher_video_wait_prompt(
            launcher.video,
            "HMBTN LAUNCHER - GUEST STOPPED",
            trap_line,
            "BACKEND: CHECK " DATA_ROOT "/launcher.log",
            "YOU CAN UPDATE EXE AND RETRY",
            "[X] RELAUNCH    [O] EXIT");
        if (!retry)
            break;
    }

    cleanup_all();
    return EXIT_SUCCESS;
}
