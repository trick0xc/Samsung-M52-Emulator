#include "SocMap.hpp"

#if defined(DM2Q_SOC_YUPIK)

#include "SynapticsTcm.hpp"

#include "FrameStats.hpp"
#include "Gic.hpp"
#include "Irq.hpp"
#include "Log.hpp"
#include "Pdc.hpp"
#include "Tlmm.hpp"
#include "Touchscreen.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>

namespace
{
    constexpr Types::U32 STATE_MAGIC = 0x314D4354u;

    constexpr Types::U8 MARKER = 0xA5;
    constexpr Types::U8 PADDING = 0x5A;

    constexpr Types::U8 STATUS_IDLE = 0x00;
    constexpr Types::U8 STATUS_OK = 0x01;
    constexpr Types::U8 STATUS_CONTINUED_READ = 0x03;
    constexpr Types::U8 STATUS_ERROR = 0x0F;
    constexpr Types::U8 REPORT_IDENTIFY = 0x10;
    constexpr Types::U8 REPORT_SEC_COORDINATE = 0xC1;

    enum Command : Types::U8
    {
        CONTINUE_WRITE = 0x01,
        IDENTIFY = 0x02,
        RESET = 0x04,
        ENABLE_REPORT = 0x05,
        DISABLE_REPORT = 0x06,
        // One byte alone, without length: the driver sends it before the four-byte read that tells the protocol version.
        PROTOCOL_PROBE = 0x07,
        RUN_APPLICATION = 0x14,
        GET_APPLICATION_INFO = 0x20,
        GET_DYNAMIC_CONFIG = 0x23,
        SET_DYNAMIC_CONFIG = 0x24,
        GET_REPORT_CONFIG = 0x25,
        SET_REPORT_CONFIG = 0x26,
        REZERO = 0x27,
        PRODUCTION_TEST = 0x2A,
        READ_SPONGE = 0xC0,
        WRITE_SPONGE = 0xC1,
        CLEAR_EVENTS = 0xC2,
        SET_DYNAMIC_CONFIG_NOW = 0xE8,
    };

    // APP_CONFIG header of tsp_synaptics/s3908_m52xq_boe.bin: the phone reports the same version (debug_info: 31020011), and
    // with any other one the driver would rewrite the controller's firmware on every boot.
    constexpr Types::U32 BUILD_ID = 0x0035BC46u;
    constexpr Types::U8 CUSTOMER_CONFIG_ID[] = { 0x31, 0x02, 0x00, 0x11 };
    constexpr Types::U8 PART_NUMBER[] = { 'S', '3', '9', '0', '8' };

    constexpr Types::U32 IDENTIFY_BYTES = 32;
    constexpr Types::U32 APPLICATION_INFO_BYTES = 48;
    // The driver only keeps a copy of the report configuration, but its probe fails when the copy is empty.
    constexpr Types::U32 REPORT_CONFIG_BYTES = 128;
    constexpr Types::U32 MAX_TRANSFER = 512;
    // The phone's own input device: 0..4095 on both axes, ten slots.
    constexpr Types::U32 MAX_COORDINATE = 4095;
    constexpr Types::U32 MAX_CONTACTS = 10;
    // Electrode counts only size the self-test buffers. The phone does not print them, so these are a choice, not a reading.
    constexpr Types::U32 ROWS = 17;
    constexpr Types::U32 COLUMNS = 37;

    enum Action : Types::U8
    {
        ACTION_PRESS = 1,
        ACTION_MOVE = 2,
        ACTION_RELEASE = 3,
    };

    constexpr Types::U8 CONTACT_SIZE = 8;
    constexpr Types::U8 CONTACT_STRENGTH = 32;
    constexpr std::size_t PENDING_CONTACTS = 128;
    constexpr Types::U32 LOGGED_COMMANDS = 48;

    struct PendingContact
    {
        Types::U32 x;
        Types::U32 y;
        bool down;
    };

    SynapticsTcm::State state;
    std::mutex inputMutex;
    std::deque<PendingContact> contacts;
    std::atomic<void (*)()> wakeHandler{nullptr};
    Types::U32 loggedCommands = 0;
    bool initialised = false;

