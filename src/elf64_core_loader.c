#include "launcher/elf64_core_loader.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* ============================================================================
 *  Standalone x86-64 ELF64 ET_DYN Core Loader (PS4 Orbis & Linux/WSL compatible)
 *  - Maps PT_LOAD segments into a single contiguous RWX region via mmap()
 *  - Resolves DT_RELA and DT_JMPREL relocations against host symbol table
 *  - Zero external loader dependencies (no sceKernelLoadStartModule / dlopen)
 * ============================================================================ */

enum {
    ELF_CLASS_64 = 2,
    ELF_DATA_LSB = 1,
    ELF_TYPE_DYN = 3,
    ELF_MACHINE_X86_64 = 62,

    PT_LOAD = 1,
    PT_DYNAMIC = 2,

    SHT_DYNSYM = 11,

    DT_NULL = 0,
    DT_PLTRELSZ = 2,
    DT_STRTAB = 5,
    DT_SYMTAB = 6,
    DT_RELA = 7,
    DT_RELASZ = 8,
    DT_RELAENT = 9,
    DT_STRSZ = 10,
    DT_SYMENT = 11,
    DT_JMPREL = 23,

    R_X86_64_NONE = 0,
    R_X86_64_64 = 1,
    R_X86_64_GLOB_DAT = 6,
    R_X86_64_JUMP_SLOT = 7,
    R_X86_64_RELATIVE = 8,

    SHN_UNDEF = 0,

    CORE_MAX_FILE_SIZE = 8 * 1024 * 1024,
    CORE_MAX_IMAGE_SIZE = 16 * 1024 * 1024,
};

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64Shdr;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} Elf64Dyn;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64Sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} Elf64Rela;

static inline uint32_t elf64_r_sym(uint64_t info)  { return (uint32_t)(info >> 32u); }
static inline uint32_t elf64_r_type(uint64_t info) { return (uint32_t)(info & 0xffffffffu); }

