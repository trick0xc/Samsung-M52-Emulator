#include "Arm32Translator.hpp"

#include "Arm32Decoder.hpp"
#include "Arm32Internal.hpp"
#include "Translator.hpp"
#include "X64Assembler.hpp"

#include <bit>
#include <cstddef>
#include <cstring>

#if defined(_WIN32) && defined(__x86_64__)
#define DM2Q_TRANSLATOR 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(DM2Q_TRANSLATOR)

namespace
{
    using namespace X64;
    using Arm32Decoder::Carry;
    using Arm32Decoder::Kind;
    using Arm32Decoder::LR;
    using Arm32Decoder::Math;
    using Arm32Decoder::Operation;
    using Arm32Decoder::PC;
    using Arm32Decoder::Scalar;
    using Arm32Decoder::SP;
    using Arm32Decoder::Shift;
    using Arm32Translator::Context;
    using Arm32Translator::Frame;
    using Arm32Translator::MAX_INSTRUCTIONS;

    constexpr Types::U32 TABLE_BITS = 16;
    constexpr Types::U32 TABLE_ENTRIES = 1u << TABLE_BITS;
    constexpr Types::U32 TABLE_LIMIT = TABLE_ENTRIES / 4 * 3;
    constexpr Types::U32 HOT_ENTRIES = 1u << 15;
    constexpr Types::U32 JUMP_ENTRIES = 1u << 15;
    constexpr Types::U32 JUMP_FOLD_SHIFT = 15;
    // What runs all the time, what is seldom needed (stops and branches taken), and the blocks with their copies of the guest's
    // code. They are apart so that the first is dense, and because writing next to code that runs is slow.
    constexpr Types::U64 CODE_BYTES = 16ull << 20;
    constexpr Types::U64 COLD_BYTES = 16ull << 20;
    constexpr Types::U64 DATA_BYTES = 8ull << 20;
    // More than any block can need of each, so the emitter never has to check for room.
    constexpr Types::U64 ROOM = 32u << 10;
    constexpr Types::U32 EXIT_LIMIT = 1u << 18;
    constexpr Types::U32 EXIT_RESERVE = MAX_INSTRUCTIONS * 3;
    constexpr Types::U64 MEMORY_BYTES = CODE_BYTES + COLD_BYTES + DATA_BYTES;
    constexpr Types::U8 HOT_COUNT = 12;
    constexpr Types::U32 BLOCK_STATE_MASK = 0x0600FC00u;
    constexpr Types::U32 FLAGS_MASK = 0xF0000000u;
    constexpr Types::U32 FLAG_Q = 1u << 27;
    // FPSCR: the rounding mode, flush to zero and default NaN, and the cumulative flag of an inexact result.
    constexpr Types::U32 STATUS_MODES = 0x03C00000u;
    constexpr Types::U32 STATUS_INEXACT = 1u << 4;
    // MXCSR: every exception masked, rounding to nearest. Its flags are inexact in bit 5 and the others below.
    constexpr Types::U32 HOST_STATUS = 0x1F80u;
    constexpr Types::U32 HOST_STATUS_OTHERS = 0x1Fu;

    struct Block
    {
        // Where the block itself starts, and where other blocks enter it, past the checks Execute makes itself.
        const Types::U8* body;
        const Types::U8* entry;
        // The code it was made from, and a copy of it as it was.
        const Types::U8* source;
        const Types::U8* code;
        Types::U32 codeBytes;
        Types::U32 epoch;
        Types::U32 count;
        bool stores;
    };

    // A way out of a block: the last instruction that completed, and how to find its address. "site" is the jump to tie to the
    // block at "target", as LocationOf gives it.
    struct Exit
    {
        Types::U8* site;
        Types::U64 target;
        Types::U32 instruction;
        Types::I32 distance;
        Types::U8 instructionBytes;
        // The distance counts from the start of the block before (previousPc) instead of back from the next instruction.
        bool indirect;
    };

    // block == null: the code there cannot be translated, as long as it starts with that word.
    struct Entry
    {
        Types::U64 location;
        Block* block;
        Types::U32 word;
    };

    // Emitted code keeps: rbp = state (the context lies right below it), r15 = the fast table for reads. rax, rcx and rdx are free.
    constexpr Types::U8 IN_MEMORY = 0xFF;
    constexpr Types::U8 HOST_OF[16] = {RBX, RSI, RDI, R8, R9, R10, R11, R12, R14, IN_MEMORY, IN_MEMORY, IN_MEMORY, IN_MEMORY, R13, IN_MEMORY, IN_MEMORY};

    constexpr Types::I32 InContext(std::size_t offset)
    {
        return static_cast<Types::I32>(offset) - static_cast<Types::I32>(offsetof(Frame, state));
    }

    constexpr Types::I32 InState(std::size_t offset) { return static_cast<Types::I32>(offset); }
    constexpr Types::I32 RegisterOffset(Types::U32 n) { return InState(offsetof(Arm32::State, r) + 4u * n); }

    static_assert(offsetof(Frame, state) == sizeof(Context) && sizeof(Context) <= 128, "the context is within a byte of the state");
    static_assert(offsetof(Context, overflow) == offsetof(Context, carry) + 1, "C and V are stored together");
    static_assert(sizeof(Arm32Translator::Jump) == 16, "emitted code scales by the size");

    constexpr Types::I32 OFFSET_RESULT = InContext(offsetof(Context, result));
    constexpr Types::I32 OFFSET_CARRY = InContext(offsetof(Context, carry));
    constexpr Types::I32 OFFSET_OVERFLOW = InContext(offsetof(Context, overflow));
    constexpr Types::I32 OFFSET_PC = InContext(offsetof(Context, pc));
    constexpr Types::I32 OFFSET_BUDGET = InContext(offsetof(Context, budget));
    constexpr Types::I32 OFFSET_EXIT = InContext(offsetof(Context, exit));
    constexpr Types::I32 OFFSET_CPSR = InState(offsetof(Arm32::State, cpsr));
    constexpr Types::I32 OFFSET_FPSCR = InState(offsetof(Arm32::State, fpscr));

    // What the host flags hold after the last instruction emitted, when they stand for the guest's. Logic: only N and Z.
    enum class HostFlags
    {
        None,
        Subtract,
        Add,
        Logic
    };

    struct Operand
    {
        enum class Type : Types::U8
        {
            Immediate,
            Guest,
            Host
        };

        Type type;
        Types::U32 value;

        bool operator==(const Operand&) const = default;
    };

    constexpr Operand Immediate(Types::U32 value) { return {Operand::Type::Immediate, value}; }
    constexpr Operand Guest(Types::U32 n) { return {Operand::Type::Guest, n}; }
    constexpr Operand HostRegister(Types::U32 n) { return {Operand::Type::Host, n}; }

    // Where the guest's flags are: in the context, or still to be computed from operands that have not changed since.
    struct FlagState
    {
        enum class Source : Types::U8
        {
            Stored,
            // N and Z of a register or a constant, or for C and V the constant itself, C in bit 0 and V in bit 8.
            Value,
            Difference,
            Sum,
            And
        };

        Source result;
        Operand resultLeft;
        Operand resultRight;
        Source carry;
        Operand carryLeft;
        Operand carryRight;
        // The left operand of C and V has been replaced by the result.
        bool undo;
        // One operation set all four.
        bool joined;
    };

    bool IsCompare(Math math) { return math >= Math::Tst && math <= Math::Cmn; }

    bool IsLogical(Math math)
    {
        return math == Math::And || math == Math::Eor || math == Math::Tst || math == Math::Teq || math >= Math::Orr;
    }

    bool ReadsCarry(const Operation& op)
    {
        return op.kind == Kind::Data && (op.math == Math::Adc || op.math == Math::Sbc || op.math == Math::Rsc || op.shift == Shift::RotateCarry);
    }

    // Instructions are at even addresses, so bit 0 is free for the instruction set.
    Types::U64 LocationOf(const Types::U8* code, bool thumb) { return reinterpret_cast<Types::U64>(code) | (thumb ? 1u : 0u); }

    Types::U8* Aligned(Types::U8* address, Types::U64 bytes)
    {
        return reinterpret_cast<Types::U8*>((reinterpret_cast<Types::U64>(address) + bytes - 1u) & ~(bytes - 1u));
    }

    Types::U32 JumpIndex(Types::U32 key)
    {
        return ((key ^ (key >> JUMP_FOLD_SHIFT)) >> 1) & (JUMP_ENTRIES - 1u);
    }
}

struct Arm32Translator::Cache
{
    bool parallel;
    Arm32Translator::Counts* helped;
    Types::U8* memory;
    // Where the next block goes, in each of the three parts of the memory.
    Types::U8* code;
    Types::U8* cold;
    Types::U8* data;
    Types::U32 blocks;
    Types::U32 exitCount;
    // The common ways into and out of emitted code.
    void (*enter)(Arm32::State* state, const Types::U8* body);
    const Types::U8* leave;
    const Types::U8* leaveStopped;
    const Types::U8* leaveUntied;
    const Types::U8* lookup;
    Types::U8* firstCode;
    // The way out that brought the last run back, to be tied if the next run starts where it leads.
    const Exit* untied;
    // Of the thread's fast translation tables.
    const Mmu::FastEntry* readEntries;
    Types::I32 writeDistance;
    const Types::U64* readWords;
    const Types::U64* writeWords;
    const Types::U64* losses;
    Types::U64* executed;
    Types::U64 seenLosses;
    Types::U32 lossNumber;
    Entry entries[TABLE_ENTRIES];
    Types::U8 hot[HOT_ENTRIES];
    Arm32Translator::Jump jumps[JUMP_ENTRIES];
    // Behind the three parts of the memory, which the system gives page by page as it is used.
    Exit* exits;
};

namespace
{
    // What emitted code calls for an instruction that touches nothing but registers and has no code of its own.
    Types::U32 RunRegisterOnly(Arm32::State* state, Types::U32 raw, Types::U32 thumb, Types::U32 vector)
    {
        const Frame* frame = reinterpret_cast<const Frame*>(reinterpret_cast<const Types::U8*>(state) - offsetof(Frame, state));
        Arm32Internal::Context context = {*state, *frame->context.core, 0, 0, Arm32::Result::Continue, nullptr};

        if (__builtin_expect(frame->context.helped != nullptr, 0)) ++(*frame->context.helped)[raw | (Types::U64(thumb) << 32)];

        const bool done = vector != 0 ? Arm32Internal::ExecuteFloating(context, raw)
                          : thumb != 0 ? Arm32Internal::ExecuteThumbWide(context, raw)
                                       : Arm32Internal::ExecuteArm(context, raw);

        return done && context.result == Arm32::Result::Continue ? 1 : 0;
    }

    class BlockBuilder
    {
    public:
        BlockBuilder(Arm32Translator::Cache& owner, Block& target, const Types::U8* location, bool isThumb)
            : cache(owner), block(target), code(location), emit(owner.code), thumb(isThumb)
        {
        }

        // Fills the block and takes the memory its code needs. block.count == 0: not even the first instruction can be translated.
        void Build(Types::U32 available)
        {
            pageOffset = static_cast<Types::U32>(reinterpret_cast<Types::U64>(code) & Types::PAGE_MASK);
            Decode(available);

            block.count = count;
            block.codeBytes = offsets[count];

            if (count == 0) return;

            EmitEntry();

            for (index = 0; index < count;) EmitNext();

            if (!ended) EmitEnd();

            cache.code = Aligned(emit.cursor, 16);
            emit.cursor = cache.cold;
            EmitSideExits();
            EmitDetours();
            EmitStops();
            EmitSwitches();
            cache.cold = emit.cursor;
        }

    private:
        // What follows a block that does not end in a branch.
        enum class Following
        {
            Interpreter,
            SamePage,
            NextPage
        };

        struct Stop
        {
            Types::U8* jumps[4];
            Types::U32 count;
            FlagState flags;
        };

        // An instruction the interpreter's code does after all: its operands need more care than the code in line takes.
        struct Detour
        {
            Types::U8* jumps[6];
            Types::U32 count;
            const Types::U8* back;
        };

        struct SideExit
        {
            Types::U8* jump;
            Types::U32 index;
            FlagState flags;
        };

        Arm32Translator::Cache& cache;
        Block& block;
        // The code being translated.
        const Types::U8* const code;
        Assembler emit;
        const bool thumb;
        Types::U32 pageOffset = 0;

        Operation operations[MAX_INSTRUCTIONS];
        // Bytes from the start of the block to each instruction, and to the one after the last.
        Types::U32 offsets[MAX_INSTRUCTIONS + 1] = {};
        Types::U32 count = 0;
        bool ended = false;
        Following following = Following::Interpreter;
        // Bits of an IT block that is still open after the last instruction.
        Types::U32 openBlock = 0;

        Types::U32 index = 0;
        // The instruction being emitted may be skipped by the code after it.
        bool inGroup = false;
        bool reservationCleared = false;
        FlagState flags = {};
        HostFlags held = HostFlags::None;
        Stop stops[MAX_INSTRUCTIONS] = {};
        Detour detours[MAX_INSTRUCTIONS] = {};
        SideExit sideExits[MAX_INSTRUCTIONS];
        Types::U32 sideExitCount = 0;
        // Indirect branches to the other instruction set.
        Types::U8* switches[MAX_INSTRUCTIONS];
        Types::U32 switchCount = 0;

        // ---- decoding
        static Types::U32 NextBlockState(Types::U32 state) { return (state & 7u) != 0 ? (state & 0xE0u) | ((state << 1) & 0x1Fu) : 0u; }

        // Decodes until something the interpreter has to do, an unconditional branch, or the end of the page or of the room.
        void Decode(Types::U32 available)
        {
            Types::U32 state = 0;

            while (true)
            {
                const Types::U32 offset = offsets[count];

                if (offset >= available)
                {
                    following = Following::NextPage;
                    break;
                }

                if (count == MAX_INSTRUCTIONS)
                {
                    following = Following::SamePage;
                    break;
                }

                Operation op = Fetch(offset, available, state != 0);
                const bool last = state == 0 || (state & 7u) == 0;

                if (op.kind == Kind::Refused || (!last && Arm32Decoder::WritesPc(op))) break;
                // A branch to itself is something the caller wants to see.
                if (op.kind == Kind::Branch && op.displacement == 0) break;

                if (op.kind == Kind::If && !BlockFits(offset, available, op.immediate)) break;

                op.block = static_cast<Types::U8>(state);
                if (state != 0) op.condition = static_cast<Types::U8>(state >> 4);
                state = op.kind == Kind::If ? op.immediate : NextBlockState(state);

                operations[count] = op;
                count = count + 1;
                offsets[count] = offset + op.length;
                block.stores = block.stores || op.kind == Kind::Store || op.kind == Kind::StorePair || op.kind == Kind::StoreMultiple || op.kind == Kind::VectorStore;

                if (op.condition == Arm32Decoder::ALWAYS && op.kind != Kind::CompareBranch && Arm32Decoder::WritesPc(op))
                {
                    ended = true;
                    break;
                }
            }

            openBlock = state;
        }

        Operation Fetch(Types::U32 offset, Types::U32 available, bool conditional) const
        {
            Types::U32 raw = 0;

            if (!thumb)
            {
                std::memcpy(&raw, code + offset, 4);
                return Arm32Decoder::DecodeArm(raw);
            }

            Types::U16 halves[2] = {};

            std::memcpy(&halves[0], code + offset, 2);
            if (!Arm32Decoder::IsWideThumb(halves[0])) return Arm32Decoder::DecodeThumb(halves[0], conditional);

            // Half of it is in the next page.
            if (offset + 4u > available) return {};

            std::memcpy(&halves[1], code + offset + 2, 2);

            return Arm32Decoder::DecodeThumbWide((Types::U32(halves[0]) << 16) | halves[1], conditional);
        }

        // Whether all the instructions of the IT block at "offset" can go in here, translated or not.
        bool BlockFits(Types::U32 offset, Types::U32 available, Types::U32 state) const
        {
            Types::U32 inside = 0;
            Types::U32 next = offset + 2;

            for (; state != 0; state = NextBlockState(state))
            {
                Types::U16 half = 0;

                if (next + 2u > available) return false;

                std::memcpy(&half, code + next, 2);
                next += Arm32Decoder::IsWideThumb(half) ? 4u : 2u;
                inside = inside + 1;
            }

            return next <= available && count + 1u + inside <= MAX_INSTRUCTIONS;
        }

        // ---- the parts around the instructions
        void ContextOperation(bool wide, Types::U32 opcode, Types::U32 reg, std::size_t field) { emit.Memory(0, wide, opcode, 1, reg, RBP, InContext(field)); }

        void StoreConstant(Types::I32 offset, Types::U32 value)
        {
            emit.Memory(0, false, 0xC7, 1, 0, RBP, offset);
            emit.Word(value);
        }

        void AddConstant(Types::I32 offset, Types::U32 value)
        {
            if (value == 0) return;

            const Types::I32 signedValue = static_cast<Types::I32>(value);
            const bool small = signedValue >= -128 && signedValue <= 127;

            emit.Memory(0, false, small ? 0x83 : 0x81, 1, 0, RBP, offset);
            if (small) emit.Byte(value);
            else emit.Word(value);
        }

        void LeaveIf(Types::U32 condition) { Assembler::Patch(emit.Jump(condition), cache.leave); }

