#include "Wlan.hpp"

#include "Clock.hpp"
#include "Glink.hpp"
#include "Irq.hpp"
#include "Log.hpp"
#include "Memory.hpp"
#include "Mhi.hpp"
#include "Mmio.hpp"
#include "NetStack.hpp"
#include "Pcie.hpp"
#include "Peripherals.hpp"
#include "Qmi.hpp"
#include "Qrtr.hpp"
#include "Scm.hpp"
#include "Smem.hpp"
#include "SocMap.hpp"
#include "StateBlob.hpp"
#include "WlanCe.hpp"
#include "WlanDp.hpp"
#include "WlanFw.hpp"
#include "HostOs.hpp"

#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace
{
    constexpr Types::U32 WLFW_SERVICE = 0x45;
    constexpr Types::U32 WLFW_VERSION = 1;
#if defined(DM2Q_SOC_YUPIK)
    // Versions 1 and 2 described the S23's PCIe chip, which the M52's kernel never touched.
    constexpr Types::U32 STATE_VERSION = 3;
    constexpr Types::U64 POLL_NANOS = 2000000;
    constexpr Types::U64 NETWORK_WAIT_NANOS = 5000000;
    constexpr Types::U32 MESSAGE_POWER_SAVE_EXIT = 2;
    constexpr Types::U32 MESSAGE_RECOVERY = 3;
    constexpr Types::U32 MESSAGE_ENDPOINT_SLEEP = 6;
    constexpr Types::U32 MESSAGE_ENDPOINT_WAKE = 7;
#else
    constexpr Types::U32 SERIAL_NUMBER = 0x5EED0001;
    constexpr Types::U32 SOC_ID = 0x400C0000;
    constexpr Types::U32 HARDWARE_ID = 0x400C0000;
    constexpr Types::U32 STATE_VERSION = 2;
    constexpr Types::U32 STATE_VERSION_WITHOUT_DATAPATH = 1;
#endif
    constexpr const char* PRINT_CONTROL_NAME = "MCL_WLAN";
    constexpr Types::U32 PRINT_CONTROL_NAME_BYTES = 32;
    constexpr Types::U32 PRINT_CONTROL_BYTES = 0x178;
    constexpr Types::U32 PRINT_CONTROL_MASKS = 0x20;
    constexpr Types::U32 PRINT_CONTROL_IN_USE = 0x170;
    constexpr Types::U32 PRINT_CONTROL_CATEGORIES = 0x9F;

    struct Chip
    {
        std::unordered_map<Types::U64, Types::U32> registers;
        std::unordered_map<Types::U32, Types::U32> targetRegisters;
        std::unordered_set<Types::U64> reported;
        bool linkUp;
        bool trace;
#if defined(DM2Q_SOC_YUPIK)
        Irq::Line msiLines[SocMap::WLAN_MSI_COUNT];
        bool badMsiLogged;
        Types::U64 lastPoll;
#endif
    };

    Chip* gChip = nullptr;

#if defined(DM2Q_SOC_YUPIK)
    // The chip writes the interrupt number to the GIC's message register, through a mapping the driver made for it.
    void SignalMsi(void* context, Types::U64 address, Types::U32 data)
    {
        if (data < SocMap::WLAN_MSI_INTID_BASE || data >= SocMap::WLAN_MSI_INTID_BASE + SocMap::WLAN_MSI_COUNT)
        {
            if (!gChip->badMsiLogged) LOG_WARN(Log::Category::Device, "wlan: message interrupt 0x%x to 0x%llx is not one of the chip's", data,
                                               static_cast<unsigned long long>(address));

            gChip->badMsiLogged = true;
            return;
        }

        Irq::Pulse(gChip->msiLines[data - SocMap::WLAN_MSI_INTID_BASE]);
    }
#else
    void RaiseMsi(void* context, Types::U32 vector)
    {
        Pcie::RaiseMsi(vector);
    }

    void SignalMsi(void* context, Types::U64 address, Types::U32 data)
    {
        Pcie::SignalMsi(address, data);
    }
#endif

    void CopyEngineMessage(void* context, Types::U32 ce, const Types::U8* data, Types::U32 length, Types::U32 metadata)
    {
        WlanFw::HandleCopyEngine(ce, data, length);
    }

    void QrtrTransmit(void* context, const Types::U8* packet, Types::U32 length)
    {
#if defined(DM2Q_SOC_YUPIK)
        Glink::SendNamed(Glink::Edge::Wpss, "IPCRTR", packet, length);
#else
        Mhi::Send(Wlan::IPCR_INBOUND_CHANNEL, packet, length);
#endif
    }

    void QrtrReceive(void* context, Types::U32 port, Types::U32 sourceNode, Types::U32 sourcePort, const Types::U8* payload, Types::U32 length)
    {
        WlanFw::HandleQmi(port, sourceNode, sourcePort, payload, length);
    }

    void QrtrClientGone(void* context, Types::U32 node, Types::U32 port)
    {
        WlanFw::ClientGone(node, port);
    }

    void EnableHostDebug(const char* name, const char* description, Types::U32 mask)
    {
        Types::U8 pattern[16 + 64] = {};
        const size_t nameLength = std::strlen(name);
        const size_t descriptionLength = std::strlen(description);

        std::memcpy(pattern, name, nameLength);
        std::memcpy(pattern + 16, description, descriptionLength);

        const size_t patternLength = 16 + descriptionLength + 1;
        Types::U64 base = 0;
        Types::U64 size = 0;

        for (Types::U32 bank = 0; Memory::BankAt(bank, base, size); ++bank)
        {
            Types::U8* host = static_cast<Types::U8*>(Memory::ResolveHost(base, size));

            if (!host) continue;

            Types::U8* cursor = host;
            Types::U64 remaining = size;

            while (remaining > patternLength)
            {
                const void* found = HostOs::FindBytes(cursor, remaining, pattern, patternLength);

                if (!found) break;

                Types::U8* match = cursor + (static_cast<const Types::U8*>(found) - cursor);

                if (match >= host + 8)
                {
                    std::memcpy(match - 8 + 0x5C, &mask, sizeof(mask));
                    LOG_INFO(Log::Category::Device, "wlan: host debug mask for %s set at 0x%llx", name,
                             static_cast<unsigned long long>(base + (match - host) - 8));
                }

                remaining -= (match - cursor) + 1;
                cursor = match + 1;
            }
        }
    }

    void EnableHostCategories(const char* list)
    {
        Types::U8 pattern[PRINT_CONTROL_NAME_BYTES] = {};
        std::memcpy(pattern, PRINT_CONTROL_NAME, std::strlen(PRINT_CONTROL_NAME));

        Types::U64 base = 0;
        Types::U64 size = 0;

        for (Types::U32 bank = 0; Memory::BankAt(bank, base, size); ++bank)
        {
            Types::U8* host = static_cast<Types::U8*>(Memory::ResolveHost(base, size));

            if (!host) continue;

            Types::U8* cursor = host;
            Types::U64 remaining = size;

            while (remaining > PRINT_CONTROL_BYTES)
            {
                const void* found = HostOs::FindBytes(cursor, remaining, pattern, sizeof(pattern));

                if (!found) break;

                Types::U8* entry = cursor + (static_cast<const Types::U8*>(found) - cursor);

                remaining -= (entry - cursor) + 1;
                cursor = entry + 1;

                if (entry + PRINT_CONTROL_BYTES > host + size || entry[PRINT_CONTROL_IN_USE] != 1) continue;

                const char* item = list;

                while (*item)
                {
                    char* end = nullptr;
                    const unsigned long category = std::strtoul(item, &end, 10);

                    if (end == item) break;
                    if (category < PRINT_CONTROL_CATEGORIES)
                    {
                        const Types::U16 all = 0xFFFF;
                        std::memcpy(entry + PRINT_CONTROL_MASKS + category * 2, &all, 2);
                    }

                    item = *end == ',' ? end + 1 : end;
                }

                LOG_INFO(Log::Category::Device, "wlan: host log categories %s enabled at 0x%llx", list,
                         static_cast<unsigned long long>(base + (entry - host)));
            }
        }
    }

    Types::U32 TargetRegister(void* context, Types::U32 address);

    void ModeChange(void* context, WlanFw::Mode mode)
    {
#if defined(DM2Q_SOC_YUPIK)
        if (mode == WlanFw::Mode::Off)
        {
            WlanCe::Reset(CopyEngineMessage, SignalMsi, nullptr);
            WlanDp::Reset(TargetRegister, SignalMsi, nullptr);
            gChip->targetRegisters.clear();
        }
#endif

        if (mode != WlanFw::Mode::Mission) return;

        const char* categories = std::getenv("DM2Q_WLAN_QDF_DEBUG");

        if (categories) EnableHostCategories(categories);
        if (!std::getenv("DM2Q_WLAN_HOST_DEBUG")) return;

        EnableHostDebug("htc", "Host Target Communications", 0xFFFF);
        EnableHostDebug("hif", "PCIe Host Interface", 0xFFFF);
    }

#if !defined(DM2Q_SOC_YUPIK)
    void ChannelData(void* context, Types::U32 channel, const Types::U8* data, Types::U32 length)
    {
        if (channel == Wlan::IPCR_OUTBOUND_CHANNEL)
        {
            Qrtr::Deliver(data, length);
            return;
        }

        LOG_INFO(Log::Category::Device, "wlan: %u bytes on mhi channel %u", length, channel);
    }

    void ChannelEvent(void* context, Types::U32 channel, bool running)
    {
        if (channel == Wlan::IPCR_INBOUND_CHANNEL && running) Qrtr::Start();
    }

    void Transition(void* context, Mhi::ExecEnv environment)
    {
    }
#endif

    Types::U32 TargetRegister(void* context, Types::U32 address)
    {
        const auto found = gChip->targetRegisters.find(address);

        return found == gChip->targetRegisters.end() ? 0 : found->second;
    }

    void ResetChip()
    {
#if !defined(DM2Q_SOC_YUPIK)
        Mhi::Config mhi = {};
        mhi.chdbOffset = Wlan::MHI_CHDB_OFFSET;
        mhi.erdbOffset = Wlan::MHI_ERDB_OFFSET;
        mhi.bhiOffset = Wlan::MHI_BHI_OFFSET;
        mhi.bhieOffset = Wlan::MHI_BHIE_OFFSET;
        mhi.channelCount = Wlan::MHI_CHANNELS;
        mhi.eventRingCount = Wlan::MHI_EVENT_RINGS;
        mhi.serialNumber = SERIAL_NUMBER;
        mhi.socId = SOC_ID;
        mhi.hardwareId = HARDWARE_ID;
        mhi.data = ChannelData;
        mhi.channelEvent = ChannelEvent;
        mhi.raise = RaiseMsi;
        mhi.transition = Transition;
        Mhi::Reset(mhi);
#endif

        Qrtr::Config qrtr = {};
        qrtr.node = Wlan::QRTR_NODE;
        qrtr.transmit = QrtrTransmit;
        qrtr.receive = QrtrReceive;
        qrtr.clientGone = QrtrClientGone;
        qrtr.services[0] = { WLFW_SERVICE, WLFW_VERSION, Wlan::WLFW_INSTANCE, WlanFw::WLFW_PORT };
        qrtr.serviceCount = 1;
        Qrtr::Reset(qrtr);
        WlanFw::Reset(ModeChange, nullptr);
        WlanCe::Reset(CopyEngineMessage, SignalMsi, nullptr);
        WlanDp::Reset(TargetRegister, SignalMsi, nullptr);

        gChip->registers.clear();
        gChip->targetRegisters.clear();
    }

    void Report(const char* kind, Types::U64 offset, Types::U64 value)
    {
        if (gChip->reported.size() > 4096) return;
        if (!gChip->reported.insert(offset | (kind[0] == 'w' ? 1ull << 63 : 0)).second) return;

        LOG_INFO(Log::Category::Device, "wlan: bar %s 0x%llx = 0x%llx", kind, static_cast<unsigned long long>(offset),
                 static_cast<unsigned long long>(value));
    }

    Types::U32 TargetRead(Types::U32 address)
    {
        if (WlanCe::Owns(address)) return WlanCe::Read(address);
#if !defined(DM2Q_SOC_YUPIK)
        if (address == Wlan::UMAC_WAKE_ADDRESS) return Wlan::UMAC_AWAKE;
#endif

        const auto found = gChip->targetRegisters.find(address);
        const Types::U32 value = found == gChip->targetRegisters.end() ? 0 : found->second;

        Report("target read", address, value);
        return value;
    }

    void TargetWrite(Types::U32 address, Types::U32 value)
    {
        if (WlanCe::Owns(address))
        {
            WlanCe::Write(address, value);
            return;
        }

        gChip->targetRegisters[address] = value;
#if defined(DM2Q_SOC_YUPIK)
        if (WlanDp::IsTransmitDoorbell(address)) WlanDp::Transmit();
        else
#endif
        Report("target write", address, value);
    }

    // The chip's own address behind a register window offset.
    bool WindowAddress(Types::U64 offset, Types::U32& address)
    {
#if defined(DM2Q_SOC_YUPIK)
        const struct
        {
            Types::U64 offset;
            Types::U32 address;
        } windows[] = {
            { Wlan::UMAC_WINDOW_OFFSET, Wlan::UMAC_WINDOW_ADDRESS },
            { Wlan::CE_WINDOW_OFFSET, Wlan::CE_WINDOW_ADDRESS },
            { Wlan::CMEM_WINDOW_OFFSET, Wlan::CMEM_WINDOW_ADDRESS },
        };

        for (const auto& window : windows)
        {
            if (offset < window.offset || offset >= window.offset + Wlan::WINDOW_BYTES) continue;

            address = window.address + static_cast<Types::U32>(offset - window.offset);
            return true;
        }

        return false;
#else
        if (offset < Wlan::WINDOW_START || offset >= Wlan::WINDOW_START + Wlan::WINDOW_BYTES) return false;

        const auto found = gChip->registers.find(Wlan::WINDOW_OFFSET);
        const Types::U32 window = found == gChip->registers.end() ? 0 : found->second & Wlan::WINDOW_MASK;

        address = (window << Wlan::WINDOW_SHIFT) | static_cast<Types::U32>(offset & (Wlan::WINDOW_BYTES - 1));
        return true;
#endif
    }

    bool ShadowIndex(Types::U64 offset, Types::U32& index)
    {
        if (offset < Wlan::SHADOW_OFFSET || offset >= Wlan::SHADOW_OFFSET + 4 * Wlan::SHADOW_COUNT) return false;

        index = static_cast<Types::U32>((offset - Wlan::SHADOW_OFFSET) / 4);
        return true;
    }

    Types::U64 BarRead(void* context, Types::U64 offset, Types::AccessSize size)
    {
#if !defined(DM2Q_SOC_YUPIK)
        if (Mhi::Owns(offset)) return Mhi::Read(offset, size);
        if (offset == Wlan::SOC_HW_VERSION_OFFSET) return Wlan::SOC_HW_VERSION;
#endif

        Types::U32 address = 0;

        if (WindowAddress(offset, address)) return TargetRead(address);

        const auto found = gChip->registers.find(offset);
        const Types::U64 value = found == gChip->registers.end() ? 0 : found->second;
        Types::U32 shadow = 0;

        if (!ShadowIndex(offset, shadow)) Report("read", offset, value);

        return value;
    }

    void BarWrite(void* context, Types::U64 offset, Types::U64 value, Types::AccessSize size)
    {
#if !defined(DM2Q_SOC_YUPIK)
        if (Mhi::Owns(offset))
        {
            Mhi::Write(offset, value, size);
            return;
        }
#endif

        Types::U32 address = 0;

        if (WindowAddress(offset, address))
        {
            TargetWrite(address, static_cast<Types::U32>(value));
            return;
        }

        gChip->registers[offset] = static_cast<Types::U32>(value);

        Types::U32 shadow = 0;

        if (ShadowIndex(offset, shadow))
        {
            const WlanFw::Config& config = WlanFw::TargetConfig();

            if (gChip->trace)
            {
                LOG_INFO(Log::Category::Device, "wlan: shadow %u = 0x%llx (target 0x%x)", shadow, static_cast<unsigned long long>(value),
                         shadow < config.shadowV2Count ? config.shadowV2[shadow] : 0);
            }

            if (shadow < config.shadowV2Count) TargetWrite(config.shadowV2[shadow], static_cast<Types::U32>(value));

            return;
        }

        Report("write", offset, value);
    }

#if defined(DM2Q_SOC_YUPIK)
    Types::U64 RegisterRead(void* context, Types::U64 offset, Types::AccessSize size, Types::Status& status)
    {
        status = Types::Status::Ok;
        return BarRead(context, offset, size);
    }

    void RegisterWrite(void* context, Types::U64 offset, Types::U64 value, Types::AccessSize size, Types::Status& status)
    {
        status = Types::Status::Ok;
        BarWrite(context, offset, value, size);
    }

    // TrustZone starts and stops the subsystem the firmware runs in.
    void SubsystemEvent(void* context, Types::U32 pasId, bool start)
    {
        if (pasId != Smem::WPSS_PAS_ID) return;

        ResetChip();
        gChip->linkUp = start;
        LOG_INFO(Log::Category::Device, "wlan: wpss firmware %s", start ? "started" : "stopped");
    }

    // The driver's half of the smp2p link carries one word named "wlan": a message in the low half and a sequence number in the
    // high one. To resume from its wake-on-wireless suspend the driver sends no command, only the message to leave power save
    // (target_if_pmo_psoc_send_host_wakeup_ind, icnss_exit_power_save), and waits for the firmware's event. Before it touches a
    // register from a sleeping state it asks for the bus endpoint to be woken (icnss_prevent_l1, icnss_allow_l1), and polls for that.
    void SubsystemSignal(void* context, Types::U32 clientId, Types::U32 signalId)
    {
        if (clientId != Smem::WPSS_IPCC_CLIENT || signalId != Smem::WPSS_SMP2P_SIGNAL || !gChip->linkUp) return;

        const Types::GuestPhys item = Smem::ItemAddress(Smem::HostPartition(Smem::HOST_WPSS), Smem::SMP2P_WPSS_OUT_ITEM, 0);

        if (item == 0) return;

        for (Types::U32 index = 0; index < Smem::SMP2P_MAX_ENTRY; ++index)
        {
            const Types::GuestPhys entry = item + Smem::SMP2P_HEADER_BYTES + index * (Smem::SMP2P_ENTRY_NAME_BYTES + 4u);
            char name[Smem::SMP2P_ENTRY_NAME_BYTES] = {};

            if (!Smem::ReadBytes(entry, name, sizeof(name)) || std::strncmp(name, "wlan", sizeof(name)) != 0) continue;

            const Types::U32 message = Smem::ReadWord(entry + Smem::SMP2P_ENTRY_NAME_BYTES) & 0xFFFF;

            if (message == MESSAGE_POWER_SAVE_EXIT) WlanFw::HostAwake();
            if (message == MESSAGE_RECOVERY) LOG_WARN(Log::Category::Device, "wlan: the driver gave up on the firmware and wants it restarted (not modelled)");
            if (message != MESSAGE_ENDPOINT_SLEEP && message != MESSAGE_ENDPOINT_WAKE) return;

            const Types::U32 awake = message == MESSAGE_ENDPOINT_WAKE ? 1 : 0;

            Memory::WriteBlock(SocMap::WLAN_POWER_STATE_BASE + 4, &awake, sizeof(awake));
            return;
        }
    }

    void SubsystemPacket(void* context, const Types::U8* packet, Types::U32 length)
    {
        Qrtr::Deliver(packet, length);
    }

    void SubsystemChannelOpened(void* context)
    {
        Qrtr::Start();
    }
#else
    void LinkChange(void* context, bool up)
    {
        gChip->linkUp = up;

        if (up && Mhi::CurrentState() != Mhi::State::M3) ResetChip();
    }
#endif
}

