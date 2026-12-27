#pragma once

#include "Types.hpp"
#include "CpuState.hpp"

namespace Haven
{
    // Haven, Qualcomm's hypervisor on lahaina-generation SoCs, as the M52's kernel calls it. Only the
    // yupik board has one; on kalama Service() claims nothing.
#if defined(DM2Q_SOC_YUPIK)
    static constexpr bool PRESENT = true;
#else
    static constexpr bool PRESENT = false;
#endif

    // The virtual watchdog the hh-watchdog driver drives: SMCCC fast 32-bit calls with owner 6 (vendor
    // specific hypervisor), issued with SMC #0, function id in x0 and the result in x0 (0 is
    // HH_ERROR_OK in the kernel's include/linux/haven/hh_errno.h).
    static constexpr Types::U32 WDT_CONTROL = 0x86000005u;
    static constexpr Types::U32 WDT_STATUS = 0x86000006u;
    static constexpr Types::U32 WDT_PET = 0x86000007u;
    static constexpr Types::U32 WDT_SET_TIME = 0x86000008u;
    static constexpr Types::U32 WDT_KEEP = 0xFFFFu;
    static constexpr Types::U64 ERROR_OK = 0;

    void Reset();
    bool Service(CpuState::Core& core);
}
