#pragma once

#include "Types.hpp"

namespace Refgen
{
#if defined(DM2Q_SOC_YUPIK)
    static constexpr Types::U32 INSTANCE_COUNT = 1; // refgen-regulator@88e7000
#else
    static constexpr Types::U32 INSTANCE_COUNT = 3;
#endif
    static constexpr Types::U64 BLOCK_SIZE = 0x1000;
    static constexpr Types::U32 REGISTER_WORDS = static_cast<Types::U32>(BLOCK_SIZE / 4);
    static constexpr Types::U64 STATUS_OFFSET = 0x44;
    static constexpr Types::U32 STATUS_READY = 1u << 7;

    struct SavedState
    {
        Types::U32 regs[INSTANCE_COUNT][REGISTER_WORDS];
    };

    Types::Status Initialise();
    void Shutdown();

    Types::U32 RegionCount();
    Types::GuestPhys InstanceBase(Types::U32 instance);

    void SaveState(SavedState& destination);
    bool RestoreState(const SavedState& source);
}
