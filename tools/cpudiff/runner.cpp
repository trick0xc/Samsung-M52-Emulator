// Executa instruções isoladas no interpretador do emulador, para comparar com outra implementação (ver cpudiff.py).
// Entrada e saída são registros binários de tamanho fixo.
#include "CpuState.hpp"
#include "Decoder.hpp"
#include "Interpreter.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

struct Record
{
    Types::U32 raw;
    Types::U32 nzcv;
    Types::U32 fpcr;
    Types::U32 status;
    Types::U64 x[8];
    CpuState::Vector v[8];
};

int main(int argc, char** argv)
{
    if (argc != 3) return 2;

    std::FILE* in = std::fopen(argv[1], "rb");
    std::FILE* out = std::fopen(argv[2], "wb");

    if (in == nullptr || out == nullptr) return 2;

    Interpreter::Initialise();

    static CpuState::Core core;
    std::vector<Record> batch(4096);
    std::size_t count = 0;

    while ((count = std::fread(batch.data(), sizeof(Record), batch.size(), in)) != 0)
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            Record& record = batch[index];

            CpuState::Reset(core, 0);
            core.currentEl = 0;
            core.pc = 0x10000;
            core.fpcr = record.fpcr;
            CpuState::UnpackNzcv(core, record.nzcv);
            std::memcpy(core.x, record.x, sizeof(record.x));
            std::memcpy(core.v, record.v, sizeof(record.v));

            Decoder::Instruction instruction;
            Types::Status status = Decoder::Decode(record.raw, instruction);

            if (Types::IsOk(status)) status = Interpreter::Execute(core, instruction);
            if (Types::IsOk(status) && core.pc != 0x10004) status = Types::Status::Fault;

            record.status = static_cast<Types::U32>(status);
            record.nzcv = CpuState::PackNzcv(core);
            std::memcpy(record.x, core.x, sizeof(record.x));
            std::memcpy(record.v, core.v, sizeof(record.v));
        }

        std::fwrite(batch.data(), sizeof(Record), count, out);
    }

    std::fclose(out);
    std::fclose(in);

    return 0;
}