        // Entry from another block: may this one run now?
        void EmitEntry()
        {
            block.entry = emit.cursor;
            emit.MoveImmediate(RAX, reinterpret_cast<Types::U64>(Translator::CodeEpoch(block.source)));
            emit.Memory(0, false, 0x8B, 1, RAX, RAX, 0);
            emit.Relative(false, 0x3B, 1, RAX, &block.epoch);
            LeaveIf(CC_NE);
            ContextOperation(true, 0x8B, RCX, offsetof(Context, signals));
            emit.Memory(0, false, 0x8B, 1, RCX, RCX, 0);
            ContextOperation(false, 0x85, RCX, offsetof(Context, signalMask));
            LeaveIf(CC_NE);
            emit.Memory(0, false, 0x8B, 1, RAX, RBP, OFFSET_BUDGET);
            emit.ArithmeticImmediate(false, 5, RAX, count, RCX);
            LeaveIf(CC_B);
            emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_BUDGET);
            block.body = emit.cursor;
        }

        // Records the way out after instruction "last" and returns it.
        Exit& NewExit(Types::U32 last, Types::I32 distance, bool indirect)
        {
            const Types::U32 number = cache.exitCount;
            Exit& exit = cache.exits[number];

            cache.exitCount = number + 1;
            exit = {nullptr, 0, InstructionWord(last), distance, operations[last].length, indirect};
            StoreConstant(OFFSET_EXIT, number);

            return exit;
        }

        // As Arm32::Step leaves it in state.instruction.
        Types::U32 InstructionWord(Types::U32 at) const
        {
            Types::U32 word = 0;

            if (!thumb)
            {
                std::memcpy(&word, code + offsets[at], 4);
                return word;
            }

            return operations[at].raw;
        }

        // Goes on to the block at guest address eax, with bit 0 set for T32 code, when the jump table has it.
        static void EmitLookup(Assembler& emit, const Types::U8* leave)
        {
            emit.MoveRegister(false, RCX, RAX);
            emit.ShiftImmediate(false, 5, RCX, JUMP_FOLD_SHIFT);
            emit.Arithmetic(false, 6, RCX, RAX);
            emit.ArithmeticImmediate(false, 4, RCX, (JUMP_ENTRIES - 1u) << 1, RDX);
            emit.Memory(0, true, 0x8B, 1, RDX, RBP, InContext(offsetof(Context, jumps)));
            emit.Indexed(0, true, 0x8D, 1, RCX, RDX, RCX, 3, 0);
            emit.Memory(0, true, 0x8B, 1, RDX, RBP, InContext(offsetof(Context, jumpToken)));
            emit.Arithmetic(true, 1, RDX, RAX);
            emit.Memory(0, true, 0x39, 1, RDX, RCX, offsetof(Arm32Translator::Jump, key));
            Assembler::Patch(emit.Jump(CC_NE), leave);
            emit.Memory(0, false, 0xFF, 1, 4, RCX, offsetof(Arm32Translator::Jump, entry)); // jmp [rcx + entry]
        }

