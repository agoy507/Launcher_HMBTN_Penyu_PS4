#include "penyu_host_memory.h"

#include <math.h>
#include <string.h>

enum {
    VAG_BLOCK_BYTES = 16,
    VAG_SIZE_ENTRIES = 256,
    PITCH_UNIT = 4096,
    MAX_PITCH = 0x3fff,
    VAB_PROGRAMS = 128,
    VAB_TONES = 16,
    VAB_PROGRAM_TABLE = 0x20,
    VAB_PROGRAM_BYTES = 16,
    VAB_TONE_TABLE = 0x820,
    VAB_TONE_BYTES = 32,
    ENVELOPE_MAX = 0x7fff,
    PAN_CENTER = 64,
    GAIN_UNIT = 127,
    SEQ_MIX_FRAMES = 32,
    SEQ_EVENT_LIMIT = 4096,
};

enum {
    ENVELOPE_BYPASS,
    ENVELOPE_ATTACK,
    ENVELOPE_DECAY,
    ENVELOPE_SUSTAIN,
    ENVELOPE_RELEASE,
};

static int32_t floor_shift(int32_t value, unsigned shift)
{
    return value < 0 ? -1 - ((-1 - value) >> shift) : value >> shift;
}

static void decode_block(PenyuSpuVoice *voice, const uint8_t *block)
{
    static const int positive[] = {0, 60, 115, 98, 122};
    static const int negative[] = {0, 0, -52, -55, -60};
    unsigned filter = (block[0] >> 4) & 7u;
    if (filter > 4)
        filter = 4;
    const unsigned shift = (block[0] & 15u) > 12 ? 9u : block[0] & 15u;

    voice->flags = block[1];
    for (unsigned index = 0; index < PENYU_VAG_BLOCK_SAMPLES; ++index) {
        const unsigned nibble = (block[2 + index / 2] >> ((index & 1u) * 4)) & 15u;
        const int32_t value = nibble >= 8 ? (int32_t)nibble - 16 : (int32_t)nibble;
        const int32_t prediction = voice->previous * positive[filter] + voice->previous2 * negative[filter];
        const int16_t sample = clamp_pcm16(floor_shift(value * 4096, shift) + floor_shift(prediction + 32, 6));
        voice->decoded[index] = sample;
        voice->previous2 = voice->previous;
        voice->previous = sample;
    }
    voice->cursor = 0;
}

static bool next_sample(PenyuSpuVoice *voice, const uint8_t *samples, int16_t *value)
{
    if (voice->cursor == PENYU_VAG_BLOCK_SAMPLES) {
        if ((voice->flags & 1u) != 0) {
            if ((voice->flags & 2u) == 0)
                return false;
            voice->next_block = voice->loop_block;
        }
        if (voice->sample_bytes - voice->next_block < VAG_BLOCK_BYTES)
            return false;

        const uint8_t *block = samples + voice->next_block;
        if ((block[1] & 4u) != 0)
            voice->loop_block = voice->next_block;
        decode_block(voice, block);
        voice->next_block += VAG_BLOCK_BYTES;
    }

    *value = voice->decoded[voice->cursor++];
    return true;
}

static bool voice_bank_valid(const PenyuSpu *spu, const PenyuSpuVoice *voice)
{
    const PenyuVabBank *bank = &spu->assets->banks[voice->bank];
    return bank->data && bank->generation == voice->generation;
}

