#pragma once

#include "Types.hpp"

namespace Pdc
{
#if defined(DM2Q_SOC_YUPIK)
    static constexpr Types::U32 PIN_COUNT = 168u;
#else
    static constexpr Types::U32 PIN_COUNT = 143u;
#endif
    static constexpr Types::U32 ENABLE_WORDS = (PIN_COUNT + 31u) / 32u;

    // The GIC SPI a PDC pin raises.
    Types::U32 PinSpi(Types::U32 pin);

    struct SavedState
    {
        Types::U32 enable[ENABLE_WORDS];
        Types::U32 config[PIN_COUNT];
        bool levels[PIN_COUNT];
        bool connected[PIN_COUNT];
    };

    Types::Status Initialise();
    void Shutdown();
    void SetInput(Types::U32 pin, bool level);
    void SaveState(SavedState& destination);
    bool RestoreState(const SavedState& source);
}
