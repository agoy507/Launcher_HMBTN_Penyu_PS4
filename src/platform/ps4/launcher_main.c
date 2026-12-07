#include "launcher/hmbtn_ota.h"
#include "launcher/hmbtn_patcher.h"
#include "launcher/msabi_bridge.h"
#include "launcher/pe64_loader.h"
#include "penyu_launcher_video.h"
#include "port_base/penyu_audio_ps4.h"
#include "port_base/penyu_memory_card.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define DATA_ROOT "/data/HMBTN_Launcher"
#define DLL_V2_PATH DATA_ROOT "/hmgame.dll"
#define PATCH_ID_V2_PATH DATA_ROOT "/patch_id.hmp"
#define PATCH_EN_V2_PATH DATA_ROOT "/patch_en.hmp"
#define EXE_V1_PATH DATA_ROOT "/HarvestMoonBTN.exe"
#define DISC_DIRECTORY DATA_ROOT "/disc"
#define CACHE_DIRECTORY DATA_ROOT "/cache"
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
    pe64_unload(&launcher.pe);
    penyu_sound_assets_destroy(&launcher.sound);
    penyu_ps4_audio_close(&launcher.audio);
    penyu_launcher_video_close(launcher.video);
    launcher.video = NULL;
    penyu_memory_cards_close(&launcher.cards);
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
    _Exit(0);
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
        "HMBTN DYNAMIC LAUNCHER v1.5",
        line1,
        line2,
        "SERVER: sipenyu.attractively.site",
        percent);
}

static bool on_ota_cancel_check(void *context)
{
    (void)context;
    return penyu_launcher_video_cancel_pressed(launcher.video);
}

static void on_patch_progress(void *context, const char *status_line, unsigned percent)
{
    const char *patch_label = context ? (const char *)context : DATA_ROOT;
    penyu_launcher_video_show_status(
        launcher.video,
        "HMBTN DYNAMIC LAUNCHER v1.5",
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
        .context = NULL,
        .settings_path = persistent_state ? SETTINGS_PATH : NULL,
    };
    penyu_launcher_video_set_menu_callbacks(launcher.video, &menu_callbacks);
    return true;
}

int main(void)
{
    launcher.host.diagnostics = stderr;
    const bool persistent_state = ensure_dir(DATA_ROOT);
    if (persistent_state) {
        ensure_dir(DISC_DIRECTORY);
        ensure_dir(CACHE_DIRECTORY);
    }
    launcher.log = persistent_state ? fopen(DATA_ROOT "/launcher.log", "w") : NULL;
    if (launcher.log)
        launcher.host.diagnostics = launcher.log;

    report("HMBTN Launcher: starting up");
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
            const HmbtnOtaResult ota_res = hmbtn_ota_sync_ps4(
                DATA_ROOT, preferred_variant,
                on_ota_progress, on_ota_cancel_check, NULL,
                launcher.host.diagnostics);
            fprintf(launcher.host.diagnostics, "HMBTN Launcher: OTA sync result=%d\n", (int)ota_res);
            fflush(launcher.host.diagnostics);
        }

        penyu_launcher_video_show_status(
            launcher.video,
            "HMBTN DYNAMIC LAUNCHER v1.5",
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
            "HMBTN DYNAMIC LAUNCHER v1.5",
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
