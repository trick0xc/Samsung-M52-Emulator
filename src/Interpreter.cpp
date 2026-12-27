#include "Interpreter.hpp"
#include "Aarch32.hpp"

#include "Clock.hpp"
#include "Exception.hpp"
#include "Log.hpp"
#include "Mmu.hpp"
#include "Pac.hpp"
#include "SysReg.hpp"
#include "Translator.hpp"

#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>

#if defined(__SSSE3__)
#include <immintrin.h>
#endif

static constexpr Types::U64 INSTRUCTION_SIZE = 4;
static constexpr Types::U32 ZERO_REGISTER = 31;
static constexpr Types::U32 LINK_REGISTER = 30;
static constexpr Types::U64 TAG_SHIFT = 56;
static constexpr Types::U64 TAG_VALUE_MASK = 0x0F;
static constexpr Types::U64 TAG_FIELD_MASK = TAG_VALUE_MASK << TAG_SHIFT;
static constexpr Types::U64 PAGE_OFFSET_MASK = 0xFFF;
static constexpr Types::U64 TLBI_VA_MASK = (Types::U64(1) << 44) - 1;
static constexpr Types::U64 UNDEFINED_REPORT_LIMIT = 64;
static constexpr Types::U32 SYSTEM_REGISTER_ACCESS_MASK = 0xFFD00000;
static constexpr Types::U32 SYSTEM_REGISTER_ACCESS_VALUE = 0xD5100000;
static constexpr Types::U32 FSC_TRANSLATION_L3 = 0x07;
static constexpr Types::U32 FSC_PERMISSION_L3 = 0x0F;
static constexpr Types::U32 FSC_ALIGNMENT = 0x21;
static constexpr Types::U32 FSC_EXTERNAL_ABORT = 0x10;
static constexpr Types::U32 CRC32_POLYNOMIAL = 0xEDB88320;
static constexpr Types::U32 CRC32C_POLYNOMIAL = 0x82F63B78;
static constexpr Types::U32 IMM16_MASK = 0xFFFF;
static constexpr Types::U64 TAG_SEED_MULTIPLIER = 6364136223846793005ULL;
static constexpr Types::U64 TAG_SEED_INCREMENT = 1442695040888963407ULL;
static constexpr Types::I64 PAC_MODIFIER_SP = 1;
static constexpr Types::U32 SETF8_SIGN_BIT = 7;
static constexpr Types::U32 SETF16_SIGN_BIT = 15;
static constexpr Types::U32 FLAG_WIDTH = 64;
static constexpr Types::U32 SYS_CRN_CACHE = 7;
static constexpr Types::U32 SYS_CRN_TLBI = 8;
static constexpr Types::U32 AT_CRM = 8;
static constexpr Types::U32 AT_CRM_PAN = 9;
static constexpr Types::U32 CACHE_ZERO_OP1 = 3;
static constexpr Types::U32 CACHE_ZERO_CRM = 4;
static constexpr Types::U32 CACHE_ZERO_OP2 = 1;
static constexpr Types::U32 CACHE_ZERO_TAGGED_OP2 = 4;
static constexpr Types::U64 CACHE_ZERO_BLOCK_SIZE = 64;
static constexpr Types::U8 PAR_EL1_OP0 = 3;
static constexpr Types::U8 PAR_EL1_OP1 = 0;
static constexpr Types::U8 PAR_EL1_CRN = 7;
static constexpr Types::U8 PAR_EL1_CRM = 4;
static constexpr Types::U8 PAR_EL1_OP2 = 0;
static constexpr Types::U64 PAR_FAULT_BIT = Types::U64(1) << 0;
static constexpr Types::U64 PAR_NON_SECURE_BIT = Types::U64(1) << 9;
static constexpr Types::U64 PAR_LONG_FORMAT_BIT = Types::U64(1) << 11;
static constexpr Types::U32 PAR_FAULT_STATUS_SHIFT = 1;
static constexpr Types::U64 PAR_FAULT_STATUS_MASK = 0x3F;
static constexpr Types::U32 PAR_SHAREABILITY_SHIFT = 7;
static constexpr Types::U32 PAR_ATTRIBUTES_SHIFT = 56;
static constexpr Types::U64 PAR_ADDRESS_MASK = 0x000FFFFFFFFFF000ull;
static constexpr Types::U64 SHAREABILITY_OUTER = 2;
static constexpr Types::U64 SHAREABILITY_INNER = 3;

struct alignas(64) ExclusiveRecord
{
    Types::U64 address;
    Types::U64 size;
    bool valid;
    Types::U64 value[2];
};

static ExclusiveRecord gExclusive[Types::NUM_CORES];
// Set once, before any worker starts: guest cores then run on several host threads at the same time. The atomics become host
// atomics, and a store exclusive succeeds when memory still holds what the load exclusive read.
static bool gParallel = false;
static thread_local Types::U64 gSystemSequence = 0;
static Types::U64 gUndefinedReports = 0;
static Types::U32 gUndefinedSeen[UNDEFINED_REPORT_LIMIT] = {};
static thread_local Types::U32 gDecodedWord = 0;
static constexpr Types::U32 SEQUENCE_CRN_MASK = (1u << 1) | (1u << 2) | (1u << 10) | (1u << 12) | (1u << 14);

static void NoteSystemRegisterWrite(Types::U32 raw)
{
    if (!Interpreter::WriteAdvancesSystemSequence(raw)) return;

    gSystemSequence = gSystemSequence + 1;
}

bool Interpreter::WriteAdvancesSystemSequence(Types::U32 raw)
{
    const Types::U32 crn = (raw >> 12) & 0xF;

    return ((SEQUENCE_CRN_MASK >> crn) & 1u) != 0;
}
static std::atomic_flag gMemoryLock = ATOMIC_FLAG_INIT;
static std::atomic<Types::U32> gExclusiveAny{0};
static std::atomic<Types::U64> gTagSeed;

static void AcquireMemoryLock()
{
    while (gMemoryLock.test_and_set(std::memory_order_acquire))
    {
    }
}

static void ReleaseMemoryLock()
{
    gMemoryLock.clear(std::memory_order_release);
}

static void ClearMonitorFor(const CpuState::Core& core)
{
    AcquireMemoryLock();
    gExclusive[core.coreIndex % Types::NUM_CORES].valid = false;
    ReleaseMemoryLock();
}

static Types::U32 WidthOf(bool is64Bit)
{
    return is64Bit ? 64u : 32u;
}

static Types::U64 Truncate(Types::U64 value, Types::U32 width)
{
    if (width >= 64) return value;

    return value & ((Types::U64(1) << width) - 1);
}

static Types::U64 SignExtendBits(Types::U64 value, Types::U32 bits)
{
    if (bits == 0 || bits >= 64) return value;

    const Types::U64 signBit = Types::U64(1) << (bits - 1);
    const Types::U64 masked = value & ((Types::U64(1) << bits) - 1);

    return (masked ^ signBit) - signBit;
}

static Types::U64 OnesMask(Types::U32 count)
{
    if (count >= 64) return ~Types::U64(0);
    if (count == 0) return 0;

    return (Types::U64(1) << count) - 1;
}

static Types::U64 RotateRight(Types::U64 value, Types::U32 amount, Types::U32 width)
{
    const Types::U64 masked = Truncate(value, width);
    const Types::U32 rotation = amount % width;

    if (rotation == 0) return masked;

    return Truncate((masked >> rotation) | (masked << (width - rotation)), width);
}

static bool IsAligned(Types::U64 address, Types::U64 size)
{
    if (size == 0) return true;

    return (address % size) == 0;
}

static Types::U64 AddWithCarry(Types::U64 left, Types::U64 right, Types::U64 carryIn, Types::U32 width, CpuState::Flags& flags)
{
    const Types::U64 a = Truncate(left, width);
    const Types::U64 b = Truncate(right, width);
    const Types::U64 carry = carryIn != 0 ? 1u : 0u;

    Types::U64 result = 0;
    bool carryOut = false;

    if (width >= 64)
    {
        const Types::U64 sum = a + b + carry;
        result = sum;
        carryOut = (sum < a) || (carry != 0 && sum == a);
    }
    else
    {
        const Types::U64 sum = a + b + carry;
        result = Truncate(sum, width);
        carryOut = ((sum >> width) & 1) != 0;
    }

    const Types::U64 signMask = Types::U64(1) << (width - 1);
    const bool signA = (a & signMask) != 0;
    const bool signB = (b & signMask) != 0;
    const bool signR = (result & signMask) != 0;

    flags.n = signR ? 1 : 0;
    flags.z = result == 0 ? 1 : 0;
    flags.c = carryOut ? 1 : 0;
    flags.v = (signA == signB && signR != signA) ? 1 : 0;

    return result;
}

static void SetLogicalFlags(CpuState::Core& core, Types::U64 result, Types::U32 width)
{
    const Types::U64 signMask = Types::U64(1) << (width - 1);

    core.flags.n = (result & signMask) != 0 ? 1 : 0;
    core.flags.z = result == 0 ? 1 : 0;
    core.flags.c = 0;
    core.flags.v = 0;
}

static Types::U64 ArithmeticShiftRight(Types::U64 value, Types::U32 amount, Types::U32 width)
{
    const Types::I64 extended = static_cast<Types::I64>(SignExtendBits(value, width));

    return Truncate(static_cast<Types::U64>(extended >> amount), width);
}

static Types::U64 ShiftValue(Types::U64 value, Decoder::ShiftType type, Types::U32 amount, Types::U32 width)
{
    const Types::U64 masked = Truncate(value, width);
    const Types::U32 shift = amount % width;

    if (shift == 0) return masked;

    switch (type)
    {
        case Decoder::ShiftType::Lsl: return Truncate(masked << shift, width);
        case Decoder::ShiftType::Lsr: return masked >> shift;
        case Decoder::ShiftType::Asr: return ArithmeticShiftRight(masked, shift, width);
        case Decoder::ShiftType::Ror: return RotateRight(masked, shift, width);
    }

    return masked;
}

static Types::U64 ExtendValue(Types::U64 value, Decoder::ExtendType type, Types::U32 amount)
{
    Types::U64 extended = value;

    switch (type)
    {
        case Decoder::ExtendType::Uxtb: extended = value & 0xFF; break;
        case Decoder::ExtendType::Uxth: extended = value & 0xFFFF; break;
        case Decoder::ExtendType::Uxtw: extended = value & 0xFFFFFFFF; break;
        case Decoder::ExtendType::Uxtx: extended = value; break;
        case Decoder::ExtendType::Sxtb: extended = SignExtendBits(value, 8); break;
        case Decoder::ExtendType::Sxth: extended = SignExtendBits(value, 16); break;
        case Decoder::ExtendType::Sxtw: extended = SignExtendBits(value, 32); break;
        case Decoder::ExtendType::Sxtx: extended = value; break;
    }

    return extended << (amount & 63);
}

static Types::U64 CountLeadingZeros(Types::U64 value, Types::U32 width)
{
    Types::U64 count = 0;

    for (Types::U32 index = width; index > 0; --index)
    {
        if (((value >> (index - 1)) & 1) != 0) break;
        count += 1;
    }

    return count;
}

static Types::U64 CountLeadingSigns(Types::U64 value, Types::U32 width)
{
    const Types::U64 sign = (value >> (width - 1)) & 1;
    Types::U64 count = 0;

    for (Types::U32 index = width - 1; index > 0; --index)
    {
        if (((value >> (index - 1)) & 1) != sign) break;
        count += 1;
    }

    return count;
}

static Types::U64 ReverseBits(Types::U64 value, Types::U32 width)
{
    Types::U64 result = 0;

    for (Types::U32 index = 0; index < width; ++index)
    {
        if (((value >> index) & 1) == 0) continue;
        result |= Types::U64(1) << (width - 1 - index);
    }

    return result;
}

static Types::U64 ReverseBytes(Types::U64 value, Types::U32 containerBits, Types::U32 width)
{
    const Types::U32 containerBytes = containerBits / 8;
    const Types::U32 totalBytes = width / 8;
    Types::U64 result = 0;

    for (Types::U32 index = 0; index < totalBytes; ++index)
    {
        const Types::U32 container = index / containerBytes;
        const Types::U32 inContainer = index % containerBytes;
        const Types::U32 target = (container * containerBytes) + (containerBytes - 1 - inContainer);
        const Types::U64 byteValue = (value >> (index * 8)) & 0xFF;

        result |= byteValue << (target * 8);
    }

    return result;
}

static Types::U32 ComputeCrc(Types::U32 accumulator, Types::U64 value, Types::U32 bytes, Types::U32 polynomial)
{
    Types::U32 crc = accumulator;

    for (Types::U32 index = 0; index < bytes; ++index)
    {
        crc ^= static_cast<Types::U32>((value >> (index * 8)) & 0xFF);

        for (Types::U32 bit = 0; bit < 8; ++bit)
        {
            const Types::U32 lowBit = crc & 1;
            crc >>= 1;
            if (lowBit != 0) crc ^= polynomial;
        }
    }

    return crc;
}

static Types::AccessSize SizeFromBytes(Types::U32 bytes)
{
    switch (bytes)
    {
        case 1: return Types::AccessSize::Byte;
        case 2: return Types::AccessSize::Half;
        case 4: return Types::AccessSize::Word;
        case 16: return Types::AccessSize::Quadword;
        default: return Types::AccessSize::Doubleword;
    }
}

static void RequestExit(CpuState::Core& core, Types::U32 reason)
{
    std::atomic_ref<Types::U32> request(core.exitRequest);

    request.fetch_or(reason, std::memory_order_release);
}

static Types::U32 AccessBytes(const Decoder::Instruction& instruction)
{
    if (instruction.accessSize == 0) return instruction.is64Bit ? 8u : 4u;

    return instruction.accessSize;
}

static Types::Status ReadMemory(CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64& value)
{
    Types::Status status = Types::Status::Ok;

    value = Mmu::Read(core, address, SizeFromBytes(bytes), status);

    return status;
}

static Types::U64 gWatchAddress = 0;

static void NoteWatchedWrite(const CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64 value)
{
    if (gWatchAddress == 0) return;
    if (address + bytes <= gWatchAddress || address >= gWatchAddress + 4) return;

    LOG_INFO(Log::Category::Cpu, "watch: core%u pc=0x%llx wrote 0x%llx (%u bytes) at 0x%llx", core.coreIndex,
             static_cast<unsigned long long>(core.pc), static_cast<unsigned long long>(value), bytes,
             static_cast<unsigned long long>(address));
}

static Types::Status WriteMemory(CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64 value)
{
    Types::Status status = Types::Status::Ok;

    NoteWatchedWrite(core, address, bytes, value);

    Mmu::Write(core, address, Truncate(value, bytes * 8), SizeFromBytes(bytes), status);

    return status;
}

static Types::Status ReadMemoryUnprivileged(CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64& value)
{
    Types::Status status = Types::Status::Ok;

    value = Mmu::ReadUnprivileged(core, address, SizeFromBytes(bytes), status);

    return status;
}

static Types::Status WriteMemoryUnprivileged(CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64 value)
{
    Types::Status status = Types::Status::Ok;

    Mmu::WriteUnprivileged(core, address, Truncate(value, bytes * 8), SizeFromBytes(bytes), status);

    return status;
}

static void BreakExclusive(Types::U64 address, Types::U64 size)
{
    const Types::U64 end = address + size;
    Types::U32 remaining = 0;

    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        if (!gExclusive[index].valid) continue;

        const Types::U64 recordEnd = gExclusive[index].address + gExclusive[index].size;

        if (end <= gExclusive[index].address || recordEnd <= address)
        {
            remaining = remaining + 1;
            continue;
        }

        gExclusive[index].valid = false;
    }

    if (remaining == 0) gExclusiveAny.store(0, std::memory_order_relaxed);
}

static Types::Status StoreAndBreak(CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64 value)
{
    if (gParallel || gExclusiveAny.load(std::memory_order_acquire) == 0) return WriteMemory(core, address, bytes, value);

    AcquireMemoryLock();

    const Types::Status status = WriteMemory(core, address, bytes, value);
    if (Types::IsOk(status)) BreakExclusive(address, bytes);

    ReleaseMemoryLock();

    return status;
}

static Types::Status StoreAndBreakUnprivileged(CpuState::Core& core, Types::U64 address, Types::U32 bytes, Types::U64 value)
{
    if (gParallel) return WriteMemoryUnprivileged(core, address, bytes, value);

    AcquireMemoryLock();

    const Types::Status status = WriteMemoryUnprivileged(core, address, bytes, value);
    if (Types::IsOk(status)) BreakExclusive(address, bytes);

    ReleaseMemoryLock();

    return status;
}

static Types::U32 FaultCodeFor(CpuState::Core& core, Types::Status status)
{
    if (status == Types::Status::Unaligned) return FSC_ALIGNMENT;
    if (status == Types::Status::Unmapped) return FSC_EXTERNAL_ABORT;

    const Mmu::FaultInfo& fault = Mmu::LastFault(core.coreIndex);
    if (fault.faultStatusCode != 0) return fault.faultStatusCode;

    if (status == Types::Status::Permission) return FSC_PERMISSION_L3;

    return FSC_TRANSLATION_L3;
}

static Types::U64 FaultAddressWithin(CpuState::Core& core, Types::U64 address, Types::U64 length, Types::Status status)
{
    if (status != Types::Status::Fault && status != Types::Status::Permission) return address;

    const Mmu::FaultInfo& fault = Mmu::LastFault(core.coreIndex);

    if (fault.faultStatusCode == 0) return address;
    if (fault.address <= address) return address;
    if (fault.address >= address + length) return address;

    return fault.address;
}

static Types::Status TakeDataAbort(CpuState::Core& core, Types::U64& nextPc, Types::U64 address, Types::U64 length,
                                   Types::AccessType accessType, Types::Status status)
{
    address = FaultAddressWithin(core, address, length, status);

    Exception::RaiseDataAbort(core, address, accessType, FaultCodeFor(core, status));
    nextPc = core.pc;

    return Types::Status::Ok;
}

static Types::Status TakeException(CpuState::Core& core, Types::U64& nextPc, Exception::Kind kind, Exception::SyndromeClass syndromeClass,
                                   Types::U32 iss, Types::U64 faultAddress)
{
    Exception::Raise(core, kind, syndromeClass, iss, faultAddress);
    nextPc = core.pc;

    return Types::Status::Ok;
}

static bool IsEmulatedSystemRegisterAccess(const CpuState::Core& core, Types::U32 word)
{
    if (core.currentEl != 0) return false;

    return (word & SYSTEM_REGISTER_ACCESS_MASK) == SYSTEM_REGISTER_ACCESS_VALUE;
}

static void ReportUndefined(const CpuState::Core& core, Types::U64 pc)
{
    if (IsEmulatedSystemRegisterAccess(core, gDecodedWord)) return;
    if (gUndefinedReports >= UNDEFINED_REPORT_LIMIT) return;

    for (Types::U64 index = 0; index < gUndefinedReports; ++index)
    {
        if (gUndefinedSeen[index] == gDecodedWord) return;
    }

    gUndefinedSeen[gUndefinedReports] = gDecodedWord;
    gUndefinedReports = gUndefinedReports + 1;

    LOG_WARN(Log::Category::Cpu, "interpreter: undefined instruction 0x%08x at 0x%016llx el%u", gDecodedWord,
             static_cast<unsigned long long>(pc), core.currentEl);
}

static Types::Status TakeUndefined(CpuState::Core& core, Types::U64& nextPc)
{
    ReportUndefined(core, core.pc);
    Exception::RaiseUndefined(core);
    nextPc = core.pc;

    return Types::Status::Ok;
}

static Types::U64 InsertTag(Types::U64 pointer, Types::U64 tag)
{
    return (pointer & ~TAG_FIELD_MASK) | ((tag & TAG_VALUE_MASK) << TAG_SHIFT);
}

static Types::U64 ExtractTag(Types::U64 pointer)
{
    return (pointer >> TAG_SHIFT) & TAG_VALUE_MASK;
}

static Types::U64 ChooseTag(Types::U64 exclude)
{
    Types::U64 seed = gTagSeed.load(std::memory_order_relaxed);
    seed = (seed * TAG_SEED_MULTIPLIER) + TAG_SEED_INCREMENT;
    gTagSeed.store(seed, std::memory_order_relaxed);

    const Types::U64 start = (seed >> 33) & TAG_VALUE_MASK;

    for (Types::U64 step = 0; step < 16; ++step)
    {
        const Types::U64 candidate = (start + step) & TAG_VALUE_MASK;
        if (((exclude >> candidate) & 1) == 0) return candidate;
    }

    return 0;
}

static bool IsHintSpace(Types::U32 raw)
{
    return (raw & 0xFFFFF01F) == 0xD503201F;
}

static Pac::Key DataKeyOf(Decoder::Op op)
{
    if (op == Decoder::Op::Pacda || op == Decoder::Op::Autda) return Pac::Key::Da;

    return Pac::Key::Db;
}

