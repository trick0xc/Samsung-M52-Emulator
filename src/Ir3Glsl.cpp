#include "Ir3Glsl.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using Ir3::Inst;
using Ir3::Operand;
using Ir3Isa::Instr;
using Ir3Isa::Op;
using Ir3Isa::Src;
using Ir3Isa::SrcKind;
using Types::I64;
using Types::U32;

namespace
{
enum class IntClass : Types::U8
{
    Plain,
    Bits,
    AbsNeg
};

struct Emitter
{
    const Ir3::Program* program;
    const Ir3Msl::Bindings* bindings;
    Ir3Glsl::Output* output;
    U32 temporaries;
    U32 predication;
};
}

// packHalf2x16 trunca no driver da AMD, então o arredondamento ao par é feito nos bits antes dele. Sem desvios: há mais de cem destes num
// shader comum do Skia, e cada bloco a mais pesa no compilador do driver.
static const char* const RUNTIME = R"GLSL(
float dmF(uint v) { return uintBitsToFloat(v); }
uint dmU(float v) { return floatBitsToUint(v); }
float dmH2F(uint v) { return unpackHalf2x16(v).x; }
uint dmF2HZ(float v) { return packHalf2x16(vec2(v, 0.0)) & 0xffffu; }
uint dmF2HZF(float v) { uint h = packHalf2x16(vec2(v, 0.0)) & 0xffffu; return (h & 0x7c00u) == 0u ? (h & 0x8000u) : h; }
uint dmF2H(float v)
{
    uint b = floatBitsToUint(v);
    b = (b + 0xfffu + ((b >> 13) & 1u)) & 0xffffe000u;
    b |= (b & 0x7fffffffu) >= 0x47800000u ? 0x7f800000u : 0u;
    b &= (b & 0x7fffffffu) < 0x38800000u ? 0x80000000u : 0xffffffffu;
    return packHalf2x16(vec2(uintBitsToFloat(b), 0.0)) & 0xffffu;
}
float dmMad(float a, float b, float c) { precise float p = a * b; precise float r = p + c; return r; }
float dmMad16(float a, float b, float c) { return dmH2F(dmF2H(a * b)) + c; }
float dmSat(float v) { return v > 0.0 ? min(v, 1.0) : 0.0; }
float dmMin(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : min(a, b)); }
float dmMax(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : max(a, b)); }
float dmSign(float v) { return v > 0.0 ? 1.0 : (v < 0.0 ? -1.0 : v); }
float dmRoundAway(float v) { return v < 0.0 ? -floor(-v + 0.5) : floor(v + 0.5); }
uint dmF2I(float v) { return isnan(v) ? 0u : (v >= 2147483648.0 ? 0x7fffffffu : (v < -2147483648.0 ? 0x80000000u : uint(int(v)))); }
uint dmF2U(float v) { return !(v > 0.0) ? 0u : (v >= 4294967296.0 ? 0xffffffffu : uint(v)); }
uint dmF2I16(float v) { return isnan(v) ? 0u : (uint(int(clamp(v, -32768.0, 32767.0))) & 0xffffu); }
uint dmF2U16(float v) { return isnan(v) ? 0u : uint(clamp(v, 0.0, 65535.0)); }
uint dmS16(uint v) { return uint(bitfieldExtract(int(v), 0, 16)); }
uint dmMulS24(uint a, uint b) { return uint(bitfieldExtract(int(a), 0, 24) * bitfieldExtract(int(b), 0, 24)); }
uint dmAddSatU(uint a, uint b) { uint r = a + b; return r < a ? 0xffffffffu : r; }
uint dmAddSatS(uint a, uint b)
{
    uint r = a + b;
    return ((~(a ^ b) & (a ^ r)) >> 31) != 0u ? (int(a) < 0 ? 0x80000000u : 0x7fffffffu) : r;
}
uint dmSubSatS(uint a, uint b)
{
    uint r = a - b;
    return (((a ^ b) & (a ^ r)) >> 31) != 0u ? (int(a) < 0 ? 0x80000000u : 0x7fffffffu) : r;
}
uint dmHalfAddU(uint a, uint b) { uint c; uint r = uaddCarry(a, b, c); return (r >> 1) | (c << 31); }
uint dmClz(uint v) { return v == 0u ? 0xffffffffu : uint(31 - findMSB(v)); }
float dmBary(vec3 plane, uint i, uint j)
{
    return float(double(plane.x) + double(uintBitsToFloat(i)) * double(plane.y) + double(uintBitsToFloat(j)) * double(plane.z));
}
)GLSL";

const char* Ir3Glsl::Runtime()
{
    return RUNTIME;
}

static std::string Uint(U32 value)
{
    char text[16];

    if (value < 65536u) std::snprintf(text, sizeof(text), "%uu", value);
    else std::snprintf(text, sizeof(text), "0x%xu", value);

    return text;
}

static U32 FullOf(U32 half)
{
    if (half < Ir3::SHARED_FIRST_COMPONENT) return half >> 1;

    return Ir3::SHARED_FIRST_COMPONENT + ((half - Ir3::SHARED_FIRST_COMPONENT) >> 1);
}

void Ir3Glsl::Registers::Reset(bool mergedRegisters)
{
    full.reset();
    half.reset();
    merged = mergedRegisters;
    indexed = false;
}

void Ir3Glsl::Registers::Use(U32 component, bool isHalf)
{
    if (isHalf && component < Ir3::HALF_LIMIT) half.set(component);
    if (!isHalf && component < Ir3::FULL_COMPONENTS) full.set(component);
}

void Ir3Glsl::Registers::UseAll()
{
    indexed = true;
}

std::string Ir3Glsl::Registers::Full(U32 component) const
{
    return indexed ? "r[" + std::to_string(component) + "]" : "r" + std::to_string(component);
}

std::string Ir3Glsl::Registers::Half(U32 component) const
{
    const U32 container = FullOf(component);

    if (!merged) return indexed ? "h[" + std::to_string(component) + "]" : "h" + std::to_string(component);
    if (!indexed && !full.test(container)) return "h" + std::to_string(component);

    return (component & 1u) != 0u ? "(" + Full(container) + " >> 16)" : "(" + Full(container) + " & 0xffffu)";
}

std::string Ir3Glsl::Registers::StoreFull(U32 component, const std::string& value) const
{
    return Full(component) + " = " + value + ";";
}

std::string Ir3Glsl::Registers::StoreHalf(U32 component, const std::string& value) const
{
    const U32 container = FullOf(component);

    if (!merged || (!indexed && !full.test(container))) return Half(component) + " = " + value + ";";

    const std::string name = Full(container);

    if ((component & 1u) != 0u) return name + " = (" + name + " & 0xffffu) | ((" + value + ") << 16);";

    return name + " = (" + name + " & 0xffff0000u) | (" + value + ");";
}

