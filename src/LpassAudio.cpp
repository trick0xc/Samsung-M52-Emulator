#include "LpassAudio.hpp"

#if defined(DM2Q_SOC_YUPIK)

#include "Gic.hpp"
#include "Irq.hpp"
#include "Log.hpp"
#include "Mmio.hpp"

#include <algorithm>
#include <cstring>

namespace
{
    struct CodecDefault
    {
        Types::U16 reg;
        Types::U8 value;
    };

    // Power-on values of the WCD938x: the non-zero rows of wcd938x_defaults in wcd938x_dlkm.ko. The driver caches the same table.
    constexpr CodecDefault CODEC_DEFAULTS[] =
    {
        { 0x3009, 0x0C }, { 0x300B, 0x02 }, { 0x300E, 0x20 }, { 0x3010, 0x20 }, { 0x3014, 0x39 }, { 0x3015, 0x08 }, { 0x301B, 0x10 },
        { 0x301C, 0x20 }, { 0x301D, 0x30 }, { 0x301E, 0x40 }, { 0x301F, 0x50 }, { 0x3020, 0x60 }, { 0x3021, 0x70 }, { 0x3022, 0x10 },
        { 0x3023, 0x10 }, { 0x3025, 0x10 }, { 0x3026, 0x10 }, { 0x3028, 0x2A }, { 0x3029, 0x55 }, { 0x3040, 0x01 }, { 0x3067, 0x2B },
        { 0x3068, 0x68 }, { 0x306A, 0x50 }, { 0x306B, 0x1A }, { 0x306D, 0xA4 }, { 0x306E, 0x1A }, { 0x3070, 0x24 }, { 0x3071, 0x1A },
        { 0x3073, 0xA4 }, { 0x3074, 0x1A }, { 0x3076, 0xA4 }, { 0x3077, 0x39 }, { 0x3078, 0xE0 }, { 0x307B, 0x22 }, { 0x307F, 0xCC },
        { 0x3080, 0xE9 }, { 0x3081, 0x0A }, { 0x3082, 0x38 }, { 0x3083, 0xFF }, { 0x3087, 0xCC }, { 0x3088, 0xE9 }, { 0x3089, 0x0A },
        { 0x308A, 0x38 }, { 0x308B, 0xFF }, { 0x308F, 0xFB }, { 0x3092, 0xFB }, { 0x3097, 0x40 }, { 0x3098, 0x3A }, { 0x309A, 0x70 },
        { 0x309B, 0x82 }, { 0x309C, 0x31 }, { 0x309D, 0x80 }, { 0x309E, 0x80 }, { 0x309F, 0x51 }, { 0x30A2, 0x77 }, { 0x30A4, 0x4E },
        { 0x30A5, 0x0B }, { 0x30A6, 0x45 }, { 0x30A7, 0x74 }, { 0x30A8, 0x7F }, { 0x30A9, 0x83 }, { 0x30AA, 0x98 }, { 0x30AB, 0xA9 },
        { 0x30AC, 0x68 }, { 0x30AD, 0x64 }, { 0x30AE, 0xED }, { 0x30AF, 0xF0 }, { 0x30B0, 0xA6 }, { 0x30B1, 0x65 }, { 0x30B4, 0x01 },
        { 0x30B5, 0x32 }, { 0x30B6, 0x1F }, { 0x30B7, 0x77 }, { 0x30B8, 0xA0 }, { 0x30B9, 0xAA }, { 0x30BA, 0xA9 }, { 0x30BB, 0xAA },
        { 0x30BC, 0x8A }, { 0x30BD, 0x88 }, { 0x30BE, 0x82 }, { 0x30BF, 0x82 }, { 0x30C0, 0xA0 }, { 0x30C1, 0xAA }, { 0x30C2, 0x50 },
        { 0x30C4, 0x08 }, { 0x30C5, 0x44 }, { 0x30C6, 0x40 }, { 0x30C7, 0xAA }, { 0x30C8, 0x14 }, { 0x30C9, 0x04 }, { 0x30CA, 0x04 },
        { 0x30CB, 0x80 }, { 0x30CC, 0x9A }, { 0x30CD, 0x14 }, { 0x30CE, 0x28 }, { 0x30CF, 0x16 }, { 0x30D0, 0x83 }, { 0x30D1, 0x46 },
        { 0x30D2, 0x50 }, { 0x30D3, 0x80 }, { 0x30D4, 0xE0 }, { 0x30D5, 0x50 }, { 0x30D6, 0x80 }, { 0x30D7, 0xE0 }, { 0x30D8, 0x54 },
        { 0x30D9, 0x99 }, { 0x30DA, 0x9B }, { 0x30DB, 0x33 }, { 0x30DD, 0x68 }, { 0x30DE, 0x0E }, { 0x30DF, 0x20 }, { 0x30E0, 0x20 },
        { 0x30E1, 0x55 }, { 0x30E2, 0x19 }, { 0x30E3, 0xA0 }, { 0x30E9, 0x22 }, { 0x30EA, 0x44 }, { 0x30EB, 0xDB }, { 0x30EC, 0x80 },
        { 0x30ED, 0xB2 }, { 0x30F0, 0x08 }, { 0x3103, 0x16 }, { 0x3120, 0x02 }, { 0x3121, 0x05 }, { 0x3122, 0xE9 }, { 0x3123, 0x0F },
        { 0x3129, 0x0C }, { 0x312A, 0x10 }, { 0x3132, 0x40 }, { 0x3133, 0x81 }, { 0x3134, 0x10 }, { 0x3136, 0x81 }, { 0x3137, 0x22 },
        { 0x313A, 0xFE }, { 0x313B, 0x02 }, { 0x313C, 0x4E }, { 0x313D, 0x54 }, { 0x3140, 0x90 }, { 0x3141, 0x90 }, { 0x3145, 0x62 },
        { 0x3146, 0x01 }, { 0x3147, 0x11 }, { 0x31AF, 0x57 }, { 0x31B0, 0x01 }, { 0x31B7, 0xA8 }, { 0x31B8, 0x42 }, { 0x31B9, 0x22 },
        { 0x31BE, 0x06 }, { 0x31BF, 0xD2 }, { 0x31C0, 0x80 }, { 0x31C1, 0x50 }, { 0x31C5, 0x6E }, { 0x31C6, 0x50 }, { 0x31C7, 0x1C },
        { 0x31C8, 0xFF }, { 0x31C9, 0x1F }, { 0x31D0, 0x0A }, { 0x31D1, 0x0A }, { 0x31D3, 0x02 }, { 0x31D4, 0x60 }, { 0x31D5, 0xFF },
        { 0x31D6, 0x7F }, { 0x31D7, 0x3F }, { 0x31D8, 0x1F }, { 0x31D9, 0x0F }, { 0x31DA, 0xD7 }, { 0x31DB, 0xC8 }, { 0x31DC, 0xC6 },
        { 0x31DD, 0xD5 }, { 0x31DE, 0xCA }, { 0x31DF, 0x05 }, { 0x31E0, 0xA5 }, { 0x31E1, 0x13 }, { 0x31E2, 0x88 }, { 0x31E3, 0x42 },
        { 0x31E4, 0xFF }, { 0x31E5, 0x64 }, { 0x31E6, 0x64 }, { 0x31E7, 0x77 }, { 0x3403, 0x0D }, { 0x3404, 0x01 }, { 0x3406, 0x03 },
        { 0x3409, 0xF0 }, { 0x340B, 0x55 }, { 0x340D, 0xFC }, { 0x340E, 0xFC }, { 0x340F, 0xFC }, { 0x3417, 0x1E }, { 0x3419, 0x01 },
        { 0x341A, 0x63 }, { 0x341B, 0x04 }, { 0x341C, 0xAC }, { 0x341D, 0x04 }, { 0x341E, 0x1A }, { 0x341F, 0x03 }, { 0x3420, 0xBC },
        { 0x3421, 0x02 }, { 0x3422, 0xC7 }, { 0x3423, 0xF8 }, { 0x3424, 0x47 }, { 0x3425, 0x43 }, { 0x3426, 0xB1 }, { 0x3427, 0x17 },
        { 0x3428, 0x4D }, { 0x3429, 0x29 }, { 0x342A, 0x34 }, { 0x342B, 0x59 }, { 0x342C, 0x66 }, { 0x342D, 0x87 }, { 0x342E, 0x64 },
        { 0x3430, 0x01 }, { 0x3431, 0x96 }, { 0x3432, 0x09 }, { 0x3433, 0xAB }, { 0x3434, 0x05 }, { 0x3435, 0x1C }, { 0x3436, 0x02 },
        { 0x3437, 0x17 }, { 0x3438, 0x02 }, { 0x3439, 0xAA }, { 0x343A, 0xE3 }, { 0x343B, 0x69 }, { 0x343C, 0x54 }, { 0x343D, 0x02 },
        { 0x343E, 0x15 }, { 0x343F, 0xA4 }, { 0x3440, 0xB5 }, { 0x3441, 0x86 }, { 0x3442, 0x85 }, { 0x3443, 0xAA }, { 0x3444, 0xE2 },
        { 0x3445, 0x62 }, { 0x3446, 0x55 }, { 0x3447, 0xA9 }, { 0x3448, 0x3D }, { 0x3449, 0x2E }, { 0x344A, 0x01 }, { 0x344C, 0xFC },
        { 0x344D, 0x01 }, { 0x3453, 0x68 }, { 0x3454, 0x68 }, { 0x3455, 0x68 }, { 0x3457, 0x01 }, { 0x345A, 0x0F }, { 0x345B, 0x04 },
        { 0x345C, 0x01 }, { 0x345D, 0x01 }, { 0x345E, 0x01 }, { 0x345F, 0x01 }, { 0x3461, 0x2B }, { 0x3462, 0x11 }, { 0x3463, 0x11 },
        { 0x346B, 0xFF }, { 0x346C, 0xFF }, { 0x346D, 0x3F }, { 0x3485, 0x40 }, { 0x3486, 0x40 }, { 0x348C, 0x8F }, { 0x348D, 0x06 },
        { 0x3494, 0xF1 }, { 0x3495, 0xF1 }, { 0x3496, 0xF1 }, { 0x3497, 0xF1 }, { 0x3498, 0xF1 }, { 0x349E, 0x1F }, { 0x349F, 0x80 },
        { 0x34A9, 0x48 }, { 0x34B1, 0xFF }, { 0x34B2, 0xFF }, { 0x34B3, 0xFF }, { 0x34B4, 0xFF }, { 0x34B5, 0xFF }, { 0x34B6, 0xFF },
        { 0x34B7, 0xFF }, { 0x34B8, 0xFF }, { 0x34B9, 0xFF }, { 0x34BA, 0xFF }, { 0x34BB, 0xFF }, { 0x34BC, 0xFF }, { 0x34BD, 0xFF },
        { 0x34BE, 0xFF }, { 0x34BF, 0xFF }, { 0x34C0, 0xFF }, { 0x34C1, 0xFF }, { 0x34C2, 0xFF }, { 0x34C3, 0xFF }, { 0x34C4, 0x0E },
        { 0x34C7, 0xF8 }, { 0x34C8, 0x16 }, { 0x34D0, 0x88 }, { 0x34D1, 0x88 }, { 0x34D2, 0x88 }, { 0x34D3, 0x88 }, { 0x34D4, 0x88 },
        { 0x34D5, 0x55 }, { 0x34D6, 0x55 }, { 0x34D7, 0x55 }, { 0x34D8, 0x01 }
    };

