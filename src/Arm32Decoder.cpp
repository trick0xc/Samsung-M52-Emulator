#include "Arm32Decoder.hpp"

#include <bit>

using namespace Arm32Decoder;

static Operation Start(Types::U32 raw, Types::U32 length)
{
    Operation op = {};

    op.kind = Kind::Refused;
    op.condition = ALWAYS;
    op.length = static_cast<Types::U8>(length);
    op.raw = raw;

    return op;
}

static bool AnyPc(Types::U32 a, Types::U32 b, Types::U32 c = 0, Types::U32 d = 0)
{
    return a == PC || b == PC || c == PC || d == PC;
}

// The shift of a register by an immediate: 0 stands for 32 in the right shifts and for RRX in the rotation.
static void SetShift(Operation& op, Types::U32 type, Types::U32 amount)
{
    switch (type & 3u)
    {
        case 0: op.shift = amount == 0 ? Shift::None : Shift::Left; break;
        case 1: op.shift = Shift::Right; amount = amount == 0 ? 32u : amount; break;
        case 2: op.shift = Shift::Arithmetic; amount = amount == 0 ? 32u : amount; break;
        default: op.shift = amount == 0 ? Shift::RotateCarry : Shift::Rotate; break;
    }

    op.amount = static_cast<Types::U8>(amount);
}

static void SetShiftByRegister(Operation& op, Types::U32 type, Types::U32 rs)
{
    static constexpr Shift SHIFTS[4] = {Shift::Left, Shift::Right, Shift::Arithmetic, Shift::Rotate};

    op.shift = SHIFTS[type & 3u];
    op.amount = static_cast<Types::U8>(rs);
    op.shiftByRegister = true;
}

static void SetRegisters(Operation& op, Types::U32 rd, Types::U32 rn, Types::U32 rm, Types::U32 ra = 0)
{
    op.rd = static_cast<Types::U8>(rd);
    op.rn = static_cast<Types::U8>(rn);
    op.rm = static_cast<Types::U8>(rm);
    op.ra = static_cast<Types::U8>(ra);
}

static void SetData(Operation& op, Math math, Types::U32 rd, Types::U32 rn, bool flags)
{
    op.kind = Kind::Data;
    op.math = math;
    op.rd = static_cast<Types::U8>(rd);
    op.rn = static_cast<Types::U8>(rn);
    op.flags = flags;
}

static void SetImmediate(Operation& op, Types::U32 value, Carry carry = Carry::Keep)
{
    op.hasImmediate = true;
    op.immediate = value;
    op.carry = carry;
}

static void SetAccess(Operation& op, bool load, Types::U32 rt, Types::U32 rn, Types::U32 bytes, bool isSigned)
{
    op.kind = load ? Kind::Load : Kind::Store;
    op.rd = static_cast<Types::U8>(rt);
    op.rn = static_cast<Types::U8>(rn);
    op.bytes = static_cast<Types::U8>(bytes);
    op.isSigned = isSigned;
}

static bool IsCompare(Math math)
{
    return math >= Math::Tst && math <= Math::Cmn;
}

bool Arm32Decoder::WritesPc(const Operation& op)
{
    switch (op.kind)
    {
        case Kind::Branch:
        case Kind::BranchRegister:
        case Kind::CompareBranch:
        case Kind::TableBranch: return true;
        case Kind::Data: return op.rd == PC && !IsCompare(op.math);
        case Kind::Load: return op.rd == PC;
        case Kind::LoadMultiple: return (op.list & 0x8000u) != 0;
        default: return false;
    }
}

bool Arm32Decoder::WritesFlags(const Operation& op)
{
    return op.kind == Kind::ReadStatus ? op.rd == PC : op.flags;
}

Types::U32 Arm32Decoder::WrittenRegisters(const Operation& op)
{
    const Types::U32 rd = 1u << op.rd;
    const Types::U32 ra = 1u << op.ra;
    const Types::U32 base = op.writeBack ? 1u << op.rn : 0u;
    Types::U32 written = 0;

    switch (op.kind)
    {
        case Kind::Data: written = IsCompare(op.math) ? 0u : rd; break;
        case Kind::MoveTop:
        case Kind::Address:
        case Kind::Multiply:
        case Kind::MultiplyHalves:
        case Kind::MultiplyTop:
        case Kind::Divide:
        case Kind::Saturate:
        case Kind::SaturatingAdd:
        case Kind::AddBytes:
        case Kind::SelectBytes:
        case Kind::CountZeros:
        case Kind::ReverseBits:
        case Kind::ReverseBytes:
        case Kind::ReverseHalves:
        case Kind::ReverseSigned:
        case Kind::Extend:
        case Kind::ExtractField:
        case Kind::InsertField:
        case Kind::ReadThread:
        case Kind::ReadStatus: written = rd; break;
        case Kind::MultiplyLong:
        case Kind::MultiplyAddTwo: written = rd | ra; break;
        case Kind::Load: written = rd | base; break;
        case Kind::LoadPair: written = rd | ra | base; break;
        case Kind::LoadMultiple: written = op.list | base; break;
        case Kind::Store:
        case Kind::StorePair:
        case Kind::StoreMultiple:
        case Kind::VectorLoad:
        case Kind::VectorStore:
        case Kind::LaneLoad:
        case Kind::LaneStore: written = base; break;
        case Kind::Branch:
        case Kind::BranchRegister: written = op.link ? 1u << LR : 0u; break;
        case Kind::VectorToCore: written = op.count == 2 ? rd | ra : rd; break;
        case Kind::Helper: written = 0x7FFFu; break;
        default: break;
    }

    return written & 0x7FFFu;
}

// The multiplications of 16-bit halves. "form": 0 SMLAxy, 1 SMLAWy and SMULWy, 3 SMULxy, as A32 numbers them.
static void SetHalves(Operation& op, Types::U32 form, bool accumulate, bool topLeft, bool topRight)
{
    op.kind = Kind::MultiplyHalves;
    op.accumulate = accumulate;
    op.wholeLeft = form == 1u;
    op.halves = static_cast<Types::U8>((topLeft && form != 1u ? 1u : 0u) | (topRight ? 2u : 0u));
}

