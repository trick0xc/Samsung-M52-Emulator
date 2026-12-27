#include "Haven.hpp"

#include "Log.hpp"

namespace
{
    struct Watchdog
    {
        Types::U32 barkMs;
        Types::U32 biteMs;
        bool enabled;
        Types::U64 pets;
    };

    Watchdog gWatchdog;
}

void Haven::Reset()
{
    gWatchdog = {};
}

bool Haven::Service(CpuState::Core& core)
{
    if (!Haven::PRESENT) return false;

    const Types::U32 function = static_cast<Types::U32>(core.x[0]);

    if (function == Haven::WDT_SET_TIME)
    {
        // x1 is the bark time and x2 the bite time, in milliseconds; 0xffff leaves one unchanged.
        const Types::U32 bark = static_cast<Types::U32>(core.x[1]) & 0xFFFFu;
        const Types::U32 bite = static_cast<Types::U32>(core.x[2]) & 0xFFFFu;

        if (bark != Haven::WDT_KEEP) gWatchdog.barkMs = bark;
        if (bite != Haven::WDT_KEEP) gWatchdog.biteMs = bite;
        LOG_DEBUG(Log::Category::Smc, "haven: core %u watchdog set time bark=%u ms bite=%u ms", core.coreIndex,
                  gWatchdog.barkMs, gWatchdog.biteMs);
        core.x[0] = Haven::ERROR_OK;
        return true;
    }

    if (function == Haven::WDT_PET)
    {
        // The pet (hh_reset_wdt). The emulator does not count down to a bark: guest time on the
        // interpreter runs far slower than the 11 s bark, so a missed pet is not modelled.
        gWatchdog.pets = gWatchdog.pets + 1;
        if (gWatchdog.pets == 1) LOG_DEBUG(Log::Category::Smc, "haven: core %u first watchdog pet", core.coreIndex);
        core.x[0] = Haven::ERROR_OK;
        return true;
    }

    if (function == Haven::WDT_CONTROL)
    {
        // x1 is 3 to enable and 2 to disable (the driver's hh_enable_wdt and hh_disable_wdt).
        const Types::U32 control = static_cast<Types::U32>(core.x[1]);
        if (control != 3u && control != 2u) return false;

        gWatchdog.enabled = control == 3u;
        LOG_DEBUG(Log::Category::Smc, "haven: core %u watchdog %s", core.coreIndex, gWatchdog.enabled ? "enabled" : "disabled");
        core.x[0] = Haven::ERROR_OK;
        return true;
    }

    return false;
}