    struct Storage
    {
        Types::U32* words;
        Types::U64 bytes;
    };

    constexpr Types::U64 MASTER_BASES[LpassAudio::MASTER_COUNT] = { 0x03210000ull, 0x03230000ull };
    constexpr Types::U32 MASTER_SPIS[LpassAudio::MASTER_COUNT] = { LpassAudio::RX_MASTER_SPI, LpassAudio::TX_MASTER_SPI };
    constexpr const char* MASTER_NAMES[LpassAudio::MASTER_COUNT] = { "soundwire-rx", "soundwire-tx" };
    // Device address of each half of the codec, the reg of wcd938x-rx-slave and wcd938x-tx-slave: <0xd 0x01170224> and <0xd 0x01170223>.
    constexpr Types::U32 CODEC_ADDRESS_LOW[LpassAudio::MASTER_COUNT] = { 0x01170224u, 0x01170223u };
    constexpr Types::U32 CODEC_ADDRESS_HIGH = 0xDu;

    LpassAudio::SavedState state;
    Irq::Line masterLines[LpassAudio::MASTER_COUNT];
    Irq::Line slimbusLine;

    Storage macroStorage = { state.macros, sizeof(state.macros) };
    Storage clockStorage = { state.clocks, sizeof(state.clocks) };
    Storage vaMacroStorage = { state.vaMacro, sizeof(state.vaMacro) };
    Storage vaClockStorage = { state.vaClock, sizeof(state.vaClock) };
    Storage pinStorage = { state.pins, sizeof(state.pins) };
    Storage slewStorage = { state.pinSlew, sizeof(state.pinSlew) };

