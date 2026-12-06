#include "port_base/penyu_audio_ps4.h"
#include "port_base/penyu_pcm_mixer.h"

#include <SDL2/SDL.h>

enum { DEVICE_RATE = 48000, QUEUE_LIMIT = 4096 * 2 * sizeof(int16_t) };

bool penyu_ps4_audio_open(PenyuPs4Audio *audio)
{
    if (!audio || audio->device || SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
        return false;

    const SDL_AudioSpec requested = {
        .freq = DEVICE_RATE, .format = AUDIO_S16SYS, .channels = 2, .samples = 1024,
    };
    const SDL_AudioDeviceID device = SDL_OpenAudioDevice(NULL, 0, &requested, NULL, 0);
    if (!device) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return false;
    }

    SDL_AudioStream *conversion = SDL_NewAudioStream(AUDIO_S16SYS, 2, PENYU_MIX_RATE,
                                                      AUDIO_S16SYS, 2, DEVICE_RATE);
    if (!conversion) {
        SDL_CloseAudioDevice(device);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return false;
    }

    *audio = (PenyuPs4Audio){device, conversion, 100};
    SDL_PauseAudioDevice(device, 0);
    return true;
}

void penyu_ps4_audio_set_volume(PenyuPs4Audio *audio, int percent)
{
    if (!audio)
        return;
    if (percent < 0)
        percent = 0;
    else if (percent > 100)
        percent = 100;
    audio->volume_percent = percent;
}

void penyu_ps4_audio_close(PenyuPs4Audio *audio)
{
    if (!audio || !audio->device)
        return;

    SDL_CloseAudioDevice(audio->device);
    SDL_FreeAudioStream(audio->conversion);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    *audio = (PenyuPs4Audio){0};
}

bool penyu_ps4_audio_submit(void *context, const int16_t *stereo, size_t frames)
{
    PenyuPs4Audio *audio = context;
    if (!audio || !audio->device || !stereo || frames > PENYU_MIX_MAX_FRAMES)
        return false;

    const int bytes = (int)(frames * 2 * sizeof(*stereo));
    if (SDL_AudioStreamPut(audio->conversion, stereo, bytes) < 0)
        return false;

    int16_t converted[2048];
    int available;
    const int volume = audio->volume_percent < 0 ? 0
                     : (audio->volume_percent > 100 ? 100 : audio->volume_percent);
    while ((available = SDL_AudioStreamAvailable(audio->conversion)) > 0) {
        const int read = SDL_AudioStreamGet(audio->conversion, converted, sizeof converted);
        if (read <= 0)
            return false;
        if (volume == 0)
            continue;
        if (volume < 100) {
            const int samples = read / (int)sizeof(int16_t);
            for (int i = 0; i < samples; ++i)
                converted[i] = (int16_t)(((int32_t)converted[i] * volume) / 100);
        }
        const uint32_t queued = SDL_GetQueuedAudioSize(audio->device);
        /* Drop new audio when the bounded playback queue is already full. */
        if (queued <= QUEUE_LIMIT && (uint32_t)read <= QUEUE_LIMIT - queued &&
            SDL_QueueAudio(audio->device, converted, (uint32_t)read) < 0)
            return false;
    }
    return available == 0;
}
