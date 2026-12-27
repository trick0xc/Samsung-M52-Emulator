#pragma once

#include "Types.hpp"
#include "CpuState.hpp"

#include <mutex>

namespace Mmu
{
    static constexpr Types::U32 FAST_SLOTS = 2048;
    static constexpr Types::U32 FAST_SLOT_MASK = FAST_SLOTS - 1;
    static constexpr Types::U32 FAST_KIND_COUNT = 6;
    static constexpr Types::U32 FAST_HASH_SHIFT = 12;
    static constexpr Types::U64 FAST_CONTEXT_STATE_MASK = 0x00FFFF0000000003ull;

    struct FastEntry
    {
        Types::U64 page;
        Types::U64 context;
        Types::U64 hostDelta;
        Types::U64 packed;
    };

    struct FastTable
    {
        Types::U64 coreWords[FAST_KIND_COUNT][Types::NUM_CORES];
        FastEntry entries[FAST_KIND_COUNT][FAST_SLOTS];
    };

    struct TranslationResult
    {
        Types::GuestPhys physicalAddress;
        bool writable;
        bool executable;
        bool device;
        Types::U8 memoryAttributes;
        Types::HostPtr host;
    };

    struct FaultInfo
    {
        Types::GuestVirt address;
        Types::U32 faultStatusCode;
        Types::AccessType accessType;
        Types::U8 level;
    };

    struct FetchWindow
    {
        Types::U64 page;
        Types::GuestPhys physicalPage;
        const Types::U8* host;
        const Types::U64* leaf;
        const Types::U64* parent;
        Types::U64 leafValue;
        Types::U64 parentValue;
        bool valid;
    };

    static constexpr Types::U8 REGIME_LEGACY = 0;
    static constexpr Types::U8 REGIME_TWO_RANGES = 1;
    static constexpr Types::U8 REGIME_SINGLE_RANGE = 2;

    struct Context
    {
        Types::U64 ttbr0;
        Types::U64 ttbr1;
        Types::U64 tcr;
        Types::U64 mair;
        Types::U64 sctlr;
        Types::U16 asid;
        bool enabled;
        Types::U8 regime;
        bool secure;
    };

    Types::Status Initialise();
    void Shutdown();

    void SetValidatedCaching(bool enabled);
    bool ValidatedCaching();
    // For translated code, which does the lookup of the fast path itself: an entry answers for a page when its context is the
    // core's state word masked with FAST_CONTEXT_STATE_MASK, joined with the core word. Only while FastAccessPlain holds: no
    // alignment checking, and tags that StripTag alone settles. The addresses last as long as the thread.
    bool FastAccessPlain(Types::U32 coreIndex);
    const FastEntry* FastEntries(Types::AccessType accessType);
    const Types::U64* FastCoreWord(Types::AccessType accessType, Types::U32 coreIndex);
    // Moves whenever a translation for execution that this thread has cached may have ceased to hold: whole address spaces, or a
    // page noted in FastExecuted since the last move. Another process taking the core is no loss, because its translations
    // carry another ASID: whoever remembers code by its address has to keep the ASID with it.
    const Types::U64* FastLosses();
    static constexpr Types::U32 EXECUTED_WORDS = 256;
    Types::U64* FastExecuted();

    inline void NoteExecuted(Types::U64* executed, Types::GuestVirt address)
    {
        const Types::U64 page = address >> Types::PAGE_SHIFT;
        const Types::U32 bit = static_cast<Types::U32>(page ^ (page >> 14)) & (EXECUTED_WORDS * 64u - 1u);

        executed[bit / 64u] |= Types::U64(1) << (bit % 64u);
    }

    inline Types::U16 AsidOfCoreWord(Types::U64 coreWord) { return static_cast<Types::U16>(coreWord >> 8); }

    void SetThreadDeviceLock(std::mutex* deviceLock);
    std::mutex* ThreadDeviceLock();

    // Guest cores on several host threads: each thread caches the translations of the one core it runs, so broadcast TLB
    // maintenance is posted to the others and the DSB that follows waits until every running core has applied it.
    void PrepareCoreThread(Types::U32 coreIndex, std::mutex* deviceLock);
    void BeginSlice();
    void EndSlice();
    void BroadcastInvalidation(Types::U32 crm, Types::U32 op2, Types::U64 operand);
    void WaitForInvalidations();
    void ApplyRemoteInvalidations();

    // Host time all the cores together have spent waiting for the device lock.
    Types::U64 DeviceWaitNanos();

    // Holds the device lock of this thread, when it has one. Nests.
    class DeviceGuard
    {
    public:
        DeviceGuard();
        ~DeviceGuard();
        DeviceGuard(const DeviceGuard&) = delete;
        DeviceGuard& operator=(const DeviceGuard&) = delete;
    };
    bool ThreadAccessSecure();
    void PrepareThread();

    bool OpenFetchWindow(CpuState::Core& core, Types::GuestVirt address, FetchWindow& window, FaultInfo& fault);

    void SetContext(Types::U32 coreIndex, const Context& context);
    const Context& GetContext(Types::U32 coreIndex);

    // The host bytes of an instruction fetch at address when the fetch memo already holds its page for this core's
    // current context (same page, generation, ASID, EL and state; host-backed and executable), else nullptr: the caller
    // then takes Translate(), which checks permissions, raises faults and refills the memo. Small so that the per
    // instruction fetch does not build a TranslationResult.
    const Types::U8* FetchHostFast(CpuState::Core& core, Types::GuestVirt address);
    Types::Status Translate(CpuState::Core& core, Types::GuestVirt address, Types::AccessType accessType,
        TranslationResult& result, FaultInfo& fault);
    Types::Status TranslateCoherent(CpuState::Core& core, Types::GuestVirt address, Types::AccessType accessType,
        TranslationResult& result, FaultInfo& fault);
    void SetMonitorContext(Types::U32 coreIndex, const Context& context);

    Types::U64 Read(CpuState::Core& core, Types::GuestVirt address, Types::AccessSize size, Types::Status& status);
    void Write(CpuState::Core& core, Types::GuestVirt address, Types::U64 value, Types::AccessSize size, Types::Status& status);

    Types::GuestVirt StripTag(Types::GuestVirt address);

    void InvalidateAll();
    void InvalidateAsid(Types::U16 asid);
    void InvalidateVa(Types::GuestVirt address);
    void InvalidateRange(Types::GuestVirt start, Types::U64 length);
    void InvalidateByOperand(Types::U32 crm, Types::U32 op2, Types::U64 operand);

    bool IsRangeMaintenance(Types::U32 crm);
    Types::GuestVirt AddressFromOperand(Types::U64 operand);
    Types::U64 PageCountFromRangeOperand(Types::U64 operand);

    const FaultInfo& LastFault(Types::U32 coreIndex);

    Types::Status TranslateUnprivileged(CpuState::Core& core, Types::GuestVirt address, Types::AccessType accessType,
        TranslationResult& result, FaultInfo& fault);

    Types::U64 ReadUnprivileged(CpuState::Core& core, Types::GuestVirt address, Types::AccessSize size, Types::Status& status);
    void WriteUnprivileged(CpuState::Core& core, Types::GuestVirt address, Types::U64 value, Types::AccessSize size, Types::Status& status);
}
