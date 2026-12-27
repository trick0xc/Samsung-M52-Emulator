#pragma once

#include "CpuState.hpp"
#include "Interpreter.hpp"
#include "Types.hpp"

// AArch32 user mode (EL0) on the interpreter backend, as on a core that implements AArch32 at
// EL0 only. An ERET from EL1 whose SPSR selects AArch32 user mode hands the core to the ARM32
// interpreter; the exceptions it takes go back to AArch64 EL1 through the lower-EL AArch32
// vectors. The HVF backend has its own bridge (Platform/Arm32Hvf.cpp) because Apple CPUs have no
// AArch32 at all.
namespace Aarch32
{
    void Reset();

    bool Active(Types::U32 coreIndex);

    // Loads the AArch32 view of the registers for an ERET to SPSR and ELR. Unsupported when the
    // saved state does not describe AArch32 user mode.
    Types::Status Enter(CpuState::Core& core, Types::U64 spsr, Types::U64 elr);

    // Runs one AArch32 instruction, or takes the interrupt or exception that stops it.
    Types::Status Step(CpuState::Core& core);
    // As Interpreter::RunBurst, for a core that is in AArch32.
    Interpreter::Burst RunBurst(CpuState::Core& core, Types::U64 budget);

    // Ends AArch32 execution for an exception: writes the AArch32 registers back into the AArch64
    // view and returns what the exception saves in SPSR_EL1 and ELR_EL1.
    void Leave(CpuState::Core& core, Types::U64& savedState, Types::U64& returnAddress);

    Types::U64 InstructionsRetired(Types::U32 coreIndex);

    // Forgets cached instruction translations before the core runs again: while it waited, other
    // cores may have changed the page tables and invalidated TLBs by broadcast.
    void Resume(Types::U32 coreIndex);

    // What a core has while it runs AArch32 code and its AArch64 registers do not show, for snapshots.
    struct SavedState
    {
        Types::U32 active;
        Types::U32 r[16];
        Types::U32 cpsr;
        Types::U32 tls;
        Types::U32 fpscr;
        Types::U32 floatingEnabled;
        Types::U32 reserved;
        Types::U64 d[32];
        Types::U64 retired;
    };

    void SaveState(Types::U32 coreIndex, SavedState& destination);
    void RestoreState(Types::U32 coreIndex, const SavedState& source);
}