std::string Ir3Glsl::Registers::Declarations() const
{
    if (indexed)
    {
        std::string text = "uint r[" + std::to_string(Ir3::FULL_COMPONENTS) + "];\nfor (int k = 0; k < " + std::to_string(Ir3::FULL_COMPONENTS) +
                           "; ++k) r[k] = 0u;\n";

        if (!merged)
        {
            text += "uint h[" + std::to_string(Ir3::HALF_LIMIT) + "];\nfor (int k = 0; k < " + std::to_string(Ir3::HALF_LIMIT) + "; ++k) h[k] = 0u;\n";
        }

        return text;
    }

    std::string text;

    for (U32 component = 0; component < Ir3::FULL_COMPONENTS; ++component)
    {
        if (full.test(component)) text += "uint r" + std::to_string(component) + " = 0u;\n";
    }

    for (U32 component = 0; component < Ir3::HALF_LIMIT; ++component)
    {
        if (half.test(component) && (!merged || !full.test(FullOf(component)))) text += "uint h" + std::to_string(component) + " = 0u;\n";
    }

    return text;
}

static void Reject(Emitter& emitter, U32 pc, const char* reason)
{
    if (emitter.output->reason != nullptr) return;

    emitter.output->reason = reason;
    emitter.output->failedPc = pc;
}

static void Line(Emitter& emitter, const std::string& text)
{
    emitter.output->body += text;
    emitter.output->body += '\n';
}

// Um efeito de instrução, sujeito à predicação (predt/predf ... prede).
static void Effect(Emitter& emitter, const std::string& text)
{
    if (emitter.predication == 1u) Line(emitter, "if (pm) { " + text + " }");
    else if (emitter.predication == 2u) Line(emitter, "if (!pm) { " + text + " }");
    else Line(emitter, text);
}

static std::string Temporary(Emitter& emitter, const std::string& value)
{
    const std::string name = "t" + std::to_string(emitter.temporaries++);

    Line(emitter, "uint " + name + " = " + value + ";");

    return name;
}

static std::string RelativeIndex(const Operand& operand, U32 increment)
{
    return "(a0 + " + std::to_string(static_cast<Types::I32>(operand.value) + static_cast<Types::I32>(increment)) + ")";
}

static std::string ReadRaw(Emitter& emitter, U32 pc, const Operand& operand, U32 repeat)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    const U32 increment = (operand.flags & Ir3::OPERAND_FLAG_INC) != 0u ? repeat : 0u;
    const U32 index = operand.index + increment;

    switch (operand.kind)
    {
        case Ir3::OPERAND_FULL:
            if (index < Ir3::FULL_COMPONENTS) return registers.Full(index);
            break;
        case Ir3::OPERAND_HALF:
            if (index < Ir3::HALF_LIMIT) return registers.Half(index);
            break;
        case Ir3::OPERAND_CONST:
            return "dmConst(" + std::to_string(index) + ")";
        case Ir3::OPERAND_CONST_HALF_F:
            return "dmF2H(dmF(dmConst(" + std::to_string(index) + ")))";
        case Ir3::OPERAND_CONST_HALF_I:
            return "(dmConst(" + std::to_string(index) + ") & 0xffffu)";
        case Ir3::OPERAND_IMM:
            return Uint(operand.value + increment);
        case Ir3::OPERAND_REL_FULL:
            return "r[" + RelativeIndex(operand, increment) + " & 255]";
        case Ir3::OPERAND_REL_HALF:
            if (!registers.Merged()) return "h[" + RelativeIndex(operand, increment) + " & 255]";
            return "((r[(" + RelativeIndex(operand, increment) + " >> 1) & 255] >> ((" + RelativeIndex(operand, increment) + " & 1) * 16)) & 0xffffu)";
        case Ir3::OPERAND_REL_CONST:
            return "dmConst(" + RelativeIndex(operand, increment) + ")";
        case Ir3::OPERAND_REL_CONST_HALF_F:
            return "dmF2H(dmF(dmConst(" + RelativeIndex(operand, increment) + ")))";
        case Ir3::OPERAND_REL_CONST_HALF_I:
            return "(dmConst(" + RelativeIndex(operand, increment) + ") & 0xffffu)";
        case Ir3::OPERAND_P0:
            return "uint(p" + std::to_string(operand.index & 3u) + ")";
        case Ir3::OPERAND_A0:
            return "(uint(a0) & 0xffffu)";
        case Ir3::OPERAND_A1:
            return "a1";
        default:
            break;
    }

    Reject(emitter, pc, "operand out of range");

    return "0u";
}

static std::string WriteRaw(Emitter& emitter, U32 pc, const Operand& operand, U32 repeat, const std::string& value)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    const U32 index = operand.index + repeat;

    switch (operand.kind)
    {
        case Ir3::OPERAND_FULL:
            if (index < Ir3::FULL_COMPONENTS) return registers.StoreFull(index, value);
            break;
        case Ir3::OPERAND_HALF:
            if (index < Ir3::HALF_LIMIT) return registers.StoreHalf(index, "(" + value + ") & 0xffffu");
            break;
        case Ir3::OPERAND_REL_FULL:
            return "r[" + RelativeIndex(operand, repeat) + " & 255] = " + value + ";";
        case Ir3::OPERAND_REL_HALF:
            if (!registers.Merged()) return "h[" + RelativeIndex(operand, repeat) + " & 255] = (" + value + ") & 0xffffu;";
            return "{ int k = " + RelativeIndex(operand, repeat) + "; r[(k >> 1) & 255] = bitfieldInsert(r[(k >> 1) & 255], " + value +
                   ", (k & 1) * 16, 16); }";
        case Ir3::OPERAND_P0:
            return "p" + std::to_string((operand.index + repeat) & 3u) + " = (" + value + ") != 0u;";
        case Ir3::OPERAND_A0:
            return "a0 = bitfieldExtract(int(" + value + "), 0, 16);";
        case Ir3::OPERAND_A1:
            return "a1 = (" + value + ") & 0xffffu;";
        default:
            break;
    }

    Reject(emitter, pc, "destination out of range");

    return "";
}

static bool IsFullDst(const Operand& operand)
{
    return operand.kind == Ir3::OPERAND_FULL || operand.kind == Ir3::OPERAND_REL_FULL;
}

static bool IsHalfDst(const Operand& operand)
{
    return operand.kind == Ir3::OPERAND_HALF || operand.kind == Ir3::OPERAND_REL_HALF;
}

static std::string ReadFloat(Emitter& emitter, U32 pc, const Operand& operand, U32 repeat, bool full)
{
    std::string value = (full ? "dmF(" : "dmH2F(") + ReadRaw(emitter, pc, operand, repeat) + ")";

    if ((operand.flags & Ir3::OPERAND_FLAG_ABS) != 0u) value = "abs(" + value + ")";
    if ((operand.flags & Ir3::OPERAND_FLAG_NEG) != 0u) value = "(-" + value + ")";

    return value;
}

