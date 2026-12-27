#include "Translator.hpp"

#include "SysReg.hpp"
#include "X64Assembler.hpp"

#include <atomic>
#include <cstddef>
#include <cstring>

#if defined(_WIN32) && defined(__x86_64__)
#define DM2Q_TRANSLATOR 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Written by whichever core does the maintenance, read by the emitted code of all of them.
// A counter per page of code (pages share them by hash): a program that starts maps code all the time, and that must not make
// every other block on every core be compared with its code again.
static constexpr Types::U32 EPOCH_BITS = 14;
static std::atomic<Types::U32> pageEpochs[1u << EPOCH_BITS];

static_assert(sizeof(pageEpochs[0]) == sizeof(Types::U32), "emitted code reads an epoch as a plain word");

static std::atomic<Types::U32>& EpochOf(const void* location)
{
    const Types::U64 page = reinterpret_cast<Types::U64>(location) >> Types::PAGE_SHIFT;

    return pageEpochs[(page * 0x9E3779B97F4A7C15ull) >> (64u - EPOCH_BITS)];
}

void Translator::CodeChanged()
{
    for (std::atomic<Types::U32>& epoch : pageEpochs) epoch.fetch_add(1, std::memory_order_seq_cst);
}

void Translator::CodeChanged(const void* location)
{
    EpochOf(location).fetch_add(1, std::memory_order_seq_cst);
}

const Types::U32* Translator::CodeEpoch(const void* location)
{
    return reinterpret_cast<const Types::U32*>(&EpochOf(location));
}

#if defined(DM2Q_TRANSLATOR)

namespace
{
    using Decoder::Op;

    constexpr Types::U32 TABLE_BITS = 17;
    constexpr Types::U32 TABLE_ENTRIES = 1u << TABLE_BITS;
    constexpr Types::U32 TABLE_LIMIT = TABLE_ENTRIES / 4 * 3;
    constexpr Types::U32 HOT_ENTRIES = 1u << 16;
    constexpr Types::U64 CODE_BYTES = 48ull << 20;
    // Decoded instructions the helpers read, away from the code.
    constexpr Types::U64 DATA_BYTES = 16ull << 20;
    // More than any block can need, so the emitter never has to check for room.
    constexpr Types::U64 CODE_RESERVE = 64u << 10;
    constexpr Types::U64 DATA_RESERVE = 8u << 10;
    constexpr Types::U8 HOT_COUNT = 12;
    constexpr Types::U32 ZERO_REGISTER = 31;

    // block == null: the code there cannot be translated, as long as it starts with that word.
    struct Entry
    {
        const Types::U32* location;
        Translator::Block* block;
        Types::U32 word;
    };

    using namespace X64;

    // What the host flags hold after the instruction just emitted, so that a condition right after it can use them.
    enum class HostFlags
    {
        None,
        Subtract,
        Add,
        Logic
    };

    // rbx points into the middle of the general registers so that all of them are one displacement byte away.
    constexpr Types::I32 CORE_BIAS = 128;

    constexpr Types::I32 Field(std::size_t offset)
    {
        return static_cast<Types::I32>(offset) - CORE_BIAS;
    }

    constexpr Types::I32 OFFSET_PC = Field(offsetof(CpuState::Core, pc));
    constexpr Types::I32 OFFSET_FLAGS = Field(offsetof(CpuState::Core, flags));
    constexpr Types::I32 OFFSET_N = OFFSET_FLAGS + static_cast<Types::I32>(offsetof(CpuState::Flags, n));
    constexpr Types::I32 OFFSET_Z = OFFSET_FLAGS + static_cast<Types::I32>(offsetof(CpuState::Flags, z));
    constexpr Types::I32 OFFSET_C = OFFSET_FLAGS + static_cast<Types::I32>(offsetof(CpuState::Flags, c));
    constexpr Types::I32 OFFSET_V = OFFSET_FLAGS + static_cast<Types::I32>(offsetof(CpuState::Flags, v));
    constexpr Types::I32 OFFSET_BTYPE = Field(offsetof(CpuState::Core, btype));

    static_assert(offsetof(CpuState::Flags, c) + 1 == offsetof(CpuState::Flags, v), "the logical forms clear C and V with one store");

    // Emitted code keeps: rbx = core + CORE_BIAS, rbp = context, r12 = pc of the block's first instruction, r13d = instructions
    // completed before the block.
    class Emitter : public Assembler
    {
    public:
        Emitter(Types::U8* start, Types::U8 slot) : Assembler(start), stackSlot(slot) {}

        void SetCondition(Types::U32 condition, Types::I32 displacement) { Memory(0, false, 0x0Fu | ((0x90u | condition) << 8), 2, 0, RBX, displacement); }

        // [base + displacement], base being r12: the pc of the block's first instruction.
        void LeaPc(Types::U32 target, Types::I64 displacement, Types::U32 scratch)
        {
            if (displacement == static_cast<Types::I32>(displacement))
            {
                Memory(0, true, 0x8D, 1, target, R12, static_cast<Types::I32>(displacement));
                return;
            }

            MoveImmediate(scratch, static_cast<Types::U64>(displacement));
            // lea target, [r12 + scratch]
            Byte(0x48u | (((target >> 3) & 1u) << 2) | (((scratch >> 3) & 1u) << 1) | 1u);
            Byte(0x8D);
            Byte(0x04u | ((target & 7u) << 3));
            Byte(((scratch & 7u) << 3) | 4u);
        }

        // ---- guest registers
        static Types::I32 RegisterOffset(Types::U32 n) { return Field(offsetof(CpuState::Core, x) + 8u * n); }
        static Types::I32 VectorOffset(Types::U32 n) { return Field(offsetof(CpuState::Core, v) + 16u * n); }
        Types::I32 StackOffset() const { return Field(offsetof(CpuState::Core, sp) + 8u * stackSlot); }

        void Load(Types::U32 target, Types::U32 n, bool wide)
        {
            if (n >= ZERO_REGISTER) MoveImmediate(target, 0);
            else Memory(0, wide, 0x8B, 1, target, RBX, RegisterOffset(n));
        }

        void LoadOrStack(Types::U32 target, Types::U32 n, bool wide)
        {
            if (n == ZERO_REGISTER) Memory(0, wide, 0x8B, 1, target, RBX, StackOffset());
            else Load(target, n, wide);
        }

        // Always 64 bits: a 32-bit result already has the upper half clear in its host register.
        void Store(Types::U32 n, Types::U32 source)
        {
            if (n < ZERO_REGISTER) Memory(0, true, 0x89, 1, source, RBX, RegisterOffset(n));
        }

        void StoreOrStack(Types::U32 n, Types::U32 source)
        {
            if (n == ZERO_REGISTER) Memory(0, true, 0x89, 1, source, RBX, StackOffset());
            else Store(n, source);
        }

    private:
        Types::U8 stackSlot;
    };
}

struct Translator::Cache
{
    Translator::HelperSource helpers;
    bool parallel;
    Types::U8* memory;
    Types::U64 used;
    Types::U64 dataUsed;
    Types::U32 blocks;
    Types::U32 generation;
    // The common ways into and out of emitted code.
    Types::U32 (*enter)(CpuState::Core* core, Translator::Context* context, Types::U64 pc, const Types::U8* body);
    const Types::U8* leave;
    Types::U64 prologueBytes;
    Entry entries[TABLE_ENTRIES];
    Types::U8 hot[HOT_ENTRIES];
    alignas(64) Translator::Jump jumps[Translator::JUMP_ENTRIES];
};

namespace
{
    class BlockBuilder
    {
    public:
        BlockBuilder(Translator::Cache& owner, Translator::Block& target, Types::U8* start)
            : cache(owner), block(target), emit(start, target.stackSlot)
        {
        }

        // Fills the block and "words". block.count == 0: not even the first instruction can be translated. Returns the end of
        // the code.
        Types::U8* Build(const Types::U32* location, Types::U32 available, Types::U32* words)
        {
            const Types::U32 limit = available < Translator::MAX_INSTRUCTIONS ? available : Translator::MAX_INSTRUCTIONS;

            pageOffset = static_cast<Types::U32>(reinterpret_cast<Types::U64>(location) & Types::PAGE_MASK);

            // Entry from another block: may this one run now?
            block.entry = emit.cursor;
            emit.MoveImmediate(RAX, reinterpret_cast<Types::U64>(Translator::CodeEpoch(location)));
            emit.Memory(0, false, 0x8B, 1, RAX, RAX, 0);
            emit.Relative(false, 0x3B, 1, RAX, &block.epoch);
            LeaveIf(CC_NE);
            // The count is only known at the end.
            emit.Byte(0x41); emit.Byte(0x8D); emit.Byte(0x85); // lea eax, [r13 + count]
            Types::U8* countSite = emit.cursor;
            emit.Word(0);
            emit.Memory(0, false, 0x3B, 1, RAX, RBP, offsetof(Translator::Context, budget));
            LeaveIf(CC_A);
            emit.Memory(0, true, 0x8B, 1, RAX, RBP, offsetof(Translator::Context, signals));
            emit.Memory(0, false, 0x8B, 1, RAX, RAX, 0);
            emit.Memory(0, false, 0x85, 1, RAX, RBP, offsetof(Translator::Context, signalMask));
            LeaveIf(CC_NE);
            block.body = emit.cursor;

            Types::U32 count = 0;
            bool ended = false;

            while (count < limit && !ended)
            {
                Types::U32 word = 0;

                std::memcpy(&word, location + count, 4);

                Decoder::Instruction instruction;

                if (!Types::IsOk(Decoder::Decode(word, instruction))) break;

                const HostFlags before = flags;

                flags = HostFlags::None;
                index = count;

                const Outcome outcome = Translate(instruction, before);

                if (outcome == Outcome::Refused) break;

                words[count] = word;
                count = count + 1;
                ended = outcome == Outcome::Ended;
            }

            block.count = count;

            if (count == 0) return emit.cursor;

            std::memcpy(countSite, &count, 4);

            if (!ended)
            {
                // The next instruction is the interpreter's, or the page or the block is full.
                const bool inPage = pageOffset + count * 4u < Types::PAGE_SIZE;

                if (count == Translator::MAX_INSTRUCTIONS && inPage)
                {
                    FinishInPage(count, Types::I64(count) * 4);
                }
                else
                {
                    emit.LeaPc(RAX, Types::I64(count) * 4, RCX);
                    Finish(count, !inPage);
                }
            }

            FinishStops();

            return emit.cursor;
        }

    private:
        enum class Outcome
        {
            Next,
            Ended,
            Refused
        };

        struct Stop
        {
            Types::U8* jump;
            Types::U32 index;
        };

        static constexpr Types::U32 MAX_STOPS = Translator::MAX_INSTRUCTIONS * 8;

        Translator::Cache& cache;
        Translator::Block& block;
        Emitter emit;
        HostFlags flags = HostFlags::None;
        Types::U32 index = 0;
        Types::U32 pageOffset = 0;
        Stop stops[MAX_STOPS];
        Types::U32 stopCount = 0;

        // jcc to the common way out, which stores r12 as the next pc and returns r13d.
        void LeaveIf(Types::U32 condition) { Emitter::Patch(emit.Jump(condition), cache.leave); }

