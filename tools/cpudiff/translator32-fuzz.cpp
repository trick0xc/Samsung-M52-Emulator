// translator32-fuzz PROGRAMS SEED: random A32 and T32 programs on random states, once by Arm32::Step and once translated. After
// every run of translated code the whole Arm32::State has to be the same, and after every program the memory too.
//
// Two cores share the code pages and have their own data pages at the same addresses: core 0 runs translated code, core 1 steps.
// Loads and stores are real: most registers point into the data, some of it is read-only or missing, and the fast translation
// table is emptied now and then.
#include "Arm32.hpp"
#include "Arm32Decoder.hpp"
#include "Arm32Translator.hpp"
#include "Decoder.hpp"
#include "Interpreter.hpp"
#include "Memory.hpp"
#include "Mmu.hpp"
#include "Translator.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

static constexpr Types::U64 RAM = 0x80000000ull;
static constexpr Types::U64 TABLES = RAM;
static constexpr Types::U64 CODE = RAM + 0x20000;
static constexpr Types::U64 DATA = RAM + 0x40000;
static constexpr Types::U32 CODE_VA = 0x00010000;
static constexpr Types::U32 CODE_PAGES = 3;
static constexpr Types::U32 DATA_VA = 0x00100000;
static constexpr Types::U32 DATA_PAGES = 6;
static constexpr Types::U32 DATA_BYTES = DATA_PAGES * 4096;
static constexpr Types::U32 READ_ONLY_PAGE = 5;

static std::mt19937_64 generator;

static Types::U32 Random() { return static_cast<Types::U32>(generator()); }
static bool Chance(Types::U32 percent) { return generator() % 100 < percent; }
static Types::U64 Counter() { return 0x123456789Aull; }

struct Pattern
{
    Types::U32 mask;
    Types::U32 value;
};

// Encodings that plain random words seldom hit. The bits outside the mask are random.
static const Pattern THUMB_WIDE[] = {
    {0xFFF0F0C0, 0xFA00F080}, {0xFFF0F0C0, 0xFA10F080}, {0xFFF0F0C0, 0xFA40F080}, {0xFFF0F0C0, 0xFA50F080}, {0xFF80F0F0, 0xFA00F000}, {0xFFF0F0C0, 0xFA90F080},
    {0xFFF0F0F0, 0xFAB0F080}, {0xFFF000E0, 0xFB000000}, {0xFFD0F0F0, 0xFB90F0F0}, {0xFF9000F0, 0xFB800000}, {0xFFF000F0, 0xFBE00060}, {0xFFFF0FFF, 0xEE1D0F70},
    {0xFFF0FFE0, 0xE8D0F000}, {0xFFE00F8F, 0xE8C00F8F}, {0xFFFFFFFF, 0xF3BF8F5F}, {0xFFFFFFFF, 0xF3BF8F2F}, {0xFFF0F000, 0xF8D0F000}, {0xFFF0F800, 0xF850F800},
    {0xFF700F00, 0xED100B00}, {0xFF700F00, 0xED000A00}, {0xFFB00F01, 0xECB00B00}, {0xFFB00F00, 0xECB00A00}, {0xFFB00F01, 0xED200B00}, {0xFFB00F00, 0xEC800A00},
    {0xFFE00F7F, 0xEE000A10}, {0xFF900F1F, 0xEE100B10}, {0xFF900F1F, 0xEE000B10}, {0xFFE00FD0, 0xEC400B10}, {0xFFE00FD0, 0xEC400A10}, {0xFFFFFFFF, 0xEEF1FA10},
    {0xFFFF0FFF, 0xEEF10A10}, {0xFFFF0FFF, 0xEEE10A10}, {0xFF900300, 0xF9800000}, {0xFF900F00, 0xF9000700}, {0xFF900F00, 0xF9000A00}, {0xFF900F00, 0xF9000200}, {0xFF900F00, 0xF9000600},
    {0xFF900F5F, 0xEE800B10}, {0xFFF000E0, 0xFB500000}, {0xFFF000E0, 0xFB600000}, {0xFF000E10, 0xEE000A00}, {0xEF000000, 0xEF000000}, {0xEF000000, 0xEF000000}, {0xEF800E00, 0xEF000C00}, {0xEF800050, 0xEF800040}, {0xEF800010, 0xEF800010}, {0xFFB00010, 0xFFB00000}, {0xFF800E10, 0xFE800A00}, {0xFF808020, 0xF3000000}, {0xFF80F080, 0xFA80F000}, {0xFFE0F0C0, 0xFA80F080},
    {0xFFF0F0F0, 0xFAA0F080}, {0xFFB0F0F0, 0xFA80F040}, {0xFFF00080, 0xFB100000}, {0xFF80F0C0, 0xFA00F080}, {0xFE50A000, 0xE8100000}, {0xFE50A000, 0xE8000000}, {0xFE500000, 0xE8500000},
    {0xFE500000, 0xE8400000}, {0xF800D000, 0xF0008000}, {0xF800D000, 0xF000C000}, {0xF800D000, 0xF000D000}, {0xF800D000, 0xF0009000}, {0xFA008000, 0xF0000000},
    {0xFE008000, 0xEA000000}, {0xFF008000, 0xF2000000}, {0xFF008000, 0xF3000000}, {0xFF700FC0, 0xF8500000}, {0xFF700FC0, 0xF8300000}, {0xFF700800, 0xF8500800},
    {0xFF700800, 0xF8400800}, {0xFF100000, 0xF8900000}, {0xFF100000, 0xF9900000}, {0xFF100000, 0xF8800000}, {0xFF7F0000, 0xF85F0000}};

