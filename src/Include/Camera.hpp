#pragma once

#include "StateBlob.hpp"
#include "Types.hpp"

#include <vector>

namespace Camera
{
#if defined(DM2Q_SOC_YUPIK)
    static constexpr Types::U32 CDM_HW_VERSION = 0x10000000u; // cam170-cpas-cdm0
#else
    static constexpr Types::U32 CDM_HW_VERSION = 0x20010000u;
#endif

    Types::Status Initialise();
    void Shutdown();
    bool IsRegistered();
    Types::U32 RegionCount();
    Types::U32 ReadRegister(Types::GuestPhys address);
    void Poll();

    void SaveState(std::vector<Types::U8>& state);
    bool RestoreState(const Types::U8* state, Types::U64 length);
}
