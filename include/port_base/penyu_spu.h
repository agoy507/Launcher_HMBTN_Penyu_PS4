#ifndef PORT_BASE_PENYU_SPU_H
#define PORT_BASE_PENYU_SPU_H

#include "port_base/penyu_pcm_mixer.h"
#include "port_base/penyu_sound_assets.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { PENYU_SPU_VOICES = 24, PENYU_VAG_BLOCK_SAMPLES = 28 };

typedef struct {
    uint16_t attack_decay;
    uint16_t sustain_release;
    uint8_t stage;
    uint32_t delay;
    int32_t level;
} PenyuSpuEnvelope;

typedef struct {
    bool active;
    bool keyed;
    bool next_valid;
    uint8_t bank;
    uint8_t flags;
    uint8_t cursor;
    uint8_t pan;
    uint16_t pitch;
    uint16_t base_pitch;
    uint16_t phase;
    uint64_t generation;
    uint64_t sequence_generation;
    uint8_t sequence;
    uint8_t channel;
    uint8_t note;
    size_t sample_offset;
    size_t sample_bytes;
    size_t next_block;
    size_t loop_block;
    int32_t left;
    int32_t right;
    double tone_gain;
    PenyuSpuEnvelope envelope;
    int32_t previous;
    int32_t previous2;
    int16_t current;
    int16_t next;
    int16_t decoded[PENYU_VAG_BLOCK_SAMPLES];
} PenyuSpuVoice;

typedef struct {
    PenyuSoundAssets *assets;
    uint32_t reserved;
    bool mono;
    uint64_t sequence_context;
    PenyuSpuVoice voices[PENYU_SPU_VOICES];
} PenyuSpu;

/* Keep the initialized SPU and bank store alive while the mixer uses them. */
bool penyu_spu_init(PenyuSpu *spu, PenyuSoundAssets *assets, PenyuPcmMixer *mixer);
int penyu_spu_key_on(PenyuSpu *spu, unsigned bank, unsigned sample, uint16_t pitch,
                     uint8_t left, uint8_t right);

#ifdef __cplusplus
}
#endif
#endif
