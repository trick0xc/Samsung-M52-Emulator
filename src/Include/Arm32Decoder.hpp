#pragma once

#include "Types.hpp"

// What the A32/T32 translator needs to know about an instruction, the same for both encodings. It names only instructions whose
// whole effect is on registers and ordinary memory; every other one, and every form the architecture leaves unpredictable, is
// Refused and stays with the interpreter (Arm32::Step), which is the reference for what each of them does.
namespace Arm32Decoder
{
    static constexpr Types::U32 ALWAYS = 14;
    static constexpr Types::U32 PC = 15;
    static constexpr Types::U32 LR = 14;
    static constexpr Types::U32 SP = 13;

    enum class Kind : Types::U8
    {
        Refused,
        Nop,
        If,              // IT: "immediate" holds the first condition and the mask
        Barrier,
        ClearExclusive,
        Data,            // rd = rn <math> operand
        MoveTop,         // the upper half of rd = immediate
        Address,         // rd = aligned pc + immediate
        Multiply,        // rd = rn * rm, plus ra or minus from ra
        MultiplyLong,    // ra:rd = rn * rm, plus ra:rd
        MultiplyAddTwo,  // ra:rd = rn * rm + ra + rd, unsigned
        MultiplyHalves,  // rd = a half ("halves") of rn, or all of it with "wholeLeft", * a half of rm, plus ra
        MultiplyTop,     // rd = the upper half of rn * rm, with ra on top of that or minus it; "round"
        Divide,
        Saturate,        // rd = rm shifted, within "count" bits
        SaturatingAdd,   // rd = rm + rn, or minus rn with "negate"
        AddBytes,        // rd = rn + rm, or minus rm with "negate", byte by byte and unsigned, with the GE flags
        SelectBytes,     // rd = bytes of rn where GE is set, of rm where it is clear
        CountZeros,
        ReverseBits,
        ReverseBytes,
        ReverseHalves,
        ReverseSigned,
        Extend,          // rd = [rn +] the low "bytes" of rm rotated by "amount"
        ExtractField,    // "amount" is the lowest bit, "count" the width
        InsertField,     // rm == PC clears the field
        ReadThread,
        Load,
        Store,
        LoadPair,        // rd and ra
        StorePair,
        LoadMultiple,
        StoreMultiple,
        Branch,          // to "displacement" bytes from the instruction
        BranchRegister,  // to rm
        CompareBranch,   // when rn is zero, or is not zero with "negate"
        TableBranch,
        VectorLoad,      // "count" registers of "bytes" from "first" on
        VectorStore,
        LaneLoad,        // one element of "bytes": to a lane ("lane") of register "first", or to all of them with "everyLane"
        LaneStore,
        Scalar,          // floating point on one value: "scalar" on vd, vn and vm, doubles with "wide"
        VectorToCore,    // rd [and ra] = the word(s) of the vector registers from word "first" on
        CoreToVector,
        CoreToEveryLane, // "count" doubleword registers from "first" on = copies of the low "bytes" of rd
        ReadStatus,      // rd = FPSCR; rd == PC: its flags become the core's
        WriteStatus,
        Vector,          // Advanced SIMD data processing; "immediate" is the instruction in its A32 form
        Helper,          // done by the interpreter's own code: core registers may change
        VectorHelper     // the same, only vector registers and FPSCR change
    };

    // The opcode field of the A32 data-processing instructions, and ORN.
    enum class Math : Types::U8
    {
        And, Eor, Sub, Rsb, Add, Adc, Sbc, Rsc, Tst, Teq, Cmp, Cmn, Orr, Mov, Bic, Mvn, Orn
    };

    enum class Shift : Types::U8
    {
        None, Left, Right, Arithmetic, Rotate, RotateCarry
    };

    enum class Carry : Types::U8
    {
        Keep, Clear, Set
    };

    // Floating-point operations. Accumulate forms are of vd.
    enum class Scalar : Types::U8
    {
        Add, Subtract, Multiply, NegatedMultiply, Divide,
        Accumulate, AccumulateNegated, NegatedAccumulate, NegatedAccumulateNegated,
        Constant,        // vd = "immediate", a single; a double has the same value
        Copy, Absolute, Negate, Root,
        Compare, CompareZero,
        FromSigned, FromUnsigned, ToSigned, ToUnsigned,
        ChangeSize       // to the other size, from the one "wide" tells
    };

    struct Operation
    {
        Kind kind;
        Types::U8 condition;
        Types::U8 length;
        // Condition and mask bits of the IT block in front of the instruction, 0 outside one.
        Types::U8 block;

        Types::U8 rd;
        Types::U8 rn;
        Types::U8 rm;
        Types::U8 ra;

        Math math;
        Shift shift;
        // Bits of the shift, or the register that holds them.
        Types::U8 amount;
        bool shiftByRegister;

        bool flags;
        bool hasImmediate;
        // What an immediate operand does to C when a logical operation sets the flags.
        Carry carry;

        bool isSigned;
        bool negate;
        bool accumulate;

        // Memory: the address is rn plus the offset (minus, with "down"), which is applied to rn after the access ("post") or
        // also stored there ("writeBack").
        bool down;
        bool post;
        bool writeBack;
        bool release;
        Types::U8 bytes;
        Types::U8 count;
        Types::U8 first;
        Types::U8 lane;
        bool everyLane;

        // Multiplications: bit 0 for the upper half of rn, bit 1 for that of rm.
        Types::U8 halves;
        bool wholeLeft;
        bool round;

        Scalar scalar;
        bool wide;
        Types::U8 vd;
        Types::U8 vn;
        Types::U8 vm;

        // Branches: "link" sets lr, "exchange" lets bit 0 of the target choose the instruction set, "toggle" always changes it.
        bool link;
        bool exchange;
        bool toggle;

        Types::U16 list;
        Types::U32 immediate;
        Types::I32 displacement;
        Types::U32 raw;
    };

    // "raw" of a 32-bit Thumb instruction has its first halfword on top. "conditional": it is inside an IT block.
    Operation DecodeArm(Types::U32 raw);
    Operation DecodeThumb(Types::U32 raw, bool conditional);
    Operation DecodeThumbWide(Types::U32 raw, bool conditional);

    inline bool IsWideThumb(Types::U32 firstHalfword) { return (firstHalfword & 0xF800u) >= 0xE800u; }

    // Whether the instruction, when its condition holds, goes somewhere else than to the next one.
    bool WritesPc(const Operation& operation);
    bool WritesFlags(const Operation& operation);
    // The core registers it writes, one bit each, without the pc.
    Types::U32 WrittenRegisters(const Operation& operation);
}