#if defined(DM2Q_SOC_YUPIK)
Types::Status Wlan::Initialise()
{
    if (gChip) return Types::Status::Ok;

    gChip = new Chip();
    gChip->trace = std::getenv("DM2Q_WLAN_TRACE") != nullptr;

    for (Types::U32 vector = 0; vector < SocMap::WLAN_MSI_COUNT; ++vector)
    {
        gChip->msiLines[vector] = Irq::Allocate(SocMap::WLAN_MSI_INTID_BASE + vector, "wlan-msi");
    }

    ResetChip();
    Glink::SetWpssFirmware(SubsystemPacket, SubsystemChannelOpened, nullptr);

    Types::Status status = Scm::AddPasSink(SubsystemEvent, nullptr);

    if (Types::IsOk(status)) status = Peripherals::AddDoorbellSink(SubsystemSignal, nullptr);
    if (!Types::IsOk(status)) return status;

    Mmio::Region region = {};
    region.base = SocMap::WLAN_BAR_BASE;
    region.size = SocMap::WLAN_BAR_SIZE;
    region.read = RegisterRead;
    region.write = RegisterWrite;
    region.name = "wlan";
    return Mmio::Register(region);
}

void Wlan::Shutdown()
{
    WlanDp::Shutdown();
    Glink::SetWpssFirmware(nullptr, nullptr, nullptr);
    Scm::RemovePasSink(SubsystemEvent, nullptr);
    Peripherals::RemoveDoorbellSink(SubsystemSignal, nullptr);
    delete gChip;
    gChip = nullptr;
}

