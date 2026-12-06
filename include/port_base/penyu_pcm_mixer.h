#ifndef PORT_BASE_PENYU_PCM_MIXER_H
#define PORT_BASE_PENYU_PCM_MIXER_H

#include "port_base/penyu_xa.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { PENYU_MIX_RATE = 44100, PENYU_MIX_MAX_FRAMES = 736, PENYU_XA_QUEUE_FRAMES = 65536 };

/* The output consumes or copies PCM before returning. */
typedef bool (*PenyuPcmSubmit)(void *context, const int16_t *stereo, size_t frames);

typedef struct {
    PenyuPcmSubmit submit;
    void *output_context;
    void (*mix_voices)(void *context, int64_t *stereo, size_t frames);
    void *voice_context;
    size_t read_frame;
    size_t queued_frames;
    uint32_t source_step;
    uint32_t source_phase;
    uint32_t frame_fraction;
    int16_t master[2];
    int16_t serial[2];
    int16_t queue[PENYU_XA_QUEUE_FRAMES][2];
} PenyuPcmMixer;

bool penyu_pcm_mixer_init(PenyuPcmMixer *mixer, PenyuPcmSubmit submit, void *context);
PenyuXaOutput penyu_pcm_mixer_xa_output(void);
bool penyu_pcm_mixer_tick(PenyuPcmMixer *mixer);

#ifdef __cplusplus
}
#endif
#endif
