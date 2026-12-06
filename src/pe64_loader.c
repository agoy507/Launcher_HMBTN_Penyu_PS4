#include "launcher/pe64_loader.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef HMBTN_PS4
#include <orbis/libkernel.h>
#endif

enum {
    PE64_MAX_IMAGE_SIZE = 128u * 1024u * 1024u,
    PE64_MAX_SECTIONS = 64,
    PE64_PAGE_ALIGN = 0x10000u, /* 64 KiB, multiple of both 4 KiB Linux and 16 KiB PS4 pages */
    PE64_SCN_MEM_EXECUTE = 0x20000000u,
    PE64_SCN_MEM_WRITE = 0x80000000u,
};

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
        fprintf(log, "HMBTN pe64: %s\n", msg);
        fflush(log);
    }
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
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

static size_t align_up(size_t value, size_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static uint8_t *write_ptr(const Pe64Image *img, size_t rva)
{
    if (img->exec_write_alias && rva < img->exec_end)
        return img->exec_write_alias + rva;
    return img->base + rva;
}

const char *pe64_backend_name(Pe64MemBackend backend)
{
    switch (backend) {
    case PE64_MEM_MMAP_RWX:
        return "mmap(RWX)";
    case PE64_MEM_PS4_FLEX_RWX:
        return "sceKernelMapNamedFlexibleMemory(RWX)";
    case PE64_MEM_PS4_JIT_DUAL:
        return "sceKernelJitCreateSharedMemory(W^X dual-map)";
    case PE64_MEM_MMAP_MPROTECT:
        return "mmap(RW)+mprotect(RX)";
    default:
        return "none";
    }
}

#ifdef HMBTN_PS4
typedef int (*JitCreateSharedMemoryFn)(int flags, size_t size, int protection, int *destinationHandle);
typedef int (*JitCreateAliasFn)(int handle, int protection, int *destinationHandle);

static bool resolve_ps4_jit_apis(JitCreateSharedMemoryFn *out_create,
                                 JitCreateAliasFn *out_alias,
                                 FILE *log)
{
    /* Try already-loaded libkernel (0x2001) first, then load libkernel_sys.sprx. */
    static const int handles_to_try[] = { 0x2001, 0x0001 };
    for (size_t i = 0; i < sizeof handles_to_try / sizeof handles_to_try[0]; ++i) {
        void *f1 = NULL;
        void *f2 = NULL;
        if (sceKernelDlsym(handles_to_try[i], "sceKernelJitCreateSharedMemory", &f1) == 0 &&
            sceKernelDlsym(handles_to_try[i], "sceKernelJitCreateAliasOfSharedMemory", &f2) == 0 &&
            f1 && f2) {
            *out_create = (JitCreateSharedMemoryFn)(uintptr_t)f1;
            *out_alias = (JitCreateAliasFn)(uintptr_t)f2;
            return true;
        }
    }
    int mod = sceKernelLoadStartModule("/system/common/lib/libkernel_sys.sprx", 0, NULL, 0, NULL, NULL);
    if (mod >= 0) {
        void *f1 = NULL;
        void *f2 = NULL;
        if (sceKernelDlsym(mod, "sceKernelJitCreateSharedMemory", &f1) == 0 &&
            sceKernelDlsym(mod, "sceKernelJitCreateAliasOfSharedMemory", &f2) == 0 &&
            f1 && f2) {
            *out_create = (JitCreateSharedMemoryFn)(uintptr_t)f1;
            *out_alias = (JitCreateAliasFn)(uintptr_t)f2;
            return true;
        }
    } else if (log) {
        fprintf(log, "HMBTN pe64: libkernel_sys.sprx load returned 0x%08x\n", (unsigned)mod);
    }
    return false;
}
#endif

static bool allocate_image_memory(Pe64Image *img, size_t alloc_size, size_t exec_end,
                                  bool can_split_wx, FILE *log, char *err_buf, size_t err_cap)
{
    img->alloc_size = alloc_size;
    img->exec_end = exec_end;
    img->jit_exec_handle = -1;
    img->jit_write_handle = -1;

    /* Tier 1: direct mmap(RWX) — works on Linux/WSL and GoldHEN PS4 */
    void *p = mmap(NULL, alloc_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED && p != NULL) {
        img->base = (uint8_t *)p;
        img->backend = PE64_MEM_MMAP_RWX;
        if (log)
            fprintf(log, "HMBTN pe64: allocated %zu bytes via %s at %p\n",
                    alloc_size, pe64_backend_name(img->backend), p);
        return true;
    }
    if (log)
        fprintf(log, "HMBTN pe64: Tier 1 mmap(RWX) failed (errno=%d)\n", errno);

#ifdef HMBTN_PS4
    /* Tier 2: sceKernelReserveVirtualRange + sceKernelMapNamedFlexibleMemory(RWX) */
    {
        void *base = NULL;
        int rc = sceKernelReserveVirtualRange(&base, alloc_size, 0, PE64_PAGE_ALIGN);
        if (rc == 0 && base) {
            void *mapped = base;
            rc = sceKernelMapNamedFlexibleMemory(&mapped, alloc_size,
                                                 PROT_READ | PROT_WRITE | PROT_EXEC,
                                                 MAP_FIXED, "HMBTN PE64");
            if (rc == 0 && mapped == base) {
                img->base = (uint8_t *)base;
                img->backend = PE64_MEM_PS4_FLEX_RWX;
                if (log)
                    fprintf(log, "HMBTN pe64: allocated %zu bytes via %s at %p\n",
                            alloc_size, pe64_backend_name(img->backend), base);
                return true;
            }
            if (log)
                fprintf(log, "HMBTN pe64: Tier 2 FlexMem(RWX) failed (rc=0x%08x)\n", (unsigned)rc);
            sceKernelMunmap(base, alloc_size);
        } else if (log) {
            fprintf(log, "HMBTN pe64: Tier 2 ReserveVirtualRange failed (rc=0x%08x)\n", (unsigned)rc);
        }
    }

    /* Tier 3: Orbis W^X JIT dual-map (RX view at base, RW alias for patching, RW flexible tail) */
    if (can_split_wx && exec_end > 0 && exec_end < alloc_size) {
        JitCreateSharedMemoryFn jit_create = NULL;
        JitCreateAliasFn jit_alias = NULL;
        if (resolve_ps4_jit_apis(&jit_create, &jit_alias, log)) {
            int exec_h = -1;
            int write_h = -1;
            int rc = jit_create(0, exec_end, PROT_READ | PROT_WRITE | PROT_EXEC, &exec_h);
            if (rc == 0 && exec_h >= 0) {
                rc = jit_alias(exec_h, PROT_READ | PROT_WRITE, &write_h);
                if (rc == 0 && write_h >= 0) {
                    void *base = NULL;
                    rc = sceKernelReserveVirtualRange(&base, alloc_size, 0, PE64_PAGE_ALIGN);
                    if (rc == 0 && base) {
                        void *rx = mmap(base, exec_end, PROT_READ | PROT_EXEC,
                                        MAP_SHARED | MAP_FIXED, exec_h, 0);
                        void *rw_alias = mmap(NULL, exec_end, PROT_READ | PROT_WRITE,
                                              MAP_SHARED, write_h, 0);
                        void *data_tail = (uint8_t *)base + exec_end;
                        const size_t tail_sz = alloc_size - exec_end;
                        int rc_tail = sceKernelMapNamedFlexibleMemory(
                            &data_tail, tail_sz, PROT_READ | PROT_WRITE, MAP_FIXED, "HMBTN PE64 Data");
                        if (rx == base && rw_alias != MAP_FAILED && rw_alias != NULL &&
                            rc_tail == 0 && data_tail == (uint8_t *)base + exec_end) {
                            img->base = (uint8_t *)base;
                            img->exec_write_alias = (uint8_t *)rw_alias;
                            img->jit_exec_handle = exec_h;
                            img->jit_write_handle = write_h;
                            img->backend = PE64_MEM_PS4_JIT_DUAL;
                            if (log)
                                fprintf(log, "HMBTN pe64: allocated %zu bytes via %s at %p (alias %p)\n",
                                        alloc_size, pe64_backend_name(img->backend), base, rw_alias);
                            return true;
                        }
                        if (log)
                            fprintf(log, "HMBTN pe64: Tier 3 JIT map failed (rx=%p alias=%p tail=0x%08x)\n",
                                    rx, rw_alias, (unsigned)rc_tail);
                        if (rw_alias != MAP_FAILED && rw_alias != NULL)
                            munmap(rw_alias, exec_end);
                        sceKernelMunmap(base, alloc_size);
                    }
                    close(write_h);
                } else if (log) {
                    fprintf(log, "HMBTN pe64: Tier 3 JitCreateAlias failed (rc=0x%08x)\n", (unsigned)rc);
                }
                close(exec_h);
            } else if (log) {
                fprintf(log, "HMBTN pe64: Tier 3 JitCreateSharedMemory failed (rc=0x%08x)\n", (unsigned)rc);
            }
        }
    }
#else
    (void)can_split_wx;
#endif

    /* Tier 4: mmap(RW), load & patch, then mprotect/sceKernelMprotect(RX) in finalize */
    p = mmap(NULL, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED && p != NULL) {
        img->base = (uint8_t *)p;
        img->backend = PE64_MEM_MMAP_MPROTECT;
        if (log)
            fprintf(log, "HMBTN pe64: allocated %zu bytes via %s at %p\n",
                    alloc_size, pe64_backend_name(img->backend), p);
        return true;
    }

    set_error(err_buf, err_cap, log,
              "all executable memory allocators failed for %zu bytes (errno=%d)", alloc_size, errno);
    return false;
}

static int compare_symbols(const void *a, const void *b)
{
    const Pe64Symbol *sa = (const Pe64Symbol *)a;
    const Pe64Symbol *sb = (const Pe64Symbol *)b;
    return strcmp(sa->name, sb->name);
}

static bool parse_coff_symbols(const uint8_t *file_buf, size_t file_size,
                               uint32_t sym_ptr, uint32_t num_syms,
                               const uint32_t *sec_vaddrs, uint16_t num_sections,
                               Pe64Image *img, FILE *log)
{
    if (sym_ptr == 0 || num_syms == 0)
        return true;
    const uint64_t sym_table_bytes = (uint64_t)num_syms * 18u;
    if ((uint64_t)sym_ptr + sym_table_bytes + 4u > file_size) {
        if (log)
            fprintf(log, "HMBTN pe64: COFF symbol table out of file bounds\n");
        return false;
    }
    const size_t strtab_off = (size_t)sym_ptr + (size_t)sym_table_bytes;
    const uint32_t strtab_size = rd_u32(file_buf + strtab_off);
    if (strtab_size < 4u || strtab_off + strtab_size > file_size) {
        if (log)
            fprintf(log, "HMBTN pe64: COFF string table invalid\n");
        return false;
    }

    /* Pass 1: count valid defined symbols and total name bytes */
    size_t count = 0;
    size_t name_bytes = 0;
    for (uint32_t i = 0; i < num_syms;) {
        const uint8_t *rec = file_buf + sym_ptr + (size_t)i * 18u;
        const int16_t secnum = (int16_t)rd_u16(rec + 12);
        const uint8_t sclass = rec[16];
        const uint8_t naux = rec[17];
        if (secnum >= 1 && (uint16_t)secnum <= num_sections && (sclass == 2u || sclass == 3u)) {
            if (rd_u32(rec) == 0u) {
                const uint32_t soff = rd_u32(rec + 4);
                if (soff >= 4u && soff < strtab_size) {
                    const char *s = (const char *)(file_buf + strtab_off + soff);
                    const size_t max_len = strtab_size - soff;
                    const char *nul = memchr(s, '\0', max_len);
                    if (nul && nul > s) {
                        ++count;
                        name_bytes += (size_t)(nul - s) + 1u;
                    }
                }
            } else {
                size_t len = 0;
                while (len < 8u && rec[len] != 0)
                    ++len;
                if (len > 0) {
                    ++count;
                    name_bytes += len + 1u;
                }
            }
        }
        i += 1u + naux;
    }

    if (count == 0)
        return true;

    img->symbols = malloc(count * sizeof *img->symbols);
    img->symbol_names_buf = malloc(name_bytes);
    if (!img->symbols || !img->symbol_names_buf) {
        free(img->symbols);
        free(img->symbol_names_buf);
        img->symbols = NULL;
        img->symbol_names_buf = NULL;
        return false;
    }

    /* Pass 2: populate */
    size_t out_idx = 0;
    char *name_cursor = img->symbol_names_buf;
    for (uint32_t i = 0; i < num_syms;) {
        const uint8_t *rec = file_buf + sym_ptr + (size_t)i * 18u;
        const uint32_t val = rd_u32(rec + 8);
        const int16_t secnum = (int16_t)rd_u16(rec + 12);
        const uint8_t sclass = rec[16];
        const uint8_t naux = rec[17];
        if (secnum >= 1 && (uint16_t)secnum <= num_sections && (sclass == 2u || sclass == 3u)) {
            const char *src_name = NULL;
            size_t len = 0;
            if (rd_u32(rec) == 0u) {
                const uint32_t soff = rd_u32(rec + 4);
                if (soff >= 4u && soff < strtab_size) {
                    const char *s = (const char *)(file_buf + strtab_off + soff);
                    const char *nul = memchr(s, '\0', strtab_size - soff);
                    if (nul && nul > s) {
                        src_name = s;
                        len = (size_t)(nul - s);
                    }
                }
            } else {
                while (len < 8u && rec[len] != 0)
                    ++len;
                if (len > 0)
                    src_name = (const char *)rec;
            }
            if (src_name && out_idx < count) {
                memcpy(name_cursor, src_name, len);
                name_cursor[len] = '\0';
                img->symbols[out_idx++] = (Pe64Symbol){
                    .name = name_cursor,
                    .rva = sec_vaddrs[(uint16_t)secnum - 1u] + val,
                    .section = (uint16_t)secnum,
                };
                name_cursor += len + 1u;
            }
        }
        i += 1u + naux;
    }

    img->symbol_count = out_idx;
    qsort(img->symbols, img->symbol_count, sizeof *img->symbols, compare_symbols);
    if (log)
        fprintf(log, "HMBTN pe64: indexed %zu COFF symbols\n", img->symbol_count);
    return true;
}

typedef struct {
    uint32_t begin;
    uint32_t end;
} PdataFunc;

static int find_pdata_index(const PdataFunc *funcs, size_t count, uint32_t rva)
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (funcs[mid].end <= rva)
            lo = mid + 1u;
        else if (funcs[mid].begin > rva)
            hi = mid;
        else
            return (int)mid;
    }
    return -1;
}