    Types::U64 StorageRead(void* context, Types::U64 offset, Types::AccessSize size, Types::Status& status)
    {
        const Storage& storage = *static_cast<const Storage*>(context);
        const Types::U64 width = std::min<Types::U64>(static_cast<Types::U64>(size), 8u);
        Types::U64 value = 0;

        status = Types::Status::Ok;
        if (offset + width > storage.bytes) return 0;

        std::memcpy(&value, reinterpret_cast<const Types::U8*>(storage.words) + offset, width);

        return value;
    }

    void StorageWrite(void* context, Types::U64 offset, Types::U64 value, Types::AccessSize size, Types::Status& status)
    {
        const Storage& storage = *static_cast<const Storage*>(context);
        const Types::U64 width = std::min<Types::U64>(static_cast<Types::U64>(size), 8u);

        status = Types::Status::Ok;
        if (offset + width > storage.bytes) return;

        std::memcpy(reinterpret_cast<Types::U8*>(storage.words) + offset, &value, width);
    }

    void UpdateMaster(Types::U32 index)
    {
        const LpassAudio::Master& master = state.masters[index];
        const bool level = (master.irqStatus & master.irqMask & master.irqEnable) != 0u;

        if (masterLines[index] != Irq::INVALID_LINE) Irq::SetLevel(masterLines[index], level);
    }