// The condition is added.
static const Pattern ARM[] = {
    {0x0FFFFFD0, 0x012FFF10}, {0x0FFF0FF0, 0x016F0F10}, {0x0FF00000, 0x03000000}, {0x0FF00000, 0x03400000}, {0x0FFFFFFF, 0x0320F000}, {0x0FFF0FFF, 0x0E1D0F70},
    {0x0FD0F0F0, 0x0710F010}, {0x0FE00070, 0x07C00010}, {0x0FA00070, 0x07A00050}, {0x0F8003F0, 0x06800070}, {0x0FBF0F70, 0x06BF0F30}, {0x0FC0F0F0, 0x00000090},
    {0x0FC000F0, 0x00000090}, {0x0F8000F0, 0x00800090}, {0x0FF000F0, 0x00400090}, {0x0FF000F0, 0x00600090}, {0x0E500FF0, 0x001000B0}, {0x0E5000F0, 0x005000B0},
    {0x0E1000F0, 0x001000D0}, {0x0E1000F0, 0x001000F0}, {0x0E1000F0, 0x000000B0}, {0x0E1010F0, 0x000000D0}, {0x0E1010F0, 0x000000F0}, {0x0E508000, 0x08000000},
    {0x0E500000, 0x08100000}, {0x0E500000, 0x04100000}, {0x0E500010, 0x06100000}, {0x0E500000, 0x04000000}, {0x0E500010, 0x06400000}, {0x0E50F000, 0x0410F000},
    {0x0F000000, 0x0A000000}, {0x0F000000, 0x0B000000}, {0x0E000000, 0x02000000}, {0x0E000010, 0x00000000}, {0x0E000090, 0x00000010}, {0x0DF0F000, 0x01500000},
    {0x0C00F000, 0x0000F000}, {0x0F700F00, 0x0D100B00}, {0x0F700F00, 0x0D000A00}, {0x0FB00F01, 0x0CB00B00}, {0x0FB00F00, 0x0CB00A00}, {0x0FB00F01, 0x0D200B00},
    {0x0FE00F7F, 0x0E000A10}, {0x0F900F1F, 0x0E100B10}, {0x0F900F1F, 0x0E000B10}, {0x0FE00FD0, 0x0C400B10}, {0x0FE00FD0, 0x0C400A10}, {0x0FFFFFFF, 0x0EF1FA10},
    {0x0FFF0FFF, 0x0EF10A10}, {0x0F000E10, 0x0E000A00}, {0x0FA00030, 0x06A00010}, {0x0F800F10, 0x06000F10}, {0x0FF00FF0, 0x06800FB0}, {0x0FF00F90, 0x06500F90}, {0x0FF00030, 0x06800010}, {0x0F900090, 0x01000080},
    {0x0F900F5F, 0x0E800B10}, {0x0FFF0FFF, 0x0EE10A10}, {0x0F900FF0, 0x01000050}, {0x0FB00090, 0x07000010}, {0x0FF000D0, 0x07500010}, {0x0FF000F0, 0x07800010}, {0x0F900DF0, 0x01000040}};