    void Put16(Types::U8* bytes, Types::U32 value)
    {
        bytes[0] = static_cast<Types::U8>(value);
        bytes[1] = static_cast<Types::U8>(value >> 8);
    }

    Types::U32 Get16(const Types::U8* bytes)
    {
        return bytes[0] | (static_cast<Types::U32>(bytes[1]) << 8);
    }

    void UpdateInterrupt()
    {
        const bool pending = state.active != 0 || state.responseCode != 0 || state.eventCount != 0;

        Tlmm::SetInput(SynapticsTcm::IRQ_GPIO, !pending);
        Pdc::SetInput(SynapticsTcm::IRQ_PDC_PIN, !pending);
    }

    void Respond(Types::U8 code, Types::U32 length)
    {
        state.responseCode = code;
        state.responseLength = length;
    }

    Types::U32 FillIdentify()
    {
        Types::U8* bytes = state.response;

        std::memset(bytes, 0, IDENTIFY_BYTES);
        bytes[0] = 1;
        bytes[1] = 1;
        std::memcpy(bytes + 2, PART_NUMBER, sizeof(PART_NUMBER));
        Put16(bytes + 18, BUILD_ID & 0xFFFFu);
        Put16(bytes + 20, BUILD_ID >> 16);
        Put16(bytes + 22, MAX_TRANSFER);
        Put16(bytes + 24, MAX_TRANSFER);

        return IDENTIFY_BYTES;
    }

    Types::U32 FillApplicationInfo()
    {
        Types::U8* bytes = state.response;

        std::memset(bytes, 0, APPLICATION_INFO_BYTES);
        Put16(bytes, 1);
        Put16(bytes + 12, REPORT_CONFIG_BYTES);
        std::memcpy(bytes + 16, CUSTOMER_CONFIG_ID, sizeof(CUSTOMER_CONFIG_ID));
        Put16(bytes + 32, MAX_COORDINATE);
        Put16(bytes + 34, MAX_COORDINATE);
        Put16(bytes + 36, MAX_CONTACTS);
        Put16(bytes + 40, ROWS);
        Put16(bytes + 42, COLUMNS);

        return APPLICATION_INFO_BYTES;
    }

    void DropMessages()
    {
        state.active = 0;
        state.responseCode = 0;
        state.eventHead = 0;
        state.eventCount = 0;
    }

    void Execute()
    {
        const Types::U8 command = state.command[0];
        const Types::U8* payload = state.command + 3;
        const Types::U32 length = state.commandLength > 3 ? state.commandLength - 3 : 0;

        if (loggedCommands < LOGGED_COMMANDS)
        {
            ++loggedCommands;
            LOG_INFO(Log::Category::Device, "synaptics-tcm: command 0x%02x, %u bytes, first 0x%02x", command, length,
                     length != 0 ? payload[0] : 0u);
        }

        switch (command)
        {
            case IDENTIFY: Respond(STATUS_OK, FillIdentify()); break;
            case RESET:
            case RUN_APPLICATION:
                DropMessages();
                Respond(REPORT_IDENTIFY, FillIdentify());
                break;
            case GET_APPLICATION_INFO: Respond(STATUS_OK, FillApplicationInfo()); break;
            case GET_DYNAMIC_CONFIG:
                Put16(state.response, length != 0 ? state.dynamicConfig[payload[0]] : 0u);
                Respond(STATUS_OK, 2);
                break;
            case SET_DYNAMIC_CONFIG:
            case SET_DYNAMIC_CONFIG_NOW:
                if (length >= 3) state.dynamicConfig[payload[0]] = static_cast<Types::U16>(Get16(payload + 1));
                if (command == SET_DYNAMIC_CONFIG) Respond(STATUS_OK, 0);
                break;
            case READ_SPONGE:
            {
                const Types::U32 offset = length >= 4 ? Get16(payload) : 0;
                const Types::U32 count = length >= 4 ? std::min(Get16(payload + 2), SynapticsTcm::PAYLOAD_BYTES) : 0;

                std::memset(state.response, 0, count);
                if (offset < SynapticsTcm::SPONGE_BYTES)
                    std::memcpy(state.response, state.sponge + offset, std::min(count, SynapticsTcm::SPONGE_BYTES - offset));
                Respond(STATUS_OK, count);
                break;
            }
            case WRITE_SPONGE:
            {
                const Types::U32 offset = length >= 2 ? Get16(payload) : SynapticsTcm::SPONGE_BYTES;

                if (offset < SynapticsTcm::SPONGE_BYTES)
                    std::memcpy(state.sponge + offset, payload + 2, std::min(length - 2, SynapticsTcm::SPONGE_BYTES - offset));
                Respond(STATUS_OK, 0);
                break;
            }
            case GET_REPORT_CONFIG:
                std::memset(state.response, 0, REPORT_CONFIG_BYTES);
                Respond(STATUS_OK, REPORT_CONFIG_BYTES);
                break;
            case CLEAR_EVENTS:
                state.eventHead = 0;
                state.eventCount = 0;
                Respond(STATUS_OK, 0);
                break;
            case PRODUCTION_TEST:
            {
                const Types::U32 count = ROWS * COLUMNS * 2;

                std::memset(state.response, 0, count);
                Respond(STATUS_OK, count);
                break;
            }
            case ENABLE_REPORT:
            case DISABLE_REPORT:
            case SET_REPORT_CONFIG:
            case REZERO: Respond(STATUS_OK, 0); break;
            default:
                LOG_WARN(Log::Category::Device, "synaptics-tcm: command 0x%02x is not modelled", command);
                Respond(STATUS_ERROR, 0);
                break;
        }
    }

