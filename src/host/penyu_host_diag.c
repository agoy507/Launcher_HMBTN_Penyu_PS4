#include "penyu_host_memory.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static const char *guest_diagnostic_message(PenyuHost *host, uint32_t offset, size_t *length)
{
    const PenyuGuestMemory memory = guest_memory(host);
    const char *message = (const char *)guest_span(memory, offset, 1);
    const char *end = memchr(message, '\0', memory.size - offset);
    if (!end)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    *length = (size_t)(end - message);
    return message;
}

void w2c_host_print(uint64_t context, uint64_t message_offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    size_t length;
    const char *message = guest_diagnostic_message(host, (uint32_t)message_offset, &length);
    FILE *log = host->diagnostics ? host->diagnostics : stderr;
    fwrite(message, 1, length, log);
}

_Noreturn void w2c_host_abort(uint64_t context, uint64_t message_offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    size_t length;
    const char *message = guest_diagnostic_message(host, (uint32_t)message_offset, &length);
    const int limit = length > 1024 ? 1024 : (int)length;
    FILE *log = host->diagnostics ? host->diagnostics : stderr;
    fprintf(log, "game stopped: %.*s\n", limit, message);
    fflush(log);
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
}

/* The recovered callers pass a verified descriptor arity. Log once per slot. */
uint64_t penyu_gameid_note_mismatch(uint32_t index, int32_t supplied, int32_t expected)
{
    enum { TABLE_ENTRY_LIMIT = 4096, BITS_PER_WORD = 64 };
    static _Atomic uint64_t seen[TABLE_ENTRY_LIMIT / BITS_PER_WORD];

    if (index >= TABLE_ENTRY_LIMIT)
        return 1;

    const uint64_t bit = UINT64_C(1) << (index % BITS_PER_WORD);
    if ((atomic_fetch_or_explicit(&seen[index / BITS_PER_WORD], bit, memory_order_relaxed) & bit) != 0)
        return 1;

    if (supplied < expected) {
        fprintf(stderr, "WASM table entry %" PRIu32 " received %" PRId32 " of %" PRId32 " arguments\n",
                index, supplied, expected);
    } else if (getenv("HMBTN_DEBUG")) {
        fprintf(stderr, "WASM table entry %" PRIu32 " called through a mismatched type\n", index);
    }
    return 1;
}