        // Leaves for "target", in bytes from the start of the block, after instruction "last".
        void ExitDirect(Types::U32 last, Types::I32 target, bool toggle)
        {
            const Types::I32 inPage = static_cast<Types::I32>(pageOffset) + target;
            const Types::I32 distance = target - static_cast<Types::I32>(offsets[last]);

            AddConstant(OFFSET_BUDGET, count - (last + 1u));

            if (!toggle && inPage >= 0 && inPage < static_cast<Types::I32>(Types::PAGE_SIZE))
            {
                AddConstant(OFFSET_PC, static_cast<Types::U32>(target));

                Exit& exit = NewExit(last, distance, false);

                exit.site = emit.Jump(CC_ALWAYS);
                exit.target = LocationOf(code + target, thumb);
                Assembler::Patch(exit.site, cache.leaveUntied);
                return;
            }

            NewExit(last, distance, false);
            emit.Memory(0, false, 0x8B, 1, RAX, RBP, OFFSET_PC);
            emit.ArithmeticImmediate(false, 0, RAX, static_cast<Types::U32>(target), RCX);
            emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_PC);
            if (toggle) ToggleSet();
            if (thumb != toggle) emit.ArithmeticImmediate(false, 1, RAX, 1, RCX);
            EmitLookup(emit, cache.leave);
        }

        void ToggleSet()
        {
            emit.Memory(0, false, 0x83, 1, 6, RBP, OFFSET_CPSR);
            emit.Byte(Arm32Internal::FLAG_T);
        }

        // Leaves for the guest address in eax. "exchange": its bit 0 chooses the instruction set.
        void ExitIndirect(bool exchange)
        {
            emit.Memory(0, false, 0x8B, 1, RCX, RBP, OFFSET_PC);
            ContextOperation(false, 0x89, RCX, offsetof(Context, previousPc));
            AddConstant(OFFSET_BUDGET, count - (index + 1u));
            NewExit(index, static_cast<Types::I32>(offsets[index]), true);

            if (exchange)
            {
                emit.Byte(0xA8); emit.Byte(1); // test al, 1
                switches[switchCount++] = emit.Jump(thumb ? CC_E : CC_NE);
            }
            else
            {
                emit.ArithmeticImmediate(false, 1, RAX, 1, RCX);
            }

            StoreTarget(thumb);
            EmitLookup(emit, cache.leave);
        }

        // The address in eax becomes the pc, and stays in eax with bit 0 set for T32 code.
        void StoreTarget(bool toThumb)
        {
            if (toThumb)
            {
                emit.Memory(0, false, 0x8D, 1, RCX, RAX, -1);
                emit.Memory(0, false, 0x89, 1, RCX, RBP, OFFSET_PC);
                return;
            }

            emit.ArithmeticImmediate(false, 4, RAX, ~3u, RCX);
            emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_PC);
        }

        void EmitSwitches()
        {
            if (switchCount == 0) return;

            for (Types::U32 jump = 0; jump < switchCount; ++jump) Assembler::Patch(switches[jump], emit.cursor);

            ToggleSet();
            StoreTarget(!thumb);
            Assembler::Patch(emit.Jump(CC_ALWAYS), cache.lookup);
        }

        // Leaves before instruction "at", which is the interpreter's.
        void ExitStopped(Types::U32 at, const FlagState& state, Types::U32 blockState)
        {
            StoreFlags(state);
            AddConstant(OFFSET_BUDGET, count - at);

            if (at != 0)
            {
                AddConstant(OFFSET_PC, offsets[at]);
                NewExit(at - 1u, static_cast<Types::I32>(offsets[at] - offsets[at - 1u]), false);
            }

            if (blockState != 0)
            {
                emit.Memory(0, false, 0x81, 1, 1, RBP, OFFSET_CPSR);
                emit.Word(((blockState & 3u) << 25) | ((blockState & 0xFCu) << 8));
            }

            Assembler::Patch(emit.Jump(CC_ALWAYS), cache.leaveStopped);
        }

        void EmitEnd()
        {
            if (following == Following::Interpreter)
            {
                ExitStopped(count, flags, openBlock);
                return;
            }

            StoreFlags(flags);
            ExitDirect(count - 1u, static_cast<Types::I32>(offsets[count]), false);
        }

        void EmitSideExits()
        {
            for (Types::U32 number = 0; number < sideExitCount; ++number)
            {
                const SideExit& side = sideExits[number];

                Assembler::Patch(side.jump, emit.cursor);
                StoreFlags(side.flags);
                ExitDirect(side.index, static_cast<Types::I32>(offsets[side.index]) + operations[side.index].displacement, false);
            }
        }

        void EmitStops()
        {
            for (Types::U32 at = 0; at < count; ++at)
            {
                const Stop& stop = stops[at];

                if (stop.count == 0) continue;

                for (Types::U32 jump = 0; jump < stop.count; ++jump) Assembler::Patch(stop.jumps[jump], emit.cursor);

                ExitStopped(at, stop.flags, operations[at].block);
            }
        }

        void DetourIf(Types::U32 condition)
        {
            Detour& detour = detours[index];

            detour.jumps[detour.count++] = emit.Jump(condition);
        }

        void EmitDetours()
        {
            for (index = 0; index < count; ++index)
            {
                const Detour& detour = detours[index];

                if (detour.count == 0) continue;

                for (Types::U32 jump = 0; jump < detour.count; ++jump) Assembler::Patch(detour.jumps[jump], emit.cursor);

                CallHelper(operations[index].raw, true);
                emit.Memory(0, false, 0xAE0F, 2, 2, RBP, InContext(offsetof(Context, plainStatus))); // ldmxcsr
                Assembler::Patch(emit.Jump(CC_ALWAYS), detour.back);
            }
        }

        // When the condition holds, leaves the block before the current instruction.
        void StopIf(Types::U32 condition)
        {
            Stop& stop = stops[index];

            if (stop.count == 0) stop.flags = flags;
            stop.jumps[stop.count++] = emit.Jump(condition);
        }

        // ---- registers and operands
        void Load(Types::U32 target, Types::U32 n)
        {
            if (HOST_OF[n] == IN_MEMORY) emit.Memory(0, false, 0x8B, 1, target, RBP, RegisterOffset(n));
            else if (HOST_OF[n] != target) emit.MoveRegister(false, target, HOST_OF[n]);
        }

        void Store(Types::U32 n, Types::U32 source)
        {
            if (HOST_OF[n] == IN_MEMORY) emit.Memory(0, false, 0x89, 1, source, RBP, RegisterOffset(n));
            else if (HOST_OF[n] != source) emit.MoveRegister(false, HOST_OF[n], source);
        }

        // The host register that holds a guest register, after loading it into "scratch" when it has none.
        Types::U32 Use(Types::U32 n, Types::U32 scratch)
        {
            if (HOST_OF[n] != IN_MEMORY) return HOST_OF[n];

            Load(scratch, n);

            return scratch;
        }

        // Where to compute the value of a guest register; Store then puts it in its place.
        static Types::U32 Target(Types::U32 n, Types::U32 scratch) { return HOST_OF[n] != IN_MEMORY ? HOST_OF[n] : scratch; }

        // What the instruction reads as its pc, in bytes from the start of the block.
        Types::I32 PcDistance(bool aligned) const
        {
            const Types::U32 distance = offsets[index] + (thumb ? 4u : 8u);

            return static_cast<Types::I32>(aligned ? ((pageOffset + distance) & ~3u) - pageOffset : distance);
        }

        void LoadPc(Types::U32 target, Types::I32 distance)
        {
            emit.Memory(0, false, 0x8B, 1, target, RBP, OFFSET_PC);
            if (distance != 0) emit.Memory(0, false, 0x8D, 1, target, target, distance);
        }

        void LoadOperand(Types::U32 target, const Operand& operand)
        {
            if (operand.type == Operand::Type::Immediate) emit.MoveImmediate(target, operand.value);
            else if (operand.type == Operand::Type::Guest) Load(target, operand.value);
            else if (operand.value != target) emit.MoveRegister(false, target, operand.value);
        }

        // target = target <group> operand
        void Apply(Types::U32 group, Types::U32 target, const Operand& operand)
        {
            if (operand.type == Operand::Type::Immediate) emit.ArithmeticImmediate(false, group, target, operand.value, RCX);
            else if (operand.type == Operand::Type::Host) emit.Arithmetic(false, group, target, operand.value);
            else if (HOST_OF[operand.value] != IN_MEMORY) emit.Arithmetic(false, group, target, HOST_OF[operand.value]);
            else emit.Memory(0, false, (group << 3) | 3u, 1, target, RBP, RegisterOffset(operand.value));
        }

        static bool Occupies(const Operand& operand, Types::U32 host)
        {
            if (operand.type == Operand::Type::Host) return operand.value == host;

            return operand.type == Operand::Type::Guest && HOST_OF[operand.value] == host;
        }

        // target = left <group> right, with the host flags of that operation.
        void Combine(Types::U32 group, bool commutative, Types::U32 target, const Operand& left, const Operand& right)
        {
            if (Occupies(right, target) && !Occupies(left, target))
            {
                if (commutative)
                {
                    Apply(group, target, left);
                    return;
                }

                Operand subtrahend = right;

                if (Occupies(right, RAX))
                {
                    emit.MoveRegister(false, RDX, RAX);
                    subtrahend = HostRegister(RDX);
                }

                LoadOperand(RAX, left);
                Apply(group, RAX, subtrahend);
                if (target != RAX) emit.MoveRegister(false, target, RAX);
                return;
            }

            LoadOperand(target, left);
            Apply(group, target, right);
        }

        // ---- flags
        void SetByte(Types::U32 condition, Types::I32 offset) { emit.Memory(0, false, 0x0Fu | ((0x90u | condition) << 8), 2, 0, RBP, offset); }

        // C and V from the host flags of an addition or subtraction, which stay as they are. Uses rcx.
        void StoreCarryFromHost(bool subtract)
        {
            emit.Registers(false, 0x0Fu | ((0x90u | (subtract ? CC_AE : CC_B)) << 8), 2, 0, 1);  // setcc cl
            emit.Registers(false, 0x0Fu | ((0x90u | CC_O) << 8), 2, 0, 5);                       // seto ch
            emit.Memory(0x66, false, 0x89, 1, RCX, RBP, OFFSET_CARRY);
        }

        // The host flags of the operation that set C and V, and its result in eax when it is asked for. Uses rax.
        void Recompute(const FlagState& state, bool needsResult)
        {
            const bool subtract = state.carry == FlagState::Source::Difference;

            if (state.undo)
            {
                LoadOperand(RAX, state.carryLeft);
                Apply(subtract ? 0 : 5, RAX, state.carryRight);
                Apply(subtract ? 5 : 0, RAX, state.carryRight);
                return;
            }

            if (subtract && !needsResult && state.carryLeft.type == Operand::Type::Guest && HOST_OF[state.carryLeft.value] != IN_MEMORY)
            {
                Apply(7, HOST_OF[state.carryLeft.value], state.carryRight);
                return;
            }

            LoadOperand(RAX, state.carryLeft);
            Apply(subtract ? 5 : 0, RAX, state.carryRight);
        }

        void StoreResult(const FlagState& state)
        {
            switch (state.result)
            {
                case FlagState::Source::Stored: return;
                case FlagState::Source::Value:
                    if (state.resultLeft.type == Operand::Type::Immediate)
                    {
                        StoreConstant(OFFSET_RESULT, state.resultLeft.value);
                        return;
                    }
                    emit.Memory(0, false, 0x89, 1, Use(state.resultLeft.value, RAX), RBP, OFFSET_RESULT);
                    return;
                default: break;
            }

            LoadOperand(RAX, state.resultLeft);
            Apply(state.result == FlagState::Source::Difference ? 5 : state.result == FlagState::Source::Sum ? 0 : 4, RAX, state.resultRight);
            emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_RESULT);
        }

        void StoreCarry(const FlagState& state)
        {
            if (state.carry == FlagState::Source::Stored) return;

            if (state.carry == FlagState::Source::Value)
            {
                emit.Memory(0x66, false, 0xC7, 1, 0, RBP, OFFSET_CARRY);
                emit.Byte(state.carryLeft.value & 0xFFu);
                emit.Byte(state.carryLeft.value >> 8);
                return;
            }

            Recompute(state, false);
            StoreCarryFromHost(state.carry == FlagState::Source::Difference);
        }

        // Puts all the flags in the context. Uses rax and rcx.
        void StoreFlags(const FlagState& state)
        {
            const bool together = state.joined && state.result == state.carry && !state.undo &&
                                  (state.carry == FlagState::Source::Difference || state.carry == FlagState::Source::Sum);

            if (!together)
            {
                StoreResult(state);
                StoreCarry(state);
                return;
            }

            Recompute(state, true);
            emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_RESULT);
            StoreCarryFromHost(state.carry == FlagState::Source::Difference);
        }

        // The same, for the instructions that follow.
        void SettleFlags()
        {
            StoreFlags(flags);
            // What Recompute left in the host flags could still serve, but only when it ran: do not count on it.
            if (flags.result != FlagState::Source::Stored || flags.carry != FlagState::Source::Stored) held = HostFlags::None;
            flags.result = FlagState::Source::Stored;
            flags.carry = FlagState::Source::Stored;
        }

        void SettleResult()
        {
            if (flags.result == FlagState::Source::Stored) return;

            StoreResult(flags);
            flags.result = FlagState::Source::Stored;
            held = HostFlags::None;
        }

        void SettleCarry()
        {
            if (flags.carry == FlagState::Source::Stored) return;

            StoreCarry(flags);
            flags.carry = FlagState::Source::Stored;
            held = HostFlags::None;
        }

        static bool Among(const Operand& operand, Types::U32 registers)
        {
            return operand.type == Operand::Type::Guest && ((registers >> operand.value) & 1u) != 0;
        }

        bool ResultDependsOn(Types::U32 registers) const
        {
            if (flags.result == FlagState::Source::Stored) return false;

            return Among(flags.resultLeft, registers) || (flags.result != FlagState::Source::Value && Among(flags.resultRight, registers));
        }

        bool CarryDependsOn(Types::U32 registers) const
        {
            if (flags.carry != FlagState::Source::Difference && flags.carry != FlagState::Source::Sum) return false;

            return Among(flags.carryLeft, registers) || Among(flags.carryRight, registers);
        }

        // Before the registers change: computes what depends on them. The flags about to be replaced do not matter.
        void SettleBefore(Types::U32 registers, bool replacesResult, bool replacesCarry)
        {
            const bool result = !replacesResult && ResultDependsOn(registers);
            const bool carry = !replacesCarry && CarryDependsOn(registers);

            if (result && carry) SettleFlags();
            else if (result) SettleResult();
            else if (carry) SettleCarry();
        }

        void ResultIs(const Operand& operand)
        {
            flags.result = FlagState::Source::Value;
            flags.resultLeft = operand;
            flags.joined = false;
        }

        // The flags are those of left - right or left + right, whose operands are still there. "undo": left holds the result.
        void FlagsOf(bool subtract, const Operand& left, const Operand& right, bool undo)
        {
            const FlagState::Source source = subtract ? FlagState::Source::Difference : FlagState::Source::Sum;

            flags.joined = true;
            flags.undo = undo;

            if (right == Immediate(0))
            {
                // Nothing to borrow or to carry.
                flags.carry = FlagState::Source::Value;
                flags.carryLeft = Immediate(subtract ? 1 : 0);
                flags.undo = false;
                flags.result = FlagState::Source::Value;
                flags.resultLeft = left;
                return;
            }

            flags.carry = source;
            flags.carryLeft = left;
            flags.carryRight = right;
            flags.result = undo ? FlagState::Source::Value : source;
            flags.resultLeft = left;
            flags.resultRight = right;
        }

        static Types::U32 DirectCondition(Types::U32 condition, HostFlags host)
        {
            static constexpr Types::U32 AFTER_SUBTRACT[14] = {CC_E, CC_NE, CC_AE, CC_B, CC_S, CC_NS, CC_O, CC_NO, CC_A, CC_BE, CC_GE, CC_L, CC_G, CC_LE};
            static constexpr Types::U32 AFTER_ADD[14] = {CC_E, CC_NE, CC_B, CC_AE, CC_S, CC_NS, CC_O, CC_NO, CC_NEVER, CC_NEVER, CC_GE, CC_L, CC_G, CC_LE};
            static constexpr Types::U32 AFTER_LOGIC[14] = {CC_E, CC_NE, CC_NEVER, CC_NEVER, CC_S, CC_NS, CC_NEVER,
                                                           CC_NEVER, CC_NEVER, CC_NEVER, CC_NEVER, CC_NEVER, CC_NEVER, CC_NEVER};

            if (host == HostFlags::Subtract) return AFTER_SUBTRACT[condition];
            if (host == HostFlags::Add) return AFTER_ADD[condition];
            if (host == HostFlags::Logic) return AFTER_LOGIC[condition];

            return CC_NEVER;
        }

        // Emits what makes the host flags those of the guest, as far as the condition needs, without going through the context.
        HostFlags Recover(Types::U32 condition)
        {
            const Types::U32 test = condition >> 1;
            const bool signOrZero = test == 0 || test == 2;

            if (flags.joined && (flags.carry == FlagState::Source::Difference || flags.carry == FlagState::Source::Sum))
            {
                Recompute(flags, false);
                return flags.carry == FlagState::Source::Difference ? HostFlags::Subtract : HostFlags::Add;
            }

            if (flags.result == FlagState::Source::Value && flags.resultLeft.type == Operand::Type::Guest)
            {
                const bool constant = flags.joined && flags.carry == FlagState::Source::Value;

                if (!signOrZero && !constant) return HostFlags::None;

                CompareWithZero(flags.resultLeft.value);

                return constant && flags.carryLeft.value == 1 ? HostFlags::Subtract : HostFlags::Logic;
            }

            if (!signOrZero) return HostFlags::None;

            if (flags.result == FlagState::Source::And)
            {
                const Types::U32 left = Use(flags.resultLeft.value, RAX);

                if (flags.resultRight.type == Operand::Type::Immediate)
                {
                    emit.Registers(false, 0xF7, 1, 0, left);
                    emit.Word(flags.resultRight.value);
                }
                else
                {
                    emit.Registers(false, 0x85, 1, Use(flags.resultRight.value, RCX), left);
                }

                return HostFlags::Logic;
            }

            return HostFlags::None;
        }

        // cmp register, 0
        void CompareWithZero(Types::U32 n)
        {
            if (HOST_OF[n] == IN_MEMORY) emit.Memory(0, false, 0x83, 1, 7, RBP, RegisterOffset(n));
            else emit.Registers(false, 0x83, 1, 7, HOST_OF[n]);

            emit.Byte(0);
        }

        // Emits what is needed for the guest condition to be the returned host condition. Uses rax and rcx.
        Types::U32 Test(Types::U32 condition)
        {
            Types::U32 direct = DirectCondition(condition, held);

            if (direct != CC_NEVER) return direct;

            held = Recover(condition);
            direct = DirectCondition(condition, held);

            if (direct != CC_NEVER) return direct;

            const Types::U32 test = condition >> 1;
            const bool inverted = (condition & 1u) != 0;

            if (test == 0 || test == 2) SettleResult();
            else if (test == 1 || test == 3) SettleCarry();
            else SettleFlags();

            held = HostFlags::None;

            switch (test)
            {
                case 0:
                    CompareContext(OFFSET_RESULT, 0x83);
                    return inverted ? CC_NE : CC_E;
                case 1:
                    CompareContext(OFFSET_CARRY, 0x80);
                    return inverted ? CC_E : CC_NE;
                case 2:
                    CompareContext(OFFSET_RESULT, 0x83);
                    return inverted ? CC_NS : CC_S;
                case 3:
                    CompareContext(OFFSET_OVERFLOW, 0x80);
                    return inverted ? CC_E : CC_NE;
                case 4:
                    // C and not Z: -C has a bit in common with the result.
                    emit.Memory(0, false, 0xB60F, 2, RAX, RBP, OFFSET_CARRY);
                    emit.Registers(false, 0xF7, 1, 3, RAX);
                    emit.Memory(0, false, 0x85, 1, RAX, RBP, OFFSET_RESULT);
                    return inverted ? CC_E : CC_NE;
                default:
                    // The sign of the result, turned round by V.
                    emit.Memory(0, false, 0xB60F, 2, RAX, RBP, OFFSET_OVERFLOW);
                    emit.ShiftImmediate(false, 4, RAX, 31);
                    emit.Memory(0, false, 0x33, 1, RAX, RBP, OFFSET_RESULT);
                    if (test == 5) return inverted ? CC_S : CC_NS;

                    emit.ShiftImmediate(false, 7, RAX, 31);
                    emit.Registers(false, 0xF7, 1, 2, RAX);
                    emit.Memory(0, false, 0x85, 1, RAX, RBP, OFFSET_RESULT);
                    return inverted ? CC_E : CC_NE;
            }
        }

        void CompareContext(Types::I32 offset, Types::U32 opcode)
        {
            emit.Memory(0, false, opcode, 1, 7, RBP, offset);
            emit.Byte(0);
        }

        // ---- one instruction, or several under one condition
        static bool IsSideExit(const Operation& op) { return op.kind == Kind::Branch && op.condition != Arm32Decoder::ALWAYS && !op.link && !op.toggle; }

        void EmitNext()
        {
            const Operation& op = operations[index];

            if (IsSideExit(op))
            {
                AddSideExit(Test(op.condition));
                index = index + 1;
                return;
            }

            if (op.condition == Arm32Decoder::ALWAYS)
            {
                EmitOperation(op);
                index = index + 1;
                return;
            }

            EmitGroup(op.condition);
        }

        void AddSideExit(Types::U32 condition)
        {
            SideExit& side = sideExits[sideExitCount++];

            side.jump = emit.Jump(condition);
            side.index = index;
            side.flags = flags;
        }

        // The instructions from here on that share a condition, up to one that may change it.
        void EmitGroup(Types::U32 condition)
        {
            Types::U32 end = index;
            Types::U32 written = 0;
            bool writesFlags = false;
            bool readsCarry = false;

            while (end < count && operations[end].condition == condition && !IsSideExit(operations[end]))
            {
                const Operation& op = operations[end];

                written |= Arm32Decoder::WrittenRegisters(op);
                writesFlags = Arm32Decoder::WritesFlags(op);
                readsCarry = readsCarry || ReadsCarry(op);
                end = end + 1;

                if (writesFlags || Arm32Decoder::WritesPc(op)) break;
            }

            // Both ways through have to agree on where the flags are.
            const Types::U32 host = PrepareGroup(condition, written, writesFlags, readsCarry);
            Types::U8* skip = emit.Jump(host ^ 1u);

            inGroup = true;
            for (; index < end; ++index) EmitOperation(operations[index]);
            inGroup = false;

            if (writesFlags) SettleFlags();

            Assembler::Patch(skip, emit.cursor);
            held = HostFlags::None;
        }

        Types::U32 PrepareGroup(Types::U32 condition, Types::U32 written, bool writesFlags, bool readsCarry)
        {
            if (writesFlags) SettleFlags();
            else SettleBefore(written, false, false);

            if (readsCarry) SettleCarry();

            return Test(condition);
        }

        void EmitOperation(const Operation& op)
        {
            const bool writesFlags = Arm32Decoder::WritesFlags(op);

            if (op.kind == Kind::Nop || op.kind == Kind::If) return;

            if (op.kind == Kind::Data)
            {
                EmitData(op);
                return;
            }

            held = HostFlags::None;
            SettleBefore(Arm32Decoder::WrittenRegisters(op), writesFlags && op.kind != Kind::ReadStatus, false);

            switch (op.kind)
            {
                case Kind::Barrier: if (cache.parallel) Fence(); break;
                case Kind::ClearExclusive: ClearReservation(); break;
                case Kind::MoveTop: EmitMoveTop(op); break;
                case Kind::Address:
                {
                    const Types::U32 target = Target(op.rd, RAX);

                    LoadPc(target, PcDistance(true) + static_cast<Types::I32>(op.immediate));
                    Store(op.rd, target);
                    break;
                }
                case Kind::Multiply: EmitMultiply(op); break;
                case Kind::MultiplyLong:
                case Kind::MultiplyAddTwo: EmitMultiplyLong(op); break;
                case Kind::MultiplyHalves: EmitMultiplyHalves(op); break;
                case Kind::MultiplyTop: EmitMultiplyTop(op); break;
                case Kind::Saturate: EmitSaturate(op); break;
                case Kind::SaturatingAdd: EmitSaturatingAdd(op); break;
                case Kind::AddBytes: EmitAddBytes(op); break;
                case Kind::SelectBytes: EmitSelectBytes(op); break;
                case Kind::Divide: EmitDivide(op); break;
                case Kind::CountZeros:
                case Kind::ReverseBits:
                case Kind::ReverseBytes:
                case Kind::ReverseHalves:
                case Kind::ReverseSigned: EmitReverse(op); break;
                case Kind::Extend: EmitExtend(op); break;
                case Kind::ExtractField: EmitExtractField(op); break;
                case Kind::InsertField: EmitInsertField(op); break;
                case Kind::ReadThread: EmitRead(op.rd, InState(offsetof(Arm32::State, tls))); break;
                case Kind::Load:
                case Kind::Store: EmitAccess(op); break;
                case Kind::LoadPair:
                case Kind::StorePair: EmitPair(op); break;
                case Kind::LoadMultiple:
                case Kind::StoreMultiple: EmitMultiple(op); break;
                case Kind::VectorLoad:
                case Kind::VectorStore: EmitVectorAccess(op); break;
                case Kind::LaneLoad:
                case Kind::LaneStore: EmitLane(op); break;
                case Kind::Scalar: EmitScalar(op); break;
                case Kind::VectorToCore:
                case Kind::CoreToVector: EmitVectorMove(op); break;
                case Kind::ReadStatus: EmitReadStatus(op); break;
                case Kind::WriteStatus: emit.Memory(0, false, 0x89, 1, Use(op.rd, RAX), RBP, OFFSET_FPSCR); break;
                case Kind::CoreToEveryLane:
                    Load(RCX, op.rd);
                    if (op.bytes < 4) emit.Registers(false, op.bytes == 1 ? 0xB60F : 0xB70F, 2, RCX, RCX);
                    StoreEveryLane(op.first, op.count, op.bytes);
                    break;
                case Kind::Vector: if (!EmitVector(op.immediate)) CallHelper(op.raw, true); break;
                case Kind::Helper:
                case Kind::VectorHelper: CallHelper(op.raw, op.kind == Kind::VectorHelper); break;
                case Kind::Branch: EmitBranch(op); break;
                case Kind::BranchRegister: EmitBranchRegister(op); break;
                case Kind::CompareBranch:
                    CompareWithZero(op.rn);
                    AddSideExit(op.negate ? CC_NE : CC_E);
                    break;
                case Kind::TableBranch: EmitTableBranch(op); break;
                default: break;
            }
        }

        void Fence()
        {
            emit.Byte(0x0F); emit.Byte(0xAE); emit.Byte(0xF0);
        }

        // ---- data processing
        static constexpr Types::U32 SHIFT_LEFT = 4;
        static constexpr Types::U32 SHIFT_RIGHT = 5;
        static constexpr Types::U32 SHIFT_ARITHMETIC = 7;
        static constexpr Types::U32 SHIFT_ROTATE = 1;

        static Types::U32 HostShift(Shift shift)
        {
            return shift == Shift::Left ? SHIFT_LEFT : shift == Shift::Right ? SHIFT_RIGHT : shift == Shift::Arithmetic ? SHIFT_ARITHMETIC : SHIFT_ROTATE;
        }

        // CF = C
        void LoadCarry()
        {
            emit.Memory(0, false, 0xBA0F, 2, 4, RBP, OFFSET_CARRY); // bt dword [c], 0
            emit.Byte(0);
        }

        // Shifts a host register by a constant. "setsCarry": the last bit out becomes C.
        void ShiftBy(Types::U32 host, Shift shift, Types::U32 amount, bool setsCarry)
        {
            if (shift == Shift::None) return;

            if (shift == Shift::RotateCarry)
            {
                LoadCarry();
                emit.Registers(false, 0xD1, 1, 3, host); // rcr host, 1
                if (setsCarry) SetByte(CC_B, OFFSET_CARRY);
                return;
            }

            if (amount == 32)
            {
                // Every bit becomes the last one out, or zero.
                emit.ShiftImmediate(false, SHIFT_ARITHMETIC, host, 31);

                if (setsCarry)
                {
                    emit.Registers(false, 0xF7, 1, 0, host); // test host, 1
                    emit.Word(1);
                    SetByte(CC_NE, OFFSET_CARRY);
                }

                if (shift == Shift::Right) emit.MoveImmediate(host, 0);
                return;
            }

            emit.ShiftImmediate(false, HostShift(shift), host, amount);
            if (setsCarry) SetByte(CC_B, OFFSET_CARRY);
        }

        // edx = rm shifted by the low byte of a register. Uses rax and rcx.
        void ShiftByRegister(const Operation& op, bool setsCarry)
        {
            Load(RCX, op.amount);
            Load(RDX, op.rm);

            if (!setsCarry)
            {
                switch (op.shift)
                {
                    case Shift::Rotate: emit.ShiftByCl(false, SHIFT_ROTATE, RDX); return;
                    case Shift::Arithmetic:
                        emit.Registers(false, 0xB60F, 2, RCX, RCX);
                        ClampCount(31);
                        emit.ShiftByCl(false, SHIFT_ARITHMETIC, RDX);
                        return;
                    default:
                        emit.ShiftByCl(false, HostShift(op.shift), RDX);
                        emit.Registers(false, 0x80, 1, 7, RCX); // cmp cl, 32
                        emit.Byte(32);
                        emit.Arithmetic(false, 3, RAX, RAX);    // sbb eax, eax: ones while the count is below
                        emit.Arithmetic(false, 4, RDX, RAX);
                        return;
                }
            }

            // By zero C stays as it is.
            emit.Registers(false, 0xB60F, 2, RCX, RCX);
            emit.Registers(false, 0x85, 1, RCX, RCX);
            Types::U8* none = emit.Jump(CC_E);

            switch (op.shift)
            {
                case Shift::Rotate:
                    emit.ShiftByCl(false, SHIFT_ROTATE, RDX);
                    emit.Registers(false, 0xBA0F, 2, 4, RDX); // bt edx, 31
                    emit.Byte(31);
                    SetByte(CC_B, OFFSET_CARRY);
                    break;
                case Shift::Left:
                    ClampCount(63);
                    emit.ShiftImmediate(true, SHIFT_LEFT, RDX, 32);
                    emit.ShiftByCl(true, SHIFT_LEFT, RDX);
                    SetByte(CC_B, OFFSET_CARRY);
                    emit.ShiftImmediate(true, SHIFT_RIGHT, RDX, 32);
                    break;
                case Shift::Arithmetic:
                    emit.Registers(true, 0x63, 1, RDX, RDX); // movsxd rdx, edx
                    ClampCount(63);
                    emit.ShiftByCl(true, SHIFT_ARITHMETIC, RDX);
                    SetByte(CC_B, OFFSET_CARRY);
                    break;
                default:
                    ClampCount(63);
                    emit.ShiftByCl(true, SHIFT_RIGHT, RDX);
                    SetByte(CC_B, OFFSET_CARRY);
                    break;
            }

            Assembler::Patch(none, emit.cursor);
        }

        // ecx = the smaller of ecx and the limit. Uses rax.
        void ClampCount(Types::U32 limit)
        {
            emit.MoveImmediate(RAX, limit);
            emit.Arithmetic(false, 7, RCX, RAX);
            emit.Registers(false, 0x470F, 2, RCX, RAX); // cmova ecx, eax
        }

        // The second operand. A shifted one goes to ecx, or to edx when a register holds the amount.
        Operand SecondOperand(const Operation& op, bool setsCarry)
        {
            if (op.hasImmediate)
            {
                if (setsCarry) StoreCarryBit(op.carry == Carry::Set);
                return Immediate(op.immediate);
            }

            if (op.shiftByRegister)
            {
                ShiftByRegister(op, setsCarry);
                return HostRegister(RDX);
            }

            if (op.rm == PC) LoadPc(RCX, PcDistance(false));
            else if (op.shift == Shift::None) return Guest(op.rm);
            else Load(RCX, op.rm);

            ShiftBy(RCX, op.shift, op.amount, setsCarry);

            return HostRegister(RCX);
        }

        void StoreCarryBit(bool set)
        {
            emit.Memory(0, false, 0xC6, 1, 0, RBP, OFFSET_CARRY);
            emit.Byte(set ? 1 : 0);
        }

        void EmitData(const Operation& op)
        {
            const bool logical = IsLogical(op.math);
            const bool compare = IsCompare(op.math);
            const bool toPc = op.rd == PC && !compare;
            const bool setsCarry = op.flags && logical && (op.hasImmediate ? op.carry != Carry::Keep : op.shift != Shift::None);

            if (setsCarry || ReadsCarry(op)) SettleCarry();
            if (!compare && !toPc) SettleBefore(1u << op.rd, op.flags, op.flags && !logical);
            // A way out in the middle of a group must not change where the flags are for the others.
            if (toPc) StoreFlags(flags);

            held = HostFlags::None;

            if (!op.flags && EmitAddress(op)) return;

            const Operand right = SecondOperand(op, setsCarry);

            if (compare && EmitCompare(op, right)) return;

            if (op.math == Math::Mov || op.math == Math::Mvn)
            {
                EmitMove(op, right);
                return;
            }

            const Types::U32 target = compare || toPc ? static_cast<Types::U32>(RAX) : Target(op.rd, RAX);
            Operand left = Guest(op.rn);

            if (op.rn == PC)
            {
                LoadPc(RAX, PcDistance(false));
                left = HostRegister(RAX);
            }

            switch (op.math)
            {
                case Math::And:
                case Math::Tst: Combine(4, true, target, left, right); break;
                case Math::Eor:
                case Math::Teq: Combine(6, true, target, left, right); break;
                case Math::Orr: Combine(1, true, target, left, right); break;
                case Math::Bic: Combine(4, true, target, left, Inverted(right)); break;
                case Math::Orn: Combine(1, true, target, left, Inverted(right)); break;
                default:
                    EmitArithmetic(op, target, left, right);
                    if (toPc) ExitIndirect(true);
                    return;
            }

            if (toPc)
            {
                ExitIndirect(true);
                return;
            }

            if (!compare) Store(op.rd, target);
            if (!op.flags) return;

            if (compare)
            {
                emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_RESULT);
                flags.result = FlagState::Source::Stored;
                flags.joined = false;
            }
            else
            {
                ResultIs(Guest(op.rd));
            }

            held = HostFlags::Logic;
        }

        Operand Inverted(const Operand& operand)
        {
            if (operand.type == Operand::Type::Immediate) return Immediate(~operand.value);

            LoadOperand(RCX, operand);
            emit.Registers(false, 0xF7, 1, 2, RCX);

            return HostRegister(RCX);
        }

        // An addition the host can do as an address: it takes one instruction, whatever the registers.
        bool EmitAddress(const Operation& op)
        {
            if ((op.math != Math::Add && op.math != Math::Sub) || op.rd == PC || op.rn == PC || op.shiftByRegister) return false;

            const Types::U32 target = Target(op.rd, RAX);

            if (op.hasImmediate)
            {
                const Types::U32 value = op.math == Math::Add ? op.immediate : 0u - op.immediate;

                if (op.rd == op.rn)
                {
                    if (HOST_OF[op.rd] == IN_MEMORY) AddConstant(RegisterOffset(op.rd), value);
                    else emit.ArithmeticImmediate(false, 0, target, value, RCX);
                    return true;
                }

                emit.Memory(0, false, 0x8D, 1, target, Use(op.rn, RAX), static_cast<Types::I32>(value));
                Store(op.rd, target);
                return true;
            }

            if (op.math != Math::Add || op.rm == PC || (op.shift != Shift::None && (op.shift != Shift::Left || op.amount > 3u))) return false;

            const Types::U32 base = Use(op.rn, RAX);
            const Types::U32 scaled = Use(op.rm, RCX);

            emit.Indexed(0, false, 0x8D, 1, target, base, scaled, op.shift == Shift::None ? 0u : op.amount, 0);
            Store(op.rd, target);

            return true;
        }

        // A comparison of registers and constants only notes what the flags are of.
        bool EmitCompare(const Operation& op, const Operand& right)
        {
            if (op.rn == PC || right.type == Operand::Type::Host || op.math == Math::Teq) return false;

            if (op.math != Math::Tst)
            {
                FlagsOf(op.math == Math::Cmp, Guest(op.rn), right, false);
                return true;
            }

            flags.joined = false;
            flags.result = FlagState::Source::And;
            flags.resultLeft = Guest(op.rn);
            flags.resultRight = right;
            if (right == flags.resultLeft) flags.result = FlagState::Source::Value;

            return true;
        }

        void EmitMove(const Operation& op, const Operand& right)
        {
            const bool invert = op.math == Math::Mvn;

            if (op.rd == PC)
            {
                LoadOperand(RAX, right);
                if (invert) emit.Registers(false, 0xF7, 1, 2, RAX);
                ExitIndirect(true);
                return;
            }

            if (right.type == Operand::Type::Immediate)
            {
                const Types::U32 value = invert ? ~right.value : right.value;

                if (HOST_OF[op.rd] == IN_MEMORY) StoreConstant(RegisterOffset(op.rd), value);
                else if (value == 0) emit.Arithmetic(false, 6, HOST_OF[op.rd], HOST_OF[op.rd]);
                else emit.MoveImmediate(HOST_OF[op.rd], value);

                if (op.flags) ResultIs(Immediate(value));
                return;
            }

            const Types::U32 target = Target(op.rd, right.type == Operand::Type::Host ? right.value : static_cast<Types::U32>(RAX));

            LoadOperand(target, right);
            if (invert) emit.Registers(false, 0xF7, 1, 2, target);
            Store(op.rd, target);
            if (op.flags) ResultIs(Guest(op.rd));
        }

        void EmitArithmetic(const Operation& op, Types::U32 target, const Operand& rn, const Operand& operand)
        {
            const bool reversed = op.math == Math::Rsb || op.math == Math::Rsc;
            const bool subtract = op.math != Math::Add && op.math != Math::Adc && op.math != Math::Cmn;
            const bool chained = ReadsCarry(op) && op.math != Math::Add && op.math != Math::Sub && op.math != Math::Rsb && op.math != Math::Cmp && op.math != Math::Cmn;
            const Operand left = reversed ? operand : rn;
            const Operand right = reversed ? rn : operand;
            const bool compare = IsCompare(op.math);

            if (chained)
            {
                if (subtract)
                {
                    // The borrow SBB wants is C clear.
                    emit.Memory(0, false, 0x80, 1, 7, RBP, OFFSET_CARRY); // cmp byte [c], 1
                    emit.Byte(1);
                }
                else
                {
                    LoadCarry();
                }
            }

            Combine(chained ? (subtract ? 3u : 2u) : (subtract ? 5u : 0u), !subtract, target, left, right);

            if (op.rd == PC && !compare) return;
            if (!compare) Store(op.rd, target);
            if (!op.flags) return;

            held = subtract ? HostFlags::Subtract : HostFlags::Add;

            const Operand result = Guest(op.rd);
            const bool kept = !compare && !chained && left.type != Operand::Type::Host && right.type != Operand::Type::Host;

            if (kept && !(left == result) && !(right == result))
            {
                FlagsOf(subtract, left, right, false);
                ResultOf(op.rd);
                return;
            }

            if (kept && left == result && !(right == result))
            {
                FlagsOf(subtract, left, right, true);
                return;
            }

            if (compare) emit.Memory(0, false, 0x89, 1, RAX, RBP, OFFSET_RESULT);

            StoreCarryFromHost(subtract);
            flags.carry = FlagState::Source::Stored;
            flags.result = FlagState::Source::Stored;
            if (!compare) ResultOf(op.rd);
            flags.joined = true;
        }

        // The result is at hand in a register: no need to compute it again.
        void ResultOf(Types::U32 n)
        {
            flags.result = FlagState::Source::Value;
            flags.resultLeft = Guest(n);
        }

        void EmitMoveTop(const Operation& op)
        {
            const Types::U32 target = Target(op.rd, RAX);

            Load(target, op.rd);
            emit.Registers(false, 0xB70F, 2, target, target);
            emit.ArithmeticImmediate(false, 1, target, op.immediate << 16, RCX);
            Store(op.rd, target);
        }

        void EmitMultiply(const Operation& op)
        {
            Load(RAX, op.rn);

            if (HOST_OF[op.rm] == IN_MEMORY) emit.Memory(0, false, 0xAF0F, 2, RAX, RBP, RegisterOffset(op.rm));
            else emit.Registers(false, 0xAF0F, 2, RAX, HOST_OF[op.rm]);

            if (op.accumulate)
            {
                if (op.negate) emit.Registers(false, 0xF7, 1, 3, RAX);
                Apply(0, RAX, Guest(op.ra));
            }

            Store(op.rd, RAX);
            if (op.flags) ResultIs(Guest(op.rd));
        }

        // Host registers hold guest values with the upper half clear, so 64-bit operations take them as they are.
        void EmitMultiplyLong(const Operation& op)
        {
            const bool twice = op.kind == Kind::MultiplyAddTwo;

            if (op.isSigned)
            {
                LoadSigned(RAX, op.rn);
                LoadSigned(RCX, op.rm);
            }
            else
            {
                Load(RAX, op.rn);
                Load(RCX, op.rm);
            }

            emit.Registers(true, 0xAF0F, 2, RAX, RCX);

            if (op.accumulate || twice)
            {
                Load(RCX, op.rd);
                Load(RDX, op.ra);
                if (!twice) emit.ShiftImmediate(true, SHIFT_LEFT, RDX, 32);
                emit.Arithmetic(true, 0, RAX, RCX);
                emit.Arithmetic(true, 0, RAX, RDX);
            }

            if (op.flags)
            {
                // N from the top bit, Z from all of them.
                emit.MoveRegister(true, RCX, RAX);
                emit.ShiftImmediate(true, SHIFT_RIGHT, RCX, 32);
                emit.Arithmetic(false, 6, RDX, RDX);
                emit.Registers(false, 0x85, 1, RAX, RAX);
                emit.Registers(false, 0x950F, 2, 0, RDX); // setne dl
                emit.Arithmetic(false, 1, RCX, RDX);
                emit.Memory(0, false, 0x89, 1, RCX, RBP, OFFSET_RESULT);
                flags.result = FlagState::Source::Stored;
                flags.joined = false;
            }

            Store(op.rd, RAX);
            emit.ShiftImmediate(true, SHIFT_RIGHT, RAX, 32);
            Store(op.ra, RAX);
        }

        void RaiseQ()
        {
            emit.Memory(0, false, 0x81, 1, 1, RBP, OFFSET_CPSR);
            emit.Word(FLAG_Q);
        }

        // One half of a register, or all of it, with its sign up to 64 bits.
        void LoadHalf(Types::U32 target, Types::U32 n, bool top)
        {
            Load(target, n);
            if (top) emit.ShiftImmediate(false, SHIFT_ARITHMETIC, target, 16);
            if (top) emit.Registers(true, 0x63, 1, target, target);
            else emit.Registers(true, 0xBF0F, 2, target, target);
        }

        void EmitMultiplyHalves(const Operation& op)
        {
            if (op.wholeLeft) LoadSigned(RAX, op.rn);
            else LoadHalf(RAX, op.rn, (op.halves & 1u) != 0);

            LoadHalf(RCX, op.rm, (op.halves & 2u) != 0);
            emit.Registers(true, 0xAF0F, 2, RAX, RCX);
            if (op.wholeLeft) emit.ShiftImmediate(true, SHIFT_ARITHMETIC, RAX, 16);

            if (op.accumulate)
            {
                Apply(0, RAX, Guest(op.ra));
                Types::U8* fits = emit.Jump(CC_NO);
                RaiseQ();
                Assembler::Patch(fits, emit.cursor);
            }

            Store(op.rd, RAX);
        }

        void EmitMultiplyTop(const Operation& op)
        {
            LoadSigned(RAX, op.rn);
            LoadSigned(RCX, op.rm);
            emit.Registers(true, 0xAF0F, 2, RAX, RCX);

            if (op.accumulate)
            {
                Load(RDX, op.ra);
                emit.ShiftImmediate(true, SHIFT_LEFT, RDX, 32);
                if (op.negate) emit.Registers(true, 0xF7, 1, 3, RAX);
                emit.Arithmetic(true, 0, RAX, RDX);
            }

            if (op.round)
            {
                emit.MoveImmediate(RCX, 0x80000000u);
                emit.Arithmetic(true, 0, RAX, RCX);
            }

            emit.ShiftImmediate(true, SHIFT_RIGHT, RAX, 32);
            Store(op.rd, RAX);
        }

        // Uses xmm0 to xmm2.
        void EmitAddBytes(const Operation& op)
        {
            LoadLow(0, Use(op.rn, RAX));
            LoadLow(1, Use(op.rm, RAX));
            Packed(PACKED_MOVE, 2, 0);
            Packed(op.negate ? 0xF8 : 0xFC, 2, 1); // psubb or paddb

            // A sum fits when saturating makes no difference, a difference when the left one is the greater.
            Packed(op.negate ? 0xDE : 0xDC, 0, 1); // pmaxub or paddusb
            if (op.negate) LoadLow(1, Use(op.rn, RAX));
            Packed(0x74, 0, op.negate ? 1 : 2);    // pcmpeqb
            emit.Registers(false, 0xD70F, 2, RCX, 0, 0x66); // pmovmskb ecx, xmm0
            if (!op.negate) emit.Registers(false, 0xF7, 1, 2, RCX);
            emit.ArithmeticImmediate(false, 4, RCX, 15, RDX);
            emit.ShiftImmediate(false, SHIFT_LEFT, RCX, 16);
            emit.Memory(0, false, 0x81, 1, 4, RBP, OFFSET_CPSR);
            emit.Word(~0x000F0000u);
            emit.Memory(0, false, 0x09, 1, RCX, RBP, OFFSET_CPSR);

            const Types::U32 target = Target(op.rd, RAX);

            emit.Registers(false, 0x7E0F, 2, 2, target, 0x66); // movd target, xmm2
            Store(op.rd, target);
        }

        void EmitSelectBytes(const Operation& op)
        {
            // Bit n of GE goes to byte n, and fills it.
            emit.Memory(0, false, 0xB60F, 2, RDX, RBP, OFFSET_CPSR + 2);
            emit.ArithmeticImmediate(false, 4, RDX, 15, RAX);
            MultiplyByConstant(RDX, 0x00204081);
            emit.ArithmeticImmediate(false, 4, RDX, 0x01010101, RAX);
            MultiplyByConstant(RDX, 0xFF);
            Load(RCX, op.rm);
            Load(RAX, op.rn);
            emit.Arithmetic(false, 6, RAX, RCX);
            emit.Arithmetic(false, 4, RAX, RDX);
            emit.Arithmetic(false, 6, RAX, RCX);
            Store(op.rd, RAX);
        }

        void MultiplyByConstant(Types::U32 target, Types::U32 value)
        {
            emit.Registers(false, 0x69, 1, target, target);
            emit.Word(value);
        }

        void EmitSaturate(const Operation& op)
        {
            const Types::U32 maximum = static_cast<Types::U32>((Types::U64(1) << op.count) - 1u);
            const Types::U32 minimum = op.isSigned ? ~maximum : 0u;

            Load(RAX, op.rm);
            ShiftBy(RAX, op.shift, op.amount, false);
            emit.MoveRegister(false, RCX, RAX);
            emit.MoveImmediate(RDX, maximum);
            emit.Arithmetic(false, 7, RAX, RDX);
            emit.Registers(false, 0x4F0F, 2, RAX, RDX); // cmovg
            emit.MoveImmediate(RDX, minimum);
            emit.Arithmetic(false, 7, RAX, RDX);
            emit.Registers(false, 0x4C0F, 2, RAX, RDX); // cmovl
            emit.Arithmetic(false, 7, RAX, RCX);
            Types::U8* same = emit.Jump(CC_E);
            RaiseQ();
            Assembler::Patch(same, emit.cursor);
            Store(op.rd, RAX);
        }

        void EmitSaturatingAdd(const Operation& op)
        {
            Load(RAX, op.rm);
            Apply(op.negate ? 5 : 0, RAX, Guest(op.rn));
            Types::U8* fits = emit.Jump(CC_NO);
            // The sign is the wrong one: from all ones to the greatest number, from none to the least.
            emit.ShiftImmediate(false, SHIFT_ARITHMETIC, RAX, 31);
            emit.ArithmeticImmediate(false, 6, RAX, 0x80000000u, RCX);
            RaiseQ();
            Assembler::Patch(fits, emit.cursor);
            Store(op.rd, RAX);
        }

        void LoadSigned(Types::U32 target, Types::U32 n)
        {
            if (HOST_OF[n] == IN_MEMORY) emit.Memory(0, true, 0x63, 1, target, RBP, RegisterOffset(n));
            else emit.Registers(true, 0x63, 1, target, HOST_OF[n]);
        }

        // Dividing by zero gives zero, and the most negative number by -1 gives itself: neither may reach the host division.
        void EmitDivide(const Operation& op)
        {
            Load(RCX, op.rm);
            Load(RAX, op.rn);
            emit.Arithmetic(false, 6, RDX, RDX);
            emit.Registers(false, 0x85, 1, RCX, RCX);
            Types::U8* zero = emit.Jump(CC_E);
            Types::U8* negated = nullptr;

            if (op.isSigned)
            {
                emit.ArithmeticImmediate(false, 7, RCX, ~0u, RDX);
                Types::U8* divide = emit.Jump(CC_NE);
                emit.Registers(false, 0xF7, 1, 3, RAX);
                negated = emit.Jump(CC_ALWAYS);
                Assembler::Patch(divide, emit.cursor);
                emit.Byte(0x99); // cdq
            }

            emit.Registers(false, 0xF7, 1, op.isSigned ? 7 : 6, RCX);
            Types::U8* done = emit.Jump(CC_ALWAYS);
            Assembler::Patch(zero, emit.cursor);
            emit.Arithmetic(false, 6, RAX, RAX);
            Assembler::Patch(done, emit.cursor);
            if (negated != nullptr) Assembler::Patch(negated, emit.cursor);
            Store(op.rd, RAX);
        }

        void SwapBytes(Types::U32 host)
        {
            if (host >= 8) emit.Byte(0x41);
            emit.Byte(0x0F);
            emit.Byte(0xC8u | (host & 7u));
        }

        // eax = eax with its groups of "width" bits exchanged two by two; the mask selects the lower ones. Uses rcx.
        void ExchangeBits(Types::U32 width, Types::U32 mask)
        {
            emit.MoveRegister(false, RCX, RAX);
            emit.ShiftImmediate(false, SHIFT_RIGHT, RAX, width);
            emit.ArithmeticImmediate(false, 4, RAX, mask, RDX);
            emit.ArithmeticImmediate(false, 4, RCX, mask, RDX);
            emit.ShiftImmediate(false, SHIFT_LEFT, RCX, width);
            emit.Arithmetic(false, 1, RAX, RCX);
        }

        void EmitReverse(const Operation& op)
        {
            Load(RAX, op.rm);

            switch (op.kind)
            {
                case Kind::CountZeros:
                    // 63 ^ 31 = 32 zeros when there is no bit to find.
                    emit.MoveImmediate(RCX, 63);
                    emit.Registers(false, 0xBD0F, 2, RAX, RAX); // bsr eax, eax
                    emit.Registers(false, 0x440F, 2, RAX, RCX); // cmovz eax, ecx
                    emit.ArithmeticImmediate(false, 6, RAX, 31, RCX);
                    break;
                case Kind::ReverseBits:
                    SwapBytes(RAX);
                    ExchangeBits(4, 0x0F0F0F0Fu);
                    ExchangeBits(2, 0x33333333u);
                    ExchangeBits(1, 0x55555555u);
                    break;
                case Kind::ReverseBytes: SwapBytes(RAX); break;
                case Kind::ReverseHalves:
                    SwapBytes(RAX);
                    emit.ShiftImmediate(false, SHIFT_ROTATE, RAX, 16);
                    break;
                default:
                    SwapBytes(RAX);
                    emit.ShiftImmediate(false, SHIFT_ARITHMETIC, RAX, 16);
                    break;
            }

            Store(op.rd, RAX);
        }

        void EmitExtend(const Operation& op)
        {
            const Types::U32 opcode = 0x0Fu | ((op.isSigned ? 0xB6u + 8u : 0xB6u) << 8) | (op.bytes == 2 ? 0x100u : 0u);
            const bool adds = op.rn != PC;
            const Types::U32 target = adds ? static_cast<Types::U32>(RCX) : Target(op.rd, RCX);
            Types::U32 source = Use(op.rm, RCX);

            if (op.amount != 0)
            {
                if (source != RCX) emit.MoveRegister(false, RCX, source);
                emit.ShiftImmediate(false, SHIFT_ROTATE, RCX, op.amount);
                source = RCX;
            }

            emit.Registers(false, opcode, 2, target, source, 0, op.bytes == 1);

            if (!adds)
            {
                Store(op.rd, target);
                return;
            }

            Load(RAX, op.rn);
            emit.Arithmetic(false, 0, RAX, RCX);
            Store(op.rd, RAX);
        }

        void EmitExtractField(const Operation& op)
        {
            const Types::U32 target = Target(op.rd, RAX);

            Load(target, op.rm);
            emit.ShiftImmediate(false, SHIFT_LEFT, target, 32u - op.amount - op.count);
            emit.ShiftImmediate(false, op.isSigned ? SHIFT_ARITHMETIC : SHIFT_RIGHT, target, 32u - op.count);
            Store(op.rd, target);
        }

        void EmitInsertField(const Operation& op)
        {
            const Types::U32 ones = op.count == 32 ? ~0u : (1u << op.count) - 1u;
            const Types::U32 target = Target(op.rd, RAX);

            if (op.rm != PC)
            {
                Load(RCX, op.rm);
                emit.ArithmeticImmediate(false, 4, RCX, ones, RDX);
                emit.ShiftImmediate(false, SHIFT_LEFT, RCX, op.amount);
            }

            Load(target, op.rd);
            emit.ArithmeticImmediate(false, 4, target, ~(ones << op.amount), RDX);
            if (op.rm != PC) emit.Arithmetic(false, 1, target, RCX);
            Store(op.rd, target);
        }

        void EmitRead(Types::U32 rd, Types::I32 offset)
        {
            const Types::U32 target = Target(rd, RAX);

            emit.Memory(0, false, 0x8B, 1, target, RBP, offset);
            Store(rd, target);
        }

        // ---- memory
        // The host register that holds the address of the access. Uses rax, and rcx for an offset.
        Types::U32 Address(const Operation& op, bool copy)
        {
            const bool offset = !op.post;

            if (op.rn == PC)
            {
                if (op.hasImmediate)
                {
                    LoadPc(RAX, PcDistance(true) + static_cast<Types::I32>(op.down ? 0u - op.immediate : op.immediate));
                    return RAX;
                }

                LoadPc(RAX, PcDistance(true));
                OffsetBy(op);
                return RAX;
            }

            if (!offset || (op.hasImmediate && op.immediate == 0))
            {
                if (!copy && HOST_OF[op.rn] != IN_MEMORY) return HOST_OF[op.rn];

                Load(RAX, op.rn);
                return RAX;
            }

            if (op.hasImmediate)
            {
                emit.Memory(0, false, 0x8D, 1, RAX, Use(op.rn, RAX), static_cast<Types::I32>(op.down ? 0u - op.immediate : op.immediate));
                return RAX;
            }

            if (!op.down && (op.shift == Shift::None || (op.shift == Shift::Left && op.amount <= 3u)))
            {
                const Types::U32 base = Use(op.rn, RAX);

                emit.Indexed(0, false, 0x8D, 1, RAX, base, Use(op.rm, RCX), op.shift == Shift::None ? 0u : op.amount, 0);
                return RAX;
            }

            Load(RAX, op.rn);
            OffsetBy(op);

            return RAX;
        }

        // eax plus or minus the offset register. Uses rcx.
        void OffsetBy(const Operation& op)
        {
            Load(RCX, op.rm);
            ShiftBy(RCX, op.shift, op.amount, false);
            emit.Arithmetic(false, op.down ? 5 : 0, RAX, RCX);
        }

        // rdx = the distance from the guest address in "address" to the host's, for "length" bytes. Leaves the block when the fast
        // table cannot answer. Uses rcx.
        void Resolve(bool write, Types::U32 address, Types::U32 length, bool aligned)
        {
            const Types::I32 table = write ? cache.writeDistance : 0;

            emit.MoveRegister(false, RCX, address);
            emit.ShiftImmediate(false, SHIFT_RIGHT, RCX, Types::PAGE_SHIFT);

            if (length > 1 && !aligned)
            {
                // Does the last byte lie in the same page?
                emit.Memory(0, false, 0x8D, 1, RDX, address, static_cast<Types::I32>(length - 1u));
                emit.ShiftImmediate(false, SHIFT_RIGHT, RDX, Types::PAGE_SHIFT);
                emit.Arithmetic(false, 7, RDX, RCX);
                StopIf(CC_NE);
            }

            // The hash is page ^ (page >> FAST_HASH_SHIFT).
            emit.MoveRegister(false, RDX, address);
            emit.ShiftImmediate(false, SHIFT_RIGHT, RDX, Types::PAGE_SHIFT + Mmu::FAST_HASH_SHIFT);
            emit.Arithmetic(false, 6, RDX, RCX);
            emit.ArithmeticImmediate(false, 4, RDX, Mmu::FAST_SLOT_MASK, RAX);
            emit.ShiftImmediate(false, SHIFT_LEFT, RDX, 5);
            emit.Indexed(0, true, 0x39, 1, RCX, R15, RDX, 0, table + static_cast<Types::I32>(offsetof(Mmu::FastEntry, page)));
            StopIf(CC_NE);
            ContextOperation(true, 0x8B, RCX, write ? offsetof(Context, writeWord) : offsetof(Context, readWord));
            emit.Indexed(0, true, 0x39, 1, RCX, R15, RDX, 0, table + static_cast<Types::I32>(offsetof(Mmu::FastEntry, context)));
            StopIf(CC_NE);

            emit.Indexed(0, true, 0x8B, 1, RDX, R15, RDX, 0, table + static_cast<Types::I32>(offsetof(Mmu::FastEntry, hostDelta)));
        }

        // register = [host address + displacement]
        void HostLoad(Types::U32 target, Types::U32 address, Types::U32 bytes, bool isSigned, Types::I32 displacement)
        {
            const Types::U32 extended = 0x0Fu | ((isSigned ? 0xBEu : 0xB6u) << 8) | (bytes == 2 ? 0x100u : 0u);

            if (bytes == 4) emit.Indexed(0, false, 0x8B, 1, target, RDX, address, 0, displacement);
            else emit.Indexed(0, false, extended, 2, target, RDX, address, 0, displacement);
        }

        void HostStore(Types::U32 source, Types::U32 address, Types::U32 bytes, Types::I32 displacement)
        {
            if (bytes == 1) emit.Indexed(0, false, 0x88, 1, source, RDX, address, 0, displacement, true);
            else emit.Indexed(bytes == 2 ? 0x66 : 0, false, 0x89, 1, source, RDX, address, 0, displacement);
        }

        // A store ends this core's own reservation. Once is enough: nothing in a block starts another.
        void ClearReservation()
        {
            if (reservationCleared) return;

            StoreConstant(InState(offsetof(Arm32::State, exclusiveBytes)), 0);
            reservationCleared = !inGroup;
        }

        // The base register, for the forms that change it. Before the access eax still holds the address; after it only rcx is
        // free. Nothing can stop the instruction any more.
        void WriteBackBefore(const Operation& op)
        {
            if (op.writeBack && !op.post) Store(op.rn, RAX);
        }

        void WriteBackAfter(const Operation& op)
        {
            if (!op.writeBack || !op.post) return;

            if (op.hasImmediate)
            {
                AddToRegister(op.rn, op.down ? 0u - op.immediate : op.immediate);
                return;
            }

            Load(RCX, op.rm);
            ShiftBy(RCX, op.shift, op.amount, false);
            if (HOST_OF[op.rn] == IN_MEMORY) emit.Memory(0, false, op.down ? 0x29 : 0x01, 1, RCX, RBP, RegisterOffset(op.rn));
            else emit.Arithmetic(false, op.down ? 5 : 0, HOST_OF[op.rn], RCX);
        }

        void AddToRegister(Types::U32 n, Types::U32 value)
        {
            if (HOST_OF[n] == IN_MEMORY) AddConstant(RegisterOffset(n), value);
            else if (value != 0) emit.ArithmeticImmediate(false, 0, HOST_OF[n], value, RCX);
        }

        void EmitAccess(const Operation& op)
        {
            const bool load = op.kind == Kind::Load;
            const bool toPc = load && op.rd == PC;

            if (toPc) StoreFlags(flags);

            const Types::U32 address = Address(op, op.writeBack && !op.post);

            Resolve(!load, address, op.bytes, op.rn == PC && op.hasImmediate && (op.immediate & (op.bytes - 1u)) == 0);
            WriteBackBefore(op);

            if (!load)
            {
                ClearReservation();
                HostStore(Use(op.rd, RCX), address, op.bytes, 0);
                WriteBackAfter(op);
                if (op.release && cache.parallel) Fence();
                return;
            }

            const Types::U32 target = toPc ? static_cast<Types::U32>(RAX) : Target(op.rd, RCX);

            HostLoad(target, address, op.bytes, op.isSigned, 0);
            if (!toPc) Store(op.rd, target);
            WriteBackAfter(op);
            if (toPc) ExitIndirect(true);
        }

        void EmitPair(const Operation& op)
        {
            const bool load = op.kind == Kind::LoadPair;
            // The first load may replace the base.
            const Types::U32 address = Address(op, load || (op.writeBack && !op.post));

            Resolve(!load, address, 8, false);
            WriteBackBefore(op);

            if (cache.parallel)
            {
                // Another core sees the two words change at once.
                MovePairAtOnce(op, address);
            }
            else if (load)
            {
                LoadWord(op.rd, address, 0);
                LoadWord(op.ra, address, 4);
            }
            else
            {
                ClearReservation();
                HostStore(Use(op.rd, RCX), address, 4, 0);
                HostStore(Use(op.ra, RCX), address, 4, 4);
            }

            WriteBackAfter(op);
        }

        void MovePairAtOnce(const Operation& op, Types::U32 address)
        {
            if (op.kind == Kind::LoadPair)
            {
                emit.Indexed(0, true, 0x8B, 1, RCX, RDX, address, 0, 0);
                Store(op.rd, RCX);
                emit.ShiftImmediate(true, SHIFT_RIGHT, RCX, 32);
                Store(op.ra, RCX);
                return;
            }

            ClearReservation();
            emit.Registers(false, 0x6E0F, 2, 0, Use(op.rd, RCX), 0x66); // movd xmm0
            emit.Registers(false, 0x6E0F, 2, 1, Use(op.ra, RCX), 0x66); // movd xmm1
            emit.Registers(false, 0x620F, 2, 0, 1, 0x66);               // punpckldq xmm0, xmm1
            emit.Indexed(0x66, false, 0xD60F, 2, 0, RDX, address, 0, 0); // movq [address], xmm0
        }

        void LoadWord(Types::U32 n, Types::U32 address, Types::I32 displacement)
        {
            const Types::U32 target = Target(n, RCX);

            HostLoad(target, address, 4, false, displacement);
            Store(n, target);
        }

        void EmitMultiple(const Operation& op)
        {
            const bool load = op.kind == Kind::LoadMultiple;
            const bool toPc = (op.list & 0x8000u) != 0;
            const Types::U32 bytes = static_cast<Types::U32>(std::popcount(op.list)) * 4u;
            const Types::U32 distance = (op.down ? 0u - bytes : 0u) + op.immediate;

            if (toPc) StoreFlags(flags);

            if (distance == 0) Load(RAX, op.rn);
            else emit.Memory(0, false, 0x8D, 1, RAX, Use(op.rn, RAX), static_cast<Types::I32>(distance));

            Resolve(!load, RAX, bytes, false);
            if (!load) ClearReservation();

            Types::I32 displacement = 0;

            for (Types::U32 n = 0; n < 15; ++n)
            {
                if ((op.list & (1u << n)) == 0) continue;

                if (load) LoadWord(n, RAX, displacement);
                else HostStore(Use(n, RCX), RAX, 4, displacement);

                displacement += 4;
            }

            if (toPc) HostLoad(RAX, RAX, 4, false, displacement);
            if (op.writeBack) AddToRegister(op.rn, op.down ? 0u - bytes : bytes);
            if (toPc) ExitIndirect(true);
        }

        void EmitTableBranch(const Operation& op)
        {
            StoreFlags(flags);

            const Types::U32 scale = op.bytes == 2 ? 1 : 0;

            if (op.rn == PC) LoadPc(RAX, PcDistance(false));
            else Load(RAX, op.rn);

            emit.Indexed(0, false, 0x8D, 1, RAX, RAX, Use(op.rm, RCX), scale, 0);
            Resolve(false, RAX, op.bytes, false);
            HostLoad(RCX, RAX, op.bytes, false, 0);
            emit.Memory(0, false, 0x8B, 1, RAX, RBP, OFFSET_PC);
            emit.Indexed(0, false, 0x8D, 1, RAX, RAX, RCX, 1, PcDistance(false));
            ExitIndirect(false);
        }

        // ---- floating point and Advanced SIMD
        static Types::I32 VectorOffset(Types::U32 bytes) { return InState(offsetof(Arm32::State, d)) + static_cast<Types::I32>(bytes); }

        // Registers in a row are bytes in a row on both sides.
        void EmitVectorAccess(const Operation& op)
        {
            const bool load = op.kind == Kind::VectorLoad;
            const Types::U32 length = Types::U32(op.count) * op.bytes;
            const Types::U32 address = Address(op, op.writeBack && !op.post);

            Resolve(!load, address, length, op.rn == PC && length == 4);
            WriteBackBefore(op);
            if (!load) ClearReservation();

            for (Types::U32 done = 0; done < length;)
            {
                const Types::U32 left = length - done;
                const Types::I32 here = static_cast<Types::I32>(done);
                const Types::I32 offset = VectorOffset(Types::U32(op.first) * op.bytes + done);

                if (left >= 16)
                {
                    // movups through xmm0
                    if (load) emit.Indexed(0, false, 0x100F, 2, 0, RDX, address, 0, here);
                    else emit.Memory(0, false, 0x100F, 2, 0, RBP, offset);
                    if (load) emit.Memory(0, false, 0x110F, 2, 0, RBP, offset);
                    else emit.Indexed(0, false, 0x110F, 2, 0, RDX, address, 0, here);
                    done += 16;
                    continue;
                }

                const bool wide = left >= 8;

                if (load) emit.Indexed(0, wide, 0x8B, 1, RCX, RDX, address, 0, here);
                else emit.Memory(0, wide, 0x8B, 1, RCX, RBP, offset);
                if (load) emit.Memory(0, wide, 0x89, 1, RCX, RBP, offset);
                else emit.Indexed(0, wide, 0x89, 1, RCX, RDX, address, 0, here);
                done += wide ? 8u : 4u;
            }

            WriteBackAfter(op);
        }

        void EmitVectorMove(const Operation& op)
        {
            const Types::U8 registers[2] = {op.rd, op.ra};

            for (Types::U32 word = 0; word < op.count; ++word)
            {
                const Types::I32 offset = VectorOffset((op.first + word) * 4u);

                if (op.kind == Kind::VectorToCore) EmitRead(registers[word], offset);
                else emit.Memory(0, false, 0x89, 1, Use(registers[word], RAX), RBP, offset);
            }
        }

        // One element, to or from one lane, or to every lane.
        void EmitLane(const Operation& op)
        {
            const bool load = op.kind == Kind::LaneLoad;
            const Types::U32 address = Address(op, false);
            const Types::I32 offset = VectorOffset(Types::U32(op.first) * 8u + (op.everyLane ? 0u : Types::U32(op.lane) * op.bytes));

            Resolve(!load, address, op.bytes, false);

            if (!load)
            {
                ClearReservation();
                emit.Memory(0, false, 0x8B, 1, RCX, RBP, VectorOffset(Types::U32(op.first) * 8u + (op.lane * op.bytes & 4u)));
                emit.ShiftImmediate(false, SHIFT_RIGHT, RCX, (op.lane * op.bytes & 3u) * 8u);
                HostStore(RCX, address, op.bytes, 0);
                WriteBackAfter(op);
                return;
            }

            HostLoad(RCX, address, op.bytes, false, 0);

            if (op.everyLane) StoreEveryLane(op.first, op.count, op.bytes);
            else emit.Memory(op.bytes == 2 ? 0x66 : 0, false, op.bytes == 1 ? 0x88 : 0x89, 1, RCX, RBP, offset);

            WriteBackAfter(op);
        }

        // Fills doubleword registers with copies of the element in ecx. Uses rdx.
        void StoreEveryLane(Types::U32 first, Types::U32 registers, Types::U32 bytes)
        {
            emit.MoveImmediate(RDX, bytes == 1 ? 0x0101010101010101ull : bytes == 2 ? 0x0001000100010001ull : 0x0000000100000001ull);
            emit.Registers(true, 0xAF0F, 2, RCX, RDX);
            for (Types::U32 number = 0; number < registers; ++number) emit.Memory(0, true, 0x89, 1, RCX, RBP, VectorOffset((first + number) * 8u));
        }

        // ---- Advanced SIMD data processing: what the host has an instruction for. False leaves it to the interpreter's code, which
        // also refuses what does not exist.
        static constexpr Types::U32 PACKED_MOVE = 0x6F;

        // The second table of host opcodes, after 0F 38.
        static constexpr Types::U32 In38(Types::U32 opcode) { return 0x100u | opcode; }

        void Packed(Types::U32 opcode, Types::U32 target, Types::U32 source)
        {
            if (opcode > 0xFF) emit.Registers(false, 0x380Fu | ((opcode & 0xFFu) << 16), 3, target, source, 0x66);
            else emit.Registers(false, 0x0Fu | (opcode << 8), 2, target, source, 0x66);
        }

        // Shifts of words (0x71), doublewords (0x72) or quadwords (0x73): 2 right, 4 arithmetic, 6 left; 3 right by bytes.
        void PackedShift(Types::U32 opcode, Types::U32 extension, Types::U32 target, Types::U32 amount)
        {
            emit.Registers(false, 0x0Fu | (opcode << 8), 2, extension, target, 0x66);
            emit.Byte(amount);
        }

        void PackedShuffle(Types::U32 prefix, Types::U32 target, Types::U32 source, Types::U32 order)
        {
            emit.Registers(false, 0x700F, 2, target, source, prefix);
            emit.Byte(order);
        }

        // movd xmm, host register
        void LoadLow(Types::U32 xmm, Types::U32 host) { emit.Registers(false, 0x6E0F, 2, xmm, host, 0x66); }

        void LoadVector(Types::U32 xmm, Types::U32 n, bool quad)
        {
            // movups or movq, which clears the upper half
            emit.Memory(quad ? 0 : 0xF3, false, quad ? 0x100F : 0x7E0F, 2, xmm, RBP, VectorOffset(n * 8u));
        }

        void StoreVector(Types::U32 n, Types::U32 xmm, bool quad)
        {
            emit.Memory(quad ? 0 : 0x66, false, quad ? 0x110F : 0xD60F, 2, xmm, RBP, VectorOffset(n * 8u));
        }

        // Every doubleword of the register = value. Uses rax.
        void PackedConstant(Types::U32 xmm, Types::U32 value)
        {
            emit.MoveImmediate(RAX, value);
            LoadLow(xmm, RAX);
            PackedShuffle(0x66, xmm, xmm, 0);
        }

        static Types::U32 Pick(Types::U32 size, Types::U32 b, Types::U32 h, Types::U32 s, Types::U32 d)
        {
            const Types::U32 opcodes[4] = {b, h, s, d};

            return opcodes[size & 3u];
        }

        static Types::U32 PackedAdd(Types::U32 size) { return Pick(size, 0xFC, 0xFD, 0xFE, 0xD4); }
        static Types::U32 PackedSubtract(Types::U32 size) { return Pick(size, 0xF8, 0xF9, 0xFA, 0xFB); }
        static Types::U32 PackedWiden(Types::U32 size, bool isSigned) { return In38((isSigned ? 0x20u : 0x30u) + Pick(size, 0, 3, 5, 0)); }

        bool EmitVector(Types::U32 bits)
        {
            const Types::U32 vd = ((bits >> 12) & 15u) | ((bits >> 18) & 16u);
            const Types::U32 vn = ((bits >> 16) & 15u) | ((bits >> 3) & 16u);
            const Types::U32 vm = (bits & 15u) | ((bits >> 1) & 16u);
            const bool quad = (bits & 64u) != 0;

            if ((bits & 0xFE800000u) == 0xF2000000u) return (!quad || ((vd | vn | vm) & 1u) == 0) && EmitVectorSame(bits, vd, vn, vm, quad);
            if ((bits & 0xFEB80090u) == 0xF2800010u) return EmitVectorConstant(bits, vd, quad);
            if ((bits & 0xFE800010u) == 0xF2800010u) return EmitVectorShift(bits, vd, vm, quad);
            if ((bits & 0xFFB00010u) == 0xF2B00000u) return EmitVectorExtract(bits, vd, vn, vm, quad);

            if ((bits & 0xFFB00F90u) == 0xF3B00C00u)
            {
                const Types::U32 lane = (bits >> 16) & 15u;
                const Types::U32 bytes = (lane & 1u) != 0 ? 1u : (lane & 2u) != 0 ? 2u : (lane & 4u) != 0 ? 4u : 0u;

                if (bytes == 0 || (quad && (vd & 1u) != 0)) return false;

                const Types::I32 offset = VectorOffset(vm * 8u + lane / (bytes * 2u) * bytes);

                emit.Memory(0, false, bytes == 4 ? 0x8B : bytes == 1 ? 0xB60F : 0xB70F, bytes == 4 ? 1 : 2, RCX, RBP, offset);
                StoreEveryLane(vd, quad ? 2 : 1, bytes);
                return true;
            }

            if ((bits & 0xFFB00000u) == 0xF3B00000u) return EmitVectorUnary(bits, vd, vm, quad);
            if ((bits & 0xFE800010u) == 0xF2800000u && (bits & 0x300000u) != 0x300000u) return EmitVectorLong(bits, vd, vn, vm, quad);

            return false;
        }

        bool EmitVectorSame(Types::U32 bits, Types::U32 vd, Types::U32 vn, Types::U32 vm, bool quad)
        {
            const Types::U32 form = ((bits >> 7) & 0x1Eu) | ((bits >> 4) & 1u);
            const Types::U32 size = (bits >> 20) & 3u;
            const bool isUnsigned = (bits & (1u << 24)) != 0;
            Types::U32 opcode = 0;

            switch (form)
            {
                case 0x03: EmitVectorLogic(size | (isUnsigned ? 4u : 0u), vd, vn, vm, quad); return true;
                case 0x06: opcode = isUnsigned ? 0 : Pick(size, 0x64, 0x65, 0x66, 0); break;
                case 0x0C:
                    opcode = isUnsigned ? Pick(size, 0xDE, In38(0x3E), In38(0x3F), 0) : Pick(size, In38(0x3C), 0xEE, In38(0x3D), 0);
                    break;
                case 0x0D:
                    opcode = isUnsigned ? Pick(size, 0xDA, In38(0x3A), In38(0x3B), 0) : Pick(size, In38(0x38), 0xEA, In38(0x39), 0);
                    break;
                case 0x10: opcode = isUnsigned ? PackedSubtract(size) : PackedAdd(size); break;
                case 0x11: opcode = isUnsigned ? Pick(size, 0x74, 0x75, 0x76, 0) : 0; break;
                case 0x12:
                case 0x13:
                {
                    const Types::U32 multiply = Pick(size, 0, 0xD5, In38(0x40), 0);
                    const bool accumulate = form == 0x12;

                    if (multiply == 0 || (!accumulate && isUnsigned)) return false;

                    LoadVector(0, vn, quad);
                    LoadVector(1, vm, quad);
                    Packed(multiply, 0, 1);
                    if (accumulate) AccumulateVector(vd, size, isUnsigned, quad);
                    StoreVector(vd, 0, quad);
                    return true;
                }
                case 0x1A:
                case 0x1B: return EmitVectorFloat(bits, vd, vn, vm, quad);
                default: break;
            }

            if (opcode == 0) return false;

            LoadVector(0, vn, quad);
            LoadVector(1, vm, quad);
            Packed(opcode, 0, 1);
            StoreVector(vd, 0, quad);

            return true;
        }

        // xmm0 = register vd plus or minus xmm0. Uses xmm1.
        void AccumulateVector(Types::U32 vd, Types::U32 size, bool subtract, bool quad)
        {
            LoadVector(1, vd, quad);
            Packed(subtract ? PackedSubtract(size) : PackedAdd(size), 1, 0);
            Packed(PACKED_MOVE, 0, 1);
        }

        void EmitVectorLogic(Types::U32 kind, Types::U32 vd, Types::U32 vn, Types::U32 vm, bool quad)
        {
            LoadVector(0, vn, quad);
            if (kind == 2 && vn == vm)
            {
                StoreVector(vd, 0, quad);
                return;
            }

            LoadVector(1, vm, quad);

            switch (kind)
            {
                case 0: Packed(0xDB, 0, 1); break;
                case 1:
                    // pandn: not the first, and the second
                    Packed(0xDF, 1, 0);
                    Packed(PACKED_MOVE, 0, 1);
                    break;
                case 2: Packed(0xEB, 0, 1); break;
                case 3:
                    Packed(0x76, 2, 2); // all ones
                    Packed(0xEF, 1, 2);
                    Packed(0xEB, 0, 1);
                    break;
                case 4: Packed(0xEF, 0, 1); break;
                default:
                {
                    // One of two values, bit by bit: a ^ ((a ^ b) & mask) is b where the mask is set.
                    // VBSL: vm, vn by vd. VBIT: vd, vn by vm. VBIF: vn, vd by vm.
                    LoadVector(2, vd, quad);
                    const Types::U32 a = kind == 5 ? 1 : kind == 6 ? 2 : 0;
                    const Types::U32 b = kind == 7 ? 2 : 0;
                    const Types::U32 mask = kind == 5 ? 2 : 1;

                    Packed(PACKED_MOVE, 3, a);
                    Packed(0xEF, 3, b);
                    Packed(0xDB, 3, mask);
                    Packed(0xEF, 3, a);
                    StoreVector(vd, 3, quad);
                    return;
                }
            }

            StoreVector(vd, 0, quad);
        }

        // VMOV, VMVN, VORR and VBIC with a constant.
        bool EmitVectorConstant(Types::U32 bits, Types::U32 vd, bool quad)
        {
            const Types::U32 mode = (bits >> 8) & 15u;
            const Types::U32 byte = (bits & 15u) | ((bits >> 12) & 0x70u) | ((bits >> 17) & 0x80u);
            const bool invert = (bits & 32u) != 0;
            Types::U64 value = 0;

            if (mode >= 14u || (quad && (vd & 1u) != 0)) return false;

            if (mode < 8u) value = Types::U64(byte) << ((mode >> 1) * 8u);
            else if (mode < 12u) value = Types::U64(byte << (((mode >> 1) & 1u) * 8u)) * 0x00010001u;
            else value = mode == 12u ? (byte << 8) | 0xFFu : (byte << 16) | 0xFFFFu;

            value |= value << 32;
            if (invert) value = ~value;

            const bool combines = mode < 12u && (mode & 1u) != 0;

            emit.MoveImmediate(RAX, value);

            for (Types::U32 number = 0; number < (quad ? 2u : 1u); ++number)
            {
                // and or or with memory
                emit.Memory(0, true, !combines ? 0x89 : invert ? 0x21 : 0x09, 1, RAX, RBP, VectorOffset((vd + number) * 8u));
            }

            return true;
        }

        bool EmitVectorShift(Types::U32 bits, Types::U32 vd, Types::U32 vm, bool quad)
        {
            const Types::U32 immediate = ((bits >> 16) & 63u) | ((bits & 128u) != 0 ? 64u : 0u);
            const Types::U32 size = immediate >= 64u ? 3u : immediate >= 32u ? 2u : immediate >= 16u ? 1u : 0u;
            const Types::U32 width = 8u << size;
            const Types::U32 op = (bits >> 8) & 15u;
            const bool isUnsigned = (bits & (1u << 24)) != 0;
            const Types::U32 left = immediate - width;
            const Types::U32 right = width * 2u - immediate;

            if (immediate < 8u) return false;

            if (op == 10u)
            {
                // VSHLL, and VMOVL when it shifts by nothing.
                if (quad || size == 3u || (vd & 1u) != 0) return false;

                LoadVector(0, vm, false);
                Packed(PackedWiden(size, !isUnsigned), 0, 0);
                if (left != 0) PackedShift(0x71u + size, 6, 0, left);
                StoreVector(vd, 0, true);
                return true;
            }

            if (op == 8u)
            {
                // VSHRN; with bit 6 it rounds.
                if (quad || size == 3u || isUnsigned || (vm & 1u) != 0) return false;

                LoadVector(0, vm, true);
                PackedShift(0x71u + size, 2, 0, right);
                NarrowVector(size);
                StoreVector(vd, 0, false);
                return true;
            }

            if (quad && ((vd | vm) & 1u) != 0) return false;

            if (op == 5u)
            {
                // With the unsigned bit this is VSLI.
                if (isUnsigned) return false;

                LoadVector(0, vm, quad);
                ShiftLanes(size, 6, left);
            }
            else if (op <= 1u)
            {
                if (!isUnsigned && (size == 0 || size == 3u)) return false;

                LoadVector(0, vm, quad);
                ShiftLanes(size, isUnsigned ? 2 : 4, right);
                if (op == 1u) AccumulateVector(vd, size, false, quad);
            }
            else
            {
                return false;
            }

            StoreVector(vd, 0, quad);

            return true;
        }

        // Shifts the lanes of xmm0. Bytes are shifted as words, without what crosses from one to the other. Uses rax and xmm1.
        void ShiftLanes(Types::U32 size, Types::U32 extension, Types::U32 amount)
        {
            PackedShift(size == 0 ? 0x71u : 0x70u + size, extension, 0, amount);
            if (size != 0) return;

            const Types::U32 kept = extension == 2 ? 0xFFu >> amount : (0xFFu << amount) & 0xFFu;

            PackedConstant(1, kept * 0x01010101u);
            Packed(0xDB, 0, 1);
        }

        // The low half of xmm0 = the lower halves of its lanes, which end up "size" big. Uses rax and xmm1.
        void NarrowVector(Types::U32 size)
        {
            if (size == 0)
            {
                PackedConstant(1, 0x00FF00FF);
                Packed(0xDB, 0, 1);
                Packed(0x67, 0, 0); // packuswb
            }
            else if (size == 1)
            {
                PackedShift(0x72, 6, 0, 16);
                PackedShift(0x72, 4, 0, 16);
                Packed(0x6B, 0, 0); // packssdw
            }
            else
            {
                PackedShuffle(0x66, 0, 0, 0x88);
            }
        }

        bool EmitVectorExtract(Types::U32 bits, Types::U32 vd, Types::U32 vn, Types::U32 vm, bool quad)
        {
            const Types::U32 offset = (bits >> 8) & 15u;

            if (quad ? ((vd | vn | vm) & 1u) != 0 : offset >= 8u) return false;

            if (quad)
            {
                LoadVector(0, vm, true);
                LoadVector(1, vn, true);
                emit.Registers(false, 0x0F3A0F, 3, 0, 1, 0x66); // palignr xmm0, xmm1, offset
                emit.Byte(offset);
            }
            else
            {
                LoadVector(0, vn, false);
                LoadVector(1, vm, false);
                Packed(0x6C, 0, 1); // punpcklqdq
                PackedShift(0x73, 3, 0, offset);
            }

            StoreVector(vd, 0, quad);

            return true;
        }

        bool EmitVectorUnary(Types::U32 bits, Types::U32 vd, Types::U32 vm, bool quad)
        {
            const Types::U32 group = (bits >> 16) & 3u;
            const Types::U32 op = (bits >> 7) & 31u;
            const Types::U32 size = (bits >> 18) & 3u;

            if ((bits & 0x10u) != 0) return false;

            // VMOVN
            if (group == 2u && op == 4u && !quad && size != 3u && (vm & 1u) == 0)
            {
                LoadVector(0, vm, true);
                NarrowVector(size);
                StoreVector(vd, 0, false);
                return true;
            }

            if (group > 1u || (quad && ((vd | vm) & 1u) != 0)) return false;

            if (group == 0)
            {
                if (op == 11u && size == 0)
                {
                    LoadVector(0, vm, quad);
                    Packed(0x76, 1, 1);
                    Packed(0xEF, 0, 1);
                    StoreVector(vd, 0, quad);
                    return true;
                }

                // VREV64.8 and VREV32.8
                if (op > 1u || size != 0) return false;

                for (Types::U32 number = 0; number < (quad ? 2u : 1u); ++number)
                {
                    emit.Memory(0, true, 0x8B, 1, RAX, RBP, VectorOffset((vm + number) * 8u));
                    emit.Byte(0x48); emit.Byte(0x0F); emit.Byte(0xC8); // bswap rax
                    if (op == 1u) emit.ShiftImmediate(true, SHIFT_ROTATE, RAX, 32);
                    emit.Memory(0, true, 0x89, 1, RAX, RBP, VectorOffset((vd + number) * 8u));
                }

                return true;
            }

            if (size == 3u) return false;

            const Types::U32 greater = Pick(size, 0x64, 0x65, 0x66, 0);

            Packed(0xEF, 1, 1);

            switch (op)
            {
                case 0: LoadVector(0, vm, quad); Packed(greater, 0, 1); StoreVector(vd, 0, quad); return true;
                case 2: LoadVector(0, vm, quad); Packed(Pick(size, 0x74, 0x75, 0x76, 0), 0, 1); StoreVector(vd, 0, quad); return true;
                case 4: LoadVector(0, vm, quad); Packed(greater, 1, 0); StoreVector(vd, 1, quad); return true;
                case 6: LoadVector(0, vm, quad); Packed(In38(0x1Cu + size), 0, 0); StoreVector(vd, 0, quad); return true;
                case 7: LoadVector(0, vm, quad); Packed(PackedSubtract(size), 1, 0); StoreVector(vd, 1, quad); return true;
                default: return false;
            }
        }

        // Operations that double the width of the lanes, and those with one lane of a register for the second operand.
        bool EmitVectorLong(Types::U32 bits, Types::U32 vd, Types::U32 vn, Types::U32 vm, bool byScalar)
        {
            const Types::U32 op = (bits >> 8) & 15u;
            const Types::U32 size = (bits >> 20) & 3u;
            const bool isSigned = (bits & (1u << 24)) == 0;

            if (!byScalar)
            {
                const bool wideLeft = op == 1u || op == 3u;

                if ((vd & 1u) != 0 || (wideLeft && (vn & 1u) != 0)) return false;
                if (op > 3u && op != 8u && op != 10u && op != 12u) return false;

                LoadVector(0, vn, wideLeft);
                LoadVector(1, vm, false);
                if (!wideLeft) Packed(PackedWiden(size, isSigned), 0, 0);
                Packed(PackedWiden(size, isSigned), 1, 1);

                if (op <= 3u) Packed(op <= 1u ? PackedAdd(size + 1u) : PackedSubtract(size + 1u), 0, 1);
                else MultiplyWide(op, vd, size, isSigned);

                StoreVector(vd, 0, true);
                return true;
            }

            if (size == 0) return false;

            // The lane, in every lane of xmm1.
            const Types::U32 reg = bits & (size == 1 ? 7u : 15u);
            const Types::U32 lane = size == 1 ? ((bits >> 3) & 1u) | ((bits >> 4) & 2u) : (bits >> 5) & 1u;
            const bool wide = op == 2u || op == 6u || op == 10u;

            // Without the long forms, bit 24 tells quadword registers.
            if (!wide && op != 0 && op != 4u && op != 8u) return false;
            if (wide ? (vd & 1u) != 0 : !isSigned && ((vd | vn) & 1u) != 0) return false;

            LoadVector(1, reg, false);
            if (size == 1) PackedShuffle(0xF2, 1, 1, lane * 0x55u); // pshuflw
            PackedShuffle(0x66, 1, 1, size == 1 ? 0u : lane * 0x55u);

            if (wide)
            {
                LoadVector(0, vn, false);
                Packed(PackedWiden(size, isSigned), 0, 0);
                Packed(PackedWiden(size, isSigned), 1, 1);
                MultiplyWide(op == 2u ? 8u : op == 6u ? 10u : 12u, vd, size, isSigned);
                StoreVector(vd, 0, true);
                return true;
            }

            LoadVector(0, vn, !isSigned);
            Packed(size == 1 ? 0xD5 : In38(0x40), 0, 1);
            if (op != 8u) AccumulateVector(vd, size, op == 4u, !isSigned);
            StoreVector(vd, 0, !isSigned);

            return true;
        }

        // xmm0 = xmm0 * xmm1, both widened from "size", and added to or taken from vd for op 8 or 10.
        void MultiplyWide(Types::U32 op, Types::U32 vd, Types::U32 size, bool isSigned)
        {
            Packed(size == 0 ? 0xD5 : size == 1 ? In38(0x40) : isSigned ? In38(0x28) : 0xF4, 0, 1);
            if (op != 12u) AccumulateVector(vd, size + 1u, op == 10u, true);
        }

        // VADD, VSUB, VMUL, VMLA and VMLS of singles. The interpreter's code does whatever has to do with a NaN or a denormal, which
        // the standard FPSCR treats in its own way: comparing the result with itself finds both.
        bool EmitVectorFloat(Types::U32 bits, Types::U32 vd, Types::U32 vn, Types::U32 vm, bool quad)
        {
            const Types::U32 which = bits & 0xFFB00F10u;
            const bool accumulate = which == 0xF2000D10u || which == 0xF2200D10u;

            if (which != 0xF2000D00u && which != 0xF2200D00u && which != 0xF3000D10u && !accumulate) return false;

            ClearInexact();
            LoadVector(0, vn, quad);
            LoadVector(1, vm, quad);
            emit.Registers(false, which == 0xF2000D00u ? SSE_ADD : which == 0xF2200D00u ? SSE_SUBTRACT : SSE_MULTIPLY, 2, 0, 1);

            if (accumulate)
            {
                Packed(PACKED_MOVE, 1, 0);
                LoadVector(0, vd, quad);
                emit.Registers(false, which == 0xF2000D10u ? SSE_ADD : SSE_SUBTRACT, 2, 0, 1);
            }

            Packed(PACKED_MOVE, 2, 0);
            emit.Registers(false, 0xC20F, 2, 2, 0); // cmpunordps xmm2, xmm0
            emit.Byte(3);
            emit.Registers(false, 0x500F, 2, RAX, 2); // movmskps eax, xmm2
            emit.Registers(false, 0x85, 1, RAX, RAX);
            DetourIf(CC_NE);
            TakeInexact();
            StoreVector(vd, 0, quad);
            detours[index].back = emit.cursor;

            return true;
        }

        // ---- floating point on one value: the usual cases in line. Whatever raises more than "inexact", has to do with a NaN or
        // runs with other modes than the usual ones takes a detour through the interpreter's code, before anything has changed.
        static constexpr Types::U32 SSE_ADD = 0x580F;
        static constexpr Types::U32 SSE_MULTIPLY = 0x590F;
        static constexpr Types::U32 SSE_SUBTRACT = 0x5C0F;
        static constexpr Types::U32 SSE_DIVIDE = 0x5E0F;
        static constexpr Types::U32 SSE_ROOT = 0x510F;
        static constexpr Types::U32 SSE_LOAD = 0x100F;
        static constexpr Types::U32 SSE_STORE = 0x110F;

        static Types::U32 Precision(bool wide) { return wide ? 0xF2u : 0xF3u; }
        static Types::I32 ScalarOffset(Types::U32 n, bool wide) { return VectorOffset(n * (wide ? 8u : 4u)); }

        // xmm = xmm <operation> register n
        void Sse(Types::U32 opcode, bool wide, Types::U32 xmm, Types::U32 n) { emit.Memory(Precision(wide), false, opcode, 2, xmm, RBP, ScalarOffset(n, wide)); }

        void RequirePlainModes()
        {
            emit.Memory(0, false, 0xF7, 1, 0, RBP, OFFSET_FPSCR);
            emit.Word(STATUS_MODES);
            DetourIf(CC_NE);
        }

        // Clears the host's flags, unless the guest's inexact flag is set already: then it makes no difference who raised it.
        void ClearInexact()
        {
            emit.Memory(0, false, 0xF6, 1, 0, RBP, OFFSET_FPSCR);
            emit.Byte(STATUS_INEXACT);
            Types::U8* raised = emit.Jump(CC_NE);
            emit.Memory(0, false, 0xAE0F, 2, 2, RBP, InContext(offsetof(Context, plainStatus))); // ldmxcsr
            Assembler::Patch(raised, emit.cursor);
        }

        // Takes over what the operations since ClearInexact have raised.
        void TakeInexact()
        {
            emit.Memory(0, false, 0xAE0F, 2, 3, RBP, InContext(offsetof(Context, hostStatus))); // stmxcsr
            ContextOperation(false, 0x8B, RCX, offsetof(Context, hostStatus));
            emit.Registers(false, 0xF6, 1, 0, RCX); // test cl, others
            emit.Byte(HOST_STATUS_OTHERS);
            DetourIf(CC_NE);
            emit.ShiftImmediate(false, SHIFT_RIGHT, RCX, 1);
            emit.ArithmeticImmediate(false, 4, RCX, STATUS_INEXACT, RDX);
            emit.Memory(0, false, 0x09, 1, RCX, RBP, OFFSET_FPSCR);
        }

        // No operation gives a NaN here.
        void RefuseNan(Types::U32 xmm, bool wide)
        {
            emit.Registers(false, 0x2E0F, 2, xmm, xmm, wide ? 0x66 : 0); // ucomis
            DetourIf(0xA);                                               // jp
        }

        void EmitScalar(const Operation& op)
        {
            switch (op.scalar)
            {
                case Scalar::Constant: EmitScalarConstant(op); break;
                case Scalar::Copy:
                case Scalar::Absolute:
                case Scalar::Negate: EmitScalarSign(op); break;
                case Scalar::Compare:
                case Scalar::CompareZero: EmitScalarCompare(op); break;
                case Scalar::FromSigned:
                case Scalar::FromUnsigned: EmitScalarFromInteger(op); break;
                case Scalar::ToSigned:
                case Scalar::ToUnsigned: EmitScalarToInteger(op); break;
                case Scalar::ChangeSize: EmitScalarSize(op); break;
                default: EmitScalarArithmetic(op); break;
            }

            detours[index].back = emit.cursor;
        }

        void EmitScalarConstant(const Operation& op)
        {
            if (!op.wide)
            {
                StoreConstant(ScalarOffset(op.vd, false), op.immediate);
                return;
            }

            emit.MoveImmediate(RAX, std::bit_cast<Types::U64>(static_cast<double>(std::bit_cast<float>(op.immediate))));
            emit.Memory(0, true, 0x89, 1, RAX, RBP, ScalarOffset(op.vd, true));
        }

        void EmitScalarSign(const Operation& op)
        {
            RequirePlainModes();
            emit.Memory(0, op.wide, 0x8B, 1, RAX, RBP, ScalarOffset(op.vm, op.wide));
            // Without the sign, a NaN is above infinity.
            emit.MoveImmediate(RDX, op.wide ? 0xFFE0000000000000ull : 0xFF000000ull);
            emit.Indexed(0, op.wide, 0x8D, 1, RCX, RAX, RAX, 0, 0);
            emit.Arithmetic(op.wide, 7, RCX, RDX);
            DetourIf(CC_A);

            if (op.scalar != Scalar::Copy)
            {
                // btc or btr rax, the top bit
                emit.Registers(op.wide, 0xBA0F, 2, op.scalar == Scalar::Negate ? 7 : 6, RAX);
                emit.Byte(op.wide ? 63 : 31);
            }

            emit.Memory(0, op.wide, 0x89, 1, RAX, RBP, ScalarOffset(op.vd, op.wide));
        }

        void EmitScalarCompare(const Operation& op)
        {
            RequirePlainModes();
            Sse(SSE_LOAD, op.wide, 0, op.vd);

            if (op.scalar == Scalar::CompareZero)
            {
                emit.Registers(false, 0x570F, 2, 1, 1); // xorps xmm1, xmm1
                emit.Registers(false, 0x2E0F, 2, 0, 1, op.wide ? 0x66 : 0);
            }
            else
            {
                emit.Memory(op.wide ? 0x66 : 0, false, 0x2E0F, 2, 0, RBP, ScalarOffset(op.vm, op.wide));
            }

            DetourIf(0xA); // jp
            emit.MoveImmediate(RAX, Arm32Internal::FLAG_C);
            emit.MoveImmediate(RCX, Arm32Internal::FLAG_Z | Arm32Internal::FLAG_C);
            emit.MoveImmediate(RDX, Arm32Internal::FLAG_N);
            emit.Registers(false, 0x440F, 2, RAX, RCX); // cmove
            emit.Registers(false, 0x420F, 2, RAX, RDX); // cmovb
            emit.Memory(0, false, 0x8B, 1, RCX, RBP, OFFSET_FPSCR);
            emit.ArithmeticImmediate(false, 4, RCX, ~FLAGS_MASK, RDX);
            emit.Arithmetic(false, 1, RCX, RAX);
            emit.Memory(0, false, 0x89, 1, RCX, RBP, OFFSET_FPSCR);
        }

        void EmitScalarFromInteger(const Operation& op)
        {
            const bool isSigned = op.scalar == Scalar::FromSigned;

            // Every one of them has its double.
            if (!op.wide)
            {
                RequirePlainModes();
                ClearInexact();
            }

            emit.Registers(false, 0x570F, 2, 0, 0); // xorps xmm0, xmm0
            emit.Memory(0, false, 0x8B, 1, RAX, RBP, ScalarOffset(op.vm, false));
            emit.Byte(Precision(op.wide));
            if (!isSigned) emit.Byte(0x48);
            emit.Byte(0x0F); emit.Byte(0x2A); emit.Byte(0xC0); // cvtsi2ss xmm0, eax or rax
            if (!op.wide) TakeInexact();
            Sse(SSE_STORE, op.wide, 0, op.vd);
        }

        void EmitScalarToInteger(const Operation& op)
        {
            const bool isSigned = op.scalar == Scalar::ToSigned;

            RequirePlainModes();
            ClearInexact();
            Sse(SSE_LOAD, op.wide, 0, op.vm);
            emit.Byte(Precision(op.wide));
            if (!isSigned) emit.Byte(0x48);
            emit.Byte(0x0F); emit.Byte(0x2C); emit.Byte(0xC0); // cvttss2si eax or rax, xmm0

            if (isSigned)
            {
                // What the host gives for whatever does not fit.
                emit.ArithmeticImmediate(false, 7, RAX, 0x80000000u, RCX);
                DetourIf(CC_E);
            }
            else
            {
                emit.MoveRegister(true, RCX, RAX);
                emit.ShiftImmediate(true, SHIFT_RIGHT, RCX, 32);
                DetourIf(CC_NE);
            }

            TakeInexact();
            emit.Memory(0, false, 0x89, 1, RAX, RBP, ScalarOffset(op.vd, false));
        }

        void EmitScalarSize(const Operation& op)
        {
            RequirePlainModes();
            if (op.wide) ClearInexact();
            Sse(SSE_LOAD, op.wide, 0, op.vm);
            RefuseNan(0, op.wide);
            emit.Registers(false, 0x5A0F, 2, 0, 0, Precision(op.wide)); // cvtsd2ss or cvtss2sd
            if (op.wide) TakeInexact();
            Sse(SSE_STORE, !op.wide, 0, op.vd);
        }

        // eax or rax = register n with its sign turned, and from there to an xmm register
        void LoadNegated(Types::U32 xmm, bool wide, Types::U32 n)
        {
            emit.Memory(0, wide, 0x8B, 1, RAX, RBP, ScalarOffset(n, wide));
            emit.Registers(wide, 0xBA0F, 2, 7, RAX);
            emit.Byte(wide ? 63 : 31);
            emit.Registers(wide, 0x6E0F, 2, xmm, RAX, 0x66);
        }

        void EmitScalarArithmetic(const Operation& op)
        {
            const bool wide = op.wide;
            Types::U32 result = 0;

            RequirePlainModes();
            ClearInexact();

            switch (op.scalar)
            {
                case Scalar::Add:
                case Scalar::Subtract:
                case Scalar::Multiply:
                case Scalar::NegatedMultiply:
                case Scalar::Divide:
                    Sse(SSE_LOAD, wide, 0, op.vn);
                    Sse(op.scalar == Scalar::Add ? SSE_ADD : op.scalar == Scalar::Subtract ? SSE_SUBTRACT : op.scalar == Scalar::Divide ? SSE_DIVIDE : SSE_MULTIPLY, wide, 0, op.vm);
                    break;
                case Scalar::Root:
                    emit.Registers(false, 0x570F, 2, 0, 0);
                    Sse(SSE_ROOT, wide, 0, op.vm);
                    break;
                default:
                    Sse(SSE_LOAD, wide, 1, op.vn);
                    Sse(SSE_MULTIPLY, wide, 1, op.vm);

                    if (op.scalar == Scalar::NegatedAccumulate)
                    {
                        Sse(SSE_SUBTRACT, wide, 1, op.vd);
                        result = 1;
                        break;
                    }

                    if (op.scalar == Scalar::NegatedAccumulateNegated) LoadNegated(0, wide, op.vd);
                    else Sse(SSE_LOAD, wide, 0, op.vd);

                    emit.Registers(false, op.scalar == Scalar::Accumulate ? SSE_ADD : SSE_SUBTRACT, 2, 0, 1, Precision(wide));
                    break;
            }

            RefuseNan(result, wide);
            TakeInexact();
            Sse(SSE_STORE, wide, result, op.vd);

            if (op.scalar == Scalar::NegatedMultiply)
            {
                emit.Memory(0, false, 0x80, 1, 6, RBP, ScalarOffset(op.vd, wide) + (wide ? 7 : 3));
                emit.Byte(0x80);
            }
        }

        void EmitReadStatus(const Operation& op)
        {
            if (op.rd != PC)
            {
                EmitRead(op.rd, OFFSET_FPSCR);
                return;
            }

            // No result has both N and Z.
            emit.Memory(0, false, 0x8B, 1, RAX, RBP, OFFSET_FPSCR);
            emit.MoveRegister(false, RCX, RAX);
            emit.ArithmeticImmediate(false, 4, RCX, 0xC0000000u, RDX);
            emit.ArithmeticImmediate(false, 7, RCX, 0xC0000000u, RDX);
            StopIf(CC_E);
            emit.ArithmeticImmediate(false, 6, RCX, 0x40000000u, RDX);
            emit.Memory(0, false, 0x89, 1, RCX, RBP, OFFSET_RESULT);
            emit.Registers(false, 0xBA0F, 2, 4, RAX); // bt eax, 29
            emit.Byte(29);
            SetByte(CC_B, OFFSET_CARRY);
            emit.Registers(false, 0xBA0F, 2, 4, RAX); // bt eax, 28
            emit.Byte(28);
            SetByte(CC_B, OFFSET_OVERFLOW);
            flags.result = FlagState::Source::Stored;
            flags.carry = FlagState::Source::Stored;
            flags.joined = false;
        }

        // An instruction that only changes registers, done by the interpreter's own code. "vector": no core registers.
        void CallHelper(Types::U32 raw, bool vector)
        {
            for (Types::U32 n = 0; n < 15; ++n) if (HeldAcross(n, vector)) emit.Memory(0, false, 0x89, 1, HOST_OF[n], RBP, RegisterOffset(n));

            emit.MoveRegister(true, RCX, RBP);
            emit.MoveImmediate(RDX, raw);
            emit.MoveImmediate(R8, thumb ? 1 : 0);
            emit.MoveImmediate(R9, vector ? 1 : 0);
            emit.MoveImmediate(RAX, reinterpret_cast<Types::U64>(&RunRegisterOnly));
            emit.Byte(0xFF); emit.Byte(0xD0);

            for (Types::U32 n = 0; n < 15; ++n) if (HeldAcross(n, vector)) emit.Memory(0, false, 0x8B, 1, HOST_OF[n], RBP, RegisterOffset(n));

            emit.Registers(false, 0x85, 1, RAX, RAX);
            StopIf(CC_E);
        }

        // Host registers to save around a call: all of them when it may read or change the guest's, else what a call destroys.
        static bool HeldAcross(Types::U32 n, bool vector) { return HOST_OF[n] != IN_MEMORY && (!vector || (HOST_OF[n] >= R8 && HOST_OF[n] <= R11)); }

        // ---- branches
        // lr = the address after this instruction, with the instruction set in bit 0. Uses rcx.
        void SetLink()
        {
            LoadPc(RCX, static_cast<Types::I32>((offsets[index] + operations[index].length) | (thumb ? 1u : 0u)));
            Store(LR, RCX);
        }

        void EmitBranch(const Operation& op)
        {
            StoreFlags(flags);
            if (op.link) SetLink();

            // From T32 to A32 the target counts from the aligned pc.
            const Types::I32 correction = op.toggle && thumb ? PcDistance(true) - PcDistance(false) : 0;

            ExitDirect(index, static_cast<Types::I32>(offsets[index]) + op.displacement + correction, op.toggle);
        }

        void EmitBranchRegister(const Operation& op)
        {
            StoreFlags(flags);

            if (op.rm == PC) LoadPc(RAX, PcDistance(false));
            else Load(RAX, op.rm);

            if (op.link) SetLink();

            ExitIndirect(op.exchange);
        }

    public:
        // The code every run goes through.
        static void EmitFrame(Arm32Translator::Cache& cache)
        {
            static constexpr Types::U32 SAVED[8] = {RBX, RBP, RSI, RDI, R12, R13, R14, R15};
            Assembler emit(cache.memory);

            cache.enter = reinterpret_cast<decltype(cache.enter)>(emit.cursor);

            for (const Types::U32 host : SAVED)
            {
                if (host >= 8) emit.Byte(0x41);
                emit.Byte(0x50u | (host & 7u));
            }

            // Room for the arguments of a call, and the alignment it wants.
            emit.ArithmeticImmediate(true, 5, RSP, 40, RAX);
            emit.MoveRegister(true, RBP, RCX);
            emit.MoveRegister(true, RAX, RDX);
            emit.Memory(0, true, 0x8B, 1, R15, RBP, InContext(offsetof(Context, readEntries)));
            for (Types::U32 n = 0; n < 15; ++n) if (HOST_OF[n] != IN_MEMORY) emit.Memory(0, false, 0x8B, 1, HOST_OF[n], RBP, RegisterOffset(n));
            emit.Byte(0xFF); emit.Byte(0xE0); // jmp rax

            cache.leaveUntied = emit.cursor;
            emit.Memory(0, false, 0xC7, 1, 0, RBP, InContext(offsetof(Context, untied)));
            emit.Word(1);
            Types::U8* fromUntied = emit.Jump(CC_ALWAYS);

            cache.leaveStopped = emit.cursor;
            emit.Memory(0, false, 0xC7, 1, 0, RBP, InContext(offsetof(Context, stopped)));
            emit.Word(1);

            cache.leave = emit.cursor;
            Assembler::Patch(fromUntied, emit.cursor);
            for (Types::U32 n = 0; n < 15; ++n) if (HOST_OF[n] != IN_MEMORY) emit.Memory(0, false, 0x89, 1, HOST_OF[n], RBP, RegisterOffset(n));
            emit.ArithmeticImmediate(true, 0, RSP, 40, RAX);

            for (Types::U32 number = 8; number > 0; --number)
            {
                const Types::U32 host = SAVED[number - 1u];

                if (host >= 8) emit.Byte(0x41);
                emit.Byte(0x58u | (host & 7u));
            }

            emit.Byte(0xC3);

            cache.lookup = emit.cursor;
            EmitLookup(emit, cache.leave);
            cache.firstCode = Aligned(emit.cursor, 64);
        }
    };

    void Reset(Arm32Translator::Cache& cache)
    {
        cache.code = cache.firstCode;
        cache.cold = cache.memory + CODE_BYTES;
        cache.data = cache.cold + COLD_BYTES;
        cache.blocks = 0;
        cache.exitCount = 0;
        cache.untied = nullptr;
        std::memset(cache.entries, 0, sizeof(cache.entries));
        std::memset(cache.hot, 0, sizeof(cache.hot));
        std::memset(cache.jumps, 0, sizeof(cache.jumps));
    }

    Types::U32 HashOf(Types::U64 location) { return static_cast<Types::U32>((location * 0x9E3779B97F4A7C15ull) >> (64 - TABLE_BITS)); }

    // The entry of the location, or the free one where it belongs.
    Entry& Slot(Arm32Translator::Cache& cache, Types::U64 location)
    {
        Types::U32 index = HashOf(location);

        while (cache.entries[index].location != 0 && cache.entries[index].location != location) index = (index + 1u) & (TABLE_ENTRIES - 1u);

        return cache.entries[index];
    }

    Block* Translate(Arm32Translator::Cache& cache, const Types::U8* code, Types::U32 available, bool thumb, Types::U32 epoch)
    {
        // The copy of the guest's code lies behind the block.
        Block* block = reinterpret_cast<Block*>(cache.data);
        Types::U8* copy = cache.data + sizeof(Block);

        *block = {};
        block->epoch = epoch;
        block->source = code;

        BlockBuilder(cache, *block, code, thumb).Build(available);

        if (block->count == 0) return nullptr;

        std::memcpy(copy, code, block->codeBytes);
        block->code = copy;
        cache.data = Aligned(copy + block->codeBytes, 16);

        return block;
    }

    bool Full(const Arm32Translator::Cache& cache)
    {
        const Types::U8* const cold = cache.memory + CODE_BYTES;
        const Types::U8* const data = cold + COLD_BYTES;

        return cache.code + ROOM > cold || cache.cold + ROOM > data || cache.data + ROOM > data + DATA_BYTES || cache.exitCount + EXIT_RESERVE > EXIT_LIMIT ||
               cache.blocks >= TABLE_LIMIT;
    }

    // The block for the code, or null while it is not worth translating ("cold") or cannot be.
    Block* Find(Arm32Translator::Cache& cache, const Types::U8* code, Types::U32 available, bool thumb, bool& cold)
    {
        // Read before the code is looked at: a change that comes later has a later epoch.
        const Types::U32 epoch = __atomic_load_n(Translator::CodeEpoch(code), __ATOMIC_SEQ_CST);
        const Types::U64 location = LocationOf(code, thumb);
        Entry* entry = &Slot(cache, location);
        Types::U32 word = 0;

        std::memcpy(&word, code, available < 4 ? available : 4);

        if (entry->location != 0)
        {
            Block* block = entry->block;

            if (block == nullptr)
            {
                if (entry->word == word) return nullptr;
            }
            else
            {
                if (block->epoch == epoch) return block;

                if (std::memcmp(block->code, code, block->codeBytes) == 0)
                {
                    block->epoch = epoch;
                    return block;
                }
            }
        }
        else
        {
            Types::U8& heat = cache.hot[HashOf(location) & (HOT_ENTRIES - 1u)];

            if (++heat < HOT_COUNT)
            {
                cold = true;
                return nullptr;
            }

            heat = 0;
        }

        if (Full(cache))
        {
            Reset(cache);
            entry = &Slot(cache, location);
        }

        if (entry->location == 0) cache.blocks = cache.blocks + 1;

        const Block* const replaced = entry->block;

        *entry = {location, Translate(cache, code, available, thumb, epoch), word};

        // Other blocks may be tied to the one that was here, whose code is no more.
        if (replaced != nullptr && entry->block != nullptr)
        {
            Assembler emit(const_cast<Types::U8*>(replaced->entry));

            Assembler::Patch(emit.Jump(CC_ALWAYS), entry->block->entry);
        }

        return entry->block;
    }

    // What an entry of the jump table is good for: the address space on the core, as long as no translation of its code is lost.
    Types::U32 TokenFor(Arm32Translator::Cache& cache, Types::U32 core)
    {
        static constexpr Types::U32 LOSS_LIMIT = 1u << 13;

        if (cache.seenLosses != *cache.losses || cache.lossNumber == 0)
        {
            cache.seenLosses = *cache.losses;
            cache.lossNumber = cache.lossNumber + 1;

            if (cache.lossNumber == LOSS_LIMIT)
            {
                std::memset(cache.jumps, 0, sizeof(cache.jumps));
                cache.lossNumber = 1;
            }
        }

        return (cache.lossNumber << 19) | (core << 16) | Mmu::AsidOfCoreWord(cache.readWords[core]);
    }
}