    // The next message to hand over: a command's response goes before the touch events.
    void LoadMessage()
    {
        if (state.active != 0) return;

        if (state.responseCode != 0)
        {
            state.code = state.responseCode;
            state.length = state.responseLength;
            std::memcpy(state.message, state.response, state.length);
            state.responseCode = 0;
        }
        else if (state.eventCount != 0)
        {
            state.code = REPORT_SEC_COORDINATE;
            state.length = 0;

            while (state.eventCount != 0)
            {
                Types::U8* event = state.message + state.length;

                std::memcpy(event, state.events[state.eventHead], SynapticsTcm::EVENT_BYTES);
                state.eventHead = (state.eventHead + 1) % SynapticsTcm::EVENT_CAPACITY;
                --state.eventCount;
                event[7] = static_cast<Types::U8>((event[7] & 0xC0u) | std::min(state.eventCount, 31u));
                state.length += SynapticsTcm::EVENT_BYTES;
            }
        }
        else
        {
            return;
        }

        state.active = 1;
        state.headerSent = 0;
        state.offset = 0;
    }

    void QueueContact(const PendingContact& contact)
    {
        const Types::U32 index = (state.eventHead + state.eventCount) % SynapticsTcm::EVENT_CAPACITY;
        const Types::U8 action = !contact.down ? ACTION_RELEASE : state.pressed != 0 ? ACTION_MOVE : ACTION_PRESS;
        Types::U8* event = state.events[index];

        std::memset(event, 0, SynapticsTcm::EVENT_BYTES);
        event[0] = static_cast<Types::U8>(action << 6);
        event[1] = static_cast<Types::U8>(contact.x >> 4);
        event[2] = static_cast<Types::U8>(contact.y >> 4);
        event[3] = static_cast<Types::U8>(((contact.x & 15u) << 4) | (contact.y & 15u));
        event[4] = CONTACT_SIZE;
        event[5] = CONTACT_SIZE;
        event[6] = contact.down ? CONTACT_STRENGTH : 0;
        state.pressed = contact.down ? 1 : 0;
        ++state.eventCount;
    }

    void Reset()
    {
        state = {};
        state.magic = STATE_MAGIC;
    }
}

void SynapticsTcm::Write(const Types::U8* bytes, Types::U32 length)
{
    if (length == 0) return;

    if (length == 1 && bytes[0] == PROTOCOL_PROBE)
    {
        DropMessages();
        Respond(REPORT_IDENTIFY, FillIdentify());
        UpdateInterrupt();
        return;
    }

    const bool continuation = bytes[0] == CONTINUE_WRITE && state.commandLength < state.commandExpected;
    const Types::U32 skip = continuation ? 1 : 0;

    if (!continuation)
    {
        state.commandLength = 0;
        state.commandExpected = length >= 3 ? 3 + Get16(bytes + 1) : length;
    }

    const Types::U32 count = std::min(length - skip, COMMAND_BYTES - state.commandLength);

    std::memcpy(state.command + state.commandLength, bytes + skip, count);
    state.commandLength += count;

    if (state.commandLength < std::min(state.commandExpected, COMMAND_BYTES)) return;

    Execute();
    state.commandExpected = 0;
    UpdateInterrupt();
}

