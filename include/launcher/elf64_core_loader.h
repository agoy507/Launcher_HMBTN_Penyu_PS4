#ifndef HMBTN_ELF64_CORE_LOADER_H
#define HMBTN_ELF64_CORE_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *(*HmbtnCoreSymResolverFn)(const char *symbol_name, void *ctx);

typedef int (*HmbtnCoreMainFn)(int skip_self_update);

typedef struct {
    void *image_base;
    size_t image_size;
    HmbtnCoreMainFn entry;
    uint32_t reloc_count;
    uint32_t sym_count;
} HmbtnElf64Core;

/* Validate basic ELF64 x86-64 ET_DYN header from a buffer (at least 64 bytes). */
bool elf64_core_validate_header(const uint8_t *buf, size_t len);

/* Load an x86-64 ET_DYN ELF64 core file into RWX memory, apply DT_RELA & DT_JMPREL
   relocations against host symbols via resolver, and locate exported "hmbtn_core_main". */
bool elf64_core_load_file(const char *path,
                          HmbtnCoreSymResolverFn resolver,
                          void *resolver_ctx,
                          HmbtnElf64Core *out,
                          FILE *log);

void elf64_core_unload(HmbtnElf64Core *core);

#ifdef __cplusplus
}
#endif

#endif
