#include "launcher/elf64_core_loader.h"
#include "launcher/hmbtn_ota.h"
#include "penyu_launcher_video.h"

#include <SDL2/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <orbis/AppInstUtil.h>
#include <orbis/AudioOut.h>
#include <orbis/Bgft.h>
#include <orbis/Http.h>
#include <orbis/Net.h>
#include <orbis/Pad.h>
#include <orbis/Ssl.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Built-in fallback core compiled right into eboot.bin (unbrickable safety net). */
extern int hmbtn_core_main(int skip_self_update);

#define BOOT_BUILTIN_VERSION "v1.15.0"
#define BOOT_DATA_ROOT       "/data/HMBTN_Launcher"
#define BOOT_SETTINGS_PATH   BOOT_DATA_ROOT "/settings.cfg"
#define BOOT_LOG_PATH        BOOT_DATA_ROOT "/launcher.log"

typedef struct {
    const char *name;
    void *addr;
} HostSym;

#define SYM_FN(fn)   { #fn, (void *)(uintptr_t)(fn) }
#define SYM_DATA(d)  { #d,  (void *)&(d) }

static const HostSym k_host_syms[] = {
    /* libc / POSIX / math */
    SYM_FN(__errno_location),
    SYM_FN(_Exit),
    SYM_FN(abort),
    SYM_FN(atan2),
    { "bcmp", (void *)(uintptr_t)memcmp },
    SYM_FN(calloc),
    SYM_FN(close),
    SYM_FN(closedir),
    SYM_FN(cos),
    SYM_FN(exp2),
    SYM_FN(fclose),
    SYM_FN(fdopen),
    SYM_FN(ferror),
    SYM_FN(fflush),
    SYM_FN(fgetc),
    SYM_FN(fgets),
    SYM_FN(fopen),
    SYM_FN(fprintf),
    SYM_FN(fread),
    SYM_FN(free),
    SYM_FN(fscanf),
    SYM_FN(fseek),
    SYM_FN(fseeko),
    SYM_FN(fsync),
    SYM_FN(ftell),
    SYM_FN(ftello),
    SYM_FN(fwrite),
    SYM_FN(getenv),
    SYM_FN(isxdigit),
    SYM_FN(longjmp),
    SYM_FN(malloc),
    SYM_FN(memchr),
    SYM_FN(memcmp),
    SYM_FN(memcpy),
    SYM_FN(memmove),
    SYM_FN(memset),
    SYM_FN(mkdir),
    SYM_FN(mkstemp),
    SYM_FN(mmap),
    SYM_FN(munmap),
    SYM_FN(opendir),
    SYM_FN(qsort),
    SYM_FN(readdir),
    SYM_FN(realloc),
    SYM_FN(remove),
    SYM_FN(rename),
    SYM_FN(setjmp),
    SYM_FN(sin),
    SYM_FN(snprintf),
    SYM_FN(sscanf),
    SYM_FN(stat),
    SYM_DATA(stderr),
    SYM_FN(strcasecmp),
    SYM_FN(strchr),
    SYM_FN(strcmp),
    SYM_FN(strlen),
    SYM_FN(strncmp),
    SYM_FN(strrchr),
    SYM_FN(strstr),
    SYM_FN(tolower),
    SYM_FN(unlink),
    SYM_FN(vsnprintf),

    /* PS4 libSceAppInstUtil & libSceBgft */
    SYM_FN(sceAppInstUtilAppPrepareOverwritePkg),
    SYM_FN(sceAppInstUtilGetPrimaryAppSlot),
    SYM_FN(sceAppInstUtilInitialize),
    SYM_FN(sceAppInstUtilTerminate),
    SYM_FN(sceBgftServiceIntDebugDownloadRegisterPkg),
    SYM_FN(sceBgftServiceIntDownloadRegisterTaskByStorageEx),
    SYM_FN(sceBgftServiceIntDownloadStartTask),
    SYM_FN(sceBgftServiceIntInit),
    SYM_FN(sceBgftServiceIntTerm),

    /* PS4 libSceAudioOut */
    SYM_FN(sceAudioOutClose),
    SYM_FN(sceAudioOutInit),
    SYM_FN(sceAudioOutOpen),
    SYM_FN(sceAudioOutOutput),
    SYM_FN(sceAudioOutSetVolume),

    /* PS4 libSceHttp / libSceSsl / libSceNet */
    SYM_FN(sceHttpAddRequestHeader),
    SYM_FN(sceHttpCreateConnectionWithURL),
    SYM_FN(sceHttpCreateRequestWithURL),
    SYM_FN(sceHttpCreateTemplate),
    SYM_FN(sceHttpDeleteConnection),
    SYM_FN(sceHttpDeleteRequest),
    SYM_FN(sceHttpDeleteTemplate),
    SYM_FN(sceHttpGetAllResponseHeaders),
    SYM_FN(sceHttpGetResponseContentLength),
    SYM_FN(sceHttpGetStatusCode),
    SYM_FN(sceHttpInit),
    SYM_FN(sceHttpReadData),
    SYM_FN(sceHttpSendRequest),
    SYM_FN(sceHttpSetAutoRedirect),
    SYM_FN(sceHttpSetConnectTimeOut),
    SYM_FN(sceHttpSetRecvTimeOut),
    SYM_FN(sceHttpSetResolveTimeOut),
    SYM_FN(sceHttpSetResponseHeaderMaxSize),
    SYM_FN(sceHttpSetSendTimeOut),
    SYM_FN(sceHttpTerm),
    SYM_FN(sceHttpsSetSslCallback),
    SYM_FN(sceNetInit),
    SYM_FN(sceNetPoolCreate),
    SYM_FN(sceNetPoolDestroy),
    SYM_FN(sceNetTerm),
    SYM_FN(sceSslInit),
    SYM_FN(sceSslTerm),

    /* PS4 libkernel & threading */
    SYM_FN(sceKernelAllocateDirectMemory),
    SYM_FN(sceKernelCreateEqueue),
    SYM_FN(sceKernelDeleteEqueue),
    SYM_FN(sceKernelDlsym),
    SYM_FN(sceKernelGetProcessTime),
    SYM_FN(sceKernelLoadStartModule),
    SYM_FN(sceKernelMapDirectMemory),
    SYM_FN(sceKernelMapNamedFlexibleMemory),
    SYM_FN(sceKernelMprotect),
    SYM_FN(sceKernelMunmap),
    SYM_FN(sceKernelReleaseDirectMemory),
    SYM_FN(sceKernelReserveVirtualRange),
    SYM_FN(sceKernelUsleep),
    SYM_FN(sceKernelWaitEqueue),
    SYM_FN(scePthreadAttrDestroy),
    SYM_FN(scePthreadAttrInit),
    SYM_FN(scePthreadAttrSetaffinity),
    SYM_FN(scePthreadAttrSetstacksize),
    SYM_FN(scePthreadCondBroadcast),
    SYM_FN(scePthreadCondDestroy),
    SYM_FN(scePthreadCondInit),
    SYM_FN(scePthreadCondSignal),
    SYM_FN(scePthreadCondWait),
    SYM_FN(scePthreadCreate),
    SYM_FN(scePthreadJoin),
    SYM_FN(scePthreadMutexDestroy),
    SYM_FN(scePthreadMutexInit),
    SYM_FN(scePthreadMutexLock),
    SYM_FN(scePthreadMutexUnlock),

    /* PS4 Pad / System / User / VideoOut / Sysmodule */
    SYM_FN(scePadClose),
    SYM_FN(scePadGetHandle),
    SYM_FN(scePadInit),
    SYM_FN(scePadOpen),
    SYM_FN(scePadReadState),
    SYM_FN(sceSysmoduleLoadModuleInternal),
    SYM_FN(sceSystemServiceHideSplashScreen),
    SYM_FN(sceSystemServiceLoadExec),
    SYM_FN(sceUserServiceGetInitialUser),
    SYM_FN(sceUserServiceInitialize),
    SYM_FN(sceUserServiceTerminate),
    SYM_FN(sceVideoOutAddFlipEvent),
    SYM_FN(sceVideoOutClose),
    SYM_FN(sceVideoOutIsFlipPending),
    SYM_FN(sceVideoOutOpen),
    SYM_FN(sceVideoOutRegisterBuffers),
    SYM_FN(sceVideoOutSetBufferAttribute),
    SYM_FN(sceVideoOutSetFlipRate),
    SYM_FN(sceVideoOutSubmitFlip),
    SYM_FN(sceVideoOutUnregisterBuffers),

    /* SDL2 (audio resampler + fallback video) */
    SYM_FN(SDL_AudioStreamAvailable),
    SYM_FN(SDL_AudioStreamGet),
    SYM_FN(SDL_AudioStreamPut),
    SYM_FN(SDL_CloseAudioDevice),
    SYM_FN(SDL_CreateRenderer),
    SYM_FN(SDL_CreateTexture),
    SYM_FN(SDL_CreateWindow),
    SYM_FN(SDL_DestroyRenderer),
    SYM_FN(SDL_DestroyTexture),
    SYM_FN(SDL_DestroyWindow),
    SYM_FN(SDL_FillRect),
    SYM_FN(SDL_FreeAudioStream),
    SYM_FN(SDL_GetQueuedAudioSize),
    SYM_FN(SDL_GetRendererInfo),
    SYM_FN(SDL_GetRendererOutputSize),
    SYM_FN(SDL_GetWindowSurface),
    SYM_FN(SDL_InitSubSystem),
    SYM_FN(SDL_NewAudioStream),
    SYM_FN(SDL_OpenAudioDevice),
    SYM_FN(SDL_PauseAudioDevice),
    SYM_FN(SDL_PumpEvents),
    SYM_FN(SDL_QueueAudio),
    SYM_FN(SDL_QuitSubSystem),
    SYM_FN(SDL_RenderClear),
    SYM_FN(SDL_RenderCopy),
    SYM_FN(SDL_RenderPresent),
    SYM_FN(SDL_SetRenderDrawColor),
    SYM_FN(SDL_SetTextureBlendMode),
    SYM_FN(SDL_UpdateTexture),
    SYM_FN(SDL_UpdateWindowSurface),
};