static bool is_pdata_start(const PdataFunc *funcs, size_t count, uint32_t rva)
{
    const int idx = find_pdata_index(funcs, count, rva);
    return idx >= 0 && funcs[idx].begin == rva;
}

static const uint8_t *find_bytes(const uint8_t *hay, size_t hay_len,
                                 const uint8_t *needle, size_t needle_len)
{
    if (!hay || !needle || needle_len == 0 || needle_len > hay_len)
        return NULL;
    for (size_t i = 0; i + needle_len <= hay_len; ++i) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0)
            return hay + i;
    }
    return NULL;
}

/*
 * Deterministic .pdata + AOB + Xref symbol resolver for stripped v2.0+ hmgame.dll.
 * Populates img->symbols so pe64_find_symbol() and hmbtn_pe64_install_hooks() work
 * identically for both unstripped v1.x HarvestMoonBTN.exe and stripped v2.0+ hmgame.dll.
 */
static bool resolve_stripped_hmbtn_symbols(Pe64Image *img,
                                           uint32_t pdata_rva, uint32_t pdata_size,
                                           uint32_t text_rva, uint32_t text_size,
                                           uint32_t rdata_rva, uint32_t rdata_size,
                                           FILE *log)
{
    if (!pdata_rva || pdata_size < 12u || (uint64_t)pdata_rva + pdata_size > img->image_size ||
        !text_rva || text_size < 64u || (uint64_t)text_rva + text_size > img->image_size)
        return false;

    const size_t max_funcs = pdata_size / 12u;
    PdataFunc *funcs = malloc(max_funcs * sizeof *funcs);
    if (!funcs)
        return false;

    size_t fcount = 0;
    for (size_t i = 0; i < max_funcs; ++i) {
        const uint8_t *rec = img->base + pdata_rva + i * 12u;
        const uint32_t b = rd_u32(rec);
        const uint32_t e = rd_u32(rec + 4);
        if (b == 0 && e == 0)
            break;
        if (e > b && e <= img->image_size)
            funcs[fcount++] = (PdataFunc){ .begin = b, .end = e };
    }
    if (fcount < 32u) {
        free(funcs);
        return false;
    }

    const uint8_t *text = img->base + text_rva;

    typedef struct {
        const char *name;
        uint32_t rva;
    } ResolvedEntry;
    ResolvedEntry entries[64];
    size_t ecount = 0;

    #define ADD_SYM(sym_name, sym_rva) \
        do { \
            if (ecount < 64u && (sym_rva) != 0u) { \
                entries[ecount++] = (ResolvedEntry){ (sym_name), (sym_rva) }; \
            } \
        } while (0)

    /* 1. Find wasm2c_gameid_instantiate & wasm2c_gameen_instantiate */
    static const uint8_t inst_pat[12] = {
        0x41, 0xb8, 0x00, 0x01, 0x00, 0x00, /* mov $0x100, %r8d */
        0xba, 0x00, 0x01, 0x00, 0x00,       /* mov $0x100, %edx */
        0xe8                                /* call wasm_rt_allocate_memory */
    };
    int inst_indices[2] = { -1, -1 };
    size_t inst_found = 0;
    size_t scan = 0;
    while (inst_found < 2u && scan + sizeof inst_pat <= text_size) {
        const uint8_t *hit = find_bytes(text + scan, text_size - scan, inst_pat, sizeof inst_pat);
        if (!hit)
            break;
        const size_t off = (size_t)(hit - text);
        const int idx = find_pdata_index(funcs, fcount, text_rva + (uint32_t)off);
        if (idx >= 2 && (size_t)(idx + 1) < fcount) {
            if (inst_found == 0 || inst_indices[0] != idx)
                inst_indices[inst_found++] = idx;
        }
        scan = off + 1u;
    }

    static const char *const mod_names[2] = { "gameid", "gameen" };
    static const char *const sym_inst[2] = { "wasm2c_gameid_instantiate", "wasm2c_gameen_instantiate" };
    static const char *const sym_free[2] = { "wasm2c_gameid_free", "wasm2c_gameen_free" };
    static const char *const sym_ovl[2]  = { "w2c_gameid_native_overlay_init", "w2c_gameen_native_overlay_init" };
    static const char *const sym_main[2] = { "w2c_gameid_main", "w2c_gameen_main" };
    (void)mod_names;

    for (size_t m = 0; m < inst_found; ++m) {
        const int idx = inst_indices[m];
        ADD_SYM(sym_main[m], funcs[idx - 2].begin);
        ADD_SYM(sym_ovl[m],  funcs[idx - 1].begin);
        ADD_SYM(sym_inst[m], funcs[idx].begin);
        ADD_SYM(sym_free[m], funcs[idx + 1].begin);
    }

    /* 2. Resolve wasm_rt_* & __emutls_get_address from gameid instantiate/free/main */
    if (inst_found >= 1u) {
        const PdataFunc f_inst = funcs[inst_indices[0]];
        const PdataFunc f_free = funcs[inst_indices[0] + 1];
        const PdataFunc f_main = funcs[inst_indices[0] - 2];

        uint32_t r_is_init = 0, r_alloc_tbl = 0, r_alloc_mem = 0, r_trap = 0;
        for (uint32_t pc = f_inst.begin; pc + 5u <= f_inst.end; ++pc) {
            if (img->base[pc] == 0xe8u) {
                int32_t rel = 0;
                memcpy(&rel, img->base + pc + 1u, 4);
                const uint32_t tgt = (uint32_t)((int64_t)(pc + 5u) + rel);
                if (!is_pdata_start(funcs, fcount, tgt))
                    continue;
                if (!r_is_init)
                    r_is_init = tgt;
                else if (!r_alloc_tbl && tgt != r_is_init)
                    r_alloc_tbl = tgt;
                else if (!r_alloc_mem && tgt != r_is_init && tgt != r_alloc_tbl)
                    r_alloc_mem = tgt;
                else if (pc + 120u >= f_inst.end && tgt != r_is_init &&
                         tgt != r_alloc_tbl && tgt != r_alloc_mem)
                    r_trap = tgt;
            }
        }
        ADD_SYM("wasm_rt_is_initialized", r_is_init);
        ADD_SYM("wasm_rt_allocate_funcref_table", r_alloc_tbl);
        ADD_SYM("wasm_rt_allocate_memory", r_alloc_mem);
        ADD_SYM("wasm_rt_trap", r_trap);

        uint32_t r_free_tbl = 0, r_free_mem = 0;
        for (uint32_t pc = f_free.begin; pc + 5u <= f_free.end; ++pc) {
            const uint8_t op = img->base[pc];
            if (op == 0xe8u || op == 0xe9u) {
                int32_t rel = 0;
                memcpy(&rel, img->base + pc + 1u, 4);
                const uint32_t tgt = (uint32_t)((int64_t)(pc + 5u) + rel);
                if (!is_pdata_start(funcs, fcount, tgt))
                    continue;
                if (op == 0xe8u && !r_free_tbl)
                    r_free_tbl = tgt;
                else if (op == 0xe9u && !r_free_mem)
                    r_free_mem = tgt;
            }
        }
        ADD_SYM("wasm_rt_free_funcref_table", r_free_tbl);
        ADD_SYM("wasm_rt_free_memory", r_free_mem);

        const uint32_t main_scan_end = f_main.begin + 64u < f_main.end ? f_main.begin + 64u : f_main.end;
        for (uint32_t pc = f_main.begin; pc + 5u <= main_scan_end; ++pc) {
            if (img->base[pc] == 0xe8u) {
                int32_t rel = 0;
                memcpy(&rel, img->base + pc + 1u, 4);
                const uint32_t tgt = (uint32_t)((int64_t)(pc + 5u) + rel);
                if (is_pdata_start(funcs, fcount, tgt)) {
                    ADD_SYM("__emutls_get_address", tgt);
                    break;
                }
            }
        }
    }

    /* 3. Cluster 1: anchor w2c_host_cd_read (mov 0x28(%rsp),%eax; shr $5,%eax; and $1,%eax) */
    static const uint8_t cd_read_pat[10] = {
        0x8b, 0x44, 0x24, 0x28, 0xc1, 0xe8, 0x05, 0x83, 0xe0, 0x01
    };
    const uint8_t *cd_hit = find_bytes(text, text_size, cd_read_pat, sizeof cd_read_pat);
    if (cd_hit) {
        const int cd_idx = find_pdata_index(funcs, fcount, text_rva + (uint32_t)(cd_hit - text));
        if (cd_idx >= 10 && (size_t)(cd_idx + 3) < fcount) {
            static const char *const cluster1[14] = {
                "w2c_host_gpu_draw_ot",
                "w2c_host_gpu_command",
                "w2c_host_gpu_drawenv",
                "w2c_host_gpu_dispenv",
                "w2c_host_gpu_display",
                "w2c_host_gpu_load_image",
                "w2c_host_gpu_store_image",
                "w2c_host_gpu_move_image",
                "w2c_host_gpu_clear_image",
                "w2c_host_cd_search",
                "w2c_host_cd_read",
                "w2c_host_cd_xa_play",
                "w2c_host_cd_xa_stop",
                "w2c_host_cd_xa_pos",
            };
            for (int d = -10; d <= 3; ++d)
                ADD_SYM(cluster1[d + 10], funcs[cd_idx + d].begin);
        }
    }

    /* 4. Cluster 3: anchor w2c_host_pad_read (mov $0x4100, %eax) */
    static const uint8_t pad_pat[5] = { 0xb8, 0x00, 0x41, 0x00, 0x00 };
    const uint8_t *pad_hit = find_bytes(text, text_size, pad_pat, sizeof pad_pat);
    if (pad_hit) {
        const int pad_idx = find_pdata_index(funcs, fcount, text_rva + (uint32_t)(pad_hit - text));
        if (pad_idx >= 2 && (size_t)(pad_idx + 13) < fcount) {
            static const char *const cluster3[14] = {
                "w2c_host_vsync_pending",
                "w2c_host_vsync_wait",
                "w2c_host_pad_read",
                "w2c_host_mc_exists",
                "w2c_host_mc_dir",
                "w2c_host_mc_read",
                "w2c_host_mc_write",
                "w2c_host_mc_create",
                "w2c_host_mc_format",
                "w2c_host_snd_call",
                "w2c_host_math1",
                "w2c_host_math2",
                "w2c_host_print",
                "w2c_host_abort",
            };
            for (int d = -2; d <= 11; ++d)
                ADD_SYM(cluster3[d + 2], funcs[pad_idx + d].begin);
            ADD_SYM("w2c_note_mismatch", funcs[pad_idx + 13].begin);
        }
    }

    /* 5. w2c_host_config via RIP-relative LEA xref to "[test] addr %u\n" in .rdata */
    if (rdata_rva && rdata_size > 16u && (uint64_t)rdata_rva + rdata_size <= img->image_size) {
        static const char needle[] = "[test] addr %u\n";
        const uint8_t *str_hit = find_bytes(img->base + rdata_rva, rdata_size,
                                            (const uint8_t *)needle, sizeof needle - 1u);
        if (str_hit) {
            const uint32_t str_rva = rdata_rva + (uint32_t)(str_hit - (img->base + rdata_rva));
            for (size_t i = 0; i + 7u <= text_size; ++i) {
                if ((text[i] == 0x48u || text[i] == 0x4cu) &&
                    text[i + 1u] == 0x8du && (text[i + 2u] & 0xc7u) == 0x05u) {
                    int32_t disp = 0;
                    memcpy(&disp, text + i + 3u, 4);
                    const uint32_t tgt = (uint32_t)((int64_t)(text_rva + i + 7u) + disp);
                    if (tgt == str_rva) {
                        const int cfg_idx = find_pdata_index(funcs, fcount, text_rva + (uint32_t)i);
                        if (cfg_idx >= 0) {
                            ADD_SYM("w2c_host_config", funcs[cfg_idx].begin);
                            break;
                        }
                    }
                }
            }
        }
    }

    #undef ADD_SYM
    free(funcs);

    if (ecount == 0)
        return false;

    size_t name_bytes = 0;
    for (size_t i = 0; i < ecount; ++i)
        name_bytes += strlen(entries[i].name) + 1u;

    img->symbols = malloc(ecount * sizeof *img->symbols);
    img->symbol_names_buf = malloc(name_bytes);
    if (!img->symbols || !img->symbol_names_buf) {
        free(img->symbols);
        free(img->symbol_names_buf);
        img->symbols = NULL;
        img->symbol_names_buf = NULL;
        return false;
    }

    char *cursor = img->symbol_names_buf;
    for (size_t i = 0; i < ecount; ++i) {
        const size_t len = strlen(entries[i].name);
        memcpy(cursor, entries[i].name, len + 1u);
        img->symbols[i] = (Pe64Symbol){ .name = cursor, .rva = entries[i].rva, .section = 1u };
        cursor += len + 1u;
    }
    img->symbol_count = ecount;
    qsort(img->symbols, img->symbol_count, sizeof *img->symbols, compare_symbols);
    if (log)
        fprintf(log, "HMBTN pe64: resolved %zu symbols from stripped PE64 via .pdata/AOB/xref\n",
                img->symbol_count);
    return true;
}

