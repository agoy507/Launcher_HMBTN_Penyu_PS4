#ifndef PORT_BASE_PENYU_XA_H
#define PORT_BASE_PENYU_XA_H

#include "port_base/penyu_disc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*submit)(void *context, const int16_t *stereo, size_t frames, uint32_t rate);
    void (*reset)(void *context);
} PenyuXaOutput;

typedef struct {
    PenyuXaOutput output;
    void *output_context;
    PenyuDisc *disc;
    uint32_t file;
    uint32_t channel;
    uint32_t lba;
    uint32_t next_sector;
    uint32_t sector_fraction;
    int32_t previous[2];
    int32_t previous2[2];
    bool active;
    bool source_ended;
} PenyuXaStream;

/* The output consumes the PCM during submit. Tick once per guest sound tick. */
bool penyu_xa_init(PenyuXaStream *stream, PenyuXaOutput output, void *context);
void penyu_xa_tick(PenyuXaStream *stream);

#ifdef __cplusplus
}
#endif
#endif
