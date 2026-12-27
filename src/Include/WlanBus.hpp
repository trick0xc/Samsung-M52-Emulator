#pragma once

#include "Types.hpp"

// How the Wi-Fi chip reaches guest memory. The S23's chip sits on PCIe and masters guest physical addresses; the M52's is part
// of the SoC, and what its driver hands it are addresses of its SMMU stream.
namespace WlanBus
{
#if defined(DM2Q_SOC_YUPIK)
    static constexpr bool TRANSLATED = true;
#else
    static constexpr bool TRANSLATED = false;
#endif
    static constexpr Types::U32 STREAM_ID = 0x1C00;

    bool Read(Types::U64 address, void* destination, Types::U64 length);
    bool Write(Types::U64 address, const void* source, Types::U64 length);
}