// VFP data processing with a condition. What is left out stays with the helper.
static void DecodeScalar(Operation& op, Types::U32 bits)
{
    const bool wide = (bits & 0x100u) != 0;
    const Types::U32 rn = (bits >> 16) & 15u;
    const Types::U32 low = bits & 15u;
    const Types::U32 rd = (bits >> 12) & 15u;
    const Types::U32 d = (bits >> 22) & 1u;
    const Types::U32 m = (bits >> 5) & 1u;
    const Types::U32 singleD = rd * 2u + d;
    const Types::U32 singleM = low * 2u + m;
    const Types::U32 doubleD = rd | (d << 4);
    const Types::U32 doubleM = low | (m << 4);
    const bool top = (bits & 0x80u) != 0;

    op.kind = Kind::VectorHelper;
    op.wide = wide;
    op.vd = static_cast<Types::U8>(wide ? doubleD : singleD);
    op.vm = static_cast<Types::U8>(wide ? doubleM : singleM);
    op.vn = static_cast<Types::U8>(wide ? rn | ((bits >> 3) & 16u) : rn * 2u + ((bits >> 7) & 1u));

    switch (bits & 0x0FB00040u)
    {
        case 0x0E300000u: op.scalar = Scalar::Add; break;
        case 0x0E300040u: op.scalar = Scalar::Subtract; break;
        case 0x0E200000u: op.scalar = Scalar::Multiply; break;
        case 0x0E200040u: op.scalar = Scalar::NegatedMultiply; break;
        case 0x0E800000u: op.scalar = Scalar::Divide; break;
        case 0x0E000000u: op.scalar = Scalar::Accumulate; break;
        case 0x0E000040u: op.scalar = Scalar::AccumulateNegated; break;
        case 0x0E100000u: op.scalar = Scalar::NegatedAccumulate; break;
        case 0x0E100040u: op.scalar = Scalar::NegatedAccumulateNegated; break;

        case 0x0EB00000u:
        {
            const Types::U32 value = (rn << 4) | low;

            if ((bits & 0xA0u) != 0) return;

            op.scalar = Scalar::Constant;
            op.immediate = ((value & 0x80u) << 24) | ((value & 0x40u) != 0 ? 0x3E000000u : 0x40000000u) | ((value & 0x3Fu) << 19);
            break;
        }

        case 0x0EB00040u:
            switch (rn)
            {
                case 0: op.scalar = top ? Scalar::Absolute : Scalar::Copy; break;
                case 1: op.scalar = top ? Scalar::Root : Scalar::Negate; break;
                case 4: op.scalar = Scalar::Compare; break;
                case 5: op.scalar = Scalar::CompareZero; break;
                case 7:
                    if (!top) return;
                    op.scalar = Scalar::ChangeSize;
                    op.vd = static_cast<Types::U8>(wide ? singleD : doubleD);
                    break;
                case 8:
                    op.scalar = top ? Scalar::FromSigned : Scalar::FromUnsigned;
                    op.vm = static_cast<Types::U8>(singleM);
                    break;
                case 12:
                case 13:
                    if (!top) return;
                    op.scalar = rn == 13u ? Scalar::ToSigned : Scalar::ToUnsigned;
                    op.vd = static_cast<Types::U8>(singleD);
                    break;
                default: return;
            }
            break;

        default: return;
    }

    op.kind = Kind::Scalar;
}

// The floating-point and Advanced SIMD instructions, in their A32 form but for the condition: 14 in the top bits, or 15 for those
// that have none. "raw" is what the interpreter gets when it has to do them.
static void DecodeVector(Operation& op, Types::U32 bits)
{
    const bool conditional = (bits >> 28) != 15u;
    const Types::U32 rn = (bits >> 16) & 15u;
    const Types::U32 rt = (bits >> 12) & 15u;
    const bool load = (bits & (1u << 20)) != 0;

    if (!conditional)
    {
        // Advanced SIMD data processing: nothing but vector registers and the cumulative flags of the FPSCR.
        if ((bits & 0xFE000000u) == 0xF2000000u)
        {
            op.kind = Kind::Vector;
            op.immediate = bits;
            return;
        }

        // VLD1 and VST1 of one to four whole registers: the element size makes no difference to where a byte goes.
        if ((bits & 0xFF900000u) == 0xF4000000u)
        {
            const Types::U32 type = (bits >> 8) & 15u;
            const Types::U32 registers = type == 7u ? 1u : type == 10u ? 2u : type == 6u ? 3u : type == 2u ? 4u : 0u;
            const Types::U32 first = rt | ((bits >> 18) & 16u);
            const Types::U32 rm = bits & 15u;

            if (registers == 0 || rn == PC || first + registers > 32u) return;

            op.kind = (bits & (1u << 21)) != 0 ? Kind::VectorLoad : Kind::VectorStore;
            op.rn = static_cast<Types::U8>(rn);
            op.rm = static_cast<Types::U8>(rm);
            op.first = static_cast<Types::U8>(first);
            op.count = static_cast<Types::U8>(registers);
            op.bytes = 8;
            op.post = true;
            op.writeBack = rm != PC;
            op.hasImmediate = rm == SP || rm == PC;
            op.immediate = rm == SP ? registers * 8u : 0u;
            return;
        }

        // VLD1 and VST1 of one element, and VLD1 of one element to all the lanes.
        if ((bits & 0xFF900300u) == 0xF4800000u)
        {
            const Types::U32 size = (bits >> 10) & 3u;
            const Types::U32 first = rt | ((bits >> 18) & 16u);
            const Types::U32 rm = bits & 15u;
            const bool toMemory = (bits & (1u << 21)) == 0;
            const Types::U32 element = size == 3u ? (bits >> 6) & 3u : size;

            if (rn == PC || element == 3u || (size == 3u && toMemory)) return;

            op.kind = toMemory ? Kind::LaneStore : Kind::LaneLoad;
            op.rn = static_cast<Types::U8>(rn);
            op.rm = static_cast<Types::U8>(rm);
            op.first = static_cast<Types::U8>(first);
            op.everyLane = size == 3u;
            op.lane = static_cast<Types::U8>(((bits >> 5) & 7u) >> element);
            // To one register or, with bit 5, to two.
            op.count = op.everyLane && (bits & 32u) != 0 ? 2 : 1;
            if (op.count == 2 && first == 31u) op.kind = Kind::Refused;
            op.bytes = static_cast<Types::U8>(1u << element);
            op.post = true;
            op.writeBack = rm != PC;
            op.hasImmediate = rm == SP || rm == PC;
            op.immediate = rm == SP ? op.bytes : 0u;
            return;
        }

        // VMAXNM, VMINNM and the conversions and roundings with an explicit mode. VSEL, which reads the core's flags, is not here.
        if ((bits & 0xFF800E10u) == 0xFE800A00u) op.kind = Kind::VectorHelper;

        return;
    }

    // Data processing.
    if ((bits & 0x0F000E10u) == 0x0E000A00u)
    {
        DecodeScalar(op, bits);
        return;
    }

    // VMRS and VMSR of the FPSCR.
    if ((bits & 0x0FEF0FFFu) == 0x0EE10A10u)
    {
        if (!load && rt == PC) return;

        op.kind = load ? Kind::ReadStatus : Kind::WriteStatus;
        op.rd = static_cast<Types::U8>(rt);
        return;
    }

    // One word between a core register and a single register.
    if ((bits & 0x0FE00F7Fu) == 0x0E000A10u)
    {
        if (rt == PC) return;

        op.kind = load ? Kind::VectorToCore : Kind::CoreToVector;
        op.rd = static_cast<Types::U8>(rt);
        op.first = static_cast<Types::U8>(rn * 2u + ((bits >> 7) & 1u));
        op.count = 1;
        return;
    }

    // The same with a lane of a doubleword register, and VDUP.
    if ((bits & 0x0F000F1Fu) == 0x0E000B10u)
    {
        if (rt == PC) return;

        const bool word = (bits & 0x00C00060u) == 0;

        if (!word)
        {
            // Lanes of 8 and 16 bits (opc1:opc2 1xxx and 0xx1) and the copies to every lane; what is left has no meaning.
            const bool duplicate = (bits & 0x00900040u) == 0x00800000u;
            const bool lane = (bits & (1u << 22)) != 0 || (bits & 32u) != 0;

            if (!load && (bits & (1u << 23)) != 0)
            {
                const Types::U32 reg = rn | ((bits >> 3) & 16u);
                const bool quad = (bits & (1u << 21)) != 0;

                // Both size bits set, or a pair that starts at an odd register: no such thing.
                if (!duplicate || (quad && (reg & 1u) != 0) || (bits & 0x00400020u) == 0x00400020u) return;

                op.kind = Kind::CoreToEveryLane;
                op.rd = static_cast<Types::U8>(rt);
                op.first = static_cast<Types::U8>(reg);
                op.count = quad ? 2 : 1;
                op.bytes = (bits & (1u << 22)) != 0 ? 1 : (bits & 32u) != 0 ? 2 : 4;
                return;
            }

            if (lane) op.kind = Kind::Helper;
            return;
        }

        op.kind = load ? Kind::VectorToCore : Kind::CoreToVector;
        op.rd = static_cast<Types::U8>(rt);
        op.first = static_cast<Types::U8>((rn | ((bits >> 3) & 16u)) * 2u + ((bits >> 21) & 1u));
        op.count = 1;
        return;
    }

    // Two words, of two neighbouring singles or of one doubleword.
    if ((bits & 0x0FE00ED0u) == 0x0C400A10u)
    {
        const bool wide = (bits & 0x100u) != 0;
        const Types::U32 first = wide ? ((bits & 15u) | ((bits >> 1) & 16u)) * 2u : (bits & 15u) * 2u + ((bits >> 5) & 1u);

        if (AnyPc(rt, rn) || (!wide && first == 31u) || (load && rt == rn)) return;

        op.kind = load ? Kind::VectorToCore : Kind::CoreToVector;
        op.rd = static_cast<Types::U8>(rt);
        op.ra = static_cast<Types::U8>(rn);
        op.first = static_cast<Types::U8>(first);
        op.count = 2;
        return;
    }

    if ((bits & 0x0E000E00u) != 0x0C000A00u) return;

    // VLDR, VSTR, VLDM, VSTM, VPUSH and VPOP.
    const bool wide = (bits & 0x100u) != 0;
    const bool before = (bits & (1u << 24)) != 0;
    const bool up = (bits & (1u << 23)) != 0;
    const bool writeBack = (bits & (1u << 21)) != 0;
    const Types::U32 first = wide ? rt | ((bits >> 18) & 16u) : rt * 2u + ((bits >> 22) & 1u);
    const Types::U32 bytes = (bits & 255u) * 4u;
    const Types::U32 size = wide ? 8u : 4u;
    const bool single = before && !writeBack;
    const Types::U32 count = single ? 1u : bytes / size;

    if (!single && before == up) return;
    if (count == 0 || first + count > 32u || (!single && wide && (bytes & 7u) != 0) || (rn == PC && (!single))) return;

    op.kind = load ? Kind::VectorLoad : Kind::VectorStore;
    op.rn = static_cast<Types::U8>(rn);
    op.first = static_cast<Types::U8>(first);
    op.count = static_cast<Types::U8>(count);
    op.bytes = static_cast<Types::U8>(size);
    op.hasImmediate = true;
    op.immediate = bytes;
    op.down = !up;
    op.post = !single && up;
    op.writeBack = writeBack;
}