static std::string FloatResult(const Inst& inst, std::string value, bool full)
{
    if ((inst.flags & Ir3::INST_FLAG_SAT) != 0u) value = "dmSat(" + value + ")";
    if (full) return IsHalfDst(inst.dst) ? "dmF2HZF(" + value + ")" : "dmU(" + value + ")";

    return IsFullDst(inst.dst) ? "dmU(dmH2F(dmF2H(" + value + ")))" : "dmF2H(" + value + ")";
}

static std::string ReadInt(Emitter& emitter, U32 pc, const Operand& operand, U32 repeat, bool full, IntClass kind)
{
    std::string value = ReadRaw(emitter, pc, operand, repeat);

    if (!full && operand.kind != Ir3::OPERAND_HALF && operand.kind != Ir3::OPERAND_CONST_HALF_I) value = "(" + value + " & 0xffffu)";

    const bool negated = (operand.flags & Ir3::OPERAND_FLAG_NEG) != 0u;
    const bool absolute = (operand.flags & Ir3::OPERAND_FLAG_ABS) != 0u;

    if (kind == IntClass::Bits) return !negated ? value : (full ? "(~" + value + ")" : "(~" + value + " & 0xffffu)");
    if (kind == IntClass::Plain || (!negated && !absolute)) return value;

    std::string wide = full ? "int(" + value + ")" : "int(dmS16(" + value + "))";

    if (absolute) wide = "abs(" + wide + ")";
    if (negated) wide = "(-" + wide + ")";

    return full ? "uint(" + wide + ")" : "(uint(" + wide + ") & 0xffffu)";
}

static std::string IntResult(const Inst& inst, const std::string& value, bool full)
{
    if (full && IsHalfDst(inst.dst)) return "(" + value + ") & 0xffffu";
    if (!full && IsFullDst(inst.dst)) return (inst.flags & Ir3::INST_FLAG_SIGNED) != 0u ? "dmS16(" + value + ")" : "(" + value + ") & 0xffffu";

    return full || !IsHalfDst(inst.dst) ? value : "(" + value + ") & 0xffffu";
}

static std::string SignedOf(const std::string& value, bool full)
{
    return full ? "int(" + value + ")" : "int(dmS16(" + value + "))";
}

static const char* Comparison(U32 condition)
{
    static const char* const NAMES[6] = { " < ", " <= ", " > ", " >= ", " == ", " != " };

    return NAMES[condition < 6u ? condition : 5u];
}

static std::string Cat2Value(Emitter& emitter, U32 pc, const Inst& inst, U32 repeat)
{
    const Op op = static_cast<Op>(inst.exec);
    const bool full = (inst.flags & Ir3::INST_FLAG_FULL) != 0u;
    const bool saturated = (inst.flags & Ir3::INST_FLAG_SAT) != 0u;
    const U32 width = full ? 32u : 16u;
    const auto number = [&](U32 source) { return ReadFloat(emitter, pc, inst.src[source], repeat, full); };
    const auto integer = [&](U32 source, IntClass kind) { return ReadInt(emitter, pc, inst.src[source], repeat, full, kind); };
    const auto masked = [&](const std::string& value) { return full ? value : "((" + value + ") & 0xffffu)"; };

    switch (op)
    {
        case Op::AddF: return FloatResult(inst, number(0u) + " + " + number(1u), full);
        case Op::MulF: return FloatResult(inst, number(0u) + " * " + number(1u), full);
        case Op::MinF: return FloatResult(inst, "dmMin(" + number(0u) + ", " + number(1u) + ")", full);
        case Op::MaxF: return FloatResult(inst, "dmMax(" + number(0u) + ", " + number(1u) + ")", full);
        case Op::SignF: return FloatResult(inst, "dmSign(" + number(0u) + ")", full);
        case Op::AbsnegF: return FloatResult(inst, number(0u), full);
        case Op::FloorF: return FloatResult(inst, "floor(" + number(0u) + ")", full);
        case Op::CeilF: return FloatResult(inst, "ceil(" + number(0u) + ")", full);
        case Op::RndneF: return FloatResult(inst, "roundEven(" + number(0u) + ")", full);
        case Op::RndazF: return FloatResult(inst, "dmRoundAway(" + number(0u) + ")", full);
        case Op::TruncF: return FloatResult(inst, "trunc(" + number(0u) + ")", full);
        case Op::CmpsF:
        case Op::CmpvF:
            return "(" + number(0u) + Comparison(inst.cond) + number(1u) + ") ? " + (op == Op::CmpvF ? "0xffffffffu" : "1u") + " : 0u";
        case Op::CmpsU:
        case Op::CmpvU:
            return "(" + integer(0u, IntClass::Plain) + Comparison(inst.cond) + integer(1u, IntClass::Plain) + ") ? " +
                   (op == Op::CmpvU ? "0xffffffffu" : "1u") + " : 0u";
        case Op::CmpsS:
        case Op::CmpvS:
            return "(" + SignedOf(integer(0u, IntClass::Plain), full) + Comparison(inst.cond) + SignedOf(integer(1u, IntClass::Plain), full) + ") ? " +
                   (op == Op::CmpvS ? "0xffffffffu" : "1u") + " : 0u";
        case Op::AddU:
        case Op::AddS:
        case Op::SubU:
        case Op::SubS:
        {
            const std::string a = integer(0u, IntClass::Plain);
            const std::string b = integer(1u, IntClass::Plain);
            const bool isSigned = op == Op::AddS || op == Op::SubS;
            const bool add = op == Op::AddU || op == Op::AddS;

            if ((inst.flags & Ir3::INST_FLAG_EI) != 0u)
            {
                if (isSigned) Reject(emitter, pc, "(ei) on a signed add");
                return IntResult(inst, full ? "dmHalfAddU(" + a + ", " + b + ")" : "((" + a + " + " + b + ") >> 1)", full);
            }

            if (!saturated) return IntResult(inst, masked(a + (add ? " + " : " - ") + b), full);

            if (!full)
            {
                const std::string wide = isSigned ? SignedOf(a, false) + (add ? " + " : " - ") + SignedOf(b, false)
                                                  : "int(" + a + ")" + (add ? " + " : " - ") + "int(" + b + ")";

                return IntResult(inst, "(uint(clamp(" + wide + (isSigned ? ", -32768, 32767" : ", 0, 65535") + ")) & 0xffffu)", full);
            }

            if (isSigned) return IntResult(inst, (add ? "dmAddSatS(" : "dmSubSatS(") + a + ", " + b + ")", full);

            return IntResult(inst, add ? "dmAddSatU(" + a + ", " + b + ")" : "(" + a + " > " + b + " ? " + a + " - " + b + " : 0u)", full);
        }
        case Op::MinU: return IntResult(inst, "min(" + integer(0u, IntClass::Plain) + ", " + integer(1u, IntClass::Plain) + ")", full);
        case Op::MaxU: return IntResult(inst, "max(" + integer(0u, IntClass::Plain) + ", " + integer(1u, IntClass::Plain) + ")", full);
        case Op::MinS:
        case Op::MaxS:
            return IntResult(inst, masked(std::string("uint(") + (op == Op::MinS ? "min(" : "max(") + SignedOf(integer(0u, IntClass::Plain), full) +
                                          ", " + SignedOf(integer(1u, IntClass::Plain), full) + "))"), full);
        case Op::AbsnegS: return IntResult(inst, integer(0u, IntClass::AbsNeg), full);
        case Op::AndB:
        case Op::OrB:
        case Op::XorB:
        {
            const IntClass kind = saturated ? IntClass::AbsNeg : IntClass::Bits;

            return IntResult(inst, integer(0u, kind) + (op == Op::AndB ? " & " : (op == Op::OrB ? " | " : " ^ ")) + integer(1u, kind), full);
        }
        case Op::NotB: return IntResult(inst, masked("~" + integer(0u, IntClass::Bits)), full);
        case Op::ShlB:
        case Op::ShrB:
        case Op::AshrB:
        case Op::GetbitB:
        {
            const std::string value = integer(0u, IntClass::Bits);
            const std::string shift = "(" + integer(1u, IntClass::Bits) + " & " + Uint(width - 1u) + ")";

            if (op == Op::GetbitB) return IntResult(inst, "(" + value + " >> " + shift + ") & 1u", full);
            if (op == Op::ShlB) return IntResult(inst, masked(value + " << " + shift), full);
            if (op == Op::ShrB) return IntResult(inst, value + " >> " + shift, full);

            return IntResult(inst, masked("uint(" + SignedOf(value, full) + " >> " + shift + ")"), full);
        }
        case Op::MulU24:
            return "(" + integer(0u, IntClass::Plain) + " & 0xffffffu) * (" + integer(1u, IntClass::Plain) + " & 0xffffffu)";
        case Op::MulS24:
            return "dmMulS24(" + integer(0u, IntClass::Plain) + ", " + integer(1u, IntClass::Plain) + ")";
        case Op::MullU:
            return "(" + integer(0u, IntClass::Plain) + " & 0xffffu) * (" + integer(1u, IntClass::Plain) + " & 0xffffu)";
        case Op::BfrevB:
            return IntResult(inst, "bitfieldReverse(" + integer(0u, IntClass::Bits) + ")" + (full ? "" : " >> 16"), full);
        case Op::CbitsB:
            return IntResult(inst, "uint(bitCount(" + integer(0u, IntClass::Bits) + "))", full);
        case Op::ClzB:
            if (!full) break;
            return IntResult(inst, "dmClz(" + integer(0u, IntClass::Bits) + ")", full);
        case Op::ClzS:
        {
            if (!full) break;

            const std::string value = Temporary(emitter, integer(0u, IntClass::Bits));

            return IntResult(inst, "dmClz(int(" + value + ") < 0 ? ~" + value + " : " + value + ")", full);
        }
        case Op::FlatB:
        {
            const std::string plane = "dmU(dmPlane(" + ReadRaw(emitter, pc, inst.src[0], repeat) + ").x)";

            return IsHalfDst(inst.dst) ? plane + " & 0xffffu" : plane;
        }
        case Op::BaryF:
        {
            const Ir3Glsl::Registers& registers = emitter.output->registers;
            const std::string value = "dmBary(dmPlane(" + ReadRaw(emitter, pc, inst.src[0], repeat) + "), " + registers.Full(inst.src[1].index) + ", " +
                                      registers.Full(inst.src[1].index + 1u) + ")";

            return FloatResult(inst, value, true);
        }
        default:
            break;
    }

    Reject(emitter, pc, "cat2 instruction");

    return "0u";
}

