#pragma once

#include "Types.hpp"

// The M52's LPASS audio blocks that the application processor drives itself: the bolero codec macros (TX, RX, WSA, VA) and
// their clock controls, the LPI pin controller, the two SoundWire masters with the WCD938x codec on them, and the SLIMbus NGD
// whose first message makes the kernel create the Bluetooth slave. The sound card does not register without any of them.
// Addresses and interrupts: live.dtb of the M526BXXS7CYD2. Register layout: swr_ctrl_dlkm.ko, slimbus-ngd.ko, wcd938x_dlkm.ko.
namespace LpassAudio
{
    static constexpr Types::U64 MACRO_BASE = 0x03200000ull;
    static constexpr Types::U64 MACRO_SIZE = 0x60000ull;
    static constexpr Types::U64 CLOCK_BASE = 0x032A9000ull;
    static constexpr Types::U64 VA_MACRO_BASE = 0x03370000ull;
    static constexpr Types::U64 VA_CLOCK_BASE = 0x033A0000ull;
    static constexpr Types::U64 PINS_BASE = 0x033C0000ull;
    static constexpr Types::U64 PINS_SIZE = 0x10000ull;
    static constexpr Types::U64 PIN_SLEW_BASE = 0x0355A000ull;
    static constexpr Types::U64 PAGE_SIZE = 0x1000ull;
    static constexpr Types::U64 SLIMBUS_BASE = 0x03AC0000ull;
    static constexpr Types::U64 SLIMBUS_SIZE = 0x2C000ull;

    static constexpr Types::U32 RX_MASTER_SPI = 155u;
    static constexpr Types::U32 TX_MASTER_SPI = 496u;
    static constexpr Types::U32 SLIMBUS_SPI = 163u;

    // SoundWire masters: the RX one at 0x3210000 and the TX one at 0x3230000, each with one half of the WCD938x as device 1.
    static constexpr Types::U32 MASTER_COUNT = 2u;
    static constexpr Types::U64 MASTER_SIZE = 0x2000ull;
    static constexpr Types::U64 MASTER_HW_VERSION = 0x000ull;
    static constexpr Types::U64 MASTER_STATUS = 0x014ull;
    static constexpr Types::U64 MASTER_PARAMS = 0x100ull;
    static constexpr Types::U64 MASTER_IRQ_STATUS = 0x200ull;
    static constexpr Types::U64 MASTER_IRQ_MASK = 0x204ull;
    static constexpr Types::U64 MASTER_IRQ_CLEAR = 0x208ull;
    static constexpr Types::U64 MASTER_IRQ_CPU_ENABLE = 0x210ull;
    static constexpr Types::U64 MASTER_WRITE_COMMAND = 0x300ull;
    static constexpr Types::U64 MASTER_READ_COMMAND = 0x304ull;
    static constexpr Types::U64 MASTER_FIFO_COMMAND = 0x308ull;
    static constexpr Types::U64 MASTER_FIFO_STATUS = 0x30Cull;
    static constexpr Types::U64 MASTER_READ_OUTPUT = 0x318ull;
    static constexpr Types::U64 MASTER_ENUMERATION = 0x530ull;
    static constexpr Types::U64 MASTER_BUS_CONTROL = 0x1044ull;
    static constexpr Types::U64 MASTER_CONFIG = 0x1048ull;
    static constexpr Types::U64 MASTER_SLAVE_STATUS = 0x1090ull;
    static constexpr Types::U32 MASTER_CLOCK_START = 1u << 1;
    static constexpr Types::U32 MASTER_CLOCK_PAUSE = 1u << 1;
    // SCP_CONTROL of every slave: its ClockStopNow bit, broadcast, stops the bus clock (swrm_runtime_suspend).
    static constexpr Types::U32 SLAVE_CONTROL = 0x44u;
    static constexpr Types::U32 SLAVE_CLOCK_STOP = 1u << 1;
    // swrm_probe falls back to this version when the node has no qcom,swr-master-version, and warns if the hardware differs.
    static constexpr Types::U32 MASTER_VERSION = 0x01060000u;
    static constexpr Types::U32 MASTER_LINK_UP = 1u;
    static constexpr Types::U32 MASTER_FIFO_DEPTH = 8u;
    static constexpr Types::U32 MASTER_BROADCAST = 0xFu;
    static constexpr Types::U32 MASTER_IRQ_BROADCAST_DONE = 1u << 10;
    static constexpr Types::U32 CODEC_DEVICE = 1u;
    static constexpr Types::U32 CODEC_REGISTERS = 0x4000u;