static bool apply_relocations(Pe64Image *img, uint32_t reloc_rva, uint32_t reloc_size,
                              FILE *log, char *err_buf, size_t err_cap)
{
    const int64_t delta = (int64_t)((uintptr_t)img->base - img->preferred_base);
    if (delta == 0 || reloc_rva == 0 || reloc_size == 0)
        return true;
    if ((uint64_t)reloc_rva + reloc_size > img->image_size) {
        set_error(err_buf, err_cap, log, "relocation directory exceeds image size");
        return false;
    }

    size_t applied = 0;
    uint32_t pos = 0;
    while (pos + 8u <= reloc_size) {
        const uint8_t *blk = img->base + reloc_rva + pos;
        const uint32_t page_rva = rd_u32(blk);
        const uint32_t blk_size = rd_u32(blk + 4);
        if (blk_size < 8u || pos + blk_size > reloc_size)
            break;
        const uint32_t entry_count = (blk_size - 8u) / 2u;
        for (uint32_t i = 0; i < entry_count; ++i) {
            const uint16_t entry = rd_u16(blk + 8u + i * 2u);
            const uint16_t type = entry >> 12u;
            const uint16_t off = entry & 0x0fffu;
            const uint32_t target_rva = page_rva + off;
            if (type == 0u) {
                continue;
            } else if (type == 10u) { /* IMAGE_REL_BASED_DIR64 */
                if ((uint64_t)target_rva + 8u > img->image_size) {
                    set_error(err_buf, err_cap, log, "DIR64 relocation out of bounds at 0x%x", target_rva);
                    return false;
                }
                uint8_t *dst = write_ptr(img, target_rva);
                uint64_t val = 0;
                memcpy(&val, dst, 8);
                val = (uint64_t)((int64_t)val + delta);
                memcpy(dst, &val, 8);
                ++applied;
            } else if (type == 3u) { /* IMAGE_REL_BASED_HIGHLOW */
                if ((uint64_t)target_rva + 4u > img->image_size) {
                    set_error(err_buf, err_cap, log, "HIGHLOW relocation out of bounds at 0x%x", target_rva);
                    return false;
                }
                uint8_t *dst = write_ptr(img, target_rva);
                uint32_t val = 0;
                memcpy(&val, dst, 4);
                val += (uint32_t)delta;
                memcpy(dst, &val, 4);
                ++applied;
            } else {
                set_error(err_buf, err_cap, log, "unsupported relocation type %u at 0x%x", type, target_rva);
                return false;
            }
        }
        pos += blk_size;
    }
    if (log)
        fprintf(log, "HMBTN pe64: applied %zu relocations (delta=0x%" PRIx64 ")\n",
                applied, (uint64_t)delta);
    return true;
}