static void *resolve_host_symbol(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !name[0])
        return NULL;
    for (size_t i = 0; i < sizeof(k_host_syms) / sizeof(k_host_syms[0]); ++i) {
        if (strcmp(k_host_syms[i].name, name) == 0)
            return k_host_syms[i].addr;
    }
    return NULL;
}

static bool boot_file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static bool boot_ota_enabled(void)
{
    FILE *f = fopen(BOOT_SETTINGS_PATH, "r");
    if (!f)
        return true;
    char line[64];
    bool enabled = true;
    while (fgets(line, sizeof line, f)) {
        int val = 1;
        if (sscanf(line, "ota=%d", &val) == 1)
            enabled = (val != 0);
    }
    fclose(f);
    return enabled;
}

static bool read_core_version(char out_ver[32])
{
    out_ver[0] = '\0';
    FILE *f = fopen(HMBTN_CORE_VER_PATH, "r");
    if (!f)
        return false;
    if (!fgets(out_ver, 32, f)) {
        fclose(f);
        out_ver[0] = '\0';
        return false;
    }
    fclose(f);
    size_t n = strlen(out_ver);
    while (n > 0 && (out_ver[n - 1] == '\n' || out_ver[n - 1] == '\r' || out_ver[n - 1] == ' '))
        out_ver[--n] = '\0';
    uint32_t ma = 0, mi = 0, pa = 0;
    return hmbtn_ota_parse_semver(out_ver, &ma, &mi, &pa);
}