static void tick_envelope(PenyuSpuEnvelope *envelope)
{
    if (envelope->delay != 0) {
        --envelope->delay;
        return;
    }

    const unsigned adsr1 = envelope->attack_decay;
    const unsigned adsr2 = envelope->sustain_release;
    unsigned shift;
    int delta = -8;
    bool exponential;
    switch (envelope->stage) {
    case ENVELOPE_ATTACK:
        shift = (adsr1 >> 10) & 31u;
        delta = 7 - (int)((adsr1 >> 8) & 3u);
        exponential = (adsr1 & 0x8000u) != 0;
        break;
    case ENVELOPE_DECAY:
        shift = (adsr1 >> 4) & 15u;
        exponential = true;
        break;
    case ENVELOPE_SUSTAIN: {
        shift = (adsr2 >> 8) & 31u;
        const int step = (int)((adsr2 >> 6) & 3u);
        delta = (adsr2 & 0x4000u) ? step - 8 : 7 - step;
        exponential = (adsr2 & 0x8000u) != 0;
        break;
    }
    default:
        shift = adsr2 & 31u;
        exponential = (adsr2 & 0x20u) != 0;
        break;
    }

    unsigned period = shift > 11 ? 1u << (shift - 11) : 1u;
    if (shift < 11)
        delta *= 1 << (11 - shift);
    if (exponential && delta < 0)
        delta = delta * envelope->level / (ENVELOPE_MAX + 1);
    if (exponential && delta > 0 && envelope->level > 0x6000)
        period *= 4;
    const int level = envelope->level + delta;
    envelope->level = level < 0 ? 0 : (level > ENVELOPE_MAX ? ENVELOPE_MAX : level);
    envelope->delay = period - 1;

    const int sustain = ((int)(adsr1 & 15u) + 1) * 0x800;
    if ((envelope->stage == ENVELOPE_ATTACK && envelope->level == ENVELOPE_MAX) ||
        (envelope->stage == ENVELOPE_DECAY && envelope->level <= sustain)) {
        ++envelope->stage;
        envelope->delay = 0;
    }
}

static void advance_pitch(PenyuSpuVoice *voice, const uint8_t *samples)
{
    voice->phase += voice->pitch;
    while (voice->phase >= PITCH_UNIT) {
        voice->phase -= PITCH_UNIT;
        if (!voice->next_valid) {
            voice->active = false;
            return;
        }
        voice->current = voice->next;
        voice->next_valid = next_sample(voice, samples, &voice->next);
    }
}

static const PenyuSoundSequence *voice_sequence(const PenyuSpu *spu, const PenyuSpuVoice *voice)
{
    if (voice->sequence == 0)
        return NULL;
    const PenyuSoundSequence *sequence = &spu->assets->sequences[voice->sequence - 1];
    return sequence->open && sequence->generation == voice->sequence_generation ? sequence : NULL;
}

static void mix_voice(PenyuSpuVoice *voice, const uint8_t *samples, int64_t *stereo, size_t frames,
                      bool mono, const PenyuSoundSequence *sequence)
{
    const bool enveloped = voice->envelope.stage != ENVELOPE_BYPASS;
    const int default_left = sequence ? sequence->left : GAIN_UNIT;
    const int default_right = sequence ? sequence->right : GAIN_UNIT;
    const int override_left = voice->left < 0 ? default_left : voice->left;
    const int override_right = voice->left < 0 ? default_right : voice->right;
    const int left = mono ? override_left + override_right : override_left * 2;
    const int right = mono ? left : override_right * 2;
    double gain_left = left * voice->tone_gain / (2 * GAIN_UNIT);
    double gain_right = right * voice->tone_gain / (2 * GAIN_UNIT);
    int pan = voice->pan;
    if (sequence) {
        const PenyuSeqChannel *channel = &sequence->channels[voice->channel];
        const double gain = channel->volume * channel->expression / (double)(GAIN_UNIT * GAIN_UNIT);
        gain_left *= gain;
        gain_right *= gain;
        pan += channel->pan - PAN_CENTER;
        pan = pan < 0 ? 0 : (pan > GAIN_UNIT ? GAIN_UNIT : pan);
    }
    if (!mono && pan > PAN_CENTER)
        gain_left *= (GAIN_UNIT - pan) / (double)(GAIN_UNIT - PAN_CENTER);
    if (!mono && pan < PAN_CENTER)
        gain_right *= pan / (double)PAN_CENTER;

    for (size_t frame = 0; frame < frames && voice->active; ++frame) {
        if (enveloped) {
            tick_envelope(&voice->envelope);
            if (voice->envelope.stage == ENVELOPE_RELEASE && voice->envelope.level == 0) {
                voice->active = false;
                break;
            }
            /* Guest voices start with zero history and advance before interpolation. */
            advance_pitch(voice, samples);
            if (!voice->next_valid) {
                voice->active = false;
                break;
            }
            const int value = voice->current + floor_shift((voice->next - voice->current) * voice->phase, 12);
            const int32_t shaped = floor_shift(value * voice->envelope.level, 15);
            stereo[frame * 2] += (int64_t)(shaped * gain_left);
            stereo[frame * 2 + 1] += (int64_t)(shaped * gain_right);
        } else {
            const int following = voice->next_valid ? voice->next : voice->current;
            const int current = voice->current;
            const int value = (current * PITCH_UNIT + (following - current) * voice->phase) / PITCH_UNIT;
            stereo[frame * 2] += (int64_t)value * left / (2 * GAIN_UNIT);
            stereo[frame * 2 + 1] += (int64_t)value * right / (2 * GAIN_UNIT);
            advance_pitch(voice, samples);
        }
    }
}