void Wlan::Poll()
{
    if (!gChip || !gChip->linkUp) return;

    const Types::U64 now = Clock::GuestNanos();

    if (now - gChip->lastPoll < POLL_NANOS)
    {
        if (NetStack::Pending()) WlanDp::Service();

        return;
    }

    // An idle machine skips from one deadline to the next, so a poll can stand for many periods.
    const Types::U64 periods = (now - gChip->lastPoll) / POLL_NANOS;

    gChip->lastPoll = now;
    WlanCe::Service();
    WlanFw::Service(periods);
    WlanDp::Service();
}

Types::U64 Wlan::NextDeadlineNanos()
{
    if (!gChip || !gChip->linkUp) return NO_DEADLINE;

    Types::U64 periods = 0;

    if (!WlanFw::NextWork(periods)) return NO_DEADLINE;

    return gChip->lastPoll + (periods == 0 ? 1 : periods) * POLL_NANOS;
}

Types::U64 Wlan::IdleReachNanos(Types::U64 now, Types::U64 deadline)
{
    if (!gChip || !gChip->linkUp || deadline <= now) return deadline;

    const Types::U64 waited = NetStack::AwaitFrame(deadline - now < NETWORK_WAIT_NANOS ? deadline - now : NETWORK_WAIT_NANOS);

    return waited == 0 || waited >= deadline - now ? deadline : now + waited;
}
#else
Types::Status Wlan::Initialise()
{
    if (gChip) return Types::Status::Ok;

    const Types::Status status = Pcie::Initialise();

    if (!Types::IsOk(status)) return status;

    gChip = new Chip();
    gChip->trace = std::getenv("DM2Q_WLAN_TRACE") != nullptr;
    ResetChip();

    Pcie::Endpoint endpoint = {};
    endpoint.vendorId = VENDOR_ID;
    endpoint.deviceId = DEVICE_ID;
    endpoint.subsystemVendorId = VENDOR_ID;
    endpoint.subsystemId = DEVICE_ID;
    endpoint.revision = REVISION;
    endpoint.classCode = CLASS_CODE;
    endpoint.barBytes = BAR_BYTES;
    endpoint.read = BarRead;
    endpoint.write = BarWrite;
    endpoint.linkChange = LinkChange;
    Pcie::Attach(endpoint);
    return Types::Status::Ok;
}

