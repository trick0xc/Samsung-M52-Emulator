// ordem32 ROUNDS: two threads, each a guest core, run "STL one word; LDA the other" at the same time. STL and LDA are ordered
// among themselves on every core, so at least one of them has to see the other's store. Stepped and translated, in A32 and T32,
// and once more with a plain STR, which does allow both to miss: that one shows that the test can tell.
#include "Arm32.hpp"
#include "Arm32Translator.hpp"
#include "Decoder.hpp"
#include "Interpreter.hpp"
#include "Memory.hpp"
#include "Mmu.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

static constexpr Types::U64 RAM = 0x80000000ull;
static constexpr Types::U64 TABLES = RAM + 0x10000;
static constexpr Types::U32 CODE_VA = 0x00010000;
static constexpr Types::U32 DATA_VA = 0x00011000;

struct Case
{
    const char* name;
    Types::U32 offset;
    bool thumb;
    bool translated;
    bool ordered;
};

// stl r0, [r1]; lda r2, [r3], and the same with str; then an undefined instruction, which ends a block.
static const Types::U16 THUMB[] = {0xE8C1, 0x0FAF, 0xE8D3, 0x2FAF, 0xDE00, 0xDE00};
static const Types::U16 THUMB_PLAIN[] = {0x6008, 0xE8D3, 0x2FAF, 0xDE00, 0xDE00, 0xDE00};
static const Types::U32 ARM[] = {0xE181FC90, 0xE1932C9F, 0xE7F000F0};

static std::atomic<Types::U64> turn[2];
static Types::U32 seen[2];

static void RunCore(Types::U32 core, const Case& test, Types::U64 rounds, Types::U64& missed, Types::U64& translated)
{
    alignas(64) static thread_local Arm32Translator::Frame frame;
    static thread_local CpuState::Core cpu;
    static const Types::U32 quiet = 0;
    Arm32::State& state = frame.state;

    Mmu::PrepareThread();
    CpuState::Reset(cpu, core);
    cpu.currentEl = 0;
    cpu.spSel = 0;
    Arm32::Reset(state);

    Arm32Translator::Cache* cache = Arm32Translator::Create(true);
    Types::U8* code = static_cast<Types::U8*>(Memory::ResolveHost(RAM, 4096));
    Types::U8* data = static_cast<Types::U8*>(Memory::ResolveHost(RAM + 0x1000, 4096));
    const Types::U32 mine = DATA_VA + core * 256;
    const Types::U32 other = DATA_VA + (1 - core) * 256;

    for (Types::U64 round = 1; round <= rounds; ++round)
    {
        __atomic_store_n(reinterpret_cast<Types::U32*>(data + core * 256), 0, __ATOMIC_SEQ_CST);
        state.r[0] = 1;
        state.r[1] = mine;
        state.r[2] = 7;
        state.r[3] = other;
        state.r[15] = CODE_VA + test.offset;
        state.cpsr = 0x10u | (test.thumb ? 0x20u : 0u);

        // Off at the same time.
        turn[core].store(round * 2, std::memory_order_seq_cst);
        while (turn[1 - core].load(std::memory_order_seq_cst) < round * 2) {}

        Arm32Translator::Run run = {};

        if (test.translated)
        {
            Arm32Translator::Request request = {};
            request.location = code + test.offset;
            request.available = 4096 - test.offset;
            request.budget = 64;
            request.signals = &quiet;
            run = Arm32Translator::Execute(*cache, frame, cpu, request);
            if (run.done == 2) translated = translated + 1;
        }

        for (Types::U32 step = run.done; step < 2; ++step) Arm32::Step(state, cpu);

        __atomic_store_n(&seen[core], state.r[2], __ATOMIC_SEQ_CST);
        turn[core].store(round * 2 + 1, std::memory_order_seq_cst);
        while (turn[1 - core].load(std::memory_order_seq_cst) < round * 2 + 1) {}

        if (core == 0 && __atomic_load_n(&seen[0], __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&seen[1], __ATOMIC_SEQ_CST) == 0) missed = missed + 1;
    }

    Arm32Translator::Destroy(cache);
}

int main(int argc, char** argv)
{
    static const Case CASES[] = {{"T32 STL passo a passo", 0x100, true, false, true}, {"A32 STL passo a passo", 0x300, false, false, true},
                                 {"T32 STL traduzido", 0x100, true, true, true}, {"T32 STR traduzido (pode falhar)", 0x200, true, true, false}};
    const Types::U64 rounds = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 1000000;
    Memory::Config config = {};
    int wrong = 0;

    config.ramBase = RAM;
    config.ramSize = 0x100000;

    if (!Types::IsOk(Memory::Initialise(config)) || !Types::IsOk(Mmu::Initialise()) || !Types::IsOk(Decoder::Initialise())) return 3;

    Interpreter::Initialise();
    Memory::WriteBlock(RAM + 0x100, THUMB, sizeof(THUMB));
    Memory::WriteBlock(RAM + 0x200, THUMB_PLAIN, sizeof(THUMB_PLAIN));
    Memory::WriteBlock(RAM + 0x300, ARM, sizeof(ARM));

    const Types::U64 upper = (TABLES + 0x1000) | 3u;
    Memory::WriteBlock(TABLES, &upper, 8);

    for (Types::U32 page = 0; page < 2; ++page)
    {
        const Types::U64 entry = (RAM + page * 4096) | 3u | (1u << 6) | (1u << 10);

        Memory::WriteBlock(TABLES + 0x1000 + (Types::U64(CODE_VA >> 12) + page) * 8, &entry, 8);
    }

    for (Types::U32 core = 0; core < 2; ++core)
    {
        Mmu::Context context = {};
        context.ttbr0 = TABLES;
        context.tcr = 39;
        context.mair = 0xFF;
        context.enabled = true;
        context.regime = Mmu::REGIME_TWO_RANGES;
        Mmu::SetContext(core, context);
    }

    for (const Case& test : CASES)
    {
        Types::U64 missed[2] = {};
        Types::U64 translated[2] = {};

        turn[0].store(0);
        turn[1].store(0);

        std::thread second([&] { RunCore(1, test, rounds, missed[1], translated[1]); });
        RunCore(0, test, rounds, missed[0], translated[0]);
        second.join();

        const bool bad = test.ordered && missed[0] != 0;

        wrong += bad ? 1 : 0;
        std::printf("%-32s %llu rodadas (%llu traduzidas), os dois perderam o store do outro: %llu %s\n", test.name, (unsigned long long)rounds,
                    (unsigned long long)translated[0], (unsigned long long)missed[0], bad ? "ERRADO" : "");
    }

    return wrong == 0 ? 0 : 1;
}
