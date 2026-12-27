#pragma once

#include "Types.hpp"

#include <vector>

namespace Wlan
{
    static constexpr Types::U16 VENDOR_ID = 0x17CB;
    static constexpr Types::U16 DEVICE_ID = 0x1103;
    static constexpr Types::U8 REVISION = 0x01;
    static constexpr Types::U32 CLASS_CODE = 0x028000;
    static constexpr Types::U64 BAR_BYTES = 0x200000;

    static constexpr Types::U64 MHI_CHDB_OFFSET = 0x400;
    static constexpr Types::U64 MHI_ERDB_OFFSET = 0x800;
    static constexpr Types::U64 MHI_BHI_OFFSET = 0x100;
    static constexpr Types::U64 MHI_BHIE_OFFSET = 0x300;
    static constexpr Types::U32 MHI_CHANNELS = 128;
    static constexpr Types::U32 MHI_EVENT_RINGS = 3;
    static constexpr Types::U32 IPCR_OUTBOUND_CHANNEL = 20;
    static constexpr Types::U32 IPCR_INBOUND_CHANNEL = 21;
    static constexpr Types::U32 QRTR_NODE = 7;
#if defined(DM2Q_SOC_YUPIK)
    // WCN6750: registers on the SoC's own bus, firmware in the WPSS subsystem, QRTR over that subsystem's GLINK edge.
    static constexpr Types::U32 REGION_COUNT = 1;
    // The instance icnss2 looks up for this chip (icnss_register_fw_service).
    static constexpr Types::U32 WLFW_INSTANCE = 3;
    // The host maps three fixed windows (hal_get_window_address_6750); everything below them is direct.
    static constexpr Types::U64 UMAC_WINDOW_OFFSET = 0x80000;
    static constexpr Types::U32 UMAC_WINDOW_ADDRESS = 0xA00000;
    static constexpr Types::U64 CE_WINDOW_OFFSET = 0x100000;
    static constexpr Types::U32 CE_WINDOW_ADDRESS = 0x1B80000;
    static constexpr Types::U64 CMEM_WINDOW_OFFSET = 0x180000;
    static constexpr Types::U32 CMEM_WINDOW_ADDRESS = 0x100000;
    static constexpr Types::U64 WINDOW_BYTES = 0x80000;
    // hal_set_one_shadow_config of the same driver.
    static constexpr Types::U64 SHADOW_OFFSET = 0x504;
    static constexpr Types::U32 SHADOW_COUNT = 36;
#else
    static constexpr Types::U32 REGION_COUNT = 6;
    static constexpr Types::U32 WLFW_INSTANCE = 1;
    static constexpr Types::U64 SOC_HW_VERSION_OFFSET = 0x224;
    static constexpr Types::U32 SOC_HW_VERSION = 0x40190210;
    static constexpr Types::U64 WINDOW_OFFSET = 0x310C;
    static constexpr Types::U32 WINDOW_MASK = 0x3F;
    static constexpr Types::U32 WINDOW_SHIFT = 19;
    static constexpr Types::U64 WINDOW_START = 0x80000;
    static constexpr Types::U64 WINDOW_BYTES = 0x80000;
    static constexpr Types::U64 SHADOW_OFFSET = 0x8FC;
    static constexpr Types::U32 SHADOW_COUNT = 40;
    static constexpr Types::U32 UMAC_WAKE_ADDRESS = 0x1E04040;
    static constexpr Types::U32 UMAC_AWAKE = 2;
#endif

    static constexpr Types::U64 NO_DEADLINE = ~0ull;

    Types::Status Initialise();
    void Shutdown();
    void Poll();
    // The guest time of the next thing the chip has to do by itself, for a machine that is about to skip its idle time.
    Types::U64 NextDeadlineNanos();
    // How far an idle machine may skip from now, after waiting for the network if the guest is in an exchange with it.
    Types::U64 IdleReachNanos(Types::U64 now, Types::U64 deadline);
    void SaveState(std::vector<Types::U8>& state);
    bool RestoreState(const Types::U8* state, Types::U64 length);
}