void Wlan::Shutdown()
{
    WlanDp::Shutdown();
    Pcie::Shutdown();
    delete gChip;
    gChip = nullptr;
}

void Wlan::Poll()
{
    if (!gChip || !gChip->linkUp) return;

    Mhi::Service();
    WlanCe::Service();
    WlanFw::Service(1);
    WlanDp::Service();
}

Types::U64 Wlan::NextDeadlineNanos()
{
    return NO_DEADLINE;
}

Types::U64 Wlan::IdleReachNanos(Types::U64 now, Types::U64 deadline)
{
    return deadline;
}
#endif

void Wlan::SaveState(std::vector<Types::U8>& state)
{
    StateBlob::PutU32(state, STATE_VERSION);
#if defined(DM2Q_SOC_YUPIK)
    Glink::SaveWpssState(state);
    StateBlob::PutU64(state, gChip->lastPoll);
#else
    Pcie::SaveState(state);
    Mhi::SaveState(state);
#endif
    Qrtr::SaveState(state);
    WlanFw::SaveState(state);
    StateBlob::PutU32(state, gChip->linkUp ? 1 : 0);
    StateBlob::PutU64(state, gChip->registers.size());

    for (const auto& entry : gChip->registers)
    {
        StateBlob::PutU64(state, entry.first);
        StateBlob::PutU32(state, entry.second);
    }

    StateBlob::PutU64(state, gChip->targetRegisters.size());

    for (const auto& entry : gChip->targetRegisters)
    {
        StateBlob::PutU32(state, entry.first);
        StateBlob::PutU32(state, entry.second);
    }

    WlanCe::SaveState(state);
    WlanDp::SaveState(state);
}