static void mix_voice_block(PenyuSpu *spu, int64_t *stereo, size_t frames)
{
    for (unsigned slot = 0; slot < PENYU_SPU_VOICES; ++slot) {
        PenyuSpuVoice *voice = &spu->voices[slot];
        if (!voice->active)
            continue;
        const PenyuSoundSequence *sequence = voice_sequence(spu, voice);
        if (!voice_bank_valid(spu, voice) || (voice->sequence != 0 && !sequence)) {
            voice->active = false;
            continue;
        }

        const PenyuVabBank *bank = &spu->assets->banks[voice->bank];
        mix_voice(voice, bank->data + bank->header_bytes + voice->sample_offset, stereo, frames, spu->mono, sequence);
    }
}

static void mix_voices(void *context, int64_t *stereo, size_t frames);

bool penyu_spu_init(PenyuSpu *spu, PenyuSoundAssets *assets, PenyuPcmMixer *mixer)
{
    if (!spu || !assets || !mixer || !mixer->submit || mixer->mix_voices)
        return false;
    *spu = (PenyuSpu){ .assets = assets, .reserved = PENYU_SPU_VOICES };
    mixer->mix_voices = mix_voices;
    mixer->voice_context = spu;
    return true;
}

static bool prepare_voice(const PenyuSpu *spu, unsigned bank_id, unsigned sample_id,
                          uint16_t pitch, PenyuSpuVoice *voice)
{
    if (bank_id >= PENYU_VAB_SLOT_COUNT || sample_id >= VAG_SIZE_ENTRIES || pitch == 0 || pitch > MAX_PITCH)
        return false;

    const PenyuVabBank *bank = &spu->assets->banks[bank_id];
    if (!bank->data || bank->header_bytes < VAG_SIZE_ENTRIES * 2)
        return false;
    const uint8_t *sizes = bank->data + bank->header_bytes - VAG_SIZE_ENTRIES * 2;
    size_t offset = 0;
    for (unsigned index = 0; index < sample_id; ++index)
        offset += (size_t)read_u16_le(sizes + index * 2) * 8;

    if (offset >= bank->transferred)
        return false;
    size_t bytes = (size_t)read_u16_le(sizes + sample_id * 2) * 8;
    if (bytes > bank->transferred - offset)
        bytes = bank->transferred - offset;
    if (bytes < VAG_BLOCK_BYTES)
        return false;

    *voice = (PenyuSpuVoice){
        .active = true, .keyed = true, .bank = (uint8_t)bank_id, .pitch = pitch, .base_pitch = pitch,
        .pan = PAN_CENTER,
        .generation = bank->generation, .sample_offset = offset, .sample_bytes = bytes,
        .cursor = PENYU_VAG_BLOCK_SAMPLES,
    };
    return true;
}

int penyu_spu_key_on(PenyuSpu *spu, unsigned bank_id, unsigned sample_id, uint16_t pitch,
                     uint8_t left, uint8_t right)
{
    if (!spu || !spu->assets || left > GAIN_UNIT || right > GAIN_UNIT)
        return -1;

    unsigned slot = 0;
    while (slot < spu->reserved && spu->voices[slot].active && voice_bank_valid(spu, &spu->voices[slot]))
        ++slot;
    if (slot == spu->reserved)
        return -1;

    PenyuSpuVoice voice;
    if (!prepare_voice(spu, bank_id, sample_id, pitch, &voice))
        return -1;
    const PenyuVabBank *bank = &spu->assets->banks[bank_id];
    const uint8_t *samples = bank->data + bank->header_bytes + voice.sample_offset;
    if (!next_sample(&voice, samples, &voice.current))
        return -1;
    voice.next_valid = next_sample(&voice, samples, &voice.next);
    voice.left = left;
    voice.right = right;
    spu->voices[slot] = voice;
    return (int)slot;
}

