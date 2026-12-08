#include "launcher/msabi_bridge.h"
#include "port_base/penyu_memory_card.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#ifdef HMBTN_PS4
#include <orbis/libkernel.h>
#endif

#define GUEST_RESERVATION_BYTES UINT64_C(0x200000000)

/* Matches wasm2c wasm_rt_memory_t / wasm_rt_funcref_table_t layout verified in HarvestMoonBTN.exe */
typedef struct {
    uint8_t *data;
    uint64_t pages;
    uint64_t max_pages;
    uint64_t size;
    bool is64;
} BridgeWasmMemory;

typedef struct {
    void *data;
    uint32_t max_size;
    uint32_t size;
} BridgeFuncrefTable;

typedef struct {
    size_t size;
    size_t align;
    uintptr_t loc;
    void *templ;
} MinGwEmutlsObject;

enum {
    MAX_EMUTLS_SLOTS = 32,
};

typedef struct {
    void *descriptor;
    void *storage;
} EmutlsSlot;

static jmp_buf g_trap_jmp;
static bool g_trap_active = false;
static FILE *g_bridge_log = NULL;
static BridgeWasmMemory *g_active_memory = NULL;
static EmutlsSlot g_emutls_slots[MAX_EMUTLS_SLOTS];
static size_t g_emutls_count = 0;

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
        fprintf(log, "HMBTN bridge: %s\n", msg);
        fflush(log);
    }
}

static void reset_emutls(void)
{
    for (size_t i = 0; i < g_emutls_count; ++i) {
        free(g_emutls_slots[i].storage);
        g_emutls_slots[i].descriptor = NULL;
        g_emutls_slots[i].storage = NULL;
    }
    g_emutls_count = 0;
}

/* ---- System V ABI trap entrypoint (also used by host C files) ---- */

_Noreturn void wasm_rt_trap(wasm_rt_trap_t code)
{
    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: wasm_rt_trap(%d)\n", (int)code);
        fflush(g_bridge_log);
    }
    if (g_trap_active) {
        g_trap_active = false;
        longjmp(g_trap_jmp, code != WASM_RT_TRAP_NONE ? (int)code : (int)WASM_RT_TRAP_UNREACHABLE);
    }
    abort();
}

/* ---- Guest memory callback for PenyuHost ---- */

static PenyuGuestMemory bridge_guest_memory_cb(void *context)
{
    (void)context;
    if (!g_active_memory || !g_active_memory->data)
        return (PenyuGuestMemory){0};
    return (PenyuGuestMemory){
        .data = g_active_memory->data,
        .size = (size_t)g_active_memory->size,
    };
}

bool hmbtn_pe64_get_guest_sp(const PenyuHost *host, uint32_t *out_sp)
{
    if (!host || !host->guest_context || !g_active_memory || !g_active_memory->data || !out_sp)
        return false;
    const uintptr_t inst_addr = (uintptr_t)host->guest_context;
    const uintptr_t mem_addr = (uintptr_t)g_active_memory;
    if (mem_addr != inst_addr + 0x10u)
        return false;
    const uint32_t sp = *(const uint32_t *)(const void *)(inst_addr + 0x08u);
    if (sp == 0u || (uint64_t)sp > g_active_memory->size)
        return false;
    *out_sp = sp;
    return true;
}

/* ---- ms_abi WASM runtime & TLS hooks ---- */

static __attribute__((ms_abi)) _Noreturn void bridge_wasm_rt_trap(uint32_t code)
{
    wasm_rt_trap((wasm_rt_trap_t)code);
}

static __attribute__((ms_abi)) bool bridge_wasm_rt_is_initialized(void)
{
    return true;
}