static const Pattern ARM_UNCONDITIONAL[] = {{0xFE000000, 0xFA000000}, {0xFFFFFFFF, 0xF57FF05F}, {0xFFFFFFFF, 0xF57FF01F}, {0xFF70F000, 0xF550F000}, {0xFE000000, 0xF2000000},
    {0xFE000000, 0xF2000000}, {0xFE800E00, 0xF2000C00}, {0xFE800050, 0xF2800040}, {0xFE800010, 0xF2800010}, {0xFFB00010, 0xF3B00000}, {0xFF900300, 0xF4800000},
    {0xFF900F00, 0xF4000700}, {0xFF900F00, 0xF4000A00}, {0xFF900F00, 0xF4000200}, {0xFF900F00, 0xF4000600}, {0xFF800E10, 0xFE800A00}};

template <std::size_t N>
static Types::U32 From(const Pattern (&patterns)[N])
{
    const Pattern& pattern = patterns[generator() % N];

    return (Random() & ~pattern.mask) | pattern.value;
}

static const Types::U32 SPECIAL[] = {0, 1, 2, 3, 4, 31, 32, 33, 63, 64, 255, 256, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF, 0xFFFFFFFE, 0x7FFFFFFE, 0xFFFF, 0x10000, 0xFF00FF, 0x55555555};

static Types::U32 CodeAddress()
{
    const Types::U32 address = CODE_VA + Random() % (CODE_PAGES * 4096);

    return Chance(70) ? address | 1u : address & ~1u;
}

static Types::U32 DataAddress()
{
    Types::U32 address = DATA_VA + Random() % (DATA_BYTES + 4096);

    // Many just before the end of a page.
    if (Chance(15)) address = (address | 4095u) - Random() % 40;

    return Chance(80) ? address & ~3u : address;
}

static Types::U32 Value()
{
    const Types::U32 pick = Random() % 100;

    if (pick < 50) return DataAddress();
    if (pick < 65) return Random() & 0xFFu;
    if (pick < 85) return SPECIAL[Random() % (sizeof(SPECIAL) / sizeof(SPECIAL[0]))];
    if (pick < 90) return CodeAddress();

    return Random();
}

static Types::U64 FloatingValue()
{
    static const Types::U32 SINGLES[] = {0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0x00000001, 0x007FFFFF, 0x4F000000, 0x3F000000};

    if (Chance(30))
    {
        const double value = static_cast<double>(static_cast<Types::I32>(Random())) / 256.0;
        Types::U64 bits = 0;

        std::memcpy(&bits, &value, 8);

        return bits;
    }

    if (Chance(50)) return SINGLES[Random() % 12] | (Types::U64(SINGLES[Random() % 12]) << 32);

    return generator();
}

static bool TouchesMemory(Arm32Decoder::Kind kind)
{
    using Arm32Decoder::Kind;

    return (kind >= Kind::Load && kind <= Kind::StoreMultiple) || (kind >= Kind::VectorLoad && kind <= Kind::LaneStore) || kind == Kind::TableBranch;
}

// Programs without loads and stores, which stop at every page that is not at hand, have long runs; the others are for the loads
// and stores, with registers that suit them.
enum class Mix
{
    Any,
    Quiet,
    Memory
};

static Mix mix = Mix::Any;

static bool Unwanted(const Arm32Decoder::Operation& op)
{
    if (mix == Mix::Quiet && (TouchesMemory(op.kind) || op.kind == Arm32Decoder::Kind::Refused)) return true;
    if (mix == Mix::Memory && !TouchesMemory(op.kind) && Chance(75)) return true;

    // Programs that go somewhere else at every other instruction do not test much.
    return Arm32Decoder::WritesPc(op) && Chance(mix == Mix::Quiet ? 95 : 70);
}