static std::string Cat3Value(Emitter& emitter, U32 pc, const Inst& inst, U32 repeat)
{
    const Op op = static_cast<Op>(inst.exec);
    const bool full = (inst.flags & Ir3::INST_FLAG_FULL) != 0u;
    const auto number = [&](U32 source) { return ReadFloat(emitter, pc, inst.src[source], repeat, full); };
    const auto integer = [&](U32 source, bool wide, IntClass kind) { return ReadInt(emitter, pc, inst.src[source], repeat, wide, kind); };
    const auto chosen = [&](U32 source) {
        std::string value = ReadRaw(emitter, pc, inst.src[source], repeat);

        if (!full) value = "(" + value + " & 0xffffu)";
        if ((inst.src[source].flags & Ir3::OPERAND_FLAG_NEG) != 0u) value = "(" + value + (full ? " ^ 0x80000000u)" : " ^ 0x8000u)");

        return value;
    };

    switch (op)
    {
        case Op::MadF32:
            return FloatResult(inst, "dmMad(" + number(0u) + ", " + number(1u) + ", " + number(2u) + ")", full);
        case Op::MadF16:
            return FloatResult(inst, "dmMad16(" + number(0u) + ", " + number(1u) + ", " + number(2u) + ")", full);
        case Op::MadU24:
            return "(" + integer(0u, true, IntClass::Plain) + " & 0xffffffu) * (" + integer(1u, true, IntClass::Plain) + " & 0xffffffu) + " +
                   integer(2u, true, IntClass::Plain);
        case Op::MadS24:
            return "dmMulS24(" + integer(0u, true, IntClass::Plain) + ", " + integer(1u, true, IntClass::Plain) + ") + " + integer(2u, true, IntClass::Plain);
        case Op::MadshM16:
            return "(((" + integer(0u, true, IntClass::Plain) + " & 0xffffu) * (" + integer(1u, true, IntClass::Plain) + " >> 16)) << 16) + " +
                   integer(2u, true, IntClass::Plain);
        case Op::MadshU16:
            return "(((" + integer(0u, true, IntClass::Plain) + " >> 16) * (" + integer(1u, true, IntClass::Plain) + " & 0xffffu)) << 16) + " +
                   integer(2u, true, IntClass::Plain);
        case Op::SelB16:
        case Op::SelB32:
            return IntResult(inst, "(" + integer(1u, full, IntClass::Plain) + " != 0u ? " + chosen(0u) + " : " + chosen(2u) + ")", full);
        case Op::SelS16:
        case Op::SelS32:
            return IntResult(inst, "(" + SignedOf(integer(1u, full, IntClass::AbsNeg), full) + " >= 0 ? " + chosen(0u) + " : " + chosen(2u) + ")", full);
        case Op::SelF16:
        case Op::SelF32:
            return IntResult(inst, "(" + number(1u) + " >= 0.0 ? " + chosen(0u) + " : " + chosen(2u) + ")", full);
        case Op::SadS16:
        case Op::SadS32:
            return IntResult(inst, "(" + integer(0u, full, IntClass::Plain) + " + " + integer(1u, full, IntClass::AbsNeg) + " + " +
                                       integer(2u, full, IntClass::Plain) + ")" + (full ? "" : " & 0xffffu"), full);
        case Op::Shrm:
        case Op::Shlm:
        case Op::Shrg:
        case Op::Shlg:
        case Op::Andg:
        {
            const std::string x = integer(0u, full, IntClass::Plain);
            const std::string y = integer(1u, full, IntClass::Plain);
            const std::string z = integer(2u, full, IntClass::Plain);
            const std::string shift = "(" + x + " & " + (full ? "31u" : "15u") + ")";
            std::string value;

            if (op == Op::Andg) value = "((" + y + " & " + x + ") | " + z + ")";
            else if (op == Op::Shrm) value = "((" + y + " >> " + shift + ") & " + z + ")";
            else if (op == Op::Shlm) value = "((" + y + " << " + shift + ") & " + z + ")";
            else if (op == Op::Shrg) value = "((" + y + " >> " + shift + ") | " + z + ")";
            else value = "((" + y + " << " + shift + ") | " + z + ")";

            return IntResult(inst, full ? value : value + " & 0xffffu", full);
        }
        default:
            break;
    }

    Reject(emitter, pc, "cat3 instruction");

    return "0u";
}

