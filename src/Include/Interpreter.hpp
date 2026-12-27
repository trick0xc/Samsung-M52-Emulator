#pragma once

#include "Types.hpp"
#include "CpuState.hpp"
#include "Decoder.hpp"

namespace Interpreter
{
    Types::Status Initialise();
    void Shutdown();
    void SetWriteWatch(Types::U64 address);

    Types::Status Step(CpuState::Core& core);

    struct Burst
    {
        Types::U64 steps;
        Types::U64 lastPc;
        Types::U64 furthestPc;
        Types::Status status;
    };

    // Step repeated up to "budget" times, stopping after the first instruction that needs the caller's attention.
    Burst RunBurst(CpuState::Core& core, Types::U64 budget);

    Types::Status Execute(CpuState::Core& core, const Decoder::Instruction& instruction);

    // Runs one A64 SIMD data-processing encoding on core.v, without touching the PC. The ARM32 interpreter uses it for the
    // operations the two instruction sets share.
    bool ExecuteVector(CpuState::Core& core, Types::U32 raw);

    Types::U64 InstructionsExecuted(const CpuState::Core& core);

    // Clears the exclusive reservations a store by other code (the ARM32 interpreter) overlaps,
    // as a store by an AArch64 core does.
    void NoteStore(Types::U64 address, Types::U64 bytes);

    // Whether there is any reservation NoteStore could break now, so that no store may go without it.
    bool ReservationsHeld();

    void ClearExclusiveMonitor(CpuState::Core& core);

    bool HasExclusiveMonitor(const CpuState::Core& core);

    Types::U64 SystemSequence();

    // What translated code calls for an operation it has no code for (Translator::Create).
    using RegisterHelper = Types::U32 (*)(CpuState::Core* core, const Decoder::Instruction* instruction, Types::U64 pc);
    RegisterHelper HelperFor(Decoder::Op op);

    // Tells the interpreter that guest cores will run on several host threads at once. Call it before the first of them starts.
    void SetParallel(bool enabled);
    bool Parallel();
    bool WriteAdvancesSystemSequence(Types::U32 raw);

    struct SavedState
    {
        Types::U64 exclusiveAddress[Types::NUM_CORES];
        Types::U64 exclusiveSize[Types::NUM_CORES];
        Types::U8 exclusiveValid[Types::NUM_CORES];
        Types::U64 systemSequence;
        Types::U64 tagSeed;
    };

    void SaveState(SavedState& state);
    void RestoreState(const SavedState& state);
}