bool Wlan::RestoreState(const Types::U8* state, Types::U64 length)
{
    StateBlob::Cursor cursor = StateBlob::Open(state, length);

    const Types::U32 version = StateBlob::GetU32(cursor);

#if defined(DM2Q_SOC_YUPIK)
    if (version < STATE_VERSION)
    {
        ResetChip();
        return true;
    }

    if (version != STATE_VERSION || !Glink::RestoreWpssState(cursor)) return false;

    gChip->lastPoll = StateBlob::GetU64(cursor);
#else
    if (version != STATE_VERSION && version != STATE_VERSION_WITHOUT_DATAPATH) return false;
    if (!Pcie::RestoreState(cursor) || !Mhi::RestoreState(cursor)) return false;
#endif
    if (!Qrtr::RestoreState(cursor)) return false;
    if (!WlanFw::RestoreState(cursor)) return false;

    gChip->linkUp = StateBlob::GetU32(cursor) != 0;
    gChip->registers.clear();

    const Types::U64 count = StateBlob::GetU64(cursor);

    for (Types::U64 index = 0; index < count && !cursor.failed; ++index)
    {
        const Types::U64 offset = StateBlob::GetU64(cursor);
        gChip->registers[offset] = StateBlob::GetU32(cursor);
    }

    gChip->targetRegisters.clear();

    const Types::U64 targetCount = StateBlob::GetU64(cursor);

    for (Types::U64 index = 0; index < targetCount && !cursor.failed; ++index)
    {
        const Types::U32 address = StateBlob::GetU32(cursor);
        gChip->targetRegisters[address] = StateBlob::GetU32(cursor);
    }

    if (cursor.failed || !WlanCe::RestoreState(cursor)) return false;
    if (version == STATE_VERSION) return WlanDp::RestoreState(cursor);

    WlanDp::Reset(TargetRegister, SignalMsi, nullptr);
    return true;
}