static std::string Cat4Value(Emitter& emitter, U32 pc, const Inst& inst, U32 repeat)
{
    const bool full = (inst.flags & Ir3::INST_FLAG_FULL) != 0u;
    const std::string x = ReadFloat(emitter, pc, inst.src[0], repeat, full);

    switch (static_cast<Op>(inst.exec))
    {
        case Op::Rcp: return FloatResult(inst, "1.0 / " + x, full);
        case Op::Rsq:
        case Op::Hrsq: return FloatResult(inst, "inversesqrt(" + x + ")", full);
        case Op::Log2:
        case Op::Hlog2: return FloatResult(inst, "log2(" + x + ")", full);
        case Op::Exp2:
        case Op::Hexp2: return FloatResult(inst, "exp2(" + x + ")", full);
        case Op::Sin: return FloatResult(inst, "sin(" + x + ")", full);
        case Op::Cos: return FloatResult(inst, "cos(" + x + ")", full);
        default: return FloatResult(inst, "sqrt(" + x + ")", full);
    }
}

static bool FloatType(U32 type)
{
    return type == Ir3Isa::TYPE_F16 || type == Ir3Isa::TYPE_F32;
}

static bool SignedType(U32 type)
{
    return type == Ir3Isa::TYPE_S16 || type == Ir3Isa::TYPE_S32;
}

static U32 TypeWidth(U32 type)
{
    if (type == Ir3Isa::TYPE_U8) return 8u;

    return Ir3Isa::TypeIsHalf(type) ? 16u : 32u;
}

static std::string ToHalf(Emitter& emitter, U32 pc, const std::string& value, U32 round)
{
    if (round == Ir3Isa::ROUND_EVEN) return "dmF2H(" + value + ")";
    if (round != Ir3Isa::ROUND_ZERO) Reject(emitter, pc, "conversion with a directed rounding mode");

    return "dmF2HZF(" + value + ")";
}

static std::string Convert(Emitter& emitter, U32 pc, const std::string& raw, const Inst& inst)
{
    const U32 source = inst.srcType;
    const U32 destination = inst.dstType;
    const bool saturated = (inst.flags & Ir3::INST_FLAG_SAT) != 0u;

    if (source == destination)
    {
        if (!saturated || !FloatType(source)) return raw;

        return source == Ir3Isa::TYPE_F32 ? "dmU(dmSat(dmF(" + raw + ")))" : "dmF2H(dmSat(dmH2F(" + raw + ")))";
    }

    if (FloatType(source))
    {
        std::string value = (source == Ir3Isa::TYPE_F32 ? "dmF(" : "dmH2F(") + raw + ")";

        if (FloatType(destination))
        {
            if (saturated) value = "dmSat(" + value + ")";

            return destination == Ir3Isa::TYPE_F16 ? ToHalf(emitter, pc, value, inst.round) : "dmU(" + value + ")";
        }

        static const char* const ROUNDINGS[4] = { "trunc(", "roundEven(", "ceil(", "floor(" };

        value = ROUNDINGS[inst.round & 3u] + value + ")";

        if (TypeWidth(destination) == 32u) return (SignedType(destination) ? "dmF2I(" : "dmF2U(") + value + ")";
        if (TypeWidth(destination) == 16u) return (SignedType(destination) ? "dmF2I16(" : "dmF2U16(") + value + ")";

        Reject(emitter, pc, "conversion to an 8-bit type");

        return "0u";
    }

    std::string value = raw;
    const bool negative = source == Ir3Isa::TYPE_U8 ? SignedType(destination) : SignedType(source);

    if (source == Ir3Isa::TYPE_U8) value = negative ? "uint(bitfieldExtract(int(" + raw + "), 0, 8))" : "(" + raw + " & 0xffu)";
    else if (TypeWidth(source) == 16u) value = negative ? "dmS16(" + raw + ")" : "(" + raw + " & 0xffffu)";

    if (FloatType(destination))
    {
        const std::string number = negative ? "float(int(" + value + "))" : "float(" + value + ")";

        return destination == Ir3Isa::TYPE_F16 ? ToHalf(emitter, pc, number, inst.round) : "dmU(" + number + ")";
    }

    if (saturated) Reject(emitter, pc, "saturated integer conversion");
    if (TypeWidth(destination) == 32u) return value;

    return "(" + value + (TypeWidth(destination) == 16u ? " & 0xffffu)" : " & 0xffu)");
}

// Todos os valores do (rptN) são calculados antes da primeira escrita: é o que LatchSources garante no intérprete, e sem
// sobreposição dá no mesmo.
template <typename F>
static void EmitRepeated(Emitter& emitter, U32 pc, const Inst& inst, F&& value)
{
    std::vector<std::string> results;

    for (U32 repeat = 0; repeat <= inst.repeat; ++repeat) results.push_back(value(repeat));

    if (inst.repeat != 0u)
    {
        for (std::string& result : results) result = Temporary(emitter, result);
    }

    for (U32 repeat = 0; repeat <= inst.repeat; ++repeat) Effect(emitter, WriteRaw(emitter, pc, inst.dst, repeat, results[repeat]));
}

static void EmitParallelMove(Emitter& emitter, U32 pc, const Inst& inst, const Instr& instr)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    const bool sourceHalf = Ir3Isa::TypeIsHalf(inst.srcType);
    const bool destinationHalf = Ir3Isa::TypeIsHalf(inst.dstType);
    const U32 count = instr.form == Ir3Isa::Form::Cat1Swz ? 2u : 4u;
    std::string values[4];

    for (U32 index = 0; index < count; ++index)
    {
        const U32 component = instr.form == Ir3Isa::Form::Cat1Sct ? instr.src[0].num + index : instr.src[index].num;

        values[index] = Temporary(emitter, Convert(emitter, pc, sourceHalf ? registers.Half(component) : registers.Full(component), inst));
    }

    for (U32 index = 0; index < count; ++index)
    {
        const U32 component = instr.form == Ir3Isa::Form::Cat1Gat ? instr.dsts[0].num + index : instr.dsts[index].num;

        Effect(emitter, destinationHalf ? registers.StoreHalf(component, values[index]) : registers.StoreFull(component, values[index]));
    }
}

