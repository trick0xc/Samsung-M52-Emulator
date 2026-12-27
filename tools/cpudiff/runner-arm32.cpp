// Executa instruções ARM e Thumb-2 isoladas no interpretador de 32 bits, para comparar com o Unicorn (ver cpudiff-arm32.py).
// O arquivo começa com a página de dados inicial; cada registro devolve a página depois da instrução.
#include "Arm32.hpp"
#include "CpuState.hpp"
#include "Decoder.hpp"
#include "Interpreter.hpp"
#include "Memory.hpp"
#include "Mmu.hpp"

#include <cstdio>
#include <cstring>

static constexpr Types::U64 RAM = 0x80000000ull;
static constexpr Types::U64 CODE = RAM + 0x10000;
static constexpr Types::U64 DATA = RAM + 0x20000;

struct Record
{
    unsigned char code[4];
    Types::U32 cpsr;
    Types::U32 fpscr;
    Types::U32 result;
    Types::U32 r[16];
    Types::U64 d[32];
};

int main(int argc, char** argv)
{
    if (argc != 3) return 2;

    std::FILE* in = std::fopen(argv[1], "rb");
    std::FILE* out = std::fopen(argv[2], "wb");
    static unsigned char page[4096];
    static CpuState::Core core;
    static Arm32::State state;
    Memory::Config config = {};
    config.ramBase = RAM;
    config.ramSize = 0x100000;

    if (in == nullptr || out == nullptr || std::fread(page, sizeof(page), 1, in) != 1) return 2;
    if (!Types::IsOk(Memory::Initialise(config)) || !Types::IsOk(Mmu::Initialise()) || !Types::IsOk(Decoder::Initialise())) return 3;

    Interpreter::Initialise();

    Record record;

    while (std::fread(&record, sizeof(record), 1, in) == 1)
    {
        static unsigned char after[4096];

        Memory::WriteBlock(DATA, page, sizeof(page));
        Memory::WriteBlock(CODE, record.code, sizeof(record.code));
        CpuState::Reset(core, 0);
        Arm32::Reset(state);
        std::memcpy(state.r, record.r, sizeof(state.r));
        std::memcpy(state.d, record.d, sizeof(state.d));
        state.cpsr = record.cpsr;
        state.fpscr = record.fpscr;
        state.floatingEnabled = true;

        record.result = static_cast<Types::U32>(Arm32::Step(state, core));
        record.cpsr = state.cpsr;
        record.fpscr = state.fpscr;
        std::memcpy(record.r, state.r, sizeof(state.r));
        std::memcpy(record.d, state.d, sizeof(state.d));
        Memory::ReadBlock(DATA, after, sizeof(after));
        std::fwrite(&record, sizeof(record), 1, out);
        std::fwrite(after, sizeof(after), 1, out);
    }

    std::fclose(out);
    std::fclose(in);

    return 0;
}
