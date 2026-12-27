#pragma once

#include "Types.hpp"

#include <string>

namespace UfsLayout
{
    using ReadFunction = bool (*)(Types::U64 offset, void* destination, Types::U64 length);
    using WriteFunction = bool (*)(Types::U64 offset, const void* source, Types::U64 length);
    using DiscardFunction = bool (*)(Types::U64 offset, Types::U64 length);

    static constexpr Types::U32 MAX_LUNS = 6;
    static constexpr Types::U32 MAX_PARTITIONS = 128;
    static constexpr Types::U32 BLOCK_BYTES = 4096;
    static constexpr Types::U32 ENTRY_COUNT = 128;
    static constexpr Types::U32 ENTRY_BYTES = 128;
    static constexpr Types::U32 ENTRY_BLOCKS = ENTRY_COUNT * ENTRY_BYTES / BLOCK_BYTES;
    static constexpr Types::U32 HEAD_BLOCKS = 2 + ENTRY_BLOCKS;
    static constexpr Types::U32 TAIL_BLOCKS = ENTRY_BLOCKS + 1;
    static constexpr Types::U32 BOOT_LUN = 1;
    static constexpr Types::U32 NAME_BYTES = 72;

    // Marca opcional de LUN numa entrada do GPT único do disco: bit 59 dos atributos = marcada, bits 56..58 = LUN.
    // O builder do M52 (tools/m52/build-disk.py) a escreve porque duas LUNs do M52 começam pelo mesmo nome (xbl). Sem
    // marca vale a regra por nome (LUN_STARTS), como no disco do S23. A marca é apagada nas entradas que o kernel vê.
    static constexpr Types::U64 LUN_TAG_VALID = 1ull << 59;
    static constexpr Types::U32 LUN_TAG_SHIFT = 56;
    static constexpr Types::U64 LUN_TAG_MASK = 0x7ull;

    struct LunStart
    {
        const char* firstPartition;
        Types::U32 lun;
    };

    struct TypeGuid
    {
        const char* partition;
        const char* guid;
    };

    bool ParseGuid(const char* text, Types::U8* bytes);

    Types::Status Build(ReadFunction read);
    void Clear();

    bool Active();
    Types::U32 LunCount();
    Types::U64 BlockCount(Types::U32 lun);
    Types::U32 PartitionCount(Types::U32 lun);

    bool Read(Types::U32 lun, Types::U64 lba, Types::U64 blocks, Types::U8* destination, ReadFunction read);
    bool Write(Types::U32 lun, Types::U64 lba, Types::U64 blocks, const Types::U8* source, WriteFunction write);
    bool Discard(Types::U32 lun, Types::U64 lba, Types::U64 blocks, DiscardFunction discard);

    struct PartitionUsage
    {
        char name[NAME_BYTES / 2 + 1];
        Types::U64 backingOffset;
        Types::U64 writtenBytes;
        Types::U64 zeroBytes;
        Types::U64 discardedBytes;
    };

    bool ZeroBlock(const Types::U8* block);
    void MapUsage(ReadFunction read);
    void RecordWrite(Types::U64 offset, const void* source, Types::U64 length);
    void RecordDiscard(Types::U64 offset, Types::U64 length);
    Types::U32 Usage(PartitionUsage* usage, Types::U32 capacity);
    bool FindRange(const char* name, Types::U64& backingOffset, Types::U64& length);
    void UsageLine(std::string& out, Types::U32 top);
}
