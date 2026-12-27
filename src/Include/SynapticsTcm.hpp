#pragma once

#include "Types.hpp"

// Touch controller of the M52: Synaptics S3908 on i2c@a94000, address 0x4B, speaking TouchComm v1. It takes the place of
// the S23's SPI controller behind the Touchscreen interface (Touchscreen.hpp), so the window and the control socket reach
// it the same way. Protocol: the vendor's synaptics_ts.ko and drivers/input/sec_input/synaptics (Mesa-Labs mirror).
namespace SynapticsTcm
{
    static constexpr Types::U8 ADDRESS = 0x4B;

    // sec,irq_gpio = <&tlmm 81 0>, IRQF_TRIGGER_LOW | IRQF_ONESHOT. The kernel's yupik_pdc_map wakes GPIO 81 on PDC pin 119,
    // and pinctrl then takes the interrupt from the PDC instead of the TLMM: both inputs follow the line.
    static constexpr Types::U32 IRQ_GPIO = 81;
    static constexpr Types::U32 IRQ_PDC_PIN = 119;

    static constexpr Types::U32 PAYLOAD_BYTES = 4096;
    static constexpr Types::U32 COMMAND_BYTES = 1024;
    static constexpr Types::U32 SPONGE_BYTES = 4096;
    static constexpr Types::U32 EVENT_BYTES = 16;
    static constexpr Types::U32 EVENT_CAPACITY = 64;

    struct State
    {
        Types::U32 magic;
        // Message being read by the host: header not sent yet, or `offset` payload bytes already sent.
        Types::U32 active;
        Types::U32 headerSent;
        Types::U32 code;
        Types::U32 length;
        Types::U32 offset;
        // Command response waiting for its turn (code 0: none).
        Types::U32 responseCode;
        Types::U32 responseLength;
        Types::U32 commandLength;
        Types::U32 commandExpected;
        Types::U32 eventHead;
        Types::U32 eventCount;
        Types::U32 pressed;
        Types::U16 dynamicConfig[256];
        Types::U8 message[PAYLOAD_BYTES];
        Types::U8 response[PAYLOAD_BYTES];
        Types::U8 command[COMMAND_BYTES];
        Types::U8 sponge[SPONGE_BYTES];
        Types::U8 events[EVENT_CAPACITY][EVENT_BYTES];
    };

    void Write(const Types::U8* bytes, Types::U32 length);
    void Read(Types::U8* bytes, Types::U32 length);
}