static const uint8_t *find_tone(const PenyuVabBank *bank, unsigned program, unsigned tone)
{
    if (!bank->data || program >= VAB_PROGRAMS || tone >= VAB_TONES)
        return NULL;
    const uint8_t *programs = bank->data + VAB_PROGRAM_TABLE;
    if (programs[program * VAB_PROGRAM_BYTES] == 0)
        return NULL;

    /* Only programs containing tones occupy a block in the tone table. */
    unsigned rank = 0;
    for (unsigned index = 0; index < program; ++index)
        rank += programs[index * VAB_PROGRAM_BYTES] != 0;
    if (rank >= read_u16_le(bank->data + 0x12))
        return NULL;
    return bank->data + VAB_TONE_TABLE + (rank * VAB_TONES + tone) * VAB_TONE_BYTES;
}

static uint16_t tone_pitch(int note, int fine, const uint8_t *tone)
{
    const double semitones = (note - tone[4]) + (fine - tone[5]) / 128.0;
    const double pitch = PITCH_UNIT * pow(2.0, semitones / 12.0);
    return pitch < 1 ? 1 : (pitch > MAX_PITCH ? MAX_PITCH : (uint16_t)pitch);
}

static uint32_t key_on_tone(PenyuSpu *spu, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    const unsigned slot = (uint16_t)a;
    const unsigned bank_id = a >> 16;
    if (slot >= PENYU_SPU_VOICES || bank_id >= PENYU_VAB_SLOT_COUNT)
        return UINT32_MAX;
    const unsigned program_id = (uint16_t)b;
    const PenyuVabBank *bank = &spu->assets->banks[bank_id];
    const uint8_t *tone = find_tone(bank, program_id, b >> 16);
    if (!tone)
        return UINT32_MAX;

    const unsigned sample = read_u16_le(tone + 0x16);
    const uint16_t pitch = tone_pitch(signed_low_word(c), signed_low_word(c >> 16), tone);
    PenyuSpuVoice voice;
    if (sample == 0 || !prepare_voice(spu, bank_id, sample, pitch, &voice))
        return UINT32_MAX;

    const uint8_t *program = bank->data + VAB_PROGRAM_TABLE + program_id * VAB_PROGRAM_BYTES;
    const int pan = tone[3] + program[4] - PAN_CENTER;
    voice.pan = pan < 0 ? 0 : (pan > GAIN_UNIT ? GAIN_UNIT : (uint8_t)pan);
    voice.tone_gain = (tone[2] / (double)GAIN_UNIT) * (program[1] / (double)GAIN_UNIT) *
                      (bank->data[0x18] / (double)GAIN_UNIT);
    voice.left = (uint16_t)d;
    voice.right = d >> 16;
    voice.next_valid = true;
    voice.envelope = (PenyuSpuEnvelope){
        .attack_decay = read_u16_le(tone + 0x10),
        .sustain_release = read_u16_le(tone + 0x12),
        .stage = ENVELOPE_ATTACK,
    };
    spu->voices[slot] = voice;
    return slot;
}

static void release_voice(PenyuSpuVoice *voice)
{
    voice->keyed = false;
    if (!voice->active)
        return;
    if (voice->envelope.stage == ENVELOPE_BYPASS) {
        voice->active = false;
        return;
    }
    voice->envelope.stage = ENVELOPE_RELEASE;
    voice->envelope.delay = 0;
}

static void release_sequence(PenyuSpu *spu, unsigned slot, int channel, int note, bool hard_off)
{
    const PenyuSoundSequence *sequence = &spu->assets->sequences[slot];
    for (unsigned index = 0; index < PENYU_SPU_VOICES; ++index) {
        PenyuSpuVoice *voice = &spu->voices[index];
        if (voice->sequence == slot + 1 && voice->sequence_generation == sequence->generation &&
            (channel < 0 || channel == voice->channel) && (note < 0 || note == voice->note)) {
            if (hard_off)
                voice->active = false;
            release_voice(voice);
        }
    }
}