        // rax = the next pc, after "count" instructions of this block. Goes on to the block there when the jump table has it.
        void Finish(Types::U32 count, bool follow = true)
        {
            emit.LeaPc(RCX, Types::I64(count - 1u) * 4, RDX);
            emit.Memory(0, true, 0x89, 1, RCX, RBP, offsetof(Translator::Context, lastPc));
            emit.Registers(false, 0x83, 1, 0, R13);
            emit.Byte(count);
            emit.MoveRegister(true, R12, RAX);

            if (follow)
            {
                // rcx = JumpIndex(pc) * sizeof(Jump)
                emit.MoveRegister(true, RCX, RAX);
                emit.ShiftImmediate(true, 5, RCX, 2);
                emit.MoveRegister(false, RDX, RCX);
                emit.ShiftImmediate(false, 5, RDX, Translator::JUMP_FOLD_SHIFT);
                emit.Arithmetic(false, 6, RCX, RDX);
                emit.ArithmeticImmediate(false, 4, RCX, Translator::JUMP_ENTRIES - 1u, RDX);
                emit.ShiftImmediate(false, 4, RCX, 5);
                emit.Memory(0, true, 0x03, 1, RCX, RBP, offsetof(Translator::Context, jumps));
                emit.Memory(0, true, 0x39, 1, RAX, RCX, offsetof(Translator::Jump, pc));
                LeaveIf(CC_NE);
                emit.Memory(0, true, 0x8B, 1, RAX, RBP, offsetof(Translator::Context, jumpWord));
                emit.Memory(0, true, 0x39, 1, RAX, RCX, offsetof(Translator::Jump, word));
                LeaveIf(CC_NE);
                emit.Memory(0, false, 0xFF, 1, 4, RCX, offsetof(Translator::Jump, entry)); // jmp [rcx + entry]
                return;
            }

            LeaveIf(CC_ALWAYS);
        }

        // The same for a target "displacement" bytes from the block's first instruction, in the same page. The jump goes on to
        // the next lines, which report it, until Link gives it a block to go to.
        void FinishInPage(Types::U32 count, Types::I64 displacement)
        {
            emit.LeaPc(RCX, Types::I64(count - 1u) * 4, RDX);
            emit.Memory(0, true, 0x89, 1, RCX, RBP, offsetof(Translator::Context, lastPc));
            emit.Registers(false, 0x83, 1, 0, R13);
            emit.Byte(count);
            emit.LeaPc(R12, displacement, RCX);

            Types::U8* site = emit.Jump(CC_ALWAYS);

            emit.MoveImmediate(RAX, reinterpret_cast<Types::U64>(site));
            emit.Memory(0, true, 0x89, 1, RAX, RBP, offsetof(Translator::Context, linkSite));
            LeaveIf(CC_ALWAYS);
        }

        // When the condition holds, leaves the block before the current instruction.
        void StopIf(Types::U32 condition)
        {
            stops[stopCount++] = {emit.Jump(condition), index};
        }

        void FinishStops()
        {
            Types::U8* common[Translator::MAX_INSTRUCTIONS];
            Types::U32 commonCount = 0;

            for (Types::U32 stop = 0; stop < stopCount;)
            {
                const Types::U32 at = stops[stop].index;
                const Types::U8* here = emit.cursor;

                for (; stop < stopCount && stops[stop].index == at; ++stop) Emitter::Patch(stops[stop].jump, here);

                if (at == 0)
                {
                    MarkStopped();
                    LeaveIf(CC_ALWAYS);
                    continue;
                }

                emit.MoveImmediate(RCX, at);
                common[commonCount++] = emit.Jump(CC_ALWAYS);
            }

            if (commonCount == 0) return;

            for (Types::U32 jump = 0; jump < commonCount; ++jump) Emitter::Patch(common[jump], emit.cursor);

            // rcx = instructions of this block that completed.
            emit.Byte(0x4D); emit.Byte(0x8D); emit.Byte(0x24); emit.Byte(0x8C); // lea r12, [r12 + rcx*4]
            emit.Memory(0, true, 0x8D, 1, RAX, R12, -4);
            emit.Memory(0, true, 0x89, 1, RAX, RBP, offsetof(Translator::Context, lastPc));
            emit.Registers(false, 0x01, 1, RCX, R13);
            MarkStopped();
            LeaveIf(CC_ALWAYS);
        }

        void MarkStopped()
        {
            emit.Memory(0, false, 0xC7, 1, 0, RBP, offsetof(Translator::Context, stopped));
            emit.Word(1);
        }

        // ---- flags
        void KeepArithmeticFlags(bool subtract)
        {
            emit.SetCondition(CC_S, OFFSET_N);
            emit.SetCondition(CC_E, OFFSET_Z);
            emit.SetCondition(subtract ? CC_AE : CC_B, OFFSET_C);
            emit.SetCondition(CC_O, OFFSET_V);
            flags = subtract ? HostFlags::Subtract : HostFlags::Add;
        }

        void KeepLogicalFlags()
        {
            emit.SetCondition(CC_S, OFFSET_N);
            emit.SetCondition(CC_E, OFFSET_Z);
            // mov word [c], 0 clears C and V
            emit.Memory(0x66, false, 0xC7, 1, 0, RBX, OFFSET_C);
            emit.Byte(0);
            emit.Byte(0);
            flags = HostFlags::Logic;
        }

        static Types::U32 DirectCondition(Types::U32 condition, HostFlags held)
        {
            static constexpr Types::U32 AFTER_SUBTRACT[16] = {CC_E, CC_NE, CC_AE, CC_B, CC_S, CC_NS, CC_O, CC_NO,
                                                              CC_A, CC_BE, CC_GE, CC_L, CC_G, CC_LE, CC_ALWAYS, CC_ALWAYS};
            static constexpr Types::U32 AFTER_ADD[16] = {CC_E, CC_NE, CC_B, CC_AE, CC_S, CC_NS, CC_O, CC_NO,
                                                         CC_NEVER, CC_NEVER, CC_GE, CC_L, CC_G, CC_LE, CC_ALWAYS, CC_ALWAYS};
            static constexpr Types::U32 AFTER_LOGIC[16] = {CC_E, CC_NE, CC_NEVER, CC_NEVER, CC_S, CC_NS, CC_NEVER, CC_NEVER,
                                                           CC_NEVER, CC_NEVER, CC_NS, CC_S, CC_G, CC_LE, CC_ALWAYS, CC_ALWAYS};

            if (held == HostFlags::Subtract) return AFTER_SUBTRACT[condition & 15u];
            if (held == HostFlags::Add) return AFTER_ADD[condition & 15u];
            if (held == HostFlags::Logic) return AFTER_LOGIC[condition & 15u];

            return CC_NEVER;
        }

        // Emits what is needed for the guest condition to be the returned host condition. Uses r10.
        Types::U32 Test(Types::U32 condition, HostFlags held)
        {
            const Types::U32 direct = DirectCondition(condition, held);

            if (direct != CC_NEVER) return direct;

            const Types::U32 code = condition & 15u;
            const bool inverted = (code & 1u) != 0;

            switch (code >> 1)
            {
                case 0: CompareZero(OFFSET_Z); return inverted ? CC_E : CC_NE;
                case 1: CompareZero(OFFSET_C); return inverted ? CC_E : CC_NE;
                case 2: CompareZero(OFFSET_N); return inverted ? CC_E : CC_NE;
                case 3: CompareZero(OFFSET_V); return inverted ? CC_E : CC_NE;
                case 4:
                    // C and not Z: with both 0 or 1, C above Z.
                    LoadByte(R10, OFFSET_C);
                    emit.Memory(0, false, 0x3A, 1, R10, RBX, OFFSET_Z);
                    return inverted ? CC_BE : CC_A;
                case 5:
                    LoadByte(R10, OFFSET_N);
                    emit.Memory(0, false, 0x3A, 1, R10, RBX, OFFSET_V);
                    return inverted ? CC_NE : CC_E;
                case 6:
                    LoadByte(R10, OFFSET_N);
                    emit.Memory(0, false, 0x32, 1, R10, RBX, OFFSET_V);
                    emit.Memory(0, false, 0x0A, 1, R10, RBX, OFFSET_Z);
                    return inverted ? CC_NE : CC_E;
                default: return CC_ALWAYS;
            }
        }

        void CompareZero(Types::I32 offset)
        {
            emit.Memory(0, false, 0x80, 1, 7, RBX, offset);
            emit.Byte(0);
        }

        void LoadByte(Types::U32 target, Types::I32 offset) { emit.Memory(0, false, 0xB60F, 2, target, RBX, offset); }

        // ---- operands
        void Shift(Types::U32 target, Decoder::ShiftType type, Types::U32 amount, bool wide)
        {
            static constexpr Types::U32 EXTENSION[4] = {4, 5, 7, 1};

            emit.ShiftImmediate(wide, EXTENSION[static_cast<Types::U32>(type) & 3u], target, amount % (wide ? 64u : 32u));
        }

        void LoadExtended(Types::U32 target, Types::U32 n, Decoder::ExtendType type, Types::U32 amount)
        {
            if (n >= ZERO_REGISTER)
            {
                emit.MoveImmediate(target, 0);
                return;
            }

            const Types::I32 offset = Emitter::RegisterOffset(n);

            switch (type)
            {
                case Decoder::ExtendType::Uxtb: emit.Memory(0, false, 0xB60F, 2, target, RBX, offset); break;
                case Decoder::ExtendType::Uxth: emit.Memory(0, false, 0xB70F, 2, target, RBX, offset); break;
                case Decoder::ExtendType::Uxtw: emit.Memory(0, false, 0x8B, 1, target, RBX, offset); break;
                case Decoder::ExtendType::Sxtb: emit.Memory(0, true, 0xBE0F, 2, target, RBX, offset); break;
                case Decoder::ExtendType::Sxth: emit.Memory(0, true, 0xBF0F, 2, target, RBX, offset); break;
                case Decoder::ExtendType::Sxtw: emit.Memory(0, true, 0x63, 1, target, RBX, offset); break;
                default: emit.Memory(0, true, 0x8B, 1, target, RBX, offset); break;
            }

            emit.ShiftImmediate(true, 4, target, amount & 63u);
        }

        const Decoder::Instruction* Keep(const Decoder::Instruction& instruction)
        {
            Decoder::Instruction* kept = reinterpret_cast<Decoder::Instruction*>(cache.memory + CODE_BYTES + cache.dataUsed);

            *kept = instruction;
            cache.dataUsed += sizeof(Decoder::Instruction);

            return kept;
        }

        // An instruction that only changes registers, done by the interpreter's own code.
        void CallHelper(const Decoder::Instruction& instruction)
        {
            emit.Memory(0, true, 0x8D, 1, RCX, RBX, -CORE_BIAS);
            emit.MoveImmediate(RDX, reinterpret_cast<Types::U64>(Keep(instruction)));
            emit.LeaPc(R8, Types::I64(index) * 4, RAX);
            emit.MoveImmediate(RAX, reinterpret_cast<Types::U64>(cache.helpers(instruction.op)));
            emit.Byte(0xFF); emit.Byte(0xD0);
            emit.Registers(false, 0x85, 1, RAX, RAX);
            StopIf(CC_E);
        }

        // ---- memory
        // rax = guest address with its tag stripped, as Mmu::StripTag does: the top byte copies bit 55.
        void StripTag()
        {
            emit.ShiftImmediate(true, 4, RAX, 8);
            emit.ShiftImmediate(true, 7, RAX, 8);
        }

        // rax: guest address -> host address, for "length" bytes. Leaves the block when the fast table cannot answer. Uses rcx, rdx.
        void Resolve(bool write, Types::U32 length)
        {
            StripTag();
            emit.MoveRegister(true, RCX, RAX);
            emit.ShiftImmediate(true, 5, RCX, Types::PAGE_SHIFT);
            emit.MoveRegister(true, RDX, RCX);
            emit.ShiftImmediate(true, 5, RDX, Mmu::FAST_HASH_SHIFT);
            emit.Arithmetic(false, 6, RDX, RCX);
            emit.ArithmeticImmediate(false, 4, RDX, Mmu::FAST_SLOT_MASK, R8);
            emit.ShiftImmediate(false, 4, RDX, 5);
            emit.Memory(0, true, 0x03, 1, RDX, RBP, write ? offsetof(Translator::Context, writeEntries) : offsetof(Translator::Context, readEntries));
            emit.Memory(0, true, 0x39, 1, RCX, RDX, offsetof(Mmu::FastEntry, page));
            StopIf(CC_NE);
            emit.Memory(0, true, 0x8B, 1, RCX, RBP, write ? offsetof(Translator::Context, writeWord) : offsetof(Translator::Context, readWord));
            emit.Memory(0, true, 0x39, 1, RCX, RDX, offsetof(Mmu::FastEntry, context));
            StopIf(CC_NE);

            if (length > 1)
            {
                emit.MoveRegister(false, RCX, RAX);
                emit.ArithmeticImmediate(false, 4, RCX, Types::PAGE_MASK, R8);
                emit.ArithmeticImmediate(false, 7, RCX, Types::PAGE_SIZE - length, R8);
                StopIf(CC_A);
            }

            emit.Memory(0, true, 0x03, 1, RAX, RDX, offsetof(Mmu::FastEntry, hostDelta));
        }

