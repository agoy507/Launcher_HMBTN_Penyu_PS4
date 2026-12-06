#include "penyu_host_memory.h"

void w2c_host_pad_read(uint64_t context, int32_t port, uint32_t offset)
{
    static const uint32_t buttons_by_wire_bit[16] = {
        PORT_BASE_BUTTON_TOUCH_PAD, 0, 0, PORT_BASE_BUTTON_OPTIONS,
        PORT_BASE_BUTTON_UP, PORT_BASE_BUTTON_RIGHT, PORT_BASE_BUTTON_DOWN, PORT_BASE_BUTTON_LEFT,
        PORT_BASE_BUTTON_L2, PORT_BASE_BUTTON_R2, PORT_BASE_BUTTON_L1, PORT_BASE_BUTTON_R1,
        PORT_BASE_BUTTON_TRIANGLE, PORT_BASE_BUTTON_CIRCLE, PORT_BASE_BUTTON_CROSS, PORT_BASE_BUTTON_SQUARE,
    };
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;

    if (port != 0) {
        *guest_span(guest_memory(host), offset, 1) = 0xff;
        return;
    }

    uint8_t *packet = guest_span(guest_memory(host), offset, 4);
    uint16_t buttons = UINT16_MAX;
    for (unsigned bit = 0; bit < 16; ++bit) {
        if ((host->input.held & buttons_by_wire_bit[bit]) != 0)
            buttons &= (uint16_t)~(1u << bit);
    }

    packet[0] = 0;
    packet[1] = 0x41;
    packet[2] = (uint8_t)buttons;
    packet[3] = (uint8_t)(buttons >> 8);
}

void w2c_host_gpu_dispenv(uint64_t context, uint32_t offset)
{
    PenyuHost *host = (PenyuHost *)(uintptr_t)context;
    const uint8_t *bytes = guest_span(guest_memory(host), offset, 18);
    const int16_t width = read_i16_le(bytes + 4);
    const int16_t height = read_i16_le(bytes + 6);

    host->display = (PenyuDisplayEnv){
        .x = read_i16_le(bytes),
        .y = read_i16_le(bytes + 2),
        .width = width != 0 ? width : 320,
        .height = height != 0 ? height : 240,
        .rgb24 = bytes[17],
    };
}