static __attribute__((ms_abi)) void bridge_wasm_rt_allocate_memory(
    BridgeWasmMemory *mem, uint64_t initial_pages, uint64_t max_pages, bool is64)
{
    if (!mem || is64 || initial_pages == 0 || initial_pages > 4096u) {
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    }
    const size_t commit_bytes = (size_t)(initial_pages * UINT64_C(65536));
    uint8_t *base = NULL;

#ifdef HMBTN_PS4
    void *reservation = NULL;
    int rc = sceKernelReserveVirtualRange(&reservation, GUEST_RESERVATION_BYTES, 0, 0x4000);
    if (rc != 0 || !reservation) {
        if (g_bridge_log)
            fprintf(g_bridge_log, "HMBTN bridge: sceKernelReserveVirtualRange failed (0x%08x)\n", (unsigned)rc);
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    }
    void *committed = reservation;
    rc = sceKernelMapNamedFlexibleMemory(&committed, commit_bytes,
                                         PROT_READ | PROT_WRITE, MAP_FIXED, "HMBTN Guest RAM");
    if (rc != 0 || committed != reservation) {
        if (g_bridge_log)
            fprintf(g_bridge_log, "HMBTN bridge: sceKernelMapNamedFlexibleMemory failed (0x%08x)\n", (unsigned)rc);
        sceKernelMunmap(reservation, GUEST_RESERVATION_BYTES);
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    }
    base = (uint8_t *)reservation;
#else
    void *reservation = mmap(NULL, GUEST_RESERVATION_BYTES, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reservation == MAP_FAILED || !reservation) {
        if (g_bridge_log)
            fprintf(g_bridge_log, "HMBTN bridge: mmap 8GiB guest reservation failed (errno=%d)\n", errno);
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    }
    if (mprotect(reservation, commit_bytes, PROT_READ | PROT_WRITE) != 0) {
        if (g_bridge_log)
            fprintf(g_bridge_log, "HMBTN bridge: mprotect guest RAM failed (errno=%d)\n", errno);
        munmap(reservation, GUEST_RESERVATION_BYTES);
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    }
    base = (uint8_t *)reservation;
#endif

    memset(base, 0, commit_bytes);
    mem->data = base;
    mem->pages = initial_pages;
    mem->max_pages = max_pages;
    mem->size = commit_bytes;
    mem->is64 = is64;
    g_active_memory = mem;

    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: allocated guest RAM %zu bytes at %p (8 GiB guarded)\n",
                commit_bytes, (void *)base);
        fflush(g_bridge_log);
    }
}

static __attribute__((ms_abi)) void bridge_wasm_rt_free_memory(BridgeWasmMemory *mem)
{
    if (!mem || !mem->data)
        return;
    if (g_active_memory == mem)
        g_active_memory = NULL;
#ifdef HMBTN_PS4
    sceKernelMunmap(mem->data, GUEST_RESERVATION_BYTES);
#else
    munmap(mem->data, GUEST_RESERVATION_BYTES);
#endif
    memset(mem, 0, sizeof *mem);
}

static __attribute__((ms_abi)) void bridge_wasm_rt_allocate_funcref_table(
    BridgeFuncrefTable *table, uint32_t elements, uint32_t max_elements)
{
    if (!table)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    table->size = elements;
    table->max_size = max_elements;
    table->data = calloc(elements ? elements : 1u, 32u);
    if (!table->data)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
}

static __attribute__((ms_abi)) void bridge_wasm_rt_free_funcref_table(BridgeFuncrefTable *table)
{
    if (!table)
        return;
    free(table->data);
    memset(table, 0, sizeof *table);
}

