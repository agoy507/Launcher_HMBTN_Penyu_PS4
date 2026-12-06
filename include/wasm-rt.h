#ifndef HMBTN_LAUNCHER_WASM_RT_H
#define HMBTN_LAUNCHER_WASM_RT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WASM_RT_TRAP_NONE = 0,
    WASM_RT_TRAP_OOB = 1,
    WASM_RT_TRAP_INT_OVERFLOW = 2,
    WASM_RT_TRAP_DIV_BY_ZERO = 3,
    WASM_RT_TRAP_INVALID_CONVERSION = 4,
    WASM_RT_TRAP_UNREACHABLE = 5,
    WASM_RT_TRAP_CALL_INDIRECT = 6,
    WASM_RT_TRAP_UNCAUGHT_EXCEPTION = 7,
    WASM_RT_TRAP_UNALIGNED = 8,
    WASM_RT_TRAP_EXHAUSTION = 9,
} wasm_rt_trap_t;

_Noreturn void wasm_rt_trap(wasm_rt_trap_t code);

#ifdef __cplusplus
}
#endif

#endif
