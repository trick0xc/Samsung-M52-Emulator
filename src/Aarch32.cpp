#include "Aarch32.hpp"

#include "Arm32.hpp"
#include "Arm32Translator.hpp"
#include "Clock.hpp"
#include "Exception.hpp"
#include "Log.hpp"
#include "SysReg.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

struct alignas(64) CoreState32 : Arm32Translator::Frame
{
};

struct alignas(64) CoreActive32
{
    std::atomic<bool> value;
};

static CoreState32 gState[Types::NUM_CORES];
static CoreActive32 gActive[Types::NUM_CORES];
static std::atomic<Types::U32> gUndefinedReports{0};

static Types::U32 Slot(const CpuState::Core& core)
{
    return core.coreIndex < Types::NUM_CORES ? core.coreIndex : 0;
}

void Aarch32::Reset()
{
    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        Arm32::Reset(gState[index].state);
        gActive[index].value.store(false, std::memory_order_relaxed);
    }
    gUndefinedReports.store(0, std::memory_order_relaxed);
}

bool Aarch32::Active(Types::U32 coreIndex)
{
    return coreIndex < Types::NUM_CORES && gActive[coreIndex].value.load(std::memory_order_relaxed);
}

Types::Status Aarch32::Enter(CpuState::Core& core, Types::U64 spsr, Types::U64 elr)
{
    if (core.coreIndex >= Types::NUM_CORES || (spsr & MODE_MASK) != USER_MODE) return Types::Status::Unsupported;

    Arm32::State& state = gState[Slot(core)].state;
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

    gActive[Slot(core)].value.store(true, std::memory_order_relaxed);
    return Types::Status::Ok;
}