static __attribute__((ms_abi)) void *bridge_emutls_get_address(void *descriptor)
{
    for (size_t i = 0; i < g_emutls_count; ++i) {
        if (g_emutls_slots[i].descriptor == descriptor)
            return g_emutls_slots[i].storage;
    }
    if (g_emutls_count >= MAX_EMUTLS_SLOTS)
        wasm_rt_trap(WASM_RT_TRAP_EXHAUSTION);

    size_t sz = 64u;
    void *templ = NULL;
    if (descriptor) {
        const MinGwEmutlsObject *obj = (const MinGwEmutlsObject *)descriptor;
        if (obj->size > 0 && obj->size <= 65536u)
            sz = obj->size;
        templ = obj->templ;
    }
    if (sz < 16u)
        sz = 16u;
    void *mem = calloc(1u, sz);
    if (!mem)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    if (templ)
        memcpy(mem, templ, sz);

    g_emutls_slots[g_emutls_count++] = (EmutlsSlot){
        .descriptor = descriptor,
        .storage = mem,
    };
    return mem;
}

static __attribute__((ms_abi)) void bridge_w2c_note_mismatch(uint32_t idx, uint32_t got, uint32_t expected)
{
    static uint64_t seen_idx[16] = {0};
    if (idx < 1024u) {
        const uint64_t bit = UINT64_C(1) << (idx & 63u);
        if ((seen_idx[idx >> 6] & bit) != 0u)
            return;
        seen_idx[idx >> 6] |= bit;
    }
    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: indirect call mismatch idx=%u got=%u expected=%u\n",
                idx, got, expected);
        fflush(g_bridge_log);
    }
}

/* ---- ms_abi w2c_host_* wrappers (29 callbacks) ---- */

static __attribute__((ms_abi)) void bridge_gpu_draw_ot(uint64_t ctx, uint32_t offset)
{
    w2c_host_gpu_draw_ot(ctx, offset);
}

static __attribute__((ms_abi)) void bridge_gpu_command(uint64_t ctx, uint32_t offset, uint32_t count)
{
    w2c_host_gpu_command(ctx, (uint64_t)offset, count);
}

static __attribute__((ms_abi)) void bridge_gpu_drawenv(uint64_t ctx, uint32_t offset)
{
    w2c_host_gpu_drawenv(ctx, offset);
}

static __attribute__((ms_abi)) void bridge_gpu_dispenv(uint64_t ctx, uint32_t offset)
{
    w2c_host_gpu_dispenv(ctx, offset);
}

static __attribute__((ms_abi)) void bridge_gpu_display(uint64_t ctx, int32_t enabled)
{
    w2c_host_gpu_display(ctx, enabled);
}

static __attribute__((ms_abi)) void bridge_gpu_load_image(uint64_t ctx, uint32_t rect, uint32_t pixels)
{
    w2c_host_gpu_load_image(ctx, rect, pixels);
}

static __attribute__((ms_abi)) void bridge_gpu_store_image(uint64_t ctx, uint32_t rect, uint32_t pixels)
{
    w2c_host_gpu_store_image(ctx, rect, pixels);
}

static __attribute__((ms_abi)) void bridge_gpu_move_image(uint64_t ctx, uint32_t rect, uint32_t x, uint32_t y)
{
    w2c_host_gpu_move_image(ctx, rect, x, y);
}

static __attribute__((ms_abi)) void bridge_gpu_clear_image(uint64_t ctx, uint32_t rect,
                                                           uint32_t r, uint32_t g, uint32_t b)
{
    w2c_host_gpu_clear_image(ctx, rect, r, g, b);
}

static __attribute__((ms_abi)) uint32_t bridge_cd_search(uint64_t ctx, uint32_t path,
                                                         uint32_t lba_out, uint32_t size_out)
{
    return (uint32_t)w2c_host_cd_search(ctx, path, (uint64_t)lba_out, size_out);
}

static __attribute__((ms_abi)) void bridge_cd_read(uint64_t ctx, uint32_t lba, uint32_t count,
                                                   uint32_t dst, uint32_t mode)
{
    w2c_host_cd_read(ctx, lba, count, (uint64_t)dst, mode);
}

static __attribute__((ms_abi)) void bridge_cd_xa_play(uint64_t ctx, uint32_t lba,
                                                      uint32_t file, uint32_t channel)
{
    penyu_host_cd_xa_play(ctx, lba, file, channel);
}

