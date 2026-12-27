#pragma once

#include "Types.hpp"

#include <cstring>

// Writes x86-64 instructions, for the translators of guest code. It knows nothing about the guest.
namespace X64
{
    enum Host : Types::U32
    {
        RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12,
        R13 = 13, R14 = 14, R15 = 15
    };

    // x86 condition codes, as in Jcc, SETcc and CMOVcc.
    enum Condition : Types::U32
    {
        CC_O = 0, CC_NO = 1, CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_S = 8, CC_NS = 9, CC_L = 12, CC_GE = 13,
        CC_LE = 14, CC_G = 15, CC_ALWAYS = 16, CC_NEVER = 17
    };

    class Assembler
    {
    public:
        explicit Assembler(Types::U8* start) : cursor(start) {}

        Types::U8* cursor;

        void Byte(Types::U32 value) { *cursor++ = static_cast<Types::U8>(value); }

        void Word(Types::U32 value)
        {
            std::memcpy(cursor, &value, 4);
            cursor += 4;
        }

        void Quad(Types::U64 value)
        {
            std::memcpy(cursor, &value, 8);
            cursor += 8;
        }

        // An instruction with a register and a memory operand [base + displacement]. "opcode" holds up to three bytes, first
        // byte lowest; "prefix" is 0 or a mandatory 0x66/0xF2/0xF3; "byteRegister" forces a REX for spl..dil.
        void Memory(Types::U32 prefix, bool wide, Types::U32 opcode, Types::U32 opcodeBytes, Types::U32 reg, Types::U32 base, Types::I32 displacement,
                    bool byteRegister = false)
        {
            if (prefix != 0) Byte(prefix);

            const Types::U32 rex = (wide ? 8u : 0u) | (((reg >> 3) & 1u) << 2) | ((base >> 3) & 1u);

            if (rex != 0 || (byteRegister && reg >= 4)) Byte(0x40u | rex);

            for (Types::U32 index = 0; index < opcodeBytes; ++index) Byte((opcode >> (8 * index)) & 0xFFu);

            const bool small = displacement >= -128 && displacement <= 127;
            const Types::U32 mode = displacement == 0 && (base & 7u) != 5u ? 0u : small ? 1u : 2u;

            Byte((mode << 6) | ((reg & 7u) << 3) | (base & 7u));
            if ((base & 7u) == 4u) Byte(0x24);

            if (mode == 1) Byte(static_cast<Types::U32>(displacement));
            if (mode == 2) Word(static_cast<Types::U32>(displacement));
        }

        // The same with [base + (index << scale) + displacement]. The index cannot be rsp.
        void Indexed(Types::U32 prefix, bool wide, Types::U32 opcode, Types::U32 opcodeBytes, Types::U32 reg, Types::U32 base, Types::U32 index,
                     Types::U32 scale, Types::I32 displacement, bool byteRegister = false)
        {
            if (prefix != 0) Byte(prefix);

            const Types::U32 rex = (wide ? 8u : 0u) | (((reg >> 3) & 1u) << 2) | (((index >> 3) & 1u) << 1) | ((base >> 3) & 1u);

            if (rex != 0 || (byteRegister && reg >= 4)) Byte(0x40u | rex);

            for (Types::U32 byte = 0; byte < opcodeBytes; ++byte) Byte((opcode >> (8 * byte)) & 0xFFu);

            const bool small = displacement >= -128 && displacement <= 127;
            const Types::U32 mode = displacement == 0 && (base & 7u) != 5u ? 0u : small ? 1u : 2u;

            Byte((mode << 6) | ((reg & 7u) << 3) | 4u);
            Byte((scale << 6) | ((index & 7u) << 3) | (base & 7u));

            if (mode == 1) Byte(static_cast<Types::U32>(displacement));
            if (mode == 2) Word(static_cast<Types::U32>(displacement));
        }

