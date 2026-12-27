// translator32-bench IMAGE.bin [KERNEL]: times the code of bench32/kernels.c, stepped by Arm32::Step and translated, and checks that
// registers, instruction count and memory come out the same. See bench32/build.sh and run-bench32.sh.
#include "Arm32.hpp"
#include "Arm32Translator.hpp"
#include "Decoder.hpp"
#include "Interpreter.hpp"
#include "Memory.hpp"
#include "Mmu.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

static constexpr Types::U64 RAM = 0x80000000ull;
static constexpr Types::U64 RAM_BYTES = 0x400000;
static constexpr Types::U64 TABLES = RAM + 0x300000;
static constexpr Types::U32 BASE_VA = 0x00010000;
static constexpr Types::U32 IMAGE_BYTES = 0x1F0000;
static constexpr Types::U32 STACK_VA = 0x001FFF00;
// Where a kernel returns to: nothing is mapped there.
static constexpr Types::U32 END_VA = 0x00300000;
static constexpr Types::U32 SLICE = 16384;

struct Kernel
{
    Types::U32 run;
    Types::U32 rounds;
    char name[24];
};

struct Outcome
{
    Arm32::State state;
    double seconds;
    std::vector<Types::U8> memory;
};

static Outcome Run(const std::vector<Types::U8>& image, const Kernel& kernel, Arm32Translator::Cache* cache)
{
    alignas(64) static Arm32Translator::Frame frame;
    static CpuState::Core core;
    static const Types::U32 quiet = 0;
    Types::U8* memory = static_cast<Types::U8*>(Memory::ResolveHost(RAM, IMAGE_BYTES));
    Arm32::State& state = frame.state;

    std::memset(memory, 0, IMAGE_BYTES);
    std::memcpy(memory, image.data(), image.size());
    CpuState::Reset(core, 0);
    core.currentEl = 0;
    core.spSel = 0;
    Arm32::Reset(state);
    state.r[0] = kernel.rounds;
    state.r[13] = STACK_VA;
    state.r[14] = END_VA;
    state.r[15] = kernel.run & ~1u;
    state.cpsr |= (kernel.run & 1u) != 0 ? 0x20u : 0u;

    const auto began = std::chrono::steady_clock::now();
    Types::U32 budget = SLICE;
    bool interpret = false;

    while (state.r[15] != END_VA)
    {
        if (cache != nullptr && !interpret)
        {
            const Types::U32 pc = state.r[15];

            if (!state.fetchWindow.valid || state.fetchWindow.page != (pc >> 12))
            {
                if (!Mmu::OpenFetchWindow(core, pc, state.fetchWindow, state.fault)) break;
            }

            Arm32Translator::Request request = {};
            request.location = state.fetchWindow.host + (pc & 4095u);
            request.available = 4096u - (pc & 4095u);
            request.budget = budget;
            request.signals = &quiet;
            request.signalMask = 0xFFFFFFu;

            const Arm32Translator::Run run = Arm32Translator::Execute(*cache, frame, core, request);

            interpret = run.interpret && run.done != 0;
            budget = budget - run.done > 64 ? budget - run.done : SLICE;
            if (run.done != 0) continue;
        }

        interpret = false;
        const Arm32::Result result = Arm32::Step(state, core);

        if (result != Arm32::Result::Continue)
        {
            std::printf("%s: parou em %08x (%08x), resultado %u\n", kernel.name, state.r[15], state.instruction, static_cast<unsigned>(result));
            break;
        }
    }

    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - began;

    return {state, elapsed.count(), std::vector<Types::U8>(memory, memory + IMAGE_BYTES)};
}

// The fastest of several runs: the machine may be busy with something else.
static Outcome Best(const std::vector<Types::U8>& image, const Kernel& kernel, Arm32Translator::Cache* cache, int times)
{
    Outcome best = Run(image, kernel, cache);

    for (int time = 1; time < times; ++time)
    {
        Outcome next = Run(image, kernel, cache);

        if (next.seconds < best.seconds) best = std::move(next);
    }

    return best;
}

int main(int argc, char** argv)
{
    std::FILE* file = argc > 1 ? std::fopen(argv[1], "rb") : nullptr;
    if (file == nullptr) return 2;

    std::vector<Types::U8> image(IMAGE_BYTES);
    image.resize(std::fread(image.data(), 1, image.size(), file));
    std::fclose(file);

    Memory::Config config = {};
    config.ramBase = RAM;
    config.ramSize = RAM_BYTES;

    if (!Types::IsOk(Memory::Initialise(config)) || !Types::IsOk(Mmu::Initialise()) || !Types::IsOk(Decoder::Initialise())) return 3;

    Interpreter::Initialise();

    const Types::U64 upper = (TABLES + 0x1000) | 3u;
    Memory::WriteBlock(TABLES, &upper, 8);

    for (Types::U32 offset = 0; offset < IMAGE_BYTES; offset += 4096)
    {
        const Types::U64 page = (RAM + offset) | 3u | (1u << 6) | (1u << 10) | (1u << 11);

        Memory::WriteBlock(TABLES + 0x1000 + Types::U64((BASE_VA + offset) >> 12) * 8, &page, 8);
    }

    Mmu::Context context = {};
    context.ttbr0 = TABLES;
    context.tcr = 39;
    context.mair = 0xFF;
    context.enabled = true;
    context.regime = Mmu::REGIME_TWO_RANGES;
    Mmu::SetContext(0, context);

    Arm32Translator::Cache* cache = Arm32Translator::Create(false);
    if (cache == nullptr) return 4;

    double stepped = 0;
    double translated = 0;
    Types::U64 total = 0;
    int wrong = 0;

    for (Types::U32 index = 0;; ++index)
    {
        Kernel kernel = {};

        std::memcpy(&kernel, image.data() + index * sizeof(Kernel), sizeof(Kernel));
        if (kernel.run == 0) break;
        if (argc > 2 && std::strcmp(argv[2], kernel.name) != 0) continue;

        const Outcome right = Best(image, kernel, nullptr, 2);
        const Outcome got = Best(image, kernel, cache, 7);
        const double millions = static_cast<double>(right.state.retired) / 1e6;
        const bool same = std::memcmp(right.state.r, got.state.r, sizeof(got.state.r)) == 0 && right.state.cpsr == got.state.cpsr && right.state.fpscr == got.state.fpscr &&
                          std::memcmp(right.state.d, got.state.d, sizeof(got.state.d)) == 0 && right.state.retired == got.state.retired && right.memory == got.memory;

        std::printf("%-12s %7.1f M instrucoes  passo a passo %6.1f M/s  traduzido %7.1f M/s  %5.1fx  %s\n", kernel.name, millions, millions / right.seconds,
                    millions / got.seconds, right.seconds / got.seconds, same ? "IGUAL" : "DIFERE");
        stepped += right.seconds;
        translated += got.seconds;
        total += right.state.retired;
        wrong += same ? 0 : 1;
    }

    std::printf("%-12s %7.1f M instrucoes  passo a passo %6.1f M/s  traduzido %7.1f M/s  %5.1fx\n", "total", static_cast<double>(total) / 1e6,
                static_cast<double>(total) / 1e6 / stepped, static_cast<double>(total) / 1e6 / translated, stepped / translated);

    return wrong == 0 ? 0 : 1;
}