Arm32Translator::Cache* Arm32Translator::Create(bool parallel, Arm32Translator::Counts* helped)
{
    void* memory = VirtualAlloc(nullptr, MEMORY_BYTES + EXIT_LIMIT * sizeof(Exit), MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (memory == nullptr) return nullptr;

    Arm32Translator::Cache* cache = new Arm32Translator::Cache();

    cache->parallel = parallel;
    cache->helped = helped;
    cache->memory = static_cast<Types::U8*>(memory);
    cache->exits = reinterpret_cast<Exit*>(cache->memory + MEMORY_BYTES);
    cache->readEntries = Mmu::FastEntries(Types::AccessType::Read);
    cache->writeDistance = static_cast<Types::I32>(reinterpret_cast<const Types::U8*>(Mmu::FastEntries(Types::AccessType::Write)) -
                                                   reinterpret_cast<const Types::U8*>(cache->readEntries));
    cache->readWords = Mmu::FastCoreWord(Types::AccessType::Read, 0);
    cache->writeWords = Mmu::FastCoreWord(Types::AccessType::Write, 0);
    cache->losses = Mmu::FastLosses();
    cache->executed = Mmu::FastExecuted();
    BlockBuilder::EmitFrame(*cache);
    Reset(*cache);

    return cache;
}

void Arm32Translator::Destroy(Arm32Translator::Cache* cache)
{
    if (cache == nullptr) return;

    VirtualFree(cache->memory, 0, MEM_RELEASE);
    delete cache;
}

Arm32Translator::Run Arm32Translator::Execute(Arm32Translator::Cache& cache, Arm32Translator::Frame& frame, CpuState::Core& core,
                                              const Arm32Translator::Request& request)
{
    static constexpr Types::U32 ALWAYS_RAISED = 1;

    Arm32::State& state = frame.state;
    Arm32Translator::Context& context = frame.context;
    const bool thumb = (state.cpsr & Arm32Internal::FLAG_T) != 0;
    const Types::U32 both = Arm32Internal::FLAG_N | Arm32Internal::FLAG_Z;

    // An IT block goes on, or the flags are in a state no result leaves them in.
    if ((state.cpsr & BLOCK_STATE_MASK) != 0 || (state.cpsr & both) == both || !state.floatingEnabled) return {0, 0, true, false};

    bool cold = false;
    Block* const block = Find(cache, request.location, request.available, thumb, cold);

    // Find may have emptied the cache, and with it the way out.
    if (cache.untied != nullptr && block != nullptr && cache.untied->target == LocationOf(request.location, thumb))
    {
        Assembler::Patch(cache.untied->site, block->entry);
    }

    cache.untied = nullptr;

    if (block == nullptr) return {0, 0, true, cold};
    if (block->count > request.budget || (request.withoutStores && block->stores)) return {0, 0, true, false};

    const Types::U32 pc = state.r[15];
    const Types::U32 slot = core.coreIndex & (Types::NUM_CORES - 1u);
    const Types::U64 token = Types::U64(TokenFor(cache, slot)) << 32;
    const Types::U32 key = pc | (thumb ? 1u : 0u);
    Types::U64 word = 0;

    __builtin_memcpy(&word, &core.currentEl, sizeof(word));
    word &= Mmu::FAST_CONTEXT_STATE_MASK;

    context.readEntries = cache.readEntries;
    context.readWord = word | cache.readWords[slot];
    context.writeWord = word | cache.writeWords[slot];
    context.jumps = cache.jumps;
    context.jumpToken = token;
    // Without stores the block after this one has to be looked at first.
    context.signals = request.withoutStores ? &ALWAYS_RAISED : request.signals;
    context.signalMask = request.withoutStores ? ALWAYS_RAISED : request.signalMask;
    context.core = &core;
    context.helped = cache.helped;
    context.budget = request.budget - block->count;
    context.result = (state.cpsr & both) ^ Arm32Internal::FLAG_Z;
    context.carry = (state.cpsr & Arm32Internal::FLAG_C) != 0 ? 1 : 0;
    context.overflow = (state.cpsr & Arm32Internal::FLAG_V) != 0 ? 1 : 0;
    context.pc = pc;
    context.exit = 0;
    context.stopped = 0;
    context.untied = 0;
    context.plainStatus = HOST_STATUS;
    cache.jumps[JumpIndex(key)] = {token | key, block->entry};
    Mmu::NoteExecuted(cache.executed, pc);

    cache.enter(&state, block->body);

    const Types::U32 done = request.budget - context.budget;

    if (done == 0) return {0, 0, true, false};

    const Exit& exit = cache.exits[context.exit];

    state.r[15] = context.pc;
    state.cpsr = (state.cpsr & ~FLAGS_MASK) | (context.result & Arm32Internal::FLAG_N) | (context.result == 0 ? Arm32Internal::FLAG_Z : 0u) |
                 (context.carry != 0 ? Arm32Internal::FLAG_C : 0u) | (context.overflow != 0 ? Arm32Internal::FLAG_V : 0u);
    state.retired += done;
    state.instruction = exit.instruction;
    state.instructionBytes = exit.instructionBytes;

    if (context.untied != 0) cache.untied = &exit;

    return {done, exit.indirect ? context.previousPc + static_cast<Types::U32>(exit.distance) : context.pc - static_cast<Types::U32>(exit.distance),
            context.stopped != 0, false};
}

#else

Arm32Translator::Cache* Arm32Translator::Create(bool, Arm32Translator::Counts*) { return nullptr; }
void Arm32Translator::Destroy(Arm32Translator::Cache*) {}

Arm32Translator::Run Arm32Translator::Execute(Arm32Translator::Cache&, Arm32Translator::Frame&, CpuState::Core&, const Arm32Translator::Request&)
{
    return {0, 0, true, false};
}

#endif