static void Shuffle(Arm32::State& state)
{
    for (Types::U32 n = 0; n < 15; ++n) state.r[n] = mix != Mix::Memory ? Value() : Chance(75) ? DataAddress() : Random() & 63u;

    if (Chance(80)) state.r[13] = DataAddress() & ~7u;
    if (Chance(50)) state.r[14] = CodeAddress();

    for (Types::U64& d : state.d) d = FloatingValue();

    // The four flags, Q and GE. N and Z together only now and then: translated code leaves that to the interpreter.
    Types::U32 flags = Random() & 0xF80F0000u;

    if ((flags >> 30) == 3u && !Chance(5)) flags &= 0x7FFFFFFFu;

    state.cpsr = (state.cpsr & ~0xF80F0000u) | flags;
    state.fpscr = Chance(60) ? 0u : (Random() & 0xF7C0009Fu);
}

static Types::U32 RandomThumb(bool conditional, bool& wide)
{
    for (Types::U32 attempt = 0;; ++attempt)
    {
        Types::U32 raw = 0;

        wide = Chance(50);

        if (!wide)
        {
            raw = Random() & 0xFFFFu;
            if (Arm32Decoder::IsWideThumb(raw)) continue;
            if (!conditional && Chance(6)) raw = 0xBF00u | (Random() & 0xFFu);
        }
        else
        {
            raw = Chance(75) ? From(THUMB_WIDE) : Random();
            if (!Arm32Decoder::IsWideThumb(raw >> 16)) continue;
        }

        const Arm32Decoder::Operation op = wide ? Arm32Decoder::DecodeThumbWide(raw, conditional) : Arm32Decoder::DecodeThumb(raw, conditional);

        if (op.kind == Arm32Decoder::Kind::Refused && !(attempt > 40 || Chance(1))) continue;
        if (Unwanted(op)) continue;

        return raw;
    }
}

static Types::U32 RandomArm()
{
    for (Types::U32 attempt = 0;; ++attempt)
    {
        Types::U32 raw = Chance(8) ? From(ARM_UNCONDITIONAL) : (Chance(75) ? From(ARM) : Random()) & 0x0FFFFFFFu;

        if ((raw >> 28) == 0) raw |= (Chance(60) ? 14u : Random() % 14u) << 28;

        const Arm32Decoder::Operation op = Arm32Decoder::DecodeArm(raw);

        if (op.kind == Arm32Decoder::Kind::Refused && !(attempt > 40 || Chance(1))) continue;
        if (Unwanted(op)) continue;

        return raw;
    }
}

// Writes "count" random instructions at "offset" of the code pages.
static void WriteProgram(Types::U8* code, Types::U32 offset, Types::U32 count, bool thumb)
{
    Types::U32 inside = 0;

    for (Types::U32 index = 0; index < count; ++index)
    {
        if (!thumb)
        {
            if (offset + 4 > CODE_PAGES * 4096) return;

            const Types::U32 raw = RandomArm();

            std::memcpy(code + offset, &raw, 4);
            offset += 4;
            continue;
        }

        bool wide = false;
        const Types::U32 raw = RandomThumb(inside != 0, wide);

        if (offset + 4 > CODE_PAGES * 4096) return;

        const Types::U16 halves[2] = {static_cast<Types::U16>(wide ? raw >> 16 : raw), static_cast<Types::U16>(raw)};

        std::memcpy(code + offset, halves, wide ? 4 : 2);
        offset += wide ? 4 : 2;

        if (inside != 0) inside = inside - 1;
        else if (!wide && (raw & 0xFF00u) == 0xBF00u && (raw & 15u) != 0) inside = 4u - static_cast<Types::U32>(__builtin_ctz(raw & 15u));
    }
}

