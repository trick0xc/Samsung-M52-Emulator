#pragma once

#include "CpuState.hpp"
#include "Decoder.hpp"
#include "Mmu.hpp"
#include "Types.hpp"

// Turns straight runs of A64 code into x86-64 code. It is an accelerator for the interpreter, never a second implementation of
// the machine: a block does only what has no side effect outside the registers and RAM that is already in the thread's fast
// translation table. At anything else (a table miss, a device, a barrier, a system register, an exclusive) it stops before that
// instruction and the interpreter runs it. So the guest sees the same execution, instruction by instruction, with or without it.
//
// Blocks are found by the host address of the code. A block is compared with the code it was made from the first time it is used
// after CodeChanged() for its page, which follows the guest's instruction cache maintenance: the architecture makes that a duty of whoever
// writes code, before anyone may count on running it. Every thread has its own cache: nothing here is shared or locked.
//
// A block that ends in a branch goes straight on to the next one, until the budget is spent, a signal arrives or there is something for the interpreter to do. A branch inside its page is tied to its target the first time both exist: whatever the
// page is mapped at, they lie at the same distance. Any other target is looked up by guest address in a table that holds only
// for the current translations.
namespace Translator
{
    static constexpr Types::U32 MAX_INSTRUCTIONS = 32;

    struct Jump
    {
        Types::U64 pc;
        Types::U64 word;
        const Types::U8* entry;
        Types::U64 unused;
    };

    static constexpr Types::U32 JUMP_ENTRIES = 32768;
    static constexpr Types::U32 JUMP_FOLD_SHIFT = 15;

    inline Types::U32 JumpIndex(Types::U64 pc)
    {
        const Types::U32 word = static_cast<Types::U32>(pc >> 2);

        return (word ^ (word >> JUMP_FOLD_SHIFT)) & (JUMP_ENTRIES - 1u);
    }

    // What the emitted code reads besides the core.
    struct Context
    {
        // What an entry of the fast translation table must hold to be used now.
        Types::U64 readWord;
        Types::U64 writeWord;
        const Mmu::FastEntry* readEntries;
        const Mmu::FastEntry* writeEntries;
        // The same for an entry of the jump table.
        Types::U64 jumpWord;
        const Jump* jumps;
        // Four bytes of another thread's making, looked at between blocks: any of the bits in the mask ends the run.
        const Types::U32* signals;
        Types::U32 signalMask;
        // Instructions that may run in all.
        Types::U32 budget;
        // Out: the last instruction that completed, and whether the next one is the interpreter's.
        Types::U64 lastPc;
        Types::U32 stopped;
        // Out: the jump that led here inside the page and is not tied yet, for Link once the block at core.pc is known.
        Types::U8* linkSite;
    };

    struct Block
    {
        // Where the block itself starts, and where other blocks enter it, past the checks a dispatcher has already made.
        const Types::U8* body;
        const Types::U8* entry;
        Types::U32 epoch;
        Types::U32 count;
        Types::U8 stackSlot;
        bool stores;
        const Types::U32* words;
    };

    // Runs one instruction that touches nothing but the core's registers. False when it could not.
    using Helper = Types::U32 (*)(CpuState::Core* core, const Decoder::Instruction* instruction, Types::U64 pc);
    // The helper for an operation: the general one, or one of its own when it is worth it.
    using HelperSource = Helper (*)(Decoder::Op op);

    struct Cache;

    // Null when this host cannot run translated code. "parallel": other cores run at the same time, so barriers are real.
    Cache* Create(HelperSource helpers, bool parallel);
    void Destroy(Cache* cache);

    // The block for the code at "location" (a host address), or null while it is not worth translating or cannot be.
    // "available" is how many instructions the page still holds from there.
    const Block* Find(Cache& cache, const Types::U32* location, Types::U32 available, Types::U8 stackSlot);

    // Runs the block at guest address "pc" and those that follow. Returns how many instructions completed; core.pc is then the
    // next one, and context.lastPc the last one when there was any.
    Types::U32 Run(Cache& cache, const Block& block, CpuState::Core& core, Context& context, Types::U64 pc);

    // The jump table of the cache, for Context::jumps, and an entry in it for a block that was just found.
    const Jump* Jumps(const Cache& cache);
    void Remember(Cache& cache, const Block& block, Types::U64 pc, Types::U64 word);

    // Ties a jump reported in Context::linkSite to the block at its target. "generation" is what Generation said when the jump
    // was reported: the cache may have been emptied since, and the jump with it.
    Types::U32 Generation(const Cache& cache);
    void Link(Cache& cache, Types::U8* site, const Block& block, Types::U32 generation);

    // The guest did instruction cache maintenance, of everything or of the page that holds a host address: whatever code it
    // wrote there may be run from now on.
    void CodeChanged();
    void CodeChanged(const void* location);
    // Moves with every change of the page (and of a few others that share the counter).
    const Types::U32* CodeEpoch(const void* location);
}
