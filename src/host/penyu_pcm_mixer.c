#include "penyu_host_memory.h"

#include <string.h>

enum { QUEUE_MASK = PENYU_XA_QUEUE_FRAMES - 1, INTERPOLATION_STEPS = 7 };

bool penyu_pcm_mixer_init(PenyuPcmMixer *mixer, PenyuPcmSubmit submit, void *context)
{
    if (!mixer || !submit)
        return false;
    memset(mixer, 0, sizeof(*mixer));
    mixer->submit = submit;
    mixer->output_context = context;
    mixer->master[0] = mixer->master[1] = 127;
    return true;
}

static void queue_xa(void *context, const int16_t *stereo, size_t frames, uint32_t rate)
{
    PenyuPcmMixer *mixer = context;
    if (rate != 37800u && rate != 18900u)
        return;

    mixer->source_step = rate == 37800u ? 6u : 3u;
    const size_t room = PENYU_XA_QUEUE_FRAMES - mixer->queued_frames;
    if (frames > room)
        frames = room;
    size_t position = (mixer->read_frame + mixer->queued_frames) & QUEUE_MASK;
    for (size_t frame = 0; frame < frames; ++frame) {
        mixer->queue[position][0] = stereo[frame * 2];
        mixer->queue[position][1] = stereo[frame * 2 + 1];
        position = (position + 1) & QUEUE_MASK;
    }
    mixer->queued_frames += frames;
}

static void reset_xa(void *context)
{
    PenyuPcmMixer *mixer = context;
    mixer->read_frame = 0;
    mixer->queued_frames = 0;
    mixer->source_phase = 0;
}

PenyuXaOutput penyu_pcm_mixer_xa_output(void)
{
    return (PenyuXaOutput){queue_xa, reset_xa};
}

static int64_t interpolate(int16_t first, int16_t next, unsigned phase, int32_t gain)
{
    const int32_t sample = first * INTERPOLATION_STEPS + (next - first) * (int32_t)phase;
    return (int64_t)sample * gain / (INTERPOLATION_STEPS * 127 * 127);
}

bool penyu_pcm_mixer_tick(PenyuPcmMixer *mixer)
{
    if (!mixer || !mixer->submit)
        return false;

    /* 44,100 / 59.94 = 735 + 245/333 PCM frames per guest tick. */
    mixer->frame_fraction += 245;
    const size_t frames = 735u + mixer->frame_fraction / 333;
    mixer->frame_fraction %= 333;
    int64_t voices[PENYU_MIX_MAX_FRAMES * 2] = {0};
    int16_t pcm[PENYU_MIX_MAX_FRAMES * 2];
    if (mixer->mix_voices)
        mixer->mix_voices(mixer->voice_context, voices, frames);

    const int32_t left = mixer->master[0] * mixer->serial[0];
    const int32_t right = mixer->master[1] * mixer->serial[1];
    for (size_t frame = 0; frame < frames; ++frame) {
        int64_t sample_left = voices[frame * 2] * mixer->master[0] / 127;
        int64_t sample_right = voices[frame * 2 + 1] * mixer->master[1] / 127;
        if (mixer->queued_frames > 1) {
            const int16_t *first = mixer->queue[mixer->read_frame];
            const size_t next_index = (mixer->read_frame + 1) & QUEUE_MASK;
            const int16_t *next = mixer->queue[next_index];
            sample_left += interpolate(first[0], next[0], mixer->source_phase, left);
            sample_right += interpolate(first[1], next[1], mixer->source_phase, right);
            mixer->source_phase += mixer->source_step;
            if (mixer->source_phase >= INTERPOLATION_STEPS) {
                mixer->source_phase -= INTERPOLATION_STEPS;
                mixer->read_frame = next_index;
                --mixer->queued_frames;
            }
        }
        pcm[frame * 2] = clamp_pcm16(sample_left);
        pcm[frame * 2 + 1] = clamp_pcm16(sample_right);
    }
    return mixer->submit(mixer->output_context, pcm, frames);
}

static PenyuPcmMixer *require_mixer(uint64_t context)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->pcm_mixer)
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
    return host->pcm_mixer;
}

void penyu_host_xa_mix_tick(uint64_t context)
{
    if (!penyu_pcm_mixer_tick(require_mixer(context)))
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
}

uint64_t penyu_host_sound_mix_control(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                      int32_t c, uint32_t d)
{
    (void)d;
    switch (operation) {
    /* The pinned dispatcher returns zero for these opcodes. */
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x11:
    case 0x1c:
    case 0x1d:
    case 0x1e:
    case 0x1f:
    case 0x25:
        return 0;
    case 0x0f: {
        PenyuPcmMixer *mixer = require_mixer(context);
        mixer->master[0] = signed_low_word(a);
        mixer->master[1] = signed_low_word(b);
        return 0;
    }
    case 0x12: {
        PenyuPcmMixer *mixer = require_mixer(context);
        mixer->serial[0] = signed_low_word(b);
        mixer->serial[1] = signed_low_word((uint32_t)c);
        return 0;
    }
    default:
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
    }
}