    void ResetCodec(LpassAudio::Master& master)
    {
        std::memset(master.codec, 0, sizeof(master.codec));

        for (const CodecDefault& entry : CODEC_DEFAULTS) master.codec[entry.reg] = entry.value;
    }

    // Commands to the slaves carry the register in the low half, then the command id, the device and the byte (or the length).
    void MasterCommand(Types::U32 index, Types::U32 command, bool read)
    {
        LpassAudio::Master& master = state.masters[index];
        const Types::U32 reg = command & 0xFFFFu;
        const Types::U32 id = (command >> 16) & 0xFu;
        const Types::U32 device = (command >> 20) & 0xFu;
        const bool present = (device == LpassAudio::CODEC_DEVICE || (!read && device == LpassAudio::MASTER_BROADCAST))
            && reg < LpassAudio::CODEC_REGISTERS;

        if (read)
        {
            if (master.readCount >= LpassAudio::MASTER_FIFO_DEPTH) return;

            master.readOutput[master.readCount++] = (id << 8) | (present ? master.codec[reg] : 0u);
            return;
        }

        if (present) master.codec[reg] = static_cast<Types::U8>(command >> 24);
        if (id != LpassAudio::MASTER_BROADCAST) return;

        if (reg == LpassAudio::SLAVE_CONTROL && ((command >> 24) & LpassAudio::SLAVE_CLOCK_STOP) != 0u) master.linkUp = 0u;

        master.irqStatus |= LpassAudio::MASTER_IRQ_BROADCAST_DONE;
        UpdateMaster(index);
    }