void SynapticsTcm::Read(Types::U8* bytes, Types::U32 length)
{
    std::memset(bytes, 0, length);
    LoadMessage();

    if (length == 0) return;

    bytes[0] = MARKER;

    if (length < 2) return;

    if (state.active == 0)
    {
        bytes[1] = STATUS_IDLE;
        return;
    }

    Types::U32 position = 2;

    if (state.headerSent == 0)
    {
        bytes[1] = static_cast<Types::U8>(state.code);
        if (length < 4) return;

        Put16(bytes + 2, state.length);
        position = 4;
        state.headerSent = 1;
    }
    else
    {
        bytes[1] = STATUS_CONTINUED_READ;
    }

    const Types::U32 count = std::min(length - position, state.length - state.offset);

    std::memcpy(bytes + position, state.message + state.offset, count);
    state.offset += count;
    position += count;

    if (state.offset < state.length) return;
    if (position < length) bytes[position] = PADDING;

    state.active = 0;
    UpdateInterrupt();
}

static_assert(sizeof(SynapticsTcm::State) <= sizeof(Touchscreen::SavedState));

Types::Status Touchscreen::Initialise()
{
    Reset();

    // The S23's controller owns this line, and the saved interrupt lines are kept by allocation order.
    if (Irq::Allocate(Gic::SPI_BASE + SocMap::SPI_SE4_TOUCH_IRQ, "touch-spi") == Irq::INVALID_LINE) return Types::Status::OutOfMemory;

    Tlmm::SetInputIdle(SynapticsTcm::IRQ_GPIO, true);
    UpdateInterrupt();
    initialised = true;

    return Types::Status::Ok;
}

void Touchscreen::Shutdown()
{
    initialised = false;
    std::lock_guard<std::mutex> lock(inputMutex);
    contacts.clear();
}

void Touchscreen::Contact(Types::U32 x, Types::U32 y, bool down)
{
    if (down) FrameStats::NoteTouch();
    {
        std::lock_guard<std::mutex> lock(inputMutex);

        if (contacts.size() >= PENDING_CONTACTS) contacts.clear();

        contacts.push_back({ std::min(x, MAX_COORDINATE), std::min(y, MAX_COORDINATE), down });
    }
    void (*wake)() = wakeHandler.load();

    if (wake) wake();
}

void Touchscreen::SetWakeHandler(void (*handler)())
{
    wakeHandler = handler;
}

void Touchscreen::Poll()
{
    if (!initialised) return;

    std::lock_guard<std::mutex> lock(inputMutex);

    if (contacts.empty()) return;

    FrameStats::NoteTouchIrq();

    while (!contacts.empty() && state.eventCount < SynapticsTcm::EVENT_CAPACITY)
    {
        const PendingContact contact = contacts.front();

        contacts.pop_front();
        if (contact.down || state.pressed != 0) QueueContact(contact);
    }

    UpdateInterrupt();
}

void Touchscreen::SaveState(SavedState& destination)
{
    std::memset(static_cast<void*>(&destination), 0, sizeof(destination));
    std::memcpy(static_cast<void*>(&destination), &state, sizeof(state));
}

bool Touchscreen::RestoreState(const SavedState& source)
{
    std::memcpy(&state, static_cast<const void*>(&source), sizeof(state));

    // A snapshot from before this model holds the S23 controller's registers here.
    if (state.magic != STATE_MAGIC) Reset();

    const bool valid = state.length <= SynapticsTcm::PAYLOAD_BYTES && state.offset <= state.length &&
                       state.responseLength <= SynapticsTcm::PAYLOAD_BYTES && state.commandLength <= SynapticsTcm::COMMAND_BYTES &&
                       state.eventHead < SynapticsTcm::EVENT_CAPACITY && state.eventCount <= SynapticsTcm::EVENT_CAPACITY;

    if (!valid) return false;

    UpdateInterrupt();

    return true;
}

#endif