void Aarch32::Leave(CpuState::Core& core, Types::U64& savedState, Types::U64& returnAddress)
{
    Arm32::State& state = gState[Slot(core)].state;

    gActive[Slot(core)].value.store(false, std::memory_order_relaxed);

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

void Aarch32::SaveState(Types::U32 coreIndex, Aarch32::SavedState& destination)
{
    const Arm32::State& state = gState[coreIndex].state;

    destination = {};
    destination.active = Active(coreIndex) ? 1u : 0u;
    std::memcpy(destination.r, state.r, sizeof(destination.r));
    std::memcpy(destination.d, state.d, sizeof(destination.d));
    destination.cpsr = state.cpsr;
    destination.tls = state.tls;
    destination.fpscr = state.fpscr;
    destination.floatingEnabled = state.floatingEnabled ? 1u : 0u;
    destination.retired = state.retired;
}

void Aarch32::RestoreState(Types::U32 coreIndex, const Aarch32::SavedState& source)
{
    Arm32::State& state = gState[coreIndex].state;

    // No exclusive reservation and no cached translation survive: the guest retries the first, and the second is looked up again.
    Arm32::Reset(state);
    std::memcpy(state.r, source.r, sizeof(state.r));
    std::memcpy(state.d, source.d, sizeof(state.d));
    state.cpsr = source.cpsr;
    state.tls = source.tls;
    state.fpscr = source.fpscr;
    state.floatingEnabled = source.floatingEnabled != 0;
    state.retired = source.retired;
    gActive[coreIndex].value.store(source.active != 0, std::memory_order_relaxed);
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

// What a result other than Continue does to the core.
static void Finish(CpuState::Core& core, Arm32::State& state, Arm32::Result result)
{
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
}

Types::Status Aarch32::Step(CpuState::Core& core)
{
    if (Exception::HasPendingInterrupt(core))
    {
        Exception::DeliverPending(core);
        return Types::Status::Ok;
    }

    Arm32::State& state = gState[Slot(core)].state;
    const Arm32::Result result = Arm32::Step(state, core);

    core.pc = state.r[15];

    if (result == Arm32::Result::Continue)
    {
        core.instructionsRetired += 1;
        Clock::AdvanceInstructions(1);
        return Types::Status::Ok;
    }

    Finish(core, state, result);

    return Types::Status::Ok;
}

// DM2Q_TRANSLATE_STATS=1: how far translated code gets, and what the interpreter still does, printed by every thread that ends.
// Any other value leaves out the instructions one by one, which take longer to count than to run.
struct TranslateStats32
{
    const char* const wanted = std::getenv("DM2Q_TRANSLATE_STATS");
    const bool enabled = wanted != nullptr;
    const bool detailed = enabled && wanted[0] == '1';
    Types::U64 runs = 0;
    Types::U64 translated = 0;
    Types::U64 interpreted = 0;
    // Host time in Aarch32::RunBurst.
    Types::U64 nanos = 0;
    Arm32Translator::Counts stops;
    Arm32Translator::Counts single;
    Arm32Translator::Counts helped;

    static void Print(const char* title, const Arm32Translator::Counts& counts)
    {
        for (const auto& [word, count] : counts)
        {
            if (count >= 1000)
            {
                std::printf("translate32: %s %llu %s %08x\n", title, static_cast<unsigned long long>(count), (word >> 32) != 0 ? "thumb" : "arm",
                            static_cast<Types::U32>(word));
            }
        }
    }

    ~TranslateStats32()
    {
        if (!enabled || runs + interpreted == 0) return;

        std::printf("translate32: %llu runs, %llu instructions translated, %llu interpreted, %.3f s, %.1f M instructions/s\n",
                    static_cast<unsigned long long>(runs), static_cast<unsigned long long>(translated), static_cast<unsigned long long>(interpreted),
                    static_cast<double>(nanos) / 1e9, static_cast<double>(translated + interpreted) * 1e3 / static_cast<double>(nanos + 1u));
        Print("stopped-at", stops);
        Print("interpreted", single);
        Print("helped", helped);
    }

    void NoteInterpreted(const Arm32::State& state, bool thumb, bool stopped)
    {
        const Types::U64 word = state.instruction | (Types::U64(thumb ? 1 : 0) << 32);

        ++interpreted;
        if (detailed) ++(stopped ? stops : single)[word];
    }
};

static thread_local TranslateStats32 translateStats32;

// Adds the time it lives to the statistics, when they are wanted.
class BurstTimer
{
public:
    explicit BurstTimer(bool wanted) : enabled(wanted)
    {
        if (__builtin_expect(enabled, 0)) began = std::chrono::steady_clock::now();
    }

    ~BurstTimer()
    {
        if (__builtin_expect(enabled, 0)) translateStats32.nanos += static_cast<Types::U64>((std::chrono::steady_clock::now() - began).count());
    }

    BurstTimer(const BurstTimer&) = delete;
    BurstTimer& operator=(const BurstTimer&) = delete;

private:
    const bool enabled;
    std::chrono::steady_clock::time_point began;
};

struct ThreadTranslator32
{
    Arm32Translator::Cache* cache = nullptr;
    bool prepared = false;

    ~ThreadTranslator32() { Arm32Translator::Destroy(cache); }
};

static thread_local ThreadTranslator32 threadTranslator32;

// The translated A32 and T32 code of this thread, or null when the core has to be interpreted now. DM2Q_NO_TRANSLATE=1 turns it
// off, as it does for A64, and DM2Q_NO_TRANSLATE32=1 only this one.
static Arm32Translator::Cache* TranslatorFor(const CpuState::Core& core)
{
    ThreadTranslator32& mine = threadTranslator32;

    if (!mine.prepared)
    {
        mine.prepared = true;

        if (std::getenv("DM2Q_NO_TRANSLATE") == nullptr && std::getenv("DM2Q_NO_TRANSLATE32") == nullptr)
        {
            mine.cache = Arm32Translator::Create(Interpreter::Parallel(), translateStats32.detailed ? &translateStats32.helped : nullptr);
        }
    }

    return mine.cache != nullptr && Mmu::FastAccessPlain(core.coreIndex) ? mine.cache : nullptr;
}

// Whether the fetch window is on the code at r15, after opening it when it was not. A fault is for Arm32::Step to find.
static bool CodeAtHand(Arm32::State& state, CpuState::Core& core)
{
    const Types::U32 pc = state.r[15];

    if ((pc & ((state.cpsr & THUMB_BIT) != 0 ? 1u : 3u)) != 0) return false;
    if (state.fetchWindow.valid && state.fetchWindow.page == (pc >> Types::PAGE_SHIFT)) return true;

    Mmu::FaultInfo fault = {};

    return Mmu::OpenFetchWindow(core, pc, state.fetchWindow, fault) && state.fetchWindow.valid;
}

Interpreter::Burst Aarch32::RunBurst(CpuState::Core& core, Types::U64 budget)
{
    Arm32Translator::Frame& frame = gState[Slot(core)];
    Arm32::State& state = frame.state;
    Arm32Translator::Cache* const translator = TranslatorFor(core);
    const bool collect = translateStats32.enabled;
    const BurstTimer timer(collect);
    // The translated code met an instruction that is the interpreter's.
    bool interpretNext = false;
    // Interpreting code that has not run often enough: no use in looking again before it goes somewhere else.
    bool cold = false;
    const Types::U32* const signals = reinterpret_cast<const Types::U32*>(Exception::Signals(core.coreIndex).pendingIrq);
    std::atomic<Types::U64>& clock = *reinterpret_cast<std::atomic<Types::U64>*>(Clock::RetiredCounterStorage());
    Interpreter::Burst burst = {0, core.pc, core.pc, Types::Status::Ok};

    while (burst.steps < budget)
    {
        const Types::U32 raised = __atomic_load_n(signals, __ATOMIC_ACQUIRE) & Exception::SIGNAL_WORD_MASK;

        if (raised != 0)
        {
            // The attention flag is for the caller; so is an interrupt this core takes now.
            if (Exception::Attention(core.coreIndex) || Exception::HasPendingInterrupt(core)) break;
        }

        if (translator != nullptr && !interpretNext && !cold && CodeAtHand(state, core))
        {
            const Types::U32 offset = state.r[15] & static_cast<Types::U32>(Types::PAGE_MASK);
            Arm32Translator::Request request = {};

            request.location = state.fetchWindow.host + offset;
            request.available = static_cast<Types::U32>(Types::PAGE_SIZE) - offset;
            request.budget = static_cast<Types::U32>(std::min<Types::U64>(budget - burst.steps, 0x7FFFFFFFu));
            request.signals = signals;
            // An interrupt seen above does not concern the core as it stands, and nothing in a block changes that.
            request.signalMask = Exception::SIGNAL_WORD_MASK & ~raised;
            // Emitted stores do not break the other cores' reservations.
            request.withoutStores = Interpreter::ReservationsHeld();

            const Arm32Translator::Run run = Arm32Translator::Execute(*translator, frame, core, request);

            if (run.done != 0)
            {
                core.pc = state.r[15];
                interpretNext = run.interpret;
                burst.steps += run.done;
                burst.lastPc = run.lastPc;
                if (burst.lastPc > burst.furthestPc) burst.furthestPc = burst.lastPc;
                core.instructionsRetired += run.done;
                clock.store(clock.load(std::memory_order_relaxed) + run.done, std::memory_order_relaxed);

                if (__builtin_expect(collect, 0))
                {
                    ++translateStats32.runs;
                    translateStats32.translated += run.done;
                }

                if (core.pc == burst.lastPc) break;
                continue;
            }

            cold = run.cold;
        }

        const Types::U64 pc = core.pc;
        const bool thumb = (state.cpsr & THUMB_BIT) != 0;
        const Arm32::Result result = Arm32::Step(state, core);

        if (__builtin_expect(collect, 0)) translateStats32.NoteInterpreted(state, thumb, interpretNext);
        interpretNext = false;

        core.pc = state.r[15];
        if (state.r[15] != static_cast<Types::U32>(pc) + state.instructionBytes) cold = false;
        burst.steps += 1;
        burst.lastPc = pc;
        if (pc > burst.furthestPc) burst.furthestPc = pc;

        if (result != Arm32::Result::Continue)
        {
            Finish(core, state, result);
            break;
        }

        core.instructionsRetired += 1;
        clock.store(clock.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);

        if (core.pc == pc || core.exitRequest != Types::EXIT_NONE) break;
    }

    return burst;
}

void Aarch32::Resume(Types::U32 coreIndex)
{
    if (coreIndex < Types::NUM_CORES) gState[coreIndex].state.fetchWindow.valid = false;
}

Types::U64 Aarch32::InstructionsRetired(Types::U32 coreIndex)
{
    return coreIndex < Types::NUM_CORES ? gState[coreIndex].state.retired : 0;
}