    Types::U32 MasterRead(Types::U32 index, Types::U64 offset)
    {
        LpassAudio::Master& master = state.masters[index];

        switch (offset)
        {
            case LpassAudio::MASTER_HW_VERSION: return LpassAudio::MASTER_VERSION;
            case LpassAudio::MASTER_STATUS: return master.linkUp != 0u ? LpassAudio::MASTER_LINK_UP : 0u;
            // Read and write FIFO depths at bits 15 and 10 (swrm_probe).
            case LpassAudio::MASTER_PARAMS: return (LpassAudio::MASTER_FIFO_DEPTH << 15) | (LpassAudio::MASTER_FIFO_DEPTH << 10);
            case LpassAudio::MASTER_IRQ_STATUS: return master.irqStatus;
            case LpassAudio::MASTER_IRQ_MASK: return master.irqMask;
            case LpassAudio::MASTER_IRQ_CPU_ENABLE: return master.irqEnable;
            case LpassAudio::MASTER_FIFO_STATUS: return master.readCount << 16;
            case LpassAudio::MASTER_READ_OUTPUT:
            {
                const Types::U32 value = master.readOutput[0];

                if (master.readCount == 0u) return 0u;

                --master.readCount;
                std::memmove(master.readOutput, master.readOutput + 1, master.readCount * sizeof(master.readOutput[0]));

                return value;
            }
            case LpassAudio::MASTER_ENUMERATION + LpassAudio::CODEC_DEVICE * 8u: return CODEC_ADDRESS_LOW[index];
            case LpassAudio::MASTER_ENUMERATION + LpassAudio::CODEC_DEVICE * 8u + 4u: return CODEC_ADDRESS_HIGH;
            case LpassAudio::MASTER_SLAVE_STATUS: return 1u << (LpassAudio::CODEC_DEVICE * 2u);
            default: return state.macros[(MASTER_BASES[index] - LpassAudio::MACRO_BASE + offset) / 4u];
        }
    }

    void MasterWrite(Types::U32 index, Types::U64 offset, Types::U32 value)
    {
        LpassAudio::Master& master = state.masters[index];

        if (offset == LpassAudio::MASTER_BUS_CONTROL && (value & LpassAudio::MASTER_CLOCK_START) != 0u) master.linkUp = 1u;
        if (offset == LpassAudio::MASTER_CONFIG && (value & LpassAudio::MASTER_CLOCK_PAUSE) != 0u) master.linkUp = 0u;

        switch (offset)
        {
            case LpassAudio::MASTER_IRQ_MASK: master.irqMask = value; break;
            case LpassAudio::MASTER_IRQ_CPU_ENABLE: master.irqEnable = value; break;
            case LpassAudio::MASTER_IRQ_CLEAR: master.irqStatus &= ~value; break;
            case LpassAudio::MASTER_WRITE_COMMAND: MasterCommand(index, value, false); return;
            case LpassAudio::MASTER_READ_COMMAND: MasterCommand(index, value, true); return;
            case LpassAudio::MASTER_FIFO_COMMAND: master.readCount = 0u; return;
            default: state.macros[(MASTER_BASES[index] - LpassAudio::MACRO_BASE + offset) / 4u] = value; return;
        }

        UpdateMaster(index);
    }

    bool FindMaster(Types::U64 offset, Types::U32& index)
    {
        for (index = 0; index < LpassAudio::MASTER_COUNT; ++index)
        {
            const Types::U64 start = MASTER_BASES[index] - LpassAudio::MACRO_BASE;

            if (offset >= start && offset < start + LpassAudio::MASTER_SIZE) return true;
        }

        return false;
    }

    Types::U64 MacroRead(void* context, Types::U64 offset, Types::AccessSize size, Types::Status& status)
    {
        Types::U32 index = 0;

        if (!FindMaster(offset, index)) return StorageRead(context, offset, size, status);

        status = Types::Status::Ok;

        return MasterRead(index, offset + LpassAudio::MACRO_BASE - MASTER_BASES[index]);
    }

    void MacroWrite(void* context, Types::U64 offset, Types::U64 value, Types::AccessSize size, Types::Status& status)
    {
        Types::U32 index = 0;

        if (!FindMaster(offset, index))
        {
            StorageWrite(context, offset, value, size, status);
            return;
        }

        status = Types::Status::Ok;
        MasterWrite(index, offset + LpassAudio::MACRO_BASE - MASTER_BASES[index], static_cast<Types::U32>(value));
    }

    // The phone receives through a BAM pipe, which is not modelled: its registers read as zero, the driver disables the message
    // queues and uses the message registers. It still never enables the "received" interrupt, only handles it, so here that one
    // counts as enabled whenever any other is.
    void UpdateSlimbus()
    {
        const LpassAudio::Slimbus& bus = state.slimbus;
        const Types::U32 enabled = bus.irqEnable != 0u ? bus.irqEnable | LpassAudio::NGD_IRQ_RECEIVED : 0u;

        if (slimbusLine != Irq::INVALID_LINE) Irq::SetLevel(slimbusLine, (bus.irqStatus & enabled) != 0u);
    }