static void seek_sequence_start(PenyuSoundSequence *sequence)
{
    sequence->event = sequence->first_event;
    sequence->delay = (int32_t)sequence->first_delta;
    sequence->tick_fraction = 0;
    sequence->current_tempo = sequence->tempo_us;
    sequence->status = sequence->loop_status = sequence->loop_repeats = sequence->parameter = 0;
    sequence->loop_event = 0;
    for (unsigned channel = 0; channel < PENYU_SEQ_CHANNELS; ++channel)
        sequence->channels[channel] = (PenyuSeqChannel){
            .program = (uint8_t)channel, .volume = GAIN_UNIT, .expression = GAIN_UNIT, .pan = PAN_CENTER,
        };
}

static void apply_pitch_bend(PenyuSpuVoice *voice, int bend)
{
    const double pitch = voice->base_pitch * pow(2.0, bend / (8192.0 * 6.0));
    voice->pitch = pitch < 1 ? 1 : (pitch > MAX_PITCH ? MAX_PITCH : (uint16_t)pitch);
}

static void play_sequence_note(PenyuSpu *spu, unsigned slot, unsigned channel, uint8_t note, uint8_t velocity)
{
    release_sequence(spu, slot, (int)channel, note, false);
    PenyuSoundSequence *sequence = &spu->assets->sequences[slot];
    if (velocity == 0 || sequence->bank < 0 || sequence->bank >= PENYU_VAB_SLOT_COUNT)
        return;
    const PenyuVabBank *bank = &spu->assets->banks[(unsigned)sequence->bank];
    const PenyuSeqChannel *settings = &sequence->channels[channel];
    const unsigned program = settings->program;
    if (!bank->data || program >= VAB_PROGRAMS)
        return;

    const unsigned count = bank->data[VAB_PROGRAM_TABLE + program * VAB_PROGRAM_BYTES];
    for (unsigned index = 0; index < count && index < VAB_TONES; ++index) {
        const uint8_t *tone = find_tone(bank, program, index);
        if (!tone || note < tone[6] || note > tone[7])
            continue;
        unsigned voice_index = 0;
        while (voice_index < spu->reserved && spu->voices[voice_index].active &&
               voice_bank_valid(spu, &spu->voices[voice_index]))
            ++voice_index;
        if (voice_index == spu->reserved)
            return;
        const uint32_t voice_id = ((uint32_t)sequence->bank << 16) | voice_index;
        const uint32_t tone_id = (index << 16) | program;
        if (key_on_tone(spu, voice_id, tone_id, note, 0) == UINT32_MAX)
            continue;
        PenyuSpuVoice *voice = &spu->voices[voice_index];
        voice->sequence = (uint8_t)(slot + 1);
        voice->sequence_generation = sequence->generation;
        voice->channel = (uint8_t)channel;
        voice->note = note;
        voice->left = voice->right = -1;
        voice->tone_gain *= velocity / (double)GAIN_UNIT;
        if (settings->bend)
            apply_pitch_bend(voice, settings->bend);
    }
}

static bool next_seq_byte(PenyuGuestMemory memory, PenyuSoundSequence *sequence, uint8_t *byte)
{
    if (!memory.data || sequence->event >= memory.size)
        return false;
    *byte = memory.data[sequence->event++];
    return true;
}

static bool next_seq_delay(PenyuGuestMemory memory, PenyuSoundSequence *sequence, int32_t *delay)
{
    uint8_t byte;
    *delay = 0;
    for (unsigned index = 0; index < 4; ++index) {
        if (!next_seq_byte(memory, sequence, &byte))
            return false;
        *delay = (*delay << 7) | (byte & 0x7f);
        if (!(byte & 0x80))
            return true;
    }
    return false;
}

