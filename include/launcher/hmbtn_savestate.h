#ifndef HMBTN_LAUNCHER_SAVESTATE_H
#define HMBTN_LAUNCHER_SAVESTATE_H

#include "port_base/penyu_host.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HMBTN_SAVESTATE_SLOTS 5

typedef enum {
    HMBTN_SS_OP_NONE = 0,
    HMBTN_SS_OP_SAVE = 1,
    HMBTN_SS_OP_LOAD = 2,
} HmbtnSaveStateOp;

typedef enum {
    HMBTN_SS_STATUS_NONE = 0,
    HMBTN_SS_STATUS_SAVED = 1,
    HMBTN_SS_STATUS_LOADED = 2,
    HMBTN_SS_STATUS_EMPTY = 3,
    HMBTN_SS_STATUS_INCOMPATIBLE = 4,
    HMBTN_SS_STATUS_UNAVAILABLE = 5,
    HMBTN_SS_STATUS_ERROR = 6,
} HmbtnSaveStateStatus;

typedef void (*HmbtnSaveStateNotifyFn)(void *context, HmbtnSaveStateStatus status, int slot);

typedef struct {
    char states_dir[512];
    uint32_t variant_id;
    uint32_t pack_crc32;
    FILE *log;
    HmbtnSaveStateOp pending_op;
    int pending_slot;
    unsigned int pending_ttl;
    HmbtnSaveStateNotifyFn notify;
    void *notify_context;
} HmbtnSaveStateCtx;

void hmbtn_savestate_init(HmbtnSaveStateCtx *ctx,
                          const char *states_dir,
                          uint32_t variant_id,
                          uint32_t pack_crc32,
                          FILE *log);

void hmbtn_savestate_set_notify(HmbtnSaveStateCtx *ctx,
                                HmbtnSaveStateNotifyFn notify,
                                void *notify_context);

/* Returns true if slot (1..5) exists and matches current variant_id + pack_crc32. */
bool hmbtn_savestate_slot_exists(const HmbtnSaveStateCtx *ctx, int slot);

/* Queue a save or load to execute at the next safe w2c_host_config(0x400) checkpoint. */
void hmbtn_savestate_request(HmbtnSaveStateCtx *ctx, HmbtnSaveStateOp op, int slot);

/* Called from PenyuHostConfig.service_requests inside w2c_host_config(0x400). */
void hmbtn_savestate_service(HmbtnSaveStateCtx *ctx, PenyuHost *host);

/* Called once per presented frame to expire pending requests in scenes without 0x400. */
void hmbtn_savestate_tick_frame(HmbtnSaveStateCtx *ctx);

/* Direct synchronous save/load helpers (must only be called at a 0x400 checkpoint). */
HmbtnSaveStateStatus hmbtn_savestate_save_now(HmbtnSaveStateCtx *ctx, PenyuHost *host, int slot);
HmbtnSaveStateStatus hmbtn_savestate_load_now(HmbtnSaveStateCtx *ctx, PenyuHost *host, int slot);

#ifdef __cplusplus
}
#endif

#endif