static bool resolve_imports(Pe64Image *img, uint32_t imp_rva, uint32_t imp_size,
                            Pe64ImportResolverFn resolver, void *resolver_ctx,
                            FILE *log, char *err_buf, size_t err_cap)
{
    if (!resolver || imp_rva == 0 || imp_size == 0)
        return true;
    if ((uint64_t)imp_rva + 20u > img->image_size) {
        set_error(err_buf, err_cap, log, "import directory out of bounds");
        return false;
    }

    size_t resolved_count = 0;
    for (uint32_t off = imp_rva; off + 20u <= img->image_size; off += 20u) {
        const uint8_t *desc = img->base + off;
        const uint32_t ilt_rva = rd_u32(desc);
        const uint32_t name_rva = rd_u32(desc + 12);
        const uint32_t iat_rva = rd_u32(desc + 16);
        if (ilt_rva == 0 && name_rva == 0 && iat_rva == 0)
            break;
        if (name_rva >= img->image_size || iat_rva >= img->image_size) {
            set_error(err_buf, err_cap, log, "corrupt import descriptor");
            return false;
        }
        const char *dll = (const char *)(img->base + name_rva);
        const uint32_t lookup_rva = ilt_rva ? ilt_rva : iat_rva;
        for (uint32_t idx = 0;; ++idx) {
            const uint32_t l_off = lookup_rva + idx * 8u;
            const uint32_t i_off = iat_rva + idx * 8u;
            if ((uint64_t)l_off + 8u > img->image_size || (uint64_t)i_off + 8u > img->image_size)
                break;
            const uint64_t thunk = rd_u64(img->base + l_off);
            if (thunk == 0)
                break;
            const char *fn_name = NULL;
            char ord_buf[32];
            if (thunk & (UINT64_C(1) << 63u)) {
                snprintf(ord_buf, sizeof ord_buf, "#%" PRIu64, thunk & 0xffffu);
                fn_name = ord_buf;
            } else {
                const uint64_t hint_rva = thunk & 0x7fffffffu;
                if (hint_rva + 3u < img->image_size)
                    fn_name = (const char *)(img->base + hint_rva + 2u);
            }
            void *target = resolver(dll, fn_name ? fn_name : "", resolver_ctx);
            uint64_t addr = (uint64_t)(uintptr_t)target;
            memcpy(write_ptr(img, i_off), &addr, 8);
            ++resolved_count;
        }
    }
    if (log)
        fprintf(log, "HMBTN pe64: patched %zu IAT import slots\n", resolved_count);
    return true;
}

