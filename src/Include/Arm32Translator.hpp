#pragma once

#include "Arm32.hpp"
#include "CpuState.hpp"
#include "Mmu.hpp"
#include "Types.hpp"

#include <map>

// Turns A32 and T32 user code into x86-64 code, under the contract of Translator.hpp: an accelerator for Arm32::Step, never a
// second implementation. A block does only what has no effect outside the registers and RAM that is already in the thread's fast
// translation table; at anything else it stops before the instruction and the interpreter runs it. The whole Arm32::State comes
// out as Step would have left it (but for fetchWindow, which is a cache).
//
// Blocks are found by the host address of the code and the instruction set, never start inside an IT block, and are compared with
// the code again the first time they are used after Translator::CodeChanged(). Every thread has its own cache.
//
// While translated code runs, r0-r8 and sp live in host registers, and the condition flags in the context. A block goes on past
// its conditional branches; the code for what is seldom needed (a branch taken, a stop) lies behind it. Flags that nothing has
// read yet are not even computed on the way: the ways out do it, from the operands.
namespace Arm32Translator
{
    static constexpr Types::U32 MAX_INSTRUCTIONS = 32;

    struct Jump
    {
        // The token of the current translations on top of the guest address, whose bit 0 tells T32 code.
        Types::U64 key;
        const Types::U8* entry;
    };

    // How often something was seen, by instruction, those of T32 with bit 32 set.
    using Counts = std::map<Types::U64, Types::U64>;

    // What the emitted code reads and writes besides the registers.
    struct Context
    {
        const Mmu::FastEntry* readEntries;
        // What an entry of the fast translation table must hold to be used now.
        Types::U64 readWord;
        Types::U64 writeWord;
        const Jump* jumps;
        Types::U64 jumpToken;
        // Four bytes of another thread's making, looked at between blocks: any of the bits in the mask ends the run.
        const Types::U32* signals;
        CpuState::Core* core;
        // Null, or where to count the instructions that are left to the interpreter's code without leaving the block.
        Counts* helped;
        Types::U32 signalMask;
        // Instructions that may still run.
        Types::U32 budget;
        // The flags: Z is set when "result" is zero, N is its bit 31.
        Types::U32 result;
        Types::U8 carry;
        Types::U8 overflow;
        Types::U16 unused;
        // Of the first instruction of the current block, and of the one before when that ended in an indirect branch.
        Types::U32 pc;
        Types::U32 previousPc;
        // Out: which way out was taken last, whether the next instruction is the interpreter's, and whether the way out could be
        // tied to the block it leads to.
        Types::U32 exit;
        Types::U32 stopped;
        Types::U32 untied;
        // The host's floating-point status with nothing raised, and what it was after the last operation.
        Types::U32 plainStatus;
        Types::U32 hostStatus;
    };

    // The registers as the emitted code finds them: the context right in front of the state.
    struct Frame
    {
        Context context;
        Arm32::State state;
    };

    struct Cache;

    // Null when this host cannot run translated code. "parallel": other cores run at the same time, so barriers are real. "helped"
    // is null or the place to count helped instructions. The cache belongs to the thread that creates it.
    Cache* Create(bool parallel, Counts* helped = nullptr);
    void Destroy(Cache* cache);

    struct Request
    {
        // The code at state.r[15] and how many bytes of its page are left from there.
        const Types::U8* location;
        Types::U32 available;
        Types::U32 budget;
        const Types::U32* signals;
        Types::U32 signalMask;
        // Stores have to be the interpreter's for now.
        bool withoutStores;
    };

    struct Run
    {
        // Instructions that completed, and the last one of them.
        Types::U32 done;
        Types::U32 lastPc;
        // The next one is the interpreter's, and it may also be so for those after it, up to a branch: the code is new.
        bool interpret;
        bool cold;
    };

    // Runs translated code from state.r[15] on, if there is any for it. "frame.context" needs no preparation.
    Run Execute(Cache& cache, Frame& frame, CpuState::Core& core, const Request& request);
}