static std::string Coordinate(Emitter& emitter, const Instr& instr, U32 source, U32 index)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    const U32 component = instr.src[source].num + index;

    return instr.full ? "dmF(" + registers.Full(component) + ")" : "dmH2F(" + registers.Half(component) + ")";
}

static std::string IntegerCoordinate(Emitter& emitter, const Instr& instr, U32 source, U32 index)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    const U32 component = instr.src[source].num + index;

    return instr.full ? "int(" + registers.Full(component) + ")" : "int(dmS16(" + registers.Half(component) + "))";
}

static void EmitTexture(Emitter& emitter, U32 pc, const Instr& instr)
{
    const Op op = instr.op;
    const bool gather = op == Op::Gather4r || op == Op::Gather4g || op == Op::Gather4b || op == Op::Gather4a;
    const bool fetch = op == Op::Isam || op == Op::Isaml;
    const bool resultHalf = Ir3Isa::TypeIsHalf(instr.type);

    if (op != Op::Sam && op != Op::Samb && op != Op::Saml && !gather && !fetch) return Reject(emitter, pc, "texture instruction");
    if (instr.src[0].kind != SrcKind::Gpr) return Reject(emitter, pc, "texture coordinates outside registers");
    if (instr.type != Ir3Isa::TYPE_F16 && instr.type != Ir3Isa::TYPE_F32) return Reject(emitter, pc, "integer texture result");
    if (fetch && instr.svFlag) return Reject(emitter, pc, "buffer texture fetch");

    U32 textureSlot = instr.tex;
    U32 samplerSlot = instr.samp;

    if (instr.s2enBindless)
    {
        const Ir3Msl::Binding* binding = Ir3Msl::FindBinding(*emitter.bindings, *emitter.program, pc);

        if (binding == nullptr) return Reject(emitter, pc, "indirect texture");

        textureSlot = binding->textureSlot;
        samplerSlot = binding->samplerSlot;
    }

    if (textureSlot >= Ir3Msl::BINDING_SLOTS || samplerSlot >= Ir3Msl::BINDING_SLOTS) return Reject(emitter, pc, "texture slot");

    const bool layered = instr.is3d || instr.isArray;
    const std::string slots = std::to_string(textureSlot) + "_" + std::to_string(samplerSlot) + "(";

    emitter.output->samplings.push_back({ textureSlot, samplerSlot, gather, fetch });
    const std::string name = "s" + std::to_string(emitter.temporaries++);

    if (fetch)
    {
        Line(emitter, "vec4 " + name + " = dmFetch" + std::to_string(textureSlot) + "(" + IntegerCoordinate(emitter, instr, 0u, 0u) + ", " +
                          IntegerCoordinate(emitter, instr, 0u, 1u) + ", " + (layered ? IntegerCoordinate(emitter, instr, 0u, 2u) : std::string("0")) + ", " +
                          (op == Op::Isaml && instr.src[1].kind == SrcKind::Gpr ? IntegerCoordinate(emitter, instr, 1u, 0u) : std::string("0")) + ");");
    }
    else
    {
        const std::string s = Coordinate(emitter, instr, 0u, 0u);
        const std::string t = Coordinate(emitter, instr, 0u, 1u);
        const std::string r = layered ? Coordinate(emitter, instr, 0u, 2u) : "0.0";
        const std::string a = instr.is3d && instr.isArray ? Coordinate(emitter, instr, 0u, 3u) : "0.0";
        const std::string extra = instr.src[1].kind == SrcKind::Gpr ? Coordinate(emitter, instr, 1u, 0u) : "0.0";
        const std::string position = s + ", " + t + ", " + r + ", " + a;

        if (gather)
        {
            Line(emitter, "vec4 " + name + " = dmGather" + slots + position + ", " +
                              std::to_string(static_cast<U32>(op) - static_cast<U32>(Op::Gather4r)) + ");");
        }
        else
        {
            std::string lod = op == Op::Saml ? extra : "dmLod(" + std::to_string(textureSlot) + ", " + s + ", " + t + ")";

            if (op == Op::Samb) lod += " + " + extra;

            Line(emitter, "vec4 " + name + " = dmSample" + slots + position + ", " + lod + ");");
        }
    }

    const Ir3Glsl::Registers& registers = emitter.output->registers;

    for (U32 component = 0; component < 4u; ++component)
    {
        if ((instr.wrmask & (1u << component)) == 0u) continue;

        const std::string value = name + "." + "xyzw"[component];
        const U32 target = instr.dst.num + component;

        Effect(emitter, resultHalf ? registers.StoreHalf(target, "dmF2HZ(" + value + ")") : registers.StoreFull(target, "dmU(" + value + ")"));
    }
}

static void EmitDerivative(Emitter& emitter, U32 pc, const Instr& instr)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    const bool resultHalf = Ir3Isa::TypeIsHalf(instr.type);
    const char* function = nullptr;

    if (instr.op == Op::Dsx) function = "dFdxCoarse(";
    if (instr.op == Op::Dsy) function = "dFdyCoarse(";
    if (instr.op == Op::Dsxpp1) function = "dFdxFine(";
    if (instr.op == Op::Dsypp1) function = "dFdyFine(";
    if (function == nullptr) return Reject(emitter, pc, "quad instruction");

    std::string values[4];

    for (U32 component = 0; component < 4u; ++component)
    {
        if ((instr.wrmask & (1u << component)) == 0u) continue;

        const std::string value = function + Coordinate(emitter, instr, 0u, component) + ")";

        values[component] = Temporary(emitter, resultHalf ? "dmF2H(" + value + ")" : "dmU(" + value + ")");
    }

    for (U32 component = 0; component < 4u; ++component)
    {
        if (values[component].empty()) continue;

        const U32 target = instr.dst.num + component;

        Effect(emitter, resultHalf ? registers.StoreHalf(target, values[component]) : registers.StoreFull(target, values[component]));
    }
}

static void EmitUbo(Emitter& emitter, U32 pc, const Instr& instr)
{
    const Ir3Glsl::Registers& registers = emitter.output->registers;
    U32 slot = 0u;

    if (!Ir3Msl::FindUbo(*emitter.bindings, instr, slot)) return Reject(emitter, pc, "indirect ubo");

    const std::string base = (instr.src[0].kind == SrcKind::Immed ? Uint(instr.src[0].imm) : registers.Full(instr.src[0].num)) + " * 16u + " +
                             Uint(static_cast<U32>(instr.offset) * 4u);
    const std::string address = Temporary(emitter, base);
    std::vector<std::string> values;

    for (U32 component = 0; component < instr.typeSize; ++component)
    {
        values.push_back(Temporary(emitter, "dmUbo(" + std::to_string(slot) + ", " + address + " + " + Uint(component * 4u) + ")"));
    }

    for (U32 component = 0; component < instr.typeSize; ++component) Effect(emitter, registers.StoreFull(instr.dst.num + component, values[component]));
}