static __attribute__((ms_abi)) void bridge_cd_xa_stop(uint64_t ctx)
{
    penyu_host_cd_xa_stop(ctx);
}

static __attribute__((ms_abi)) int32_t bridge_cd_xa_pos(uint64_t ctx)
{
    return penyu_host_cd_xa_pos(ctx);
}

static __attribute__((ms_abi)) uint32_t bridge_vsync_wait(uint64_t ctx)
{
    return (uint32_t)w2c_host_vsync_wait(ctx);
}

static __attribute__((ms_abi)) uint32_t bridge_vsync_pending(uint64_t ctx)
{
    return (uint32_t)w2c_host_vsync_pending(ctx);
}

static __attribute__((ms_abi)) void bridge_pad_read(uint64_t ctx, int32_t port, uint32_t offset)
{
    w2c_host_pad_read(ctx, port, offset);
}

static __attribute__((ms_abi)) uint32_t bridge_config(uint64_t ctx, uint32_t op)
{
    return w2c_host_config(ctx, (uint64_t)op);
}

static __attribute__((ms_abi)) uint32_t bridge_mc_exists(uint64_t ctx, uint32_t port)
{
    return w2c_host_mc_exists(ctx, port);
}

static __attribute__((ms_abi)) int32_t bridge_mc_dir(uint64_t ctx, uint32_t port,
                                                     uint32_t dst, int32_t limit)
{
    return w2c_host_mc_dir(ctx, port, (uint64_t)dst, limit);
}

static __attribute__((ms_abi)) uint32_t bridge_mc_read(uint64_t ctx, uint32_t port,
                                                       uint32_t name, uint32_t buf,
                                                       int32_t offset, int32_t count)
{
    return w2c_host_mc_read(ctx, port, (uint64_t)name, (uint64_t)buf, offset, count);
}

static __attribute__((ms_abi)) uint32_t bridge_mc_write(uint64_t ctx, uint32_t port,
                                                        uint32_t name, uint32_t buf,
                                                        int32_t offset, int32_t count)
{
    return w2c_host_mc_write(ctx, port, (uint64_t)name, (uint64_t)buf, offset, count);
}

static __attribute__((ms_abi)) uint32_t bridge_mc_create(uint64_t ctx, uint32_t port,
                                                         uint32_t name, int32_t blocks)
{
    return w2c_host_mc_create(ctx, port, (uint64_t)name, blocks);
}

static __attribute__((ms_abi)) uint32_t bridge_mc_format(uint64_t ctx, uint32_t port)
{
    return w2c_host_mc_format(ctx, port);
}

static __attribute__((ms_abi)) uint32_t bridge_snd_call(uint64_t ctx, uint32_t op,
                                                        uint32_t a, uint32_t b,
                                                        int32_t c, uint32_t d)
{
    switch (op) {
    case 0x00:
    case 0x13:
    case 0x14:
    case 0x15:
    case 0x17:
    case 0x18:
    case 0x19:
    case 0x1a:
    case 0x1b:
    case 0x23:
    case 0x24:
        return (uint32_t)penyu_host_spu_control(ctx, op, a, b, c, d);
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07:
    case 0x08:
    case 0x09:
        return (uint32_t)penyu_host_sound_assets(ctx, op, a, b, c, d);
    case 0x0a:
    case 0x0b:
    case 0x0e:
        return (uint32_t)penyu_host_seq_control(ctx, op, a, b, c, d);
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x0f:
    case 0x11:
    case 0x12:
    case 0x1c:
    case 0x1d:
    case 0x1e:
    case 0x1f:
    case 0x25:
        return (uint32_t)penyu_host_sound_mix_control(ctx, op, a, b, c, d);
    default:
        return 0u;
    }
}

static __attribute__((ms_abi)) double bridge_math1(uint64_t ctx, int32_t op, double val)
{
    return w2c_host_math1(ctx, op, val);
}