static void sequence_controller(PenyuSpu *spu, unsigned slot, unsigned channel, uint8_t control, uint8_t value)
{
    PenyuSoundSequence *sequence = &spu->assets->sequences[slot];
    PenyuSeqChannel *settings = &sequence->channels[channel];
    switch (control) {
    case 7:
        settings->volume = value;
        break;
    case 10:
        settings->pan = value;
        break;
    case 11:
        settings->expression = value;
        break;
    case 99:
        sequence->parameter = value;
        if (value == 20) {
            sequence->loop_event = sequence->event;
            sequence->loop_status = sequence->status;
            sequence->loop_repeats = 0;
        } else if (value == 30 && sequence->loop_event && sequence->loop_repeats != 1) {
            if (sequence->loop_repeats > 1 && sequence->loop_repeats < 127)
                --sequence->loop_repeats;
            sequence->event = sequence->loop_event;
            sequence->status = sequence->loop_status;
        }
        break;
    case 6:
        if (sequence->parameter == 20)
            sequence->loop_repeats = value;
        break;
    case 120:
    case 123:
        release_sequence(spu, slot, (int)channel, -1, control == 120);
        break;
    }
}

enum { SEQ_STOP, SEQ_EVENT, SEQ_RESTART };

static int process_seq_event(PenyuSpu *spu, unsigned slot, PenyuGuestMemory memory)
{
    PenyuSoundSequence *sequence = &spu->assets->sequences[slot];
    uint8_t a, b = 0;
    if (!next_seq_byte(memory, sequence, &a))
        return SEQ_STOP;
    if (a & 0x80) {
        sequence->status = a;
        if (!next_seq_byte(memory, sequence, &a))
            return SEQ_STOP;
    }
    if (sequence->status == 0xff) {
        if (a == 0x2f)
            return SEQ_RESTART;
        uint8_t high, mid, low;
        if (a != 0x51 || !next_seq_byte(memory, sequence, &high) ||
            !next_seq_byte(memory, sequence, &mid) || !next_seq_byte(memory, sequence, &low))
            return SEQ_STOP;
        const uint32_t tempo = (uint32_t)high << 16 | (uint32_t)mid << 8 | low;
        sequence->current_tempo = tempo ? tempo : sequence->tempo_us;
        return SEQ_EVENT;
    }

    const uint8_t kind = sequence->status & 0xf0u;
    const unsigned channel = sequence->status & 0x0fu;
    if (kind < 0x80 || kind >= 0xf0 || (a & 0x80))
        return SEQ_STOP;
    if (kind != 0xc0 && kind != 0xd0 &&
        (!next_seq_byte(memory, sequence, &b) || (b & 0x80)))
        return SEQ_STOP;
    switch (kind) {
    case 0x80:
        release_sequence(spu, slot, (int)channel, a, false);
        break;
    case 0x90:
        play_sequence_note(spu, slot, channel, a, b);
        break;
    case 0xb0:
        sequence_controller(spu, slot, channel, a, b);
        break;
    case 0xc0:
        sequence->channels[channel].program = a;
        break;
    case 0xe0: {
        const int bend = (a | (b << 7)) - 0x2000;
        sequence->channels[channel].bend = (int16_t)bend;
        for (unsigned index = 0; index < PENYU_SPU_VOICES; ++index) {
            PenyuSpuVoice *voice = &spu->voices[index];
            if (voice->active && voice->sequence == slot + 1 && voice->channel == channel &&
                voice->sequence_generation == sequence->generation)
                apply_pitch_bend(voice, bend);
        }
        break;
    }
    }
    return SEQ_EVENT;
}

static void advance_sequence(PenyuSpu *spu, unsigned slot, PenyuGuestMemory memory, size_t frames)
{
    PenyuSoundSequence *sequence = &spu->assets->sequences[slot];
    sequence->tick_fraction += (double)sequence->resolution * frames * 1000000.0 /
                               ((double)sequence->current_tempo * PENYU_MIX_RATE);
    const int32_t ticks = (int32_t)sequence->tick_fraction;
    sequence->tick_fraction -= ticks;
    sequence->delay -= ticks;
    for (unsigned count = 0; count < SEQ_EVENT_LIMIT; ++count) {
        if (sequence->delay > 0)
            return;
        const int event = process_seq_event(spu, slot, memory);
        if (event == SEQ_RESTART && sequence->repeats != 1) {
            if (sequence->repeats > 1)
                --sequence->repeats;
            release_sequence(spu, slot, -1, -1, true);
            seek_sequence_start(sequence);
        } else if (event == SEQ_EVENT) {
            int32_t delay;
            if (!next_seq_delay(memory, sequence, &delay))
                break;
            sequence->delay += delay;
        } else {
            break;
        }
    }
    sequence->playing = false;
    release_sequence(spu, slot, -1, -1, false);
}