static std::string BranchCondition(const Inst& inst)
{
    const auto bit = [&](U32 component, bool inverted) { return (inverted ? "!p" : "p") + std::to_string(component); };
    const std::string first = bit(inst.cond & 3u, (inst.flags & Ir3::INST_FLAG_INV1) != 0u);
    const std::string second = bit((inst.cond >> 2) & 3u, (inst.flags & Ir3::INST_FLAG_INV2) != 0u);
    const Op op = static_cast<Op>(inst.exec);

    if (op == Op::Brao) return "(" + first + " || " + second + ")";
    if (op == Op::Braa) return "(" + first + " && " + second + ")";

    return first;
}

static bool IsBranch(Op op)
{
    return op == Op::Jump || op == Op::Br || op == Op::Brao || op == Op::Braa || op == Op::Brac;
}

static void EmitInstruction(Emitter& emitter, U32 pc)
{
    const Inst& inst = emitter.program->code[pc];
    const Instr& instr = emitter.program->decoded[pc];
    const Op op = static_cast<Op>(inst.exec);

    switch (op)
    {
        case Op::Invalid:
            return Reject(emitter, pc, inst.reason != nullptr ? inst.reason : "invalid instruction");
        case Op::Nop:
        case Op::Tcinv:
        case Op::Fence:
        case Op::Sleep:
        case Op::Icinv:
        case Op::Dccln:
        case Op::Dcinv:
        case Op::Dcflu:
        case Op::Ccinv:
        case Op::Shpe:
            return;
        case Op::Kill:
            emitter.output->kills = true;
            return Effect(emitter, "if (" + BranchCondition(inst) + ") dmKilled = true;");
        case Op::Predt:
        case Op::Predf:
            Line(emitter, "pm = p0;");
            emitter.predication = op == Op::Predt ? 1u : 2u;
            return;
        case Op::Prede:
            emitter.predication = 0u;
            return;
        case Op::MovImmed:
        case Op::MovConst:
        case Op::MovGpr:
        case Op::MovRelgpr:
        case Op::MovRelconst:
            return EmitRepeated(emitter, pc, inst, [&](U32 repeat) { return Convert(emitter, pc, ReadRaw(emitter, pc, inst.src[0], repeat), inst); });
        case Op::Swz:
        case Op::Gat:
        case Op::Sct:
            return EmitParallelMove(emitter, pc, inst, instr);
        case Op::Ldc:
            return EmitUbo(emitter, pc, instr);
        case Op::Dsx:
        case Op::Dsy:
        case Op::Dsxpp1:
        case Op::Dsypp1:
            return EmitDerivative(emitter, pc, instr);
        default:
            break;
    }

    if (instr.cat == 2) return EmitRepeated(emitter, pc, inst, [&](U32 repeat) { return Cat2Value(emitter, pc, inst, repeat); });
    if (instr.cat == 3) return EmitRepeated(emitter, pc, inst, [&](U32 repeat) { return Cat3Value(emitter, pc, inst, repeat); });
    if (instr.cat == 4) return EmitRepeated(emitter, pc, inst, [&](U32 repeat) { return Cat4Value(emitter, pc, inst, repeat); });
    if (instr.cat == 5) return EmitTexture(emitter, pc, instr);

    Reject(emitter, pc, "unsupported instruction");
}

static void NoteSource(Ir3Glsl::Registers& registers, const Src& source, U32 count)
{
    if (source.kind == SrcKind::RelGpr) registers.UseAll();
    if (source.kind != SrcKind::Gpr) return;

    const U32 gpr = source.num >> 2;

    if (gpr == Ir3Isa::REG_A0 || gpr == Ir3Isa::REG_P0) return;

    for (U32 index = 0; index < count; ++index) registers.Use(source.num + index, source.half);
}

// Quem é lido e escrito como registrador inteiro ou meio, para escolher onde cada um mora.
static void NoteRegisters(const Ir3::Program& program, U32 pc, Ir3Glsl::Registers& registers)
{
    const Inst& inst = program.code[pc];
    const Instr& instr = program.decoded[pc];

    if (instr.cat >= 1 && instr.cat <= 4 && static_cast<Op>(inst.exec) != Op::Swz && static_cast<Op>(inst.exec) != Op::Gat &&
        static_cast<Op>(inst.exec) != Op::Sct)
    {
        const bool interpolated = static_cast<Op>(inst.exec) == Op::BaryF;
        const Operand* const operands[4] = { &inst.dst, &inst.src[0], &inst.src[1], &inst.src[2] };

        for (U32 index = 0; index < 4u; ++index)
        {
            const Operand& operand = *operands[index];
            const bool moves = index == 0u || (operand.flags & Ir3::OPERAND_FLAG_INC) != 0u;

            if (operand.kind == Ir3::OPERAND_REL_FULL || operand.kind == Ir3::OPERAND_REL_HALF) registers.UseAll();
            if (operand.kind != Ir3::OPERAND_FULL && operand.kind != Ir3::OPERAND_HALF) continue;

            for (U32 repeat = 0; repeat <= (moves ? inst.repeat : 0u); ++repeat) registers.Use(operand.index + repeat, operand.kind == Ir3::OPERAND_HALF);
            if (interpolated && index == 2u) registers.Use(operand.index + 1u, false);
        }

        return;
    }

    if (instr.cat == 1)
    {
        for (U32 index = 0; index < 4u; ++index)
        {
            Src source = instr.src[index];
            Src destination = instr.dsts[index];

            source.half = Ir3Isa::TypeIsHalf(inst.srcType);
            destination.half = Ir3Isa::TypeIsHalf(inst.dstType);
            NoteSource(registers, source, instr.form == Ir3Isa::Form::Cat1Sct && index == 0u ? 4u : 1u);
            NoteSource(registers, destination, instr.form == Ir3Isa::Form::Cat1Gat && index == 0u ? 4u : 1u);
        }

        return;
    }

    if (instr.cat == 5)
    {
        const bool derivative = instr.op == Op::Dsx || instr.op == Op::Dsy || instr.op == Op::Dsxpp1 || instr.op == Op::Dsypp1;
        Src source = instr.src[0];
        Src extra = instr.src[1];
        const U32 coordinates = instr.is3d && instr.isArray ? 4u : (instr.is3d || instr.isArray ? 3u : 2u);

        source.half = !instr.full;
        extra.half = !instr.full;
        NoteSource(registers, source, derivative ? 4u : coordinates);
        NoteSource(registers, extra, 1u);

        for (U32 component = 0; component < 4u; ++component)
        {
            if ((instr.wrmask & (1u << component)) != 0u) registers.Use(instr.dst.num + component, Ir3Isa::TypeIsHalf(instr.type));
        }

        return;
    }

    if (instr.op == Op::Ldc)
    {
        NoteSource(registers, instr.src[0], 1u);
        for (U32 component = 0; component < instr.typeSize; ++component) registers.Use(instr.dst.num + component, false);
    }
}