bool pe64_load_file(const char *exe_path,
                    Pe64Image *out_img,
                    Pe64ImportResolverFn import_resolver,
                    void *resolver_ctx,
                    FILE *log,
                    char *err_buf,
                    size_t err_cap)
{
    if (!exe_path || !out_img) {
        set_error(err_buf, err_cap, log, "invalid arguments to pe64_load_file");
        return false;
    }
    memset(out_img, 0, sizeof *out_img);
    out_img->jit_exec_handle = -1;
    out_img->jit_write_handle = -1;

    FILE *f = fopen(exe_path, "rb");
    if (!f) {
        set_error(err_buf, err_cap, log, "cannot open PE64 file: %s", exe_path);
        return false;
    }
    if (fseeko(f, 0, SEEK_END) != 0) {
        fclose(f);
        set_error(err_buf, err_cap, log, "cannot seek PE64 file");
        return false;
    }
    const off_t fsz_signed = ftello(f);
    if (fsz_signed < 0x100 || (uint64_t)fsz_signed > 256u * 1024u * 1024u) {
        fclose(f);
        set_error(err_buf, err_cap, log, "invalid PE64 file size");
        return false;
    }
    const size_t file_size = (size_t)fsz_signed;
    uint8_t *file_buf = malloc(file_size);
    if (!file_buf) {
        fclose(f);
        set_error(err_buf, err_cap, log, "out of memory reading PE64 (%zu bytes)", file_size);
        return false;
    }
    if (fseeko(f, 0, SEEK_SET) != 0 || fread(file_buf, 1, file_size, f) != file_size) {
        free(file_buf);
        fclose(f);
        set_error(err_buf, err_cap, log, "failed reading PE64 file");
        return false;
    }
    fclose(f);

    if (file_buf[0] != 'M' || file_buf[1] != 'Z') {
        free(file_buf);
        set_error(err_buf, err_cap, log, "missing MZ DOS signature");
        return false;
    }
    const uint32_t pe_off = rd_u32(file_buf + 0x3c);
    if ((uint64_t)pe_off + 24u + 112u > file_size ||
        memcmp(file_buf + pe_off, "PE\0\0", 4) != 0) {
        free(file_buf);
        set_error(err_buf, err_cap, log, "missing PE\\0\\0 signature");
        return false;
    }

    const uint8_t *coff = file_buf + pe_off + 4u;
    const uint16_t machine = rd_u16(coff);
    const uint16_t num_sections = rd_u16(coff + 2);
    const uint32_t sym_ptr = rd_u32(coff + 8);
    const uint32_t num_syms = rd_u32(coff + 12);
    const uint16_t opt_size = rd_u16(coff + 16);
    if (machine != 0x8664u || num_sections == 0 || num_sections > PE64_MAX_SECTIONS || opt_size < 112u) {
        free(file_buf);
        set_error(err_buf, err_cap, log, "not a valid x86-64 PE64 image (machine=0x%04x)", machine);
        return false;
    }

    const uint8_t *opt = coff + 20u;
    const uint16_t opt_magic = rd_u16(opt);
    if (opt_magic != 0x020bu) {
        free(file_buf);
        set_error(err_buf, err_cap, log, "not a PE32+ optional header (magic=0x%04x)", opt_magic);
        return false;
    }
    const uint64_t preferred_base = rd_u64(opt + 24);
    const uint32_t size_of_image = rd_u32(opt + 56);
    const uint32_t size_of_headers = rd_u32(opt + 60);
    const uint32_t num_rvas = rd_u32(opt + 108);
    if (size_of_image < size_of_headers || size_of_image > PE64_MAX_IMAGE_SIZE ||
        size_of_headers > file_size) {
        free(file_buf);
        set_error(err_buf, err_cap, log, "invalid PE64 SizeOfImage=0x%x", size_of_image);
        return false;
    }

    const uint32_t imp_rva = num_rvas > 1 ? rd_u32(opt + 112 + 1 * 8) : 0;
    const uint32_t imp_size = num_rvas > 1 ? rd_u32(opt + 112 + 1 * 8 + 4) : 0;
    const uint32_t pdata_rva = num_rvas > 3 ? rd_u32(opt + 112 + 3 * 8) : 0;
    const uint32_t pdata_size = num_rvas > 3 ? rd_u32(opt + 112 + 3 * 8 + 4) : 0;
    const uint32_t reloc_rva = num_rvas > 5 ? rd_u32(opt + 112 + 5 * 8) : 0;
    const uint32_t reloc_size = num_rvas > 5 ? rd_u32(opt + 112 + 5 * 8 + 4) : 0;

    const size_t sec_table_off = (size_t)pe_off + 24u + opt_size;
    if (sec_table_off + (size_t)num_sections * 40u > file_size) {
        free(file_buf);
        set_error(err_buf, err_cap, log, "section table truncated");
        return false;
    }

    /* Inspect section layout to determine executable boundary */
    uint32_t sec_vaddrs[PE64_MAX_SECTIONS];
    uint32_t text_rva = 0, text_size = 0, rdata_rva = 0, rdata_size = 0;
    size_t max_exec_end = size_of_headers;
    size_t min_write_start = size_of_image;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint8_t *sh = file_buf + sec_table_off + (size_t)i * 40u;
        const uint32_t vsize = rd_u32(sh + 8);
        const uint32_t vaddr = rd_u32(sh + 12);
        const uint32_t rsize = rd_u32(sh + 16);
        const uint32_t chars = rd_u32(sh + 36);
        sec_vaddrs[i] = vaddr;
        const size_t span = vsize > rsize ? vsize : rsize;
        if ((uint64_t)vaddr + span > size_of_image) {
            free(file_buf);
            set_error(err_buf, err_cap, log, "section %u exceeds SizeOfImage", i);
            return false;
        }
        if (memcmp(sh, ".text\0\0\0", 8) == 0) {
            text_rva = vaddr;
            text_size = vsize > 0 ? vsize : rsize;
        } else if (memcmp(sh, ".rdata\0\0", 8) == 0) {
            rdata_rva = vaddr;
            rdata_size = vsize > 0 ? vsize : rsize;
        }
        if (chars & PE64_SCN_MEM_EXECUTE) {
            if ((size_t)vaddr + span > max_exec_end)
                max_exec_end = (size_t)vaddr + span;
        }
        if ((chars & PE64_SCN_MEM_WRITE) && !(chars & PE64_SCN_MEM_EXECUTE)) {
            if (vaddr < min_write_start)
                min_write_start = vaddr;
        }
    }

    const size_t alloc_size = align_up(size_of_image, PE64_PAGE_ALIGN);
    const size_t exec_end = align_up(max_exec_end, 0x4000u); /* 16 KiB PS4 page alignment */
    const bool can_split_wx = exec_end <= min_write_start;

    out_img->image_size = size_of_image;
    out_img->min_write_start = min_write_start;
    out_img->preferred_base = preferred_base;

    if (!allocate_image_memory(out_img, alloc_size, exec_end, can_split_wx, log, err_buf, err_cap)) {
        free(file_buf);
        return false;
    }

    /* Copy PE headers & all sections */
    memcpy(write_ptr(out_img, 0), file_buf, size_of_headers);
    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint8_t *sh = file_buf + sec_table_off + (size_t)i * 40u;
        const uint32_t vaddr = rd_u32(sh + 12);
        const uint32_t rsize = rd_u32(sh + 16);
        const uint32_t rptr = rd_u32(sh + 20);
        if (rsize == 0)
            continue;
        if ((uint64_t)rptr + rsize > file_size || (uint64_t)vaddr + rsize > size_of_image) {
            free(file_buf);
            pe64_unload(out_img);
            set_error(err_buf, err_cap, log, "section %u raw data out of bounds", i);
            return false;
        }
        /* Handle sections that straddle exec_end cleanly */
        if (out_img->exec_write_alias && vaddr < out_img->exec_end &&
            (size_t)vaddr + rsize > out_img->exec_end) {
            const size_t first = out_img->exec_end - vaddr;
            memcpy(out_img->exec_write_alias + vaddr, file_buf + rptr, first);
            memcpy(out_img->base + out_img->exec_end, file_buf + rptr + first, rsize - first);
        } else {
            memcpy(write_ptr(out_img, vaddr), file_buf + rptr, rsize);
        }
    }

    /* Parse COFF symbols from raw file buffer before freeing it */
    const bool sym_ok = parse_coff_symbols(file_buf, file_size, sym_ptr, num_syms,
                                           sec_vaddrs, num_sections, out_img, log);
    free(file_buf);
    if (!sym_ok) {
        pe64_unload(out_img);
        set_error(err_buf, err_cap, log, "failed parsing PE64 COFF symbols");
        return false;
    }

    /* Fallback for stripped v2.0+ hmgame.dll: resolve symbols via .pdata/AOB/xref */
    if (out_img->symbol_count == 0) {
        if (!resolve_stripped_hmbtn_symbols(out_img, pdata_rva, pdata_size,
                                            text_rva, text_size, rdata_rva, rdata_size, log)) {
            pe64_unload(out_img);
            set_error(err_buf, err_cap, log,
                      "stripped PE64 could not be resolved (missing .pdata or HMBTN signatures)");
            return false;
        }
    }

    if (!apply_relocations(out_img, reloc_rva, reloc_size, log, err_buf, err_cap)) {
        pe64_unload(out_img);
        return false;
    }
    if (!resolve_imports(out_img, imp_rva, imp_size, import_resolver, resolver_ctx, log, err_buf, err_cap)) {
        pe64_unload(out_img);
        return false;
    }
    return true;
}

