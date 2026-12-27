#pragma once

#include "Types.hpp"

namespace Clock
{
    enum class Mode
    {
        InstructionDriven,
        WallClock
    };

    struct Config
    {
        Mode mode;
        Types::U64 virtualCpuHz;
        Types::U32 ipcNumerator;
        Types::U32 ipcDenominator;
    };

    static constexpr Types::U64 CNTFRQ_HZ = 19200000;
    static constexpr Types::U64 MAX_SKIP_NANOS = 60ULL * 1000000000ULL;

    struct SavedState
    {
        Types::U64 instructionsRetired;
        Types::U64 skippedNanos;
        Types::U64 nanosNumerator;
        Types::U64 nanosDenominator;
        Types::U64 counterNumerator;
        Types::U64 counterDenominator;
        Types::U32 mode;
        Types::U32 reserved;
    };

    Config DefaultConfig();

    Types::Status Initialise(const Config& config);
    void Shutdown();

    using CounterSource = Types::U64 (*)();

    Types::U64 GuestNanos();
    Types::U64 CounterValue();
    void SetCounterSource(CounterSource source);

    void AdvanceInstructions(Types::U64 retired);
    Types::U64 SkipTo(Types::U64 targetNanos);
    Types::U64 SkippedNanos();
    Types::U64* RetiredCounterStorage();

    void SelectCore(Types::U32 coreIndex);
    void ParkCore(Types::U32 coreIndex);
    Types::U32 ActiveCore();

    // Parallel rounds: the scheduler thread brackets a round, each worker enters with the core it runs.
    void BeginParallelRound();
    void EndParallelRound();
    void EnterWorker(Types::U32 coreIndex, Types::U64 floor);
    void LeaveWorker();
    // Brings a core that is not running up to the time of the furthest other one, and returns that time.
    Types::U64 AlignCore(Types::U32 coreIndex);
    Types::U64 CorePosition(Types::U32 coreIndex);
    Types::U64 ElapsedInstructions();
    // The smallest ElapsedInstructions() at which GuestNanos() reaches nanos, so a hot loop can compare instruction counts
    // instead of converting the count to nanoseconds after every instruction. NO_RETIRED_THRESHOLD when the clock is not
    // instruction driven (wall clock, or not initialised): the caller then has to keep asking GuestNanos().
    static constexpr Types::U64 NO_RETIRED_THRESHOLD = ~0ULL;
    Types::U64 RetiredAtNanos(Types::U64 nanos);

    Types::U64 HostNanos();
    Types::U32 AchievedRatioPerMille();

    Mode CurrentMode();

    bool SaveState(SavedState& state);
    bool RestoreState(const SavedState& state);
}