static __attribute__((ms_abi)) double bridge_math2(uint64_t ctx, uint32_t op, double y, double x)
{
    return w2c_host_math2(ctx, op, y, x);
}

static __attribute__((ms_abi)) void bridge_print(uint64_t ctx, uint32_t msg_off)
{
    w2c_host_print(ctx, (uint64_t)msg_off);
}

static __attribute__((ms_abi)) void bridge_abort(uint64_t ctx, uint32_t msg_off)
{
    w2c_host_abort(ctx, (uint64_t)msg_off);
}

/* ---- ms_abi CRT IAT shims ---- */

static __attribute__((ms_abi)) void *shim_memcpy(void *dst, const void *src, size_t n)
{
    return memcpy(dst, src, n);
}

static __attribute__((ms_abi)) void *shim_memmove(void *dst, const void *src, size_t n)
{
    return memmove(dst, src, n);
}

static __attribute__((ms_abi)) void *shim_memset(void *dst, int c, size_t n)
{
    return memset(dst, c, n);
}

static __attribute__((ms_abi)) int shim_memcmp(const void *a, const void *b, size_t n)
{
    return memcmp(a, b, n);
}

static __attribute__((ms_abi)) size_t shim_strlen(const char *s)
{
    return strlen(s);
}

static __attribute__((ms_abi)) int shim_strcmp(const char *a, const char *b)
{
    return strcmp(a, b);
}

static __attribute__((ms_abi)) int shim_strncmp(const char *a, const char *b, size_t n)
{
    return strncmp(a, b, n);
}

static __attribute__((ms_abi)) void *shim_malloc(size_t n)
{
    return malloc(n);
}

static __attribute__((ms_abi)) void *shim_calloc(size_t n, size_t sz)
{
    return calloc(n, sz);
}

static __attribute__((ms_abi)) void *shim_realloc(void *p, size_t n)
{
    return realloc(p, n);
}

static __attribute__((ms_abi)) void shim_free(void *p)
{
    free(p);
}

static __attribute__((ms_abi)) double shim_sin(double x) { return sin(x); }
static __attribute__((ms_abi)) double shim_cos(double x) { return cos(x); }
static __attribute__((ms_abi)) double shim_sqrt(double x) { return sqrt(x); }
static __attribute__((ms_abi)) double shim_atan2(double y, double x) { return atan2(y, x); }
static __attribute__((ms_abi)) double shim_floor(double x) { return floor(x); }
static __attribute__((ms_abi)) double shim_ceil(double x) { return ceil(x); }

static __attribute__((ms_abi)) _Noreturn void shim_assert(const char *expr, const char *file, unsigned line)
{
    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: PE assertion failed: %s (%s:%u)\n",
                expr ? expr : "?", file ? file : "?", line);
        fflush(g_bridge_log);
    }
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
}

static __attribute__((ms_abi)) _Noreturn void shim_abort(void)
{
    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: PE called abort()\n");
        fflush(g_bridge_log);
    }
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
}

static __attribute__((ms_abi)) _Noreturn void shim_exit(int code)
{
    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: PE called exit(%d)\n", code);
        fflush(g_bridge_log);
    }
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
}

static __attribute__((ms_abi)) _Noreturn void shim_unhandled_win32_import(void)
{
    if (g_bridge_log) {
        fprintf(g_bridge_log, "HMBTN bridge: guest called an unhooked Windows import!\n");
        fflush(g_bridge_log);
    }
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
}