namespace
{
struct Flow
{
    std::vector<bool> reached;
    std::vector<bool> leader;
    U32 entry;
    bool loops;
    U32 failedPc;
    const char* reason;
};
}

// Só o que o programa alcança é traduzido: depois do "end" vêm instruções de enchimento.
static bool FollowFlow(const Ir3::Program& program, bool skipPreamble, Flow& flow)
{
    const U32 count = static_cast<U32>(program.code.size());
    std::vector<U32> pending;

    flow.reached.assign(count, false);
    flow.leader.assign(count, false);
    flow.entry = 0u;
    flow.loops = false;
    flow.failedPc = 0u;
    flow.reason = nullptr;

    const auto fail = [&](U32 pc, const char* reason) {
        flow.failedPc = pc;
        flow.reason = reason;

        return false;
    };

    for (U32 pc = 0; pc < count; ++pc)
    {
        if (static_cast<Op>(program.code[pc].exec) != Op::Shps) continue;
        if (!skipPreamble) return fail(pc, "preamble that only the CPU can run");

        flow.entry = pc == 0u ? program.code[pc].target : 0u;
        break;
    }

    if (count == 0u || flow.entry >= count) return fail(0u, "empty program");

    pending.push_back(flow.entry);

    while (!pending.empty())
    {
        U32 pc = pending.back();

        pending.pop_back();
        flow.leader[pc] = true;

        while (!flow.reached[pc])
        {
            const Inst& inst = program.code[pc];
            Op op = static_cast<Op>(inst.exec);

            flow.reached[pc] = true;

            if (op == Op::Shps) op = Op::Jump;

            if (IsBranch(op))
            {
                if (inst.target >= count) return fail(pc, "branch target outside the shader");
                if (inst.target <= pc) flow.loops = true;

                pending.push_back(inst.target);
                flow.leader[inst.target] = true;

                if (op == Op::Jump) break;
                if (pc + 1u < count) flow.leader[pc + 1u] = true;
            }

            if (op == Op::End) break;
            if (++pc >= count) return fail(pc, "execution runs past the end of the shader");
        }
    }

    return true;
}

Ir3Glsl::Reach Ir3Glsl::Examine(const Ir3::Program& program, const Ir3Msl::Bindings& bindings)
{
    Flow flow;
    Reach reach = { program.mergedRegs ? 0x9E3779B97F4A7C15ull : 0xCBF29CE484222325ull, 0u };

    static_cast<void>(FollowFlow(program, true, flow));

    for (U32 pc = 0; pc < flow.reached.size(); ++pc)
    {
        const Instr& instr = program.decoded[pc];

        if (flow.reached[pc])
        {
            reach.key = (reach.key ^ pc) * 0x100000001B3ull;
            reach.key = (reach.key ^ instr.raw) * 0x9FB21C651E98DF25ull;
            reach.key ^= reach.key >> 32;
        }

        if (!flow.reached[pc] || instr.cat != 5 || instr.op == Op::Dsx || instr.op == Op::Dsy || instr.op == Op::Dsxpp1 || instr.op == Op::Dsypp1) continue;

        U32 slot = instr.tex;

        if (instr.s2enBindless)
        {
            const Ir3Msl::Binding* binding = Ir3Msl::FindBinding(bindings, program, pc);

            if (binding == nullptr) continue;

            slot = binding->textureSlot;
        }

        if (slot < Ir3Msl::BINDING_SLOTS && instr.op != Op::Tcinv) reach.textures |= 1u << slot;
    }

    return reach;
}

bool Ir3Glsl::Translate(const Ir3::Program& program, const Ir3Msl::Bindings& bindings, const Options& options, Output& output)
{
    const U32 count = static_cast<U32>(program.code.size());
    Flow flow;

    output.body.clear();
    output.samplings.clear();
    output.kills = false;
    output.loops = false;
    output.failedPc = 0u;
    output.reason = nullptr;
    output.registers.Reset(program.mergedRegs);

    Emitter emitter = { &program, &bindings, &output, 0u, 0u };

    if (!FollowFlow(program, options.skipPreamble, flow))
    {
        Reject(emitter, flow.failedPc, flow.reason);

        return false;
    }

    const std::vector<bool>& reached = flow.reached;
    const std::vector<bool>& leader = flow.leader;
    const U32 entry = flow.entry;

    output.loops = flow.loops;

    for (U32 pc = 0; pc < count; ++pc)
    {
        if (reached[pc]) NoteRegisters(program, pc, output.registers);
    }

    for (U32 index = 0; index < options.interfaceCount; ++index)
    {
        const Interface& entryPoint = options.interfaces[index];

        for (U32 component = 0; component < entryPoint.count; ++component) output.registers.Use(entryPoint.regid + component, entryPoint.half);
    }

    U32 blocks = 0u;

    for (U32 pc = 0; pc < count; ++pc) blocks += reached[pc] && leader[pc] ? 1u : 0u;

    const bool branches = blocks > 1u;

    if (branches) Line(emitter, "uint pc = " + Uint(entry) + ";");
    if (output.loops) Line(emitter, "for (int guard = 0; guard < 65536 && pc != 0xffffffffu; ++guard) {");

    bool open = false;

    for (U32 pc = 0; pc < count && output.reason == nullptr; ++pc)
    {
        if (!reached[pc]) continue;

        if (branches && leader[pc])
        {
            if (open) Line(emitter, "pc = " + Uint(pc) + "; }");

            Line(emitter, "if (pc == " + Uint(pc) + ") {");
            open = true;
        }

        const Inst& inst = program.code[pc];
        const Op op = static_cast<Op>(inst.exec);

        if (op == Op::End || op == Op::Shps || IsBranch(op))
        {
            if (!branches) break;

            if (op == Op::End) Line(emitter, "pc = 0xffffffffu; }");
            else if (op == Op::Jump || op == Op::Shps) Line(emitter, "pc = " + Uint(inst.target) + "; }");
            else if (op == Op::Brac)
            {
                Line(emitter, "pc = ((dmBoolean >> " + Uint(program.decoded[pc].index & 31u) + ") & 1u) != 0u ? " + Uint(inst.target) + " : " +
                                  Uint(pc + 1u) + "; }");
            }
            else Line(emitter, "pc = " + BranchCondition(inst) + " ? " + Uint(inst.target) + " : " + Uint(pc + 1u) + "; }");

            open = false;

            continue;
        }

        EmitInstruction(emitter, pc);
    }

    if (open) Line(emitter, "}");
    if (output.loops) Line(emitter, "}");

    return output.reason == nullptr;
}
