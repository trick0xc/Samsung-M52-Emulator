// translator-fuzz COUNT SEED: random A64 words on random states, once by the interpreter and once translated. The whole core has
// to come out the same. Memory accesses are not covered (the fast table is empty, so the block stops before them).
#include "Decoder.hpp"
#include "Interpreter.hpp"
#include "SysReg.hpp"
#include "Translator.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

static std::mt19937_64 generator;

static Types::U64 Value()
{
    static const Types::U64 SPECIAL[] = {0ull, 1ull, 2ull, ~0ull, 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, 0x80000000ull, 0x7FFFFFFFull, 0xFFFFFFFFull,
        0x3FF0000000000000ull, 0xBFF0000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull, 0x7FF8000000000000ull, 0x7FF0000000000001ull,
        0x3F8000003F800000ull, 0xBF80000000000000ull, 0x7F8000007FC00000ull, 0x7F800001FF800000ull, 0x0000000100000001ull, 0x0010000000000000ull, 0x000FFFFFFFFFFFFFull,
        0x4330000000000001ull, 0x43E0000000000000ull, 0xC3E0000000000000ull, 0x41DFFFFFFFC00000ull, 0x4F0000004F000000ull, 0x00FF00FF00FF00FFull, 0x8080808080808080ull};
    const Types::U64 pick = generator();

    switch (pick & 7u)
    {
        case 0:
        case 1: return SPECIAL[(pick >> 8) % (sizeof(SPECIAL) / sizeof(SPECIAL[0]))];
        case 2: return (pick >> 8) & 0xFFu;
        case 3: { const double value = static_cast<double>(static_cast<Types::I64>(generator() >> (generator() & 63u))) / 16.0; Types::U64 bits; std::memcpy(&bits, &value, 8); return bits; }
        case 4: { const float value[2] = {static_cast<float>(static_cast<Types::I32>(generator() >> 40)) / 8.0f, static_cast<float>(static_cast<Types::I32>(generator()))}; Types::U64 bits; std::memcpy(&bits, value, 8); return bits; }
        default: return generator();
    }
}

int main(int argc, char** argv)
{
    const Types::U64 count = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 1000000;

    generator.seed(argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 1);
    Decoder::Initialise();
    SysReg::Initialise();
    Interpreter::Initialise();

    Translator::Cache* cache = Translator::Create(Interpreter::HelperFor, false);
    std::vector<Types::U32> code(1u << 20);
    std::vector<Mmu::FastEntry> entries(Mmu::FAST_SLOTS);
    static Types::U32 quiet = 0;
    std::map<std::string, std::pair<Types::U64, Types::U64>> tally;
    Types::U64 compared = 0;
    Types::U64 wrong = 0;

    for (Types::U64 round = 0; round < count; ++round)
    {
        Types::U32 word = static_cast<Types::U32>(generator());

        // Half of them among the vector and floating-point encodings.
        if ((round & 1u) != 0) word = (word & ~(7u << 25)) | (7u << 25);

        const Decoder::Instruction instruction = *Decoder::DecodeCached(word);
        if (instruction.op == Decoder::Op::Unknown || instruction.op == Decoder::Op::Mrs) continue;

        Types::U32* location = &code[(round * 7919u) & (code.size() - 1u)];

        *location = word;
        Translator::CodeChanged(location);

        const Translator::Block* block = nullptr;

        for (Types::U32 attempt = 0; attempt < 16 && block == nullptr; ++attempt) block = Translator::Find(*cache, location, 1, 0);
        if (block == nullptr || block->count != 1) continue;

        CpuState::Core before;

        CpuState::Reset(before, 0);
        for (Types::U64& x : before.x) x = Value();
        for (CpuState::Vector& v : before.v) v = {Value(), Value()};
        before.sp[0] = Value();
        before.spSel = 0;
        before.currentEl = 0;
        before.flags = {static_cast<Types::U8>(generator() & 1u), static_cast<Types::U8>(generator() & 1u), static_cast<Types::U8>(generator() & 1u), static_cast<Types::U8>(generator() & 1u)};
        // The block takes the offset inside the page from where the word lies.
        before.pc = 0x7123456000ull + (reinterpret_cast<Types::U64>(location) & 0xFFFu);

        CpuState::Core expected = before;
        CpuState::Core got = before;
        Translator::Context context = {};

        context.readWord = context.writeWord = ~0ull;
        context.readEntries = context.writeEntries = entries.data();
        context.jumpWord = 1;
        context.jumps = Translator::Jumps(*cache);
        context.signals = &quiet;
        context.signalMask = 0xFFFFFFu;
        context.budget = 1;

        const Types::U32 done = Translator::Run(*cache, *block, got, context, before.pc);
        if (done == 0) continue;

        const Types::Status status = Interpreter::Execute(expected, instruction);
        auto& entry = tally[Decoder::OpName(instruction.op)];

        ++entry.first;
        ++compared;

        // The counter is kept by whoever runs the block.
        expected.instructionsRetired = got.instructionsRetired = 0;
        if (Types::IsOk(status) && done == 1 && std::memcmp(&expected, &got, sizeof(got)) == 0) continue;

        ++wrong;
        if (++entry.second > 3) continue;

        std::printf("DIFERE %s %08x status=%u done=%u\n", Decoder::OpName(instruction.op), word, static_cast<unsigned>(status), done);
        if (expected.pc != got.pc) std::printf("   pc certo %llx veio %llx\n", (unsigned long long)expected.pc, (unsigned long long)got.pc);
        if (std::memcmp(&expected.flags, &got.flags, 4) != 0) std::printf("   nzcv certo %u%u%u%u veio %u%u%u%u\n", expected.flags.n, expected.flags.z, expected.flags.c, expected.flags.v, got.flags.n, got.flags.z, got.flags.c, got.flags.v);
        if (expected.sp[0] != got.sp[0]) std::printf("   sp certo %llx veio %llx\n", (unsigned long long)expected.sp[0], (unsigned long long)got.sp[0]);
        for (int n = 0; n < 31; ++n) if (expected.x[n] != got.x[n]) std::printf("   x%d certo %llx veio %llx (era %llx)\n", n, (unsigned long long)expected.x[n], (unsigned long long)got.x[n], (unsigned long long)before.x[n]);
        for (int n = 0; n < 32; ++n) if (std::memcmp(&expected.v[n], &got.v[n], 16) != 0) std::printf("   v%d certo %016llx:%016llx veio %016llx:%016llx  rn=%016llx:%016llx rm=%016llx:%016llx\n", n, (unsigned long long)expected.v[n].hi, (unsigned long long)expected.v[n].lo, (unsigned long long)got.v[n].hi, (unsigned long long)got.v[n].lo, (unsigned long long)before.v[instruction.rn].hi, (unsigned long long)before.v[instruction.rn].lo, (unsigned long long)before.v[instruction.rm].hi, (unsigned long long)before.v[instruction.rm].lo);
    }

    std::printf("comparadas %llu, diferentes %llu, operacoes %zu\n", (unsigned long long)compared, (unsigned long long)wrong, tally.size());
    if (std::getenv("DETALHE")) for (const auto& [name, pair] : tally) std::printf("  %s %llu %llu\n", name.c_str(), (unsigned long long)pair.first, (unsigned long long)pair.second);

    return wrong == 0 ? 0 : 1;
}