static void Map(Types::U64 table, Types::U32 address, Types::U64 physical, bool readOnly)
{
    // Two levels: 32 MB of addresses.
    const Types::U64 leaf = table + 0x1000 + Types::U64(address >> 21) * 0x1000;
    const Types::U64 upper = leaf | 3u;
    // Valid page, normal memory, for user mode, accessed.
    const Types::U64 page = physical | 3u | (1u << 6) | (readOnly ? 1u << 7 : 0u) | (1u << 10) | (1u << 11);

    Memory::WriteBlock(table + Types::U64(address >> 21) * 8, &upper, 8);
    Memory::WriteBlock(leaf + Types::U64((address >> 12) & 511u) * 8, &page, 8);
}

static bool SameState(const Arm32::State& a, const Arm32::State& b)
{
    return std::memcmp(a.r, b.r, sizeof(a.r)) == 0 && a.cpsr == b.cpsr && a.tls == b.tls && a.fpscr == b.fpscr && a.floatingEnabled == b.floatingEnabled &&
           std::memcmp(a.d, b.d, sizeof(a.d)) == 0 && a.instruction == b.instruction && a.instructionBytes == b.instructionBytes && a.immediate == b.immediate &&
           a.exclusiveAddress == b.exclusiveAddress && a.exclusiveValue == b.exclusiveValue && a.exclusiveBytes == b.exclusiveBytes && a.retired == b.retired &&
           a.fault.address == b.fault.address && a.fault.faultStatusCode == b.fault.faultStatusCode && a.fault.accessType == b.fault.accessType;
}

static void PrintDifference(const Arm32::State& right, const Arm32::State& got)
{
    for (int n = 0; n < 16; ++n) if (right.r[n] != got.r[n]) std::printf("   r%d certo %08x veio %08x\n", n, right.r[n], got.r[n]);
    if (right.cpsr != got.cpsr) std::printf("   cpsr certo %08x veio %08x\n", right.cpsr, got.cpsr);
    if (right.fpscr != got.fpscr) std::printf("   fpscr certo %08x veio %08x\n", right.fpscr, got.fpscr);
    if (right.instruction != got.instruction) std::printf("   instrucao certa %08x veio %08x\n", right.instruction, got.instruction);
    if (right.instructionBytes != got.instructionBytes) std::printf("   bytes certo %u veio %u\n", right.instructionBytes, got.instructionBytes);
    if (right.exclusiveBytes != got.exclusiveBytes) std::printf("   exclusiva certa %u veio %u\n", right.exclusiveBytes, got.exclusiveBytes);
    if (right.retired != got.retired) std::printf("   retired certo %llu veio %llu\n", (unsigned long long)right.retired, (unsigned long long)got.retired);
    for (int n = 0; n < 32; ++n) if (right.d[n] != got.d[n]) std::printf("   d%d certo %016llx veio %016llx\n", n, (unsigned long long)right.d[n], (unsigned long long)got.d[n]);
}