Operation Arm32Decoder::DecodeThumb(Types::U32 raw, bool conditional)
{
    Operation op = Start(raw, 2);
    const bool flags = !conditional;
    const Types::U32 rd = raw & 7u;
    const Types::U32 rn = (raw >> 3) & 7u;
    const Types::U32 rm = (raw >> 6) & 7u;
    const Types::U32 rt = (raw >> 8) & 7u;
    const Types::U32 byte = raw & 255u;

    switch (raw >> 12)
    {
        case 0:
        case 1:
            if ((raw & 0x1800u) != 0x1800u)
            {
                SetData(op, Math::Mov, rd, 0, flags);
                op.rm = static_cast<Types::U8>(rn);
                SetShift(op, (raw >> 11) & 3u, (raw >> 6) & 31u);
                return op;
            }

            SetData(op, (raw & 0x200u) != 0 ? Math::Sub : Math::Add, rd, rn, flags);
            if ((raw & 0x400u) != 0) SetImmediate(op, rm);
            else op.rm = static_cast<Types::U8>(rm);
            return op;

        case 2:
        case 3:
        {
            static constexpr Math IMMEDIATE[4] = {Math::Mov, Math::Cmp, Math::Add, Math::Sub};
            const Types::U32 which = (raw >> 11) & 3u;

            SetData(op, IMMEDIATE[which], which == 1 ? 0u : rt, rt, flags || which == 1);
            SetImmediate(op, byte);
            return op;
        }

        case 4:
        {
            if ((raw & 0x800u) != 0)
            {
                SetAccess(op, true, rt, PC, 4, false);
                SetImmediate(op, byte * 4u);
                return op;
            }

            if ((raw & 0x400u) != 0)
            {
                const Types::U32 target = rd | ((raw >> 4) & 8u);
                const Types::U32 source = (raw >> 3) & 15u;

                switch ((raw >> 8) & 3u)
                {
                    case 0:
                        if (target == PC) return op;
                        SetData(op, Math::Add, target, target, false);
                        break;
                    case 1:
                        if (AnyPc(target, source)) return op;
                        SetData(op, Math::Cmp, 0, target, true);
                        break;
                    case 2:
                        if (target == PC)
                        {
                            if (source == PC) return op;
                            op.kind = Kind::BranchRegister;
                            break;
                        }
                        SetData(op, Math::Mov, target, 0, false);
                        break;
                    default:
                        if ((raw & 7u) != 0 || ((raw & 0x80u) != 0 && source == PC)) return op;
                        op.kind = Kind::BranchRegister;
                        op.link = (raw & 0x80u) != 0;
                        op.exchange = true;
                        break;
                }

                op.rm = static_cast<Types::U8>(source);
                return op;
            }

            const Types::U32 which = (raw >> 6) & 15u;

            switch (which)
            {
                case 2:
                case 3:
                case 4:
                case 7:
                    SetData(op, Math::Mov, rd, 0, flags);
                    op.rm = static_cast<Types::U8>(rd);
                    SetShiftByRegister(op, which == 7 ? 3u : which - 2u, rn);
                    return op;
                case 9:
                    SetData(op, Math::Rsb, rd, rn, flags);
                    SetImmediate(op, 0);
                    return op;
                case 13:
                    op.kind = Kind::Multiply;
                    SetRegisters(op, rd, rn, rd);
                    op.flags = flags;
                    return op;
                default:
                    break;
            }

            const Math math = static_cast<Math>(which);

            SetData(op, math, IsCompare(math) ? 0u : rd, math == Math::Mvn ? 0u : rd, flags || IsCompare(math));
            op.rm = static_cast<Types::U8>(rn);
            return op;
        }

        case 5:
        {
            static constexpr Types::U8 BYTES[8] = {4, 2, 1, 1, 4, 2, 1, 2};
            const Types::U32 which = (raw >> 9) & 7u;

            SetAccess(op, which >= 3u, rd, rn, BYTES[which], which == 3u || which == 7u);
            op.rm = static_cast<Types::U8>(rm);
            return op;
        }

        case 6:
        case 7:
        case 8:
        {
            const Types::U32 bytes = (raw >> 12) == 8u ? 2u : (raw >> 12) == 7u ? 1u : 4u;

            SetAccess(op, (raw & 0x800u) != 0, rd, rn, bytes, false);
            SetImmediate(op, ((raw >> 6) & 31u) * bytes);
            return op;
        }

        case 9:
            SetAccess(op, (raw & 0x800u) != 0, rt, SP, 4, false);
            SetImmediate(op, byte * 4u);
            return op;

        case 10:
            if ((raw & 0x800u) != 0) SetData(op, Math::Add, rt, SP, false);
            else op.kind = Kind::Address;
            op.rd = static_cast<Types::U8>(rt);
            SetImmediate(op, byte * 4u);
            return op;

        case 11:
            break;

        case 12:
            if (byte == 0) return op;
            op.kind = (raw & 0x800u) != 0 ? Kind::LoadMultiple : Kind::StoreMultiple;
            op.rn = static_cast<Types::U8>(rt);
            op.list = static_cast<Types::U16>(byte);
            op.writeBack = op.kind == Kind::StoreMultiple || (byte & (1u << rt)) == 0;
            op.post = true;
            return op;

        case 13:
            if (((raw >> 8) & 15u) >= 14u || conditional) return op;
            op.kind = Kind::Branch;
            op.condition = static_cast<Types::U8>((raw >> 8) & 15u);
            op.displacement = static_cast<Types::I8>(byte) * 2 + 4;
            return op;

        case 14:
            op.kind = Kind::Branch;
            op.displacement = (static_cast<Types::I32>(raw << 21) >> 20) + 4;
            return op;

        default:
            return op;
    }

    if ((raw & 0xFF00u) == 0xB000u)
    {
        SetData(op, (raw & 0x80u) != 0 ? Math::Sub : Math::Add, SP, SP, false);
        SetImmediate(op, (raw & 127u) * 4u);
        return op;
    }

    if ((raw & 0xF500u) == 0xB100u)
    {
        if (conditional) return op;
        op.kind = Kind::CompareBranch;
        op.rn = static_cast<Types::U8>(rd);
        op.negate = (raw & 0x800u) != 0;
        op.displacement = static_cast<Types::I32>(4u + ((raw >> 2) & 0x3Eu) + ((raw >> 3) & 0x40u));
        return op;
    }

    if ((raw & 0xFF00u) == 0xB200u)
    {
        op.kind = Kind::Extend;
        SetRegisters(op, rd, PC, rn);
        op.bytes = (raw & 0x40u) != 0 ? 1 : 2;
        op.isSigned = (raw & 0x80u) == 0;
        return op;
    }

    if ((raw & 0xF600u) == 0xB400u)
    {
        const bool load = (raw & 0x800u) != 0;

        op.list = static_cast<Types::U16>(byte | ((raw & 0x100u) != 0 ? 1u << (load ? PC : LR) : 0u));
        if (op.list == 0) return op;
        op.kind = load ? Kind::LoadMultiple : Kind::StoreMultiple;
        op.rn = SP;
        op.writeBack = true;
        op.post = load;
        op.down = !load;
        return op;
    }

    if ((raw & 0xFF00u) == 0xBA00u)
    {
        static constexpr Kind REVERSE[4] = {Kind::ReverseBytes, Kind::ReverseHalves, Kind::Refused, Kind::ReverseSigned};

        op.kind = REVERSE[(raw >> 6) & 3u];
        SetRegisters(op, rd, 0, rn);
        return op;
    }

    if ((raw & 0xFF00u) == 0xBF00u)
    {
        if ((byte & 15u) == 0)
        {
            op.kind = Kind::Nop;
            return op;
        }

        if ((byte >> 4) >= 14u || conditional) return op;
        op.kind = Kind::If;
        op.immediate = byte;
        return op;
    }

    return op;
}

