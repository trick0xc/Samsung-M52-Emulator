#include "Aarch32.hpp"

#include "Arm32.hpp"
#include "Clock.hpp"
#include "Exception.hpp"
#include "Log.hpp"
#include "SysReg.hpp"

#include <atomic>

static constexpr Types::U64 USER_MODE = 0x10;
static constexpr Types::U64 MODE_MASK = 0x1F;
static constexpr Types::U32 THUMB_BIT = 1U << 5;
static constexpr Types::U32 CPSR_A_SHIFT = 8;
static constexpr Types::U32 CPSR_I_SHIFT = 7;
static constexpr Types::U32 CPSR_F_SHIFT = 6;
static constexpr Types::U8 DAIF_A = 0x04;
static constexpr Types::U8 DAIF_I = 0x02;
static constexpr Types::U8 DAIF_F = 0x01;
static constexpr Types::U32 FPCR_MASK = 0x07F79F00;
static constexpr Types::U32 FPSR_MASK = 0xF800009F;
static constexpr Types::U32 FPEN_SHIFT = 20;
static constexpr Types::U64 FPEN_ENABLED = 3;
static constexpr Types::U32 FLOATING_REGISTERS = 16;
static constexpr Types::U32 GENERAL_REGISTERS = 15;

static constexpr Types::U32 ESR_EC_SHIFT = 26;
static constexpr Types::U64 ESR_IL = Types::U64(1) << 25;
static constexpr Types::U64 EC_UNKNOWN = 0x00;
static constexpr Types::U64 EC_SIMD_FP_ACCESS = 0x07;
static constexpr Types::U64 EC_SVC32 = 0x11;
static constexpr Types::U64 EC_INSTRUCTION_ABORT_LOWER = 0x20;
static constexpr Types::U64 EC_DATA_ABORT_LOWER = 0x24;
static constexpr Types::U64 ISS_WNR = 1U << 6;
static constexpr Types::U64 ISS_FP_CV = Types::U64(1) << 24;
static constexpr Types::U64 ISS_FP_COND_ALWAYS = Types::U64(0xE) << 20;
static constexpr Types::U64 ISS_FP_COPROC10 = 10;
static constexpr Types::U32 UNDEFINED_REPORT_LIMIT = 16;

static Arm32::State gState[Types::NUM_CORES];
static std::atomic<bool> gActive[Types::NUM_CORES];
static std::atomic<Types::U32> gUndefinedReports{0};

static Types::U32 Slot(const CpuState::Core& core)
{
    return core.coreIndex < Types::NUM_CORES ? core.coreIndex : 0;
}

void Aarch32::Reset()
{
    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        Arm32::Reset(gState[index]);
        gActive[index].store(false, std::memory_order_relaxed);
    }
    gUndefinedReports.store(0, std::memory_order_relaxed);
}

bool Aarch32::Active(Types::U32 coreIndex)
{
    return coreIndex < Types::NUM_CORES && gActive[coreIndex].load(std::memory_order_relaxed);
}

Types::Status Aarch32::Enter(CpuState::Core& core, Types::U64 spsr, Types::U64 elr)
{
    if (core.coreIndex >= Types::NUM_CORES || (spsr & MODE_MASK) != USER_MODE) return Types::Status::Unsupported;

    Arm32::State& state = gState[Slot(core)];
    const Types::U32 cpsr = static_cast<Types::U32>(spsr);

    // R0-R14 of user mode are the low halves of X0-X14; D0-D31 overlay V0-V15.
    for (Types::U32 index = 0; index < GENERAL_REGISTERS; ++index) state.r[index] = static_cast<Types::U32>(core.x[index]);
    for (Types::U32 index = 0; index < FLOATING_REGISTERS; ++index)
    {
        state.d[index * 2] = core.v[index].lo;
        state.d[index * 2 + 1] = core.v[index].hi;
    }

    state.cpsr = cpsr;
    state.r[15] = static_cast<Types::U32>(elr) & ((cpsr & THUMB_BIT) != 0 ? ~1U : ~3U);
    state.fpscr = (core.fpcr & FPCR_MASK) | (core.fpsr & FPSR_MASK);
    state.floatingEnabled = ((SysReg::ReadStored(Slot(core), SysReg::PackEncoding(3, 0, 1, 0, 2)) >> FPEN_SHIFT) & 3) == FPEN_ENABLED;
    state.tls = static_cast<Types::U32>(SysReg::ReadStored(Slot(core), SysReg::PackEncoding(3, 3, 13, 0, 3)));
    state.exclusiveBytes = 0;
    state.fetchWindow.valid = false;
    state.physicalBus = false;

    core.currentEl = 0;
    core.spSel = 0;
    core.pc = state.r[15];
    // User mode cannot change its interrupt masks, so they hold for the whole AArch32 run.
    core.daif = static_cast<Types::U8>((((cpsr >> CPSR_A_SHIFT) & 1) != 0 ? DAIF_A : 0) |
                                       (((cpsr >> CPSR_I_SHIFT) & 1) != 0 ? DAIF_I : 0) |
                                       (((cpsr >> CPSR_F_SHIFT) & 1) != 0 ? DAIF_F : 0));

    gActive[Slot(core)].store(true, std::memory_order_relaxed);
    return Types::Status::Ok;
}

