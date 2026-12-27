// Como o runner.cpp, mas para instruções que mexem na memória, no SP e no PC (ver cpudiff-mem.py).
// O arquivo começa com a página de dados inicial, igual para todos os testes; cada registro devolve a página depois da instrução.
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
    Types::U32 raw;
    Types::U32 nzcv;
    Types::U32 status;
    Types::U32 reserved;
    Types::U64 x[8];
    Types::U64 link;
    Types::U64 sp;
    Types::U64 pc;
    Types::U64 padding;
    CpuState::Vector v[8];
};

int main(int argc, char** argv)
{
    if (argc != 3) return 2;

    std::FILE* in = std::fopen(argv[1], "rb");
    std::FILE* out = std::fopen(argv[2], "wb");
    static unsigned char page[4096];
    static CpuState::Core core;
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
        CpuState::Reset(core, 0);
        core.currentEl = 1;
        core.spSel = 0;
        core.pc = CODE;
        CpuState::UnpackNzcv(core, record.nzcv);
        std::memcpy(core.x, record.x, sizeof(record.x));
        core.x[30] = record.link;
        CpuState::WriteGprOrSp(core, 31, record.sp);
        std::memcpy(core.v, record.v, sizeof(record.v));

        Decoder::Instruction instruction;
        Types::Status status = Decoder::Decode(record.raw, instruction);

        if (Types::IsOk(status)) status = Interpreter::Execute(core, instruction);

        record.status = static_cast<Types::U32>(status);
        record.nzcv = CpuState::PackNzcv(core);
        std::memcpy(record.x, core.x, sizeof(record.x));
        record.link = core.x[30];
        record.sp = CpuState::ReadGprOrSp(core, 31);
        record.pc = core.pc;
        std::memcpy(record.v, core.v, sizeof(record.v));
        Memory::ReadBlock(DATA, after, sizeof(after));
        std::fwrite(&record, sizeof(record), 1, out);
        std::fwrite(after, sizeof(after), 1, out);
    }

    std::fclose(out);
    std::fclose(in);

    return 0;
}