static void ExpandThumbImmediate(Operation& op, Types::U32 value)
{
    const Types::U32 byte = value & 255u;

    if ((value >> 10) == 0)
    {
        static constexpr Types::U32 SPREAD[4] = {1u, 0x00010001u, 0x01000100u, 0x01010101u};

        SetImmediate(op, byte * SPREAD[(value >> 8) & 3u]);
        return;
    }

    const Types::U32 result = std::rotr(0x80u | (value & 127u), static_cast<int>((value >> 7) & 31u));

    SetImmediate(op, result, (result >> 31) != 0 ? Carry::Set : Carry::Clear);
}

// The operation of a 32-bit Thumb data-processing instruction, once its operand is known. False when there is none.
static bool SetWideData(Operation& op, Types::U32 which, Types::U32 rd, Types::U32 rn, bool flags)
{
    Math math = Math::And;

    switch (which)
    {
        case 0: math = rd == PC ? Math::Tst : Math::And; break;
        case 1: math = Math::Bic; break;
        case 2: math = rn == PC ? Math::Mov : Math::Orr; break;
        case 3: math = rn == PC ? Math::Mvn : Math::Orn; break;
        case 4: math = rd == PC ? Math::Teq : Math::Eor; break;
        case 8: math = rd == PC ? Math::Cmn : Math::Add; break;
        case 10: math = Math::Adc; break;
        case 11: math = Math::Sbc; break;
        case 13: math = rd == PC ? Math::Cmp : Math::Sub; break;
        case 14: math = Math::Rsb; break;
        default: return false;
    }

    const bool unary = math == Math::Mov || math == Math::Mvn;

    if (rd == PC && (!IsCompare(math) || !flags)) return false;
    if (rn == PC && !unary) return false;

    SetData(op, math, IsCompare(math) ? 0u : rd, unary ? 0u : rn, flags);

    return true;
}

static void DecodeThumbBranch(Operation& op, Types::U32 first, Types::U32 second, bool conditional)
{
    const Types::U32 form = second & 0xD000u;
    const Types::U32 sign = (first >> 10) & 1u;
    const Types::U32 j1 = (second >> 13) & 1u;
    const Types::U32 j2 = (second >> 11) & 1u;

    if (form == 0x8000u)
    {
        const Types::U32 condition = (first >> 6) & 15u;

        if (condition < 14u)
        {
            const Types::U32 bits = (sign << 20) | (j2 << 19) | (j1 << 18) | ((first & 63u) << 12) | ((second & 0x7FFu) << 1);

            if (conditional) return;
            op.kind = Kind::Branch;
            op.condition = static_cast<Types::U8>(condition);
            op.displacement = (static_cast<Types::I32>(bits << 11) >> 11) + 4;
            return;
        }

        if (first == 0xF3AFu && second == 0x8000u) op.kind = Kind::Nop;
        if (first == 0xF3BFu && second == 0x8F2Fu) op.kind = Kind::ClearExclusive;
        // DSB and DMB. An ISB ends translated code: what comes after it may have been written before it.
        if (first == 0xF3BFu && ((second & 0xFFF0u) == 0x8F40u || (second & 0xFFF0u) == 0x8F50u)) op.kind = Kind::Barrier;
        return;
    }

    if (form == 0xC000u && (second & 1u) != 0) return;

    const Types::U32 bits = (sign << 24) | ((j1 ^ sign ^ 1u) << 23) | ((j2 ^ sign ^ 1u) << 22) | ((first & 0x3FFu) << 12) | ((second & 0x7FFu) << 1);

    op.kind = Kind::Branch;
    op.link = form != 0x9000u;
    op.toggle = form == 0xC000u;
    op.displacement = (static_cast<Types::I32>(bits << 7) >> 7) + 4;
}

// Encodings F800-F9FF: one register, 8 to 32 bits.
static void DecodeThumbAccess(Operation& op, Types::U32 first, Types::U32 second)
{
    const Types::U32 kind = (first >> 5) & 3u;
    const bool load = (first & 0x10u) != 0;
    const bool isSigned = (first & 0x100u) != 0;
    const Types::U32 rn = first & 15u;
    const Types::U32 rt = second >> 12;
    const Types::U32 bytes = 1u << kind;

    if (kind == 3u || (isSigned && (!load || bytes == 4u)) || (!load && AnyPc(rn, rt))) return;

    SetAccess(op, load, rt, rn, bytes, isSigned);

    if ((first & 0x80u) != 0 || rn == PC)
    {
        SetImmediate(op, second & 0xFFFu);
        op.down = (first & 0x80u) == 0;
    }
    else if ((second & 0x800u) != 0)
    {
        const bool before = (second & 0x400u) != 0;

        SetImmediate(op, second & 255u);
        op.down = (second & 0x200u) == 0;
        op.post = !before;
        op.writeBack = (second & 0x100u) != 0;

        if ((!before && !op.writeBack) || (op.writeBack && rt == rn) || (op.writeBack && rt == PC && bytes != 4u)) op.kind = Kind::Refused;
    }
    else
    {
        if ((second & 0x7C0u) != 0 || (second & 15u) == PC)
        {
            op.kind = Kind::Refused;
            return;
        }

        op.rm = static_cast<Types::U8>(second & 15u);
        SetShift(op, 0, (second >> 4) & 3u);
    }

    // PLD, PLDW and PLI.
    if (op.kind == Kind::Load && rt == PC && bytes != 4u) op.kind = Kind::Nop;
}

