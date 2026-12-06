#include "penyu_host_memory.h"

enum {
    XA_GROUPS = 18,
    XA_GROUP_BYTES = 128,
    XA_UNITS = 8,
    XA_UNIT_SAMPLES = 28,
    XA_CLOCK_NUMERATOR = 7500,
    XA_CLOCK_DENOMINATOR = 2997,
};

bool penyu_xa_init(PenyuXaStream *stream, PenyuXaOutput output, void *context)
{
    if (!stream || !output.submit || !output.reset)
        return false;
    *stream = (PenyuXaStream){ .output = output, .output_context = context };
    return true;
}

static int32_t floor_shift(int32_t value, unsigned shift)
{
    return value < 0 ? -1 - ((-1 - value) >> shift) : value >> shift;
}

static int16_t decode_sample(PenyuXaStream *stream, unsigned channel, unsigned nibble,
                             unsigned filter, unsigned shift)
{
    static const int32_t positive[] = {0, 60, 115, 98};
    static const int32_t negative[] = {0, 0, -52, -55};
    const int32_t signed_nibble = nibble >= 8u ? (int32_t)nibble - 16 : (int32_t)nibble;
    const int32_t prediction = stream->previous[channel] * positive[filter] +
                               stream->previous2[channel] * negative[filter];
    int32_t sample = floor_shift(signed_nibble * 4096, shift) + floor_shift(prediction + 32, 6);
    if (sample < INT16_MIN)
        sample = INT16_MIN;
    if (sample > INT16_MAX)
        sample = INT16_MAX;
    stream->previous2[channel] = stream->previous[channel];
    stream->previous[channel] = sample;
    return (int16_t)sample;
}

static void decode_sector(PenyuXaStream *stream, const uint8_t *groups, uint8_t coding)
{
    const unsigned channels = (coding & 1u) != 0 ? 2u : 1u;
    const size_t frames_per_group = XA_UNITS * XA_UNIT_SAMPLES / channels;
    int16_t stereo[XA_GROUPS * XA_UNITS * XA_UNIT_SAMPLES * 2];
    for (unsigned group = 0; group < XA_GROUPS; ++group) {
        const uint8_t *block = groups + group * XA_GROUP_BYTES;
        for (unsigned unit = 0; unit < XA_UNITS; ++unit) {
            const unsigned channel = unit % channels;
            const unsigned header = block[4 + unit];
            const unsigned filter = (header >> 4) & 3u;
            const unsigned shift = (header & 15u) > 12u ? 9u : header & 15u;
            const size_t base_frame = group * frames_per_group + (unit / channels) * XA_UNIT_SAMPLES;
            for (unsigned sample = 0; sample < XA_UNIT_SAMPLES; ++sample) {
                const unsigned packed = block[16 + sample * 4 + unit / 2];
                const unsigned nibble = (packed >> ((unit & 1u) * 4)) & 15u;
                const int16_t pcm = decode_sample(stream, channel, nibble, filter, shift);
                const size_t destination = (base_frame + sample) * 2;
                stereo[destination + channel] = pcm;
                if (channels == 1u)
                    stereo[destination + 1] = pcm;
            }
        }
    }
    stream->output.submit(stream->output_context, stereo, XA_GROUPS * frames_per_group,
                          (coding & 4u) != 0 ? 18900u : 37800u);
}

void penyu_xa_tick(PenyuXaStream *stream)
{
    if (!stream || !stream->active)
        return;

    /* The double-speed drive advances 150 sectors/second at 59.94 guest sound ticks/second. */
    stream->sector_fraction += XA_CLOCK_NUMERATOR;
    const uint32_t advance = stream->sector_fraction / XA_CLOCK_DENOMINATOR;
    stream->sector_fraction %= XA_CLOCK_DENOMINATOR;
    stream->lba = stream->lba > INT32_MAX - advance ? INT32_MAX : stream->lba + advance;

    uint8_t raw[PENYU_DISC_RAW_BYTES];
    while (!stream->source_ended && stream->next_sector <= stream->lba) {
        if (!penyu_disc_read(stream->disc, stream->next_sector++, 1, true, raw, sizeof raw)) {
            stream->source_ended = true;
            break;
        }
        if (raw[3] != 2 || (raw[6] & 4u) == 0 ||
            raw[4] != stream->file || (raw[5] & 31u) != stream->channel)
            continue;

        if ((raw[7] & 0x30u) == 0)
            decode_sector(stream, raw + 12, raw[7]);
        if ((raw[6] & 0x80u) != 0)
            stream->source_ended = true;
    }
}

void penyu_host_xa_tick(uint64_t context)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (host)
        penyu_xa_tick(host->xa);
}

void penyu_host_cd_xa_play(uint64_t context, uint32_t lba, uint32_t file, uint32_t channel)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->xa || !host->xa->output.reset || !host->xa->output.submit ||
        !host->disc || (!host->disc->image && !host->disc->asset_count) || lba > INT32_MAX)
        wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);

    PenyuXaStream *stream = host->xa;
    *stream = (PenyuXaStream){
        .output = stream->output,
        .output_context = stream->output_context,
        .disc = host->disc,
        .file = file,
        .channel = channel,
        .lba = lba,
        .next_sector = lba,
        .active = true,
    };
    stream->output.reset(stream->output_context);
}

int32_t penyu_host_cd_xa_pos(uint64_t context)
{
    const PenyuHost *host = (const PenyuHost *)(uintptr_t)context;
    return host && host->xa && host->xa->active ? (int32_t)host->xa->lba : -1;
}

void penyu_host_cd_xa_stop(uint64_t context)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    if (!host || !host->xa || !host->xa->active)
        return;

    host->xa->active = false;
    host->xa->output.reset(host->xa->output_context);
}
