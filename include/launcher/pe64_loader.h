#ifndef HMBTN_LAUNCHER_PE64_LOADER_H
#define HMBTN_LAUNCHER_PE64_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *name;
    uint32_t rva;
    uint16_t section;
} Pe64Symbol;

typedef enum {
    PE64_MEM_NONE = 0,
    PE64_MEM_MMAP_RWX = 1,
    PE64_MEM_PS4_FLEX_RWX = 2,
    PE64_MEM_PS4_JIT_DUAL = 3,
    PE64_MEM_MMAP_MPROTECT = 4,
} Pe64MemBackend;

typedef struct {
    uint8_t *base;             /* Executable/data contiguous image base */
    uint8_t *exec_write_alias; /* Separate RW view for [0..exec_end) when using W^X dual-map */
    size_t alloc_size;
    size_t image_size;
    size_t exec_end;           /* End of executable region (page-aligned) */
    size_t min_write_start;    /* Lowest RVA of a writable non-exec section */
    uint64_t preferred_base;
    Pe64MemBackend backend;
    int jit_exec_handle;
    int jit_write_handle;
    Pe64Symbol *symbols;
    size_t symbol_count;
    char *symbol_names_buf;
} Pe64Image;

typedef void *(*Pe64ImportResolverFn)(const char *dll_name, const char *func_name, void *user_ctx);

/*
 * Load a Windows x86-64 PE64 executable into memory, apply base relocations,
 * resolve its Import Address Table via resolver, and index its COFF symbols.
 * Call pe64_finalize_protections() after installing all trampolines.
 */
bool pe64_load_file(const char *exe_path,
                    Pe64Image *out_img,
                    Pe64ImportResolverFn import_resolver,
                    void *resolver_ctx,
                    FILE *log,
                    char *err_buf,
                    size_t err_cap);

/* Look up a COFF symbol by exact name; returns runtime VA or NULL if absent. */
void *pe64_find_symbol(const Pe64Image *img, const char *name, uint32_t *out_rva);

/* Install a 12-byte x64 absolute jump trampoline (movabs rax, target; jmp rax). */
bool pe64_hook_symbol(Pe64Image *img, const char *name, void *target, FILE *log);

/* Apply final RX protection (for mprotect backend) and flush instruction cache. */
bool pe64_finalize_protections(Pe64Image *img, FILE *log, char *err_buf, size_t err_cap);

/* Unmap image memory and free symbol tables. */
void pe64_unload(Pe64Image *img);

const char *pe64_backend_name(Pe64MemBackend backend);

#ifdef __cplusplus
}
#endif

#endif