static uint8_t *read_whole_file(const char *path, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseeko(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    const off_t sz = ftello(f);
    if (sz < (off_t)sizeof(Elf64Ehdr) || sz > (off_t)CORE_MAX_FILE_SIZE) {
        fclose(f);
        return NULL;
    }
    if (fseeko(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    const size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_size = (size_t)sz;
    return buf;
}

bool elf64_core_validate_header(const uint8_t *buf, size_t len)
{
    if (!buf || len < sizeof(Elf64Ehdr))
        return false;
    Elf64Ehdr eh;
    memcpy(&eh, buf, sizeof eh);
    if (eh.e_ident[0] != 0x7fu || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L'   || eh.e_ident[3] != 'F')
        return false;
    if (eh.e_ident[4] != ELF_CLASS_64 || eh.e_ident[5] != ELF_DATA_LSB)
        return false;
    if (eh.e_type != ELF_TYPE_DYN || eh.e_machine != ELF_MACHINE_X86_64)
        return false;
    if (eh.e_phentsize < sizeof(Elf64Phdr) || eh.e_phnum == 0 || eh.e_phnum > 64)
        return false;
    return true;
}

static bool apply_rela_table(uint8_t *base, uint64_t min_vaddr, size_t image_size,
                             const Elf64Rela *relas, size_t count,
                             const Elf64Sym *syms, size_t sym_count,
                             const char *strtab, size_t strsz,
                             HmbtnCoreSymResolverFn resolver, void *resolver_ctx,
                             uint32_t *applied_out, FILE *log)
{
    const uintptr_t load_bias = (uintptr_t)base - (uintptr_t)min_vaddr;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t r_off = relas[i].r_offset;
        const uint32_t r_type = elf64_r_type(relas[i].r_info);
        const uint32_t r_sym = elf64_r_sym(relas[i].r_info);
        const int64_t r_add = relas[i].r_addend;

        if (r_type == R_X86_64_NONE)
            continue;
        if (r_off < min_vaddr || (r_off - min_vaddr) + 8u > image_size) {
            if (log) fprintf(log, "HMBTN core: reloc #%zu offset 0x%" PRIx64 " out of bounds\n", i, r_off);
            return false;
        }
        uint64_t *slot = (uint64_t *)(base + (r_off - min_vaddr));

        if (r_type == R_X86_64_RELATIVE) {
            *slot = (uint64_t)((int64_t)load_bias + r_add);
            ++(*applied_out);
            continue;
        }

        if (r_type == R_X86_64_GLOB_DAT || r_type == R_X86_64_JUMP_SLOT || r_type == R_X86_64_64) {
            if (!syms || !strtab || r_sym >= sym_count) {
                if (log) fprintf(log, "HMBTN core: reloc #%zu bad sym index %u (max=%zu)\n", i, r_sym, sym_count);
                return false;
            }
            const Elf64Sym *sym = &syms[r_sym];
            uintptr_t addr = 0;
            if (sym->st_shndx != SHN_UNDEF) {
                addr = load_bias + (uintptr_t)sym->st_value;
            } else {
                if (sym->st_name >= strsz) {
                    if (log) fprintf(log, "HMBTN core: sym #%u name offset out of range\n", r_sym);
                    return false;
                }
                const char *sname = strtab + sym->st_name;
                void *resolved = resolver ? resolver(sname, resolver_ctx) : NULL;
                if (!resolved) {
                    if (log) fprintf(log, "HMBTN core: unresolved host symbol '%s'\n", sname);
                    return false;
                }
                addr = (uintptr_t)resolved;
            }
            if (r_type == R_X86_64_64) {
                *slot = (uint64_t)((int64_t)addr + r_add);
            } else {
                *slot = (uint64_t)addr;
            }
            ++(*applied_out);
            continue;
        }

        if (log) fprintf(log, "HMBTN core: unsupported reloc type %u at #%" PRIu64 "\n", r_type, (uint64_t)i);
        return false;
    }
    return true;
}

bool elf64_core_load_file(const char *path,
                          HmbtnCoreSymResolverFn resolver,
                          void *resolver_ctx,
                          HmbtnElf64Core *out,
                          FILE *log)
{
    if (!path || !out)
        return false;
    memset(out, 0, sizeof *out);

    size_t file_size = 0;
    uint8_t *file_buf = read_whole_file(path, &file_size);
    if (!file_buf)
        return false;

    if (!elf64_core_validate_header(file_buf, file_size)) {
        if (log) fprintf(log, "HMBTN core: invalid ELF64 header in %s\n", path);
        free(file_buf);
        return false;
    }

    Elf64Ehdr eh;
    memcpy(&eh, file_buf, sizeof eh);
    if (eh.e_phoff + (uint64_t)eh.e_phnum * eh.e_phentsize > file_size) {
        free(file_buf);
        return false;
    }

    /* Compute virtual address span across all PT_LOAD segments. */
    uint64_t min_vaddr = UINT64_MAX;
    uint64_t max_vaddr = 0;
    bool has_load = false;
    Elf64Phdr dyn_ph = {0};
    bool has_dyn = false;

    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph;
        memcpy(&ph, file_buf + eh.e_phoff + (size_t)i * eh.e_phentsize, sizeof ph);
        if (ph.p_type == PT_LOAD) {
            if (ph.p_memsz < ph.p_filesz || ph.p_offset + ph.p_filesz > file_size) {
                free(file_buf);
                return false;
            }
            if (ph.p_vaddr < min_vaddr) min_vaddr = ph.p_vaddr;
            if (ph.p_vaddr + ph.p_memsz > max_vaddr) max_vaddr = ph.p_vaddr + ph.p_memsz;
            has_load = true;
        } else if (ph.p_type == PT_DYNAMIC) {
            dyn_ph = ph;
            has_dyn = true;
        }
    }

    if (!has_load || !has_dyn || max_vaddr <= min_vaddr) {
        free(file_buf);
        return false;
    }
    const size_t raw_span = (size_t)(max_vaddr - min_vaddr);
    const size_t image_size = (raw_span + 0x3fffu) & ~(size_t)0x3fffu; /* 16 KB page aligned */
    if (image_size == 0 || image_size > CORE_MAX_IMAGE_SIZE) {
        free(file_buf);
        return false;
    }

    /* Determine exact .dynsym entry count from section headers (safe bound for symbol indexing). */
    size_t dynsym_count = 0;
    if (eh.e_shoff > 0 && eh.e_shnum > 0 && eh.e_shentsize >= sizeof(Elf64Shdr) &&
        eh.e_shoff + (uint64_t)eh.e_shnum * eh.e_shentsize <= file_size) {
        for (uint16_t i = 0; i < eh.e_shnum; ++i) {
            Elf64Shdr sh;
            memcpy(&sh, file_buf + eh.e_shoff + (size_t)i * eh.e_shentsize, sizeof sh);
            if (sh.sh_type == SHT_DYNSYM && sh.sh_entsize >= sizeof(Elf64Sym)) {
                dynsym_count = (size_t)(sh.sh_size / sh.sh_entsize);
                break;
            }
        }
    }

    void *mem = mmap(NULL, image_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED || !mem) {
        if (log) fprintf(log, "HMBTN core: mmap(%zu RWX) failed\n", image_size);
        free(file_buf);
        return false;
    }
    memset(mem, 0, image_size);
    uint8_t *base = (uint8_t *)mem;

    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph;
        memcpy(&ph, file_buf + eh.e_phoff + (size_t)i * eh.e_phentsize, sizeof ph);
        if (ph.p_type == PT_LOAD && ph.p_filesz > 0) {
            memcpy(base + (ph.p_vaddr - min_vaddr), file_buf + ph.p_offset, (size_t)ph.p_filesz);
        }
    }
    free(file_buf);
    file_buf = NULL;

    /* Parse PT_DYNAMIC directly from mapped image. */
    if (dyn_ph.p_vaddr < min_vaddr || (dyn_ph.p_vaddr - min_vaddr) + dyn_ph.p_memsz > image_size) {
        munmap(mem, image_size);
        return false;
    }
    const Elf64Dyn *dyn = (const Elf64Dyn *)(base + (dyn_ph.p_vaddr - min_vaddr));
    const size_t dyn_max = (size_t)(dyn_ph.p_memsz / sizeof(Elf64Dyn));

    uint64_t dt_symtab = 0, dt_strtab = 0, dt_strsz = 0;
    uint64_t dt_rela = 0, dt_relasz = 0, dt_relaent = sizeof(Elf64Rela);
    uint64_t dt_jmprel = 0, dt_pltrelsz = 0;

    for (size_t i = 0; i < dyn_max && dyn[i].d_tag != DT_NULL; ++i) {
        switch (dyn[i].d_tag) {
        case DT_SYMTAB:   dt_symtab = dyn[i].d_val; break;
        case DT_STRTAB:   dt_strtab = dyn[i].d_val; break;
        case DT_STRSZ:    dt_strsz = dyn[i].d_val; break;
        case DT_RELA:     dt_rela = dyn[i].d_val; break;
        case DT_RELASZ:   dt_relasz = dyn[i].d_val; break;
        case DT_RELAENT:  dt_relaent = dyn[i].d_val; break;
        case DT_JMPREL:   dt_jmprel = dyn[i].d_val; break;
        case DT_PLTRELSZ: dt_pltrelsz = dyn[i].d_val; break;
        default: break;
        }
    }

    const Elf64Sym *syms = NULL;
    const char *strtab = NULL;
    if (dt_symtab >= min_vaddr && (dt_symtab - min_vaddr) < image_size)
        syms = (const Elf64Sym *)(base + (dt_symtab - min_vaddr));
    if (dt_strtab >= min_vaddr && (dt_strtab - min_vaddr) + dt_strsz <= image_size)
        strtab = (const char *)(base + (dt_strtab - min_vaddr));

    if (dynsym_count == 0 && syms && strtab && dt_strtab > dt_symtab) {
        /* Fallback bound if section headers were stripped. */
        dynsym_count = (size_t)((dt_strtab - dt_symtab) / sizeof(Elf64Sym));
    }

    uint32_t reloc_count = 0;
    if (dt_rela && dt_relasz > 0) {
        if (dt_relaent != sizeof(Elf64Rela) || dt_rela < min_vaddr ||
            (dt_rela - min_vaddr) + dt_relasz > image_size) {
            munmap(mem, image_size);
            return false;
        }
        const Elf64Rela *relas = (const Elf64Rela *)(base + (dt_rela - min_vaddr));
        if (!apply_rela_table(base, min_vaddr, image_size, relas,
                              (size_t)(dt_relasz / sizeof(Elf64Rela)),
                              syms, dynsym_count, strtab, (size_t)dt_strsz,
                              resolver, resolver_ctx, &reloc_count, log)) {
            munmap(mem, image_size);
            return false;
        }
    }

    if (dt_jmprel && dt_pltrelsz > 0) {
        if (dt_jmprel < min_vaddr || (dt_jmprel - min_vaddr) + dt_pltrelsz > image_size) {
            munmap(mem, image_size);
            return false;
        }
        const Elf64Rela *relas = (const Elf64Rela *)(base + (dt_jmprel - min_vaddr));
        if (!apply_rela_table(base, min_vaddr, image_size, relas,
                              (size_t)(dt_pltrelsz / sizeof(Elf64Rela)),
                              syms, dynsym_count, strtab, (size_t)dt_strsz,
                              resolver, resolver_ctx, &reloc_count, log)) {
            munmap(mem, image_size);
            return false;
        }
    }

    /* Locate exported hmbtn_core_main in .dynsym. */
    HmbtnCoreMainFn entry = NULL;
    if (syms && strtab) {
        const uintptr_t load_bias = (uintptr_t)base - (uintptr_t)min_vaddr;
        for (size_t i = 0; i < dynsym_count; ++i) {
            if (syms[i].st_shndx == SHN_UNDEF || syms[i].st_name >= dt_strsz)
                continue;
            if (strcmp(strtab + syms[i].st_name, "hmbtn_core_main") == 0) {
                const uint64_t sv = syms[i].st_value;
                if (sv >= min_vaddr && (sv - min_vaddr) < image_size) {
                    entry = (HmbtnCoreMainFn)(load_bias + (uintptr_t)sv);
                }
                break;
            }
        }
    }

    if (!entry) {
        if (log) fprintf(log, "HMBTN core: exported symbol 'hmbtn_core_main' not found in %s\n", path);
        munmap(mem, image_size);
        return false;
    }

    out->image_base = mem;
    out->image_size = image_size;
    out->entry = entry;
    out->reloc_count = reloc_count;
    out->sym_count = (uint32_t)dynsym_count;
    if (log) {
        fprintf(log, "HMBTN core: loaded %s at %p (%zu bytes, %u relocs, entry=%p)\n",
                path, mem, image_size, reloc_count, (void *)(uintptr_t)entry);
        fflush(log);
    }
    return true;
}

void elf64_core_unload(HmbtnElf64Core *core)
{
    if (!core)
        return;
    if (core->image_base && core->image_size > 0) {
        munmap(core->image_base, core->image_size);
    }
    memset(core, 0, sizeof *core);
}
