#pragma once

#include "Types.hpp"

namespace GpuMemory
{
    static constexpr Types::U32 PAGE_BYTES = 4096u;
    static constexpr Types::U64 PAGE_OFFSET_MASK = PAGE_BYTES - 1ull;
    static constexpr Types::U32 CACHE_SLOTS = 8192u;
    static constexpr const char* RECORD_ENV = "DM2Q_GPU_RECORD";

    using PageFunction = Types::U8* (*)(void* opaque, Types::U64 page, bool write);

    struct Space
    {
        PageFunction page;
        void* opaque;
    };

    struct Overlay
    {
        const Space* base;
        Types::U64 iova;
        Types::U8* bytes;
        Types::U64 length;
    };

    struct HostRegion
    {
        Types::U8* base;
        Types::U64 length;
        Types::U64 id;
    };

    void RegisterHostRegion(Types::U8* base, Types::U64 length);
    void UnregisterHostRegion(Types::U8* base);
    bool FindHostRegion(const Types::U8* host, HostRegion& region);
    Types::U64 HostRegionGeneration();

    Space OverlaySpace(Overlay* overlay);

    bool Read(const Space& space, Types::U64 iova, void* data, Types::U64 bytes);
    bool Write(const Space& space, Types::U64 iova, const void* data, Types::U64 bytes);
    Types::U64 WriteGeneration();
    // Para quem escreve por um ponteiro do host em vez de Write: muda a geração (sem contar quantas vezes).
    void NoteWrite();
    bool Read32(const Space& space, Types::U64 iova, Types::U32& value);
    bool Write32(const Space& space, Types::U64 iova, Types::U32 value);
    bool Write64(const Space& space, Types::U64 iova, Types::U64 value);

    void BeginLive(Types::U64 pageTable);
    Space LiveSpace();
    void EndLive();
    Types::U64 LiveFaults();
    Types::U64 LivePagesResolved();

    bool OpenRecording(const char* path);
    bool OpenRecordingFromEnvironment();
    void CloseRecording();
    bool IsRecording();
    void RecordSubmission(const char* text);
    void RecordStream(Types::U64 ibIova, Types::U32 ibDwords);
    Types::U64 RecordedPages();

    // Gravação dos envios do anel a6xx (DM2Q_GPU_RECORD_RING=arquivo): cada página é gravada no primeiro toque, pelo endereço
    // físico, então o repetidor (tools/gpureplay) refaz o envio sem o Android. DM2Q_GPU_RECORD_RING_MAX limita os envios.
    static constexpr const char* RECORD_RING_ENV = "DM2Q_GPU_RECORD_RING";
    static constexpr const char* RECORD_RING_MAX_ENV = "DM2Q_GPU_RECORD_RING_MAX";
    static constexpr Types::U32 RING_MAGIC = 0x474E4952u;
    static constexpr Types::U32 RING_PAGE = 1u;
    static constexpr Types::U32 RING_SUBMIT = 2u;

    struct RingPage
    {
        Types::U64 pageTable;
        Types::U64 iova;
        Types::U64 physical;
        Types::U64 bytes;
    };

    struct RingSubmit
    {
        Types::U64 pageTable;
        Types::U32 slot;
        Types::U32 sequence;
        Types::U32 dwords;
        Types::U32 highestBankBit;
        Types::U32 draws;
        Types::U32 micros;
    };

    void BeginRingRecord();
    void EndRingRecord(const RingSubmit& submit, const Types::U32* words);
}