    // SLIMbus: the version register sends the driver to the NGD at 0x1000 (cell-index 1).
    static constexpr Types::U32 SLIMBUS_VERSION = 0x01050000u;
    static constexpr Types::U64 NGD_BASE = 0x1000ull;
    static constexpr Types::U64 NGD_CONFIG = NGD_BASE + 0x00ull;
    static constexpr Types::U64 NGD_STATUS = NGD_BASE + 0x04ull;
    static constexpr Types::U64 NGD_IRQ_ENABLE = NGD_BASE + 0x10ull;
    static constexpr Types::U64 NGD_IRQ_STATUS = NGD_BASE + 0x14ull;
    static constexpr Types::U64 NGD_IRQ_CLEAR = NGD_BASE + 0x18ull;
    static constexpr Types::U64 NGD_TX_MESSAGE = NGD_BASE + 0x30ull;
    static constexpr Types::U64 NGD_RX_MESSAGE = NGD_BASE + 0x70ull;
    static constexpr Types::U32 NGD_ENABLE = 1u << 0;
    static constexpr Types::U32 NGD_HAS_ADDRESS = 1u << 1;
    static constexpr Types::U32 NGD_IRQ_RECEIVED = 1u << 30;
    static constexpr Types::U32 NGD_IRQ_SENT = 1u << 31;
    static constexpr Types::U32 MESSAGE_WORDS = 10u;
    static constexpr Types::U32 MESSAGE_SLOTS = 8u;
    static constexpr Types::U8 MESSAGE_FROM_MANAGER = 0xC0u;
    static constexpr Types::U8 MESSAGE_CAPABILITY = 0x00u;
    static constexpr Types::U8 MESSAGE_ADDRESS_QUERY = 0x0Du;
    static constexpr Types::U8 MESSAGE_ADDRESS_REPLY = 0x0Eu;

    static constexpr Types::U32 REGION_COUNT = 7u;

    Types::Status Initialise();
    void Shutdown();
    void Reset();

    struct Master
    {
        Types::U32 irqStatus;
        Types::U32 irqMask;
        Types::U32 irqEnable;
        Types::U32 readCount;
        Types::U32 readOutput[MASTER_FIFO_DEPTH];
        Types::U32 linkUp;
        Types::U32 reserved;
        Types::U8 codec[CODEC_REGISTERS];
    };

    struct Slimbus
    {
        Types::U32 config;
        Types::U32 hasAddress;
        Types::U32 irqStatus;
        Types::U32 irqEnable;
        Types::U32 received;
        Types::U32 reserved;
        Types::U32 transmit[MESSAGE_WORDS];
        Types::U32 receive[MESSAGE_SLOTS][MESSAGE_WORDS];
    };

    struct SavedState
    {
        Types::U32 macros[MACRO_SIZE / 4ull];
        Types::U32 clocks[PAGE_SIZE / 4ull];
        Types::U32 vaMacro[PAGE_SIZE / 4ull];
        Types::U32 vaClock[PAGE_SIZE / 4ull];
        Types::U32 pins[PINS_SIZE / 4ull];
        Types::U32 pinSlew[PAGE_SIZE / 4ull];
        Master masters[MASTER_COUNT];
        Slimbus slimbus;
    };

    void SaveState(SavedState& state);
    bool RestoreState(const SavedState& state);
}