static Types::Status ExecuteDataProcessingImmediate(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64 pc)
{
    const Types::U32 width = WidthOf(instruction.is64Bit);
    const Types::U64 immediate = static_cast<Types::U64>(instruction.immediate);
    const Types::U32 immr = (instruction.raw >> 16) & 0x3F;
    const Types::U32 imms = (instruction.raw >> 10) & 0x3F;

    switch (instruction.op)
    {
        case Decoder::Op::Adr:
        {
            CpuState::WriteGpr(core, instruction.rd, pc + immediate);
            return Types::Status::Ok;
        }
        case Decoder::Op::Adrp:
        {
            CpuState::WriteGpr(core, instruction.rd, (pc & ~PAGE_OFFSET_MASK) + immediate);
            return Types::Status::Ok;
        }
        case Decoder::Op::AddImm:
        {
            const Types::U64 result = Truncate(CpuState::ReadGprOrSp(core, instruction.rn) + immediate, width);
            CpuState::WriteGprOrSp(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::SubImm:
        {
            const Types::U64 result = Truncate(CpuState::ReadGprOrSp(core, instruction.rn) - immediate, width);
            CpuState::WriteGprOrSp(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::AddsImm:
        {
            CpuState::Flags flags;
            const Types::U64 result = AddWithCarry(CpuState::ReadGprOrSp(core, instruction.rn), immediate, 0, width, flags);
            core.flags = flags;
            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::SubsImm:
        {
            CpuState::Flags flags;
            const Types::U64 result = AddWithCarry(CpuState::ReadGprOrSp(core, instruction.rn), ~immediate, 1, width, flags);
            core.flags = flags;
            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::AndImm:
        {
            const Types::U64 result = Truncate(CpuState::ReadGpr(core, instruction.rn) & immediate, width);
            CpuState::WriteGprOrSp(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::OrrImm:
        {
            const Types::U64 result = Truncate(CpuState::ReadGpr(core, instruction.rn) | immediate, width);
            CpuState::WriteGprOrSp(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::EorImm:
        {
            const Types::U64 result = Truncate(CpuState::ReadGpr(core, instruction.rn) ^ immediate, width);
            CpuState::WriteGprOrSp(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::AndsImm:
        {
            const Types::U64 result = Truncate(CpuState::ReadGpr(core, instruction.rn) & immediate, width);
            SetLogicalFlags(core, result, width);
            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Movz:
        {
            const Types::U64 result = Truncate((immediate & IMM16_MASK) << instruction.shiftAmount, width);
            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Movn:
        {
            const Types::U64 result = Truncate(~((immediate & IMM16_MASK) << instruction.shiftAmount), width);
            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Movk:
        {
            const Types::U64 fieldMask = Types::U64(IMM16_MASK) << instruction.shiftAmount;
            const Types::U64 previous = CpuState::ReadGpr(core, instruction.rd);
            const Types::U64 result = Truncate((previous & ~fieldMask) | ((immediate & IMM16_MASK) << instruction.shiftAmount), width);
            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Sbfm:
        case Decoder::Op::Bfm:
        case Decoder::Op::Ubfm:
        {
            const Types::U32 rotation = immr & (width - 1);
            const Types::U32 top = imms & (width - 1);
            const Types::U32 difference = (top - rotation) & (width - 1);
            const Types::U64 wmask = RotateRight(OnesMask(top + 1), rotation, width);
            const Types::U64 tmask = OnesMask(difference + 1);
            const Types::U64 source = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            const Types::U64 rotated = RotateRight(source, rotation, width);

            Types::U64 result = 0;

            if (instruction.op == Decoder::Op::Ubfm)
            {
                result = rotated & wmask & tmask;
            }
            else if (instruction.op == Decoder::Op::Sbfm)
            {
                const Types::U64 signBits = ((source >> top) & 1) != 0 ? ~Types::U64(0) : Types::U64(0);
                result = (signBits & ~tmask) | (rotated & wmask & tmask);
            }
            else
            {
                const Types::U64 destination = Truncate(CpuState::ReadGpr(core, instruction.rd), width);
                const Types::U64 bottom = (destination & ~wmask) | (rotated & wmask);
                result = (destination & ~tmask) | (bottom & tmask);
            }

            CpuState::WriteGpr(core, instruction.rd, Truncate(result, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Extr:
        {
            const Types::U32 lsb = imms & (width - 1);
            const Types::U64 high = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            const Types::U64 low = Truncate(CpuState::ReadGpr(core, instruction.rm), width);

            Types::U64 result = low;
            if (lsb != 0) result = Truncate((low >> lsb) | (high << (width - lsb)), width);

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        default: break;
    }

    return Types::Status::Unsupported;
}

static Types::U64 ConditionalOperand(Decoder::Op op, Types::U64 value, Types::U32 width)
{
    if (op == Decoder::Op::Csinc) return Truncate(value + 1, width);
    if (op == Decoder::Op::Csinv) return Truncate(~value, width);
    if (op == Decoder::Op::Csneg) return Truncate(~value + 1, width);

    return Truncate(value, width);
}

static Types::Status ExecuteDataProcessingRegister(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 width = WidthOf(instruction.is64Bit);
    const Types::U64 immediate = static_cast<Types::U64>(instruction.immediate);

    switch (instruction.op)
    {
        case Decoder::Op::AddShifted:
        case Decoder::Op::AddsShifted:
        case Decoder::Op::SubShifted:
        case Decoder::Op::SubsShifted:
        {
            const Types::U64 left = CpuState::ReadGpr(core, instruction.rn);
            const Types::U64 right = ShiftValue(CpuState::ReadGpr(core, instruction.rm), instruction.shiftType, instruction.shiftAmount,
                                                width);
            const bool subtract = instruction.op == Decoder::Op::SubShifted || instruction.op == Decoder::Op::SubsShifted;
            const bool setsFlags = instruction.op == Decoder::Op::AddsShifted || instruction.op == Decoder::Op::SubsShifted;

            CpuState::Flags flags;
            const Types::U64 result = AddWithCarry(left, subtract ? ~right : right, subtract ? 1 : 0, width, flags);

            if (setsFlags) core.flags = flags;

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::AddExtended:
        case Decoder::Op::AddsExtended:
        case Decoder::Op::SubExtended:
        case Decoder::Op::SubsExtended:
        {
            const Types::U64 left = CpuState::ReadGprOrSp(core, instruction.rn);
            const Types::U64 right = ExtendValue(CpuState::ReadGpr(core, instruction.rm), instruction.extendType, instruction.shiftAmount);
            const bool subtract = instruction.op == Decoder::Op::SubExtended || instruction.op == Decoder::Op::SubsExtended;
            const bool setsFlags = instruction.op == Decoder::Op::AddsExtended || instruction.op == Decoder::Op::SubsExtended;

            CpuState::Flags flags;
            const Types::U64 result = AddWithCarry(left, subtract ? ~right : right, subtract ? 1 : 0, width, flags);

            if (setsFlags)
            {
                core.flags = flags;
                CpuState::WriteGpr(core, instruction.rd, result);
                return Types::Status::Ok;
            }

            CpuState::WriteGprOrSp(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::AndShifted:
        case Decoder::Op::BicShifted:
        case Decoder::Op::OrrShifted:
        case Decoder::Op::OrnShifted:
        case Decoder::Op::EorShifted:
        case Decoder::Op::EonShifted:
        case Decoder::Op::AndsShifted:
        case Decoder::Op::BicsShifted:
        {
            const Types::U64 left = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            Types::U64 right = ShiftValue(CpuState::ReadGpr(core, instruction.rm), instruction.shiftType, instruction.shiftAmount, width);

            const bool invert = instruction.op == Decoder::Op::BicShifted || instruction.op == Decoder::Op::OrnShifted ||
                                instruction.op == Decoder::Op::EonShifted || instruction.op == Decoder::Op::BicsShifted;
            if (invert) right = Truncate(~right, width);

            Types::U64 result = left & right;

            if (instruction.op == Decoder::Op::OrrShifted || instruction.op == Decoder::Op::OrnShifted) result = left | right;
            if (instruction.op == Decoder::Op::EorShifted || instruction.op == Decoder::Op::EonShifted) result = left ^ right;

            result = Truncate(result, width);

            const bool setsFlags = instruction.op == Decoder::Op::AndsShifted || instruction.op == Decoder::Op::BicsShifted;
            if (setsFlags) SetLogicalFlags(core, result, width);

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Adc:
        case Decoder::Op::Adcs:
        case Decoder::Op::Sbc:
        case Decoder::Op::Sbcs:
        {
            const bool subtract = instruction.op == Decoder::Op::Sbc || instruction.op == Decoder::Op::Sbcs;
            const bool setsFlags = instruction.op == Decoder::Op::Adcs || instruction.op == Decoder::Op::Sbcs;
            const Types::U64 left = CpuState::ReadGpr(core, instruction.rn);
            const Types::U64 right = CpuState::ReadGpr(core, instruction.rm);

            CpuState::Flags flags;
            const Types::U64 result = AddWithCarry(left, subtract ? ~right : right, core.flags.c, width, flags);

            if (setsFlags) core.flags = flags;

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::CcmnImm:
        case Decoder::Op::CcmpImm:
        case Decoder::Op::CcmnReg:
        case Decoder::Op::CcmpReg:
        {
            if (!CpuState::TestCondition(core, instruction.condition))
            {
                core.flags.n = (instruction.nzcv >> 3) & 1;
                core.flags.z = (instruction.nzcv >> 2) & 1;
                core.flags.c = (instruction.nzcv >> 1) & 1;
                core.flags.v = instruction.nzcv & 1;
                return Types::Status::Ok;
            }

            const bool isRegister = instruction.op == Decoder::Op::CcmnReg || instruction.op == Decoder::Op::CcmpReg;
            const bool subtract = instruction.op == Decoder::Op::CcmpImm || instruction.op == Decoder::Op::CcmpReg;
            const Types::U64 left = CpuState::ReadGpr(core, instruction.rn);
            const Types::U64 right = isRegister ? CpuState::ReadGpr(core, instruction.rm) : immediate;

            CpuState::Flags flags;
            AddWithCarry(left, subtract ? ~right : right, subtract ? 1 : 0, width, flags);
            core.flags = flags;

            return Types::Status::Ok;
        }
        case Decoder::Op::Csel:
        case Decoder::Op::Csinc:
        case Decoder::Op::Csinv:
        case Decoder::Op::Csneg:
        {
            Types::U64 result = 0;

            if (CpuState::TestCondition(core, instruction.condition))
            {
                result = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            }
            else
            {
                result = ConditionalOperand(instruction.op, CpuState::ReadGpr(core, instruction.rm), width);
            }

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Madd:
        case Decoder::Op::Msub:
        {
            const Types::U64 product = Truncate(CpuState::ReadGpr(core, instruction.rn) * CpuState::ReadGpr(core, instruction.rm), width);
            const Types::U64 addend = CpuState::ReadGpr(core, instruction.ra);
            const Types::U64 result = instruction.op == Decoder::Op::Madd ? addend + product : addend - product;

            CpuState::WriteGpr(core, instruction.rd, Truncate(result, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Smaddl:
        case Decoder::Op::Smsubl:
        {
            const Types::I64 left = static_cast<Types::I64>(SignExtendBits(CpuState::ReadGpr(core, instruction.rn), 32));
            const Types::I64 right = static_cast<Types::I64>(SignExtendBits(CpuState::ReadGpr(core, instruction.rm), 32));
            const Types::U64 product = static_cast<Types::U64>(left * right);
            const Types::U64 addend = CpuState::ReadGpr(core, instruction.ra);
            const Types::U64 result = instruction.op == Decoder::Op::Smaddl ? addend + product : addend - product;

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Umaddl:
        case Decoder::Op::Umsubl:
        {
            const Types::U64 left = CpuState::ReadGpr(core, instruction.rn) & 0xFFFFFFFF;
            const Types::U64 right = CpuState::ReadGpr(core, instruction.rm) & 0xFFFFFFFF;
            const Types::U64 product = left * right;
            const Types::U64 addend = CpuState::ReadGpr(core, instruction.ra);
            const Types::U64 result = instruction.op == Decoder::Op::Umaddl ? addend + product : addend - product;

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Smulh:
        {
            const __int128 left = static_cast<__int128>(static_cast<Types::I64>(CpuState::ReadGpr(core, instruction.rn)));
            const __int128 right = static_cast<__int128>(static_cast<Types::I64>(CpuState::ReadGpr(core, instruction.rm)));
            const __int128 product = left * right;

            CpuState::WriteGpr(core, instruction.rd, static_cast<Types::U64>(static_cast<unsigned __int128>(product) >> 64));
            return Types::Status::Ok;
        }
        case Decoder::Op::Umulh:
        {
            const unsigned __int128 left = static_cast<unsigned __int128>(CpuState::ReadGpr(core, instruction.rn));
            const unsigned __int128 right = static_cast<unsigned __int128>(CpuState::ReadGpr(core, instruction.rm));

            CpuState::WriteGpr(core, instruction.rd, static_cast<Types::U64>((left * right) >> 64));
            return Types::Status::Ok;
        }
        case Decoder::Op::Udiv:
        {
            const Types::U64 left = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            const Types::U64 right = Truncate(CpuState::ReadGpr(core, instruction.rm), width);
            const Types::U64 result = right == 0 ? 0 : left / right;

            CpuState::WriteGpr(core, instruction.rd, Truncate(result, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Sdiv:
        {
            const Types::I64 left = static_cast<Types::I64>(SignExtendBits(CpuState::ReadGpr(core, instruction.rn), width));
            const Types::I64 right = static_cast<Types::I64>(SignExtendBits(CpuState::ReadGpr(core, instruction.rm), width));
            const Types::I64 minimum = static_cast<Types::I64>(SignExtendBits(Types::U64(1) << (width - 1), width));

            Types::I64 result = 0;

            if (right != 0) result = (left == minimum && right == -1) ? minimum : left / right;

            CpuState::WriteGpr(core, instruction.rd, Truncate(static_cast<Types::U64>(result), width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Lslv:
        case Decoder::Op::Lsrv:
        case Decoder::Op::Asrv:
        case Decoder::Op::Rorv:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            const Types::U32 amount = static_cast<Types::U32>(CpuState::ReadGpr(core, instruction.rm) % width);

            Types::U64 result = value;

            if (instruction.op == Decoder::Op::Lslv) result = Truncate(value << amount, width);
            if (instruction.op == Decoder::Op::Lsrv) result = value >> amount;
            if (instruction.op == Decoder::Op::Asrv) result = ArithmeticShiftRight(value, amount, width);
            if (instruction.op == Decoder::Op::Rorv) result = RotateRight(value, amount, width);

            CpuState::WriteGpr(core, instruction.rd, Truncate(result, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Rbit:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            CpuState::WriteGpr(core, instruction.rd, ReverseBits(value, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Rev16:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            CpuState::WriteGpr(core, instruction.rd, ReverseBytes(value, 16, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Rev32:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            CpuState::WriteGpr(core, instruction.rd, ReverseBytes(value, 32, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Rev:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            CpuState::WriteGpr(core, instruction.rd, ReverseBytes(value, width, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Clz:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            CpuState::WriteGpr(core, instruction.rd, CountLeadingZeros(value, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Cls:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rn), width);
            CpuState::WriteGpr(core, instruction.rd, CountLeadingSigns(value, width));
            return Types::Status::Ok;
        }
        case Decoder::Op::Crc32:
        case Decoder::Op::Crc32c:
        {
            const Types::U32 polynomial = instruction.op == Decoder::Op::Crc32 ? CRC32_POLYNOMIAL : CRC32C_POLYNOMIAL;
            const Types::U32 accumulator = static_cast<Types::U32>(CpuState::ReadGpr(core, instruction.rn));
            const Types::U32 bytes = AccessBytes(instruction);
            const Types::U32 result = ComputeCrc(accumulator, CpuState::ReadGpr(core, instruction.rm), bytes, polynomial);

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        case Decoder::Op::Rmif:
        {
            const Types::U32 rotation = static_cast<Types::U32>(instruction.immediate) & (FLAG_WIDTH - 1);
            const Types::U64 rotated = RotateRight(CpuState::ReadGpr(core, instruction.rn), rotation, FLAG_WIDTH);
            const Types::U32 mask = instruction.nzcv & 0xF;

            if ((mask & 8u) != 0) core.flags.n = static_cast<Types::U8>((rotated >> 3) & 1);
            if ((mask & 4u) != 0) core.flags.z = static_cast<Types::U8>((rotated >> 2) & 1);
            if ((mask & 2u) != 0) core.flags.c = static_cast<Types::U8>((rotated >> 1) & 1);
            if ((mask & 1u) != 0) core.flags.v = static_cast<Types::U8>(rotated & 1);

            return Types::Status::Ok;
        }
        case Decoder::Op::Setf8:
        case Decoder::Op::Setf16:
        {
            const Types::U32 signBit = instruction.op == Decoder::Op::Setf8 ? SETF8_SIGN_BIT : SETF16_SIGN_BIT;
            const Types::U64 operand = CpuState::ReadGpr(core, instruction.rn);
            const Types::U64 sign = (operand >> signBit) & 1;
            const Types::U64 above = (operand >> (signBit + 1)) & 1;

            core.flags.n = static_cast<Types::U8>(sign);
            core.flags.z = Truncate(operand, signBit + 1) == 0 ? 1 : 0;
            core.flags.v = static_cast<Types::U8>(sign ^ above);

            return Types::Status::Ok;
        }
        default: break;
    }

    return Types::Status::Unsupported;
}

static void HandleTlbi(Types::U32 crm, Types::U32 op2, Types::U64 value)
{
    Mmu::BroadcastInvalidation(crm, op2, value);
}

static bool IsAddressTranslation(Types::U32 op1, Types::U32 crm, Types::U32 op2)
{
    if (crm == AT_CRM_PAN) return op1 == 0 && op2 <= 1;
    if (crm != AT_CRM) return false;
    if (op1 == 0) return op2 <= 3;
    if (op1 == 4) return true;
    if (op1 == 6) return op2 <= 1;

    return false;
}

static bool IsUnprivilegedTranslation(Types::U32 op1, Types::U32 crm, Types::U32 op2)
{
    if (crm != AT_CRM) return false;
    if (op1 == 0) return op2 == 2 || op2 == 3;
    if (op1 == 4) return op2 == 6 || op2 == 7;

    return false;
}

static Types::U64 EncodeParSuccess(const Mmu::TranslationResult& translation)
{
    Types::U64 shareability = translation.device ? SHAREABILITY_OUTER : SHAREABILITY_INNER;
    Types::U64 value = PAR_LONG_FORMAT_BIT | PAR_NON_SECURE_BIT;

    value |= translation.physicalAddress & PAR_ADDRESS_MASK;
    value |= static_cast<Types::U64>(translation.memoryAttributes) << PAR_ATTRIBUTES_SHIFT;
    value |= shareability << PAR_SHAREABILITY_SHIFT;

    return value;
}

static Types::U64 EncodeParFault(const Mmu::FaultInfo& fault)
{
    Types::U64 value = PAR_LONG_FORMAT_BIT | PAR_FAULT_BIT;

    value |= (static_cast<Types::U64>(fault.faultStatusCode) & PAR_FAULT_STATUS_MASK) << PAR_FAULT_STATUS_SHIFT;

    return value;
}

static Types::Status ExecuteAddressTranslation(CpuState::Core& core, Types::U32 op1, Types::U32 crm, Types::U32 op2, Types::U64 address)
{
    const bool unprivileged = IsUnprivilegedTranslation(op1, crm, op2);
    const Types::AccessType accessType = (op2 & 1) != 0 ? Types::AccessType::Write : Types::AccessType::Read;

    Mmu::TranslationResult translation = {};
    Mmu::FaultInfo fault = {};
    const Types::Status status = unprivileged ? Mmu::TranslateUnprivileged(core, address, accessType, translation, fault)
                                              : Mmu::Translate(core, address, accessType, translation, fault);
    const Types::U64 par = Types::IsOk(status) ? EncodeParSuccess(translation) : EncodeParFault(fault);

    Types::Status writeStatus = Types::Status::Ok;
    SysReg::Write(core, SysReg::PackEncoding(PAR_EL1_OP0, PAR_EL1_OP1, PAR_EL1_CRN, PAR_EL1_CRM, PAR_EL1_OP2), par, writeStatus);

    return writeStatus;
}

static bool IsCacheZero(Types::U32 op1, Types::U32 crm, Types::U32 op2)
{
    if (op1 != CACHE_ZERO_OP1) return false;
    if (crm != CACHE_ZERO_CRM) return false;

    return op2 == CACHE_ZERO_OP2 || op2 == CACHE_ZERO_TAGGED_OP2;
}

static Types::Status ExecuteCacheZero(CpuState::Core& core, Types::U64 address)
{
    const Types::U64 base = address & ~(CACHE_ZERO_BLOCK_SIZE - 1);

    for (Types::U64 offset = 0; offset < CACHE_ZERO_BLOCK_SIZE; offset += 8)
    {
        const Types::Status status = StoreAndBreak(core, base + offset, 8, 0);
        if (!Types::IsOk(status)) return status;
    }

    return Types::Status::Ok;
}

static Types::Status ExecutePstateWrite(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 op1 = (instruction.raw >> 16) & 0x7;
    const Types::U32 crm = (instruction.raw >> 8) & 0xF;
    const Types::U32 op2 = (instruction.raw >> 5) & 0x7;
    const Types::U8 bit = static_cast<Types::U8>(crm & 1);

    if (op1 == 3 && op2 == 6)
    {
        core.daif = static_cast<Types::U8>(core.daif | (crm & 0xF));
        return Types::Status::Ok;
    }

    if (op1 == 3 && op2 == 7)
    {
        core.daif = static_cast<Types::U8>(core.daif & ~(crm & 0xF));
        return Types::Status::Ok;
    }

    if (op1 == 0 && op2 == 5)
    {
        core.spSel = bit;
        return Types::Status::Ok;
    }

    if (op1 == 0 && op2 == 4)
    {
        core.pan = bit;
        return Types::Status::Ok;
    }

    if (op1 == 0 && op2 == 3)
    {
        core.uao = bit;
        return Types::Status::Ok;
    }

    if (op1 == 3 && op2 == 4)
    {
        core.tco = bit;
        return Types::Status::Ok;
    }

    if (op1 == 3 && op2 == 1)
    {
        core.ssbs = bit;
        return Types::Status::Ok;
    }

    if (op1 != 0 || crm != 0) return Types::Status::Ok;

    if (op2 == 0)
    {
        core.flags.c = static_cast<Types::U8>(core.flags.c ^ 1u);
        return Types::Status::Ok;
    }

    if (op2 == 1)
    {
        const Types::U8 carry = core.flags.c;
        const Types::U8 zero = core.flags.z;

        core.flags.n = static_cast<Types::U8>((carry | zero) ^ 1u);
        core.flags.z = static_cast<Types::U8>(carry & zero);
        core.flags.v = static_cast<Types::U8>(zero & (carry ^ 1u));
        core.flags.c = static_cast<Types::U8>(carry | zero);
        return Types::Status::Ok;
    }

    if (op2 == 2)
    {
        core.flags.z = static_cast<Types::U8>(core.flags.z | core.flags.v);
        core.flags.c = static_cast<Types::U8>(core.flags.c & (core.flags.v ^ 1u));
        core.flags.n = 0;
        core.flags.v = 0;
        return Types::Status::Ok;
    }

    return Types::Status::Ok;
}

// IC IVAU: the code in the page of a guest address changed. An address that translates to no RAM counts as any page.
static void InvalidateCode(CpuState::Core& core, Types::U64 address)
{
    Mmu::TranslationResult translation;
    Mmu::FaultInfo fault;

    if (Types::IsOk(Mmu::Translate(core, address, Types::AccessType::Read, translation, fault)) && translation.host != nullptr)
    {
        Translator::CodeChanged(translation.host);
        return;
    }

    Translator::CodeChanged();
}

static Types::Status ExecuteBranchSystem(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64 pc, Types::U64& nextPc)
{
    const Types::U32 width = WidthOf(instruction.is64Bit);
    const Types::U64 immediate = static_cast<Types::U64>(instruction.immediate);

    switch (instruction.op)
    {
        case Decoder::Op::B:
        {
            nextPc = pc + immediate;
            return Types::Status::Ok;
        }
        case Decoder::Op::Bl:
        {
            CpuState::WriteGpr(core, LINK_REGISTER, pc + INSTRUCTION_SIZE);
            nextPc = pc + immediate;
            return Types::Status::Ok;
        }
        case Decoder::Op::BCond:
        {
            if (CpuState::TestCondition(core, instruction.condition)) nextPc = pc + immediate;
            return Types::Status::Ok;
        }
        case Decoder::Op::Cbz:
        case Decoder::Op::Cbnz:
        {
            const Types::U64 value = Truncate(CpuState::ReadGpr(core, instruction.rd), width);
            const bool isZero = value == 0;
            const bool taken = instruction.op == Decoder::Op::Cbz ? isZero : !isZero;

            if (taken) nextPc = pc + immediate;
            return Types::Status::Ok;
        }
        case Decoder::Op::Tbz:
        case Decoder::Op::Tbnz:
        {
            const Types::U32 bitPosition = ((instruction.raw >> 26) & 0x20) | ((instruction.raw >> 19) & 0x1F);
            const Types::U64 value = CpuState::ReadGpr(core, instruction.rd);
            const bool isSet = ((value >> bitPosition) & 1) != 0;
            const bool taken = instruction.op == Decoder::Op::Tbz ? !isSet : isSet;

            if (taken) nextPc = pc + immediate;
            return Types::Status::Ok;
        }
        case Decoder::Op::Br:
        {
            nextPc = CpuState::ReadGpr(core, instruction.rn);
            return Types::Status::Ok;
        }
        case Decoder::Op::Blr:
        {
            const Types::U64 target = CpuState::ReadGpr(core, instruction.rn);
            CpuState::WriteGpr(core, LINK_REGISTER, pc + INSTRUCTION_SIZE);
            nextPc = target;
            return Types::Status::Ok;
        }
        case Decoder::Op::Ret:
        {
            nextPc = CpuState::ReadGpr(core, instruction.rn);
            return Types::Status::Ok;
        }
        case Decoder::Op::Braa:
        case Decoder::Op::Brab:
        case Decoder::Op::Blraa:
        case Decoder::Op::Blrab:
        {
            const bool useModifier = ((instruction.raw >> 24) & 1) != 0;
            const Types::U64 modifier = useModifier ? CpuState::ReadGprOrSp(core, instruction.rm) : 0;
            const bool useKeyB = instruction.op == Decoder::Op::Brab || instruction.op == Decoder::Op::Blrab;
            const bool isLink = instruction.op == Decoder::Op::Blraa || instruction.op == Decoder::Op::Blrab;

            bool valid = false;
            const Types::U64 target = Pac::Authenticate(core, CpuState::ReadGpr(core, instruction.rn), modifier,
                                                        useKeyB ? Pac::Key::Ib : Pac::Key::Ia, valid);

            if (isLink) CpuState::WriteGpr(core, LINK_REGISTER, pc + INSTRUCTION_SIZE);

            nextPc = target;
            return Types::Status::Ok;
        }
        case Decoder::Op::Retaa:
        case Decoder::Op::Retab:
        {
            const Types::U64 modifier = CpuState::ReadCurrentSp(core);
            const bool useKeyB = instruction.op == Decoder::Op::Retab;

            bool valid = false;
            nextPc = Pac::Authenticate(core, CpuState::ReadGpr(core, LINK_REGISTER), modifier, useKeyB ? Pac::Key::Ib : Pac::Key::Ia,
                                       valid);
            return Types::Status::Ok;
        }
        case Decoder::Op::Eret:
        case Decoder::Op::Eretaa:
        case Decoder::Op::Eretab:
        {
            const Types::U64 modifier = CpuState::ReadCurrentSp(core);
            const Types::Status status = Exception::Eret(core);
            if (!Types::IsOk(status)) return status;

            if (instruction.op != Decoder::Op::Eret)
            {
                bool valid = false;
                core.pc = Pac::Authenticate(core, core.pc, modifier, instruction.op == Decoder::Op::Eretab ? Pac::Key::Ib : Pac::Key::Ia,
                                            valid);
            }

            ClearMonitorFor(core);
            nextPc = core.pc;
            return Types::Status::Ok;
        }
        case Decoder::Op::Svc:
        {
            return TakeException(core, nextPc, Exception::Kind::Synchronous, Exception::SyndromeClass::Svc64,
                                 static_cast<Types::U32>(immediate) & IMM16_MASK, 0);
        }
        case Decoder::Op::Hvc:
        {
            if ((core.currentEl & 3) == static_cast<Types::U8>(Types::ExceptionLevel::El0))
            {
                // HVC is undefined at EL0.
                Exception::RaiseUndefined(core);
                nextPc = core.pc;
                return Types::Status::Ok;
            }

            if (Exception::HostHypervisor() && (core.currentEl & 3) == static_cast<Types::U8>(Types::ExceptionLevel::El1))
            {
                // The host is the hypervisor: service the call as the SMC path does.
                RequestExit(core, Types::EXIT_SMC);
                nextPc = pc + INSTRUCTION_SIZE;
                return Types::Status::Ok;
            }

            return TakeException(core, nextPc, Exception::Kind::Synchronous, Exception::SyndromeClass::Hvc64,
                                 static_cast<Types::U32>(immediate) & IMM16_MASK, 0);
        }
        case Decoder::Op::Smc:
        {
            if (Exception::El3Implemented())
            {
                return TakeException(core, nextPc, Exception::Kind::Synchronous, Exception::SyndromeClass::Smc64,
                                     static_cast<Types::U32>(immediate) & IMM16_MASK, 0);
            }

            if ((core.currentEl & 3) == static_cast<Types::U8>(Types::ExceptionLevel::El0))
            {
                // SMC is undefined at EL0; without this, user code could power the machine off.
                Exception::RaiseUndefined(core);
                nextPc = core.pc;
                return Types::Status::Ok;
            }

            RequestExit(core, Types::EXIT_SMC);
            nextPc = pc + INSTRUCTION_SIZE;
            return Types::Status::Ok;
        }
        case Decoder::Op::Brk:
        {
            return TakeException(core, nextPc, Exception::Kind::Synchronous, Exception::SyndromeClass::Brk,
                                 static_cast<Types::U32>(immediate) & IMM16_MASK, 0);
        }
        case Decoder::Op::Hlt:
        {
            RequestExit(core, Types::EXIT_HALT);
            return Types::Status::Ok;
        }
        case Decoder::Op::Wfi:
        {
            RequestExit(core, Types::EXIT_WFI);
            return Types::Status::Ok;
        }
        case Decoder::Op::Wfe:
        {
            // With the other cores running at the same time the event is moments away, and WFE may always return early.
            if (gParallel)
            {
#if defined(__x86_64__)
                __builtin_ia32_pause();
#endif
                return Types::Status::Ok;
            }

            RequestExit(core, Types::EXIT_WFI);
            return Types::Status::Ok;
        }
        case Decoder::Op::Nop:
        case Decoder::Op::Yield:
        case Decoder::Op::Sev:
        case Decoder::Op::Sevl:
        case Decoder::Op::Isb:
        case Decoder::Op::Sb:
        {
            return Types::Status::Ok;
        }
        case Decoder::Op::Dsb:
        case Decoder::Op::Dmb:
        {
            // x86 only lets a later load pass an earlier store, which is what a guest barrier may be there to stop.
            if (gParallel)
            {
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (instruction.op == Decoder::Op::Dsb) Mmu::WaitForInvalidations();
            }

            return Types::Status::Ok;
        }
        case Decoder::Op::Clrex:
        {
            ClearMonitorFor(core);
            return Types::Status::Ok;
        }
        case Decoder::Op::Mrs:
        {
            Types::Status status = Types::Status::Ok;
            const Types::U64 value = SysReg::Read(core, instruction.sysRegEncoding, status);

            if (!Types::IsOk(status)) return TakeUndefined(core, nextPc);

            CpuState::WriteGpr(core, instruction.rd, value);
            return Types::Status::Ok;
        }
        case Decoder::Op::Msr:
        {
            Types::Status status = Types::Status::Ok;
            SysReg::Write(core, instruction.sysRegEncoding, CpuState::ReadGpr(core, instruction.rd), status);
            NoteSystemRegisterWrite(instruction.raw);

            if (!Types::IsOk(status)) return TakeUndefined(core, nextPc);

            return Types::Status::Ok;
        }
        case Decoder::Op::MsrImm:
        {
            return ExecutePstateWrite(core, instruction);
        }
        case Decoder::Op::Sys:
        {
            const Types::U32 op1 = (instruction.raw >> 16) & 0x7;
            const Types::U32 crn = (instruction.raw >> 12) & 0xF;
            const Types::U32 crm = (instruction.raw >> 8) & 0xF;
            const Types::U32 op2 = (instruction.raw >> 5) & 0x7;
            const Types::U64 value = CpuState::ReadGpr(core, instruction.rd);

            if (crn == SYS_CRN_TLBI)
            {
                HandleTlbi(crm, op2, value);
                return Types::Status::Ok;
            }

            if (crn == SYS_CRN_CACHE)
            {
                // IC IALLUIS, IC IALLU, IC IVAU
                if (op1 == 0 && (crm == 1 || crm == 5) && op2 == 0) Translator::CodeChanged();
                if (op1 == 3 && crm == 5 && op2 == 1) InvalidateCode(core, value);

                if (IsAddressTranslation(op1, crm, op2))
                {
                    if (!Types::IsOk(ExecuteAddressTranslation(core, op1, crm, op2, value))) return TakeUndefined(core, nextPc);

                    return Types::Status::Ok;
                }

                if (IsCacheZero(op1, crm, op2))
                {
                    const Types::Status zeroStatus = ExecuteCacheZero(core, value);
                    if (!Types::IsOk(zeroStatus))
                    {
                        return TakeDataAbort(core, nextPc, value, CACHE_ZERO_BLOCK_SIZE, Types::AccessType::Write, zeroStatus);
                    }

                    return Types::Status::Ok;
                }

                return Types::Status::Ok;
            }

            Types::Status status = Types::Status::Ok;
            SysReg::Write(core, instruction.sysRegEncoding, value, status);
            NoteSystemRegisterWrite(instruction.raw);
            return Types::Status::Ok;
        }
        case Decoder::Op::Sysl:
        {
            Types::Status status = Types::Status::Ok;
            const Types::U64 value = SysReg::Read(core, instruction.sysRegEncoding, status);

            CpuState::WriteGpr(core, instruction.rd, Types::IsOk(status) ? value : 0);
            return Types::Status::Ok;
        }
        default: break;
    }

    return Types::Status::Unsupported;
}

struct AddressOperand
{
    Types::U64 address;
    Types::U64 writeBack;
    bool hasWriteBack;
};

static AddressOperand ComputeAddress(const CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64 pc)
{
    AddressOperand operand;
    operand.address = 0;
    operand.writeBack = 0;
    operand.hasWriteBack = false;

    const Types::U64 immediate = static_cast<Types::U64>(instruction.immediate);

    if (instruction.indexMode == Decoder::IndexMode::Literal)
    {
        operand.address = pc + immediate;
        return operand;
    }

    const Types::U64 base = CpuState::ReadGprOrSp(core, instruction.rn);

    if (instruction.indexMode == Decoder::IndexMode::RegisterOffset)
    {
        const Types::U64 offset = ExtendValue(CpuState::ReadGpr(core, instruction.rm), instruction.extendType, instruction.shiftAmount);
        operand.address = base + offset;
        return operand;
    }

    if (instruction.indexMode == Decoder::IndexMode::PostIndex)
    {
        operand.address = base;
        operand.writeBack = base + immediate;
        operand.hasWriteBack = true;
        return operand;
    }

    if (instruction.indexMode == Decoder::IndexMode::PreIndex)
    {
        operand.address = base + immediate;
        operand.writeBack = operand.address;
        operand.hasWriteBack = true;
        return operand;
    }

    operand.address = base + immediate;
    return operand;
}

static Types::U64 AtomicResult(Decoder::Op op, Types::U64 oldValue, Types::U64 operand, Types::U32 bits)
{
    switch (op)
    {
        case Decoder::Op::Swp: return operand;
        case Decoder::Op::LdAdd: return oldValue + operand;
        case Decoder::Op::LdClr: return oldValue & ~operand;
        case Decoder::Op::LdEor: return oldValue ^ operand;
        case Decoder::Op::LdSet: return oldValue | operand;
        case Decoder::Op::LdUmax: return oldValue > operand ? oldValue : operand;
        case Decoder::Op::LdUmin: return oldValue < operand ? oldValue : operand;
        case Decoder::Op::LdSmax:
        {
            const Types::I64 left = static_cast<Types::I64>(SignExtendBits(oldValue, bits));
            const Types::I64 right = static_cast<Types::I64>(SignExtendBits(operand, bits));
            return left > right ? oldValue : operand;
        }
        case Decoder::Op::LdSmin:
        {
            const Types::I64 left = static_cast<Types::I64>(SignExtendBits(oldValue, bits));
            const Types::I64 right = static_cast<Types::I64>(SignExtendBits(operand, bits));
            return left < right ? oldValue : operand;
        }
        default: break;
    }

    return oldValue;
}

// The host bytes behind a guest address about to be updated atomically; null for device memory.
static Types::Status AtomicTarget(CpuState::Core& core, Types::U64 address, void*& host)
{
    Mmu::TranslationResult translation = {};
    Mmu::FaultInfo fault = {};
    const Types::Status status = Mmu::Translate(core, address, Types::AccessType::Write, translation, fault);

    host = Types::IsOk(status) && !translation.device ? translation.host : nullptr;

    return status;
}

template <typename Word>
static bool HostCompareExchange(void* host, Types::U64& expected, Types::U64 desired)
{
    Word seen = static_cast<Word>(expected);
    const bool swapped = __atomic_compare_exchange_n(static_cast<Word*>(host), &seen, static_cast<Word>(desired), false, __ATOMIC_SEQ_CST,
                                                     __ATOMIC_SEQ_CST);

    expected = seen;

    return swapped;
}

// "expected" comes back holding what memory had.
static bool CompareExchange(void* host, Types::U32 bytes, Types::U64& expected, Types::U64 desired)
{
    if (bytes == 1) return HostCompareExchange<Types::U8>(host, expected, desired);
    if (bytes == 2) return HostCompareExchange<Types::U16>(host, expected, desired);
    if (bytes == 4) return HostCompareExchange<Types::U32>(host, expected, desired);

    return HostCompareExchange<Types::U64>(host, expected, desired);
}

// A pair of 32-bit words is one 64-bit exchange; a pair of 64-bit words needs the 16-byte one.
static bool CompareExchangePair(void* host, Types::U32 bytes, Types::U64 (&expected)[2], Types::U64 low, Types::U64 high)
{
    if (bytes == 4)
    {
        Types::U64 joined = Types::U64(static_cast<Types::U32>(expected[0])) | (expected[1] << 32);
        const bool swapped = HostCompareExchange<Types::U64>(host, joined, Types::U64(static_cast<Types::U32>(low)) | (high << 32));

        expected[0] = static_cast<Types::U32>(joined);
        expected[1] = joined >> 32;

        return swapped;
    }

    const unsigned __int128 wanted = (static_cast<unsigned __int128>(expected[1]) << 64) | expected[0];
    const unsigned __int128 desired = (static_cast<unsigned __int128>(high) << 64) | low;
    const unsigned __int128 seen = __sync_val_compare_and_swap(static_cast<unsigned __int128*>(host), wanted, desired);

    expected[0] = static_cast<Types::U64>(seen);
    expected[1] = static_cast<Types::U64>(seen >> 64);

    return seen == wanted;
}

static Types::Status ExecuteExclusiveLoad(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc, bool isPair)
{
    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U64 total = isPair ? Types::U64(bytes) * 2 : Types::U64(bytes);
    const Types::U64 address = Mmu::StripTag(CpuState::ReadGprOrSp(core, instruction.rn));

    if (!IsAligned(address, total)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Read, Types::Status::Unaligned);

    Types::U64 first = 0;
    Types::U64 second = 0;

    AcquireMemoryLock();

    Types::Status status = ReadMemory(core, address, bytes, first);
    if (Types::IsOk(status) && isPair) status = ReadMemory(core, address + bytes, bytes, second);

    if (Types::IsOk(status))
    {
        gExclusive[core.coreIndex % Types::NUM_CORES].address = address;
        gExclusive[core.coreIndex % Types::NUM_CORES].size = total;
        gExclusive[core.coreIndex % Types::NUM_CORES].valid = true;
        gExclusive[core.coreIndex % Types::NUM_CORES].value[0] = first;
        gExclusive[core.coreIndex % Types::NUM_CORES].value[1] = second;
        gExclusiveAny.store(1, std::memory_order_release);
    }

    ReleaseMemoryLock();

    if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Read, status);

    CpuState::WriteGpr(core, instruction.rd, first);
    if (isPair) CpuState::WriteGpr(core, instruction.rt2, second);

    return Types::Status::Ok;
}

static Types::Status ExecuteExclusiveStore(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc, bool isPair)
{
    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U64 total = isPair ? Types::U64(bytes) * 2 : Types::U64(bytes);
    const Types::U64 address = Mmu::StripTag(CpuState::ReadGprOrSp(core, instruction.rn));

    if (!IsAligned(address, total)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Write, Types::Status::Unaligned);

    const Types::U32 index = core.coreIndex % Types::NUM_CORES;
    Types::Status status = Types::Status::Ok;
    bool granted = false;

    if (gParallel)
    {
        ExclusiveRecord& record = gExclusive[index];

        granted = record.valid && record.address == address && record.size == total;
        record.valid = false;

        if (granted)
        {
            void* host = nullptr;

            status = AtomicTarget(core, address, host);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Write, status);

            const Types::U64 low = CpuState::ReadGpr(core, instruction.rd);

            if (host == nullptr) granted = false;
            else if (isPair) granted = CompareExchangePair(host, bytes, record.value, low, CpuState::ReadGpr(core, instruction.rt2));
            else granted = CompareExchange(host, bytes, record.value[0], low);
        }

        CpuState::WriteGpr(core, instruction.rm, granted ? 0 : 1);

        return Types::Status::Ok;
    }

    AcquireMemoryLock();

    granted = gExclusive[index].valid && gExclusive[index].address == address && gExclusive[index].size == total;

    if (granted)
    {
        status = WriteMemory(core, address, bytes, CpuState::ReadGpr(core, instruction.rd));
        if (Types::IsOk(status) && isPair) status = WriteMemory(core, address + bytes, bytes, CpuState::ReadGpr(core, instruction.rt2));
        if (Types::IsOk(status)) BreakExclusive(address, total);
    }

    gExclusive[index].valid = false;

    ReleaseMemoryLock();

    if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Write, status);

    CpuState::WriteGpr(core, instruction.rm, granted ? 0 : 1);

    return Types::Status::Ok;
}

static Types::Status ExecuteCompareAndSwap(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc)
{
    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U32 bits = bytes * 8;
    const Types::U64 address = Mmu::StripTag(CpuState::ReadGprOrSp(core, instruction.rn));

    if (!IsAligned(address, bytes)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, Types::Status::Unaligned);

    const Types::U64 compare = Truncate(CpuState::ReadGpr(core, instruction.rm), bits);
    const Types::U64 replacement = CpuState::ReadGpr(core, instruction.rd);

    Types::U64 oldValue = 0;

    if (gParallel)
    {
        void* host = nullptr;
        const Types::Status target = AtomicTarget(core, address, host);

        if (!Types::IsOk(target)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, target);

        if (host != nullptr)
        {
            oldValue = compare;
            CompareExchange(host, bytes, oldValue, replacement);
            CpuState::WriteGpr(core, instruction.rm, Truncate(oldValue, bits));

            return Types::Status::Ok;
        }
    }

    AcquireMemoryLock();

    Types::Status status = ReadMemory(core, address, bytes, oldValue);

    if (Types::IsOk(status) && Truncate(oldValue, bits) == compare)
    {
        status = WriteMemory(core, address, bytes, replacement);
        if (Types::IsOk(status)) BreakExclusive(address, bytes);
    }

    ReleaseMemoryLock();

    if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, status);

    CpuState::WriteGpr(core, instruction.rm, Truncate(oldValue, bits));

    return Types::Status::Ok;
}

static Types::Status ExecuteCompareAndSwapPair(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc)
{
    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U32 bits = bytes * 8;
    const Types::U64 total = Types::U64(bytes) * 2;
    const Types::U64 address = Mmu::StripTag(CpuState::ReadGprOrSp(core, instruction.rn));

    if (!IsAligned(address, total)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Write, Types::Status::Unaligned);

    const Types::U32 statusRegister = instruction.rm;
    const Types::U32 valueRegister = instruction.rd;
    const Types::U64 compareLow = Truncate(CpuState::ReadGpr(core, statusRegister), bits);
    const Types::U64 compareHigh = Truncate(CpuState::ReadGpr(core, statusRegister + 1), bits);
    const Types::U64 replacementLow = CpuState::ReadGpr(core, valueRegister);
    const Types::U64 replacementHigh = CpuState::ReadGpr(core, valueRegister + 1);

    Types::U64 oldLow = 0;
    Types::U64 oldHigh = 0;

    if (gParallel)
    {
        void* host = nullptr;
        const Types::Status target = AtomicTarget(core, address, host);

        if (!Types::IsOk(target)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Write, target);

        if (host != nullptr)
        {
            Types::U64 seen[2] = {compareLow, compareHigh};

            CompareExchangePair(host, bytes, seen, replacementLow, replacementHigh);
            CpuState::WriteGpr(core, statusRegister, Truncate(seen[0], bits));
            CpuState::WriteGpr(core, statusRegister + 1, Truncate(seen[1], bits));

            return Types::Status::Ok;
        }
    }

    AcquireMemoryLock();

    Types::Status status = ReadMemory(core, address, bytes, oldLow);
    if (Types::IsOk(status)) status = ReadMemory(core, address + bytes, bytes, oldHigh);

    if (Types::IsOk(status) && Truncate(oldLow, bits) == compareLow && Truncate(oldHigh, bits) == compareHigh)
    {
        status = WriteMemory(core, address, bytes, replacementLow);
        if (Types::IsOk(status)) status = WriteMemory(core, address + bytes, bytes, replacementHigh);
        if (Types::IsOk(status)) BreakExclusive(address, total);
    }

    ReleaseMemoryLock();

    if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, total, Types::AccessType::Write, status);

    CpuState::WriteGpr(core, statusRegister, Truncate(oldLow, bits));
    CpuState::WriteGpr(core, statusRegister + 1, Truncate(oldHigh, bits));

    return Types::Status::Ok;
}

static Types::Status ExecuteAtomicReadModifyWrite(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc)
{
    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U32 bits = bytes * 8;
    const Types::U64 address = Mmu::StripTag(CpuState::ReadGprOrSp(core, instruction.rn));

    if (!IsAligned(address, bytes)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, Types::Status::Unaligned);

    const Types::U64 operand = Truncate(CpuState::ReadGpr(core, instruction.rm), bits);

    Types::U64 oldValue = 0;

    if (gParallel)
    {
        void* host = nullptr;
        const Types::Status target = AtomicTarget(core, address, host);

        if (!Types::IsOk(target)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, target);

        if (host != nullptr)
        {
            Types::Status readStatus = ReadMemory(core, address, bytes, oldValue);

            if (!Types::IsOk(readStatus)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, readStatus);

            while (!CompareExchange(host, bytes, oldValue, AtomicResult(instruction.op, Truncate(oldValue, bits), operand, bits)))
            {
            }

            CpuState::WriteGpr(core, instruction.rd, Truncate(oldValue, bits));

            return Types::Status::Ok;
        }
    }

    AcquireMemoryLock();

    Types::Status status = ReadMemory(core, address, bytes, oldValue);

    if (Types::IsOk(status))
    {
        const Types::U64 updated = AtomicResult(instruction.op, Truncate(oldValue, bits), operand, bits);
        status = WriteMemory(core, address, bytes, updated);
        if (Types::IsOk(status)) BreakExclusive(address, bytes);
    }

    ReleaseMemoryLock();

    if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, status);

    CpuState::WriteGpr(core, instruction.rd, Truncate(oldValue, bits));

    return Types::Status::Ok;
}

static Types::Status ExecuteAuthenticatedLoad(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc)
{
    const Pac::Key key = instruction.op == Decoder::Op::Ldraa ? Pac::Key::Da : Pac::Key::Db;
    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U64 base = CpuState::ReadGprOrSp(core, instruction.rn);

    bool valid = false;
    const Types::U64 authenticated = Pac::Authenticate(core, base, 0, key, valid);
    const Types::U64 address = authenticated + static_cast<Types::U64>(instruction.immediate);

    Types::U64 value = 0;
    const Types::Status status = ReadMemory(core, address, bytes, value);

    if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Read, status);

    CpuState::WriteGpr(core, instruction.rd, Truncate(value, bytes * 8));

    if (instruction.indexMode == Decoder::IndexMode::PreIndex) CpuState::WriteGprOrSp(core, instruction.rn, address);

    return Types::Status::Ok;
}

static Types::Status ReadVector(CpuState::Core& core, Types::U64 address, Types::U32 bytes, CpuState::Vector& value,
                                Types::U64& faultAddress)
{
    value.lo = 0;
    value.hi = 0;
    faultAddress = address;

    if (bytes == 16)
    {
        const Types::Status status = ReadMemory(core, address, 8, value.lo);
        if (!Types::IsOk(status)) return status;

        faultAddress = address + 8;

        return ReadMemory(core, address + 8, 8, value.hi);
    }

    Types::U64 scalar = 0;
    const Types::Status status = ReadMemory(core, address, bytes, scalar);
    if (!Types::IsOk(status)) return status;

    value.lo = Truncate(scalar, bytes * 8);

    return status;
}

static Types::Status WriteVector(CpuState::Core& core, Types::U64 address, Types::U32 bytes, const CpuState::Vector& value,
                                 Types::U64& faultAddress)
{
    faultAddress = address;

    if (bytes == 16)
    {
        const Types::Status status = StoreAndBreak(core, address, 8, value.lo);
        if (!Types::IsOk(status)) return status;

        faultAddress = address + 8;

        return StoreAndBreak(core, address + 8, 8, value.hi);
    }

    return StoreAndBreak(core, address, bytes, value.lo);
}

static Types::U32 LanesPerHalf(Types::U32 bits)
{
    if (bits == 0 || bits >= 64) return 1u;

    return 64u / bits;
}

static Types::U64 VectorLane(const CpuState::Vector& value, Types::U32 elementSize, Types::U32 index)
{
    const Types::U32 bits = elementSize * 8;
    const Types::U32 perHalf = LanesPerHalf(bits);
    const Types::U64 half = (index < perHalf) ? value.lo : value.hi;

    return Truncate(half >> ((index % perHalf) * bits), bits);
}

static void SetVectorLane(CpuState::Vector& value, Types::U32 elementSize, Types::U32 index, Types::U64 lane)
{
    const Types::U32 bits = elementSize * 8;
    const Types::U32 perHalf = LanesPerHalf(bits);
    const Types::U32 shift = (index % perHalf) * bits;
    const Types::U64 mask = Truncate(~Types::U64(0), bits) << shift;
    Types::U64& half = (index < perHalf) ? value.lo : value.hi;

    half = (half & ~mask) | ((Truncate(lane, bits) << shift) & mask);
}

static Types::U64 VectorByte(const CpuState::Vector& value, Types::U32 index)
{
    return VectorLane(value, 1, index);
}

static Types::U32 ElementBits(const Decoder::Instruction& instruction)
{
    return static_cast<Types::U32>(instruction.elementSize) * 8u;
}

static float BitsToSingle(Types::U64 value)
{
    const Types::U32 word = static_cast<Types::U32>(value);
    float result = 0.0f;

    __builtin_memcpy(&result, &word, sizeof(result));

    return result;
}

static Types::U64 SingleToBits(float value)
{
    Types::U32 word = 0;

    __builtin_memcpy(&word, &value, sizeof(word));

    return word;
}

static double BitsToDouble(Types::U64 value)
{
    double result = 0.0;

    __builtin_memcpy(&result, &value, sizeof(result));

    return result;
}

static Types::U64 DoubleToBits(double value)
{
    Types::U64 word = 0;

    __builtin_memcpy(&word, &value, sizeof(word));

    return word;
}

static double HalfToDouble(Types::U64 raw)
{
    const Types::U32 value = static_cast<Types::U32>(raw & 0xFFFFu);
    const Types::U32 sign = (value >> 15) & 1u;
    const Types::U32 exponent = (value >> 10) & 0x1Fu;
    const Types::U32 mantissa = value & 0x3FFu;

    if (exponent == 0x1F) return BitsToSingle((sign << 31) | (0xFFu << 23) | (mantissa << 13));
    if (exponent == 0 && mantissa == 0) return BitsToSingle(sign << 31);

    if (exponent == 0)
    {
        Types::U32 shifted = mantissa;
        Types::U32 adjust = 0;

        while ((shifted & 0x400u) == 0)
        {
            shifted <<= 1;
            ++adjust;
        }

        return BitsToSingle((sign << 31) | ((113u - adjust) << 23) | ((shifted & 0x3FFu) << 13));
    }

    return BitsToSingle((sign << 31) | ((exponent + 112u) << 23) | (mantissa << 13));
}

static Types::U64 DoubleToHalf(double value)
{
    const Types::U64 bits = DoubleToBits(value);
    const Types::U32 sign = static_cast<Types::U32>(bits >> 48) & 0x8000u;
    const Types::U32 rawExponent = static_cast<Types::U32>((bits >> 52) & 0x7FFu);
    const Types::U64 fraction = bits & 0xFFFFFFFFFFFFFull;

    if (rawExponent == 0x7FFu) return sign | 0x7C00u | ((fraction != 0) ? 0x200u : 0u);
    if (rawExponent == 0) return sign;

    Types::I32 exponent = static_cast<Types::I32>(rawExponent) - 1023;

    if (exponent > 15) return sign | 0x7C00u;
    if (exponent < -25) return sign;

    const Types::U64 significand = (Types::U64(1) << 52) | fraction;
    const Types::U32 shift = (exponent >= -14) ? 42u : static_cast<Types::U32>(28 - exponent);
    const Types::U64 quotient = significand >> shift;
    const Types::U64 remainder = significand & ((Types::U64(1) << shift) - 1u);
    const Types::U64 halfway = Types::U64(1) << (shift - 1);

    Types::U64 rounded = quotient;

    if (remainder > halfway) rounded += 1;
    else if (remainder == halfway && (quotient & 1u) != 0) rounded += 1;

    if (exponent < -14) return sign | static_cast<Types::U32>(rounded);

    if (rounded >= 2048u)
    {
        rounded >>= 1;
        exponent += 1;
    }

    if (exponent > 15) return sign | 0x7C00u;

    return sign | (static_cast<Types::U32>(exponent + 15) << 10) | static_cast<Types::U32>(rounded & 0x3FFu);
}

static Types::U64 SaturateSignedWide(__int128 value, Types::U32 bits)
{
    const __int128 limit = static_cast<__int128>(1) << (bits - 1);

    if (value >= limit) return Truncate(static_cast<Types::U64>(limit - 1), bits);
    if (value < -limit) return Truncate(static_cast<Types::U64>(-limit), bits);

    return Truncate(static_cast<Types::U64>(static_cast<Types::I64>(value)), bits);
}

static Types::U64 SaturateUnsignedWide(__int128 value, Types::U32 bits)
{
    const __int128 limit = static_cast<__int128>(1) << bits;

    if (value <= 0) return 0;
    if (value >= limit) return Truncate(~Types::U64(0), bits);

    return Truncate(static_cast<Types::U64>(static_cast<Types::I64>(value)), bits);
}

static __int128 RoundingShift(__int128 value, Types::I32 amount)
{
    if (amount >= 0) return value << amount;

    const Types::U32 right = static_cast<Types::U32>(-amount);

    if (right > 127) return 0;

    const __int128 bias = static_cast<__int128>(1) << (right - 1);

    return (value + bias) >> right;
}

static Types::I32 ShiftAmountFromLane(Types::U64 lane)
{
    return static_cast<Types::I32>(static_cast<Types::I8>(lane & 0xFFu));
}

static double ReadFloatingLane(Types::U64 raw, Types::U32 elementSize)
{
    if (elementSize == 8) return BitsToDouble(raw);
    if (elementSize == 2) return HalfToDouble(raw);

    return static_cast<double>(BitsToSingle(raw));
}

static Types::U64 WriteFloatingLane(double value, Types::U32 elementSize)
{
    if (elementSize == 8) return DoubleToBits(value);
    if (elementSize == 2) return DoubleToHalf(value);

    return SingleToBits(static_cast<float>(value));
}

static Types::U32 FloatingMantissaBits(Types::U32 elementSize)
{
    if (elementSize == 2) return 10;
    if (elementSize == 4) return 23;

    return 52;
}

static Types::U64 FloatingExponentMask(Types::U32 elementSize)
{
    const Types::U32 mantissaBits = FloatingMantissaBits(elementSize);

    return ((Types::U64(1) << ((elementSize * 8u) - 1u - mantissaBits)) - 1u) << mantissaBits;
}

static bool FloatingLaneIsNan(Types::U64 raw, Types::U32 elementSize)
{
    const Types::U32 mantissaBits = FloatingMantissaBits(elementSize);
    const Types::U64 mantissaMask = (Types::U64(1) << mantissaBits) - 1u;
    const Types::U64 exponentMask = FloatingExponentMask(elementSize);
    const Types::U64 value = Truncate(raw, elementSize * 8u);

    return (value & exponentMask) == exponentMask && (value & mantissaMask) != 0;
}

static bool FloatingLaneIsSignallingNan(Types::U64 raw, Types::U32 elementSize)
{
    if (!FloatingLaneIsNan(raw, elementSize)) return false;

    return ((raw >> (FloatingMantissaBits(elementSize) - 1u)) & 1u) == 0;
}

static Types::U64 QuietFloatingLane(Types::U64 raw, Types::U32 elementSize)
{
    return Truncate(raw, elementSize * 8u) | (Types::U64(1) << (FloatingMantissaBits(elementSize) - 1u));
}

static Types::U64 FloatingInfinityLane(Types::U32 elementSize, bool negative)
{
    const Types::U64 signBit = Types::U64(1) << ((elementSize * 8u) - 1u);

    return FloatingExponentMask(elementSize) | (negative ? signBit : Types::U64(0));
}

static Types::U64 FloatingMinMaxLane(Types::U64 rawFirst, Types::U64 rawSecond, Types::U32 elementSize, bool minimum,
                                     bool numberForm)
{
    const Types::U32 bits = elementSize * 8u;
    const Types::U64 signBit = Types::U64(1) << (bits - 1u);
    Types::U64 first = Truncate(rawFirst, bits);
    Types::U64 second = Truncate(rawSecond, bits);

    if (numberForm)
    {
        const bool firstQuiet = FloatingLaneIsNan(first, elementSize) && !FloatingLaneIsSignallingNan(first, elementSize);
        const bool secondQuiet = FloatingLaneIsNan(second, elementSize) && !FloatingLaneIsSignallingNan(second, elementSize);

        if (firstQuiet && !secondQuiet) first = FloatingInfinityLane(elementSize, !minimum);
        else if (secondQuiet && !firstQuiet) second = FloatingInfinityLane(elementSize, !minimum);
    }

    if (FloatingLaneIsSignallingNan(first, elementSize)) return QuietFloatingLane(first, elementSize);
    if (FloatingLaneIsSignallingNan(second, elementSize)) return QuietFloatingLane(second, elementSize);
    if (FloatingLaneIsNan(first, elementSize)) return first;
    if (FloatingLaneIsNan(second, elementSize)) return second;

    const double left = ReadFloatingLane(first, elementSize);
    const double right = ReadFloatingLane(second, elementSize);
    const bool takeFirst = minimum ? (left < right) : (left > right);
    const Types::U64 chosen = takeFirst ? first : second;

    if ((chosen & ~signBit) != 0) return chosen;

    const bool firstNegative = (first & signBit) != 0;
    const bool secondNegative = (second & signBit) != 0;
    const bool negative = minimum ? (firstNegative || secondNegative) : (firstNegative && secondNegative);

    return negative ? signBit : Types::U64(0);
}

static Types::U64 FloatingSignBit(Types::U32 elementSize)
{
    return Types::U64(1) << ((elementSize * 8u) - 1u);
}

static Types::U64 FloatingNegateLane(Types::U64 raw, Types::U32 elementSize)
{
    return Truncate(raw, elementSize * 8u) ^ FloatingSignBit(elementSize);
}

static Types::U64 FloatingDefaultNan(Types::U32 elementSize)
{
    return FloatingExponentMask(elementSize) | (Types::U64(1) << (FloatingMantissaBits(elementSize) - 1u));
}

// A NaN the host produced (0/0, inf-inf, sqrt(-1)) has the sign bit set on x86; the Arm default NaN is positive.
static Types::U64 FloatingResultLane(double value, Types::U32 elementSize)
{
    return (value != value) ? FloatingDefaultNan(elementSize) : WriteFloatingLane(value, elementSize);
}

// FPProcessNaNs: the first signalling NaN, quieted, otherwise the first quiet one.
static Types::U64 FloatingPropagateNan(Types::U64 first, Types::U64 second, Types::U32 elementSize)
{
    if (FloatingLaneIsSignallingNan(first, elementSize)) return QuietFloatingLane(first, elementSize);
    if (FloatingLaneIsSignallingNan(second, elementSize)) return QuietFloatingLane(second, elementSize);

    return Truncate(FloatingLaneIsNan(first, elementSize) ? first : second, elementSize * 8u);
}

static Types::U64 FloatingAddLane(Types::U64 first, Types::U64 second, Types::U32 elementSize)
{
    const double a = ReadFloatingLane(first, elementSize);
    const double b = ReadFloatingLane(second, elementSize);

    if (a != a || b != b) return FloatingPropagateNan(first, second, elementSize);

    return FloatingResultLane(a + b, elementSize);
}

static Types::U64 FloatingSubtractLane(Types::U64 first, Types::U64 second, Types::U32 elementSize)
{
    const double a = ReadFloatingLane(first, elementSize);
    const double b = ReadFloatingLane(second, elementSize);

    if (a != a || b != b) return FloatingPropagateNan(first, second, elementSize);

    return FloatingResultLane(a - b, elementSize);
}

static Types::U64 FloatingMultiplyLane(Types::U64 first, Types::U64 second, Types::U32 elementSize, bool extended)
{
    const double a = ReadFloatingLane(first, elementSize);
    const double b = ReadFloatingLane(second, elementSize);

    if (a != a || b != b) return FloatingPropagateNan(first, second, elementSize);

    const double value = a * b;

    if (extended && value != value)
    {
        const bool negative = (__builtin_signbit(a) != 0) != (__builtin_signbit(b) != 0);
        return WriteFloatingLane(negative ? -2.0 : 2.0, elementSize);
    }

    return FloatingResultLane(value, elementSize);
}

static Types::U64 FloatingDivideLane(Types::U64 first, Types::U64 second, Types::U32 elementSize)
{
    const double a = ReadFloatingLane(first, elementSize);
    const double b = ReadFloatingLane(second, elementSize);

    if (a != a || b != b) return FloatingPropagateNan(first, second, elementSize);

    return FloatingResultLane(a / b, elementSize);
}

static Types::U64 FloatingSquareRootLane(Types::U64 raw, Types::U32 elementSize)
{
    const double value = ReadFloatingLane(raw, elementSize);

    if (value != value) return QuietFloatingLane(raw, elementSize);

    return FloatingResultLane(__builtin_sqrt(value), elementSize);
}

static Types::U64 FloatingRoundLane(Types::U64 raw, Types::U32 mode, Types::U32 elementSize)
{
    const double value = ReadFloatingLane(raw, elementSize);
    double rounded = value;

    if (value != value) return QuietFloatingLane(raw, elementSize);
    if (mode == 0) rounded = __builtin_nearbyint(value);
    if (mode == 1) rounded = __builtin_ceil(value);
    if (mode == 2) rounded = __builtin_floor(value);
    if (mode == 3) rounded = __builtin_trunc(value);
    if (mode == 4) rounded = __builtin_round(value);

    return WriteFloatingLane(rounded, elementSize);
}

// Precision change; a NaN keeps its sign and the top of its payload.
static Types::U64 FloatingConvertLane(Types::U64 raw, Types::U32 fromSize, Types::U32 toSize)
{
    if (!FloatingLaneIsNan(raw, fromSize)) return WriteFloatingLane(ReadFloatingLane(raw, fromSize), toSize);

    const Types::U32 fromBits = FloatingMantissaBits(fromSize);
    const Types::U32 toBits = FloatingMantissaBits(toSize);
    const Types::U64 payload = raw & ((Types::U64(1) << fromBits) - 1u);
    const Types::U64 moved = (toBits >= fromBits) ? (payload << (toBits - fromBits)) : (payload >> (fromBits - toBits));
    const Types::U64 sign = ((raw & FloatingSignBit(fromSize)) != 0) ? FloatingSignBit(toSize) : 0;

    return sign | FloatingDefaultNan(toSize) | moved;
}

// Sum whose rounding error is folded into the last bit, so narrowing it afterwards rounds only once.
static double AddRoundToOdd(double first, double second)
{
    const double sum = first + second;

    if (__builtin_isfinite(sum) == 0) return sum;

    const double partial = sum - first;
    const double error = (first - (sum - partial)) + (second - partial);
    Types::U64 bits = DoubleToBits(sum);

    if (error == 0.0 || (bits & 1u) != 0) return sum;

    bits = ((error > 0.0) == (sum > 0.0)) ? (bits + 1u) : (bits - 1u);

    return BitsToDouble(bits);
}

static double FusedMultiplyAdd(double addend, double a, double b, Types::U32 elementSize)
{
    if (elementSize == 8) return __builtin_fma(a, b, addend);

    return AddRoundToOdd(addend, a * b);
}

// addend + first * second with a single rounding (FPMulAdd). Callers negate the operands, which also flips a NaN's sign.
static Types::U64 FloatingFusedLane(Types::U64 addend, Types::U64 first, Types::U64 second, Types::U32 elementSize)
{
    const double d = ReadFloatingLane(addend, elementSize);
    const double a = ReadFloatingLane(first, elementSize);
    const double b = ReadFloatingLane(second, elementSize);

    if (d != d || a != a || b != b)
    {
        const bool invalid = (__builtin_isinf(a) != 0 && b == 0.0) || (a == 0.0 && __builtin_isinf(b) != 0);

        if (FloatingLaneIsSignallingNan(addend, elementSize)) return QuietFloatingLane(addend, elementSize);
        if (d != d && invalid) return FloatingDefaultNan(elementSize);
        if (FloatingLaneIsSignallingNan(first, elementSize)) return QuietFloatingLane(first, elementSize);
        if (FloatingLaneIsSignallingNan(second, elementSize)) return QuietFloatingLane(second, elementSize);
        if (d != d) return Truncate(addend, elementSize * 8u);

        return Truncate((a != a) ? first : second, elementSize * 8u);
    }

    return FloatingResultLane(FusedMultiplyAdd(d, a, b, elementSize), elementSize);
}

// FRECPS: 2 - a*b. FRSQRTS: (3 - a*b) / 2, with the halving folded into the operands to keep one rounding.
static Types::U64 FloatingStepLane(Types::U64 first, Types::U64 second, Types::U32 elementSize, bool squareRoot)
{
    const Types::U64 negated = FloatingNegateLane(first, elementSize);
    double a = ReadFloatingLane(negated, elementSize);
    double b = ReadFloatingLane(second, elementSize);

    if (a != a || b != b) return FloatingPropagateNan(negated, second, elementSize);

    const double base = squareRoot ? 1.5 : 2.0;

    if ((__builtin_isinf(a) != 0 && b == 0.0) || (a == 0.0 && __builtin_isinf(b) != 0)) return WriteFloatingLane(base, elementSize);

    if (squareRoot)
    {
        if (__builtin_fabs(a) > __builtin_fabs(b)) a *= 0.5;
        else b *= 0.5;
    }

    return FloatingResultLane(FusedMultiplyAdd(base, a, b, elementSize), elementSize);
}

static constexpr Types::U32 ReciprocalEstimate(Types::U32 scaled)
{
    return (((Types::U32(1) << 19) / ((scaled * 2u) + 1u)) + 1u) / 2u;
}

struct SquareRootEstimates
{
    Types::U16 values[512];
};

static constexpr SquareRootEstimates BuildSquareRootEstimates()
{
    SquareRootEstimates table = {};

    for (Types::U32 scaled = 128; scaled < 512; ++scaled)
    {
        const Types::U32 a = (scaled < 256u) ? ((scaled * 2u) + 1u) : ((((scaled >> 1) << 1) + 1u) * 2u);
        Types::U32 b = 512;

        while (a * (b + 1u) * (b + 1u) < (Types::U32(1) << 28)) ++b;

        table.values[scaled] = static_cast<Types::U16>((b + 1u) / 2u);
    }

    return table;
}

static constexpr SquareRootEstimates SQUARE_ROOT_ESTIMATES = BuildSquareRootEstimates();

static Types::U64 FloatingReciprocalEstimateLane(Types::U64 raw, Types::U32 elementSize)
{
    const Types::U32 mantissaBits = FloatingMantissaBits(elementSize);
    const Types::U64 magnitude = Truncate(raw, elementSize * 8u) & ~FloatingSignBit(elementSize);
    const Types::U64 sign = raw & FloatingSignBit(elementSize);
    const Types::I32 topExponent = static_cast<Types::I32>(FloatingExponentMask(elementSize) >> mantissaBits);

    if (FloatingLaneIsNan(raw, elementSize)) return QuietFloatingLane(raw, elementSize);
    if (magnitude == FloatingExponentMask(elementSize)) return sign;
    if (magnitude < (Types::U64(1) << (mantissaBits - 2u))) return sign | FloatingExponentMask(elementSize);

    Types::I32 exponent = static_cast<Types::I32>(magnitude >> mantissaBits);
    Types::U64 fraction = (magnitude << (52u - mantissaBits)) & 0xFFFFFFFFFFFFFull;

    if (exponent == 0)
    {
        const bool half = (fraction >> 51) != 0;

        exponent = half ? 0 : -1;
        fraction = (fraction << (half ? 1u : 2u)) & 0xFFFFFFFFFFFFFull;
    }

    const Types::U32 estimate = ReciprocalEstimate(0x100u | static_cast<Types::U32>(fraction >> 44));
    Types::I32 resultExponent = (topExponent - 2) - exponent;
    Types::U64 resultFraction = Types::U64(estimate & 0xFFu) << 44;

    if (resultExponent == 0) resultFraction = (Types::U64(1) << 51) | (resultFraction >> 1);
    if (resultExponent == -1)
    {
        resultFraction = (Types::U64(1) << 50) | (resultFraction >> 2);
        resultExponent = 0;
    }

    return sign | (static_cast<Types::U64>(resultExponent) << mantissaBits) | (resultFraction >> (52u - mantissaBits));
}

static Types::U64 FloatingReciprocalRootEstimateLane(Types::U64 raw, Types::U32 elementSize)
{
    const Types::U32 mantissaBits = FloatingMantissaBits(elementSize);
    const Types::U64 magnitude = Truncate(raw, elementSize * 8u) & ~FloatingSignBit(elementSize);
    const Types::U64 sign = raw & FloatingSignBit(elementSize);
    const Types::I32 bias = static_cast<Types::I32>(FloatingExponentMask(elementSize) >> (mantissaBits + 1u));

    if (FloatingLaneIsNan(raw, elementSize)) return QuietFloatingLane(raw, elementSize);
    if (magnitude == 0) return sign | FloatingExponentMask(elementSize);
    if (sign != 0) return FloatingDefaultNan(elementSize);
    if (magnitude == FloatingExponentMask(elementSize)) return 0;

    Types::I32 exponent = static_cast<Types::I32>(magnitude >> mantissaBits);
    Types::U64 fraction = (magnitude << (52u - mantissaBits)) & 0xFFFFFFFFFFFFFull;

    if (exponent == 0)
    {
        while ((fraction >> 51) == 0)
        {
            fraction <<= 1;
            --exponent;
        }

        fraction = (fraction << 1) & 0xFFFFFFFFFFFFFull;
    }

    const Types::U32 scaled = ((exponent & 1) == 0) ? (0x100u | static_cast<Types::U32>(fraction >> 44))
                                                    : (0x80u | static_cast<Types::U32>(fraction >> 45));
    const Types::U64 resultExponent = static_cast<Types::U64>(((3 * bias) - 1 - exponent) / 2);
    const Types::U64 resultFraction = Types::U64(SQUARE_ROOT_ESTIMATES.values[scaled] & 0xFFu) << 44;

    return (resultExponent << mantissaBits) | (resultFraction >> (52u - mantissaBits));
}

static Types::U64 FloatingReciprocalExponentLane(Types::U64 raw, Types::U32 elementSize)
{
    const Types::U64 exponentMask = FloatingExponentMask(elementSize);
    const Types::U64 exponent = raw & exponentMask;
    const Types::U64 lowestExponent = Types::U64(1) << FloatingMantissaBits(elementSize);

    if (FloatingLaneIsNan(raw, elementSize)) return QuietFloatingLane(raw, elementSize);

    return (raw & FloatingSignBit(elementSize)) | ((exponent == 0) ? (exponentMask - lowestExponent) : (~exponent & exponentMask));
}

// Double to single rounding to odd (FCVTXN): never rounds up to infinity, and an inexact result has its last bit set.
static Types::U64 FloatingNarrowToOdd(Types::U64 raw)
{
    const double value = BitsToDouble(raw);

    if (value != value) return FloatingConvertLane(raw, 8, 4);

    const float nearest = static_cast<float>(value);
    Types::U64 bits = SingleToBits(nearest);

    if (static_cast<double>(nearest) == value) return bits;
    if (__builtin_fabs(static_cast<double>(nearest)) > __builtin_fabs(value)) bits -= 1u;

    return bits | 1u;
}

// Integer to floating point with one rounding: a 64-bit integer does not fit a double, so its low bits are made sticky.
static Types::U64 IntegerToFloatingLane(Types::U64 value, bool isSigned, Types::U32 fractionBits, Types::U32 elementSize)
{
    const bool negative = isSigned && (value >> 63) != 0;
    const Types::U64 magnitude = negative ? (0u - value) : value;
    double converted = 0.0;

    if (elementSize == 8 || (magnitude >> 53) == 0) converted = static_cast<double>(magnitude);
    else converted = static_cast<double>((magnitude >> 11) | (((magnitude & 0x7FFu) != 0) ? 1u : 0u)) * 2048.0;

    if (negative) converted = -converted;
    if (fractionBits != 0) converted = __builtin_ldexp(converted, -static_cast<int>(fractionBits));

    return WriteFloatingLane(converted, elementSize);
}

static __int128 SaturatingLeftShift(__int128 value, Types::I32 amount)
{
    // Beyond 64 places every non-zero lane saturates whatever the exact amount; more would overflow the 128 bits.
    return value << ((amount > 63) ? 63 : amount);
}

static Types::U64 ShiftLane(Types::U64 value, Types::I64 amount, Types::U32 bits, bool signedShift)
{
    if (amount >= static_cast<Types::I64>(bits)) return 0;

    if (amount >= 0) return Truncate(value << amount, bits);

    const Types::I64 right = -amount;

    if (right >= static_cast<Types::I64>(bits))
    {
        if (!signedShift) return 0;
        return (SignExtendBits(value, bits) >> 63) != 0 ? Truncate(~Types::U64(0), bits) : 0;
    }

    if (!signedShift) return Truncate(value, bits) >> right;

    return Truncate(static_cast<Types::U64>(static_cast<Types::I64>(SignExtendBits(value, bits)) >> right), bits);
}

static Types::U64 PolynomialMultiply(Types::U64 left, Types::U64 right, Types::U32 bits)
{
    Types::U64 result = 0;

    for (Types::U32 index = 0; index < bits; ++index)
    {
        if (((right >> index) & 1u) != 0) result ^= left << index;
    }

    return result;
}

static CpuState::Vector PolynomialMultiplyWide(Types::U64 left, Types::U64 right)
{
    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 index = 0; index < 64u; ++index)
    {
        if (((right >> index) & 1u) == 0) continue;

        result.lo ^= index == 0 ? left : (left << index);
        result.hi ^= index == 0 ? 0 : (left >> (64u - index));
    }

    return result;
}

static Types::U64 SimdIntegerLane(Decoder::Op op, Types::U64 a, Types::U64 b, Types::U64 d, Types::U32 bits)
{
    const Types::U64 ones = Truncate(~Types::U64(0), bits);
    const Types::I64 sa = static_cast<Types::I64>(SignExtendBits(a, bits));
    const Types::I64 sb = static_cast<Types::I64>(SignExtendBits(b, bits));
    const Types::I64 sd = static_cast<Types::I64>(SignExtendBits(d, bits));

    switch (op)
    {
        case Decoder::Op::AddVec:
        case Decoder::Op::AddpVec:
        case Decoder::Op::AddScalar: return Truncate(a + b, bits);
        case Decoder::Op::SubVec:
        case Decoder::Op::SubScalar: return Truncate(a - b, bits);
        case Decoder::Op::MulVec: return Truncate(a * b, bits);
        case Decoder::Op::MlaVec: return Truncate(d + (a * b), bits);
        case Decoder::Op::MlsVec: return Truncate(d - (a * b), bits);
        case Decoder::Op::PmulVec: return Truncate(PolynomialMultiply(a, b, bits), bits);
        case Decoder::Op::SmaxVec:
        case Decoder::Op::SmaxpVec: return sa > sb ? a : b;
        case Decoder::Op::SminVec:
        case Decoder::Op::SminpVec: return sa < sb ? a : b;
        case Decoder::Op::UmaxVec:
        case Decoder::Op::UmaxpVec: return a > b ? a : b;
        case Decoder::Op::UminVec:
        case Decoder::Op::UminpVec: return a < b ? a : b;
        case Decoder::Op::SabdVec: return Truncate(static_cast<Types::U64>(sa > sb ? sa - sb : sb - sa), bits);
        case Decoder::Op::UabdVec: return a > b ? a - b : b - a;
        case Decoder::Op::SabaVec: return Truncate(d + static_cast<Types::U64>(sa > sb ? sa - sb : sb - sa), bits);
        case Decoder::Op::UabaVec: return Truncate(d + (a > b ? a - b : b - a), bits);
        case Decoder::Op::CmeqVec:
        case Decoder::Op::CmeqScalar: return a == b ? ones : 0;
        case Decoder::Op::CmgtVec:
        case Decoder::Op::CmgtScalar: return sa > sb ? ones : 0;
        case Decoder::Op::CmgeVec:
        case Decoder::Op::CmgeScalar: return sa >= sb ? ones : 0;
        case Decoder::Op::CmhiVec:
        case Decoder::Op::CmhiScalar: return a > b ? ones : 0;
        case Decoder::Op::CmhsVec:
        case Decoder::Op::CmhsScalar: return a >= b ? ones : 0;
        case Decoder::Op::CmtstVec:
        case Decoder::Op::CmtstScalar: return (a & b) != 0 ? ones : 0;
        case Decoder::Op::SshlVec: return ShiftLane(a, static_cast<Types::I64>(SignExtendBits(b, 8)), bits, true);
        case Decoder::Op::UshlVec: return ShiftLane(a, static_cast<Types::I64>(SignExtendBits(b, 8)), bits, false);
        case Decoder::Op::SqaddVec: return SaturateSignedWide(static_cast<__int128>(sa) + sb, bits);
        case Decoder::Op::SqsubVec: return SaturateSignedWide(static_cast<__int128>(sa) - sb, bits);
        case Decoder::Op::UqaddVec:
        {
            const Types::U64 sum = Truncate(a + b, bits);
            return sum < a ? ones : sum;
        }
        case Decoder::Op::UqsubVec: return a > b ? a - b : 0;
        case Decoder::Op::ShaddVec: return Truncate(static_cast<Types::U64>((sa + sb) >> 1), bits);
        case Decoder::Op::UhaddVec: return (a + b) >> 1;
        case Decoder::Op::SrhaddVec: return Truncate(static_cast<Types::U64>((sa + sb + 1) >> 1), bits);
        case Decoder::Op::UrhaddVec: return (a + b + 1u) >> 1;
        case Decoder::Op::ShsubVec: return Truncate(static_cast<Types::U64>((sa - sb) >> 1), bits);
        case Decoder::Op::UhsubVec: return Truncate((a - b) >> 1, bits);
        case Decoder::Op::SqshlVec:
        {
            const Types::I32 amount = ShiftAmountFromLane(b);
            if (amount < 0) return Truncate(static_cast<Types::U64>(sa >> ((-amount > 63) ? 63 : -amount)), bits);
            return SaturateSignedWide(SaturatingLeftShift(sa, amount), bits);
        }
        case Decoder::Op::SrshlVec: return Truncate(static_cast<Types::U64>(static_cast<Types::I64>(
            RoundingShift(sa, ShiftAmountFromLane(b)))), bits);
        case Decoder::Op::SqrshlVec:
        {
            const Types::I32 amount = ShiftAmountFromLane(b);
            return SaturateSignedWide((amount < 0) ? RoundingShift(sa, amount) : SaturatingLeftShift(sa, amount), bits);
        }
        case Decoder::Op::UqshlVec:
        {
            const Types::I32 amount = ShiftAmountFromLane(b);
            if (amount < 0) return (-amount > 63) ? 0 : (a >> -amount);
            return SaturateUnsignedWide(SaturatingLeftShift(static_cast<__int128>(a), amount), bits);
        }
        case Decoder::Op::UrshlVec: return Truncate(static_cast<Types::U64>(static_cast<Types::I64>(
            RoundingShift(static_cast<__int128>(a), ShiftAmountFromLane(b)))), bits);
        case Decoder::Op::UqrshlVec:
        {
            const Types::I32 amount = ShiftAmountFromLane(b);
            const __int128 wide = static_cast<__int128>(a);
            return SaturateUnsignedWide((amount < 0) ? RoundingShift(wide, amount) : SaturatingLeftShift(wide, amount), bits);
        }
        case Decoder::Op::SqdmulhVec: return SaturateSignedWide((static_cast<__int128>(sa) * sb * 2) >> bits, bits);
        case Decoder::Op::SqrdmulhVec: return SaturateSignedWide(((static_cast<__int128>(sa) * sb * 2)
            + (static_cast<__int128>(1) << (bits - 1))) >> bits, bits);
        case Decoder::Op::SqrdmlahVec: return SaturateSignedWide(((static_cast<__int128>(sd) << bits)
            + (static_cast<__int128>(sa) * sb * 2) + (static_cast<__int128>(1) << (bits - 1))) >> bits, bits);
        case Decoder::Op::SqrdmlshVec: return SaturateSignedWide(((static_cast<__int128>(sd) << bits)
            - (static_cast<__int128>(sa) * sb * 2) + (static_cast<__int128>(1) << (bits - 1))) >> bits, bits);
        default: break;
    }

    return 0;
}

static Types::U64 ConvertFloatingToInteger(double value, bool signedResult, bool wide, Types::U32 mode)
{
    double rounded = value;

    if (mode == 0) rounded = __builtin_nearbyint(value);
    if (mode == 1) rounded = __builtin_ceil(value);
    if (mode == 2) rounded = __builtin_floor(value);
    if (mode == 3) rounded = __builtin_trunc(value);
    if (mode == 4) rounded = __builtin_round(value);

    if (rounded != rounded) return 0;

    if (signedResult)
    {
        const double limit = wide ? 9223372036854775808.0 : 2147483648.0;

        if (rounded >= limit) return wide ? 0x7FFFFFFFFFFFFFFFull : 0x7FFFFFFFull;
        if (rounded < -limit) return wide ? 0x8000000000000000ull : 0x80000000ull;

        return wide ? static_cast<Types::U64>(static_cast<Types::I64>(rounded))
                    : Truncate(static_cast<Types::U64>(static_cast<Types::I64>(rounded)), 32);
    }

    const double limit = wide ? 18446744073709551616.0 : 4294967296.0;

    if (rounded <= 0.0) return 0;
    if (rounded >= limit) return wide ? ~Types::U64(0) : 0xFFFFFFFFull;

    return static_cast<Types::U64>(rounded);
}

static double RoundToIntegralWithinRange(double value, bool towardZero, Types::U32 integerBits)
{
    const double limit = (integerBits == 64) ? 9223372036854775808.0 : 2147483648.0;

    if (value != value) return -limit;

    const double rounded = towardZero ? __builtin_trunc(value) : __builtin_nearbyint(value);

    if (rounded >= limit) return -limit;
    if (rounded < -limit) return -limit;

    return rounded;
}

static bool IsRoundToIntegralFitOp(Decoder::Op op, bool& towardZero, Types::U32& integerBits)
{
    towardZero = op == Decoder::Op::Frint32ZScalar || op == Decoder::Op::Frint64ZScalar || op == Decoder::Op::Frint32ZVec
        || op == Decoder::Op::Frint64ZVec;
    integerBits = (op == Decoder::Op::Frint64ZScalar || op == Decoder::Op::Frint64XScalar || op == Decoder::Op::Frint64ZVec
                   || op == Decoder::Op::Frint64XVec)
        ? 64u
        : 32u;

    switch (op)
    {
        case Decoder::Op::Frint32ZScalar:
        case Decoder::Op::Frint32XScalar:
        case Decoder::Op::Frint64ZScalar:
        case Decoder::Op::Frint64XScalar:
        case Decoder::Op::Frint32ZVec:
        case Decoder::Op::Frint32XVec:
        case Decoder::Op::Frint64ZVec:
        case Decoder::Op::Frint64XVec: return true;
        default: break;
    }

    return false;
}

static bool IsNarrowingShiftOp(Decoder::Op op)
{
    return op == Decoder::Op::ShrnVec || op == Decoder::Op::RshrnVec || op == Decoder::Op::SqshrnVec
        || op == Decoder::Op::UqshrnVec || op == Decoder::Op::SqrshrnVec || op == Decoder::Op::UqrshrnVec
        || op == Decoder::Op::SqshrunVec || op == Decoder::Op::SqrshrunVec;
}

static Types::U32 VectorRoundingMode(Decoder::Op op)
{
    switch (op)
    {
        case Decoder::Op::FcvtnsVec:
        case Decoder::Op::FcvtnuVec:
        case Decoder::Op::FrintNVec: return 0;
        case Decoder::Op::FcvtpsVec:
        case Decoder::Op::FcvtpuVec:
        case Decoder::Op::FrintPVec: return 1;
        case Decoder::Op::FcvtmsVec:
        case Decoder::Op::FcvtmuVec:
        case Decoder::Op::FrintMVec: return 2;
        case Decoder::Op::FcvtzsVec:
        case Decoder::Op::FcvtzuVec:
        case Decoder::Op::FrintZVec: return 3;
        case Decoder::Op::FrintXVec:
        case Decoder::Op::FrintIVec: return 0;
        default: break;
    }

    return 4;
}

static bool IsPairwiseSimdOp(Decoder::Op op)
{
    return op == Decoder::Op::AddpVec || op == Decoder::Op::SmaxpVec || op == Decoder::Op::SminpVec
        || op == Decoder::Op::UmaxpVec || op == Decoder::Op::UminpVec;
}

static void ExecuteSimdIntegerThreeSame(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 lanes = instruction.elementCount;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    if (IsPairwiseSimdOp(instruction.op))
    {
        for (Types::U32 lane = 0; lane < lanes; ++lane)
        {
            const bool upper = lane >= (lanes / 2);
            const Types::U32 base = upper ? ((lane - (lanes / 2)) * 2u) : (lane * 2u);
            const CpuState::Vector& source = upper ? right : left;
            const Types::U64 first = VectorLane(source, instruction.elementSize, base);
            const Types::U64 second = VectorLane(source, instruction.elementSize, base + 1u);

            SetVectorLane(result, instruction.elementSize, lane, SimdIntegerLane(instruction.op, first, second, 0, bits));
        }

        core.v[instruction.rd] = result;
        return;
    }

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = VectorLane(left, instruction.elementSize, lane);
        const Types::U64 b = VectorLane(right, instruction.elementSize, lane);
        const Types::U64 d = VectorLane(destination, instruction.elementSize, lane);

        SetVectorLane(result, instruction.elementSize, lane, SimdIntegerLane(instruction.op, a, b, d, bits));
    }

    core.v[instruction.rd] = result;
}

static bool IsPairwiseFloatingOp(Decoder::Op op)
{
    return op == Decoder::Op::FaddpVec || op == Decoder::Op::FmaxpVec || op == Decoder::Op::FminpVec
        || op == Decoder::Op::FmaxnmpVec || op == Decoder::Op::FminnmpVec;
}

static void FloatingLaneResult(Decoder::Op op, double a, double b, Types::U64 rawD, Types::U64 ones, Types::U64& encoded,
                               Types::U32 elementSize, Types::U64 rawA, Types::U64 rawB)
{
    switch (op)
    {
        case Decoder::Op::FaddVec:
        case Decoder::Op::FaddpVec: encoded = FloatingAddLane(rawA, rawB, elementSize); return;
        case Decoder::Op::FsubVec: encoded = FloatingSubtractLane(rawA, rawB, elementSize); return;
        case Decoder::Op::FmulVec: encoded = FloatingMultiplyLane(rawA, rawB, elementSize, false); return;
        case Decoder::Op::FmulxVec: encoded = FloatingMultiplyLane(rawA, rawB, elementSize, true); return;
        case Decoder::Op::FdivVec: encoded = FloatingDivideLane(rawA, rawB, elementSize); return;
        case Decoder::Op::FmaxVec:
        case Decoder::Op::FmaxpVec: encoded = FloatingMinMaxLane(rawA, rawB, elementSize, false, false); return;
        case Decoder::Op::FminVec:
        case Decoder::Op::FminpVec: encoded = FloatingMinMaxLane(rawA, rawB, elementSize, true, false); return;
        case Decoder::Op::FmaxnmpVec:
        case Decoder::Op::FmaxnmVec: encoded = FloatingMinMaxLane(rawA, rawB, elementSize, false, true); return;
        case Decoder::Op::FminnmpVec:
        case Decoder::Op::FminnmVec: encoded = FloatingMinMaxLane(rawA, rawB, elementSize, true, true); return;
        case Decoder::Op::FabdVec: encoded = FloatingSubtractLane(rawA, rawB, elementSize) & ~FloatingSignBit(elementSize); return;
        case Decoder::Op::FmlaVec: encoded = FloatingFusedLane(rawD, rawA, rawB, elementSize); return;
        case Decoder::Op::FmlsVec: encoded = FloatingFusedLane(rawD, FloatingNegateLane(rawA, elementSize), rawB, elementSize); return;
        case Decoder::Op::FrecpsVec: encoded = FloatingStepLane(rawA, rawB, elementSize, false); return;
        case Decoder::Op::FrsqrtsVec: encoded = FloatingStepLane(rawA, rawB, elementSize, true); return;
        case Decoder::Op::FcmeqVec: encoded = (a == b) ? ones : 0; return;
        case Decoder::Op::FcmgeVec: encoded = (a >= b) ? ones : 0; return;
        case Decoder::Op::FcmgtVec: encoded = (a > b) ? ones : 0; return;
        case Decoder::Op::FacgeVec: encoded = ((a < 0.0 ? -a : a) >= (b < 0.0 ? -b : b)) ? ones : 0; return;
        case Decoder::Op::FacgtVec: encoded = ((a < 0.0 ? -a : a) > (b < 0.0 ? -b : b)) ? ones : 0; return;
        default: break;
    }

    encoded = 0;
}

static void ExecuteSimdFloatingThreeSame(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 lanes = instruction.elementCount;
    const Types::U32 elementSize = instruction.elementSize;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];
    const Types::U64 ones = Truncate(~Types::U64(0), elementSize * 8u);

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        Types::U64 rawFirst = 0;
        Types::U64 rawSecond = 0;

        if (IsPairwiseFloatingOp(instruction.op))
        {
            const bool upper = lane >= (lanes / 2u);
            const Types::U32 base = upper ? ((lane - (lanes / 2u)) * 2u) : (lane * 2u);
            const CpuState::Vector& source = upper ? right : left;

            rawFirst = VectorLane(source, elementSize, base);
            rawSecond = VectorLane(source, elementSize, base + 1u);
        }
        else
        {
            rawFirst = VectorLane(left, elementSize, lane);
            rawSecond = VectorLane(right, elementSize, lane);
        }

        const double first = ReadFloatingLane(rawFirst, elementSize);
        const double second = ReadFloatingLane(rawSecond, elementSize);
        const Types::U64 accumulator = VectorLane(destination, elementSize, lane);
        Types::U64 encoded = 0;

        FloatingLaneResult(instruction.op, first, second, accumulator, ones, encoded, elementSize, rawFirst, rawSecond);
        SetVectorLane(result, elementSize, lane, encoded);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdTwoRegister(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U64 ones = Truncate(~Types::U64(0), bits);
    const CpuState::Vector source = core.v[instruction.rn];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    if (instruction.op == Decoder::Op::XtnVec)
    {
        const Types::U32 lanes = instruction.elementCount;
        const Types::U32 base = instruction.is64Bit ? lanes : 0u;

        if (instruction.is64Bit) result = core.v[instruction.rd];

        for (Types::U32 lane = 0; lane < lanes; ++lane)
        {
            SetVectorLane(result, elementSize, base + lane, VectorLane(source, elementSize * 2u, lane));
        }

        if (!instruction.is64Bit) result.hi = 0;

        core.v[instruction.rd] = result;
        return;
    }

    const Types::U32 lanes = instruction.elementCount;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = VectorLane(source, elementSize, lane);
        const Types::I64 sa = static_cast<Types::I64>(SignExtendBits(a, bits));
        Types::U64 value = 0;

        switch (instruction.op)
        {
            case Decoder::Op::NotVec: value = ~a; break;
            case Decoder::Op::NegVec:
            case Decoder::Op::NegScalar: value = Truncate(0u - a, bits); break;
            case Decoder::Op::AbsVec:
            case Decoder::Op::AbsScalar: value = Truncate(static_cast<Types::U64>(sa < 0 ? -sa : sa), bits); break;
            case Decoder::Op::CntVec: value = static_cast<Types::U64>(__builtin_popcountll(a & 0xFFull)); break;
            case Decoder::Op::ClzVec: value = (a == 0) ? bits : (static_cast<Types::U64>(__builtin_clzll(a)) - (64u - bits)); break;
            case Decoder::Op::ClsVec:
            {
                const Types::U64 folded = Truncate(a ^ (a >> 1), bits - 1);
                value = (folded == 0) ? (bits - 1) : (static_cast<Types::U64>(__builtin_clzll(folded)) - (64u - bits) - 1u);
                break;
            }
            case Decoder::Op::RbitVec:
            {
                for (Types::U32 bit = 0; bit < bits; ++bit)
                {
                    if (((a >> bit) & 1u) != 0) value |= Types::U64(1) << (bits - 1u - bit);
                }
                break;
            }
            case Decoder::Op::CmeqZeroVec: value = (a == 0) ? ones : 0; break;
            case Decoder::Op::CmgtZeroVec: value = (sa > 0) ? ones : 0; break;
            case Decoder::Op::CmgeZeroVec: value = (sa >= 0) ? ones : 0; break;
            case Decoder::Op::CmleZeroVec: value = (sa <= 0) ? ones : 0; break;
            case Decoder::Op::CmltZeroVec: value = (sa < 0) ? ones : 0; break;
            case Decoder::Op::FabsVec: value = a & ~FloatingSignBit(elementSize); break;
            case Decoder::Op::FnegVec: value = FloatingNegateLane(a, elementSize); break;
            case Decoder::Op::FsqrtVec: value = FloatingSquareRootLane(a, elementSize); break;
            case Decoder::Op::ScvtfVec: value = WriteFloatingLane(static_cast<double>(sa), elementSize); break;
            case Decoder::Op::UcvtfVec: value = WriteFloatingLane(static_cast<double>(a), elementSize); break;
            case Decoder::Op::FcvtzsVec:
                value = Truncate(ConvertFloatingToInteger(ReadFloatingLane(a, elementSize), true, bits == 64,
                                                          VectorRoundingMode(instruction.op)), bits);
                break;
            case Decoder::Op::FcvtzuVec:
            case Decoder::Op::FcvtnuVec:
            case Decoder::Op::FcvtmuVec:
            case Decoder::Op::FcvtpuVec:
            case Decoder::Op::FcvtauVec:
                value = Truncate(ConvertFloatingToInteger(ReadFloatingLane(a, elementSize), false, bits == 64,
                                                          VectorRoundingMode(instruction.op)), bits);
                break;
            case Decoder::Op::FcvtnsVec:
            case Decoder::Op::FcvtmsVec:
            case Decoder::Op::FcvtpsVec:
            case Decoder::Op::FcvtasVec:
                value = Truncate(ConvertFloatingToInteger(ReadFloatingLane(a, elementSize), true, bits == 64,
                                                          VectorRoundingMode(instruction.op)), bits);
                break;
            case Decoder::Op::FrintNVec:
            case Decoder::Op::FrintPVec:
            case Decoder::Op::FrintMVec:
            case Decoder::Op::FrintZVec:
            case Decoder::Op::FrintAVec:
            case Decoder::Op::FrintXVec:
            case Decoder::Op::FrintIVec: value = FloatingRoundLane(a, VectorRoundingMode(instruction.op), elementSize); break;
            case Decoder::Op::Frint32ZVec:
            case Decoder::Op::Frint32XVec:
            case Decoder::Op::Frint64ZVec:
            case Decoder::Op::Frint64XVec:
            {
                bool towardZero = false;
                Types::U32 integerBits = 32;

                IsRoundToIntegralFitOp(instruction.op, towardZero, integerBits);
                value = WriteFloatingLane(RoundToIntegralWithinRange(ReadFloatingLane(a, elementSize), towardZero, integerBits),
                                          elementSize);
                break;
            }
            case Decoder::Op::FrecpeVec: value = FloatingReciprocalEstimateLane(a, elementSize); break;
            case Decoder::Op::FrsqrteVec: value = FloatingReciprocalRootEstimateLane(a, elementSize); break;
            case Decoder::Op::FrecpxVec: value = FloatingReciprocalExponentLane(a, elementSize); break;
            case Decoder::Op::UrecpeVec:
                value = ((a >> 31) == 0) ? ones : (Types::U64(ReciprocalEstimate(static_cast<Types::U32>(a >> 23))) << 23);
                break;
            case Decoder::Op::UrsqrteVec:
                value = ((a >> 30) == 0) ? ones : (Types::U64(SQUARE_ROOT_ESTIMATES.values[a >> 23]) << 23);
                break;
            case Decoder::Op::SuqaddVec:
            {
                const Types::I64 previous = static_cast<Types::I64>(SignExtendBits(VectorLane(destination, elementSize, lane), bits));
                value = SaturateSignedWide(static_cast<__int128>(previous) + static_cast<__int128>(a), bits);
                break;
            }
            case Decoder::Op::UsqaddVec:
                value = SaturateUnsignedWide(static_cast<__int128>(VectorLane(destination, elementSize, lane)) + sa, bits);
                break;
            case Decoder::Op::FcmgtZeroVec: value = (ReadFloatingLane(a, elementSize) > 0.0) ? ones : 0; break;
            case Decoder::Op::FcmgeZeroVec: value = (ReadFloatingLane(a, elementSize) >= 0.0) ? ones : 0; break;
            case Decoder::Op::FcmeqZeroVec: value = (ReadFloatingLane(a, elementSize) == 0.0) ? ones : 0; break;
            case Decoder::Op::FcmleZeroVec: value = (ReadFloatingLane(a, elementSize) <= 0.0) ? ones : 0; break;
            case Decoder::Op::FcmltZeroVec: value = (ReadFloatingLane(a, elementSize) < 0.0) ? ones : 0; break;
            case Decoder::Op::SqabsVec: value = SaturateSignedWide(sa < 0 ? -static_cast<__int128>(sa) : sa, bits); break;
            case Decoder::Op::SqnegVec: value = SaturateSignedWide(-static_cast<__int128>(sa), bits); break;
            default: break;
        }

        SetVectorLane(result, elementSize, lane, value);
    }

    if (instruction.op == Decoder::Op::Rev16Vec || instruction.op == Decoder::Op::Rev32Vec
        || instruction.op == Decoder::Op::Rev64Vec)
    {
        Types::U32 groupBytes = 8;

        if (instruction.op == Decoder::Op::Rev16Vec) groupBytes = 2;
        if (instruction.op == Decoder::Op::Rev32Vec) groupBytes = 4;

        const Types::U32 totalBytes = instruction.is64Bit ? 16u : 8u;
        const Types::U32 perGroup = groupBytes / elementSize;

        result.lo = 0;
        result.hi = 0;

        for (Types::U32 index = 0; index < (totalBytes / elementSize); ++index)
        {
            const Types::U32 base = (index / perGroup) * perGroup;
            const Types::U32 offset = index % perGroup;

            SetVectorLane(result, elementSize, base + (perGroup - 1u - offset), VectorLane(source, elementSize, index));
        }
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdAcross(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 lanes = instruction.elementCount;
    const CpuState::Vector source = core.v[instruction.rn];
    const bool widening = instruction.op == Decoder::Op::SaddlvVec || instruction.op == Decoder::Op::UaddlvVec;

    if (instruction.op == Decoder::Op::FmaxvVec || instruction.op == Decoder::Op::FminvVec
        || instruction.op == Decoder::Op::FmaxnmvVec || instruction.op == Decoder::Op::FminnmvVec)
    {
        const bool minimum = instruction.op == Decoder::Op::FminvVec || instruction.op == Decoder::Op::FminnmvVec;
        const bool numberForm = instruction.op == Decoder::Op::FmaxnmvVec || instruction.op == Decoder::Op::FminnmvVec;
        const Types::U32 elementSize = instruction.elementSize;
        Types::U64 values[16];
        const Types::U32 count = (lanes > 16u) ? 16u : lanes;
        Types::U32 remaining = count;

        values[0] = 0;

        for (Types::U32 lane = 0; lane < count; ++lane) values[lane] = VectorLane(source, elementSize, lane);

        while (remaining > 1u)
        {
            const Types::U32 half = remaining / 2u;

            for (Types::U32 index = 0; index < half; ++index)
            {
                const Types::U64 low = values[index * 2u];
                const Types::U64 high = values[(index * 2u) + 1u];

                values[index] = FloatingMinMaxLane(low, high, elementSize, minimum, numberForm);
            }

            remaining = half;
        }

        CpuState::Vector reduced;
        reduced.lo = values[0];
        reduced.hi = 0;

        core.v[instruction.rd] = reduced;
        return;
    }

    Types::U64 accumulator = VectorLane(source, instruction.elementSize, 0);

    if (widening && instruction.op == Decoder::Op::SaddlvVec) accumulator = SignExtendBits(accumulator, bits);

    for (Types::U32 lane = 1; lane < lanes; ++lane)
    {
        const Types::U64 value = VectorLane(source, instruction.elementSize, lane);

        switch (instruction.op)
        {
            case Decoder::Op::AddvVec: accumulator = Truncate(accumulator + value, bits); break;
            case Decoder::Op::SaddlvVec: accumulator += SignExtendBits(value, bits); break;
            case Decoder::Op::UaddlvVec: accumulator += value; break;
            case Decoder::Op::SmaxvVec:
                if (static_cast<Types::I64>(SignExtendBits(value, bits)) > static_cast<Types::I64>(SignExtendBits(accumulator, bits)))
                {
                    accumulator = value;
                }
                break;
            case Decoder::Op::SminvVec:
                if (static_cast<Types::I64>(SignExtendBits(value, bits)) < static_cast<Types::I64>(SignExtendBits(accumulator, bits)))
                {
                    accumulator = value;
                }
                break;
            case Decoder::Op::UmaxvVec: if (value > accumulator) accumulator = value; break;
            case Decoder::Op::UminvVec: if (value < accumulator) accumulator = value; break;
            default: break;
        }
    }

    CpuState::Vector result;
    result.lo = widening ? Truncate(accumulator, bits * 2u) : Truncate(accumulator, bits);
    result.hi = 0;

    core.v[instruction.rd] = result;
}

static void ExecuteSimdShiftImmediate(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 lanes = instruction.elementCount;
    const Types::U32 amount = static_cast<Types::U32>(instruction.immediate);
    const CpuState::Vector source = core.v[instruction.rn];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    if (IsNarrowingShiftOp(instruction.op))
    {
        const Types::U32 base = instruction.is64Bit ? lanes : 0u;
        const Types::U32 wideBits = bits * 2u;
        const bool rounding = instruction.op == Decoder::Op::RshrnVec || instruction.op == Decoder::Op::SqrshrnVec
            || instruction.op == Decoder::Op::UqrshrnVec || instruction.op == Decoder::Op::SqrshrunVec;
        const bool signedSource = instruction.op == Decoder::Op::SqshrnVec || instruction.op == Decoder::Op::SqrshrnVec
            || instruction.op == Decoder::Op::SqshrunVec || instruction.op == Decoder::Op::SqrshrunVec;
        const bool unsignedResult = instruction.op == Decoder::Op::UqshrnVec || instruction.op == Decoder::Op::UqrshrnVec
            || instruction.op == Decoder::Op::SqshrunVec || instruction.op == Decoder::Op::SqrshrunVec;
        const bool saturating = instruction.op != Decoder::Op::ShrnVec && instruction.op != Decoder::Op::RshrnVec;

        if (instruction.is64Bit) result = destination;

        for (Types::U32 lane = 0; lane < lanes; ++lane)
        {
            const Types::U64 wide = VectorLane(source, elementSize * 2u, lane);
            const __int128 operand = signedSource
                ? static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(wide, wideBits)))
                : static_cast<__int128>(wide);
            const __int128 shifted = rounding ? RoundingShift(operand, -static_cast<Types::I32>(amount))
                                              : (operand >> amount);
            Types::U64 value = 0;

            if (!saturating) value = Truncate(static_cast<Types::U64>(static_cast<Types::I64>(shifted)), bits);
            else if (unsignedResult) value = SaturateUnsignedWide(shifted, bits);
            else value = SaturateSignedWide(shifted, bits);

            SetVectorLane(result, elementSize, base + lane, value);
        }

        if (!instruction.is64Bit) result.hi = 0;

        core.v[instruction.rd] = result;
        return;
    }

    if (instruction.op == Decoder::Op::SshllVec || instruction.op == Decoder::Op::UshllVec)
    {
        const Types::U32 base = instruction.is64Bit ? lanes : 0u;

        for (Types::U32 lane = 0; lane < lanes; ++lane)
        {
            const Types::U64 narrow = VectorLane(source, elementSize, base + lane);
            const Types::U64 widened = (instruction.op == Decoder::Op::SshllVec) ? SignExtendBits(narrow, bits) : narrow;

            SetVectorLane(result, elementSize * 2u, lane, Truncate(widened << amount, bits * 2u));
        }

        core.v[instruction.rd] = result;
        return;
    }

    const Types::U64 ones = Truncate(~Types::U64(0), bits);

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = VectorLane(source, elementSize, lane);
        const Types::U64 d = VectorLane(destination, elementSize, lane);
        Types::U64 value = 0;

        switch (instruction.op)
        {
            case Decoder::Op::ShlVec:
            case Decoder::Op::ShlScalar: value = Truncate(a << amount, bits); break;
            case Decoder::Op::UshrVec:
            case Decoder::Op::UshrScalar: value = (amount >= bits) ? 0 : (a >> amount); break;
            case Decoder::Op::SshrVec:
            case Decoder::Op::SshrScalar:
                value = Truncate(static_cast<Types::U64>(static_cast<Types::I64>(SignExtendBits(a, bits))
                    >> ((amount >= bits) ? (bits - 1u) : amount)), bits);
                break;
            case Decoder::Op::UsraVec: value = Truncate(d + ((amount >= bits) ? 0 : (a >> amount)), bits); break;
            case Decoder::Op::SsraVec:
                value = Truncate(d + static_cast<Types::U64>(static_cast<Types::I64>(SignExtendBits(a, bits))
                    >> ((amount >= bits) ? (bits - 1u) : amount)), bits);
                break;
            case Decoder::Op::SriVec:
            {
                const Types::U64 mask = (amount >= bits) ? 0 : (ones >> amount);
                value = (d & ~mask) | ((a >> amount) & mask);
                break;
            }
            case Decoder::Op::SliVec:
            {
                const Types::U64 mask = Truncate(ones << amount, bits);
                value = (d & ~mask) | (Truncate(a << amount, bits) & mask);
                break;
            }
            case Decoder::Op::SrshrVec:
                value = Truncate(static_cast<Types::U64>(static_cast<Types::I64>(
                    RoundingShift(static_cast<Types::I64>(SignExtendBits(a, bits)), -static_cast<Types::I32>(amount)))), bits);
                break;
            case Decoder::Op::UrshrVec:
                value = Truncate(static_cast<Types::U64>(static_cast<Types::I64>(
                    RoundingShift(static_cast<__int128>(a), -static_cast<Types::I32>(amount)))), bits);
                break;
            case Decoder::Op::SrsraVec:
                value = Truncate(d + static_cast<Types::U64>(static_cast<Types::I64>(
                    RoundingShift(static_cast<Types::I64>(SignExtendBits(a, bits)), -static_cast<Types::I32>(amount)))), bits);
                break;
            case Decoder::Op::UrsraVec:
                value = Truncate(d + static_cast<Types::U64>(static_cast<Types::I64>(
                    RoundingShift(static_cast<__int128>(a), -static_cast<Types::I32>(amount)))), bits);
                break;
            case Decoder::Op::SqshlImmVec:
                value = SaturateSignedWide(static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(a, bits))) << amount, bits);
                break;
            case Decoder::Op::UqshlImmVec: value = SaturateUnsignedWide(static_cast<__int128>(a) << amount, bits); break;
            case Decoder::Op::SqshluImmVec:
                value = SaturateUnsignedWide(static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(a, bits))) << amount, bits);
                break;
            case Decoder::Op::ScvtfFixedVec:
                value = WriteFloatingLane(__builtin_ldexp(static_cast<double>(static_cast<Types::I64>(SignExtendBits(a, bits))),
                                                          -static_cast<int>(amount)), elementSize);
                break;
            case Decoder::Op::UcvtfFixedVec:
                value = WriteFloatingLane(__builtin_ldexp(static_cast<double>(a), -static_cast<int>(amount)), elementSize);
                break;
            case Decoder::Op::FcvtzsFixedVec:
            {
                const double scaled = __builtin_ldexp(ReadFloatingLane(a, elementSize), static_cast<int>(amount));
                const Types::U64 saturated = ConvertFloatingToInteger(scaled, true, true, 3);

                value = SaturateSignedWide(static_cast<__int128>(static_cast<Types::I64>(saturated)), bits);
                break;
            }
            case Decoder::Op::FcvtzuFixedVec:
            {
                const double scaled = __builtin_ldexp(ReadFloatingLane(a, elementSize), static_cast<int>(amount));
                const Types::U64 saturated = ConvertFloatingToInteger(scaled, false, true, 3);

                value = SaturateUnsignedWide(static_cast<__int128>(saturated), bits);
                break;
            }
            default: break;
        }

        SetVectorLane(result, elementSize, lane, value);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdPermute(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 lanes = instruction.elementCount;
    const Types::U32 half = lanes / 2u;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        Types::U64 value = 0;

        switch (instruction.op)
        {
            case Decoder::Op::Zip1Vec:
            case Decoder::Op::Zip2Vec:
            {
                const Types::U32 base = (instruction.op == Decoder::Op::Zip2Vec) ? half : 0u;
                const Types::U32 pair = lane / 2u;
                value = ((lane & 1u) == 0) ? VectorLane(left, elementSize, base + pair)
                                           : VectorLane(right, elementSize, base + pair);
                break;
            }
            case Decoder::Op::Uzp1Vec:
            case Decoder::Op::Uzp2Vec:
            {
                const Types::U32 offset = (instruction.op == Decoder::Op::Uzp2Vec) ? 1u : 0u;
                const Types::U32 source = (lane * 2u) + offset;
                value = (source < lanes) ? VectorLane(left, elementSize, source)
                                         : VectorLane(right, elementSize, source - lanes);
                break;
            }
            case Decoder::Op::Trn1Vec:
            case Decoder::Op::Trn2Vec:
            {
                const Types::U32 offset = (instruction.op == Decoder::Op::Trn2Vec) ? 1u : 0u;
                const Types::U32 source = ((lane / 2u) * 2u) + offset;
                value = ((lane & 1u) == 0) ? VectorLane(left, elementSize, source) : VectorLane(right, elementSize, source);
                break;
            }
            default: break;
        }

        SetVectorLane(result, elementSize, lane, value);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdExtract(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 total = instruction.is64Bit ? 16u : 8u;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 index = 0; index < total; ++index)
    {
        const Types::U32 source = index + instruction.index;
        const Types::U64 value = (source < total) ? VectorByte(left, source) : VectorByte(right, source - total);

        SetVectorLane(result, 1, index, value);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdTableLookup(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 total = instruction.is64Bit ? 16u : 8u;
    const Types::U32 tableBytes = instruction.elementCount * 16u;
    const CpuState::Vector indices = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 index = 0; index < total; ++index)
    {
        const Types::U32 selector = static_cast<Types::U32>(VectorByte(indices, index));
        Types::U64 value = 0;

        if (selector < tableBytes)
        {
            const CpuState::Vector& entry = core.v[(instruction.rn + (selector / 16u)) % 32u];
            value = VectorByte(entry, selector % 16u);
        }
        else if (instruction.op == Decoder::Op::TbxVec)
        {
            value = VectorByte(destination, index);
        }

        SetVectorLane(result, 1, index, value);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdWidening(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 lanes = instruction.elementCount;
    const Types::U32 base = instruction.is64Bit ? lanes : 0u;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];

    if (instruction.op == Decoder::Op::PmullVec && bits == 64)
    {
        core.v[instruction.rd] = PolynomialMultiplyWide(VectorLane(left, elementSize, base),
                                                        VectorLane(right, elementSize, base));
        return;
    }

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = VectorLane(left, elementSize, base + lane);
        const Types::U64 b = VectorLane(right, elementSize, base + lane);
        const Types::U64 d = VectorLane(destination, elementSize * 2u, lane);
        const Types::U64 sa = SignExtendBits(a, bits);
        const Types::U64 sb = SignExtendBits(b, bits);
        Types::U64 value = 0;

        switch (instruction.op)
        {
            case Decoder::Op::SaddlVec: value = sa + sb; break;
            case Decoder::Op::UaddlVec: value = a + b; break;
            case Decoder::Op::SsublVec: value = sa - sb; break;
            case Decoder::Op::UsublVec: value = a - b; break;
            case Decoder::Op::SmullVec: value = sa * sb; break;
            case Decoder::Op::UmullVec: value = a * b; break;
            case Decoder::Op::SmlalVec: value = d + (sa * sb); break;
            case Decoder::Op::UmlalVec: value = d + (a * b); break;
            case Decoder::Op::SmlslVec: value = d - (sa * sb); break;
            case Decoder::Op::UmlslVec: value = d - (a * b); break;
            case Decoder::Op::PmullVec: value = PolynomialMultiply(a, b, bits); break;
            default: break;
        }

        SetVectorLane(result, elementSize * 2u, lane, Truncate(value, bits * 2u));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdWideningExtra(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 lanes = instruction.elementCount;
    const Types::U32 base = instruction.is64Bit ? lanes : 0u;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    switch (instruction.op)
    {
        case Decoder::Op::SaddwVec:
        case Decoder::Op::UaddwVec:
        case Decoder::Op::SsubwVec:
        case Decoder::Op::UsubwVec:
        {
            const bool signedForm = instruction.op == Decoder::Op::SaddwVec || instruction.op == Decoder::Op::SsubwVec;
            const bool subtract = instruction.op == Decoder::Op::SsubwVec || instruction.op == Decoder::Op::UsubwVec;

            for (Types::U32 lane = 0; lane < lanes; ++lane)
            {
                const Types::U64 wide = VectorLane(left, elementSize * 2u, lane);
                const Types::U64 narrow = VectorLane(right, elementSize, base + lane);
                const Types::U64 extended = signedForm ? SignExtendBits(narrow, bits) : narrow;

                SetVectorLane(result, elementSize * 2u, lane, Truncate(subtract ? (wide - extended) : (wide + extended), bits * 2u));
            }

            core.v[instruction.rd] = result;
            return;
        }
        case Decoder::Op::AddhnVec:
        case Decoder::Op::SubhnVec:
        case Decoder::Op::RaddhnVec:
        case Decoder::Op::RsubhnVec:
        {
            const bool subtract = instruction.op == Decoder::Op::SubhnVec || instruction.op == Decoder::Op::RsubhnVec;
            const bool rounding = instruction.op == Decoder::Op::RaddhnVec || instruction.op == Decoder::Op::RsubhnVec;
            const Types::U32 wideBits = bits * 2u;

            if (instruction.is64Bit) result = destination;

            for (Types::U32 lane = 0; lane < lanes; ++lane)
            {
                const Types::U64 a = VectorLane(left, elementSize * 2u, lane);
                const Types::U64 b = VectorLane(right, elementSize * 2u, lane);
                Types::U64 total = Truncate(subtract ? (a - b) : (a + b), wideBits);

                if (rounding) total = Truncate(total + (Types::U64(1) << (bits - 1u)), wideBits);

                SetVectorLane(result, elementSize, base + lane, Truncate(total >> bits, bits));
            }

            if (!instruction.is64Bit) result.hi = 0;

            core.v[instruction.rd] = result;
            return;
        }
        case Decoder::Op::SaddlpVec:
        case Decoder::Op::UaddlpVec:
        case Decoder::Op::SadalpVec:
        case Decoder::Op::UadalpVec:
        {
            const bool signedForm = instruction.op == Decoder::Op::SaddlpVec || instruction.op == Decoder::Op::SadalpVec;
            const bool accumulate = instruction.op == Decoder::Op::SadalpVec || instruction.op == Decoder::Op::UadalpVec;
            const Types::U32 pairs = lanes / 2u;

            for (Types::U32 lane = 0; lane < pairs; ++lane)
            {
                const Types::U64 first = VectorLane(left, elementSize, lane * 2u);
                const Types::U64 second = VectorLane(left, elementSize, (lane * 2u) + 1u);
                const Types::U64 a = signedForm ? SignExtendBits(first, bits) : first;
                const Types::U64 b = signedForm ? SignExtendBits(second, bits) : second;
                const Types::U64 previous = accumulate ? VectorLane(destination, elementSize * 2u, lane) : 0;

                SetVectorLane(result, elementSize * 2u, lane, Truncate(previous + a + b, bits * 2u));
            }

            core.v[instruction.rd] = result;
            return;
        }
        case Decoder::Op::SqxtnVec:
        case Decoder::Op::UqxtnVec:
        case Decoder::Op::SqxtunVec:
        {
            const Types::U32 narrowLanes = (lanes == 1u) ? 1u : (8u / elementSize);

            if (instruction.is64Bit) result = destination;

            for (Types::U32 lane = 0; lane < narrowLanes; ++lane)
            {
                const Types::U64 wide = VectorLane(left, elementSize * 2u, lane);
                Types::U64 value = 0;

                if (instruction.op == Decoder::Op::UqxtnVec)
                {
                    value = SaturateUnsignedWide(static_cast<__int128>(wide), bits);
                }
                else
                {
                    const __int128 signedWide = static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(wide, bits * 2u)));
                    value = (instruction.op == Decoder::Op::SqxtnVec) ? SaturateSignedWide(signedWide, bits)
                                                                     : SaturateUnsignedWide(signedWide, bits);
                }

                SetVectorLane(result, elementSize, (instruction.is64Bit ? narrowLanes : 0u) + lane, value);
            }

            if (!instruction.is64Bit) result.hi = 0;

            core.v[instruction.rd] = result;
            return;
        }
        case Decoder::Op::ShllVec:
        {
            const Types::U32 sourceLanes = 8u / elementSize;

            for (Types::U32 lane = 0; lane < sourceLanes; ++lane)
            {
                const Types::U64 narrow = VectorLane(left, elementSize, base + lane);

                SetVectorLane(result, elementSize * 2u, lane, Truncate(narrow << bits, bits * 2u));
            }

            core.v[instruction.rd] = result;
            return;
        }
        default: break;
    }

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = VectorLane(left, elementSize, base + lane);
        const Types::U64 b = VectorLane(right, elementSize, base + lane);
        const Types::U64 d = VectorLane(destination, elementSize * 2u, lane);
        const Types::I64 sa = static_cast<Types::I64>(SignExtendBits(a, bits));
        const Types::I64 sb = static_cast<Types::I64>(SignExtendBits(b, bits));
        Types::U64 value = 0;

        switch (instruction.op)
        {
            case Decoder::Op::SabdlVec: value = static_cast<Types::U64>(sa > sb ? sa - sb : sb - sa); break;
            case Decoder::Op::UabdlVec: value = (a > b) ? (a - b) : (b - a); break;
            case Decoder::Op::SabalVec: value = d + static_cast<Types::U64>(sa > sb ? sa - sb : sb - sa); break;
            case Decoder::Op::UabalVec: value = d + ((a > b) ? (a - b) : (b - a)); break;
            case Decoder::Op::SqdmullVec:
                value = SaturateSignedWide(static_cast<__int128>(sa) * sb * 2, bits * 2u);
                break;
            case Decoder::Op::SqdmlalVec:
                value = SaturateSignedWide(static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(d, bits * 2u)))
                    + static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(
                        SaturateSignedWide(static_cast<__int128>(sa) * sb * 2, bits * 2u), bits * 2u))), bits * 2u);
                break;
            case Decoder::Op::SqdmlslVec:
                value = SaturateSignedWide(static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(d, bits * 2u)))
                    - static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(
                        SaturateSignedWide(static_cast<__int128>(sa) * sb * 2, bits * 2u), bits * 2u))), bits * 2u);
                break;
            default: break;
        }

        SetVectorLane(result, elementSize * 2u, lane, Truncate(value, bits * 2u));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdDotProduct(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 lanes = instruction.elementCount;
    const bool indexed = instruction.op == Decoder::Op::SdotElem || instruction.op == Decoder::Op::UdotElem;
    const bool signedLeft = instruction.op == Decoder::Op::SdotVec || instruction.op == Decoder::Op::SdotElem;
    const bool signedRight = signedLeft || instruction.op == Decoder::Op::UsdotVec;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];

    CpuState::Vector result = core.v[instruction.rd];

    if (!instruction.is64Bit) result.hi = 0;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U32 group = indexed ? instruction.index : lane;
        Types::I64 total = static_cast<Types::I64>(static_cast<Types::I32>(VectorLane(result, 4, lane)));

        for (Types::U32 part = 0; part < 4; ++part)
        {
            const Types::U64 a = VectorByte(left, (lane * 4u) + part);
            const Types::U64 b = VectorByte(right, (group * 4u) + part);
            const Types::I64 x = signedLeft ? static_cast<Types::I64>(SignExtendBits(a, 8)) : static_cast<Types::I64>(a);
            const Types::I64 y = signedRight ? static_cast<Types::I64>(SignExtendBits(b, 8)) : static_cast<Types::I64>(b);

            total += x * y;
        }

        SetVectorLane(result, 4, lane, static_cast<Types::U64>(total));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdMatrixMultiply(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const bool signedLeft = instruction.op == Decoder::Op::SmmlaVec;
    const bool signedRight = signedLeft || instruction.op == Decoder::Op::UsmmlaVec;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];

    CpuState::Vector result = core.v[instruction.rd];

    for (Types::U32 row = 0; row < 2; ++row)
    {
        for (Types::U32 column = 0; column < 2; ++column)
        {
            const Types::U32 lane = (row * 2u) + column;
            Types::I64 total = static_cast<Types::I64>(static_cast<Types::I32>(VectorLane(result, 4, lane)));

            for (Types::U32 part = 0; part < 8; ++part)
            {
                const Types::U64 a = VectorByte(left, (row * 8u) + part);
                const Types::U64 b = VectorByte(right, (column * 8u) + part);
                const Types::I64 x = signedLeft ? static_cast<Types::I64>(SignExtendBits(a, 8)) : static_cast<Types::I64>(a);
                const Types::I64 y = signedRight ? static_cast<Types::I64>(SignExtendBits(b, 8)) : static_cast<Types::I64>(b);

                total += x * y;
            }

            SetVectorLane(result, 4, lane, static_cast<Types::U64>(total));
        }
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdComplexAdd(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 pairs = static_cast<Types::U32>(instruction.elementCount) / 2u;
    const bool upper = instruction.immediate == 270;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 pair = 0; pair < pairs; ++pair)
    {
        const Types::U32 lane = pair * 2u;
        const Types::U64 realLeft = VectorLane(left, elementSize, lane);
        const Types::U64 imagLeft = VectorLane(left, elementSize, lane + 1u);
        const Types::U64 realRight = VectorLane(right, elementSize, lane);
        const Types::U64 imagRight = VectorLane(right, elementSize, lane + 1u);
        const Types::U64 realTerm = upper ? imagRight : FloatingNegateLane(imagRight, elementSize);
        const Types::U64 imagTerm = upper ? FloatingNegateLane(realRight, elementSize) : realRight;

        SetVectorLane(result, elementSize, lane, FloatingAddLane(realLeft, realTerm, elementSize));
        SetVectorLane(result, elementSize, lane + 1u, FloatingAddLane(imagLeft, imagTerm, elementSize));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdComplexMultiplyAdd(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 pairs = static_cast<Types::U32>(instruction.elementCount) / 2u;
    const Types::U32 rotation = static_cast<Types::U32>(instruction.immediate) / 90u;
    const Types::U32 flip = rotation & 1u;
    const bool negateImaginary = (rotation & 2u) != 0;
    const bool negateReal = (flip != 0) != negateImaginary;
    const bool indexed = instruction.op == Decoder::Op::FcmlaElem;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector accumulator = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 pair = 0; pair < pairs; ++pair)
    {
        const Types::U32 lane = pair * 2u;
        const Types::U32 base = indexed ? (static_cast<Types::U32>(instruction.index) * 2u) : lane;
        const Types::U64 factor = VectorLane(left, elementSize, lane + flip);
        const Types::U64 realSource = VectorLane(right, elementSize, base + flip);
        const Types::U64 imagSource = VectorLane(right, elementSize, base + 1u - flip);
        const Types::U64 realTerm = negateReal ? FloatingNegateLane(realSource, elementSize) : realSource;
        const Types::U64 imagTerm = negateImaginary ? FloatingNegateLane(imagSource, elementSize) : imagSource;
        const Types::U64 realBase = VectorLane(accumulator, elementSize, lane);
        const Types::U64 imagBase = VectorLane(accumulator, elementSize, lane + 1u);

        SetVectorLane(result, elementSize, lane, FloatingFusedLane(realBase, factor, realTerm, elementSize));
        SetVectorLane(result, elementSize, lane + 1u, FloatingFusedLane(imagBase, factor, imagTerm, elementSize));
    }

    core.v[instruction.rd] = result;
}

// The exact single-precision encoding of a half, with a signalling NaN left signalling.
static Types::U64 WidenHalfLane(Types::U64 raw)
{
    if (!FloatingLaneIsNan(raw, 2)) return SingleToBits(static_cast<float>(HalfToDouble(raw)));

    return ((raw & 0x8000u) << 16) | 0x7F800000u | ((raw & 0x3FFu) << 13);
}

static void ExecuteSimdFusedWidening(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const bool indexed = instruction.op == Decoder::Op::FmlalElem || instruction.op == Decoder::Op::FmlslElem;
    const bool subtract = instruction.op == Decoder::Op::FmlslVec || instruction.op == Decoder::Op::FmlslElem;
    const Types::U32 lanes = instruction.elementCount;
    const Types::U32 base = (instruction.index2 != 0) ? lanes : 0u;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = WidenHalfLane(VectorLane(left, 2, base + lane));
        const Types::U64 b = WidenHalfLane(VectorLane(right, 2, indexed ? instruction.index : (base + lane)));

        SetVectorLane(result, 4, lane, FloatingFusedLane(VectorLane(destination, 4, lane), subtract ? FloatingNegateLane(a, 4) : a, b, 4));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdIndexedElement(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 lanes = instruction.elementCount;
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector destination = core.v[instruction.rd];
    const Types::U64 element = VectorLane(core.v[instruction.rm], elementSize, instruction.index);

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    switch (instruction.op)
    {
        case Decoder::Op::MulElem:
        case Decoder::Op::MlaElem:
        case Decoder::Op::MlsElem:
        case Decoder::Op::SqdmulhElem:
        case Decoder::Op::SqrdmulhElem:
        case Decoder::Op::SqrdmlahElem:
        case Decoder::Op::SqrdmlshElem:
        {
            for (Types::U32 lane = 0; lane < lanes; ++lane)
            {
                const Types::U64 a = VectorLane(left, elementSize, lane);
                const Types::U64 d = VectorLane(destination, elementSize, lane);
                const Types::I64 sa = static_cast<Types::I64>(SignExtendBits(a, bits));
                const Types::I64 sb = static_cast<Types::I64>(SignExtendBits(element, bits));
                Types::U64 value = 0;

                if (instruction.op == Decoder::Op::MulElem) value = Truncate(a * element, bits);
                if (instruction.op == Decoder::Op::MlaElem) value = Truncate(d + (a * element), bits);
                if (instruction.op == Decoder::Op::MlsElem) value = Truncate(d - (a * element), bits);
                if (instruction.op == Decoder::Op::SqdmulhElem)
                {
                    value = SaturateSignedWide((static_cast<__int128>(sa) * sb * 2) >> bits, bits);
                }
                if (instruction.op == Decoder::Op::SqrdmulhElem)
                {
                    value = SaturateSignedWide(((static_cast<__int128>(sa) * sb * 2)
                        + (static_cast<__int128>(1) << (bits - 1))) >> bits, bits);
                }
                if (instruction.op == Decoder::Op::SqrdmlahElem) value = SimdIntegerLane(Decoder::Op::SqrdmlahVec, a, element, d, bits);
                if (instruction.op == Decoder::Op::SqrdmlshElem) value = SimdIntegerLane(Decoder::Op::SqrdmlshVec, a, element, d, bits);

                SetVectorLane(result, elementSize, lane, value);
            }

            core.v[instruction.rd] = result;
            return;
        }
        case Decoder::Op::FmulElem:
        case Decoder::Op::FmlaElem:
        case Decoder::Op::FmlsElem:
        case Decoder::Op::FmulxElem:
        {
            for (Types::U32 lane = 0; lane < lanes; ++lane)
            {
                const Types::U64 a = VectorLane(left, elementSize, lane);
                const Types::U64 d = VectorLane(destination, elementSize, lane);
                Types::U64 value = 0;

                if (instruction.op == Decoder::Op::FmulElem) value = FloatingMultiplyLane(a, element, elementSize, false);
                if (instruction.op == Decoder::Op::FmulxElem) value = FloatingMultiplyLane(a, element, elementSize, true);
                if (instruction.op == Decoder::Op::FmlaElem) value = FloatingFusedLane(d, a, element, elementSize);
                if (instruction.op == Decoder::Op::FmlsElem)
                {
                    value = FloatingFusedLane(d, FloatingNegateLane(a, elementSize), element, elementSize);
                }

                SetVectorLane(result, elementSize, lane, value);
            }

            core.v[instruction.rd] = result;
            return;
        }
        default: break;
    }

    const Types::U32 base = instruction.is64Bit ? lanes : 0u;
    const Types::I64 sb = static_cast<Types::I64>(SignExtendBits(element, bits));

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        const Types::U64 a = VectorLane(left, elementSize, base + lane);
        const Types::U64 d = VectorLane(destination, elementSize * 2u, lane);
        const Types::I64 sa = static_cast<Types::I64>(SignExtendBits(a, bits));
        Types::U64 value = 0;

        switch (instruction.op)
        {
            case Decoder::Op::SmullElem: value = static_cast<Types::U64>(sa * sb); break;
            case Decoder::Op::UmullElem: value = a * element; break;
            case Decoder::Op::SmlalElem: value = d + static_cast<Types::U64>(sa * sb); break;
            case Decoder::Op::UmlalElem: value = d + (a * element); break;
            case Decoder::Op::SmlslElem: value = d - static_cast<Types::U64>(sa * sb); break;
            case Decoder::Op::UmlslElem: value = d - (a * element); break;
            case Decoder::Op::SqdmullElem: value = SaturateSignedWide(static_cast<__int128>(sa) * sb * 2, bits * 2u); break;
            case Decoder::Op::SqdmlalElem:
                value = SaturateSignedWide(static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(d, bits * 2u)))
                    + static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(
                        SaturateSignedWide(static_cast<__int128>(sa) * sb * 2, bits * 2u), bits * 2u))), bits * 2u);
                break;
            case Decoder::Op::SqdmlslElem:
                value = SaturateSignedWide(static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(d, bits * 2u)))
                    - static_cast<__int128>(static_cast<Types::I64>(SignExtendBits(
                        SaturateSignedWide(static_cast<__int128>(sa) * sb * 2, bits * 2u), bits * 2u))), bits * 2u);
                break;
            default: break;
        }

        SetVectorLane(result, elementSize * 2u, lane, Truncate(value, bits * 2u));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdCopy(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 bits = ElementBits(instruction);
    const Types::U32 elementSize = instruction.elementSize;

    if (instruction.op == Decoder::Op::Umov || instruction.op == Decoder::Op::Smov)
    {
        const Types::U64 lane = VectorLane(core.v[instruction.rn], elementSize, instruction.index);
        const Types::U64 value = (instruction.op == Decoder::Op::Smov) ? SignExtendBits(lane, bits) : lane;

        CpuState::WriteGpr(core, instruction.rd, instruction.is64Bit ? value : Truncate(value, 32));
        return;
    }

    if (instruction.op == Decoder::Op::InsGeneral)
    {
        CpuState::Vector result = core.v[instruction.rd];

        SetVectorLane(result, elementSize, instruction.index, CpuState::ReadGpr(core, instruction.rn));
        core.v[instruction.rd] = result;
        return;
    }

    if (instruction.op == Decoder::Op::InsElement)
    {
        CpuState::Vector result = core.v[instruction.rd];

        SetVectorLane(result, elementSize, instruction.index, VectorLane(core.v[instruction.rn], elementSize, instruction.index2));
        core.v[instruction.rd] = result;
        return;
    }

    const Types::U64 value = (instruction.op == Decoder::Op::DupGeneral)
        ? CpuState::ReadGpr(core, instruction.rn)
        : VectorLane(core.v[instruction.rn], elementSize, instruction.index);

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 lane = 0; lane < instruction.elementCount; ++lane)
    {
        SetVectorLane(result, elementSize, lane, value);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdModifiedImmediate(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U64 immediate = static_cast<Types::U64>(instruction.immediate);
    CpuState::Vector result = core.v[instruction.rd];

    switch (instruction.op)
    {
        case Decoder::Op::MoviVec:
        case Decoder::Op::FmovVecImm: result.lo = immediate; result.hi = immediate; break;
        case Decoder::Op::MvniVec: result.lo = ~immediate; result.hi = ~immediate; break;
        case Decoder::Op::OrrVecImm: result.lo |= immediate; result.hi |= immediate; break;
        case Decoder::Op::BicVecImm: result.lo &= ~immediate; result.hi &= ~immediate; break;
        default: break;
    }

    if (!instruction.is64Bit) result.hi = 0;

    core.v[instruction.rd] = result;
}

static void ExecuteSimdLogical(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const CpuState::Vector left = core.v[instruction.rn];
    const CpuState::Vector right = core.v[instruction.rm];
    const CpuState::Vector destination = core.v[instruction.rd];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    switch (instruction.op)
    {
        case Decoder::Op::AndVec: result.lo = left.lo & right.lo; result.hi = left.hi & right.hi; break;
        case Decoder::Op::BicVec: result.lo = left.lo & ~right.lo; result.hi = left.hi & ~right.hi; break;
        case Decoder::Op::OrrVec: result.lo = left.lo | right.lo; result.hi = left.hi | right.hi; break;
        case Decoder::Op::OrnVec: result.lo = left.lo | ~right.lo; result.hi = left.hi | ~right.hi; break;
        case Decoder::Op::EorVec: result.lo = left.lo ^ right.lo; result.hi = left.hi ^ right.hi; break;
        case Decoder::Op::BslVec:
            result.lo = (left.lo & destination.lo) | (right.lo & ~destination.lo);
            result.hi = (left.hi & destination.hi) | (right.hi & ~destination.hi);
            break;
        case Decoder::Op::BitVec:
            result.lo = (destination.lo & ~right.lo) | (left.lo & right.lo);
            result.hi = (destination.hi & ~right.hi) | (left.hi & right.hi);
            break;
        case Decoder::Op::BifVec:
            result.lo = (destination.lo & right.lo) | (left.lo & ~right.lo);
            result.hi = (destination.hi & right.hi) | (left.hi & ~right.hi);
            break;
        default: break;
    }

    if (!instruction.is64Bit) result.hi = 0;

    core.v[instruction.rd] = result;
}

static const Types::U8 AES_SBOX[256] =
{
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16
};

static const Types::U8 AES_INVERSE_SBOX[256] =
{
    0x52, 0x09, 0x6A, 0xD5, 0x30, 0x36, 0xA5, 0x38, 0xBF, 0x40, 0xA3, 0x9E, 0x81, 0xF3, 0xD7, 0xFB,
    0x7C, 0xE3, 0x39, 0x82, 0x9B, 0x2F, 0xFF, 0x87, 0x34, 0x8E, 0x43, 0x44, 0xC4, 0xDE, 0xE9, 0xCB,
    0x54, 0x7B, 0x94, 0x32, 0xA6, 0xC2, 0x23, 0x3D, 0xEE, 0x4C, 0x95, 0x0B, 0x42, 0xFA, 0xC3, 0x4E,
    0x08, 0x2E, 0xA1, 0x66, 0x28, 0xD9, 0x24, 0xB2, 0x76, 0x5B, 0xA2, 0x49, 0x6D, 0x8B, 0xD1, 0x25,
    0x72, 0xF8, 0xF6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xD4, 0xA4, 0x5C, 0xCC, 0x5D, 0x65, 0xB6, 0x92,
    0x6C, 0x70, 0x48, 0x50, 0xFD, 0xED, 0xB9, 0xDA, 0x5E, 0x15, 0x46, 0x57, 0xA7, 0x8D, 0x9D, 0x84,
    0x90, 0xD8, 0xAB, 0x00, 0x8C, 0xBC, 0xD3, 0x0A, 0xF7, 0xE4, 0x58, 0x05, 0xB8, 0xB3, 0x45, 0x06,
    0xD0, 0x2C, 0x1E, 0x8F, 0xCA, 0x3F, 0x0F, 0x02, 0xC1, 0xAF, 0xBD, 0x03, 0x01, 0x13, 0x8A, 0x6B,
    0x3A, 0x91, 0x11, 0x41, 0x4F, 0x67, 0xDC, 0xEA, 0x97, 0xF2, 0xCF, 0xCE, 0xF0, 0xB4, 0xE6, 0x73,
    0x96, 0xAC, 0x74, 0x22, 0xE7, 0xAD, 0x35, 0x85, 0xE2, 0xF9, 0x37, 0xE8, 0x1C, 0x75, 0xDF, 0x6E,
    0x47, 0xF1, 0x1A, 0x71, 0x1D, 0x29, 0xC5, 0x89, 0x6F, 0xB7, 0x62, 0x0E, 0xAA, 0x18, 0xBE, 0x1B,
    0xFC, 0x56, 0x3E, 0x4B, 0xC6, 0xD2, 0x79, 0x20, 0x9A, 0xDB, 0xC0, 0xFE, 0x78, 0xCD, 0x5A, 0xF4,
    0x1F, 0xDD, 0xA8, 0x33, 0x88, 0x07, 0xC7, 0x31, 0xB1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xEC, 0x5F,
    0x60, 0x51, 0x7F, 0xA9, 0x19, 0xB5, 0x4A, 0x0D, 0x2D, 0xE5, 0x7A, 0x9F, 0x93, 0xC9, 0x9C, 0xEF,
    0xA0, 0xE0, 0x3B, 0x4D, 0xAE, 0x2A, 0xF5, 0xB0, 0xC8, 0xEB, 0xBB, 0x3C, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2B, 0x04, 0x7E, 0xBA, 0x77, 0xD6, 0x26, 0xE1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0C, 0x7D
};

static const Types::U8 AES_SHIFT_ROWS[16] = { 0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11 };
static const Types::U8 AES_INVERSE_SHIFT_ROWS[16] = { 0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3 };

static Types::U8 GaloisMultiply(Types::U8 value, Types::U8 factor)
{
    Types::U8 result = 0;
    Types::U8 running = value;

    for (Types::U32 bit = 0; bit < 8; ++bit)
    {
        if (((factor >> bit) & 1u) != 0) result ^= running;

        const bool overflow = (running & 0x80u) != 0;
        running = static_cast<Types::U8>(running << 1);
        if (overflow) running ^= 0x1Bu;
    }

    return result;
}

static void AesMixColumns(const Types::U8* input, Types::U8* output, bool inverse)
{
    static const Types::U8 FORWARD[4] = { 2, 3, 1, 1 };
    static const Types::U8 INVERSE[4] = { 14, 11, 13, 9 };

    const Types::U8* coefficients = inverse ? INVERSE : FORWARD;

    for (Types::U32 column = 0; column < 4; ++column)
    {
        const Types::U8* bytes = input + (column * 4u);

        for (Types::U32 row = 0; row < 4; ++row)
        {
            Types::U8 value = 0;

            for (Types::U32 term = 0; term < 4; ++term)
            {
                value ^= GaloisMultiply(bytes[(row + term) % 4u], coefficients[term]);
            }

            output[(column * 4u) + row] = value;
        }
    }
}

static void VectorToBytes(const CpuState::Vector& value, Types::U8* bytes)
{
    for (Types::U32 index = 0; index < 8; ++index)
    {
        bytes[index] = static_cast<Types::U8>(value.lo >> (index * 8));
        bytes[index + 8] = static_cast<Types::U8>(value.hi >> (index * 8));
    }
}

static CpuState::Vector BytesToVector(const Types::U8* bytes)
{
    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 index = 0; index < 8; ++index)
    {
        result.lo |= Types::U64(bytes[index]) << (index * 8);
        result.hi |= Types::U64(bytes[index + 8]) << (index * 8);
    }

    return result;
}

static void ExecuteCryptoAes(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    Types::U8 state[16];
    Types::U8 next[16];

    if (instruction.op == Decoder::Op::Aesmc || instruction.op == Decoder::Op::Aesimc)
    {
        VectorToBytes(core.v[instruction.rn], state);
        AesMixColumns(state, next, instruction.op == Decoder::Op::Aesimc);
        core.v[instruction.rd] = BytesToVector(next);
        return;
    }

    CpuState::Vector mixed = core.v[instruction.rd];
    const CpuState::Vector key = core.v[instruction.rn];

    mixed.lo ^= key.lo;
    mixed.hi ^= key.hi;

    VectorToBytes(mixed, state);

    const bool decrypt = instruction.op == Decoder::Op::Aesd;
    const Types::U8* order = decrypt ? AES_INVERSE_SHIFT_ROWS : AES_SHIFT_ROWS;
    const Types::U8* box = decrypt ? AES_INVERSE_SBOX : AES_SBOX;

    for (Types::U32 index = 0; index < 16; ++index)
    {
        next[index] = box[state[order[index]]];
    }

    core.v[instruction.rd] = BytesToVector(next);
}

static Types::U32 RotateRightWord(Types::U32 value, Types::U32 amount)
{
    return (value >> amount) | (value << (32u - amount));
}

static void ExecuteCryptoSha256(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    Types::U32 d[4];
    Types::U32 n[4];
    Types::U32 m[4];

    for (Types::U32 index = 0; index < 4; ++index)
    {
        d[index] = static_cast<Types::U32>(VectorLane(core.v[instruction.rd], 4, index));
        n[index] = static_cast<Types::U32>(VectorLane(core.v[instruction.rn], 4, index));
        m[index] = static_cast<Types::U32>(VectorLane(core.v[instruction.rm], 4, index));
    }

    if (instruction.op == Decoder::Op::Sha256su0)
    {
        Types::U32 words[8];

        for (Types::U32 index = 0; index < 4; ++index)
        {
            words[index] = d[index];
            words[index + 4] = n[index];
        }

        for (Types::U32 index = 0; index < 4; ++index)
        {
            const Types::U32 value = words[index + 1];
            d[index] = words[index] + (RotateRightWord(value, 7) ^ RotateRightWord(value, 18) ^ (value >> 3));
        }
    }
    else if (instruction.op == Decoder::Op::Sha256su1)
    {
        Types::U32 partial[4];

        for (Types::U32 index = 0; index < 4; ++index)
        {
            partial[index] = d[index] + ((index < 3) ? n[index + 1] : m[0]);
        }

        d[0] = partial[0] + (RotateRightWord(m[2], 17) ^ RotateRightWord(m[2], 19) ^ (m[2] >> 10));
        d[1] = partial[1] + (RotateRightWord(m[3], 17) ^ RotateRightWord(m[3], 19) ^ (m[3] >> 10));
        d[2] = partial[2] + (RotateRightWord(d[0], 17) ^ RotateRightWord(d[0], 19) ^ (d[0] >> 10));
        d[3] = partial[3] + (RotateRightWord(d[1], 17) ^ RotateRightWord(d[1], 19) ^ (d[1] >> 10));
    }
    else
    {
        Types::U32 x[4];
        Types::U32 y[4];

        const bool second = instruction.op == Decoder::Op::Sha256h2;

        for (Types::U32 index = 0; index < 4; ++index)
        {
            x[index] = second ? n[index] : d[index];
            y[index] = second ? d[index] : n[index];
        }

        for (Types::U32 index = 0; index < 4; ++index)
        {
            const Types::U32 choose = (y[0] & y[1]) ^ (~y[0] & y[2]);
            const Types::U32 majority = (x[0] & x[1]) ^ (x[0] & x[2]) ^ (x[1] & x[2]);
            const Types::U32 sigma1 = RotateRightWord(y[0], 6) ^ RotateRightWord(y[0], 11) ^ RotateRightWord(y[0], 25);
            const Types::U32 sigma0 = RotateRightWord(x[0], 2) ^ RotateRightWord(x[0], 13) ^ RotateRightWord(x[0], 22);
            const Types::U32 total = y[3] + sigma1 + choose + m[index];
            const Types::U32 carry = x[3] + total;

            y[3] = y[2];
            y[2] = y[1];
            y[1] = y[0];
            y[0] = carry;

            x[3] = x[2];
            x[2] = x[1];
            x[1] = x[0];
            x[0] = total + sigma0 + majority;
        }

        for (Types::U32 index = 0; index < 4; ++index)
        {
            d[index] = second ? y[index] : x[index];
        }
    }

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    for (Types::U32 index = 0; index < 4; ++index)
    {
        SetVectorLane(result, 4, index, d[index]);
    }

    core.v[instruction.rd] = result;
}

static void ExecuteSimdFloatingConvert(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 lanes = 16u / elementSize;
    const CpuState::Vector source = core.v[instruction.rn];

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    if (instruction.op == Decoder::Op::FcvtxnScalar)
    {
        result.lo = FloatingNarrowToOdd(source.lo);
        core.v[instruction.rd] = result;
        return;
    }

    if (instruction.op == Decoder::Op::FcvtnVec || instruction.op == Decoder::Op::FcvtxnVec)
    {
        const Types::U32 narrow = elementSize / 2u;

        if (instruction.is64Bit) result = core.v[instruction.rd];

        for (Types::U32 lane = 0; lane < lanes; ++lane)
        {
            const Types::U64 raw = VectorLane(source, elementSize, lane);
            const Types::U64 value = (instruction.op == Decoder::Op::FcvtxnVec) ? FloatingNarrowToOdd(raw)
                                                                                : FloatingConvertLane(raw, elementSize, narrow);

            SetVectorLane(result, narrow, (instruction.is64Bit ? lanes : 0u) + lane, value);
        }

        if (!instruction.is64Bit) result.hi = 0;

        core.v[instruction.rd] = result;
        return;
    }

    const Types::U32 narrow = elementSize / 2u;
    const Types::U32 base = instruction.is64Bit ? lanes : 0u;

    for (Types::U32 lane = 0; lane < lanes; ++lane)
    {
        SetVectorLane(result, elementSize, lane, FloatingConvertLane(VectorLane(source, narrow, base + lane), narrow, elementSize));
    }

    core.v[instruction.rd] = result;
}

static void ExecuteCryptoSha1(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    Types::U32 d[4];
    Types::U32 n[4];
    Types::U32 m[4];

    for (Types::U32 index = 0; index < 4; ++index)
    {
        d[index] = static_cast<Types::U32>(VectorLane(core.v[instruction.rd], 4, index));
        n[index] = static_cast<Types::U32>(VectorLane(core.v[instruction.rn], 4, index));
        m[index] = static_cast<Types::U32>(VectorLane(core.v[instruction.rm], 4, index));
    }

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    if (instruction.op == Decoder::Op::Sha1h)
    {
        result.lo = RotateRightWord(n[0], 2);
        core.v[instruction.rd] = result;
        return;
    }

    if (instruction.op == Decoder::Op::Sha1su0)
    {
        const Types::U32 mixed[4] = { d[2], d[3], n[0], n[1] };

        for (Types::U32 index = 0; index < 4; ++index)
        {
            SetVectorLane(result, 4, index, mixed[index] ^ d[index] ^ m[index]);
        }

        core.v[instruction.rd] = result;
        return;
    }

    if (instruction.op == Decoder::Op::Sha1su1)
    {
        Types::U32 shifted[4] = { n[1], n[2], n[3], 0 };
        Types::U32 value[4];

        for (Types::U32 index = 0; index < 4; ++index)
        {
            value[index] = d[index] ^ shifted[index];
        }

        Types::U32 rotated[4];

        for (Types::U32 index = 0; index < 4; ++index)
        {
            rotated[index] = RotateRightWord(value[index], 31);
        }

        rotated[3] ^= RotateRightWord(value[0], 30);

        for (Types::U32 index = 0; index < 4; ++index)
        {
            SetVectorLane(result, 4, index, rotated[index]);
        }

        core.v[instruction.rd] = result;
        return;
    }

    Types::U32 x[4] = { d[0], d[1], d[2], d[3] };
    Types::U32 y = n[0];

    for (Types::U32 index = 0; index < 4; ++index)
    {
        Types::U32 t = 0;

        if (instruction.op == Decoder::Op::Sha1c) t = (x[1] & x[2]) ^ (~x[1] & x[3]);
        if (instruction.op == Decoder::Op::Sha1p) t = x[1] ^ x[2] ^ x[3];
        if (instruction.op == Decoder::Op::Sha1m) t = (x[1] & x[2]) ^ (x[1] & x[3]) ^ (x[2] & x[3]);

        const Types::U32 next = y + RotateRightWord(x[0], 27) + t + m[index];

        x[1] = RotateRightWord(x[1], 2);

        y = x[3];
        x[3] = x[2];
        x[2] = x[1];
        x[1] = x[0];
        x[0] = next;
    }

    for (Types::U32 index = 0; index < 4; ++index)
    {
        SetVectorLane(result, 4, index, x[index]);
    }

    core.v[instruction.rd] = result;
}


static Types::U64 RotateRightWide(Types::U64 value, Types::U32 amount)
{
    if (amount == 0) return value;

    return (value >> amount) | (value << (64u - amount));
}

static Types::U64 Sha512Sigma0(Types::U64 value)
{
    return RotateRightWide(value, 28) ^ RotateRightWide(value, 34) ^ RotateRightWide(value, 39);
}

static Types::U64 Sha512Sigma1(Types::U64 value)
{
    return RotateRightWide(value, 14) ^ RotateRightWide(value, 18) ^ RotateRightWide(value, 41);
}

static Types::U64 Sha512Gamma0(Types::U64 value)
{
    return RotateRightWide(value, 1) ^ RotateRightWide(value, 8) ^ (value >> 7);
}

static Types::U64 Sha512Gamma1(Types::U64 value)
{
    return RotateRightWide(value, 19) ^ RotateRightWide(value, 61) ^ (value >> 6);
}

static Types::U64 Sha512Choose(Types::U64 x, Types::U64 y, Types::U64 z)
{
    return (x & (y ^ z)) ^ z;
}

static Types::U64 Sha512Majority(Types::U64 x, Types::U64 y, Types::U64 z)
{
    return (x & y) | ((x | y) & z);
}

static void ExecuteCryptoSha512(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const CpuState::Vector n = core.v[instruction.rn];
    const CpuState::Vector m = core.v[instruction.rm];

    CpuState::Vector d = core.v[instruction.rd];

    if (instruction.op == Decoder::Op::Sha512h)
    {
        d.hi += Sha512Sigma1(m.hi) + Sha512Choose(m.hi, n.lo, n.hi);
        d.lo += Sha512Sigma1(d.hi + m.lo) + Sha512Choose(d.hi + m.lo, m.hi, n.lo);

        core.v[instruction.rd] = d;
        return;
    }

    if (instruction.op == Decoder::Op::Sha512h2)
    {
        d.hi += Sha512Sigma0(m.lo) + Sha512Majority(n.lo, m.hi, m.lo);
        d.lo += Sha512Sigma0(d.hi) + Sha512Majority(d.hi, m.lo, m.hi);

        core.v[instruction.rd] = d;
        return;
    }

    if (instruction.op == Decoder::Op::Sha512su0)
    {
        const Types::U64 upper = d.hi;

        d.lo += Sha512Gamma0(upper);
        d.hi += Sha512Gamma0(n.lo);

        core.v[instruction.rd] = d;
        return;
    }

    d.lo += Sha512Gamma1(n.lo) + m.lo;
    d.hi += Sha512Gamma1(n.hi) + m.hi;

    core.v[instruction.rd] = d;
}

static void ExecuteCryptoSha3(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const CpuState::Vector n = core.v[instruction.rn];
    const CpuState::Vector m = core.v[instruction.rm];

    CpuState::Vector result;

    if (instruction.op == Decoder::Op::Eor3 || instruction.op == Decoder::Op::Bcax)
    {
        const CpuState::Vector a = core.v[instruction.ra];

        if (instruction.op == Decoder::Op::Eor3)
        {
            result.lo = n.lo ^ m.lo ^ a.lo;
            result.hi = n.hi ^ m.hi ^ a.hi;
        }
        else
        {
            result.lo = n.lo ^ (m.lo & ~a.lo);
            result.hi = n.hi ^ (m.hi & ~a.hi);
        }

        core.v[instruction.rd] = result;
        return;
    }

    if (instruction.op == Decoder::Op::Rax1)
    {
        result.lo = n.lo ^ RotateRightWide(m.lo, 63);
        result.hi = n.hi ^ RotateRightWide(m.hi, 63);

        core.v[instruction.rd] = result;
        return;
    }

    const Types::U32 amount = static_cast<Types::U32>(instruction.immediate) & 63u;

    result.lo = RotateRightWide(n.lo ^ m.lo, amount);
    result.hi = RotateRightWide(n.hi ^ m.hi, amount);

    core.v[instruction.rd] = result;
}

static void SetFloatingCompareFlags(CpuState::Core& core, double left, double right)
{
    if (left != left || right != right)
    {
        core.flags.n = 0;
        core.flags.z = 0;
        core.flags.c = 1;
        core.flags.v = 1;
        return;
    }

    core.flags.n = (left < right) ? 1 : 0;
    core.flags.z = (left == right) ? 1 : 0;
    core.flags.c = (left >= right) ? 1 : 0;
    core.flags.v = 0;
}


static Types::U32 FloatingRoundingMode(Decoder::Op op)
{
    switch (op)
    {
        case Decoder::Op::FcvtnsScalar:
        case Decoder::Op::FcvtnuScalar:
        case Decoder::Op::FrintNScalar: return 0;
        case Decoder::Op::FcvtpsScalar:
        case Decoder::Op::FcvtpuScalar:
        case Decoder::Op::FrintPScalar: return 1;
        case Decoder::Op::FcvtmsScalar:
        case Decoder::Op::FcvtmuScalar:
        case Decoder::Op::FrintMScalar: return 2;
        case Decoder::Op::FcvtzsScalar:
        case Decoder::Op::FcvtzuScalar:
        case Decoder::Op::FrintZScalar: return 3;
        default: break;
    }

    return 4;
}

static Types::Status ExecuteFloatingScalar(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U32 elementSize = instruction.elementSize;

    if (elementSize != 2 && elementSize != 4 && elementSize != 8) return Types::Status::Unsupported;

    const Types::U64 rawN = VectorLane(core.v[instruction.rn], elementSize, 0);
    const Types::U64 rawM = VectorLane(core.v[instruction.rm], elementSize, 0);
    const double a = ReadFloatingLane(rawN, elementSize);
    const double b = ReadFloatingLane(rawM, elementSize);

    CpuState::Vector result;
    result.lo = 0;
    result.hi = 0;

    switch (instruction.op)
    {
        case Decoder::Op::FcmpScalar:
        case Decoder::Op::FcmpeScalar:
        {
            SetFloatingCompareFlags(core, a, (instruction.index != 0) ? 0.0 : b);
            return Types::Status::Ok;
        }
        case Decoder::Op::FjcvtzsScalar:
        {
            const double truncated = __builtin_trunc(a);
            const double modulus = 4294967296.0;

            bool exact = a == a && __builtin_isinf(a) == 0;

            if (exact && truncated != a) exact = false;
            if (exact && (truncated > 2147483647.0 || truncated < -2147483648.0)) exact = false;
            if (exact && a == 0.0 && __builtin_signbit(a) != 0) exact = false;

            Types::U32 converted = 0;

            if (a == a && __builtin_isinf(a) == 0)
            {
                double wrapped = __builtin_fmod(truncated, modulus);

                if (wrapped < 0.0) wrapped += modulus;

                converted = static_cast<Types::U32>(wrapped);
            }

            CpuState::WriteGpr(core, instruction.rd, converted);
            core.flags.n = 0;
            core.flags.z = exact ? 1 : 0;
            core.flags.c = 0;
            core.flags.v = 0;
            return Types::Status::Ok;
        }
        case Decoder::Op::FccmpScalar:
        case Decoder::Op::FccmpeScalar:
        {
            if (CpuState::TestCondition(core, instruction.condition))
            {
                SetFloatingCompareFlags(core, a, b);
                return Types::Status::Ok;
            }

            // O imediato tem 4 bits; o UnpackNzcv lê o formato do PSTATE, com N no bit 31.
            CpuState::UnpackNzcv(core, static_cast<Types::U32>(instruction.nzcv) << 28);
            return Types::Status::Ok;
        }
        case Decoder::Op::FcselScalar:
        {
            const bool taken = CpuState::TestCondition(core, instruction.condition);

            result.lo = taken ? rawN : rawM;
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        case Decoder::Op::FmovToGeneral:
        {
            const Types::U64 value = (instruction.index != 0) ? core.v[instruction.rn].hi : rawN;

            CpuState::WriteGpr(core, instruction.rd, instruction.is64Bit ? value : Truncate(value, 32));
            return Types::Status::Ok;
        }
        case Decoder::Op::FmovFromGeneral:
        {
            const Types::U64 value = CpuState::ReadGpr(core, instruction.rn);

            if (instruction.index != 0)
            {
                result = core.v[instruction.rd];
                result.hi = value;
            }
            else
            {
                result.lo = Truncate(value, elementSize * 8u);
            }

            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        case Decoder::Op::ScvtfScalar:
        case Decoder::Op::UcvtfScalar:
        {
            const Types::U64 source = CpuState::ReadGpr(core, instruction.rn);
            const bool isSigned = instruction.op == Decoder::Op::ScvtfScalar;
            const Types::U64 narrowed = instruction.is64Bit ? source : (isSigned ? SignExtendBits(source, 32) : Truncate(source, 32));

            result.lo = IntegerToFloatingLane(narrowed, isSigned, static_cast<Types::U32>(instruction.immediate), elementSize);
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        case Decoder::Op::FcvtzsScalar:
        case Decoder::Op::FcvtzuScalar:
        case Decoder::Op::FcvtasScalar:
        case Decoder::Op::FcvtauScalar:
        case Decoder::Op::FcvtmsScalar:
        case Decoder::Op::FcvtmuScalar:
        case Decoder::Op::FcvtnsScalar:
        case Decoder::Op::FcvtnuScalar:
        case Decoder::Op::FcvtpsScalar:
        case Decoder::Op::FcvtpuScalar:
        {
            const double scaled = __builtin_ldexp(a, static_cast<int>(instruction.immediate));
            const Types::U64 value = ConvertFloatingToInteger(scaled, instruction.isSigned, instruction.is64Bit,
                                                              FloatingRoundingMode(instruction.op));

            CpuState::WriteGpr(core, instruction.rd, instruction.is64Bit ? value : Truncate(value, 32));
            return Types::Status::Ok;
        }
        case Decoder::Op::FcvtScalar:
        {
            result.lo = FloatingConvertLane(rawN, elementSize, instruction.index);
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        case Decoder::Op::FmovScalarReg:
        case Decoder::Op::FabsScalar:
        case Decoder::Op::FnegScalar:
        {
            const Types::U64 signBit = Types::U64(1) << (elementSize * 8u - 1u);
            Types::U64 moved = rawN;

            if (instruction.op == Decoder::Op::FabsScalar) moved &= ~signBit;
            if (instruction.op == Decoder::Op::FnegScalar) moved ^= signBit;

            result.lo = moved;
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        case Decoder::Op::FmovScalarImm:
        {
            result.lo = Truncate(static_cast<Types::U64>(instruction.immediate), elementSize * 8u);
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        case Decoder::Op::FmaxScalar:
        case Decoder::Op::FminScalar:
        case Decoder::Op::FmaxnmScalar:
        case Decoder::Op::FminnmScalar:
        {
            const bool minimum = instruction.op == Decoder::Op::FminScalar || instruction.op == Decoder::Op::FminnmScalar;
            const bool numberForm = instruction.op == Decoder::Op::FmaxnmScalar || instruction.op == Decoder::Op::FminnmScalar;

            result.lo = FloatingMinMaxLane(rawN, rawM, elementSize, minimum, numberForm);
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }
        default: break;
    }

    switch (instruction.op)
    {
        case Decoder::Op::FsqrtScalar: result.lo = FloatingSquareRootLane(rawN, elementSize); break;
        case Decoder::Op::FaddScalar: result.lo = FloatingAddLane(rawN, rawM, elementSize); break;
        case Decoder::Op::FsubScalar: result.lo = FloatingSubtractLane(rawN, rawM, elementSize); break;
        case Decoder::Op::FmulScalar: result.lo = FloatingMultiplyLane(rawN, rawM, elementSize, false); break;
        case Decoder::Op::FdivScalar: result.lo = FloatingDivideLane(rawN, rawM, elementSize); break;
        case Decoder::Op::FnmulScalar:
            result.lo = FloatingNegateLane(FloatingMultiplyLane(rawN, rawM, elementSize, false), elementSize);
            break;
        case Decoder::Op::FrintNScalar:
        case Decoder::Op::FrintPScalar:
        case Decoder::Op::FrintMScalar:
        case Decoder::Op::FrintZScalar:
        case Decoder::Op::FrintAScalar:
        case Decoder::Op::FrintXScalar:
        case Decoder::Op::FrintIScalar:
        {
            const bool current = instruction.op == Decoder::Op::FrintXScalar || instruction.op == Decoder::Op::FrintIScalar;

            result.lo = FloatingRoundLane(rawN, current ? 0u : FloatingRoundingMode(instruction.op), elementSize);
            break;
        }
        case Decoder::Op::Frint32ZScalar:
        case Decoder::Op::Frint32XScalar:
        case Decoder::Op::Frint64ZScalar:
        case Decoder::Op::Frint64XScalar:
        {
            bool towardZero = false;
            Types::U32 integerBits = 32;

            IsRoundToIntegralFitOp(instruction.op, towardZero, integerBits);
            result.lo = WriteFloatingLane(RoundToIntegralWithinRange(a, towardZero, integerBits), elementSize);
            break;
        }
        case Decoder::Op::FmaddScalar:
        case Decoder::Op::FmsubScalar:
        case Decoder::Op::FnmaddScalar:
        case Decoder::Op::FnmsubScalar:
        {
            const bool negateProduct = instruction.op == Decoder::Op::FmsubScalar || instruction.op == Decoder::Op::FnmaddScalar;
            const bool negateAddend = instruction.op == Decoder::Op::FnmaddScalar || instruction.op == Decoder::Op::FnmsubScalar;
            const Types::U64 addend = VectorLane(core.v[instruction.ra], elementSize, 0);

            result.lo = FloatingFusedLane(negateAddend ? FloatingNegateLane(addend, elementSize) : addend,
                                          negateProduct ? FloatingNegateLane(rawN, elementSize) : rawN, rawM, elementSize);
            break;
        }
        default: return Types::Status::Unsupported;
    }

    core.v[instruction.rd] = result;

    return Types::Status::Ok;
}

static Types::Status ExecuteSimdFpDataProcessing(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    switch (instruction.op)
    {
        case Decoder::Op::MoviVec:
        case Decoder::Op::MvniVec:
        case Decoder::Op::OrrVecImm:
        case Decoder::Op::BicVecImm:
        case Decoder::Op::FmovVecImm: ExecuteSimdModifiedImmediate(core, instruction); return Types::Status::Ok;

        case Decoder::Op::DupElement:
        case Decoder::Op::DupGeneral:
        case Decoder::Op::InsGeneral:
        case Decoder::Op::InsElement:
        case Decoder::Op::Umov:
        case Decoder::Op::Smov: ExecuteSimdCopy(core, instruction); return Types::Status::Ok;

        case Decoder::Op::AndVec:
        case Decoder::Op::BicVec:
        case Decoder::Op::OrrVec:
        case Decoder::Op::OrnVec:
        case Decoder::Op::EorVec:
        case Decoder::Op::BslVec:
        case Decoder::Op::BitVec:
        case Decoder::Op::BifVec: ExecuteSimdLogical(core, instruction); return Types::Status::Ok;

        case Decoder::Op::AddVec:
        case Decoder::Op::SubVec:
        case Decoder::Op::MulVec:
        case Decoder::Op::MlaVec:
        case Decoder::Op::MlsVec:
        case Decoder::Op::PmulVec:
        case Decoder::Op::SmaxVec:
        case Decoder::Op::SminVec:
        case Decoder::Op::UmaxVec:
        case Decoder::Op::UminVec:
        case Decoder::Op::SmaxpVec:
        case Decoder::Op::SminpVec:
        case Decoder::Op::UmaxpVec:
        case Decoder::Op::UminpVec:
        case Decoder::Op::SabdVec:
        case Decoder::Op::UabdVec:
        case Decoder::Op::SabaVec:
        case Decoder::Op::UabaVec:
        case Decoder::Op::CmeqVec:
        case Decoder::Op::CmgtVec:
        case Decoder::Op::CmgeVec:
        case Decoder::Op::CmhiVec:
        case Decoder::Op::CmhsVec:
        case Decoder::Op::CmtstVec:
        case Decoder::Op::AddpVec:
        case Decoder::Op::SshlVec:
        case Decoder::Op::UshlVec:
        case Decoder::Op::SqaddVec:
        case Decoder::Op::UqaddVec:
        case Decoder::Op::SqsubVec:
        case Decoder::Op::UqsubVec:
        case Decoder::Op::AddScalar:
        case Decoder::Op::SubScalar:
        case Decoder::Op::CmeqScalar:
        case Decoder::Op::CmgtScalar:
        case Decoder::Op::CmgeScalar:
        case Decoder::Op::CmhiScalar:
        case Decoder::Op::CmhsScalar:
        case Decoder::Op::CmtstScalar: ExecuteSimdIntegerThreeSame(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FaddVec:
        case Decoder::Op::FsubVec:
        case Decoder::Op::FmulVec:
        case Decoder::Op::FdivVec:
        case Decoder::Op::FmaxVec:
        case Decoder::Op::FminVec:
        case Decoder::Op::FabdVec:
        case Decoder::Op::FcmeqVec:
        case Decoder::Op::FcmgeVec:
        case Decoder::Op::FcmgtVec:
        case Decoder::Op::FmlaVec:
        case Decoder::Op::FmlsVec: ExecuteSimdFloatingThreeSame(core, instruction); return Types::Status::Ok;

        case Decoder::Op::NotVec:
        case Decoder::Op::RbitVec:
        case Decoder::Op::NegVec:
        case Decoder::Op::AbsVec:
        case Decoder::Op::CntVec:
        case Decoder::Op::ClzVec:
        case Decoder::Op::ClsVec:
        case Decoder::Op::Rev16Vec:
        case Decoder::Op::Rev32Vec:
        case Decoder::Op::Rev64Vec:
        case Decoder::Op::CmeqZeroVec:
        case Decoder::Op::CmgtZeroVec:
        case Decoder::Op::CmgeZeroVec:
        case Decoder::Op::CmleZeroVec:
        case Decoder::Op::CmltZeroVec:
        case Decoder::Op::XtnVec:
        case Decoder::Op::FnegVec:
        case Decoder::Op::FabsVec:
        case Decoder::Op::FsqrtVec:
        case Decoder::Op::ScvtfVec:
        case Decoder::Op::UcvtfVec:
        case Decoder::Op::FcvtzsVec:
        case Decoder::Op::FcvtzuVec:
        case Decoder::Op::NegScalar:
        case Decoder::Op::AbsScalar: ExecuteSimdTwoRegister(core, instruction); return Types::Status::Ok;

        case Decoder::Op::AddvVec:
        case Decoder::Op::SmaxvVec:
        case Decoder::Op::SminvVec:
        case Decoder::Op::UmaxvVec:
        case Decoder::Op::UminvVec:
        case Decoder::Op::SaddlvVec:
        case Decoder::Op::UaddlvVec:
        case Decoder::Op::FmaxvVec:
        case Decoder::Op::FminvVec:
        case Decoder::Op::FmaxnmvVec:
        case Decoder::Op::FminnmvVec: ExecuteSimdAcross(core, instruction); return Types::Status::Ok;

        case Decoder::Op::ShlVec:
        case Decoder::Op::SshrVec:
        case Decoder::Op::UshrVec:
        case Decoder::Op::SsraVec:
        case Decoder::Op::UsraVec:
        case Decoder::Op::SriVec:
        case Decoder::Op::SliVec:
        case Decoder::Op::ShrnVec:
        case Decoder::Op::SshllVec:
        case Decoder::Op::UshllVec:
        case Decoder::Op::ShlScalar:
        case Decoder::Op::SshrScalar:
        case Decoder::Op::UshrScalar:
        case Decoder::Op::ScvtfFixedVec:
        case Decoder::Op::UcvtfFixedVec:
        case Decoder::Op::FcvtzsFixedVec:
        case Decoder::Op::FcvtzuFixedVec: ExecuteSimdShiftImmediate(core, instruction); return Types::Status::Ok;

        case Decoder::Op::Zip1Vec:
        case Decoder::Op::Zip2Vec:
        case Decoder::Op::Uzp1Vec:
        case Decoder::Op::Uzp2Vec:
        case Decoder::Op::Trn1Vec:
        case Decoder::Op::Trn2Vec: ExecuteSimdPermute(core, instruction); return Types::Status::Ok;

        case Decoder::Op::ExtVec: ExecuteSimdExtract(core, instruction); return Types::Status::Ok;

        case Decoder::Op::TblVec:
        case Decoder::Op::TbxVec: ExecuteSimdTableLookup(core, instruction); return Types::Status::Ok;

        case Decoder::Op::SmullVec:
        case Decoder::Op::UmullVec:
        case Decoder::Op::SmlalVec:
        case Decoder::Op::UmlalVec:
        case Decoder::Op::SmlslVec:
        case Decoder::Op::UmlslVec:
        case Decoder::Op::SaddlVec:
        case Decoder::Op::UaddlVec:
        case Decoder::Op::SsublVec:
        case Decoder::Op::UsublVec:
        case Decoder::Op::PmullVec: ExecuteSimdWidening(core, instruction); return Types::Status::Ok;

        case Decoder::Op::AddpScalar:
        {
            CpuState::Vector result;
            result.lo = VectorLane(core.v[instruction.rn], 8, 0) + VectorLane(core.v[instruction.rn], 8, 1);
            result.hi = 0;
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }

        case Decoder::Op::Aese:
        case Decoder::Op::Aesd:
        case Decoder::Op::Aesmc:
        case Decoder::Op::Aesimc: ExecuteCryptoAes(core, instruction); return Types::Status::Ok;

        case Decoder::Op::Sha256h:
        case Decoder::Op::Sha256h2:
        case Decoder::Op::Sha256su0:
        case Decoder::Op::Sha256su1: ExecuteCryptoSha256(core, instruction); return Types::Status::Ok;

        case Decoder::Op::Sha512h:
        case Decoder::Op::Sha512h2:
        case Decoder::Op::Sha512su0:
        case Decoder::Op::Sha512su1: ExecuteCryptoSha512(core, instruction); return Types::Status::Ok;

        case Decoder::Op::Eor3:
        case Decoder::Op::Bcax:
        case Decoder::Op::Rax1:
        case Decoder::Op::Xar: ExecuteCryptoSha3(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FcaddVec: ExecuteSimdComplexAdd(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FcmlaVec:
        case Decoder::Op::FcmlaElem: ExecuteSimdComplexMultiplyAdd(core, instruction); return Types::Status::Ok;

        case Decoder::Op::ShaddVec:
        case Decoder::Op::UhaddVec:
        case Decoder::Op::SrhaddVec:
        case Decoder::Op::UrhaddVec:
        case Decoder::Op::ShsubVec:
        case Decoder::Op::UhsubVec:
        case Decoder::Op::SqshlVec:
        case Decoder::Op::UqshlVec:
        case Decoder::Op::SrshlVec:
        case Decoder::Op::UrshlVec:
        case Decoder::Op::SqrshlVec:
        case Decoder::Op::UqrshlVec:
        case Decoder::Op::SqdmulhVec:
        case Decoder::Op::SqrdmulhVec:
        case Decoder::Op::SqrdmlahVec:
        case Decoder::Op::SqrdmlshVec:
            ExecuteSimdIntegerThreeSame(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FaddpVec:
        case Decoder::Op::FmaxpVec:
        case Decoder::Op::FminpVec:
        case Decoder::Op::FmaxnmVec:
        case Decoder::Op::FminnmVec:
        case Decoder::Op::FmulxVec:
        case Decoder::Op::FacgeVec:
        case Decoder::Op::FacgtVec:
        case Decoder::Op::FrecpsVec:
        case Decoder::Op::FrsqrtsVec:
        case Decoder::Op::FmaxnmpVec:
        case Decoder::Op::FminnmpVec:
            ExecuteSimdFloatingThreeSame(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FmlalVec:
        case Decoder::Op::FmlslVec:
        case Decoder::Op::FmlalElem:
        case Decoder::Op::FmlslElem:
            ExecuteSimdFusedWidening(core, instruction); return Types::Status::Ok;

        case Decoder::Op::SqabsVec:
        case Decoder::Op::SqnegVec:
        case Decoder::Op::FcmgtZeroVec:
        case Decoder::Op::FcmgeZeroVec:
        case Decoder::Op::FcmeqZeroVec:
        case Decoder::Op::FcmleZeroVec:
        case Decoder::Op::FcmltZeroVec:
        case Decoder::Op::FrintNVec:
        case Decoder::Op::FrintPVec:
        case Decoder::Op::FrintMVec:
        case Decoder::Op::FrintZVec:
        case Decoder::Op::FrintAVec:
        case Decoder::Op::FrintXVec:
        case Decoder::Op::FrintIVec:
        case Decoder::Op::Frint32ZVec:
        case Decoder::Op::Frint32XVec:
        case Decoder::Op::Frint64ZVec:
        case Decoder::Op::Frint64XVec:
        case Decoder::Op::FcvtnsVec:
        case Decoder::Op::FcvtnuVec:
        case Decoder::Op::FcvtmsVec:
        case Decoder::Op::FcvtmuVec:
        case Decoder::Op::FcvtpsVec:
        case Decoder::Op::FcvtpuVec:
        case Decoder::Op::FcvtasVec:
        case Decoder::Op::FcvtauVec:
        case Decoder::Op::FrecpeVec:
        case Decoder::Op::FrsqrteVec:
        case Decoder::Op::FrecpxVec:
        case Decoder::Op::UrecpeVec:
        case Decoder::Op::UrsqrteVec:
        case Decoder::Op::SuqaddVec:
        case Decoder::Op::UsqaddVec:
            ExecuteSimdTwoRegister(core, instruction); return Types::Status::Ok;

        case Decoder::Op::SrshrVec:
        case Decoder::Op::UrshrVec:
        case Decoder::Op::SrsraVec:
        case Decoder::Op::UrsraVec:
        case Decoder::Op::SqshlImmVec:
        case Decoder::Op::UqshlImmVec:
        case Decoder::Op::SqshluImmVec:
        case Decoder::Op::RshrnVec:
        case Decoder::Op::SqshrnVec:
        case Decoder::Op::UqshrnVec:
        case Decoder::Op::SqrshrnVec:
        case Decoder::Op::UqrshrnVec:
        case Decoder::Op::SqshrunVec:
        case Decoder::Op::SqrshrunVec:
            ExecuteSimdShiftImmediate(core, instruction); return Types::Status::Ok;

        case Decoder::Op::SaddwVec:
        case Decoder::Op::UaddwVec:
        case Decoder::Op::SsubwVec:
        case Decoder::Op::UsubwVec:
        case Decoder::Op::AddhnVec:
        case Decoder::Op::SubhnVec:
        case Decoder::Op::RaddhnVec:
        case Decoder::Op::RsubhnVec:
        case Decoder::Op::SabdlVec:
        case Decoder::Op::UabdlVec:
        case Decoder::Op::SabalVec:
        case Decoder::Op::UabalVec:
        case Decoder::Op::SqdmullVec:
        case Decoder::Op::SqdmlalVec:
        case Decoder::Op::SqdmlslVec:
        case Decoder::Op::SaddlpVec:
        case Decoder::Op::UaddlpVec:
        case Decoder::Op::SadalpVec:
        case Decoder::Op::UadalpVec:
        case Decoder::Op::SqxtnVec:
        case Decoder::Op::UqxtnVec:
        case Decoder::Op::SqxtunVec:
        case Decoder::Op::ShllVec:
            ExecuteSimdWideningExtra(core, instruction); return Types::Status::Ok;

        case Decoder::Op::SdotVec:
        case Decoder::Op::UdotVec:
        case Decoder::Op::UsdotVec:
        case Decoder::Op::SdotElem:
        case Decoder::Op::UdotElem:
            ExecuteSimdDotProduct(core, instruction); return Types::Status::Ok;

        case Decoder::Op::SmmlaVec:
        case Decoder::Op::UmmlaVec:
        case Decoder::Op::UsmmlaVec:
            ExecuteSimdMatrixMultiply(core, instruction); return Types::Status::Ok;

        case Decoder::Op::MulElem:
        case Decoder::Op::MlaElem:
        case Decoder::Op::MlsElem:
        case Decoder::Op::SmullElem:
        case Decoder::Op::UmullElem:
        case Decoder::Op::SmlalElem:
        case Decoder::Op::UmlalElem:
        case Decoder::Op::SmlslElem:
        case Decoder::Op::UmlslElem:
        case Decoder::Op::FmulElem:
        case Decoder::Op::FmlaElem:
        case Decoder::Op::FmlsElem:
        case Decoder::Op::FmulxElem:
        case Decoder::Op::SqdmulhElem:
        case Decoder::Op::SqrdmulhElem:
        case Decoder::Op::SqdmullElem:
        case Decoder::Op::SqdmlalElem:
        case Decoder::Op::SqdmlslElem:
        case Decoder::Op::SqrdmlahElem:
        case Decoder::Op::SqrdmlshElem:
            ExecuteSimdIndexedElement(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FcvtnVec:
        case Decoder::Op::FcvtlVec:
        case Decoder::Op::FcvtxnVec:
        case Decoder::Op::FcvtxnScalar:
            ExecuteSimdFloatingConvert(core, instruction); return Types::Status::Ok;

        case Decoder::Op::Sha1c:
        case Decoder::Op::Sha1p:
        case Decoder::Op::Sha1m:
        case Decoder::Op::Sha1h:
        case Decoder::Op::Sha1su0:
        case Decoder::Op::Sha1su1:
            ExecuteCryptoSha1(core, instruction); return Types::Status::Ok;

        case Decoder::Op::FaddpScalar:
        case Decoder::Op::FmaxpScalar:
        case Decoder::Op::FminpScalar:
        case Decoder::Op::FmaxnmpScalar:
        case Decoder::Op::FminnmpScalar:
        {
            const Types::U32 elementSize = instruction.elementSize;
            const Types::U64 rawFirst = VectorLane(core.v[instruction.rn], elementSize, 0);
            const Types::U64 rawSecond = VectorLane(core.v[instruction.rn], elementSize, 1);

            CpuState::Vector result;
            result.hi = 0;

            if (instruction.op == Decoder::Op::FaddpScalar)
            {
                result.lo = FloatingAddLane(rawFirst, rawSecond, elementSize);
                core.v[instruction.rd] = result;
                return Types::Status::Ok;
            }

            const bool minimum = instruction.op == Decoder::Op::FminpScalar || instruction.op == Decoder::Op::FminnmpScalar;
            const bool numberForm = instruction.op == Decoder::Op::FmaxnmpScalar
                || instruction.op == Decoder::Op::FminnmpScalar;

            result.lo = FloatingMinMaxLane(rawFirst, rawSecond, elementSize, minimum, numberForm);
            core.v[instruction.rd] = result;
            return Types::Status::Ok;
        }


        default: break;
    }

    return ExecuteFloatingScalar(core, instruction);
}

static Types::Status ExecuteSimdStructures(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64& nextPc)
{
    const Types::U32 elementSize = instruction.elementSize;
    const Types::U32 structures = (instruction.index2 != 0) ? instruction.index2 : instruction.elementCount;
    const Types::U64 base = CpuState::ReadGprOrSp(core, instruction.rn);

    Types::U64 address = Mmu::StripTag(base);
    Types::Status status = Types::Status::Ok;

    const bool isStore = instruction.op == Decoder::Op::St1Multiple || instruction.op == Decoder::Op::St2Multiple
        || instruction.op == Decoder::Op::St3Multiple || instruction.op == Decoder::Op::St4Multiple
        || instruction.op == Decoder::Op::St1Single || instruction.op == Decoder::Op::St2Single
        || instruction.op == Decoder::Op::St3Single || instruction.op == Decoder::Op::St4Single;

    const bool isMultiple = instruction.op >= Decoder::Op::Ld1Multiple && instruction.op <= Decoder::Op::St4Multiple;
    const bool isReplicate = instruction.op >= Decoder::Op::Ld1Replicate;

    if (isMultiple)
    {
        const Types::U32 registers = instruction.elementCount;
        const Types::U32 repeats = registers / structures;
        const Types::U32 elements = (instruction.is64Bit ? 16u : 8u) / elementSize;

        CpuState::Vector staged[4];

        for (Types::U32 repeat = 0; repeat < repeats && Types::IsOk(status); ++repeat)
        {
            for (Types::U32 index = 0; index < structures; ++index)
            {
                staged[index] = core.v[(instruction.rd + (repeat * structures) + index) % 32u];
                if (!instruction.is64Bit && !isStore) staged[index].hi = 0;
            }

            for (Types::U32 element = 0; element < elements && Types::IsOk(status); ++element)
            {
                for (Types::U32 index = 0; index < structures && Types::IsOk(status); ++index)
                {
                    if (isStore)
                    {
                        status = StoreAndBreak(core, address, elementSize, VectorLane(staged[index], elementSize, element));
                    }
                    else
                    {
                        Types::U64 value = 0;
                        status = ReadMemory(core, address, elementSize, value);
                        SetVectorLane(staged[index], elementSize, element, value);
                    }

                    if (!Types::IsOk(status)) break;

                    address += elementSize;
                }
            }

            if (!Types::IsOk(status)) break;

            if (!isStore)
            {
                for (Types::U32 index = 0; index < structures; ++index)
                {
                    if (!instruction.is64Bit) staged[index].hi = 0;
                    core.v[(instruction.rd + (repeat * structures) + index) % 32u] = staged[index];
                }
            }
        }
    }
    else
    {
        for (Types::U32 index = 0; index < structures && Types::IsOk(status); ++index)
        {
            const Types::U32 target = (instruction.rd + index) % 32u;

            if (isStore)
            {
                status = StoreAndBreak(core, address, elementSize, VectorLane(core.v[target], elementSize, instruction.index));
            }
            else
            {
                Types::U64 value = 0;
                status = ReadMemory(core, address, elementSize, value);

                if (Types::IsOk(status))
                {
                    CpuState::Vector updated = core.v[target];

                    if (isReplicate)
                    {
                        updated.lo = 0;
                        updated.hi = 0;

                        const Types::U32 elements = (instruction.is64Bit ? 16u : 8u) / elementSize;

                        for (Types::U32 lane = 0; lane < elements; ++lane)
                        {
                            SetVectorLane(updated, elementSize, lane, value);
                        }
                    }
                    else
                    {
                        SetVectorLane(updated, elementSize, instruction.index, value);
                    }

                    core.v[target] = updated;
                }
            }

            if (!Types::IsOk(status)) break;

            address += elementSize;
        }
    }

    if (!Types::IsOk(status))
    {
        return TakeDataAbort(core, nextPc, address, elementSize, isStore ? Types::AccessType::Write : Types::AccessType::Read, status);
    }

    if (instruction.indexMode == Decoder::IndexMode::PostIndex)
    {
        const Types::U64 step = (instruction.rm == 31)
            ? static_cast<Types::U64>(instruction.immediate)
            : CpuState::ReadGpr(core, instruction.rm);

        CpuState::WriteGprOrSp(core, instruction.rn, base + step);
    }

    return Types::Status::Ok;
}

static Types::Status ExecuteSimdFpLoadStore(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64 pc,
                                            Types::U64& nextPc)
{
    const Types::U32 bytes = AccessBytes(instruction);

    const AddressOperand operand = ComputeAddress(core, instruction, pc);
    const Types::U64 address = Mmu::StripTag(operand.address);

    Types::U64 faultAddress = address;
    const Types::U32 chunkBytes = bytes > 8u ? 8u : bytes;

    switch (instruction.op)
    {
        case Decoder::Op::FpStr:
        {
            const Types::Status status = WriteVector(core, address, bytes, core.v[instruction.rd], faultAddress);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, faultAddress, chunkBytes, Types::AccessType::Write, status);

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::FpLdr:
        case Decoder::Op::FpLdrLiteral:
        {
            CpuState::Vector value;

            const Types::Status status = ReadVector(core, address, bytes, value, faultAddress);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, faultAddress, chunkBytes, Types::AccessType::Read, status);

            core.v[instruction.rd] = value;

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::FpStp:
        {
            Types::Status status = WriteVector(core, address, bytes, core.v[instruction.rd], faultAddress);

            if (Types::IsOk(status))
            {
                status = WriteVector(core, address + bytes, bytes, core.v[instruction.rt2], faultAddress);
            }

            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, faultAddress, chunkBytes, Types::AccessType::Write, status);

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::FpLdp:
        {
            CpuState::Vector first;
            CpuState::Vector second;

            Types::Status status = ReadVector(core, address, bytes, first, faultAddress);
            if (Types::IsOk(status)) status = ReadVector(core, address + bytes, bytes, second, faultAddress);

            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, faultAddress, chunkBytes, Types::AccessType::Read, status);

            core.v[instruction.rd] = first;
            core.v[instruction.rt2] = second;

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::Ld1Multiple:
        case Decoder::Op::Ld2Multiple:
        case Decoder::Op::Ld3Multiple:
        case Decoder::Op::Ld4Multiple:
        case Decoder::Op::St1Multiple:
        case Decoder::Op::St2Multiple:
        case Decoder::Op::St3Multiple:
        case Decoder::Op::St4Multiple:
        case Decoder::Op::Ld1Single:
        case Decoder::Op::Ld2Single:
        case Decoder::Op::Ld3Single:
        case Decoder::Op::Ld4Single:
        case Decoder::Op::St1Single:
        case Decoder::Op::St2Single:
        case Decoder::Op::St3Single:
        case Decoder::Op::St4Single:
        case Decoder::Op::Ld1Replicate:
        case Decoder::Op::Ld2Replicate:
        case Decoder::Op::Ld3Replicate:
        case Decoder::Op::Ld4Replicate: return ExecuteSimdStructures(core, instruction, nextPc);
        default: break;
    }

    return Types::Status::Unsupported;
}

static Types::Status ExecuteLoadStore(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64 pc, Types::U64& nextPc)
{
    switch (instruction.op)
    {
        case Decoder::Op::Prfm: return Types::Status::Ok;
        case Decoder::Op::Ldxr:
        case Decoder::Op::Ldaxr: return ExecuteExclusiveLoad(core, instruction, nextPc, false);
        case Decoder::Op::Ldxp: return ExecuteExclusiveLoad(core, instruction, nextPc, true);
        case Decoder::Op::Stxr:
        case Decoder::Op::Stlxr: return ExecuteExclusiveStore(core, instruction, nextPc, false);
        case Decoder::Op::Stxp: return ExecuteExclusiveStore(core, instruction, nextPc, true);
        case Decoder::Op::Ldraa:
        case Decoder::Op::Ldrab: return ExecuteAuthenticatedLoad(core, instruction, nextPc);
        case Decoder::Op::Cas: return ExecuteCompareAndSwap(core, instruction, nextPc);
        case Decoder::Op::Casp: return ExecuteCompareAndSwapPair(core, instruction, nextPc);
        case Decoder::Op::Swp:
        case Decoder::Op::LdAdd:
        case Decoder::Op::LdClr:
        case Decoder::Op::LdEor:
        case Decoder::Op::LdSet:
        case Decoder::Op::LdSmax:
        case Decoder::Op::LdSmin:
        case Decoder::Op::LdUmax:
        case Decoder::Op::LdUmin: return ExecuteAtomicReadModifyWrite(core, instruction, nextPc);
        default: break;
    }

    const Types::U32 bytes = AccessBytes(instruction);
    const Types::U32 width = WidthOf(instruction.is64Bit);

    const AddressOperand operand = ComputeAddress(core, instruction, pc);
    const Types::U64 address = Mmu::StripTag(operand.address);

    switch (instruction.op)
    {
        case Decoder::Op::StrImm:
        case Decoder::Op::StrReg:
        case Decoder::Op::Stur:
        case Decoder::Op::Sturb:
        case Decoder::Op::Stlr:
        {
            const Types::Status status = StoreAndBreak(core, address, bytes, CpuState::ReadGpr(core, instruction.rd));

            if (gParallel && instruction.release) std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, status);

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::LdrImm:
        case Decoder::Op::LdrReg:
        case Decoder::Op::Ldur:
        case Decoder::Op::Ldurb:
        case Decoder::Op::LdrLiteral:
        case Decoder::Op::Ldar:
        case Decoder::Op::Ldapr:
        {
            Types::U64 value = 0;
            const Types::Status status = ReadMemory(core, address, bytes, value);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Read, status);

            CpuState::WriteGpr(core, instruction.rd, Truncate(value, bytes * 8));

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::LdrsImm:
        case Decoder::Op::LdrsReg:
        case Decoder::Op::Ldursw:
        case Decoder::Op::LdrswLiteral:
        {
            Types::U64 value = 0;
            const Types::Status status = ReadMemory(core, address, bytes, value);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Read, status);

            const bool wide = instruction.op == Decoder::Op::Ldursw || instruction.op == Decoder::Op::LdrswLiteral || instruction.is64Bit;
            const Types::U64 extended = SignExtendBits(value, bytes * 8);

            CpuState::WriteGpr(core, instruction.rd, wide ? extended : Truncate(extended, 32));

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::Sttr:
        case Decoder::Op::Sttrb:
        case Decoder::Op::Sttrh:
        {
            const Types::Status status = StoreAndBreakUnprivileged(core, address, bytes, CpuState::ReadGpr(core, instruction.rd));
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Write, status);

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::Ldtr:
        case Decoder::Op::Ldtrb:
        case Decoder::Op::Ldtrh:
        {
            Types::U64 value = 0;
            const Types::Status status = ReadMemoryUnprivileged(core, address, bytes, value);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Read, status);

            CpuState::WriteGpr(core, instruction.rd, Truncate(value, bytes * 8));

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::Ldtrsb:
        case Decoder::Op::Ldtrsh:
        case Decoder::Op::Ldtrsw:
        {
            Types::U64 value = 0;
            const Types::Status status = ReadMemoryUnprivileged(core, address, bytes, value);
            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, address, bytes, Types::AccessType::Read, status);

            const bool wide = instruction.op == Decoder::Op::Ldtrsw || instruction.is64Bit;
            const Types::U64 extended = SignExtendBits(value, bytes * 8);

            CpuState::WriteGpr(core, instruction.rd, wide ? extended : Truncate(extended, 32));

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::Stp:
        {
            Types::U64 pairFault = address;
            Types::Status status = StoreAndBreak(core, address, bytes, CpuState::ReadGpr(core, instruction.rd));

            if (Types::IsOk(status))
            {
                pairFault = address + bytes;
                status = StoreAndBreak(core, address + bytes, bytes, CpuState::ReadGpr(core, instruction.rt2));
            }

            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, pairFault, bytes, Types::AccessType::Write, status);

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        case Decoder::Op::Ldp:
        case Decoder::Op::Ldpsw:
        {
            Types::U64 first = 0;
            Types::U64 second = 0;

            Types::U64 pairFault = address;
            Types::Status status = ReadMemory(core, address, bytes, first);

            if (Types::IsOk(status))
            {
                pairFault = address + bytes;
                status = ReadMemory(core, address + bytes, bytes, second);
            }

            if (!Types::IsOk(status)) return TakeDataAbort(core, nextPc, pairFault, bytes, Types::AccessType::Read, status);

            if (instruction.op == Decoder::Op::Ldpsw)
            {
                CpuState::WriteGpr(core, instruction.rd, SignExtendBits(first, 32));
                CpuState::WriteGpr(core, instruction.rt2, SignExtendBits(second, 32));
            }
            else
            {
                CpuState::WriteGpr(core, instruction.rd, Truncate(first, width));
                CpuState::WriteGpr(core, instruction.rt2, Truncate(second, width));
            }

            if (operand.hasWriteBack) CpuState::WriteGprOrSp(core, instruction.rn, operand.writeBack);
            return Types::Status::Ok;
        }
        default: break;
    }

    return Types::Status::Unsupported;
}

static Types::Status ExecutePointerAuth(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const bool hint = IsHintSpace(instruction.raw);
    const Types::U32 pointerRegister = instruction.rd;
    Types::U64 modifier = 0;

    if (hint)
    {
        const bool usesStackPointer = instruction.immediate == PAC_MODIFIER_SP;
        modifier = usesStackPointer ? CpuState::ReadCurrentSp(core) : CpuState::ReadGpr(core, instruction.rn);
    }
    else if (((instruction.raw >> 13) & 1) == 0)
    {
        modifier = CpuState::ReadGprOrSp(core, instruction.rn);
    }

    switch (instruction.op)
    {
        case Decoder::Op::Pacia:
        case Decoder::Op::Pacib:
        {
            const Pac::Key key = instruction.op == Decoder::Op::Pacia ? Pac::Key::Ia : Pac::Key::Ib;
            const Types::U64 pointer = CpuState::ReadGpr(core, pointerRegister);

            CpuState::WriteGpr(core, pointerRegister, Pac::Sign(core, pointer, modifier, key));
            return Types::Status::Ok;
        }
        case Decoder::Op::Pacda:
        case Decoder::Op::Pacdb:
        {
            const Types::U64 pointer = CpuState::ReadGpr(core, pointerRegister);

            CpuState::WriteGpr(core, pointerRegister, Pac::Sign(core, pointer, modifier, DataKeyOf(instruction.op)));
            return Types::Status::Ok;
        }
        case Decoder::Op::Autia:
        case Decoder::Op::Autib:
        {
            const Pac::Key key = instruction.op == Decoder::Op::Autia ? Pac::Key::Ia : Pac::Key::Ib;
            const Types::U64 pointer = CpuState::ReadGpr(core, pointerRegister);

            bool valid = false;
            CpuState::WriteGpr(core, pointerRegister, Pac::Authenticate(core, pointer, modifier, key, valid));
            return Types::Status::Ok;
        }
        case Decoder::Op::Autda:
        case Decoder::Op::Autdb:
        {
            const Types::U64 pointer = CpuState::ReadGpr(core, pointerRegister);

            bool valid = false;
            CpuState::WriteGpr(core, pointerRegister, Pac::Authenticate(core, pointer, modifier, DataKeyOf(instruction.op), valid));
            return Types::Status::Ok;
        }
        case Decoder::Op::Pacga:
        {
            const Types::U64 value = CpuState::ReadGpr(core, instruction.rn);
            const Types::U64 generic = CpuState::ReadGprOrSp(core, instruction.rm);

            CpuState::WriteGpr(core, instruction.rd, Pac::ComputeGeneric(core, value, generic));
            return Types::Status::Ok;
        }
        case Decoder::Op::Xpaci:
        {
            const Types::U32 target = instruction.rd;
            CpuState::WriteGpr(core, target, Pac::Strip(CpuState::ReadGpr(core, target), false));
            return Types::Status::Ok;
        }
        case Decoder::Op::Xpacd:
        {
            CpuState::WriteGpr(core, instruction.rd, Pac::Strip(CpuState::ReadGpr(core, instruction.rd), true));
            return Types::Status::Ok;
        }
        default: break;
    }

    return Types::Status::Unsupported;
}

static Types::Status ExecuteMemoryTagging(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    switch (instruction.op)
    {
        case Decoder::Op::Irg:
        {
            const Types::U64 base = CpuState::ReadGprOrSp(core, instruction.rn);
            const Types::U64 exclude = CpuState::ReadGpr(core, instruction.rm) & 0xFFFF;

            CpuState::WriteGprOrSp(core, instruction.rd, InsertTag(base, ChooseTag(exclude)));
            return Types::Status::Ok;
        }
        case Decoder::Op::Addg:
        case Decoder::Op::Subg:
        {
            const Types::U64 offset = Types::U64((instruction.raw >> 16) & 0x3F) * 16;
            const Types::U64 tagOffset = (instruction.raw >> 10) & 0xF;
            const Types::U64 base = CpuState::ReadGprOrSp(core, instruction.rn);
            const Types::U64 address = instruction.op == Decoder::Op::Addg ? base + offset : base - offset;
            const Types::U64 tag = (ExtractTag(base) + tagOffset) & TAG_VALUE_MASK;

            CpuState::WriteGprOrSp(core, instruction.rd, InsertTag(address, tag));
            return Types::Status::Ok;
        }
        case Decoder::Op::Gmi:
        {
            const Types::U64 tag = ExtractTag(CpuState::ReadGprOrSp(core, instruction.rn));
            const Types::U64 mask = CpuState::ReadGpr(core, instruction.rm);

            CpuState::WriteGpr(core, instruction.rd, mask | (Types::U64(1) << tag));
            return Types::Status::Ok;
        }
        case Decoder::Op::Subp:
        case Decoder::Op::Subps:
        {
            const Types::U64 left = SignExtendBits(CpuState::ReadGprOrSp(core, instruction.rn), static_cast<Types::U32>(TAG_SHIFT));
            const Types::U64 right = SignExtendBits(CpuState::ReadGprOrSp(core, instruction.rm), static_cast<Types::U32>(TAG_SHIFT));

            CpuState::Flags flags;
            const Types::U64 result = AddWithCarry(left, ~right, 1, FLAG_WIDTH, flags);

            if (instruction.op == Decoder::Op::Subps) core.flags = flags;

            CpuState::WriteGpr(core, instruction.rd, result);
            return Types::Status::Ok;
        }
        default: break;
    }

    return Types::Status::Unsupported;
}

enum class Handler : Types::U8
{
    Unhandled = 0,
    DataProcessingImmediate,
    DataProcessingRegister,
    BranchSystem,
    LoadStore,
    PointerAuth,
    MemoryTagging,
    BranchTargetHint,
    SimdFpLoadStore,
    SimdFpDataProcessing,
    Undefined
};

static Handler HandlerFor(Decoder::Op op)
{
    switch (op)
    {
        case Decoder::Op::Unknown:
        case Decoder::Op::SimdFpStart:
        case Decoder::Op::SveStart: return Handler::Unhandled;

        case Decoder::Op::Adr:
        case Decoder::Op::Adrp:
        case Decoder::Op::AddImm:
        case Decoder::Op::AddsImm:
        case Decoder::Op::SubImm:
        case Decoder::Op::SubsImm:
        case Decoder::Op::AndImm:
        case Decoder::Op::OrrImm:
        case Decoder::Op::EorImm:
        case Decoder::Op::AndsImm:
        case Decoder::Op::Movn:
        case Decoder::Op::Movz:
        case Decoder::Op::Movk:
        case Decoder::Op::Sbfm:
        case Decoder::Op::Bfm:
        case Decoder::Op::Ubfm:
        case Decoder::Op::Extr: return Handler::DataProcessingImmediate;

        case Decoder::Op::AddShifted:
        case Decoder::Op::AddsShifted:
        case Decoder::Op::SubShifted:
        case Decoder::Op::SubsShifted:
        case Decoder::Op::AddExtended:
        case Decoder::Op::AddsExtended:
        case Decoder::Op::SubExtended:
        case Decoder::Op::SubsExtended:
        case Decoder::Op::AndShifted:
        case Decoder::Op::BicShifted:
        case Decoder::Op::OrrShifted:
        case Decoder::Op::OrnShifted:
        case Decoder::Op::EorShifted:
        case Decoder::Op::EonShifted:
        case Decoder::Op::AndsShifted:
        case Decoder::Op::BicsShifted:
        case Decoder::Op::Adc:
        case Decoder::Op::Adcs:
        case Decoder::Op::Sbc:
        case Decoder::Op::Sbcs:
        case Decoder::Op::CcmnImm:
        case Decoder::Op::CcmpImm:
        case Decoder::Op::CcmnReg:
        case Decoder::Op::CcmpReg:
        case Decoder::Op::Csel:
        case Decoder::Op::Csinc:
        case Decoder::Op::Csinv:
        case Decoder::Op::Csneg:
        case Decoder::Op::Madd:
        case Decoder::Op::Msub:
        case Decoder::Op::Smaddl:
        case Decoder::Op::Smsubl:
        case Decoder::Op::Umaddl:
        case Decoder::Op::Umsubl:
        case Decoder::Op::Smulh:
        case Decoder::Op::Umulh:
        case Decoder::Op::Udiv:
        case Decoder::Op::Sdiv:
        case Decoder::Op::Lslv:
        case Decoder::Op::Lsrv:
        case Decoder::Op::Asrv:
        case Decoder::Op::Rorv:
        case Decoder::Op::Rbit:
        case Decoder::Op::Rev16:
        case Decoder::Op::Rev32:
        case Decoder::Op::Rev:
        case Decoder::Op::Clz:
        case Decoder::Op::Cls:
        case Decoder::Op::Crc32:
        case Decoder::Op::Crc32c:
        case Decoder::Op::Rmif:
        case Decoder::Op::Setf8:
        case Decoder::Op::Setf16: return Handler::DataProcessingRegister;

        case Decoder::Op::B:
        case Decoder::Op::Bl:
        case Decoder::Op::BCond:
        case Decoder::Op::Cbz:
        case Decoder::Op::Cbnz:
        case Decoder::Op::Tbz:
        case Decoder::Op::Tbnz:
        case Decoder::Op::Br:
        case Decoder::Op::Blr:
        case Decoder::Op::Ret:
        case Decoder::Op::Braa:
        case Decoder::Op::Brab:
        case Decoder::Op::Blraa:
        case Decoder::Op::Blrab:
        case Decoder::Op::Retaa:
        case Decoder::Op::Retab:
        case Decoder::Op::Eret:
        case Decoder::Op::Eretaa:
        case Decoder::Op::Eretab:
        case Decoder::Op::Svc:
        case Decoder::Op::Hvc:
        case Decoder::Op::Smc:
        case Decoder::Op::Brk:
        case Decoder::Op::Hlt:
        case Decoder::Op::Nop:
        case Decoder::Op::Yield:
        case Decoder::Op::Wfe:
        case Decoder::Op::Wfi:
        case Decoder::Op::Sev:
        case Decoder::Op::Sevl:
        case Decoder::Op::Dsb:
        case Decoder::Op::Dmb:
        case Decoder::Op::Isb:
        case Decoder::Op::Sb:
        case Decoder::Op::Clrex:
        case Decoder::Op::Msr:
        case Decoder::Op::Mrs:
        case Decoder::Op::MsrImm:
        case Decoder::Op::Sys:
        case Decoder::Op::Sysl: return Handler::BranchSystem;

        case Decoder::Op::LdrLiteral:
        case Decoder::Op::LdrswLiteral:
        case Decoder::Op::StrImm:
        case Decoder::Op::LdrImm:
        case Decoder::Op::LdrsImm:
        case Decoder::Op::StrReg:
        case Decoder::Op::LdrReg:
        case Decoder::Op::LdrsReg:
        case Decoder::Op::Sturb:
        case Decoder::Op::Ldurb:
        case Decoder::Op::Stur:
        case Decoder::Op::Ldur:
        case Decoder::Op::Ldursw:
        case Decoder::Op::Stp:
        case Decoder::Op::Ldp:
        case Decoder::Op::Ldpsw:
        case Decoder::Op::Stxr:
        case Decoder::Op::Ldxr:
        case Decoder::Op::Stlxr:
        case Decoder::Op::Ldaxr:
        case Decoder::Op::Stlr:
        case Decoder::Op::Ldar:
        case Decoder::Op::Ldapr:
        case Decoder::Op::Cas:
        case Decoder::Op::Casp:
        case Decoder::Op::Swp:
        case Decoder::Op::LdAdd:
        case Decoder::Op::LdClr:
        case Decoder::Op::LdEor:
        case Decoder::Op::LdSet:
        case Decoder::Op::LdSmax:
        case Decoder::Op::LdSmin:
        case Decoder::Op::LdUmax:
        case Decoder::Op::LdUmin:
        case Decoder::Op::Prfm:
        case Decoder::Op::Stxp:
        case Decoder::Op::Ldxp:
        case Decoder::Op::Ldraa:
        case Decoder::Op::Ldrab:
        case Decoder::Op::Ldtr:
        case Decoder::Op::Ldtrb:
        case Decoder::Op::Ldtrh:
        case Decoder::Op::Ldtrsb:
        case Decoder::Op::Ldtrsh:
        case Decoder::Op::Ldtrsw:
        case Decoder::Op::Sttr:
        case Decoder::Op::Sttrb:
        case Decoder::Op::Sttrh: return Handler::LoadStore;

        case Decoder::Op::FpStr:
        case Decoder::Op::FpLdr:
        case Decoder::Op::FpLdrLiteral:
        case Decoder::Op::FpStp:
        case Decoder::Op::FpLdp:
        case Decoder::Op::Ld1Multiple:
        case Decoder::Op::Ld2Multiple:
        case Decoder::Op::Ld3Multiple:
        case Decoder::Op::Ld4Multiple:
        case Decoder::Op::St1Multiple:
        case Decoder::Op::St2Multiple:
        case Decoder::Op::St3Multiple:
        case Decoder::Op::St4Multiple:
        case Decoder::Op::Ld1Single:
        case Decoder::Op::Ld2Single:
        case Decoder::Op::Ld3Single:
        case Decoder::Op::Ld4Single:
        case Decoder::Op::St1Single:
        case Decoder::Op::St2Single:
        case Decoder::Op::St3Single:
        case Decoder::Op::St4Single:
        case Decoder::Op::Ld1Replicate:
        case Decoder::Op::Ld2Replicate:
        case Decoder::Op::Ld3Replicate:
        case Decoder::Op::Ld4Replicate:
            return Handler::SimdFpLoadStore;

        case Decoder::Op::SdotVec:
        case Decoder::Op::UdotVec:
        case Decoder::Op::UsdotVec:
        case Decoder::Op::SmmlaVec:
        case Decoder::Op::UmmlaVec:
        case Decoder::Op::UsmmlaVec:
        case Decoder::Op::MulElem:
        case Decoder::Op::MlaElem:
        case Decoder::Op::MlsElem:
        case Decoder::Op::SmullElem:
        case Decoder::Op::UmullElem:
        case Decoder::Op::SmlalElem:
        case Decoder::Op::UmlalElem:
        case Decoder::Op::SmlslElem:
        case Decoder::Op::UmlslElem:
        case Decoder::Op::FmulElem:
        case Decoder::Op::FmlaElem:
        case Decoder::Op::FmlsElem:
        case Decoder::Op::FmulxElem:
        case Decoder::Op::SqdmulhElem:
        case Decoder::Op::SqrdmulhElem:
        case Decoder::Op::SqdmullElem:
        case Decoder::Op::SqdmlalElem:
        case Decoder::Op::SqdmlslElem:
        case Decoder::Op::SdotElem:
        case Decoder::Op::UdotElem:
        case Decoder::Op::ShaddVec:
        case Decoder::Op::UhaddVec:
        case Decoder::Op::SrhaddVec:
        case Decoder::Op::UrhaddVec:
        case Decoder::Op::ShsubVec:
        case Decoder::Op::UhsubVec:
        case Decoder::Op::SqshlVec:
        case Decoder::Op::UqshlVec:
        case Decoder::Op::SrshlVec:
        case Decoder::Op::UrshlVec:
        case Decoder::Op::SqrshlVec:
        case Decoder::Op::UqrshlVec:
        case Decoder::Op::SqdmulhVec:
        case Decoder::Op::SqrdmulhVec:
        case Decoder::Op::SqabsVec:
        case Decoder::Op::SqnegVec:
        case Decoder::Op::SrshrVec:
        case Decoder::Op::UrshrVec:
        case Decoder::Op::SrsraVec:
        case Decoder::Op::UrsraVec:
        case Decoder::Op::SqshlImmVec:
        case Decoder::Op::UqshlImmVec:
        case Decoder::Op::SqshluImmVec:
        case Decoder::Op::RshrnVec:
        case Decoder::Op::SqshrnVec:
        case Decoder::Op::UqshrnVec:
        case Decoder::Op::SqrshrnVec:
        case Decoder::Op::UqrshrnVec:
        case Decoder::Op::SqshrunVec:
        case Decoder::Op::SqrshrunVec:
        case Decoder::Op::SqxtnVec:
        case Decoder::Op::UqxtnVec:
        case Decoder::Op::SqxtunVec:
        case Decoder::Op::ShllVec:
        case Decoder::Op::AddhnVec:
        case Decoder::Op::SubhnVec:
        case Decoder::Op::RaddhnVec:
        case Decoder::Op::RsubhnVec:
        case Decoder::Op::SaddwVec:
        case Decoder::Op::UaddwVec:
        case Decoder::Op::SsubwVec:
        case Decoder::Op::UsubwVec:
        case Decoder::Op::SabdlVec:
        case Decoder::Op::UabdlVec:
        case Decoder::Op::SabalVec:
        case Decoder::Op::UabalVec:
        case Decoder::Op::SqdmullVec:
        case Decoder::Op::SqdmlalVec:
        case Decoder::Op::SqdmlslVec:
        case Decoder::Op::SaddlpVec:
        case Decoder::Op::UaddlpVec:
        case Decoder::Op::SadalpVec:
        case Decoder::Op::UadalpVec:
        case Decoder::Op::FaddpVec:
        case Decoder::Op::FmaxpVec:
        case Decoder::Op::FminpVec:
        case Decoder::Op::FmaxnmVec:
        case Decoder::Op::FminnmVec:
        case Decoder::Op::FmulxVec:
        case Decoder::Op::FacgeVec:
        case Decoder::Op::FacgtVec:
        case Decoder::Op::FrecpsVec:
        case Decoder::Op::FrsqrtsVec:
        case Decoder::Op::FrecpeVec:
        case Decoder::Op::FrsqrteVec:
        case Decoder::Op::FcmgtZeroVec:
        case Decoder::Op::FcmgeZeroVec:
        case Decoder::Op::FcmeqZeroVec:
        case Decoder::Op::FcmleZeroVec:
        case Decoder::Op::FcmltZeroVec:
        case Decoder::Op::FrintNVec:
        case Decoder::Op::FrintPVec:
        case Decoder::Op::FrintMVec:
        case Decoder::Op::FrintZVec:
        case Decoder::Op::FrintAVec:
        case Decoder::Op::FrintXVec:
        case Decoder::Op::FrintIVec:
        case Decoder::Op::FcvtnVec:
        case Decoder::Op::FcvtlVec:
        case Decoder::Op::FcvtnsVec:
        case Decoder::Op::FcvtnuVec:
        case Decoder::Op::FcvtmsVec:
        case Decoder::Op::FcvtmuVec:
        case Decoder::Op::FcvtpsVec:
        case Decoder::Op::FcvtpuVec:
        case Decoder::Op::FcvtasVec:
        case Decoder::Op::FcvtauVec:
        case Decoder::Op::FaddpScalar:
        case Decoder::Op::FmaxnmpVec:
        case Decoder::Op::FminnmpVec:
        case Decoder::Op::SqrdmlahVec:
        case Decoder::Op::SqrdmlshVec:
        case Decoder::Op::SqrdmlahElem:
        case Decoder::Op::SqrdmlshElem:
        case Decoder::Op::FmlalVec:
        case Decoder::Op::FmlslVec:
        case Decoder::Op::FmlalElem:
        case Decoder::Op::FmlslElem:
        case Decoder::Op::FrecpxVec:
        case Decoder::Op::UrecpeVec:
        case Decoder::Op::UrsqrteVec:
        case Decoder::Op::SuqaddVec:
        case Decoder::Op::UsqaddVec:
        case Decoder::Op::FcvtxnVec:
        case Decoder::Op::FcvtxnScalar:
            return Handler::SimdFpDataProcessing;

        case Decoder::Op::MoviVec:
        case Decoder::Op::MvniVec:
        case Decoder::Op::OrrVecImm:
        case Decoder::Op::BicVecImm:
        case Decoder::Op::FmovVecImm:
        case Decoder::Op::DupElement:
        case Decoder::Op::DupGeneral:
        case Decoder::Op::InsGeneral:
        case Decoder::Op::InsElement:
        case Decoder::Op::Umov:
        case Decoder::Op::Smov:
        case Decoder::Op::AddVec:
        case Decoder::Op::SubVec:
        case Decoder::Op::AndVec:
        case Decoder::Op::BicVec:
        case Decoder::Op::OrrVec:
        case Decoder::Op::OrnVec:
        case Decoder::Op::EorVec:
        case Decoder::Op::BslVec:
        case Decoder::Op::BitVec:
        case Decoder::Op::BifVec:
        case Decoder::Op::MulVec:
        case Decoder::Op::MlaVec:
        case Decoder::Op::MlsVec:
        case Decoder::Op::PmulVec:
        case Decoder::Op::SmaxVec:
        case Decoder::Op::SminVec:
        case Decoder::Op::UmaxVec:
        case Decoder::Op::UminVec:
        case Decoder::Op::SmaxpVec:
        case Decoder::Op::SminpVec:
        case Decoder::Op::UmaxpVec:
        case Decoder::Op::UminpVec:
        case Decoder::Op::SabdVec:
        case Decoder::Op::UabdVec:
        case Decoder::Op::SabaVec:
        case Decoder::Op::UabaVec:
        case Decoder::Op::CmeqVec:
        case Decoder::Op::CmgtVec:
        case Decoder::Op::CmgeVec:
        case Decoder::Op::CmhiVec:
        case Decoder::Op::CmhsVec:
        case Decoder::Op::CmtstVec:
        case Decoder::Op::AddpVec:
        case Decoder::Op::SshlVec:
        case Decoder::Op::UshlVec:
        case Decoder::Op::SqaddVec:
        case Decoder::Op::UqaddVec:
        case Decoder::Op::SqsubVec:
        case Decoder::Op::UqsubVec:
        case Decoder::Op::FaddVec:
        case Decoder::Op::FsubVec:
        case Decoder::Op::FmulVec:
        case Decoder::Op::FdivVec:
        case Decoder::Op::FmaxVec:
        case Decoder::Op::FminVec:
        case Decoder::Op::FabdVec:
        case Decoder::Op::FcmeqVec:
        case Decoder::Op::FcmgeVec:
        case Decoder::Op::FcmgtVec:
        case Decoder::Op::FmlaVec:
        case Decoder::Op::FmlsVec:
        case Decoder::Op::NotVec:
        case Decoder::Op::RbitVec:
        case Decoder::Op::NegVec:
        case Decoder::Op::AbsVec:
        case Decoder::Op::CntVec:
        case Decoder::Op::ClzVec:
        case Decoder::Op::ClsVec:
        case Decoder::Op::Rev16Vec:
        case Decoder::Op::Rev32Vec:
        case Decoder::Op::Rev64Vec:
        case Decoder::Op::CmeqZeroVec:
        case Decoder::Op::CmgtZeroVec:
        case Decoder::Op::CmgeZeroVec:
        case Decoder::Op::CmleZeroVec:
        case Decoder::Op::CmltZeroVec:
        case Decoder::Op::XtnVec:
        case Decoder::Op::SshllVec:
        case Decoder::Op::UshllVec:
        case Decoder::Op::FnegVec:
        case Decoder::Op::FabsVec:
        case Decoder::Op::FsqrtVec:
        case Decoder::Op::ScvtfVec:
        case Decoder::Op::UcvtfVec:
        case Decoder::Op::FcvtzsVec:
        case Decoder::Op::FcvtzuVec:
        case Decoder::Op::AddvVec:
        case Decoder::Op::SmaxvVec:
        case Decoder::Op::SminvVec:
        case Decoder::Op::UmaxvVec:
        case Decoder::Op::UminvVec:
        case Decoder::Op::SaddlvVec:
        case Decoder::Op::UaddlvVec:
        case Decoder::Op::ShlVec:
        case Decoder::Op::SshrVec:
        case Decoder::Op::UshrVec:
        case Decoder::Op::SsraVec:
        case Decoder::Op::UsraVec:
        case Decoder::Op::SriVec:
        case Decoder::Op::SliVec:
        case Decoder::Op::ShrnVec:
        case Decoder::Op::Zip1Vec:
        case Decoder::Op::Zip2Vec:
        case Decoder::Op::Uzp1Vec:
        case Decoder::Op::Uzp2Vec:
        case Decoder::Op::Trn1Vec:
        case Decoder::Op::Trn2Vec:
        case Decoder::Op::ExtVec:
        case Decoder::Op::TblVec:
        case Decoder::Op::TbxVec:
        case Decoder::Op::SmullVec:
        case Decoder::Op::UmullVec:
        case Decoder::Op::SmlalVec:
        case Decoder::Op::UmlalVec:
        case Decoder::Op::SmlslVec:
        case Decoder::Op::UmlslVec:
        case Decoder::Op::SaddlVec:
        case Decoder::Op::UaddlVec:
        case Decoder::Op::SsublVec:
        case Decoder::Op::UsublVec:
        case Decoder::Op::PmullVec:
        case Decoder::Op::AddScalar:
        case Decoder::Op::SubScalar:
        case Decoder::Op::CmeqScalar:
        case Decoder::Op::CmgtScalar:
        case Decoder::Op::CmgeScalar:
        case Decoder::Op::CmhiScalar:
        case Decoder::Op::CmhsScalar:
        case Decoder::Op::CmtstScalar:
        case Decoder::Op::NegScalar:
        case Decoder::Op::AbsScalar:
        case Decoder::Op::AddpScalar:
        case Decoder::Op::ShlScalar:
        case Decoder::Op::SshrScalar:
        case Decoder::Op::UshrScalar:
        case Decoder::Op::FaddScalar:
        case Decoder::Op::FsubScalar:
        case Decoder::Op::FmulScalar:
        case Decoder::Op::FdivScalar:
        case Decoder::Op::FmaxScalar:
        case Decoder::Op::FminScalar:
        case Decoder::Op::FmaxnmScalar:
        case Decoder::Op::FminnmScalar:
        case Decoder::Op::FnmulScalar:
        case Decoder::Op::FabsScalar:
        case Decoder::Op::FnegScalar:
        case Decoder::Op::FsqrtScalar:
        case Decoder::Op::FmovScalarReg:
        case Decoder::Op::FmovScalarImm:
        case Decoder::Op::FcvtScalar:
        case Decoder::Op::FrintNScalar:
        case Decoder::Op::FrintPScalar:
        case Decoder::Op::FrintMScalar:
        case Decoder::Op::FrintZScalar:
        case Decoder::Op::FrintAScalar:
        case Decoder::Op::FrintXScalar:
        case Decoder::Op::FrintIScalar:
        case Decoder::Op::FmaddScalar:
        case Decoder::Op::FmsubScalar:
        case Decoder::Op::FnmaddScalar:
        case Decoder::Op::FnmsubScalar:
        case Decoder::Op::FcmpScalar:
        case Decoder::Op::FcmpeScalar:
        case Decoder::Op::FccmpScalar:
        case Decoder::Op::FccmpeScalar:
        case Decoder::Op::FcselScalar:
        case Decoder::Op::FmovToGeneral:
        case Decoder::Op::FmovFromGeneral:
        case Decoder::Op::ScvtfScalar:
        case Decoder::Op::UcvtfScalar:
        case Decoder::Op::FcvtzsScalar:
        case Decoder::Op::FcvtzuScalar:
        case Decoder::Op::FcvtasScalar:
        case Decoder::Op::FcvtauScalar:
        case Decoder::Op::FcvtmsScalar:
        case Decoder::Op::FcvtmuScalar:
        case Decoder::Op::FcvtnsScalar:
        case Decoder::Op::FcvtnuScalar:
        case Decoder::Op::FcvtpsScalar:
        case Decoder::Op::FcvtpuScalar:
        case Decoder::Op::Aese:
        case Decoder::Op::Aesd:
        case Decoder::Op::Aesmc:
        case Decoder::Op::Aesimc:
        case Decoder::Op::Sha1c:
        case Decoder::Op::Sha1p:
        case Decoder::Op::Sha1m:
        case Decoder::Op::Sha1h:
        case Decoder::Op::Sha1su0:
        case Decoder::Op::Sha1su1:
        case Decoder::Op::Sha256h:
        case Decoder::Op::Sha256h2:
        case Decoder::Op::Sha256su0:
        case Decoder::Op::Sha256su1:
        case Decoder::Op::PmullScalar:
        case Decoder::Op::Sha512h:
        case Decoder::Op::Sha512h2:
        case Decoder::Op::Sha512su0:
        case Decoder::Op::Sha512su1:
        case Decoder::Op::Eor3:
        case Decoder::Op::Bcax:
        case Decoder::Op::Rax1:
        case Decoder::Op::Xar:
        case Decoder::Op::FcmlaVec:
        case Decoder::Op::FcaddVec:
        case Decoder::Op::FcmlaElem:
        case Decoder::Op::Frint32ZScalar:
        case Decoder::Op::Frint32XScalar:
        case Decoder::Op::Frint64ZScalar:
        case Decoder::Op::Frint64XScalar:
        case Decoder::Op::Frint32ZVec:
        case Decoder::Op::Frint32XVec:
        case Decoder::Op::Frint64ZVec:
        case Decoder::Op::Frint64XVec:
        case Decoder::Op::FjcvtzsScalar:
        case Decoder::Op::ScvtfFixedVec:
        case Decoder::Op::UcvtfFixedVec:
        case Decoder::Op::FcvtzsFixedVec:
        case Decoder::Op::FcvtzuFixedVec:
        case Decoder::Op::FmaxvVec:
        case Decoder::Op::FminvVec:
        case Decoder::Op::FmaxnmvVec:
        case Decoder::Op::FminnmvVec:
        case Decoder::Op::FmaxpScalar:
        case Decoder::Op::FminpScalar:
        case Decoder::Op::FmaxnmpScalar:
        case Decoder::Op::FminnmpScalar:
            return Handler::SimdFpDataProcessing;

        case Decoder::Op::Pacia:
        case Decoder::Op::Pacib:
        case Decoder::Op::Pacda:
        case Decoder::Op::Pacdb:
        case Decoder::Op::Pacga:
        case Decoder::Op::Autia:
        case Decoder::Op::Autib:
        case Decoder::Op::Autda:
        case Decoder::Op::Autdb:
        case Decoder::Op::Xpaci:
        case Decoder::Op::Xpacd: return Handler::PointerAuth;

        case Decoder::Op::Irg:
        case Decoder::Op::Addg:
        case Decoder::Op::Subg:
        case Decoder::Op::Gmi:
        case Decoder::Op::Subp:
        case Decoder::Op::Subps: return Handler::MemoryTagging;

        case Decoder::Op::BtiHint: return Handler::BranchTargetHint;

        case Decoder::Op::Udf: return Handler::Undefined;
    }

    return Handler::Unhandled;
}

static Types::Status ExecuteOp(CpuState::Core& core, const Decoder::Instruction& instruction, Types::U64 pc, Types::U64& nextPc)
{
    const Decoder::Op op = instruction.op;

    if (op == Decoder::Op::Unknown) return Types::Status::DecodeFailed;
    if (op >= Decoder::Op::SveStart) return Types::Status::Unsupported;

    switch (HandlerFor(op))
    {
        case Handler::DataProcessingImmediate: return ExecuteDataProcessingImmediate(core, instruction, pc);
        case Handler::DataProcessingRegister: return ExecuteDataProcessingRegister(core, instruction);
        case Handler::BranchSystem: return ExecuteBranchSystem(core, instruction, pc, nextPc);
        case Handler::LoadStore: return ExecuteLoadStore(core, instruction, pc, nextPc);
        case Handler::SimdFpLoadStore: return ExecuteSimdFpLoadStore(core, instruction, pc, nextPc);
        case Handler::SimdFpDataProcessing: return ExecuteSimdFpDataProcessing(core, instruction);
        case Handler::PointerAuth: return ExecutePointerAuth(core, instruction);
        case Handler::MemoryTagging: return ExecuteMemoryTagging(core, instruction);
        case Handler::Undefined: return TakeUndefined(core, nextPc);
        case Handler::BranchTargetHint:
        {
            core.btype = 0;
            return Types::Status::Ok;
        }
        case Handler::Unhandled: break;
    }

    return Types::Status::DecodeFailed;
}

Types::Status Interpreter::Initialise()
{
    AcquireMemoryLock();

    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        gExclusive[index].address = 0;
        gExclusive[index].size = 0;
        gExclusive[index].valid = false;
    }

    ReleaseMemoryLock();

    gTagSeed.store(TAG_SEED_INCREMENT, std::memory_order_relaxed);

    return Types::Status::Ok;
}

void Interpreter::SetWriteWatch(Types::U64 address)
{
    gWatchAddress = address;
}

void Interpreter::Shutdown()
{
    AcquireMemoryLock();

    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        gExclusive[index].valid = false;
    }

    ReleaseMemoryLock();
}

void Interpreter::ClearExclusiveMonitor(CpuState::Core& core)
{
    AcquireMemoryLock();
    gExclusive[core.coreIndex % Types::NUM_CORES].valid = false;
    ReleaseMemoryLock();
}

bool Interpreter::HasExclusiveMonitor(const CpuState::Core& core)
{
    AcquireMemoryLock();
    const bool valid = gExclusive[core.coreIndex % Types::NUM_CORES].valid;
    ReleaseMemoryLock();

    return valid;
}

Types::Status Interpreter::Execute(CpuState::Core& core, const Decoder::Instruction& instruction)
{
    const Types::U64 pc = core.pc;
    Types::U64 nextPc = pc + INSTRUCTION_SIZE;

    const Types::Status status = ExecuteOp(core, instruction, pc, nextPc);
    if (!Types::IsOk(status)) return status;

    core.pc = nextPc;
    core.instructionsRetired += 1;

    return Types::Status::Ok;
}

void Interpreter::SetParallel(bool enabled)
{
    gParallel = enabled;

    // A reservation taken before (or restored from a snapshot) has no value to compare with; the guest just retries.
    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index) gExclusive[index].valid = false;
}

bool Interpreter::Parallel()
{
    return gParallel;
}

Types::U64 Interpreter::SystemSequence()
{
    return gSystemSequence;
}

bool Interpreter::ExecuteVector(CpuState::Core& core, Types::U32 raw)
{
    const Decoder::Instruction* instruction = Decoder::DecodeCached(raw);

    return instruction != nullptr && instruction->op != Decoder::Op::Unknown
        && Types::IsOk(ExecuteSimdFpDataProcessing(core, *instruction));
}

static Types::Status StepCore(CpuState::Core& core)
{
    if (Exception::HasPendingInterrupt(core)) Exception::DeliverPending(core);

    const Types::U64 pc = core.pc;

    if ((pc & (INSTRUCTION_SIZE - 1)) != 0)
    {
        Exception::Raise(core, Exception::Kind::Synchronous, Exception::SyndromeClass::PcAlignment, 0, pc);
        return Types::Status::Ok;
    }

    Types::U64 word = 0;
    Types::U64 location = 0;
    Types::Status status = Types::Status::Ok;
    const Types::U8* fetched = Mmu::FetchHostFast(core, pc);

    if (fetched != nullptr)
    {
        __builtin_memcpy(&word, fetched, 4);
        location = reinterpret_cast<Types::U64>(fetched);
    }
    else
    {
        Mmu::TranslationResult translation;
        Mmu::FaultInfo fault;
        status = Mmu::Translate(core, pc, Types::AccessType::Execute, translation, fault);

        if (!Types::IsOk(status))
        {
            Exception::RaiseInstructionAbort(core, pc, FaultCodeFor(core, status));
            return Types::Status::Ok;
        }

        if (translation.host != nullptr)
        {
            __builtin_memcpy(&word, translation.host, 4);
            location = reinterpret_cast<Types::U64>(translation.host);
        }
        else
        {
            status = ReadMemory(core, pc, 4, word);

            if (!Types::IsOk(status))
            {
                Exception::RaiseInstructionAbort(core, pc, FaultCodeFor(core, status));
                return Types::Status::Ok;
            }

            location = translation.physicalAddress;
        }
    }

    gDecodedWord = static_cast<Types::U32>(word);

    const Decoder::Instruction* instruction = Decoder::DecodeCachedAt(location, gDecodedWord);

    status = Interpreter::Execute(core, *instruction);

    if (status == Types::Status::DecodeFailed)
    {
        ReportUndefined(core, pc);
        Exception::RaiseUndefined(core);
        return Types::Status::Ok;
    }

    if (!Types::IsOk(status)) return status;

    Clock::AdvanceInstructions(1);

    return Types::Status::Ok;
}

// Barriers, system registers, TLB maintenance, SVC/HVC/SMC and ERET: what can change how the next fetch translates.
static bool ChangesFetchContext(Types::U32 raw)
{
    const Types::U32 top = raw >> 24;

    return top == 0xD5u || top == 0xD4u || (raw & 0xFFFF0000u) == 0xD69F0000u;
}

// DM2Q_TRANSLATE_STATS=1: how far translated code gets and what ends it, printed by every thread that ends.
struct TranslateStats
{
    bool enabled = std::getenv("DM2Q_TRANSLATE_STATS") != nullptr;
    Types::U64 runs = 0;
    Types::U64 translated = 0;
    Types::U64 interpreted = 0;
    Types::U64 unknownTarget = 0;
    std::map<const char*, Types::U64> stops;
    std::map<const char*, Types::U64> single;
    std::map<const char*, Types::U64> helped;

    static void Print(const char* title, const std::map<const char*, Types::U64>& counts)
    {
        for (const auto& [name, count] : counts) std::printf("translate: %s %llu %s\n", title, static_cast<unsigned long long>(count), name);
    }

    ~TranslateStats()
    {
        if (!enabled || runs == 0) return;

        std::printf("translate: %llu runs, %llu instructions translated, %llu interpreted, %llu ends without a known next block\n",
                    static_cast<unsigned long long>(runs), static_cast<unsigned long long>(translated), static_cast<unsigned long long>(interpreted),
                    static_cast<unsigned long long>(unknownTarget));
        Print("stopped-at", stops);
        Print("interpreted", single);
        Print("helped", helped);
    }

    void NoteRun(Types::U32 done, bool stopped, Types::U32 word)
    {
        ++runs;
        translated += done;
        if (stopped) ++stops[Decoder::OpName(Decoder::DecodeCached(word)->op)];
        else ++unknownTarget;
    }

    // Why a run that did not stop came back.
    void NoteEnd(const Translator::Context& context, Types::U64 pc, Types::U32 done)
    {
        const Translator::Jump& jump = context.jumps[Translator::JumpIndex(pc)];

        if (jump.pc != pc) ++stops[jump.pc == 0 ? "end: jump entry empty" : "end: jump entry taken"];
        else if (jump.word != context.jumpWord) ++stops["end: translations changed"];
        else if (done + 32u > context.budget) ++stops["end: budget"];
        else if ((*context.signals & context.signalMask) != 0) ++stops["end: signal"];
        else ++stops["end: no follow or code epoch"];
    }

    void NoteInterpreted(Types::U32 word)
    {
        ++interpreted;
        ++single[Decoder::OpName(Decoder::DecodeCached(word)->op)];
    }
};

static thread_local TranslateStats translateStats;

// What translated code calls for an instruction it has no code for. Only instructions that touch nothing but registers get here.
static Types::U32 RunRegisterOnly(CpuState::Core* core, const Decoder::Instruction* instruction, Types::U64 pc)
{
    if (__builtin_expect(translateStats.enabled, 0)) ++translateStats.helped[Decoder::OpName(instruction->op)];

    if (instruction->op == Decoder::Op::Mrs)
    {
        // A read that is not allowed here is left to the interpreter, which raises the exception.
        Types::Status status = Types::Status::Ok;
        const Types::U64 value = SysReg::Read(*core, instruction->sysRegEncoding, status);

        if (!Types::IsOk(status)) return 0;

        CpuState::WriteGpr(*core, instruction->rd, value);

        return 1;
    }

    Types::U64 nextPc = pc + INSTRUCTION_SIZE;

    return Types::IsOk(ExecuteOp(*core, *instruction, pc, nextPc)) ? 1 : 0;
}

// SHA-256 checks every block the guest reads from its verified partitions, so its four instructions get code of their own.
#if defined(__SSSE3__)
static __m128i RotateRightLanes(__m128i value, int amount)
{
    return _mm_or_si128(_mm_srli_epi32(value, amount), _mm_slli_epi32(value, 32 - amount));
}

static Types::U32 RunSha256Schedule0(CpuState::Core* core, const Decoder::Instruction* instruction, Types::U64)
{
    const __m128i first = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&core->v[instruction->rd]));
    const __m128i second = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&core->v[instruction->rn]));
    const __m128i next = _mm_alignr_epi8(second, first, 4);
    const __m128i sigma = _mm_xor_si128(_mm_xor_si128(RotateRightLanes(next, 7), RotateRightLanes(next, 18)), _mm_srli_epi32(next, 3));

    _mm_storeu_si128(reinterpret_cast<__m128i*>(&core->v[instruction->rd]), _mm_add_epi32(first, sigma));

    return 1;
}

static Types::U32 RunSha256Schedule1(CpuState::Core* core, const Decoder::Instruction* instruction, Types::U64)
{
    const auto sigma = [](__m128i value)
    {
        return _mm_xor_si128(_mm_xor_si128(RotateRightLanes(value, 17), RotateRightLanes(value, 19)), _mm_srli_epi32(value, 10));
    };
    const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&core->v[instruction->rd]));
    const __m128i n = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&core->v[instruction->rn]));
    const __m128i m = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&core->v[instruction->rm]));
    const __m128i partial = _mm_add_epi32(d, _mm_alignr_epi8(m, n, 4));
    // The two upper lanes need the two lower results.
    const __m128i low = _mm_add_epi32(partial, _mm_srli_si128(sigma(m), 8));
    const __m128i result = _mm_add_epi32(low, _mm_slli_si128(sigma(low), 8));

    _mm_storeu_si128(reinterpret_cast<__m128i*>(&core->v[instruction->rd]), result);

    return 1;
}
#endif

// SHA256H and SHA256H2 are the two halves of the same four rounds, and come one after the other: the first keeps what the
// second will ask for.
static Types::U32 RunSha256Hash(CpuState::Core* core, const Decoder::Instruction* instruction, Types::U64)
{
    struct Rounds
    {
        Types::U32 input[12];
        Types::U32 low[4];
        Types::U32 high[4];
    };

    static thread_local Rounds last;

    const bool second = instruction->op == Decoder::Op::Sha256h2;
    Rounds& rounds = last;
    Types::U32 input[12];

    __builtin_memcpy(input, &core->v[second ? instruction->rn : instruction->rd], 16);
    __builtin_memcpy(input + 4, &core->v[second ? instruction->rd : instruction->rn], 16);
    __builtin_memcpy(input + 8, &core->v[instruction->rm], 16);

    if (__builtin_memcmp(input, rounds.input, sizeof(input)) != 0)
    {
        Types::U32 a = input[0], b = input[1], c = input[2], d = input[3];
        Types::U32 e = input[4], f = input[5], g = input[6], h = input[7];

        for (Types::U32 index = 0; index < 4; ++index)
        {
            const Types::U32 total = h + (RotateRightWord(e, 6) ^ RotateRightWord(e, 11) ^ RotateRightWord(e, 25)) + ((e & f) ^ (~e & g)) + input[8 + index];
            const Types::U32 sum = (RotateRightWord(a, 2) ^ RotateRightWord(a, 13) ^ RotateRightWord(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));

            h = g;
            g = f;
            f = e;
            e = d + total;
            d = c;
            c = b;
            b = a;
            a = total + sum;
        }

        __builtin_memcpy(rounds.input, input, sizeof(input));
        const Types::U32 low[4] = {a, b, c, d};
        const Types::U32 high[4] = {e, f, g, h};
        __builtin_memcpy(rounds.low, low, 16);
        __builtin_memcpy(rounds.high, high, 16);
    }

    __builtin_memcpy(&core->v[instruction->rd], second ? rounds.high : rounds.low, 16);

    return 1;
}

Interpreter::RegisterHelper Interpreter::HelperFor(Decoder::Op op)
{
    if (translateStats.enabled) return RunRegisterOnly;

    switch (op)
    {
        case Decoder::Op::Sha256h:
        case Decoder::Op::Sha256h2: return RunSha256Hash;
#if defined(__SSSE3__)
        case Decoder::Op::Sha256su0: return RunSha256Schedule0;
        case Decoder::Op::Sha256su1: return RunSha256Schedule1;
#endif
        default: return RunRegisterOnly;
    }
}

struct ThreadTranslator
{
    Translator::Cache* cache = nullptr;
    bool prepared = false;

    ~ThreadTranslator() { Translator::Destroy(cache); }
};

static thread_local ThreadTranslator threadTranslator;

// The translated blocks of this thread, or null when the core has to be interpreted now. DM2Q_NO_TRANSLATE=1 turns them off.
static Translator::Cache* TranslatorFor(const CpuState::Core& core)
{
    ThreadTranslator& mine = threadTranslator;

    if (!mine.prepared)
    {
        mine.prepared = true;
        if (std::getenv("DM2Q_NO_TRANSLATE") == nullptr) mine.cache = Translator::Create(Interpreter::HelperFor, gParallel);
    }

    return mine.cache != nullptr && gWatchAddress == 0 && Mmu::FastAccessPlain(core.coreIndex) ? mine.cache : nullptr;
}

// Runs up to "budget" AArch64 instructions exactly as as many calls of Step would, and stops right after the first one the
// caller has to look at: an error, an exception taken, an exit request, a system context change or a branch to itself. What
// makes it fast is that the translated code page, the pending-interrupt words and the counters are found once, not per
// instruction. It runs nothing (steps == 0) when the next instruction needs the ordinary path.
Interpreter::Burst Interpreter::RunBurst(CpuState::Core& core, Types::U64 budget)
{
    static constexpr Types::U64 PAGE_OFFSET = Types::PAGE_SIZE - 1u;

    Interpreter::Burst burst = {0, core.pc, core.pc, Types::Status::Ok};
    const Exception::CoreSignals signals = Exception::Signals(core.coreIndex);
    std::atomic<Types::U64>& clock = *reinterpret_cast<std::atomic<Types::U64>*>(Clock::RetiredCounterStorage());
    const Types::U64 entries = signals.entries->load(std::memory_order_relaxed);
    // Both interrupt lines and the attention flag at once.
    const Types::U32* const signalWord = reinterpret_cast<const Types::U32*>(signals.pendingIrq);
    // The translated code met an instruction that is the interpreter's.
    bool interpretNext = false;
    // The jump inside the page that brought it back, to be tied to the block it leads to.
    Types::U8* linkSite = nullptr;
    Types::U32 linkGeneration = 0;
    Types::U64& systemSequence = gSystemSequence;
    Types::U32& decodedWord = gDecodedWord;
    const Decoder::Line* lines = Decoder::threadLines;
    const Types::U64 sequence = systemSequence;
    Types::U64 page = ~Types::U64(0);
    Types::U64 host = 0;

    if (Aarch32::Active(core.coreIndex))
    {
        const Interpreter::Burst run = Aarch32::RunBurst(core, budget);

        // An exception takes the core out of AArch32 and changes how it translates addresses.
        if (core.currentEl != 0) systemSequence = systemSequence + 1;

        return run;
    }

    Translator::Cache* const translator = TranslatorFor(core);
    Translator::Context context = {};
    const Types::U64* const readCoreWord = Mmu::FastCoreWord(Types::AccessType::Read, core.coreIndex);
    const Types::U64* const writeCoreWord = Mmu::FastCoreWord(Types::AccessType::Write, core.coreIndex);

    const Types::U64* const losses = Mmu::FastLosses();
    const bool collect = translateStats.enabled;

    context.readEntries = Mmu::FastEntries(Types::AccessType::Read);
    context.writeEntries = Mmu::FastEntries(Types::AccessType::Write);
    context.jumps = translator != nullptr ? Translator::Jumps(*translator) : nullptr;
    Types::U64* const executed = Mmu::FastExecuted();
    context.signals = signalWord;

    while (burst.steps < budget)
    {
        const Types::U64 pc = core.pc;

        const Types::U32 raised = __atomic_load_n(signalWord, __ATOMIC_ACQUIRE) & Exception::SIGNAL_WORD_MASK;

        if (raised != 0)
        {
            if (signals.attention->load(std::memory_order_acquire) != 0)
            {
                // The caller looks at whether the round is over.
                Mmu::ApplyRemoteInvalidations();
                break;
            }

            if (Exception::HasPendingInterrupt(core)) break;
        }

        if ((pc & ~PAGE_OFFSET) != page)
        {
            if ((pc & (INSTRUCTION_SIZE - 1)) != 0) break;

            const Types::U8* fetched = Mmu::FetchHostFast(core, pc);

            if (fetched == nullptr)
            {
                Mmu::TranslationResult translation;
                Mmu::FaultInfo fault;

                if (!Types::IsOk(Mmu::Translate(core, pc, Types::AccessType::Execute, translation, fault)) || translation.host == nullptr) break;

                fetched = static_cast<const Types::U8*>(translation.host);
            }

            page = pc & ~PAGE_OFFSET;
            host = reinterpret_cast<Types::U64>(fetched) - (pc & PAGE_OFFSET);
        }
        else if ((pc & (INSTRUCTION_SIZE - 1)) != 0) break;

        const Types::U64 location = host + (pc & PAGE_OFFSET);

        if (translator != nullptr && !interpretNext)
        {
            const Types::U32 inPage = static_cast<Types::U32>((Types::PAGE_SIZE - (pc & PAGE_OFFSET)) / INSTRUCTION_SIZE);
            const Types::U8 stackSlot = core.spSel == 0 ? 0 : core.currentEl & 3u;
            const Translator::Block* block = Translator::Find(*translator, reinterpret_cast<const Types::U32*>(location), inPage, stackSlot);

            if (linkSite != nullptr)
            {
                if (block != nullptr) Translator::Link(*translator, linkSite, *block, linkGeneration);
                linkSite = nullptr;
            }

            if (block != nullptr && block->count <= budget - burst.steps)
            {
                // A store has to break the other cores' reservations, which emitted code does not do (in a parallel round they
                // compare values instead). While there is any, blocks run one by one and those with stores not at all.
                const bool reserved = !gParallel && gExclusiveAny.load(std::memory_order_relaxed) != 0;

                if (!reserved || !block->stores)
                {
                    Types::U64 state = 0;

                    __builtin_memcpy(&state, &core.currentEl, sizeof(state));
                    state &= Mmu::FAST_CONTEXT_STATE_MASK;
                    context.readWord = state | *readCoreWord;
                    context.writeWord = state | *writeCoreWord;
                    // One thread runs every core when they take turns, so the core is part of it. The kernel's code is the same in
                    // every address space.
                    context.jumpWord = (*losses << 24) | (core.currentEl == 0 ? Types::U64(Mmu::AsidOfCoreWord(*readCoreWord)) << 8 : 0u) |
                                       (Types::U64(core.coreIndex & 7u) << 5) | (Types::U64(stackSlot) << 3) | (Types::U64(core.currentEl & 3u) << 1) | 1u;
                    context.budget = reserved ? block->count : static_cast<Types::U32>(budget - burst.steps);
                    // An interrupt seen above does not concern the core as it stands, and nothing in a block changes that.
                    context.signalMask = Exception::SIGNAL_WORD_MASK & ~raised;
                    context.stopped = 0;
                    context.linkSite = nullptr;
                    // Privileged code in the lower half is the identity map of a core that starts, gone without a loss.
                    if (core.currentEl == 0 || (pc >> 63) != 0)
                    {
                        Translator::Remember(*translator, *block, pc, context.jumpWord);
                        Mmu::NoteExecuted(executed, pc);
                    }

                    const Types::U32 done = Translator::Run(*translator, *block, core, context, pc);

                    interpretNext = context.stopped != 0;
                    linkSite = context.linkSite;
                    linkGeneration = Translator::Generation(*translator);

                    if (__builtin_expect(collect, 0))
                    {
                        Types::U32 next = 0;

                        if ((core.pc & ~PAGE_OFFSET) == page) __builtin_memcpy(&next, reinterpret_cast<const void*>(host + (core.pc & PAGE_OFFSET)), 4);
                        translateStats.NoteRun(done, interpretNext, next);
                        if (!interpretNext) translateStats.NoteEnd(context, core.pc, done);
                    }

                    if (done != 0)
                    {
                        burst.lastPc = context.lastPc;
                        burst.steps += done;
                        if (burst.lastPc > burst.furthestPc) burst.furthestPc = burst.lastPc;
                        core.instructionsRetired += done;
                        clock.store(clock.load(std::memory_order_relaxed) + done, std::memory_order_relaxed);

                        if (core.pc == burst.lastPc) break;
                        continue;
                    }
                }
            }
        }

        interpretNext = false;

        Types::U32 word = 0;

        __builtin_memcpy(&word, reinterpret_cast<const void*>(location), sizeof(word));
        if (__builtin_expect(collect, 0)) translateStats.NoteInterpreted(word);
        decodedWord = word;

        const Types::U8 entryEl = core.currentEl;
        Types::U64 nextPc = pc + INSTRUCTION_SIZE;
        Types::Status status = ExecuteOp(core, *Decoder::DecodeAt(lines, location, word), pc, nextPc);

        burst.lastPc = pc;
        burst.steps += 1;
        if (pc > burst.furthestPc) burst.furthestPc = pc;

        if (Types::IsOk(status))
        {
            core.pc = nextPc;
            core.instructionsRetired += 1;
            clock.store(clock.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        }
        else if (status == Types::Status::DecodeFailed)
        {
            ReportUndefined(core, pc);
            Exception::RaiseUndefined(core);
        }
        else burst.status = status;

        if (core.currentEl != entryEl) systemSequence = systemSequence + 1;

        if (!Types::IsOk(status) || core.exitRequest != Types::EXIT_NONE || systemSequence != sequence || core.pc == pc
            || signals.entries->load(std::memory_order_relaxed) != entries) break;

        if (ChangesFetchContext(word)) page = ~Types::U64(0);
    }

    return burst;
}

Types::Status Interpreter::Step(CpuState::Core& core)
{
    const Types::U8 entryEl = core.currentEl;
    const Types::Status status = Aarch32::Active(core.coreIndex) ? Aarch32::Step(core) : StepCore(core);

    if (core.currentEl != entryEl) gSystemSequence = gSystemSequence + 1;

    return status;
}

bool Interpreter::ReservationsHeld()
{
    return !gParallel && gExclusiveAny.load(std::memory_order_relaxed) != 0;
}

void Interpreter::NoteStore(Types::U64 address, Types::U64 bytes)
{
    if (gParallel) return;

    if (gExclusiveAny.load(std::memory_order_acquire) == 0) return;

    AcquireMemoryLock();
    BreakExclusive(address, bytes);
    ReleaseMemoryLock();
}

Types::U64 Interpreter::InstructionsExecuted(const CpuState::Core& core)
{
    return core.instructionsRetired;
}

void Interpreter::SaveState(Interpreter::SavedState& state)
{
    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        state.exclusiveAddress[index] = gExclusive[index].address;
        state.exclusiveSize[index] = gExclusive[index].size;
        state.exclusiveValid[index] = gExclusive[index].valid ? 1 : 0;
    }

    state.systemSequence = gSystemSequence;
    state.tagSeed = gTagSeed.load(std::memory_order_relaxed);
}

void Interpreter::RestoreState(const Interpreter::SavedState& state)
{
    bool anyValid = false;

    for (Types::U32 index = 0; index < Types::NUM_CORES; ++index)
    {
        gExclusive[index].address = state.exclusiveAddress[index];
        gExclusive[index].size = state.exclusiveSize[index];
        gExclusive[index].valid = state.exclusiveValid[index] != 0;

        if (gExclusive[index].valid) anyValid = true;
    }

    gExclusiveAny.store(anyValid ? 1u : 0u, std::memory_order_relaxed);
    gSystemSequence = state.systemSequence;
    gTagSeed.store(state.tagSeed, std::memory_order_relaxed);
}