        // rax = the address the instruction accesses. A base that is written back is written by WriteBack, after the access.
        void Address(const Decoder::Instruction& instruction)
        {
            const Types::I64 immediate = instruction.immediate;

            if (instruction.indexMode == Decoder::IndexMode::Literal)
            {
                emit.LeaPc(RAX, Types::I64(index) * 4 + immediate, RCX);
                return;
            }

            emit.LoadOrStack(RAX, instruction.rn, true);

            if (instruction.indexMode == Decoder::IndexMode::RegisterOffset)
            {
                LoadExtended(RCX, instruction.rm, instruction.extendType, instruction.shiftAmount);
                emit.Arithmetic(true, 0, RAX, RCX);
                return;
            }

            if (instruction.indexMode != Decoder::IndexMode::PostIndex && immediate != 0)
            {
                emit.ArithmeticImmediate(true, 0, RAX, static_cast<Types::U64>(immediate), RCX);
            }
        }

        void WriteBack(const Decoder::Instruction& instruction)
        {
            if (instruction.indexMode != Decoder::IndexMode::PostIndex && instruction.indexMode != Decoder::IndexMode::PreIndex) return;

            emit.LoadOrStack(RCX, instruction.rn, true);
            emit.ArithmeticImmediate(true, 0, RCX, static_cast<Types::U64>(instruction.immediate), RDX);
            emit.StoreOrStack(instruction.rn, RCX);
        }

        static Types::U32 AccessBytes(const Decoder::Instruction& instruction)
        {
            if (instruction.accessSize == 0) return instruction.is64Bit ? 8u : 4u;

            return instruction.accessSize;
        }

        void HostLoad(Types::U32 target, Types::U32 bytes, Types::I32 displacement)
        {
            if (bytes == 1) emit.Memory(0, false, 0xB60F, 2, target, RAX, displacement);
            else if (bytes == 2) emit.Memory(0, false, 0xB70F, 2, target, RAX, displacement);
            else emit.Memory(0, bytes == 8, 0x8B, 1, target, RAX, displacement);
        }

        void HostLoadSigned(Types::U32 target, Types::U32 bytes, bool wide, Types::I32 displacement)
        {
            if (bytes == 1) emit.Memory(0, wide, 0xBE0F, 2, target, RAX, displacement);
            else if (bytes == 2) emit.Memory(0, wide, 0xBF0F, 2, target, RAX, displacement);
            else if (bytes == 4 && wide) emit.Memory(0, true, 0x63, 1, target, RAX, displacement);
            else emit.Memory(0, bytes == 8, 0x8B, 1, target, RAX, displacement);
        }

        void HostStore(Types::U32 source, Types::U32 bytes, Types::I32 displacement)
        {
            if (bytes == 1) emit.Memory(0, false, 0x88, 1, source, RAX, displacement, true);
            else if (bytes == 2) emit.Memory(0x66, false, 0x89, 1, source, RAX, displacement);
            else emit.Memory(0, bytes == 8, 0x89, 1, source, RAX, displacement);
        }

        static bool PlainSize(Types::U32 bytes) { return bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8; }

        // Loading into, or storing from, the base register with write-back is unpredictable: leave it to the interpreter.
        static bool WritesBackOver(const Decoder::Instruction& instruction, Types::U32 reg)
        {
            if (instruction.indexMode != Decoder::IndexMode::PostIndex && instruction.indexMode != Decoder::IndexMode::PreIndex) return false;

            return instruction.rn != ZERO_REGISTER && instruction.rn == reg;
        }

        Outcome LoadOne(const Decoder::Instruction& instruction, bool isSigned)
        {
            const Types::U32 bytes = AccessBytes(instruction);

            if (!PlainSize(bytes) || WritesBackOver(instruction, instruction.rd)) return Outcome::Refused;

            Address(instruction);
            Resolve(false, bytes);

            const bool wide = instruction.op == Op::Ldursw || instruction.op == Op::LdrswLiteral || instruction.is64Bit;

            if (isSigned) HostLoadSigned(RAX, bytes, wide, 0);
            else HostLoad(RAX, bytes, 0);

            emit.Store(instruction.rd, RAX);
            WriteBack(instruction);

            return Outcome::Next;
        }

        Outcome StoreOne(const Decoder::Instruction& instruction)
        {
            const Types::U32 bytes = AccessBytes(instruction);

            if (!PlainSize(bytes) || WritesBackOver(instruction, instruction.rd)) return Outcome::Refused;

            block.stores = true;
            Address(instruction);
            Resolve(true, bytes);
            emit.Load(RCX, instruction.rd, true);
            HostStore(RCX, bytes, 0);
            WriteBack(instruction);

            if (cache.parallel && instruction.release) Fence();

            return Outcome::Next;
        }

        void Fence()
        {
            emit.Byte(0x0F); emit.Byte(0xAE); emit.Byte(0xF0);
        }

        Outcome Pair(const Decoder::Instruction& instruction)
        {
            const Types::U32 bytes = AccessBytes(instruction);
            const bool store = instruction.op == Op::Stp;

            if ((bytes != 4 && bytes != 8) || WritesBackOver(instruction, instruction.rd) || WritesBackOver(instruction, instruction.rt2)) return Outcome::Refused;

            if (store) block.stores = true;

            Address(instruction);
            Resolve(store, bytes * 2);

            const Types::I32 second = static_cast<Types::I32>(bytes);

            if (store)
            {
                emit.Load(RCX, instruction.rd, true);
                emit.Load(RDX, instruction.rt2, true);
                HostStore(RCX, bytes, 0);
                HostStore(RDX, bytes, second);
            }
            else
            {
                if (instruction.op == Op::Ldpsw)
                {
                    HostLoadSigned(RCX, 4, true, 0);
                    HostLoadSigned(RDX, 4, true, 4);
                }
                else
                {
                    HostLoad(RCX, bytes, 0);
                    HostLoad(RDX, bytes, second);
                }

                emit.Store(instruction.rd, RCX);
                emit.Store(instruction.rt2, RDX);
            }

            WriteBack(instruction);

            return Outcome::Next;
        }

        // movups xmm, [base + displacement] / movups [base + displacement], xmm
        void VectorMove(bool store, Types::U32 xmm, Types::U32 base, Types::I32 displacement)
        {
            emit.Memory(0, false, store ? 0x110Fu : 0x100Fu, 2, xmm, base, displacement);
        }

        void VectorAccess(bool store, Types::U32 n, Types::U32 bytes, Types::I32 displacement)
        {
            const Types::I32 offset = Emitter::VectorOffset(n);

            if (bytes == 16)
            {
                VectorMove(false, 0, store ? static_cast<Types::U32>(RBX) : static_cast<Types::U32>(RAX), store ? offset : displacement);
                VectorMove(true, 0, store ? static_cast<Types::U32>(RAX) : static_cast<Types::U32>(RBX), store ? displacement : offset);
                return;
            }

            if (store)
            {
                emit.Memory(0, true, 0x8B, 1, RCX, RBX, offset);
                HostStore(RCX, bytes, displacement);
                return;
            }

            HostLoad(RCX, bytes, displacement);
            // movq xmm0, rcx clears the upper half
            emit.Registers(true, 0x6E0F, 2, 0, RCX, 0x66);
            VectorMove(true, 0, RBX, offset);
        }

        Outcome VectorOne(const Decoder::Instruction& instruction)
        {
            const Types::U32 bytes = AccessBytes(instruction);
            const bool store = instruction.op == Op::FpStr;

            if (!PlainSize(bytes) && bytes != 16) return Outcome::Refused;
            if (store) block.stores = true;

            Address(instruction);
            Resolve(store, bytes);
            VectorAccess(store, instruction.rd, bytes, 0);
            WriteBack(instruction);

            return Outcome::Next;
        }

        Outcome VectorPair(const Decoder::Instruction& instruction)
        {
            const Types::U32 bytes = AccessBytes(instruction);
            const bool store = instruction.op == Op::FpStp;

            if (bytes != 4 && bytes != 8 && bytes != 16) return Outcome::Refused;
            if (store) block.stores = true;

            Address(instruction);
            Resolve(store, bytes * 2);
            VectorAccess(store, instruction.rd, bytes, 0);
            VectorAccess(store, instruction.rt2, bytes, static_cast<Types::I32>(bytes));
            WriteBack(instruction);

            return Outcome::Next;
        }

        // CAS, SWP and LDADD of words and doublewords, with the host's own atomics.
        Outcome Atomic(const Decoder::Instruction& instruction)
        {
            const Types::U32 bytes = AccessBytes(instruction);
            const bool wide = bytes == 8;

            if (bytes != 4 && bytes != 8) return Outcome::Refused;

            block.stores = true;
            emit.LoadOrStack(RAX, instruction.rn, true);
            emit.Registers(false, 0xF7, 1, 0, RAX); // test eax, bytes - 1
            emit.Word(bytes - 1u);
            StopIf(CC_NE);
            Resolve(true, bytes);
            emit.MoveRegister(true, R9, RAX);
            emit.Load(RCX, instruction.op == Op::Cas ? instruction.rd : instruction.rm, wide);

            if (instruction.op == Op::Cas)
            {
                emit.Load(RAX, instruction.rm, wide);
                emit.Memory(0xF0, wide, 0xB10F, 2, RCX, R9, 0);
                // On a match a 32-bit exchange leaves the register alone, and the load had cleared the upper half.
                emit.Store(instruction.rm, RAX);
            }
            else
            {
                if (instruction.op == Op::Swp) emit.Memory(0, wide, 0x87, 1, RCX, R9, 0);
                else emit.Memory(0xF0, wide, 0xC10F, 2, RCX, R9, 0);

                emit.Store(instruction.rd, RCX);
            }

            return Outcome::Next;
        }

        // DC ZVA: 64 bytes, wherever in them the address points.
        Outcome ZeroLine(const Decoder::Instruction& instruction)
        {
            block.stores = true;
            emit.Load(RAX, instruction.rd, true);
            emit.ArithmeticImmediate(true, 4, RAX, ~Types::U64(63), RCX);
            Resolve(true, 64);
            emit.Byte(0x0F); emit.Byte(0x57); emit.Byte(0xC0); // xorps xmm0, xmm0
            for (Types::I32 offset = 0; offset < 64; offset += 16) VectorMove(true, 0, RAX, offset);

            return Outcome::Next;
        }

