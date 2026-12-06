#include "penyu_host_memory.h"

#include <inttypes.h>

static void emit_test_trace(const PenyuHost *host, uint32_t command)
{
    FILE *log = host->diagnostics ? host->diagnostics : stderr;
    if ((command >> 24) == 0x16) {
        fprintf(log, "[test] addr %" PRIu32 "\n", command & 0xffffffu);
    } else {
        fprintf(log, "[test] frame %" PRIu32 ": %07" PRIx32 "\n",
                host->video.frame_no, command & 0x0fffffffu);
    }
}

static void dispatch_packet(PenyuHost *host, uint32_t command)
{
    PenyuHostConfig *config = &host->config;
    const int32_t value = (int32_t)(command & 0xffffu) - 0x8000;
    switch (command >> 24) {
    case 0x20:
        config->route_scene = (uint8_t)(command >> 16);
        config->route_y = value;
        break;
    case 0x21:
        config->route_x = value;
        break;
    case 0x22:
        if (config->record_route)
            config->record_route(config->service_context, config->route_scene,
                                 config->route_x, config->route_y, value);
        break;
    default:
        if ((command >> 28) == 1)
            emit_test_trace(host, command);
        break;
    }
}

uint32_t penyu_host_config(uint64_t context, uint64_t operation)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host)
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);

    static const PenyuHostTestOptions defaults = {.width = 340, .depth = 650};
    const uint32_t command = (uint32_t)operation;
    PenyuHostConfig *config = &host->config;
    const PenyuHostTestOptions *test = config->test_options ? config->test_options : &defaults;
    switch (command) {
    case 0:
        return config->widescreen_margin;
    case 0x101:
        config->world_frame = host->video.frame_no;
        return 0;
    case 0x200:
        return (uint32_t)config->startup_test;
    case 0x201:
        return host->video.frame_no;
    case 0x202:
        return (uint32_t)test->area;
    case 0x203:
        return (uint32_t)test->tool;
    case 0x204:
        return (uint32_t)test->width;
    case 0x205:
        return (uint32_t)test->depth;
    case 0x206:
        return (uint32_t)test->delta_x;
    case 0x207:
        return (uint32_t)test->delta_z;
    case 0x208:
        return (uint32_t)test->rotation_y;
    case 0x209:
        return (uint32_t)test->actor;
    case 0x20a:
        return (uint32_t)test->camera;
    case 0x20b:
        return (uint32_t)test->debug;
    case 0x300:
    case 0x301:
        config->guest_skip = command == 0x301;
        return 0;
    case 0x400:
        if (config->service_requests)
            config->service_requests(config->service_context);
        return (config->enabled_cheats & 3u) | config->pending_cheats;
    case 0x402:
        config->pending_cheats = 0;
        return 0;
    case 0x501:
        return config->record_route != NULL;
    default:
        if ((command & 0xffff0000u) == 0x2e030000u) {
            static uint64_t rng_state = UINT64_C(0x9e3779b97f4a7c15);
            rng_state += ((uint64_t)host->video.frame_no * UINT64_C(0xd1b54a32d192ed03)) ^
                         UINT64_C(0x9e3779b97f4a7c15);
            uint64_t z = rng_state + UINT64_C(0x9e3779b97f4a7c15);
            z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
            z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
            z ^= z >> 31;
            const uint32_t out = (uint32_t)z;
            return out ? out : 1u;
        }
        if ((command & 0xfffffff0u) == 0x600) {
            config->music_muted = (command & 15u) == 1;
            if (config->set_music_muted)
                config->set_music_muted(config->service_context, config->music_muted);
        } else {
            dispatch_packet(host, command);
        }
        return 0;
    }
}

uint32_t w2c_host_config(uint64_t context, uint64_t operation)
{
    return penyu_host_config(context, operation);
}