    // The message at the head of the queue stays in the RX registers until the driver clears its interrupt.
    void ReceiveSlimbus(const Types::U8* bytes, Types::U32 length)
    {
        LpassAudio::Slimbus& bus = state.slimbus;

        if (bus.received >= LpassAudio::MESSAGE_SLOTS || length > LpassAudio::MESSAGE_WORDS * 4u) return;

        std::memset(bus.receive[bus.received], 0, sizeof(bus.receive[0]));
        std::memcpy(bus.receive[bus.received], bytes, length);
        ++bus.received;
        bus.irqStatus |= LpassAudio::NGD_IRQ_RECEIVED;
        UpdateSlimbus();
    }

    // The ADSP's bus manager, once the NGD is enabled, asks for its capabilities; the driver reports as a satellite and only
    // then registers the slaves of the devicetree. No slave answers on the bus: the Bluetooth chip is not on it.
    void SendSlimbus()
    {
        LpassAudio::Slimbus& bus = state.slimbus;
        const Types::U8* message = reinterpret_cast<const Types::U8*>(bus.transmit);

        bus.irqStatus |= LpassAudio::NGD_IRQ_SENT;
        LOG_DEBUG(Log::Category::Device, "slimbus: message %02x %02x to 0x%02x", message[0], message[1], message[2]);

        if ((message[1] & 0x7Fu) == LpassAudio::MESSAGE_ADDRESS_QUERY)
        {
            // An all-zero elemental address in the reply means "no such device" (ngd_slim_rx).
            const Types::U8 reply[11] = { LpassAudio::MESSAGE_FROM_MANAGER | 11u, LpassAudio::MESSAGE_ADDRESS_REPLY, 0u, message[3] };

            ReceiveSlimbus(reply, sizeof(reply));
        }

        UpdateSlimbus();
    }

    Types::U64 SlimbusRead(void*, Types::U64 offset, Types::AccessSize, Types::Status& status)
    {
        const LpassAudio::Slimbus& bus = state.slimbus;

        status = Types::Status::Ok;

        if (offset == 0u) return LpassAudio::SLIMBUS_VERSION;
        if (offset == LpassAudio::NGD_CONFIG) return bus.config;
        if (offset == LpassAudio::NGD_STATUS) return bus.hasAddress != 0u ? LpassAudio::NGD_HAS_ADDRESS : 0u;
        if (offset == LpassAudio::NGD_IRQ_ENABLE) return bus.irqEnable;
        if (offset == LpassAudio::NGD_IRQ_STATUS) return bus.irqStatus;
        if (offset >= LpassAudio::NGD_RX_MESSAGE && offset < LpassAudio::NGD_RX_MESSAGE + LpassAudio::MESSAGE_WORDS * 4u)
        {
            return bus.received != 0u ? bus.receive[0][(offset - LpassAudio::NGD_RX_MESSAGE) / 4u] : 0u;
        }

        return 0u;
    }

    void SlimbusWrite(void*, Types::U64 offset, Types::U64 value, Types::AccessSize, Types::Status& status)
    {
        LpassAudio::Slimbus& bus = state.slimbus;
        const Types::U32 word = static_cast<Types::U32>(value);

        status = Types::Status::Ok;

        if (offset == LpassAudio::NGD_CONFIG)
        {
            const bool enabling = (word & ~bus.config & LpassAudio::NGD_ENABLE) != 0u;

            bus.config = word;
            if (!enabling) return;

            const Types::U8 capability[4] = { LpassAudio::MESSAGE_FROM_MANAGER | 4u, LpassAudio::MESSAGE_CAPABILITY, 0u, 0u };

            bus.hasAddress = 1u;
            LOG_INFO(Log::Category::Device, "slimbus: ngd enabled, asking for its capabilities");
            ReceiveSlimbus(capability, sizeof(capability));
            return;
        }

        if (offset == LpassAudio::NGD_IRQ_ENABLE) bus.irqEnable = word;

        if (offset == LpassAudio::NGD_IRQ_CLEAR)
        {
            bus.irqStatus &= ~word;

            if ((word & LpassAudio::NGD_IRQ_RECEIVED) != 0u && bus.received != 0u)
            {
                --bus.received;
                std::memmove(bus.receive[0], bus.receive[1], bus.received * sizeof(bus.receive[0]));
                if (bus.received != 0u) bus.irqStatus |= LpassAudio::NGD_IRQ_RECEIVED;
            }
        }

        if (offset >= LpassAudio::NGD_TX_MESSAGE && offset < LpassAudio::NGD_TX_MESSAGE + LpassAudio::MESSAGE_WORDS * 4u)
        {
            const Types::U32 index = static_cast<Types::U32>(offset - LpassAudio::NGD_TX_MESSAGE) / 4u;

            bus.transmit[index] = word;
            // The low five bits of the first byte are the length; the driver writes that many bytes, rounded up to words.
            if ((index + 1u) * 4u >= (bus.transmit[0] & 0x1Fu)) SendSlimbus();
            return;
        }

        UpdateSlimbus();
    }