        // The same with an address near the code.
        void Relative(bool wide, Types::U32 opcode, Types::U32 opcodeBytes, Types::U32 reg, const void* target)
        {
            const Types::U32 rex = (wide ? 8u : 0u) | (((reg >> 3) & 1u) << 2);

            if (rex != 0) Byte(0x40u | rex);

            for (Types::U32 index = 0; index < opcodeBytes; ++index) Byte((opcode >> (8 * index)) & 0xFFu);

            Byte(((reg & 7u) << 3) | 5u);
            Word(static_cast<Types::U32>(static_cast<const Types::U8*>(target) - (cursor + 4)));
        }

        void Registers(bool wide, Types::U32 opcode, Types::U32 opcodeBytes, Types::U32 reg, Types::U32 rm, Types::U32 prefix = 0, bool byteRegister = false)
        {
            if (prefix != 0) Byte(prefix);

            const Types::U32 rex = (wide ? 8u : 0u) | (((reg >> 3) & 1u) << 2) | ((rm >> 3) & 1u);

            if (rex != 0 || (byteRegister && rm >= 4)) Byte(0x40u | rex);

            for (Types::U32 index = 0; index < opcodeBytes; ++index) Byte((opcode >> (8 * index)) & 0xFFu);

            Byte(0xC0u | ((reg & 7u) << 3) | (rm & 7u));
        }

        void MoveRegister(bool wide, Types::U32 target, Types::U32 source) { Registers(wide, 0x89, 1, source, target); }

        // Leaves the host flags alone.
        void MoveImmediate(Types::U32 target, Types::U64 value)
        {
            if (value <= 0xFFFFFFFFull)
            {
                if (target >= 8) Byte(0x41);
                Byte(0xB8u | (target & 7u));
                Word(static_cast<Types::U32>(value));
                return;
            }

            if (static_cast<Types::I64>(value) == static_cast<Types::I32>(value))
            {
                Registers(true, 0xC7, 1, 0, target);
                Word(static_cast<Types::U32>(value));
                return;
            }

            Byte(0x48u | (target >= 8 ? 1u : 0u));
            Byte(0xB8u | (target & 7u));
            Quad(value);
        }

        // group: 0 add, 1 or, 2 adc, 3 sbb, 4 and, 5 sub, 6 xor, 7 cmp. "scratch" is used when the value needs 64 bits.
        void ArithmeticImmediate(bool wide, Types::U32 group, Types::U32 target, Types::U64 value, Types::U32 scratch)
        {
            const Types::I64 signedValue = wide ? static_cast<Types::I64>(value) : static_cast<Types::I32>(static_cast<Types::U32>(value));

            if (signedValue >= -128 && signedValue <= 127)
            {
                Registers(wide, 0x83, 1, group, target);
                Byte(static_cast<Types::U32>(signedValue));
                return;
            }

            if (signedValue == static_cast<Types::I32>(signedValue))
            {
                Registers(wide, 0x81, 1, group, target);
                Word(static_cast<Types::U32>(signedValue));
                return;
            }

            MoveImmediate(scratch, value);
            Registers(wide, (group << 3) | 1u, 1, scratch, target);
        }

        void Arithmetic(bool wide, Types::U32 group, Types::U32 target, Types::U32 source) { Registers(wide, (group << 3) | 1u, 1, source, target); }

        // extension: 1 ror, 4 shl, 5 shr, 7 sar.
        void ShiftImmediate(bool wide, Types::U32 extension, Types::U32 target, Types::U32 amount)
        {
            if (amount == 0) return;

            Registers(wide, 0xC1, 1, extension, target);
            Byte(amount);
        }

        void ShiftByCl(bool wide, Types::U32 extension, Types::U32 target) { Registers(wide, 0xD3, 1, extension, target); }

        // ---- jumps, patched when the target is known
        Types::U8* Jump(Types::U32 condition)
        {
            if (condition == CC_ALWAYS)
            {
                Byte(0xE9);
            }
            else
            {
                Byte(0x0F);
                Byte(0x80u | condition);
            }

            Word(0);

            return cursor;
        }

        static void Patch(Types::U8* after, const Types::U8* target)
        {
            const Types::I32 distance = static_cast<Types::I32>(target - after);

            std::memcpy(after - 4, &distance, 4);
        }
    };
}