Operation Arm32Decoder::DecodeThumbWide(Types::U32 raw, bool conditional)
{
    Operation op = Start(raw, 4);
    const Types::U32 first = raw >> 16;
    const Types::U32 second = raw & 0xFFFFu;
    const Types::U32 rn = first & 15u;
    const Types::U32 rd = (second >> 8) & 15u;
    const Types::U32 rt = second >> 12;
    const Types::U32 rm = second & 15u;
    const Types::U32 amount = ((second >> 10) & 0x1Cu) | ((second >> 6) & 3u);
    const Types::U32 immediate = ((first & 0x400u) << 1) | ((second >> 4) & 0x700u) | (second & 255u);

    if ((first & 0xF800u) == 0xF000u && (second & 0x8000u) != 0)
    {
        DecodeThumbBranch(op, first, second, conditional);
        return op;
    }

    // Data processing with a modified immediate.
    if ((first & 0xFA00u) == 0xF000u)
    {
        if (SetWideData(op, (first >> 5) & 15u, rd, rn, (first & 0x10u) != 0)) ExpandThumbImmediate(op, immediate);
        return op;
    }

    // Data processing with a plain immediate.
    if ((first & 0xFA00u) == 0xF200u)
    {
        if (rd == PC) return op;

        switch ((first >> 4) & 31u)
        {
            case 0x00:
            case 0x0A:
                if (rn == PC)
                {
                    op.kind = Kind::Address;
                    op.rd = static_cast<Types::U8>(rd);
                    SetImmediate(op, (first & 0x80u) != 0 ? 0u - immediate : immediate);
                    return op;
                }
                SetData(op, (first & 0x80u) != 0 ? Math::Sub : Math::Add, rd, rn, false);
                SetImmediate(op, immediate);
                return op;
            case 0x04:
                SetData(op, Math::Mov, rd, 0, false);
                SetImmediate(op, (rn << 12) | immediate);
                return op;
            case 0x0C:
                op.kind = Kind::MoveTop;
                op.rd = static_cast<Types::U8>(rd);
                op.immediate = (rn << 12) | immediate;
                return op;
            case 0x14:
            case 0x1C:
                if ((first & 0x400u) != 0 || (second & 0x20u) != 0 || rn == PC || amount + (second & 31u) + 1u > 32u) return op;
                op.kind = Kind::ExtractField;
                SetRegisters(op, rd, 0, rn);
                op.isSigned = (first & 0x80u) == 0;
                op.amount = static_cast<Types::U8>(amount);
                op.count = static_cast<Types::U8>((second & 31u) + 1u);
                return op;
            case 0x16:
                if ((first & 0x400u) != 0 || (second & 0x20u) != 0 || (second & 31u) < amount) return op;
                op.kind = Kind::InsertField;
                SetRegisters(op, rd, 0, rn);
                op.amount = static_cast<Types::U8>(amount);
                op.count = static_cast<Types::U8>((second & 31u) - amount + 1u);
                return op;
            default:
                // SSAT, USAT and their halfword forms.
                if ((first & 0xFF50u) != 0xF300u || (second & 0x20u) != 0 || rn == PC) return op;

                op.kind = Kind::Helper;
                if ((first & 0x20u) != 0 && amount == 0) return op;

                op.kind = Kind::Saturate;
                SetRegisters(op, rd, 0, rn);
                SetShift(op, (first & 0x20u) != 0 ? 2u : 0u, amount);
                op.count = static_cast<Types::U8>(second & 31u);
                op.isSigned = (first & 0x80u) == 0;
                return op;
        }
    }

    // Data processing with a shifted register.
    if ((first & 0xFE00u) == 0xEA00u)
    {
        if ((second & 0x8000u) != 0 || rm == PC) return op;

        if (((first >> 5) & 15u) == 6u)
        {
            // PKHBT and PKHTB
            if ((first & 0x10u) == 0 && (second & 0x10u) == 0 && !AnyPc(rd, rn)) op.kind = Kind::Helper;
            return op;
        }

        if (!SetWideData(op, (first >> 5) & 15u, rd, rn, (first & 0x10u) != 0)) return op;

        op.rm = static_cast<Types::U8>(rm);
        SetShift(op, (second >> 4) & 3u, amount);
        return op;
    }

    if ((first & 0xFE40u) == 0xE800u)
    {
        const bool down = (first & 0x100u) != 0;
        const bool load = (first & 0x10u) != 0;
        const bool writeBack = (first & 0x20u) != 0;

        if (down == ((first & 0x80u) != 0) || rn == PC || second == 0 || (!load && (second & 0x8000u) != 0)) return op;
        if (writeBack && (second & (1u << rn)) != 0) return op;

        op.kind = load ? Kind::LoadMultiple : Kind::StoreMultiple;
        op.rn = static_cast<Types::U8>(rn);
        op.list = static_cast<Types::U16>(second);
        op.writeBack = writeBack;
        op.down = down;
        op.post = !down;
        return op;
    }

    if ((first & 0xFFF0u) == 0xE8D0u && (second & 0xFFE0u) == 0xF000u)
    {
        if (rm == PC) return op;
        op.kind = Kind::TableBranch;
        op.rn = static_cast<Types::U8>(rn);
        op.rm = static_cast<Types::U8>(rm);
        op.bytes = (second & 0x10u) != 0 ? 2 : 1;
        return op;
    }

    // LDAB, LDAH, LDA, STLB, STLH and STL: the exclusive ones are the interpreter's.
    if ((first & 0xFFE0u) == 0xE8C0u && (second & 0xF8Fu) == 0xF8Fu)
    {
        const Types::U32 size = (second >> 4) & 7u;

        if (size > 2u || AnyPc(rn, rt)) return op;
        SetAccess(op, (first & 0x10u) != 0, rt, rn, 1u << size, false);
        SetImmediate(op, 0);
        op.release = op.kind == Kind::Store;
        return op;
    }

    if ((first & 0xFE40u) == 0xE840u)
    {
        const bool before = (first & 0x100u) != 0;
        const bool load = (first & 0x10u) != 0;
        const bool writeBack = (first & 0x20u) != 0;

        if ((!before && !writeBack) || AnyPc(rt, rd) || (load && rt == rd) || (rn == PC && (writeBack || !load))) return op;
        if (writeBack && (rn == rt || rn == rd)) return op;

        op.kind = load ? Kind::LoadPair : Kind::StorePair;
        SetRegisters(op, rt, rn, 0, rd);
        SetImmediate(op, (second & 255u) * 4u);
        op.down = (first & 0x80u) == 0;
        op.post = !before;
        op.writeBack = writeBack;
        return op;
    }

    if ((first & 0xFF10u) == 0xF900u)
    {
        DecodeVector(op, (raw & 0xFFFFFFu) | 0xF4000000u);
        return op;
    }

    if ((first & 0xFE00u) == 0xF800u)
    {
        DecodeThumbAccess(op, first, second);
        return op;
    }

    if ((first & 0xFF80u) == 0xFA00u && (second & 0xF000u) == 0xF000u)
    {
        if (AnyPc(rd, rm)) return op;

        if ((second & 0xF0u) == 0)
        {
            if (rn == PC) return op;
            SetData(op, Math::Mov, rd, 0, (first & 0x10u) != 0);
            op.rm = static_cast<Types::U8>(rn);
            SetShiftByRegister(op, (first >> 5) & 3u, rm);
            return op;
        }

        if ((second & 0xC0u) != 0x80u) return op;

        const Types::U32 which = (first >> 4) & 7u;

        if (which > 5u) return op;

        if (which == 2u || which == 3u)
        {
            op.kind = Kind::Helper;
            return op;
        }

        op.kind = Kind::Extend;
        SetRegisters(op, rd, rn, rm);
        op.bytes = which < 2u ? 2 : 1;
        op.isSigned = (which & 1u) == 0;
        op.amount = static_cast<Types::U8>(((second >> 4) & 3u) * 8u);
        return op;
    }

    if ((first & 0xFF80u) == 0xFA80u && (second & 0xF000u) == 0xF000u)
    {
        if (AnyPc(rd, rn, rm)) return op;

        if ((second & 0x80u) == 0)
        {
            // Parallel additions and subtractions.
            const Types::U32 which = (first >> 4) & 7u;

            if ((second & 0x30u) == 0x30u || which == 3u || which == 7u) return op;

            op.kind = Kind::Helper;

            if ((second & 0xF0u) == 0x40u && (which == 0 || which == 4u))
            {
                op.kind = Kind::AddBytes;
                SetRegisters(op, rd, rn, rm);
                op.negate = which == 4u;
            }

            return op;
        }

        if ((first & 0xFFF0u) == 0xFA90u && (second & 0xC0u) == 0x80u && rn == rm)
        {
            static constexpr Kind REVERSE[4] = {Kind::ReverseBytes, Kind::ReverseHalves, Kind::ReverseBits, Kind::ReverseSigned};

            op.kind = REVERSE[(second >> 4) & 3u];
            SetRegisters(op, rd, 0, rm);
            return op;
        }

        if ((first & 0xFFF0u) == 0xFAB0u && (second & 0xF0u) == 0x80u && rn == rm)
        {
            op.kind = Kind::CountZeros;
            SetRegisters(op, rd, 0, rm);
            return op;
        }

        // The doubling saturating additions and the CRC instructions.
        if ((first & 0xFFF0u) == 0xFAA0u && (second & 0xF0u) == 0x80u)
        {
            op.kind = Kind::SelectBytes;
            SetRegisters(op, rd, rn, rm);
            return op;
        }

        if ((first & 0xFFF0u) == 0xFA80u && (second & 0xD0u) == 0x80u)
        {
            op.kind = Kind::SaturatingAdd;
            SetRegisters(op, rd, rn, rm);
            op.negate = (second & 0x20u) != 0;
            return op;
        }

        if (((first & 0xFFF0u) == 0xFA80u && (second & 0xC0u) == 0x80u) ||
            ((first & 0xFFE0u) == 0xFAC0u && (second & 0xC0u) == 0x80u && (second & 0x30u) != 0x30u)) op.kind = Kind::Helper;
        return op;
    }

    if ((first & 0xFFF0u) == 0xFB00u)
    {
        if (AnyPc(rd, rn, rm) || (second & 0xE0u) != 0) return op;
        op.negate = (second & 0x10u) != 0;
        if (op.negate && rt == PC) return op;
        op.kind = Kind::Multiply;
        SetRegisters(op, rd, rn, rm, rt);
        op.accumulate = rt != PC;
        return op;
    }

    if ((first & 0xFF80u) == 0xFB00u)
    {
        // The 16-bit and most significant word multiplications, and USADA8.
        const Types::U32 which = (first >> 4) & 7u;
        const Types::U32 low = (second >> 4) & 15u;
        const bool known = which == 1u ? low < 4u : (which == 6u && rt == PC) ? false : which == 7u ? low == 0u : low < 2u;

        if (!known || AnyPc(rd, rn, rm)) return op;

        op.kind = Kind::Helper;
        if (which == 2u || which == 4u || which == 7u) return op;

        if (which == 1u || which == 3u)
        {
            SetHalves(op, which == 3u ? 1u : 0u, rt != PC, (low & 2u) != 0, (low & 1u) != 0);
        }
        else
        {
            op.kind = Kind::MultiplyTop;
            op.negate = which == 6u;
            op.round = (low & 1u) != 0;
            op.accumulate = rt != PC;
        }

        SetRegisters(op, rd, rn, rm, rt);
        return op;
    }

    if ((first & 0xFF80u) == 0xFB80u)
    {
        const Types::U32 which = (first >> 4) & 7u;
        const Types::U32 low = (second >> 4) & 15u;

        if (AnyPc(rd, rn, rm)) return op;

        if ((which == 1u || which == 3u) && low == 15u && rt == PC)
        {
            op.kind = Kind::Divide;
            SetRegisters(op, rd, rn, rm);
            op.isSigned = which == 1u;
            return op;
        }

        if (rt == PC || rt == rd) return op;

        if ((which & 1u) == 0 && low == 0)
        {
            op.kind = Kind::MultiplyLong;
            SetRegisters(op, rt, rn, rm, rd);
            op.isSigned = (which & 2u) == 0;
            op.accumulate = (which & 4u) != 0;
            return op;
        }

        if (which == 6u && low == 6u)
        {
            op.kind = Kind::MultiplyAddTwo;
            SetRegisters(op, rt, rn, rm, rd);
            return op;
        }

        // SMLALxy, SMLALD and SMLSLD
        if ((which == 4u && low >= 8u && low < 14u) || (which == 5u && (low == 12u || low == 13u))) op.kind = Kind::Helper;
        return op;
    }

    if ((raw & 0xFFFF0FFFu) == 0xEE1D0F70u)
    {
        if (rt == PC) return op;
        op.kind = Kind::ReadThread;
        op.rd = static_cast<Types::U8>(rt);
        return op;
    }

    if ((first & 0xEF00u) == 0xEF00u) DecodeVector(op, (raw & 0xFFFFFFu) | 0xF2000000u | ((raw >> 4) & 0x1000000u));
    else if ((first & 0xFF00u) == 0xFE00u || (first & 0xFE00u) == 0xEC00u || (first & 0xFF00u) == 0xEE00u) DecodeVector(op, raw);

    return op;
}