    void ClearState()
    {
        std::memset(&state, 0, sizeof(state));

        for (LpassAudio::Master& master : state.masters) ResetCodec(master);
    }
}

Types::Status LpassAudio::Initialise()
{
    ClearState();

    const Mmio::Region regions[LpassAudio::REGION_COUNT] =
    {
        { LpassAudio::MACRO_BASE, LpassAudio::MACRO_SIZE, MacroRead, MacroWrite, &macroStorage, "lpass-macros" },
        { LpassAudio::CLOCK_BASE, LpassAudio::PAGE_SIZE, StorageRead, StorageWrite, &clockStorage, "lpass-audio-cc" },
        { LpassAudio::VA_MACRO_BASE, LpassAudio::PAGE_SIZE, StorageRead, StorageWrite, &vaMacroStorage, "lpass-va-macro" },
        { LpassAudio::VA_CLOCK_BASE, LpassAudio::PAGE_SIZE, StorageRead, StorageWrite, &vaClockStorage, "lpass-va-clock" },
        { LpassAudio::PINS_BASE, LpassAudio::PINS_SIZE, StorageRead, StorageWrite, &pinStorage, "lpass-pins" },
        { LpassAudio::PIN_SLEW_BASE, LpassAudio::PAGE_SIZE, StorageRead, StorageWrite, &slewStorage, "lpass-pin-slew" },
        { LpassAudio::SLIMBUS_BASE, LpassAudio::SLIMBUS_SIZE, SlimbusRead, SlimbusWrite, nullptr, "slimbus-ngd" }
    };

    for (const Mmio::Region& region : regions)
    {
        const Types::Status status = Mmio::Register(region);

        if (Types::IsOk(status)) continue;

        LOG_ERROR(Log::Category::Device, "lpass-audio: %s registration failed (%s)", region.name, Types::StatusName(status));
        return status;
    }

    for (Types::U32 index = 0; index < LpassAudio::MASTER_COUNT; ++index)
    {
        masterLines[index] = Irq::Allocate(Gic::SPI_BASE + MASTER_SPIS[index], MASTER_NAMES[index]);
    }

    slimbusLine = Irq::Allocate(Gic::SPI_BASE + LpassAudio::SLIMBUS_SPI, "slimbus-ngd");
    LOG_INFO(Log::Category::Device, "lpass-audio: codec macros, two soundwire masters with a wcd938x, slimbus ngd");

    return Types::Status::Ok;
}

void LpassAudio::Shutdown()
{
    ClearState();

    for (Irq::Line& line : masterLines) line = Irq::INVALID_LINE;

    slimbusLine = Irq::INVALID_LINE;
}

void LpassAudio::Reset()
{
    ClearState();

    for (Types::U32 index = 0; index < LpassAudio::MASTER_COUNT; ++index) UpdateMaster(index);

    UpdateSlimbus();
}

void LpassAudio::SaveState(LpassAudio::SavedState& destination)
{
    destination = state;
}

bool LpassAudio::RestoreState(const LpassAudio::SavedState& source)
{
    for (const LpassAudio::Master& master : source.masters)
    {
        if (master.readCount > LpassAudio::MASTER_FIFO_DEPTH) return false;
    }

    if (source.slimbus.received > LpassAudio::MESSAGE_SLOTS) return false;

    state = source;

    return true;
}

#endif