void *hmbtn_pe64_resolve_import(const char *dll_name, const char *func_name, void *user_ctx)
{
    (void)dll_name;
    (void)user_ctx;
    if (!func_name)
        return (void *)(uintptr_t)shim_unhandled_win32_import;

    static const struct {
        const char *name;
        void *fn;
    } crt_map[] = {
        { "memcpy",   (void *)(uintptr_t)shim_memcpy },
        { "memmove",  (void *)(uintptr_t)shim_memmove },
        { "memset",   (void *)(uintptr_t)shim_memset },
        { "memcmp",   (void *)(uintptr_t)shim_memcmp },
        { "strlen",   (void *)(uintptr_t)shim_strlen },
        { "strcmp",   (void *)(uintptr_t)shim_strcmp },
        { "strncmp",  (void *)(uintptr_t)shim_strncmp },
        { "malloc",   (void *)(uintptr_t)shim_malloc },
        { "calloc",   (void *)(uintptr_t)shim_calloc },
        { "realloc",  (void *)(uintptr_t)shim_realloc },
        { "free",     (void *)(uintptr_t)shim_free },
        { "_assert",  (void *)(uintptr_t)shim_assert },
        { "abort",    (void *)(uintptr_t)shim_abort },
        { "exit",     (void *)(uintptr_t)shim_exit },
        { "sin",      (void *)(uintptr_t)shim_sin },
        { "cos",      (void *)(uintptr_t)shim_cos },
        { "sqrt",     (void *)(uintptr_t)shim_sqrt },
        { "atan2",    (void *)(uintptr_t)shim_atan2 },
        { "floor",    (void *)(uintptr_t)shim_floor },
        { "ceil",     (void *)(uintptr_t)shim_ceil },
    };

    for (size_t i = 0; i < sizeof crt_map / sizeof crt_map[0]; ++i) {
        if (strcmp(func_name, crt_map[i].name) == 0)
            return crt_map[i].fn;
    }
    return (void *)(uintptr_t)shim_unhandled_win32_import;
}