static void DecodeArmUnconditional(Operation& op, Types::U32 raw)
{
    if ((raw & 0xFE000000u) == 0xFA000000u)
    {
        op.kind = Kind::Branch;
        op.link = true;
        op.toggle = true;
        op.displacement = (static_cast<Types::I32>(raw << 8) >> 6) + 8 + static_cast<Types::I32>((raw >> 23) & 2u);
        return;
    }

    if ((raw & 0xFFFFFFF0u) == 0xF57FF040u || (raw & 0xFFFFFFF0u) == 0xF57FF050u)
    {
        op.kind = Kind::Barrier;
        return;
    }

    if (raw == 0xF57FF01Fu)
    {
        op.kind = Kind::ClearExclusive;
        return;
    }

    if ((raw & 0xFD70F000u) == 0xF550F000u)
    {
        op.kind = Kind::Nop;
        return;
    }

    DecodeVector(op, raw);
}

// Multiplications and the halfword and doubleword transfers: bits 4 and 7 set.
static void DecodeArmMultiplyOrExtra(Operation& op, Types::U32 raw)
{
    const Types::U32 rd = (raw >> 12) & 15u;
    const Types::U32 rn = (raw >> 16) & 15u;
    const Types::U32 rs = (raw >> 8) & 15u;
    const Types::U32 rm = raw & 15u;

    if ((raw & 0x60u) != 0)
    {
        const bool before = (raw & (1u << 24)) != 0;
        const bool load = (raw & (1u << 20)) != 0;
        const Types::U32 kind = (raw >> 5) & 3u;
        const bool pair = !load && kind != 1u;

        op.writeBack = !before || (raw & (1u << 21)) != 0;
        op.post = !before;
        op.down = (raw & (1u << 23)) == 0;

        if (rd == PC || (op.writeBack && (rn == PC || rn == rd))) return;

        if ((raw & (1u << 22)) != 0) SetImmediate(op, ((raw >> 4) & 0xF0u) | rm);
        else if (rs != 0 || rm == PC || (op.writeBack && rm == rn) || (op.post && rm == rd)) return;
        else op.rm = static_cast<Types::U8>(rm);

        if (!pair)
        {
            SetAccess(op, load, rd, rn, kind == 2u ? 1u : 2u, kind != 1u);
            if (!load && rn == PC) op.kind = Kind::Refused;
            return;
        }

        if ((rd & 1u) != 0 || rd >= 14u || (op.writeBack && rn == rd + 1u) || (!op.hasImmediate && (rm == rd || rm == rd + 1u))) return;
        if (rn == PC && kind == 3u) return;

        op.kind = kind == 2u ? Kind::LoadPair : Kind::StorePair;
        op.rd = static_cast<Types::U8>(rd);
        op.rn = static_cast<Types::U8>(rn);
        op.ra = static_cast<Types::U8>(rd + 1u);
        return;
    }

    if ((raw & (1u << 24)) != 0 || AnyPc(rn, rs, rm)) return;

    const bool flags = (raw & (1u << 20)) != 0;

    switch ((raw >> 21) & 7u)
    {
        case 0:
        case 1:
            op.accumulate = (raw & (1u << 21)) != 0;
            if (op.accumulate ? rd == PC : rd != 0) return;
            op.kind = Kind::Multiply;
            SetRegisters(op, rn, rs, rm, rd);
            op.flags = flags;
            return;
        case 2:
            if (flags || rd == PC || rn == rd) return;
            op.kind = Kind::MultiplyAddTwo;
            SetRegisters(op, rd, rs, rm, rn);
            return;
        case 3:
            if (flags || rd == PC) return;
            op.kind = Kind::Multiply;
            SetRegisters(op, rn, rs, rm, rd);
            op.accumulate = true;
            op.negate = true;
            return;
        default:
            if (rd == PC || rn == rd) return;
            op.kind = Kind::MultiplyLong;
            SetRegisters(op, rd, rs, rm, rn);
            op.isSigned = (raw & (1u << 22)) != 0;
            op.accumulate = (raw & (1u << 21)) != 0;
            op.flags = flags;
            return;
    }
}

