#ifndef PORT_BASE_PENYU_AUDIO_PS4_H
#define PORT_BASE_PENYU_AUDIO_PS4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t device;
    struct _SDL_AudioStream *conversion;
    int volume_percent;
} PenyuPs4Audio;

/* Initialize the handle to zero. Serialize open, submit, and close on its owner thread. */
bool penyu_ps4_audio_open(PenyuPs4Audio *audio);
void penyu_ps4_audio_close(PenyuPs4Audio *audio);
void penyu_ps4_audio_set_volume(PenyuPs4Audio *audio, int percent);
bool penyu_ps4_audio_submit(void *context, const int16_t *stereo, size_t frames);

#ifdef __cplusplus
}
#endif
#endif