void *pe64_find_symbol(const Pe64Image *img, const char *name, uint32_t *out_rva)
{
    if (!img || !img->base || !img->symbols || !name)
        return NULL;
    size_t lo = 0;
    size_t hi = img->symbol_count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const int cmp = strcmp(img->symbols[mid].name, name);
        if (cmp == 0) {
            if (out_rva)
                *out_rva = img->symbols[mid].rva;
            return img->base + img->symbols[mid].rva;
        }
        if (cmp < 0)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return NULL;
}

bool pe64_hook_symbol(Pe64Image *img, const char *name, void *target, FILE *log)
{
    uint32_t rva = 0;
    if (!pe64_find_symbol(img, name, &rva)) {
        if (log)
            fprintf(log, "HMBTN pe64: symbol not found for hook: %s\n", name);
        return false;
    }
    if ((uint64_t)rva + 12u > img->image_size)
        return false;
    uint8_t stub[12] = {
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, /* movabs rax, target */
        0xff, 0xe0                          /* jmp rax */
    };
    const uint64_t addr = (uint64_t)(uintptr_t)target;
    memcpy(stub + 2, &addr, 8);
    memcpy(write_ptr(img, rva), stub, sizeof stub);
    return true;
}

bool pe64_finalize_protections(Pe64Image *img, FILE *log, char *err_buf, size_t err_cap)
{
    if (!img || !img->base)
        return false;
    if (img->backend == PE64_MEM_MMAP_MPROTECT) {
        const int prot = (img->exec_end > img->min_write_start)
                             ? (PROT_READ | PROT_WRITE | PROT_EXEC)
                             : (PROT_READ | PROT_EXEC);
#ifdef HMBTN_PS4
        const int rc = sceKernelMprotect(img->base, img->exec_end, prot);
        if (rc != 0) {
            set_error(err_buf, err_cap, log,
                      "sceKernelMprotect(prot=0x%x) failed (rc=0x%08x)", prot, (unsigned)rc);
            return false;
        }
#else
        if (mprotect(img->base, img->exec_end, prot) != 0) {
            set_error(err_buf, err_cap, log, "mprotect(prot=0x%x) failed (errno=%d)", prot, errno);
            return false;
        }
#endif
    }
    __builtin___clear_cache((char *)img->base, (char *)(img->base + img->exec_end));
    return true;
}

void pe64_unload(Pe64Image *img)
{
    if (!img)
        return;
    free(img->symbols);
    free(img->symbol_names_buf);
    if (img->exec_write_alias)
        munmap(img->exec_write_alias, img->exec_end);
    if (img->base) {
#ifdef HMBTN_PS4
        if (img->backend == PE64_MEM_PS4_FLEX_RWX || img->backend == PE64_MEM_PS4_JIT_DUAL)
            sceKernelMunmap(img->base, img->alloc_size);
        else
            munmap(img->base, img->alloc_size);
#else
        munmap(img->base, img->alloc_size);
#endif
    }
#ifdef HMBTN_PS4
    if (img->jit_write_handle >= 0)
        close(img->jit_write_handle);
    if (img->jit_exec_handle >= 0)
        close(img->jit_exec_handle);
#endif
    memset(img, 0, sizeof *img);
    img->jit_exec_handle = -1;
    img->jit_write_handle = -1;
}