// Media instructions: bits 27-25 are 011 and bit 4 is set.
static void DecodeArmMedia(Operation& op, Types::U32 raw)
{
    const Types::U32 rd = (raw >> 12) & 15u;
    const Types::U32 rn = (raw >> 16) & 15u;
    const Types::U32 rs = (raw >> 8) & 15u;
    const Types::U32 rm = raw & 15u;
    const Types::U32 lsb = (raw >> 7) & 31u;
    const Types::U32 top = (raw >> 16) & 31u;

    if ((raw & 0x0FD0F0F0u) == 0x0710F010u)
    {
        if (AnyPc(rn, rm, rs)) return;
        op.kind = Kind::Divide;
        SetRegisters(op, rn, rm, rs);
        op.isSigned = (raw & 0x200000u) == 0;
        return;
    }

    if ((raw & 0x0FE00070u) == 0x07C00010u)
    {
        if (top < lsb || rd == PC) return;
        op.kind = Kind::InsertField;
        SetRegisters(op, rd, 0, rm);
        op.amount = static_cast<Types::U8>(lsb);
        op.count = static_cast<Types::U8>(top - lsb + 1u);
        return;
    }

    if ((raw & 0x0FA00070u) == 0x07A00050u)
    {
        if (lsb + top + 1u > 32u || AnyPc(rd, rm)) return;
        op.kind = Kind::ExtractField;
        SetRegisters(op, rd, 0, rm);
        op.isSigned = (raw & 0x400000u) == 0;
        op.amount = static_cast<Types::U8>(lsb);
        op.count = static_cast<Types::U8>(top + 1u);
        return;
    }

    // The dual and most significant word multiplications, and USADA8.
    if ((raw & 0x0FB00090u) == 0x07000010u || (raw & 0x0FF000D0u) == 0x07500010u || (raw & 0x0FF000D0u) == 0x075000D0u ||
        (raw & 0x0FF000F0u) == 0x07800010u)
    {
        if (AnyPc(rn, rm, rs)) return;

        op.kind = Kind::Helper;

        if ((raw & 0x0FF00000u) == 0x07500000u && ((raw & 0x40u) == 0 || rd != PC))
        {
            op.kind = Kind::MultiplyTop;
            SetRegisters(op, rn, rm, rs, rd);
            op.negate = (raw & 0x40u) != 0;
            op.round = (raw & 0x20u) != 0;
            op.accumulate = rd != PC;
        }

        return;
    }

    if (AnyPc(rd, rm)) return;

    // SSAT and USAT, and their halfword forms.
    if ((raw & 0x0FA00030u) == 0x06A00010u)
    {
        op.kind = Kind::Saturate;
        SetRegisters(op, rd, 0, rm);
        SetShift(op, (raw & 0x40u) != 0 ? 2u : 0u, lsb);
        op.count = static_cast<Types::U8>(top);
        op.isSigned = (raw & 0x400000u) == 0;
        return;
    }

    if ((raw & 0x0FB00FF0u) == 0x06A00F30u)
    {
        op.kind = Kind::Helper;
        return;
    }

    if ((raw & 0x0F8003F0u) == 0x06800070u)
    {
        const Types::U32 kind = (raw >> 20) & 3u;

        if (kind == 1u) return;

        if (kind == 0u)
        {
            op.kind = Kind::Helper;
            return;
        }

        op.kind = Kind::Extend;
        SetRegisters(op, rd, rn, rm);
        op.bytes = kind == 2u ? 1 : 2;
        op.isSigned = (raw & 0x400000u) == 0;
        op.amount = static_cast<Types::U8>(((raw >> 10) & 3u) * 8u);
        return;
    }

    if ((raw & 0x0FBF0F70u) == 0x06BF0F30u)
    {
        static constexpr Kind REVERSE[4] = {Kind::ReverseBytes, Kind::ReverseHalves, Kind::ReverseBits, Kind::ReverseSigned};

        op.kind = REVERSE[((raw >> 21) & 2u) | ((raw >> 7) & 1u)];
        SetRegisters(op, rd, 0, rm);
        return;
    }

    if (rn == PC) return;

    if ((raw & 0x0FF00FF0u) == 0x06800FB0u || (raw & 0x0FF00FF0u) == 0x06500F90u || (raw & 0x0FF00FF0u) == 0x06500FF0u)
    {
        op.kind = (raw & 0x00F00000u) == 0x00800000u ? Kind::SelectBytes : Kind::AddBytes;
        SetRegisters(op, rd, rn, rm);
        op.negate = (raw & 0x60u) == 0x60u;
        return;
    }

    // PKHBT and PKHTB.
    if ((raw & 0x0FF00030u) == 0x06800010u) op.kind = Kind::Helper;

    // Parallel additions and subtractions.
    if ((raw & 0x0F800F10u) == 0x06000F10u && (raw & 0x00300000u) != 0 && ((raw >> 5) & 7u) != 5u && ((raw >> 5) & 7u) != 6u) op.kind = Kind::Helper;
}