int main(int argc, char** argv)
{
    static constexpr Types::U32 WRONG_LIMIT = 12;

    const Types::U64 programs = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 100000;
    const bool verbose = std::getenv("DETALHE") != nullptr;

    generator.seed(argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 1);

    Memory::Config config = {};
    config.ramBase = RAM;
    config.ramSize = 0x100000;

    if (!Types::IsOk(Memory::Initialise(config)) || !Types::IsOk(Mmu::Initialise()) || !Types::IsOk(Decoder::Initialise())) return 3;

    Interpreter::Initialise();

    static CpuState::Core cores[2];
    alignas(64) static Arm32Translator::Frame frames[2];

    for (Types::U32 core = 0; core < 2; ++core)
    {
        const Types::U64 table = TABLES + core * 0x8000;

        for (Types::U32 page = 0; page < CODE_PAGES; ++page) Map(table, CODE_VA + page * 4096, CODE + page * 4096, true);
        // Neighbours to the guest are not neighbours in memory, so an access across pages cannot come out right by chance.
        for (Types::U32 page = 0; page < DATA_PAGES; ++page)
        {
            Map(table, DATA_VA + page * 4096, DATA + core * DATA_BYTES + (DATA_PAGES - 1 - page) * 4096, page == READ_ONLY_PAGE);
        }


        Mmu::Context context = {};
        context.ttbr0 = table;
        context.tcr = 39;
        context.mair = 0xFF;
        context.enabled = true;
        context.regime = Mmu::REGIME_TWO_RANGES;
        context.asid = 1;
        Mmu::SetContext(core, context);
        CpuState::Reset(cores[core], core);
        cores[core].currentEl = 0;
        cores[core].spSel = 0;
        Arm32::Reset(frames[core].state);
    }

    // Barriers and pairs differ when the cores run at the same time.
    Arm32Translator::Cache* cache = Arm32Translator::Create(Chance(50));
    if (cache == nullptr || !Mmu::FastAccessPlain(0)) return 4;

    Types::U8* code = static_cast<Types::U8*>(Memory::ResolveHost(CODE, CODE_PAGES * 4096));
    Types::U8* data[2] = {static_cast<Types::U8*>(Memory::ResolveHost(DATA, DATA_BYTES)), static_cast<Types::U8*>(Memory::ResolveHost(DATA + DATA_BYTES, DATA_BYTES))};
    Arm32::State& got = frames[0].state;
    Arm32::State& right = frames[1].state;
    std::map<Types::U32, Types::U64> tally[2];
    Types::U64 compared = 0;
    Types::U64 runs = 0;
    Types::U64 wrong = 0;

    for (Types::U64 program = 0; program < programs && wrong < WRONG_LIMIT; ++program)
    {
        const bool thumb = Chance(60);
        const Types::U32 offset = (Chance(10) ? 4096u - Random() % 48u : Random() % (CODE_PAGES * 4096 - 64)) & ~3u;

        mix = Chance(35) ? Mix::Quiet : Chance(70) ? Mix::Memory : Mix::Any;
        WriteProgram(code, offset, 1 + Random() % (mix == Mix::Quiet ? 60 : 24), thumb);
        Translator::CodeChanged(code + offset);
        Translator::CodeChanged(code + offset + 4096);

        if ((program & 63u) == 0)
        {
            for (Types::U32 word = 0; word < DATA_BYTES; word += 4)
            {
                const Types::U32 value = Chance(25) ? CodeAddress() : Value();

                std::memcpy(data[0] + word, &value, 4);
            }

            std::memcpy(data[1], data[0], DATA_BYTES);
        }

        if (Chance(3)) Mmu::InvalidateAll();

        // Most of the pages at hand most of the time.
        for (Types::U32 page = 0; page < DATA_PAGES && Chance(97); ++page)
        {
            Types::Status status = Types::Status::Ok;
            const Types::U32 address = DATA_VA + page * 4096;
            const Types::U64 value = Mmu::Read(cores[0], address, Types::AccessSize::Word, status);

            if (page != READ_ONLY_PAGE) Mmu::Write(cores[0], address, value, Types::AccessSize::Word, status);
        }

        got.cpsr = 0x10u | (thumb ? 0x20u : 0u);
        got.exclusiveBytes = Chance(20) ? 4 : 0;
        Shuffle(got);
        got.r[15] = CODE_VA + offset;
        got.fetchWindow.valid = false;
        right = got;

        for (Types::U32 round = 0; round < 24; ++round)
        {
            const Types::U32 pc = got.r[15];
            const bool inThumb = (got.cpsr & 0x20u) != 0;

            // An undefined form that writes the pc may leave it anywhere.
            if (pc < CODE_VA || pc >= CODE_VA + CODE_PAGES * 4096 - 4 || (pc & (inThumb ? 1u : 3u)) != 0) break;

            const Arm32::State before = got;
            const Types::U32 raised = Chance(2) ? 1 : 0;
            Arm32Translator::Request request = {};
            Arm32Translator::Run run = {};
            bool skipped = false;

            request.location = code + (pc - CODE_VA);
            request.available = 4096u - (pc & 4095u);
            request.budget = 1 + Random() % 200;
            request.signals = &raised;
            request.signalMask = 0xFFFFFFu;
            request.withoutStores = Chance(3);

            for (Types::U32 attempt = 0; attempt < 14 && run.done == 0; ++attempt)
            {
                run = Arm32Translator::Execute(*cache, frames[0], cores[0], request);
                if (run.done == 0 && !SameState(before, got)) { std::printf("DIFERE sem executar\n"); ++wrong; }
            }

            if (run.done != 0)
            {
                Types::U32 lastPc = 0;
                bool failed = run.done > request.budget;
                std::string history;

                ++runs;

                for (Types::U32 step = 0; step < run.done && !failed; ++step)
                {
                    const bool stepThumb = (right.cpsr & 0x20u) != 0;

                    lastPc = right.r[15];
                    failed = Arm32::Step(right, cores[1], Counter) != Arm32::Result::Continue;
                    ++compared;

                    if (verbose)
                    {
                        const Arm32Decoder::Operation op = !stepThumb ? Arm32Decoder::DecodeArm(right.instruction)
                                                           : right.instructionBytes == 2 ? Arm32Decoder::DecodeThumb(right.instruction, false)
                                                                                         : Arm32Decoder::DecodeThumbWide(right.instruction, false);
                        ++tally[stepThumb ? 1 : 0][static_cast<Types::U32>(op.kind)];
                    }

                    if (history.size() < 2000)
                    {
                        char text[48];

                        std::snprintf(text, sizeof(text), " %x:%0*x", lastPc, static_cast<int>(right.instructionBytes * 2), right.instruction);
                        history += text;
                    }
                }

                if (failed || lastPc != run.lastPc || !SameState(right, got))
                {
                    ++wrong;
                    std::printf("DIFERE %s programa %llu feitas %u%s ultimo certo %08x veio %08x\n   codigo%s\n", inThumb ? "thumb" : "arm", (unsigned long long)program,
                                run.done, failed ? " FALHA no passo a passo" : "", lastPc, run.lastPc, history.c_str());
                    std::printf("   antes cpsr %08x fpscr %08x", before.cpsr, before.fpscr);
                    for (int n = 0; n < 15; ++n) std::printf(" r%d=%08x", n, before.r[n]);
                    std::printf("\n");
                    PrintDifference(right, got);
                    break;
                }
            }

            if (run.done == 0 || run.interpret)
            {
                const Arm32::Result first = Arm32::Step(got, cores[0], Counter);
                const Arm32::Result second = Arm32::Step(right, cores[1], Counter);

                if (first != second || !SameState(right, got))
                {
                    ++wrong;
                    std::printf("DIFERE no interpretador depois do bloco, instrucao %08x\n", right.instruction);
                    PrintDifference(right, got);
                    break;
                }

                if (first == Arm32::Result::MemoryFault || first == Arm32::Result::Undefined)
                {
                    // On past it, with other registers.
                    got.r[15] += got.instructionBytes;
                    got.cpsr &= ~0x0600FC00u;
                    right.r[15] = got.r[15];
                    right.cpsr = got.cpsr;
                    skipped = true;
                }
            }

            if ((got.cpsr & 0x0600FC00u) == 0 && (skipped || Chance(40)))
            {
                Shuffle(got);
                got.r[15] = right.r[15];
                got.cpsr = (got.cpsr & ~0x20u) | (right.cpsr & 0x20u);
                const Mmu::FetchWindow window = right.fetchWindow;
                right = got;
                right.fetchWindow = window;
            }
        }

        if (std::memcmp(data[0], data[1], DATA_BYTES) != 0)
        {
            ++wrong;
            std::printf("DIFERE a memoria depois do programa %llu\n", (unsigned long long)program);
            std::memcpy(data[1], data[0], DATA_BYTES);
        }
    }

    std::printf("programas %llu, execucoes traduzidas %llu, instrucoes comparadas %llu, diferentes %llu\n", (unsigned long long)programs, (unsigned long long)runs,
                (unsigned long long)compared, (unsigned long long)wrong);

    if (verbose)
    {
        for (int set = 0; set < 2; ++set)
        {
            for (const auto& [kind, count] : tally[set]) std::printf("  %s tipo %u: %llu\n", set == 0 ? "arm" : "thumb", kind, (unsigned long long)count);
        }
    }

    return wrong == 0 ? 0 : 1;
}
