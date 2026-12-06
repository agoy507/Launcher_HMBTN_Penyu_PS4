#ifndef PORT_BASE_PENYU_SOUND_ASSETS_H
#define PORT_BASE_PENYU_SOUND_ASSETS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PENYU_VAB_SLOT_COUNT = 16, PENYU_SEQ_SLOT_COUNT = 32 };
enum { PENYU_SEQ_CHANNELS = 16 };

typedef struct {
    uint8_t *data;
    size_t header_bytes;
    size_t sample_bytes;
    size_t transferred;
    uint64_t generation;
} PenyuVabBank;

typedef struct {
    uint8_t program;
    uint8_t volume;
    uint8_t expression;
    uint8_t pan;
    int16_t bend;
} PenyuSeqChannel;

typedef struct {
    bool open;
    bool playing;
    int16_t bank;
    uint16_t resolution;
    uint32_t tempo_us;
    uint32_t first_delta;
    size_t first_event;
    uint64_t generation;
    size_t event;
    size_t loop_event;
    int32_t repeats;
    int32_t delay;
    double tick_fraction;
    uint32_t current_tempo;
    int16_t left;
    int16_t right;
    uint8_t status;
    uint8_t loop_status;
    uint8_t loop_repeats;
    uint8_t parameter;
    PenyuSeqChannel channels[PENYU_SEQ_CHANNELS];
} PenyuSoundSequence;

typedef struct {
    size_t limit;
    size_t allocated;
    PenyuVabBank banks[PENYU_VAB_SLOT_COUNT];
    PenyuSoundSequence sequences[PENYU_SEQ_SLOT_COUNT];
} PenyuSoundAssets;

void penyu_sound_assets_init(PenyuSoundAssets *assets, size_t budget);
void penyu_sound_assets_destroy(PenyuSoundAssets *assets);

#ifdef __cplusplus
}
#endif
#endif