Operation Arm32Decoder::DecodeArm(Types::U32 raw)
{
    Operation op = Start(raw, 4);
    const Types::U32 condition = raw >> 28;
    const Types::U32 rd = (raw >> 12) & 15u;
    const Types::U32 rn = (raw >> 16) & 15u;
    const Types::U32 rs = (raw >> 8) & 15u;
    const Types::U32 rm = raw & 15u;
    const bool load = (raw & (1u << 20)) != 0;

    if (condition == 15u)
    {
        DecodeArmUnconditional(op, raw);
        return op;
    }

    op.condition = static_cast<Types::U8>(condition);
    // The interpreter's code gets the instruction only when its condition already holds.
    op.raw = (raw & 0x0FFFFFFFu) | (ALWAYS << 28);

    switch ((raw >> 25) & 7u)
    {
        case 0:
            if ((raw & 0x90u) == 0x90u)
            {
                DecodeArmMultiplyOrExtra(op, raw);
                return op;
            }

            if ((raw & 0x01900000u) == 0x01000000u)
            {
                // The miscellaneous space: BX, BLX and CLZ.
                if ((raw & 0x0FFFFFD0u) == 0x012FFF10u)
                {
                    op.link = (raw & 0x20u) != 0;
                    if (op.link && rm == PC) return op;
                    op.kind = Kind::BranchRegister;
                    op.rm = static_cast<Types::U8>(rm);
                    op.exchange = true;
                }
                else if ((raw & 0x0FFF0FF0u) == 0x016F0F10u && !AnyPc(rd, rm))
                {
                    op.kind = Kind::CountZeros;
                    SetRegisters(op, rd, 0, rm);
                }
                else if (((raw & 0x0F900090u) == 0x01000080u || (raw & 0x0F900FF0u) == 0x01000050u || (raw & 0x0F900DF0u) == 0x01000040u) &&
                         !AnyPc(rd, rn, rs, rm))
                {
                    // The 16-bit multiplications, the saturating additions and the CRC instructions.
                    const Types::U32 form = (raw >> 21) & 3u;

                    op.kind = Kind::Helper;

                    if ((raw & 0x90u) == 0x80u && form != 2u)
                    {
                        const bool accumulate = form == 0 || (form == 1u && (raw & 0x20u) == 0);

                        SetHalves(op, form, accumulate, (raw & 0x20u) != 0, (raw & 0x40u) != 0);
                        SetRegisters(op, rn, rm, rs, rd);
                    }
                    else if ((raw & 0xF0u) == 0x50u && form < 2u)
                    {
                        op.kind = Kind::SaturatingAdd;
                        SetRegisters(op, rd, rn, rm);
                        op.negate = form == 1u;
                    }
                }

                return op;
            }
            break;

        case 1:
            if ((raw & 0x01900000u) == 0x01000000u)
            {
                if ((raw & 0x0FFFFFFFu) == 0x0320F000u) op.kind = Kind::Nop;
                if ((raw & 0x00200000u) != 0 || rd == PC) return op;

                const Types::U32 value = ((raw >> 4) & 0xF000u) | (raw & 0xFFFu);

                if ((raw & (1u << 22)) != 0)
                {
                    op.kind = Kind::MoveTop;
                    op.rd = static_cast<Types::U8>(rd);
                    op.immediate = value;
                    return op;
                }

                SetData(op, Math::Mov, rd, 0, false);
                SetImmediate(op, value);
                return op;
            }
            break;

        case 2:
        case 3:
        {
            const bool byRegister = (raw & (1u << 25)) != 0;
            const bool before = (raw & (1u << 24)) != 0;
            const Types::U32 bytes = (raw & (1u << 22)) != 0 ? 1u : 4u;

            if (byRegister && (raw & 0x10u) != 0)
            {
                DecodeArmMedia(op, raw);
                return op;
            }

            op.writeBack = !before || (raw & (1u << 21)) != 0;
            op.post = !before;
            op.down = (raw & (1u << 23)) == 0;

            if (rd == PC && (!load || bytes != 4u)) return op;
            if (rn == PC && (op.writeBack || !load)) return op;
            if (op.writeBack && rn == rd) return op;

            if (byRegister)
            {
                if (rm == PC || (op.writeBack && rm == rn) || (op.post && rm == rd)) return op;
                op.rm = static_cast<Types::U8>(rm);
                SetShift(op, (raw >> 5) & 3u, (raw >> 7) & 31u);
                if (op.shift == Shift::RotateCarry) return op;
            }
            else
            {
                SetImmediate(op, raw & 0xFFFu);
            }

            SetAccess(op, load, rd, rn, bytes, false);
            return op;
        }

        case 4:
        {
            const bool before = (raw & (1u << 24)) != 0;
            const Types::U32 list = raw & 0xFFFFu;

            if ((raw & (1u << 22)) != 0 || rn == PC || list == 0 || (!load && (list & 0x8000u) != 0)) return op;

            op.writeBack = (raw & (1u << 21)) != 0;
            if (op.writeBack && (list & (1u << rn)) != 0) return op;

            op.kind = load ? Kind::LoadMultiple : Kind::StoreMultiple;
            op.rn = static_cast<Types::U8>(rn);
            op.list = static_cast<Types::U16>(list);
            op.down = (raw & (1u << 23)) == 0;
            op.post = !before;
            // IB and DA start one word further.
            op.immediate = before != op.down ? 4u : 0u;
            return op;
        }

        case 5:
            op.kind = Kind::Branch;
            op.link = (raw & (1u << 24)) != 0;
            op.displacement = (static_cast<Types::I32>(raw << 8) >> 6) + 8;
            return op;

        default:
            if ((raw & 0x0FFF0FFFu) == 0x0E1D0F70u)
            {
                if (rd == PC) return op;
                op.kind = Kind::ReadThread;
                op.rd = static_cast<Types::U8>(rd);
                return op;
            }

            DecodeVector(op, op.raw);
            return op;
    }

    // Data processing.
    const Math math = static_cast<Math>((raw >> 21) & 15u);
    const bool compare = IsCompare(math);
    const bool unary = math == Math::Mov || math == Math::Mvn;

    if (compare ? rd != 0 : rd == PC && load) return op;
    if (unary && rn != 0) return op;

    if ((raw & (1u << 25)) != 0)
    {
        const Types::U32 rotation = rs * 2u;
        const Types::U32 value = std::rotr(raw & 255u, static_cast<int>(rotation));

        SetImmediate(op, value, rotation == 0 ? Carry::Keep : (value >> 31) != 0 ? Carry::Set : Carry::Clear);
    }
    else if ((raw & 0x10u) != 0)
    {
        if (AnyPc(rd, rn, rm, rs)) return op;
        op.rm = static_cast<Types::U8>(rm);
        SetShiftByRegister(op, (raw >> 5) & 3u, rs);
    }
    else
    {
        op.rm = static_cast<Types::U8>(rm);
        SetShift(op, (raw >> 5) & 3u, (raw >> 7) & 31u);
    }

    // Bit 20 is S here.
    SetData(op, math, rd, rn, load);

    return op;
}
