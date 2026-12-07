#ifndef HMBTN_LAUNCHER_MSABI_BRIDGE_H
#define HMBTN_LAUNCHER_MSABI_BRIDGE_H

#include "launcher/pe64_loader.h"
#include "port_base/penyu_host.h"
#include "wasm-rt.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Import resolver passed to pe64_load_file() to bind CRT imports (memcpy,
 * memcmp, memset, memmove, _assert, etc.) to ms_abi host shims and unknown
 * Win32 imports to a diagnostic trap.
 */
void *hmbtn_pe64_resolve_import(const char *dll_name, const char *func_name, void *user_ctx);

/*
 * Install all 37 ms_abi hooks (29 w2c_host_*, 6 wasm_rt_*, __emutls_get_address,
 * w2c_note_mismatch) into a loaded PE64 image.
 */
bool hmbtn_pe64_install_hooks(Pe64Image *img, FILE *log, char *err_buf, size_t err_cap);

/*
 * Instantiate and run the loaded PE64's game module ("gameid" when variant_id==1,
 * "gameen" when variant_id==0) using the supplied PenyuHost.
 * Returns WASM_RT_TRAP_NONE if the guest returned normally, or the trap code.
 */
wasm_rt_trap_t hmbtn_pe64_run_module(Pe64Image *img,
                                     PenyuHost *host,
                                     uint32_t variant_id,
                                     FILE *log,
                                     char *err_buf,
                                     size_t err_cap);

/*
 * Read the current WASM shadow stack pointer (w2c_g0 at instance+0x08).
 * Verifies runtime layout invariant (g_active_memory == instance + 0x10).
 */
bool hmbtn_pe64_get_guest_sp(const PenyuHost *host, uint32_t *out_sp);

#ifdef __cplusplus
}
#endif

#endif