static void on_core_dl_progress(void *ctx, const char *l1, const char *l2, int pct)
{
    PenyuLauncherVideo *v = (PenyuLauncherVideo *)ctx;
    if (v) {
        penyu_launcher_video_show_status(v, "HMBTN HOT-UPDATE (TANPA PKG)", l1, l2,
                                         "LANGSUNG AKTIF SETELAH SELESAI", pct);
    }
}

static bool on_core_dl_cancel(void *ctx)
{
    PenyuLauncherVideo *v = (PenyuLauncherVideo *)ctx;
    return v ? penyu_launcher_video_cancel_pressed(v) : false;
}

int main(void)
{
    mkdir(BOOT_DATA_ROOT, 0777);
    FILE *log = fopen(BOOT_LOG_PATH, "w");
    if (log) {
        fprintf(log, "HMBTN BOOT: bootstrapper ready (builtin=%s)\n", BOOT_BUILTIN_VERSION);
        fflush(log);
    }

    char active_ver[32];
    snprintf(active_ver, sizeof active_ver, "%s", BOOT_BUILTIN_VERSION);
    bool use_external_core = false;

    char disk_ver[32] = {0};
    if (boot_file_exists(HMBTN_CORE_DEST_PATH) && read_core_version(disk_ver)) {
        if (!hmbtn_ota_is_newer_version(BOOT_BUILTIN_VERSION, disk_ver)) {
            /* External core on HDD is same or newer than built-in eboot core. */
            snprintf(active_ver, sizeof active_ver, "%s", disk_ver);
            use_external_core = true;
            if (log) {
                fprintf(log, "HMBTN BOOT: found external core %s on HDD\n", active_ver);
                fflush(log);
            }
        } else {
            /* Built-in PKG is newer than stale external core -> ignore stale core. */
            if (log) {
                fprintf(log, "HMBTN BOOT: ignoring stale core %s (builtin=%s is newer)\n",
                        disk_ver, BOOT_BUILTIN_VERSION);
                fflush(log);
            }
        }
    }

    int skip_self_update = 1;
    if (boot_ota_enabled()) {
        HmbtnGithubRelease rel;
        if (hmbtn_ota_check_github_release_ps4(active_ver, &rel, log)) {
            if (rel.has_core) {
                if (log) {
                    fprintf(log, "HMBTN BOOT: hot-update %s available (%.1f KB), downloading...\n",
                            rel.tag_name, (double)rel.core_size / 1024.0);
                    fflush(log);
                }
                PenyuHost tmp_host;
                memset(&tmp_host, 0, sizeof tmp_host);
                tmp_host.diagnostics = log ? log : stderr;
                PenyuLauncherVideo *tmp_vid = penyu_launcher_video_open(&tmp_host);
                const bool dl_ok = hmbtn_ota_download_core_ps4(
                    &rel, on_core_dl_progress, on_core_dl_cancel, tmp_vid, log);
                if (tmp_vid) {
                    if (dl_ok) {
                        penyu_launcher_video_show_status(
                            tmp_vid, "HMBTN HOT-UPDATE SELESAI",
                            rel.tag_name, "MEMUAT VERSI BARU SEKARANG...", "", 100);
                        sceKernelUsleep(400000u);
                    }
                    penyu_launcher_video_close(tmp_vid);
                }
                if (dl_ok) {
                    snprintf(active_ver, sizeof active_ver, "%s", rel.tag_name);
                    use_external_core = true;
                }
            } else {
                /* Release has no hmbtn_core.elf -> let core offer legacy PKG download prompt. */
                skip_self_update = 0;
            }
        }
    }

    if (use_external_core) {
        HmbtnElf64Core core;
        if (elf64_core_load_file(HMBTN_CORE_DEST_PATH, resolve_host_symbol, NULL, &core, log)) {
            if (log) {
                fprintf(log, "HMBTN BOOT: launching hot-loaded core %s\n", active_ver);
                fclose(log);
                log = NULL;
            }
            const int rc = core.entry(skip_self_update);
            elf64_core_unload(&core);
            return rc;
        }
        if (log) {
            fprintf(log, "HMBTN BOOT: external core failed to load, falling back to builtin %s\n",
                    BOOT_BUILTIN_VERSION);
            fflush(log);
        }
    }

    if (log) {
        fprintf(log, "HMBTN BOOT: launching builtin core %s\n", BOOT_BUILTIN_VERSION);
        fclose(log);
        log = NULL;
    }
    return hmbtn_core_main(skip_self_update);
}