        // ---- data processing
        Outcome AddSubtract(const Decoder::Instruction& instruction, bool subtract, bool setsFlags, bool stackTarget)
        {
            const bool wide = instruction.is64Bit;

            // rax = left, rcx = right, both loaded
            emit.Arithmetic(wide, subtract ? 5 : 0, RAX, RCX);

            if (setsFlags) KeepArithmeticFlags(subtract);

            if (stackTarget) emit.StoreOrStack(instruction.rd, RAX);
            else emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome AddSubtractImmediate(const Decoder::Instruction& instruction, bool subtract, bool setsFlags)
        {
            const bool wide = instruction.is64Bit;

            emit.LoadOrStack(RAX, instruction.rn, wide);
            emit.ArithmeticImmediate(wide, subtract ? 5 : 0, RAX, static_cast<Types::U64>(instruction.immediate), RCX);

            if (setsFlags)
            {
                KeepArithmeticFlags(subtract);
                emit.Store(instruction.rd, RAX);
            }
            else
            {
                emit.StoreOrStack(instruction.rd, RAX);
            }

            return Outcome::Next;
        }

        Outcome LogicalImmediate(const Decoder::Instruction& instruction, Types::U32 group, bool setsFlags)
        {
            const bool wide = instruction.is64Bit;

            emit.Load(RAX, instruction.rn, wide);
            emit.ArithmeticImmediate(wide, group, RAX, static_cast<Types::U64>(instruction.immediate), RCX);

            if (setsFlags)
            {
                KeepLogicalFlags();
                emit.Store(instruction.rd, RAX);
            }
            else
            {
                emit.StoreOrStack(instruction.rd, RAX);
            }

            return Outcome::Next;
        }

        Outcome LogicalShifted(const Decoder::Instruction& instruction, Types::U32 group, bool invert, bool setsFlags)
        {
            const bool wide = instruction.is64Bit;

            // mov rd, rm
            if (group == 1 && !invert && instruction.rn == ZERO_REGISTER)
            {
                emit.Load(RAX, instruction.rm, wide);
                Shift(RAX, instruction.shiftType, instruction.shiftAmount, wide);
                emit.Store(instruction.rd, RAX);

                return Outcome::Next;
            }

            emit.Load(RAX, instruction.rn, wide);
            emit.Load(RCX, instruction.rm, wide);
            Shift(RCX, instruction.shiftType, instruction.shiftAmount, wide);
            if (invert) emit.Registers(wide, 0xF7, 1, 2, RCX);
            emit.Arithmetic(wide, group, RAX, RCX);
            if (setsFlags) KeepLogicalFlags();
            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome BitField(const Decoder::Instruction& instruction)
        {
            const bool wide = instruction.is64Bit;
            const Types::U32 width = wide ? 64 : 32;
            const Types::U32 rotation = (instruction.raw >> 16) & (width - 1);
            const Types::U32 top = (instruction.raw >> 10) & (width - 1);

            if (instruction.op != Op::Bfm)
            {
                const Types::U32 left = width - 1 - top;
                const Types::U32 right = top >= rotation ? left + rotation : rotation - top - 1;

                emit.Load(RAX, instruction.rn, wide);
                emit.ShiftImmediate(wide, 4, RAX, left);
                emit.ShiftImmediate(wide, instruction.op == Op::Sbfm ? 7 : 5, RAX, right);
                // mov eax, eax: with no shift at all the upper half was never touched, but the load already cleared it.
                emit.Store(instruction.rd, RAX);

                return Outcome::Next;
            }

            const Types::U32 length = top >= rotation ? top - rotation + 1 : top + 1;
            const Types::U32 position = top >= rotation ? 0 : width - rotation;
            const Types::U64 ones = length >= 64 ? ~Types::U64(0) : (Types::U64(1) << length) - 1;
            const Types::U64 widthMask = wide ? ~Types::U64(0) : 0xFFFFFFFFull;

            emit.Load(RCX, instruction.rn, wide);
            if (top >= rotation) emit.ShiftImmediate(wide, 5, RCX, rotation);
            emit.ArithmeticImmediate(wide, 4, RCX, ones & widthMask, R8);
            emit.ShiftImmediate(wide, 4, RCX, position);
            emit.Load(RAX, instruction.rd, wide);
            emit.ArithmeticImmediate(wide, 4, RAX, ~(ones << position) & widthMask, R8);
            emit.Arithmetic(wide, 1, RAX, RCX);
            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome Select(const Decoder::Instruction& instruction, HostFlags held)
        {
            const bool wide = instruction.is64Bit;

            // Nothing here may disturb the host flags before Test has read them: not leaves them alone, and so does lea.
            emit.Load(RAX, instruction.rm, wide);
            if (instruction.op == Op::Csinv || instruction.op == Op::Csneg) emit.Registers(wide, 0xF7, 1, 2, RAX);
            if (instruction.op == Op::Csinc || instruction.op == Op::Csneg) emit.Memory(0, wide, 0x8D, 1, RAX, RAX, 1);
            emit.Load(RCX, instruction.rn, wide);

            const Types::U32 condition = Test(instruction.condition, held);

            if (condition == CC_ALWAYS) emit.MoveRegister(wide, RAX, RCX);
            else emit.Registers(wide, 0x0Fu | ((0x40u | condition) << 8), 2, RAX, RCX);

            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome ConditionalCompare(const Decoder::Instruction& instruction, HostFlags held)
        {
            const bool wide = instruction.is64Bit;
            const bool subtract = instruction.op == Op::CcmpImm || instruction.op == Op::CcmpReg;
            const bool immediate = instruction.op == Op::CcmpImm || instruction.op == Op::CcmnImm;

            emit.Load(RAX, instruction.rn, wide);
            if (immediate) emit.MoveImmediate(RCX, static_cast<Types::U64>(instruction.immediate));
            else emit.Load(RCX, instruction.rm, wide);

            const Types::U32 condition = Test(instruction.condition, held);
            Types::U8* skip = condition == CC_ALWAYS ? nullptr : emit.Jump(condition ^ 1u);

            emit.Arithmetic(wide, subtract ? 5 : 0, RAX, RCX);
            KeepArithmeticFlags(subtract);
            // Two ways lead out of here, with different host flags.
            flags = HostFlags::None;

            if (skip == nullptr) return Outcome::Next;

            Types::U8* done = emit.Jump(CC_ALWAYS);

            Emitter::Patch(skip, emit.cursor);
            emit.Memory(0, false, 0xC7, 1, 0, RBX, OFFSET_FLAGS);
            emit.Byte((instruction.nzcv >> 3) & 1u);
            emit.Byte((instruction.nzcv >> 2) & 1u);
            emit.Byte((instruction.nzcv >> 1) & 1u);
            emit.Byte(instruction.nzcv & 1u);
            Emitter::Patch(done, emit.cursor);

            return Outcome::Next;
        }

        Outcome Carry(const Decoder::Instruction& instruction)
        {
            const bool wide = instruction.is64Bit;
            const bool subtract = instruction.op == Op::Sbc || instruction.op == Op::Sbcs;

            emit.Load(RAX, instruction.rn, wide);
            emit.Load(RCX, instruction.rm, wide);
            // cmp byte [c], 1 sets the host carry when C is clear, which is the borrow SBB wants; ADC wants the opposite.
            emit.Memory(0, false, 0x80, 1, 7, RBX, OFFSET_C);
            emit.Byte(1);
            if (!subtract) emit.Byte(0xF5); // cmc
            emit.Arithmetic(wide, subtract ? 3 : 2, RAX, RCX);

            if (instruction.op == Op::Adcs || instruction.op == Op::Sbcs)
            {
                KeepArithmeticFlags(subtract);
                // Zero and carry of a chained operation are those of the operation, so the direct conditions still hold.
            }

            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome Multiply(const Decoder::Instruction& instruction)
        {
            const bool longForm = instruction.op != Op::Madd && instruction.op != Op::Msub;
            const bool isSigned = instruction.op == Op::Smaddl || instruction.op == Op::Smsubl;
            const bool subtract = instruction.op == Op::Msub || instruction.op == Op::Smsubl || instruction.op == Op::Umsubl;
            const bool wide = longForm || instruction.is64Bit;

            if (longForm)
            {
                LoadExtended(RAX, instruction.rn, isSigned ? Decoder::ExtendType::Sxtw : Decoder::ExtendType::Uxtw, 0);
                LoadExtended(RCX, instruction.rm, isSigned ? Decoder::ExtendType::Sxtw : Decoder::ExtendType::Uxtw, 0);
            }
            else
            {
                emit.Load(RAX, instruction.rn, wide);
                emit.Load(RCX, instruction.rm, wide);
            }

            emit.Registers(wide, 0xAF0F, 2, RAX, RCX); // imul rax, rcx

            if (instruction.ra >= ZERO_REGISTER && !subtract)
            {
                emit.Store(instruction.rd, RAX);
                return Outcome::Next;
            }

            emit.Load(RCX, instruction.ra, wide);
            emit.Arithmetic(wide, subtract ? 5 : 0, RCX, RAX);
            emit.Store(instruction.rd, RCX);

            return Outcome::Next;
        }

        Outcome MultiplyHigh(const Decoder::Instruction& instruction)
        {
            emit.Load(RAX, instruction.rn, true);
            emit.Load(RCX, instruction.rm, true);
            emit.Registers(true, 0xF7, 1, instruction.op == Op::Smulh ? 5 : 4, RCX);
            emit.Store(instruction.rd, RDX);

            return Outcome::Next;
        }

        Outcome Divide(const Decoder::Instruction& instruction)
        {
            const bool wide = instruction.is64Bit;
            const bool isSigned = instruction.op == Op::Sdiv;

            emit.Load(RCX, instruction.rm, wide);
            emit.Load(RAX, instruction.rn, wide);
            emit.MoveImmediate(RDX, 0);

            // Dividing by zero gives zero, and the most negative number by -1 gives itself: neither may reach the host division.
            emit.Registers(wide, 0x85, 1, RCX, RCX);
            Types::U8* zero = emit.Jump(CC_E);
            Types::U8* negate = nullptr;

            if (isSigned)
            {
                emit.ArithmeticImmediate(wide, 7, RCX, ~Types::U64(0), R8);
                negate = emit.Jump(CC_E);
                if (wide) emit.Byte(0x48);
                emit.Byte(0x99); // cqo / cdq
            }

            emit.Registers(wide, 0xF7, 1, isSigned ? 7 : 6, RCX);

            Types::U8* done = emit.Jump(CC_ALWAYS);
            Types::U8* doneNegate = nullptr;

            if (negate != nullptr)
            {
                Emitter::Patch(negate, emit.cursor);
                emit.Registers(wide, 0xF7, 1, 3, RAX);
                doneNegate = emit.Jump(CC_ALWAYS);
            }

            Emitter::Patch(zero, emit.cursor);
            emit.MoveImmediate(RAX, 0);
            Emitter::Patch(done, emit.cursor);
            if (doneNegate != nullptr) Emitter::Patch(doneNegate, emit.cursor);
            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome ShiftVariable(const Decoder::Instruction& instruction, Types::U32 extension)
        {
            const bool wide = instruction.is64Bit;

            emit.Load(RAX, instruction.rn, wide);
            emit.Load(RCX, instruction.rm, wide);
            emit.ShiftByCl(wide, extension, RAX);
            // A 32-bit shift by zero leaves the register alone, upper half included: the load had cleared it.
            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome Extract(const Decoder::Instruction& instruction)
        {
            const bool wide = instruction.is64Bit;
            const Types::U32 lsb = (instruction.raw >> 10) & (wide ? 63u : 31u);

            emit.Load(RAX, instruction.rm, wide);

            if (lsb != 0)
            {
                emit.Load(RCX, instruction.rn, wide);
                emit.Registers(wide, 0xAC0F, 2, RCX, RAX); // shrd rax, rcx, lsb
                emit.Byte(lsb);
            }

            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        // ---- vectors
        // Opcodes after the 0F escape, or after 0F 38 when they are above 0xFF.
        void Packed(Types::U32 opcode, Types::U32 target, Types::U32 source)
        {
            if (opcode > 0xFF) emit.Registers(false, 0x380Fu | ((opcode & 0xFFu) << 16), 3, target, source, 0x66);
            else emit.Registers(false, 0x0Fu | (opcode << 8), 2, target, source, 0x66);
        }

        static constexpr Types::U32 In38(Types::U32 opcode) { return 0x100u | opcode; }

        void PackedShift(Types::U32 opcode, Types::U32 extension, Types::U32 target, Types::U32 amount)
        {
            emit.Registers(false, 0x0Fu | (opcode << 8), 2, extension, target, 0x66);
            emit.Byte(amount);
        }

        void LoadVector(Types::U32 xmm, Types::U32 n) { VectorMove(false, xmm, RBX, Emitter::VectorOffset(n)); }

        // Stores a result; the 64-bit forms clear the upper half.
        void StoreVector(const Decoder::Instruction& instruction, Types::U32 xmm)
        {
            if (!instruction.is64Bit) KeepLowHalf(xmm);
            VectorMove(true, xmm, RBX, Emitter::VectorOffset(instruction.rd));
        }

        // movq xmm, xmm
        void KeepLowHalf(Types::U32 xmm) { emit.Registers(false, 0x7E0F, 2, xmm, xmm, 0xF3); }

        void AllOnes(Types::U32 xmm) { Packed(0x76, xmm, xmm); }
        void Clear(Types::U32 xmm) { Packed(0xEF, xmm, xmm); }

        void Invert(Types::U32 xmm, Types::U32 scratch)
        {
            AllOnes(scratch);
            Packed(0xEF, xmm, scratch);
        }

        // xmm = a constant of 128 bits. Uses rax.
        void Constant(Types::U32 xmm, Types::U32 scratch, Types::U64 low, Types::U64 high)
        {
            emit.MoveImmediate(RAX, low);
            emit.Registers(true, 0x6E0F, 2, xmm, RAX, 0x66);
            emit.MoveImmediate(RAX, high);
            emit.Registers(true, 0x6E0F, 2, scratch, RAX, 0x66);
            Packed(0x6C, xmm, scratch);
        }

        void StoreLanes(Types::U32 n, Types::U32 low, Types::U32 high)
        {
            emit.Memory(0, true, 0x89, 1, low, RBX, Emitter::VectorOffset(n));
            emit.Memory(0, true, 0x89, 1, high, RBX, Emitter::VectorOffset(n) + 8);
        }

        void LoadLane(Types::U32 target, Types::U32 n, Types::U32 bytes, Types::U32 lane)
        {
            const Types::I32 offset = Emitter::VectorOffset(n) + static_cast<Types::I32>(bytes * lane);

            if (bytes == 1) emit.Memory(0, false, 0xB60F, 2, target, RBX, offset);
            else if (bytes == 2) emit.Memory(0, false, 0xB70F, 2, target, RBX, offset);
            else emit.Memory(0, bytes == 8, 0x8B, 1, target, RBX, offset);
        }

        void StoreLane(Types::U32 source, Types::U32 n, Types::U32 bytes, Types::U32 lane)
        {
            const Types::I32 offset = Emitter::VectorOffset(n) + static_cast<Types::I32>(bytes * lane);

            if (bytes == 1) emit.Memory(0, false, 0x88, 1, source, RBX, offset, true);
            else if (bytes == 2) emit.Memory(0x66, false, 0x89, 1, source, RBX, offset);
            else emit.Memory(0, bytes == 8, 0x89, 1, source, RBX, offset);
        }

        static Types::U32 SizeIndex(Types::U32 bytes) { return bytes == 1 ? 0u : bytes == 2 ? 1u : bytes == 4 ? 2u : 3u; }

        // Every byte pair becomes one byte: the low halves of the words of xmm0 (then of xmm1), which hold no more than that.
        void PackPairs(const Decoder::Instruction& instruction)
        {
            Packed(0x67, 0, instruction.is64Bit ? 1u : 0u);
            StoreVector(instruction, 0);
        }

        // Structures of one register: LD1 and ST1 of one to four whole registers.
        Outcome VectorBlock(const Decoder::Instruction& instruction, bool store)
        {
            const Types::U32 registers = instruction.elementCount;
            const Types::U32 bytes = instruction.is64Bit ? 16u : 8u;
            const bool advances = instruction.indexMode == Decoder::IndexMode::PostIndex;

            if (registers == 0 || registers > 4) return Outcome::Refused;
            if (store) block.stores = true;

            emit.LoadOrStack(RAX, instruction.rn, true);
            Resolve(store, bytes * registers);

            for (Types::U32 index = 0; index < registers; ++index)
            {
                VectorAccess(store, (instruction.rd + index) & 31u, bytes, static_cast<Types::I32>(bytes * index));
            }

            if (!advances) return Outcome::Next;

            emit.LoadOrStack(RCX, instruction.rn, true);

            if (instruction.rm == ZERO_REGISTER)
            {
                emit.ArithmeticImmediate(true, 0, RCX, static_cast<Types::U64>(instruction.immediate), RDX);
            }
            else
            {
                emit.Load(RDX, instruction.rm, true);
                emit.Arithmetic(true, 0, RCX, RDX);
            }

            emit.StoreOrStack(instruction.rn, RCX);

            return Outcome::Next;
        }

        Outcome VectorLogical(const Decoder::Instruction& instruction)
        {
            LoadVector(0, instruction.rn);
            LoadVector(1, instruction.rm);

            switch (instruction.op)
            {
                case Op::AndVec: Packed(0xDB, 0, 1); break;
                case Op::OrrVec: Packed(0xEB, 0, 1); break;
                case Op::EorVec: Packed(0xEF, 0, 1); break;
                case Op::BicVec: Packed(0xDF, 1, 0); StoreVector(instruction, 1); return Outcome::Next;
                case Op::OrnVec: Invert(1, 2); Packed(0xEB, 0, 1); break;
                case Op::BslVec:
                    LoadVector(2, instruction.rd);
                    Packed(0xDB, 0, 2);
                    Packed(0xDF, 2, 1);
                    Packed(0xEB, 0, 2);
                    break;
                case Op::BitVec:
                    LoadVector(2, instruction.rd);
                    Packed(0xDB, 0, 1);
                    Packed(0xDF, 1, 2);
                    Packed(0xEB, 0, 1);
                    break;
                default: // BifVec
                    LoadVector(2, instruction.rd);
                    Packed(0xDB, 2, 1);
                    Packed(0xDF, 1, 0);
                    Packed(0xEB, 1, 2);
                    StoreVector(instruction, 1);
                    return Outcome::Next;
            }

            StoreVector(instruction, 0);

            return Outcome::Next;
        }

        // Lane by lane operations with a host instruction of the same meaning. "swap": it takes its operands the other way round.
        Outcome VectorLanes(const Decoder::Instruction& instruction, Types::U32 opcode, bool swap = false, bool invert = false)
        {
            if (opcode == 0) return Helped(instruction);

            LoadVector(0, swap ? instruction.rm : instruction.rn);
            LoadVector(1, swap ? instruction.rn : instruction.rm);
            Packed(opcode, 0, 1);
            if (invert) Invert(0, 1);
            StoreVector(instruction, 0);

            return Outcome::Next;
        }

        static Types::U32 Pick(Types::U32 bytes, Types::U32 b, Types::U32 h, Types::U32 s, Types::U32 d)
        {
            const Types::U32 opcodes[4] = {b, h, s, d};

            return opcodes[SizeIndex(bytes)];
        }

        // An unsigned comparison: the larger of the two is the first one, or is not the second.
        Outcome VectorUnsignedCompare(const Decoder::Instruction& instruction, bool orEqual)
        {
            const Types::U32 maximum = Pick(instruction.elementSize, 0xDE, In38(0x3E), In38(0x3F), 0);
            const Types::U32 equal = Pick(instruction.elementSize, 0x74, 0x75, 0x76, 0);

            if (maximum == 0) return Helped(instruction);

            LoadVector(0, instruction.rn);
            LoadVector(1, instruction.rm);
            emit.Registers(false, 0x100F, 2, 2, 0); // movups xmm2, xmm0
            Packed(maximum, 2, 1);
            Packed(equal, 2, orEqual ? 0u : 1u);
            if (!orEqual) Invert(2, 3);
            StoreVector(instruction, 2);

            return Outcome::Next;
        }

        Outcome VectorCompareZero(const Decoder::Instruction& instruction)
        {
            const Types::U32 equal = Pick(instruction.elementSize, 0x74, 0x75, 0x76, In38(0x29));
            const Types::U32 greater = Pick(instruction.elementSize, 0x64, 0x65, 0x66, In38(0x37));

            LoadVector(0, instruction.rn);
            Clear(1);

            switch (instruction.op)
            {
                case Op::CmeqZeroVec: Packed(equal, 0, 1); StoreVector(instruction, 0); break;
                case Op::CmgtZeroVec: Packed(greater, 0, 1); StoreVector(instruction, 0); break;
                case Op::CmleZeroVec: Packed(greater, 0, 1); Invert(0, 2); StoreVector(instruction, 0); break;
                case Op::CmltZeroVec: Packed(greater, 1, 0); StoreVector(instruction, 1); break;
                default: Packed(greater, 1, 0); Invert(1, 2); StoreVector(instruction, 1); break; // CmgeZeroVec
            }

            return Outcome::Next;
        }

        // Pairs of neighbours, first those of rn and then those of rm. Bytes work in words: one of the pair in the low half, the
        // other shifted down to it.
        Outcome VectorPairs(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if (instruction.op == Op::AddpVec && size != 1)
            {
                if (!instruction.is64Bit) return Helped(instruction);

                LoadVector(0, instruction.rn);
                LoadVector(1, instruction.rm);

                if (size == 8)
                {
                    emit.Registers(false, 0x100F, 2, 2, 0);
                    Packed(0x6C, 0, 1);
                    Packed(0x6D, 2, 1);
                    Packed(0xD4, 0, 2);
                }
                else
                {
                    Packed(size == 2 ? In38(0x01) : In38(0x02), 0, 1);
                }

                StoreVector(instruction, 0);

                return Outcome::Next;
            }

            if (size != 1) return Helped(instruction);

            LoadVector(0, instruction.rn);
            LoadVector(1, instruction.rm);
            if (!instruction.is64Bit) Packed(0x6C, 0, 1);

            const Types::U32 operation = instruction.op == Op::AddpVec ? 0xFCu : instruction.op == Op::UmaxpVec ? 0xDEu : 0xDAu;

            AllOnes(3);
            PackedShift(0x71, 2, 3, 8); // psrlw xmm3, 8

            for (Types::U32 half = 0; half < (instruction.is64Bit ? 2u : 1u); ++half)
            {
                emit.Registers(false, 0x100F, 2, 2, half);
                PackedShift(0x71, 2, 2, 8);
                Packed(operation, half, 2);
                Packed(0xDB, half, 3);
            }

            PackPairs(instruction);

            return Outcome::Next;
        }

        Outcome VectorShift(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;
            const Types::U32 amount = static_cast<Types::U32>(instruction.immediate);
            const Types::U32 extension = instruction.op == Op::ShlVec ? 6u : instruction.op == Op::UshrVec ? 2u : 4u;

            if (size == 1 || (size == 8 && instruction.op == Op::SshrVec)) return Helped(instruction);

            LoadVector(0, instruction.rn);
            PackedShift(size == 2 ? 0x71u : size == 4 ? 0x72u : 0x73u, extension, 0, amount);
            StoreVector(instruction, 0);

            return Outcome::Next;
        }

        // USHLL and SSHLL, of which UXTL and SXTL are the shift by zero.
        Outcome VectorWiden(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;
            const bool isSigned = instruction.op == Op::SshllVec;

            if (size == 8) return Helped(instruction);

            LoadVector(0, instruction.rn);
            if (instruction.is64Bit) PackedShift(0x73, 3, 0, 8); // psrldq
            Packed(size == 1 ? In38(isSigned ? 0x20u : 0x30u) : size == 2 ? In38(isSigned ? 0x23u : 0x33u) : In38(isSigned ? 0x25u : 0x35u), 0, 0);
            if (instruction.immediate != 0) PackedShift(size == 1 ? 0x71u : size == 2 ? 0x72u : 0x73u, 6, 0, static_cast<Types::U32>(instruction.immediate));
            VectorMove(true, 0, RBX, Emitter::VectorOffset(instruction.rd));

            return Outcome::Next;
        }

        // SHRN to bytes, the form the string functions use.
        Outcome VectorNarrowShift(const Decoder::Instruction& instruction)
        {
            if (instruction.elementSize != 1 || instruction.is64Bit) return Helped(instruction);

            LoadVector(0, instruction.rn);
            PackedShift(0x71, 2, 0, static_cast<Types::U32>(instruction.immediate));
            AllOnes(3);
            PackedShift(0x71, 2, 3, 8);
            Packed(0xDB, 0, 3);
            PackPairs(instruction);

            return Outcome::Next;
        }

        Outcome VectorExtract(const Decoder::Instruction& instruction)
        {
            if (!instruction.is64Bit) return Helped(instruction);

            LoadVector(0, instruction.rm);
            LoadVector(1, instruction.rn);
            emit.Registers(false, 0x0F3A0Fu, 3, 0, 1, 0x66); // palignr xmm0, xmm1, index
            emit.Byte(instruction.index);
            StoreVector(instruction, 0);

            return Outcome::Next;
        }

        Outcome VectorReverse(const Decoder::Instruction& instruction)
        {
            const Types::U32 container = instruction.op == Op::Rev64Vec ? 8u : instruction.op == Op::Rev32Vec ? 4u : 2u;
            const Types::U32 size = instruction.elementSize;
            Types::U8 order[16];

            if (size >= container) return Helped(instruction);

            for (Types::U32 byte = 0; byte < 16; ++byte)
            {
                const Types::U32 lane = (byte % container) / size;

                order[byte] = static_cast<Types::U8>(byte - byte % container + (container / size - 1u - lane) * size + byte % size);
            }

            Types::U64 halves[2];

            std::memcpy(halves, order, 16);
            LoadVector(0, instruction.rn);
            Constant(1, 2, halves[0], halves[1]);
            Packed(In38(0x00), 0, 1);
            StoreVector(instruction, 0);

            return Outcome::Next;
        }

        Outcome VectorInterleave(const Decoder::Instruction& instruction)
        {
            const bool upper = instruction.op == Op::Zip2Vec;

            if (upper && !instruction.is64Bit) return Helped(instruction);

            return VectorLanes(instruction, upper ? Pick(instruction.elementSize, 0x68, 0x69, 0x6A, 0x6D) : Pick(instruction.elementSize, 0x60, 0x61, 0x62, 0x6C));
        }

        // An instruction whose result depends on nothing: worked out once, by the interpreter.
        Outcome VectorConstant(const Decoder::Instruction& instruction)
        {
            static thread_local CpuState::Core scratch;

            if (cache.helpers(instruction.op)(&scratch, &instruction, 0) == 0) return Outcome::Refused;

            emit.MoveImmediate(RAX, scratch.v[instruction.rd].lo);
            emit.MoveImmediate(RCX, scratch.v[instruction.rd].hi);
            StoreLanes(instruction.rd, RAX, RCX);

            return Outcome::Next;
        }

        Outcome VectorCopy(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            switch (instruction.op)
            {
                case Op::Umov:
                    LoadLane(RAX, instruction.rn, size, instruction.index);
                    emit.Store(instruction.rd, RAX);
                    return Outcome::Next;
                case Op::InsGeneral:
                    emit.Load(RAX, instruction.rn, true);
                    StoreLane(RAX, instruction.rd, size, instruction.index);
                    return Outcome::Next;
                case Op::InsElement:
                    LoadLane(RAX, instruction.rn, size, instruction.index2);
                    StoreLane(RAX, instruction.rd, size, instruction.index);
                    return Outcome::Next;
                default: break;
            }

            if (instruction.op == Op::DupGeneral)
            {
                if (size == 1) LoadExtended(RAX, instruction.rn, Decoder::ExtendType::Uxtb, 0);
                else if (size == 2) LoadExtended(RAX, instruction.rn, Decoder::ExtendType::Uxth, 0);
                else emit.Load(RAX, instruction.rn, size == 8);
            }
            else
            {
                LoadLane(RAX, instruction.rn, size, instruction.index);
            }

            if (size != 8)
            {
                emit.MoveImmediate(RCX, size == 1 ? 0x0101010101010101ull : size == 2 ? 0x0001000100010001ull : 0x0000000100000001ull);
                emit.Registers(true, 0xAF0F, 2, RAX, RCX);
            }

            const Types::U32 bytes = size * instruction.elementCount;

            if (bytes != 8 && bytes != 16) return Outcome::Refused;

            emit.MoveImmediate(RCX, 0);
            StoreLanes(instruction.rd, RAX, bytes == 16 ? RAX : RCX);

            return Outcome::Next;
        }

        // ---- floating point. The host rounds and computes alike; only results that are not numbers differ, in which one is
        // chosen and in its sign, and those are left to the interpreter.
        static Types::U32 ScalarPrefix(Types::U32 size) { return size == 8 ? 0xF2u : 0xF3u; }

        void LoadScalar(Types::U32 xmm, Types::U32 n, Types::U32 size)
        {
            emit.Memory(ScalarPrefix(size), false, 0x100F, 2, xmm, RBX, Emitter::VectorOffset(n));
        }

        // movss and movsd from memory cleared the rest of the register, and scalar arithmetic keeps it.
        void StoreScalar(Types::U32 n, Types::U32 xmm) { VectorMove(true, xmm, RBX, Emitter::VectorOffset(n)); }

        // ucomiss / ucomisd
        void Compare(Types::U32 left, Types::U32 right, Types::U32 size) { emit.Registers(false, 0x2E0F, 2, left, right, size == 8 ? 0x66u : 0u); }

        static constexpr Types::U32 CC_UNORDERED = 10;

        // Runs the interpreter's version when the condition holds, else what "store" emits.
        template <typename Emit>
        void UnlessHelped(Types::U32 condition, const Decoder::Instruction& instruction, Emit&& store)
        {
            Types::U8* slow = emit.Jump(condition);

            store();

            Types::U8* done = emit.Jump(CC_ALWAYS);

            Emitter::Patch(slow, emit.cursor);
            CallHelper(instruction);
            Emitter::Patch(done, emit.cursor);
        }

        Outcome FloatArithmetic(const Decoder::Instruction& instruction, Types::U32 opcode)
        {
            const Types::U32 size = instruction.elementSize;

            if (size != 4 && size != 8) return Helped(instruction);

            if (opcode == 0x51)
            {
                LoadScalar(0, instruction.rn, size);
                emit.Registers(false, 0x510F, 2, 0, 0, ScalarPrefix(size));
            }
            else
            {
                LoadScalar(0, instruction.rn, size);
                LoadScalar(1, instruction.rm, size);
                emit.Registers(false, 0x0Fu | (opcode << 8), 2, 0, 1, ScalarPrefix(size));
            }

            Compare(0, 0, size);
            UnlessHelped(CC_UNORDERED, instruction, [&]() { StoreScalar(instruction.rd, 0); });

            return Outcome::Next;
        }

        Outcome FloatVectorArithmetic(const Decoder::Instruction& instruction, Types::U32 opcode)
        {
            const Types::U32 size = instruction.elementSize;

            if ((size != 4 && size != 8) || !instruction.is64Bit) return Helped(instruction);

            const Types::U32 prefix = size == 8 ? 0x66u : 0u;

            LoadVector(0, instruction.rn);
            LoadVector(1, instruction.rm);
            emit.Registers(false, 0x0Fu | (opcode << 8), 2, 0, 1, prefix);
            emit.Registers(false, 0x100F, 2, 2, 0);
            emit.Registers(false, 0xC20F, 2, 2, 2, prefix); // cmpunord xmm2, xmm2
            emit.Byte(3);
            emit.Registers(false, 0x500F, 2, RAX, 2, prefix); // movmsk eax, xmm2
            emit.Registers(false, 0x85, 1, RAX, RAX);
            UnlessHelped(CC_NE, instruction, [&]() { StoreVector(instruction, 0); });

            return Outcome::Next;
        }

        Outcome FloatMove(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if (size != 4 && size != 8) return Helped(instruction);

            LoadLane(RAX, instruction.rn, size, 0);

            if (instruction.op != Op::FmovScalarReg)
            {
                const Types::U64 sign = Types::U64(1) << (size * 8u - 1u);

                if (instruction.op == Op::FabsScalar) emit.ArithmeticImmediate(size == 8, 4, RAX, size == 8 ? ~sign : ~sign & 0xFFFFFFFFull, RCX);
                else emit.ArithmeticImmediate(size == 8, 6, RAX, sign, RCX);
            }

            emit.MoveImmediate(RCX, 0);
            StoreLanes(instruction.rd, RAX, RCX);

            return Outcome::Next;
        }

        Outcome FloatToGeneral(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if (size != 4 && size != 8) return Helped(instruction);

            if (instruction.index != 0) LoadLane(RAX, instruction.rn, 8, 1);
            else LoadLane(RAX, instruction.rn, size, 0);

            if (!instruction.is64Bit) emit.MoveRegister(false, RAX, RAX);
            emit.Store(instruction.rd, RAX);

            return Outcome::Next;
        }

        Outcome FloatFromGeneral(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if (size != 4 && size != 8) return Helped(instruction);

            emit.Load(RAX, instruction.rn, size == 8 || instruction.index != 0);

            if (instruction.index != 0)
            {
                StoreLane(RAX, instruction.rd, 8, 1);
                return Outcome::Next;
            }

            emit.MoveImmediate(RCX, 0);
            StoreLanes(instruction.rd, RAX, RCX);

            return Outcome::Next;
        }

        Outcome FloatCompare(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if (size != 4 && size != 8) return Helped(instruction);

            LoadScalar(0, instruction.rn, size);
            if (instruction.index != 0) Clear(1);
            else LoadScalar(1, instruction.rm, size);
            Compare(0, 1, size);

            Types::U8* unordered = emit.Jump(CC_UNORDERED);

            emit.SetCondition(CC_B, OFFSET_N);
            emit.SetCondition(CC_E, OFFSET_Z);
            emit.SetCondition(CC_AE, OFFSET_C);
            emit.Memory(0, false, 0xC6, 1, 0, RBX, OFFSET_V);
            emit.Byte(0);

            Types::U8* done = emit.Jump(CC_ALWAYS);

            Emitter::Patch(unordered, emit.cursor);
            emit.Memory(0, false, 0xC7, 1, 0, RBX, OFFSET_FLAGS);
            emit.Word(0x01010000);
            Emitter::Patch(done, emit.cursor);

            return Outcome::Next;
        }

        Outcome FloatSelect(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if (size != 4 && size != 8) return Helped(instruction);

            LoadLane(RAX, instruction.rm, size, 0);
            LoadLane(RCX, instruction.rn, size, 0);

            const Types::U32 condition = Test(instruction.condition, HostFlags::None);

            if (condition == CC_ALWAYS) emit.MoveRegister(true, RAX, RCX);
            else emit.Registers(true, 0x0Fu | ((0x40u | condition) << 8), 2, RAX, RCX);

            emit.MoveImmediate(RCX, 0);
            StoreLanes(instruction.rd, RAX, RCX);

            return Outcome::Next;
        }

        Outcome FloatFromSigned(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if ((size != 4 && size != 8) || instruction.immediate != 0) return Helped(instruction);

            emit.Load(RAX, instruction.rn, instruction.is64Bit);
            Clear(0);
            emit.Registers(instruction.is64Bit, 0x2A0F, 2, 0, RAX, ScalarPrefix(size)); // cvtsi2ss / cvtsi2sd
            StoreScalar(instruction.rd, 0);

            return Outcome::Next;
        }

        // FCVTZS. Out of range the host gives its smallest number, which is where a comparison with 1 overflows.
        Outcome FloatToSigned(const Decoder::Instruction& instruction)
        {
            const Types::U32 size = instruction.elementSize;

            if ((size != 4 && size != 8) || instruction.immediate != 0) return Helped(instruction);

            LoadScalar(0, instruction.rn, size);
            emit.Registers(instruction.is64Bit, 0x2C0F, 2, RAX, 0, ScalarPrefix(size)); // cvttss2si / cvttsd2si
            emit.ArithmeticImmediate(instruction.is64Bit, 7, RAX, 1, RCX);
            UnlessHelped(CC_O, instruction, [&]() { emit.Store(instruction.rd, RAX); });

            return Outcome::Next;
        }

        // Null outcome (Refused) means: nothing special here, use the helper.
        Outcome Vector(const Decoder::Instruction& instruction, HostFlags held)
        {
            const Types::U32 size = instruction.elementSize;

            (void)held;

            switch (instruction.op)
            {
                case Op::MoviVec:
                case Op::MvniVec:
                case Op::FmovVecImm:
                case Op::FmovScalarImm: return VectorConstant(instruction);
                case Op::Umov:
                case Op::InsGeneral:
                case Op::InsElement:
                case Op::DupGeneral:
                case Op::DupElement: return VectorCopy(instruction);
                case Op::AndVec:
                case Op::BicVec:
                case Op::OrrVec:
                case Op::OrnVec:
                case Op::EorVec:
                case Op::BslVec:
                case Op::BitVec:
                case Op::BifVec: return VectorLogical(instruction);
                case Op::AddVec: return VectorLanes(instruction, Pick(size, 0xFC, 0xFD, 0xFE, 0xD4));
                case Op::SubVec: return VectorLanes(instruction, Pick(size, 0xF8, 0xF9, 0xFA, 0xFB));
                case Op::MulVec: return VectorLanes(instruction, Pick(size, 0, 0xD5, In38(0x40), 0));
                case Op::CmeqVec: return VectorLanes(instruction, Pick(size, 0x74, 0x75, 0x76, In38(0x29)));
                case Op::CmgtVec: return VectorLanes(instruction, Pick(size, 0x64, 0x65, 0x66, In38(0x37)));
                case Op::CmgeVec: return VectorLanes(instruction, Pick(size, 0x64, 0x65, 0x66, In38(0x37)), true, true);
                case Op::CmhiVec: return VectorUnsignedCompare(instruction, false);
                case Op::CmhsVec: return VectorUnsignedCompare(instruction, true);
                case Op::UmaxVec: return VectorLanes(instruction, Pick(size, 0xDE, In38(0x3E), In38(0x3F), 0));
                case Op::UminVec: return VectorLanes(instruction, Pick(size, 0xDA, In38(0x3A), In38(0x3B), 0));
                case Op::SmaxVec: return VectorLanes(instruction, Pick(size, In38(0x3C), 0xEE, In38(0x3D), 0));
                case Op::SminVec: return VectorLanes(instruction, Pick(size, In38(0x38), 0xEA, In38(0x39), 0));
                case Op::CmeqZeroVec:
                case Op::CmgtZeroVec:
                case Op::CmgeZeroVec:
                case Op::CmleZeroVec:
                case Op::CmltZeroVec: return VectorCompareZero(instruction);
                case Op::AddpVec:
                case Op::UmaxpVec:
                case Op::UminpVec: return VectorPairs(instruction);
                case Op::NotVec:
                    LoadVector(0, instruction.rn);
                    Invert(0, 1);
                    StoreVector(instruction, 0);
                    return Outcome::Next;
                case Op::ShlVec:
                case Op::UshrVec:
                case Op::SshrVec: return VectorShift(instruction);
                case Op::UshllVec:
                case Op::SshllVec: return VectorWiden(instruction);
                case Op::ShrnVec: return VectorNarrowShift(instruction);
                case Op::ExtVec: return VectorExtract(instruction);
                case Op::Rev16Vec:
                case Op::Rev32Vec:
                case Op::Rev64Vec: return VectorReverse(instruction);
                case Op::Zip1Vec:
                case Op::Zip2Vec: return VectorInterleave(instruction);
                case Op::FaddScalar: return FloatArithmetic(instruction, 0x58);
                case Op::FsubScalar: return FloatArithmetic(instruction, 0x5C);
                case Op::FmulScalar: return FloatArithmetic(instruction, 0x59);
                case Op::FdivScalar: return FloatArithmetic(instruction, 0x5E);
                case Op::FsqrtScalar: return FloatArithmetic(instruction, 0x51);
                case Op::FaddVec: return FloatVectorArithmetic(instruction, 0x58);
                case Op::FsubVec: return FloatVectorArithmetic(instruction, 0x5C);
                case Op::FmulVec: return FloatVectorArithmetic(instruction, 0x59);
                case Op::FdivVec: return FloatVectorArithmetic(instruction, 0x5E);
                case Op::FmovScalarReg:
                case Op::FabsScalar:
                case Op::FnegScalar: return FloatMove(instruction);
                case Op::FmovToGeneral: return FloatToGeneral(instruction);
                case Op::FmovFromGeneral: return FloatFromGeneral(instruction);
                case Op::FcmpScalar:
                case Op::FcmpeScalar: return FloatCompare(instruction);
                case Op::FcselScalar: return FloatSelect(instruction);
                case Op::ScvtfScalar: return FloatFromSigned(instruction);
                case Op::FcvtzsScalar: return FloatToSigned(instruction);
                default: return Helped(instruction);
            }
        }

        // ---- branches
        void Leap(Types::I64 displacement)
        {
            const Types::I64 target = Types::I64(index) * 4 + displacement;
            const Types::I64 inPage = Types::I64(pageOffset) + target;

            if (inPage >= 0 && inPage < Types::I64(Types::PAGE_SIZE))
            {
                FinishInPage(index + 1, target);
                return;
            }

            emit.LeaPc(RAX, target, RCX);
            Finish(index + 1);
        }

        Outcome BranchWhen(Types::U32 condition, Types::I64 displacement)
        {
            if (condition == CC_ALWAYS)
            {
                Leap(displacement);
                return Outcome::Ended;
            }

            Types::U8* taken = emit.Jump(condition);

            Leap(4);
            Emitter::Patch(taken, emit.cursor);
            Leap(displacement);

            return Outcome::Ended;
        }

        static bool SafeSystemRead(Types::U32 encoding)
        {
            static const Types::U32 PLAIN[] = {
                SysReg::PackEncoding(3, 3, 13, 0, 2), // TPIDR_EL0
                SysReg::PackEncoding(3, 3, 13, 0, 3), // TPIDRRO_EL0
                SysReg::PackEncoding(3, 0, 13, 0, 4), // TPIDR_EL1
                SysReg::PackEncoding(3, 0, 4, 1, 0),  // SP_EL0
                SysReg::PackEncoding(3, 3, 4, 2, 0),  // NZCV
                SysReg::PackEncoding(3, 3, 4, 2, 1),  // DAIF
                SysReg::PackEncoding(3, 3, 4, 4, 0),  // FPCR
                SysReg::PackEncoding(3, 3, 4, 4, 1)   // FPSR
            };

            for (const Types::U32 plain : PLAIN)
            {
                if (plain == encoding) return true;
            }

            return false;
        }

        Outcome Helped(const Decoder::Instruction& instruction)
        {
            CallHelper(instruction);

            return Outcome::Next;
        }

        Outcome Translate(const Decoder::Instruction& instruction, HostFlags held)
        {
            const bool wide = instruction.is64Bit;

            switch (instruction.op)
            {
                case Op::Adr:
                    emit.LeaPc(RAX, Types::I64(index) * 4 + instruction.immediate, RCX);
                    emit.Store(instruction.rd, RAX);
                    return Outcome::Next;
                case Op::Adrp:
                    emit.LeaPc(RAX, instruction.immediate - Types::I64(pageOffset), RCX);
                    emit.Store(instruction.rd, RAX);
                    return Outcome::Next;
                case Op::AddImm: return AddSubtractImmediate(instruction, false, false);
                case Op::SubImm: return AddSubtractImmediate(instruction, true, false);
                case Op::AddsImm: return AddSubtractImmediate(instruction, false, true);
                case Op::SubsImm: return AddSubtractImmediate(instruction, true, true);
                case Op::AndImm: return LogicalImmediate(instruction, 4, false);
                case Op::OrrImm: return LogicalImmediate(instruction, 1, false);
                case Op::EorImm: return LogicalImmediate(instruction, 6, false);
                case Op::AndsImm: return LogicalImmediate(instruction, 4, true);
                case Op::Movz:
                case Op::Movn:
                {
                    const Types::U64 field = (static_cast<Types::U64>(instruction.immediate) & 0xFFFFu) << instruction.shiftAmount;
                    const Types::U64 value = instruction.op == Op::Movz ? field : ~field;

                    emit.MoveImmediate(RAX, wide ? value : value & 0xFFFFFFFFull);
                    emit.Store(instruction.rd, RAX);
                    return Outcome::Next;
                }
                case Op::Movk:
                {
                    const Types::U64 mask = Types::U64(0xFFFF) << instruction.shiftAmount;
                    const Types::U64 field = (static_cast<Types::U64>(instruction.immediate) & 0xFFFFu) << instruction.shiftAmount;

                    emit.Load(RAX, instruction.rd, wide);
                    emit.ArithmeticImmediate(wide, 4, RAX, wide ? ~mask : ~mask & 0xFFFFFFFFull, RCX);
                    emit.ArithmeticImmediate(wide, 1, RAX, field, RCX);
                    emit.Store(instruction.rd, RAX);
                    return Outcome::Next;
                }
                case Op::Sbfm:
                case Op::Bfm:
                case Op::Ubfm: return BitField(instruction);
                case Op::Extr: return Extract(instruction);

                case Op::AddShifted:
                case Op::AddsShifted:
                case Op::SubShifted:
                case Op::SubsShifted:
                    emit.Load(RAX, instruction.rn, wide);
                    emit.Load(RCX, instruction.rm, wide);
                    Shift(RCX, instruction.shiftType, instruction.shiftAmount, wide);
                    return AddSubtract(instruction, instruction.op == Op::SubShifted || instruction.op == Op::SubsShifted,
                                       instruction.op == Op::AddsShifted || instruction.op == Op::SubsShifted, false);
                case Op::AddExtended:
                case Op::AddsExtended:
                case Op::SubExtended:
                case Op::SubsExtended:
                {
                    const bool setsFlags = instruction.op == Op::AddsExtended || instruction.op == Op::SubsExtended;

                    emit.LoadOrStack(RAX, instruction.rn, wide);
                    LoadExtended(RCX, instruction.rm, instruction.extendType, instruction.shiftAmount);
                    return AddSubtract(instruction, instruction.op == Op::SubExtended || instruction.op == Op::SubsExtended, setsFlags, !setsFlags);
                }
                case Op::AndShifted: return LogicalShifted(instruction, 4, false, false);
                case Op::BicShifted: return LogicalShifted(instruction, 4, true, false);
                case Op::OrrShifted: return LogicalShifted(instruction, 1, false, false);
                case Op::OrnShifted: return LogicalShifted(instruction, 1, true, false);
                case Op::EorShifted: return LogicalShifted(instruction, 6, false, false);
                case Op::EonShifted: return LogicalShifted(instruction, 6, true, false);
                case Op::AndsShifted: return LogicalShifted(instruction, 4, false, true);
                case Op::BicsShifted: return LogicalShifted(instruction, 4, true, true);
                case Op::Adc:
                case Op::Adcs:
                case Op::Sbc:
                case Op::Sbcs: return Carry(instruction);
                case Op::CcmnImm:
                case Op::CcmpImm:
                case Op::CcmnReg:
                case Op::CcmpReg: return ConditionalCompare(instruction, held);
                case Op::Csel:
                case Op::Csinc:
                case Op::Csinv:
                case Op::Csneg: return Select(instruction, held);
                case Op::Madd:
                case Op::Msub:
                case Op::Smaddl:
                case Op::Smsubl:
                case Op::Umaddl:
                case Op::Umsubl: return Multiply(instruction);
                case Op::Smulh:
                case Op::Umulh: return MultiplyHigh(instruction);
                case Op::Udiv:
                case Op::Sdiv: return Divide(instruction);
                case Op::Lslv: return ShiftVariable(instruction, 4);
                case Op::Lsrv: return ShiftVariable(instruction, 5);
                case Op::Asrv: return ShiftVariable(instruction, 7);
                case Op::Rorv: return ShiftVariable(instruction, 1);
                case Op::Rev:
                    emit.Load(RAX, instruction.rn, wide);
                    if (wide) emit.Byte(0x48);
                    emit.Byte(0x0F); emit.Byte(0xC8);
                    emit.Store(instruction.rd, RAX);
                    return Outcome::Next;
                case Op::Rbit:
                case Op::Rev16:
                case Op::Rev32:
                case Op::Clz:
                case Op::Cls:
                case Op::Crc32:
                case Op::Crc32c:
                case Op::Rmif:
                case Op::Setf8:
                case Op::Setf16: return Helped(instruction);

                case Op::Nop:
                case Op::Yield:
                case Op::Sev:
                case Op::Sevl:
                case Op::Prfm: flags = held; return Outcome::Next;
                case Op::Dmb:
                    if (cache.parallel) Fence();
                    return Outcome::Next;
                case Op::Mrs: return SafeSystemRead(instruction.sysRegEncoding) ? Helped(instruction) : Outcome::Refused;

                case Op::B:
                    if (instruction.immediate == 0) return Outcome::Refused;
                    Leap(instruction.immediate);
                    return Outcome::Ended;
                case Op::Bl:
                    if (instruction.immediate == 0) return Outcome::Refused;
                    emit.LeaPc(RAX, Types::I64(index) * 4 + 4, RCX);
                    emit.Store(30, RAX);
                    Leap(instruction.immediate);
                    return Outcome::Ended;
                case Op::BCond:
                    if (instruction.immediate == 0) return Outcome::Refused;
                    return BranchWhen(Test(instruction.condition, held), instruction.immediate);
                case Op::Cbz:
                case Op::Cbnz:
                    if (instruction.immediate == 0) return Outcome::Refused;
                    emit.Load(RAX, instruction.rd, wide);
                    emit.Registers(wide, 0x85, 1, RAX, RAX);
                    return BranchWhen(instruction.op == Op::Cbz ? CC_E : CC_NE, instruction.immediate);
                case Op::Tbz:
                case Op::Tbnz:
                {
                    if (instruction.immediate == 0) return Outcome::Refused;

                    const Types::U32 bit = ((instruction.raw >> 26) & 0x20u) | ((instruction.raw >> 19) & 0x1Fu);

                    emit.Load(RAX, instruction.rd, true);
                    emit.Registers(true, 0xBA0F, 2, 4, RAX); // bt rax, bit
                    emit.Byte(bit);
                    return BranchWhen(instruction.op == Op::Tbz ? CC_AE : CC_B, instruction.immediate);
                }
                case Op::Br:
                case Op::Ret:
                    emit.Load(RAX, instruction.rn, true);
                    Finish(index + 1);
                    return Outcome::Ended;
                case Op::Blr:
                    emit.Load(RAX, instruction.rn, true);
                    emit.LeaPc(RDX, Types::I64(index) * 4 + 4, RCX);
                    emit.Store(30, RDX);
                    Finish(index + 1);
                    return Outcome::Ended;

                case Op::LdrLiteral:
                case Op::LdrImm:
                case Op::LdrReg:
                case Op::Ldur:
                case Op::Ldurb:
                case Op::Ldar:
                case Op::Ldapr: return LoadOne(instruction, false);
                case Op::LdrsImm:
                case Op::LdrsReg:
                case Op::Ldursw:
                case Op::LdrswLiteral: return LoadOne(instruction, true);
                case Op::StrImm:
                case Op::StrReg:
                case Op::Stur:
                case Op::Sturb:
                case Op::Stlr: return StoreOne(instruction);
                case Op::Stp:
                case Op::Ldp:
                case Op::Ldpsw: return Pair(instruction);
                case Op::Cas:
                case Op::Swp:
                case Op::LdAdd: return Atomic(instruction);
                case Op::Sys:
                    // sys #3, c7, c4, #1
                    return (instruction.raw & 0xFFFFFFE0u) == 0xD50B7420u ? ZeroLine(instruction) : Outcome::Refused;
                case Op::FpStr:
                case Op::FpLdr:
                case Op::FpLdrLiteral: return VectorOne(instruction);
                case Op::FpStp:
                case Op::FpLdp: return VectorPair(instruction);
                case Op::Ld1Multiple: return VectorBlock(instruction, false);
                case Op::St1Multiple: return VectorBlock(instruction, true);
                default: break;
            }

            // BTI: the interpreter only clears the pending branch type.
            if (instruction.op == Op::BtiHint)
            {
                emit.Memory(0, false, 0xC6, 1, 0, RBX, OFFSET_BTYPE);
                emit.Byte(0);
                return Outcome::Next;
            }

            // With pointer authentication off these do nothing, with it on they sign or check a register.
            if (instruction.group == Decoder::Group::PointerAuth) return Helped(instruction);

            // The rest of the vector and floating-point data processing changes nothing but registers.
            if (instruction.group == Decoder::Group::SimdFp && !IsVectorMemory(instruction.op) && instruction.op > Op::SimdFpStart && instruction.op < Op::SveStart)
            {
                return Vector(instruction, held);
            }

            return Outcome::Refused;
        }

        static bool IsVectorMemory(Op op)
        {
            return op >= Op::Ld1Multiple && op <= Op::Ld4Replicate;
        }
    };

    // The code every run goes through: enter saves the host registers and jumps to a block, leave does the opposite.
    void EmitFrame(Translator::Cache& cache)
    {
        Emitter emit(cache.memory, 0);

        cache.enter = reinterpret_cast<decltype(cache.enter)>(emit.cursor);
        emit.Byte(0x53);                       // push rbx
        emit.Byte(0x55);                       // push rbp
        emit.Byte(0x41); emit.Byte(0x54);      // push r12
        emit.Byte(0x41); emit.Byte(0x55);      // push r13
        emit.Registers(true, 0x83, 1, 5, RSP); // sub rsp, 40
        emit.Byte(40);
        emit.Memory(0, true, 0x8D, 1, RBX, RCX, CORE_BIAS);
        emit.MoveRegister(true, RBP, RDX);
        emit.MoveRegister(true, R12, R8);
        emit.MoveImmediate(R13, 0);
        emit.Byte(0x41); emit.Byte(0xFF); emit.Byte(0xE1); // jmp r9

        cache.leave = emit.cursor;
        emit.Memory(0, true, 0x89, 1, R12, RBX, OFFSET_PC);
        emit.MoveRegister(false, RAX, R13);
        emit.Registers(true, 0x83, 1, 0, RSP); // add rsp, 40
        emit.Byte(40);
        emit.Byte(0x41); emit.Byte(0x5D);
        emit.Byte(0x41); emit.Byte(0x5C);
        emit.Byte(0x5D);
        emit.Byte(0x5B);
        emit.Byte(0xC3);

        cache.prologueBytes = (static_cast<Types::U64>(emit.cursor - cache.memory) + 63u) & ~Types::U64(63);
    }

    void Reset(Translator::Cache& cache)
    {
        cache.used = cache.prologueBytes;
        cache.dataUsed = 0;
        cache.blocks = 0;
        cache.generation = cache.generation + 1;
        std::memset(cache.entries, 0, sizeof(cache.entries));
        std::memset(cache.hot, 0, sizeof(cache.hot));
        std::memset(cache.jumps, 0, sizeof(cache.jumps));
    }

    Types::U32 HashOf(const Types::U32* location)
    {
        const Types::U64 key = reinterpret_cast<Types::U64>(location) >> 2;

        return static_cast<Types::U32>((key * 0x9E3779B97F4A7C15ull) >> (64 - TABLE_BITS));
    }

    // The entry of the location, or the free one where it belongs.
    Entry& Slot(Translator::Cache& cache, const Types::U32* location)
    {
        Types::U32 index = HashOf(location);

        while (cache.entries[index].location != nullptr && cache.entries[index].location != location) index = (index + 1u) & (TABLE_ENTRIES - 1u);

        return cache.entries[index];
    }

    Translator::Block* Translate(Translator::Cache& cache, const Types::U32* location, Types::U32 available, Types::U8 stackSlot, Types::U32 epoch)
    {
        // The block and its words lie in front of its code.
        Types::U8* start = cache.memory + cache.used;
        Translator::Block* block = reinterpret_cast<Translator::Block*>(start);
        Types::U32 words[Translator::MAX_INSTRUCTIONS];
        Types::U8* code = start + sizeof(Translator::Block);

        *block = {};
        block->stackSlot = stackSlot;
        block->epoch = epoch;

        BlockBuilder builder(cache, *block, code);
        Types::U8* end = builder.Build(location, available, words);

        if (block->count == 0) return nullptr;

        end = reinterpret_cast<Types::U8*>((reinterpret_cast<Types::U64>(end) + 3u) & ~Types::U64(3));
        std::memcpy(end, words, block->count * sizeof(Types::U32));
        block->words = reinterpret_cast<const Types::U32*>(end);
        end += block->count * sizeof(Types::U32);

        cache.used += (static_cast<Types::U64>(end - start) + 15u) & ~Types::U64(15);

        return block;
    }
}

Translator::Cache* Translator::Create(Translator::HelperSource helpers, bool parallel)
{
    void* memory = VirtualAlloc(nullptr, CODE_BYTES + DATA_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (memory == nullptr) return nullptr;

    Translator::Cache* cache = new Translator::Cache();

    cache->helpers = helpers;
    cache->parallel = parallel;
    cache->memory = static_cast<Types::U8*>(memory);
    EmitFrame(*cache);
    Reset(*cache);

    return cache;
}

void Translator::Destroy(Translator::Cache* cache)
{
    if (cache == nullptr) return;

    VirtualFree(cache->memory, 0, MEM_RELEASE);
    delete cache;
}

const Translator::Block* Translator::Find(Translator::Cache& cache, const Types::U32* location, Types::U32 available, Types::U8 stackSlot)
{
    // Read before the code is looked at: a change that comes later has a later epoch.
    const Types::U32 epoch = EpochOf(location).load(std::memory_order_seq_cst);
    Entry* entry = &Slot(cache, location);

    if (entry->location != nullptr)
    {
        Translator::Block* block = entry->block;

        if (block == nullptr)
        {
            if (entry->word == *location) return nullptr;
        }
        else if (block->stackSlot == stackSlot)
        {
            if (block->epoch == epoch) return block;

            if (std::memcmp(block->words, location, block->count * sizeof(Types::U32)) == 0)
            {
                block->epoch = epoch;
                return block;
            }
        }
    }
    else
    {
        Types::U8& heat = cache.hot[HashOf(location) & (HOT_ENTRIES - 1u)];

        if (++heat < HOT_COUNT) return nullptr;

        heat = 0;
    }

    if (cache.used + CODE_RESERVE > CODE_BYTES || cache.dataUsed + DATA_RESERVE > DATA_BYTES || cache.blocks >= TABLE_LIMIT)
    {
        Reset(cache);
        entry = &Slot(cache, location);
    }

    if (entry->location == nullptr) cache.blocks = cache.blocks + 1;

    *entry = {location, Translate(cache, location, available, stackSlot, epoch), *location};

    return entry->block;
}

Types::U32 Translator::Run(Translator::Cache& cache, const Translator::Block& block, CpuState::Core& core, Translator::Context& context, Types::U64 pc)
{
    return cache.enter(&core, &context, pc, block.body);
}

const Translator::Jump* Translator::Jumps(const Translator::Cache& cache)
{
    return cache.jumps;
}

void Translator::Remember(Translator::Cache& cache, const Translator::Block& block, Types::U64 pc, Types::U64 word)
{
    cache.jumps[Translator::JumpIndex(pc)] = {pc, word, block.entry, 0};
}

Types::U32 Translator::Generation(const Translator::Cache& cache)
{
    return cache.generation;
}

void Translator::Link(Translator::Cache& cache, Types::U8* site, const Translator::Block& block, Types::U32 generation)
{
    if (cache.generation == generation) Emitter::Patch(site, block.entry);
}

#else

Translator::Cache* Translator::Create(Translator::HelperSource, bool) { return nullptr; }
void Translator::Destroy(Translator::Cache*) {}
const Translator::Block* Translator::Find(Translator::Cache&, const Types::U32*, Types::U32, Types::U8) { return nullptr; }
Types::U32 Translator::Run(Translator::Cache&, const Translator::Block&, CpuState::Core&, Translator::Context&, Types::U64) { return 0; }
const Translator::Jump* Translator::Jumps(const Translator::Cache&) { return nullptr; }
void Translator::Remember(Translator::Cache&, const Translator::Block&, Types::U64, Types::U64) {}
Types::U32 Translator::Generation(const Translator::Cache&) { return 0; }
void Translator::Link(Translator::Cache&, Types::U8*, const Translator::Block&, Types::U32) {}

#endif