void Aarch32::Leave(CpuState::Core& core, Types::U64& savedState, Types::U64& returnAddress)
{
    Arm32::State& state = gState[Slot(core)];

    gActive[Slot(core)].store(false, std::memory_order_relaxed);

    // The architecture leaves the top halves of X0-X14 unknown after AArch32; they read as zero.
    for (Types::U32 index = 0; index < GENERAL_REGISTERS; ++index) core.x[index] = state.r[index];
    for (Types::U32 index = 0; index < FLOATING_REGISTERS; ++index)
    {
        core.v[index].lo = state.d[index * 2];
        core.v[index].hi = state.d[index * 2 + 1];
    }

    core.fpcr = state.fpscr & FPCR_MASK;
    core.fpsr = state.fpscr & FPSR_MASK;
    core.pc = state.r[15];
    state.exclusiveBytes = 0;
    state.fetchWindow.valid = false;

    savedState = state.cpsr;
    returnAddress = state.r[15];
}

static Types::U64 Syndrome(const Arm32::State& state, Arm32::Result result)
{
    const Types::U64 length = state.instructionBytes == 4 ? ESR_IL : 0;

    switch (result)
    {
    case Arm32::Result::SupervisorCall:
        return (EC_SVC32 << ESR_EC_SHIFT) | length | (state.immediate & 0xFFFF);
    case Arm32::Result::FloatingTrap:
        return (EC_SIMD_FP_ACCESS << ESR_EC_SHIFT) | ESR_IL | ISS_FP_CV | ISS_FP_COND_ALWAYS | ISS_FP_COPROC10;
    case Arm32::Result::MemoryFault:
    {
        const bool fetch = state.fault.accessType == Types::AccessType::Execute;
        const Types::U64 ec = fetch ? EC_INSTRUCTION_ABORT_LOWER : EC_DATA_ABORT_LOWER;
        const Types::U64 write = state.fault.accessType == Types::AccessType::Write ? ISS_WNR : 0;
        // IL is 1 for aborts that carry no instruction syndrome, as these do not.
        return (ec << ESR_EC_SHIFT) | ESR_IL | state.fault.faultStatusCode | write;
    }
    default:
        return (EC_UNKNOWN << ESR_EC_SHIFT) | ESR_IL;
    }
}

Types::Status Aarch32::Step(CpuState::Core& core)
{
    if (Exception::HasPendingInterrupt(core))
    {
        Exception::DeliverPending(core);
        return Types::Status::Ok;
    }

    Arm32::State& state = gState[Slot(core)];
    const Arm32::Result result = Arm32::Step(state, core);

    core.pc = state.r[15];

    if (result == Arm32::Result::Continue)
    {
        core.instructionsRetired += 1;
        Clock::AdvanceInstructions(1);
        return Types::Status::Ok;
    }

    if (result == Arm32::Result::Undefined && gUndefinedReports.fetch_add(1, std::memory_order_relaxed) < UNDEFINED_REPORT_LIMIT)
        LOG_WARN(Log::Category::Cpu, "aarch32: core %u undefined instruction 0x%08x at 0x%08x cpsr=0x%08x delivered to the guest",
                 core.coreIndex, state.instruction, state.r[15], state.cpsr);

    // A supervisor call retires; a fault or undefined instruction leaves r15 on the instruction.
    if (result == Arm32::Result::SupervisorCall)
    {
        core.instructionsRetired += 1;
        Clock::AdvanceInstructions(1);
    }

    Exception::RaiseFromAarch32(core, Exception::Kind::Synchronous, Syndrome(state, result), state.fault.address);
    return Types::Status::Ok;
}

void Aarch32::Resume(Types::U32 coreIndex)
{
    if (coreIndex < Types::NUM_CORES) gState[coreIndex].fetchWindow.valid = false;
}

Types::U64 Aarch32::InstructionsRetired(Types::U32 coreIndex)
{
    return coreIndex < Types::NUM_CORES ? gState[coreIndex].retired : 0;
}