bool hmbtn_pe64_install_hooks(Pe64Image *img, FILE *log, char *err_buf, size_t err_cap)
{
    static const struct {
        const char *name;
        void *target;
        bool required;
    } hooks[] = {
        { "w2c_host_gpu_draw_ot",          (void *)(uintptr_t)bridge_gpu_draw_ot,          true },
        { "w2c_host_gpu_command",          (void *)(uintptr_t)bridge_gpu_command,          true },
        { "w2c_host_gpu_drawenv",          (void *)(uintptr_t)bridge_gpu_drawenv,          true },
        { "w2c_host_gpu_dispenv",          (void *)(uintptr_t)bridge_gpu_dispenv,          true },
        { "w2c_host_gpu_display",          (void *)(uintptr_t)bridge_gpu_display,          true },
        { "w2c_host_gpu_load_image",       (void *)(uintptr_t)bridge_gpu_load_image,       true },
        { "w2c_host_gpu_store_image",      (void *)(uintptr_t)bridge_gpu_store_image,      true },
        { "w2c_host_gpu_move_image",       (void *)(uintptr_t)bridge_gpu_move_image,       true },
        { "w2c_host_gpu_clear_image",      (void *)(uintptr_t)bridge_gpu_clear_image,      true },
        { "w2c_host_cd_search",            (void *)(uintptr_t)bridge_cd_search,            true },
        { "w2c_host_cd_read",              (void *)(uintptr_t)bridge_cd_read,              true },
        { "w2c_host_cd_xa_play",           (void *)(uintptr_t)bridge_cd_xa_play,           true },
        { "w2c_host_cd_xa_stop",           (void *)(uintptr_t)bridge_cd_xa_stop,           true },
        { "w2c_host_cd_xa_pos",            (void *)(uintptr_t)bridge_cd_xa_pos,            true },
        { "w2c_host_vsync_wait",           (void *)(uintptr_t)bridge_vsync_wait,           true },
        { "w2c_host_vsync_pending",        (void *)(uintptr_t)bridge_vsync_pending,        true },
        { "w2c_host_pad_read",             (void *)(uintptr_t)bridge_pad_read,             true },
        { "w2c_host_config",               (void *)(uintptr_t)bridge_config,               true },
        { "w2c_host_mc_exists",            (void *)(uintptr_t)bridge_mc_exists,            true },
        { "w2c_host_mc_dir",               (void *)(uintptr_t)bridge_mc_dir,               true },
        { "w2c_host_mc_read",              (void *)(uintptr_t)bridge_mc_read,              true },
        { "w2c_host_mc_write",             (void *)(uintptr_t)bridge_mc_write,             true },
        { "w2c_host_mc_create",            (void *)(uintptr_t)bridge_mc_create,            true },
        { "w2c_host_mc_format",            (void *)(uintptr_t)bridge_mc_format,            true },
        { "w2c_host_snd_call",             (void *)(uintptr_t)bridge_snd_call,             true },
        { "w2c_host_math1",                (void *)(uintptr_t)bridge_math1,                true },
        { "w2c_host_math2",                (void *)(uintptr_t)bridge_math2,                true },
        { "w2c_host_print",                (void *)(uintptr_t)bridge_print,                true },
        { "w2c_host_abort",                (void *)(uintptr_t)bridge_abort,                true },
        { "wasm_rt_trap",                  (void *)(uintptr_t)bridge_wasm_rt_trap,         true },
        { "wasm_rt_is_initialized",        (void *)(uintptr_t)bridge_wasm_rt_is_initialized, true },
        { "wasm_rt_allocate_memory",       (void *)(uintptr_t)bridge_wasm_rt_allocate_memory, true },
        { "wasm_rt_free_memory",           (void *)(uintptr_t)bridge_wasm_rt_free_memory,  true },
        { "wasm_rt_allocate_funcref_table",(void *)(uintptr_t)bridge_wasm_rt_allocate_funcref_table, true },
        { "wasm_rt_free_funcref_table",    (void *)(uintptr_t)bridge_wasm_rt_free_funcref_table, true },
        { "__emutls_get_address",          (void *)(uintptr_t)bridge_emutls_get_address,   false },
        { "w2c_note_mismatch",             (void *)(uintptr_t)bridge_w2c_note_mismatch,    false },
    };

    size_t installed = 0;
    for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; ++i) {
        if (pe64_hook_symbol(img, hooks[i].name, hooks[i].target, log)) {
            ++installed;
        } else if (hooks[i].required) {
            set_error(err_buf, err_cap, log,
                      "missing required symbol '%s' in HarvestMoonBTN.exe (is EXE stripped?)",
                      hooks[i].name);
            return false;
        }
    }
    if (log) {
        fprintf(log, "HMBTN bridge: installed %zu ms_abi trampolines\n", installed);
        fflush(log);
    }
    return true;
}

typedef void (__attribute__((ms_abi)) *PeInstantiateFn)(void *instance, void *host);
typedef void (__attribute__((ms_abi)) *PeFreeFn)(void *instance);
typedef void (__attribute__((ms_abi)) *PeGuestVoidFn)(void *instance);