static void mix_voices(void *context, int64_t *stereo, size_t frames)
{
    PenyuSpu *spu = context;
    if (!spu->sequence_context) {
        mix_voice_block(spu, stereo, frames);
        return;
    }

    PenyuHost *host = (PenyuHost *)(uintptr_t)spu->sequence_context;
    const PenyuGuestMemory memory = guest_memory(host);
    for (size_t done = 0; done < frames;) {
        size_t block = frames - done;
        if (block > SEQ_MIX_FRAMES)
            block = SEQ_MIX_FRAMES;
        bool playing = false;
        for (unsigned slot = 0; slot < PENYU_SEQ_SLOT_COUNT; ++slot) {
            if (spu->assets->sequences[slot].playing) {
                advance_sequence(spu, slot, memory, block);
                playing = true;
            }
        }
        if (!playing) {
            spu->sequence_context = 0;
            block = frames - done;
        }
        mix_voice_block(spu, stereo + done * 2, block);
        done += block;
    }
}

uint64_t penyu_host_seq_control(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                int32_t c, uint32_t d)
{
    (void)d;
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->spu || !host->sound_assets)
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
    if (a >= PENYU_SEQ_SLOT_COUNT)
        return 0;
    PenyuSpu *spu = host->spu;
    PenyuSoundSequence *sequence = &host->sound_assets->sequences[a];
    switch (operation) {
    case 0x0a:
        if (sequence->open) {
            release_sequence(spu, a, -1, -1, true);
            seek_sequence_start(sequence);
            sequence->repeats = c;
            sequence->playing = true;
            spu->sequence_context = context;
        }
        return 0;
    case 0x0b:
        if (sequence->open) {
            sequence->playing = false;
            release_sequence(spu, a, -1, -1, false);
        }
        return 0;
    case 0x0e:
        sequence->left = signed_low_word(b);
        sequence->right = signed_low_word((uint32_t)c);
        return 0;
    default:
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
    }
}

static uint8_t key_status(const PenyuSpu *spu, const PenyuSpuVoice *voice)
{
    if (voice->sequence != 0 && !voice_sequence(spu, voice))
        return 0;
    if (voice->active && voice_bank_valid(spu, voice))
        return voice->keyed ? 1 : 2;
    return voice->keyed ? 3 : 0;
}

uint64_t penyu_host_spu_control(uint64_t context, uint32_t operation, uint32_t a, uint32_t b,
                                int32_t c, uint32_t d)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->spu)
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);

    PenyuSpu *spu = host->spu;
    switch (operation) {
    case 0:
        memset(spu->voices, 0, sizeof(spu->voices));
        return 0;
    case 0x13:
        spu->mono = true;
        return 0;
    case 0x14:
        spu->mono = false;
        return 0;
    case 0x15:
        if (a < 1 || a > PENYU_SPU_VOICES)
            return UINT32_MAX;
        spu->reserved = a;
        return a;
    case 0x17:
    case 0x19:
        if (a < PENYU_SPU_VOICES)
            release_voice(&spu->voices[a]);
        return 0;
    case 0x18:
        return key_on_tone(spu, a, b, (uint32_t)c, d);
    case 0x1a:
        if (a < PENYU_SPU_VOICES) {
            spu->voices[a].left = signed_low_word(b);
            spu->voices[a].right = signed_low_word((uint32_t)c);
        }
        return 0;
    case 0x1b:
        for (unsigned slot = 0; slot < PENYU_SPU_VOICES; ++slot)
            release_voice(&spu->voices[slot]);
        return 0;
    case 0x23: {
        uint8_t *statuses = guest_span(guest_memory(host), a, PENYU_SPU_VOICES);
        for (unsigned slot = 0; slot < PENYU_SPU_VOICES; ++slot)
            statuses[slot] = key_status(spu, &spu->voices[slot]);
        return 0;
    }
    case 0x24:
        for (unsigned slot = 0; slot < PENYU_SPU_VOICES; ++slot) {
            if (a & (UINT32_C(1) << slot))
                return key_status(spu, &spu->voices[slot]);
        }
        return 0;
    default:
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
    }
}