wasm_rt_trap_t hmbtn_pe64_run_module(Pe64Image *img,
                                     PenyuHost *host,
                                     uint32_t variant_id,
                                     FILE *log,
                                     char *err_buf,
                                     size_t err_cap)
{
    if (!img || !img->base || !host) {
        set_error(err_buf, err_cap, log, "invalid arguments to hmbtn_pe64_run_module");
        return WASM_RT_TRAP_UNREACHABLE;
    }

    const char *mod = (variant_id == 0u) ? "gameen" : "gameid";
    char sym_inst[64], sym_free[64], sym_ovl[64], sym_main[64];
    snprintf(sym_inst, sizeof sym_inst, "wasm2c_%s_instantiate", mod);
    snprintf(sym_free, sizeof sym_free, "wasm2c_%s_free", mod);
    snprintf(sym_ovl,  sizeof sym_ovl,  "w2c_%s_native_overlay_init", mod);
    snprintf(sym_main, sizeof sym_main, "w2c_%s_main", mod);

    PeInstantiateFn fn_inst = (PeInstantiateFn)(uintptr_t)pe64_find_symbol(img, sym_inst, NULL);
    PeFreeFn fn_free = (PeFreeFn)(uintptr_t)pe64_find_symbol(img, sym_free, NULL);
    PeGuestVoidFn fn_ovl = (PeGuestVoidFn)(uintptr_t)pe64_find_symbol(img, sym_ovl, NULL);
    PeGuestVoidFn fn_main = (PeGuestVoidFn)(uintptr_t)pe64_find_symbol(img, sym_main, NULL);

    /* Fallback to the other variant if preferred module isn't present */
    if (!fn_inst || !fn_main) {
        const char *alt = (variant_id == 0u) ? "gameid" : "gameen";
        snprintf(sym_inst, sizeof sym_inst, "wasm2c_%s_instantiate", alt);
        snprintf(sym_free, sizeof sym_free, "wasm2c_%s_free", alt);
        snprintf(sym_ovl,  sizeof sym_ovl,  "w2c_%s_native_overlay_init", alt);
        snprintf(sym_main, sizeof sym_main, "w2c_%s_main", alt);
        fn_inst = (PeInstantiateFn)(uintptr_t)pe64_find_symbol(img, sym_inst, NULL);
        fn_free = (PeFreeFn)(uintptr_t)pe64_find_symbol(img, sym_free, NULL);
        fn_ovl  = (PeGuestVoidFn)(uintptr_t)pe64_find_symbol(img, sym_ovl, NULL);
        fn_main = (PeGuestVoidFn)(uintptr_t)pe64_find_symbol(img, sym_main, NULL);
        mod = alt;
    }

    if (!fn_inst || !fn_main) {
        set_error(err_buf, err_cap, log,
                  "HarvestMoonBTN.exe does not export wasm2c_gameid/gameen entry points");
        return WASM_RT_TRAP_UNREACHABLE;
    }

    /* Generous 4 KiB zeroed instance buffer tolerates future EXE versions adding globals */
    void *instance = calloc(1u, 4096u);
    if (!instance) {
        set_error(err_buf, err_cap, log, "out of memory allocating guest instance");
        return WASM_RT_TRAP_OOB;
    }

    g_bridge_log = log ? log : (host->diagnostics ? host->diagnostics : stderr);
    g_active_memory = NULL;
    reset_emutls();

    host->guest_memory = bridge_guest_memory_cb;
    host->guest_context = instance;

    wasm_rt_trap_t trap = WASM_RT_TRAP_NONE;
    bool instantiated = false;
    int jmp_val = setjmp(g_trap_jmp);
    if (jmp_val == 0) {
        g_trap_active = true;
        if (g_bridge_log) {
            fprintf(g_bridge_log, "HMBTN bridge: calling %s(%p, %p)\n", sym_inst, instance, (void *)host);
            fflush(g_bridge_log);
        }
        fn_inst(instance, host);
        instantiated = true;
        if (fn_ovl) {
            if (g_bridge_log) {
                fprintf(g_bridge_log, "HMBTN bridge: calling %s\n", sym_ovl);
                fflush(g_bridge_log);
            }
            fn_ovl(instance);
        }
        if (g_bridge_log) {
            fprintf(g_bridge_log, "HMBTN bridge: entering %s (module=%s)\n", sym_main, mod);
            fflush(g_bridge_log);
        }
        fn_main(instance);
        g_trap_active = false;
    } else {
        g_trap_active = false;
        trap = (wasm_rt_trap_t)jmp_val;
    }

    if (instantiated && fn_free) {
        if (setjmp(g_trap_jmp) == 0) {
            g_trap_active = true;
            fn_free(instance);
            g_trap_active = false;
        } else {
            g_trap_active = false;
        }
    } else if (g_active_memory && g_active_memory->data) {
        bridge_wasm_rt_free_memory(g_active_memory);
    }

    host->guest_memory = NULL;
    host->guest_context = NULL;
    reset_emutls();
    free(instance);
    return trap;
}
