#include "Arm32Internal.hpp"
#include "Interpreter.hpp"

#include <bit>
#include <cmath>

// Advanced SIMD data processing that Arm32Neon.cpp does not implement itself. The A64 instruction set carries the same
// operations with nearly the same encoding, so each one is rewritten as its A64 equivalent on V0 (destination), V1 and V2
// and run by the AArch64 interpreter. A32 Advanced SIMD always uses the standard FPSCR value: results that are NaN become the
// default NaN and denormal singles are flushed to zero, which is applied here around the operation.

static constexpr Types::U32 SOURCES = (2u << 16) | (1u << 5);
static constexpr Types::U32 QUAD = 1u << 30;
static constexpr Types::U32 DEFAULT_NAN = 0x7FC00000u;

static CpuState::Vector ReadVector(const Arm32::State& state, Types::U32 reg, bool quad)
{
    CpuState::Vector value;
    value.lo = state.d[reg];
    value.hi = quad ? state.d[reg + 1u] : 0;

    return value;
}

static void WriteVector(Arm32::State& state, Types::U32 reg, bool quad, const CpuState::Vector& value)
{
    state.d[reg] = value.lo;
    if (quad) state.d[reg + 1u] = value.hi;
}

static Types::U64 StandardSingles(Types::U64 value, bool result)
{
    Types::U64 output = 0;

    for (Types::U32 shift = 0; shift < 64; shift += 32)
    {
        Types::U32 bits = static_cast<Types::U32>(value >> shift);

        if ((bits & 0x7F800000u) == 0) bits &= 0x80000000u;
        if (result && (bits & 0x7FFFFFFFu) > 0x7F800000u) bits = DEFAULT_NAN;

        output |= Types::U64(bits) << shift;
    }

    return output;
}

static CpuState::Vector StandardSingles(CpuState::Vector value, bool result)
{
    value.lo = StandardSingles(value.lo, result);
    value.hi = StandardSingles(value.hi, result);

    return value;
}

static bool Run(Arm32Internal::Context& context, Types::U32 raw, const CpuState::Vector& destination, const CpuState::Vector& left,
                const CpuState::Vector& right, CpuState::Vector& result)
{
    CpuState::Vector* v = context.core.v;
    const CpuState::Vector saved[3] = {v[0], v[1], v[2]};

    v[0] = destination;
    v[1] = left;
    v[2] = right;

    const bool done = Interpreter::ExecuteVector(context.core, raw);

    result = v[0];
    v[0] = saved[0];
    v[1] = saved[1];
    v[2] = saved[2];

    return done;
}

// 64-bit elements only exist as .2d in A64, so a doubleword operation on them runs as a quadword one and drops the top half.
static bool RunThreeSame(Arm32Internal::Context& context, Types::U32 vd, const CpuState::Vector& left, const CpuState::Vector& right,
                         bool quad, Types::U32 raw, bool floating)
{
    auto& state = context.state;
    CpuState::Vector destination = ReadVector(state, vd, quad);
    CpuState::Vector result;

    if (floating) destination = StandardSingles(destination, false);
    if (!Run(context, raw | SOURCES | (quad ? QUAD : 0u), destination, floating ? StandardSingles(left, false) : left,
             floating ? StandardSingles(right, false) : right, result)) return false;

    WriteVector(state, vd, quad, floating ? StandardSingles(result, true) : result);

    return true;
}

static float StandardSingle(float value)
{
    if (std::isnan(value)) return std::bit_cast<float>(DEFAULT_NAN);
    if (std::fpclassify(value) == FP_SUBNORMAL) return std::copysign(0.0F, value);

    return value;
}

// VRECPS and VRSQRTS round the product before the subtraction, unlike their fused A64 counterparts.
static bool ReciprocalStep(Arm32Internal::Context& context, Types::U32 vd, Types::U32 vn, Types::U32 vm, bool quad, bool squareRoot)
{
    auto& state = context.state;
    Types::U64 output[2] = {};

    for (Types::U32 index = 0; index < (quad ? 2u : 1u); ++index)
    {
        for (Types::U32 shift = 0; shift < 64; shift += 32)
        {
            const float left = StandardSingle(std::bit_cast<float>(static_cast<Types::U32>(state.d[vn + index] >> shift)));
            const float right = StandardSingle(std::bit_cast<float>(static_cast<Types::U32>(state.d[vm + index] >> shift)));
            const bool special = (std::isinf(left) && right == 0.0F) || (left == 0.0F && std::isinf(right));
            volatile float product = StandardSingle(left * right);
            volatile float difference = StandardSingle((squareRoot ? 3.0F : 2.0F) - product);
            float value = squareRoot ? difference * 0.5F : difference;

            if (special) value = squareRoot ? 1.5F : 2.0F;

            output[index] |= Types::U64(std::bit_cast<Types::U32>(StandardSingle(value))) << shift;
        }
    }

    state.d[vd] = output[0];
    if (quad) state.d[vd + 1u] = output[1];

    return true;
}

static bool ThreeSame(Arm32Internal::Context& context, Types::U32 instruction, Types::U32 vd, Types::U32 vn, Types::U32 vm)
{
    const bool quad = (instruction & 64u) != 0;
    const Types::U32 unsignedBit = (instruction >> 24) & 1u;
    const Types::U32 size = (instruction >> 20) & 3u;
    const Types::U32 opcode = ((instruction >> 7) & 0x1Eu) | ((instruction >> 4) & 1u);
    const Types::U32 fields = (unsignedBit << 29) | (size << 22);

    if (quad && ((vd | vn | vm) & 1u) != 0) return false;

    const CpuState::Vector left = ReadVector(context.state, vn, quad);
    const CpuState::Vector right = ReadVector(context.state, vm, quad);
    const Types::U32 wide = (size == 3u) ? QUAD : 0u;

    if (unsignedBit != 0 && (opcode == 0x17u || opcode == 0x19u))
    {
        if (size == 0 || size == 3u) return false;
        return RunThreeSame(context, vd, left, right, quad, ((opcode == 0x17u) ? 0x2E008400u : 0x2E008C00u) | (size << 22), false);
    }

    if (opcode < 0x18u)
    {
        if (opcode == 3u) return false;

        // The register shifts name the value in Vm and the amount in Vn, the other way round from A64.
        const bool shift = opcode >= 8u && opcode <= 11u;

        return RunThreeSame(context, vd, shift ? right : left, shift ? left : right, quad, 0x0E200400u | wide | fields | (opcode << 11), false);
    }

    if ((size & 1u) != 0) return false;

    const bool alternate = size != 0;

    if (opcode == 0x1Fu && unsignedBit == 0) return ReciprocalStep(context, vd, vn, vm, quad, alternate);
    if (opcode == 0x1Fu) return RunThreeSame(context, vd, left, right, quad, 0x0E20C400u | (size << 22), true);
    if ((opcode == 0x1Au && unsignedBit != 0) || opcode == 0x1Eu)
    {
        const bool pairwise = unsignedBit != 0 && (opcode == 0x1Eu || !alternate);

        if (quad && pairwise) return false;
        return RunThreeSame(context, vd, left, right, quad, 0x0E200400u | fields | (opcode << 11), true);
    }

    return false;
}

static bool ShiftImmediate(Arm32Internal::Context& context, Types::U32 instruction, Types::U32 vd, Types::U32 vm)
{
    auto& state = context.state;
    const bool quad = (instruction & 64u) != 0;
    const Types::U32 unsignedBit = (instruction >> 24) & 1u;
    const Types::U32 amount = ((instruction >> 16) & 0x3Fu) | ((instruction >> 1) & 0x40u);
    const Types::U32 op = (instruction >> 8) & 15u;
    const Types::U32 fields = 0x0F000400u | (unsignedBit << 29) | (amount << 16) | (1u << 5);
    CpuState::Vector result;

    if (op <= 7u || op >= 14u)
    {
        const bool floating = op >= 14u;

        if (quad && ((vd | vm) & 1u) != 0) return false;
        if (floating && (amount & 0x60u) != 0x20u) return false;

        CpuState::Vector source = ReadVector(state, vm, quad);
        const Types::U32 opcode = floating ? ((op == 14u) ? 0x1Cu : 0x1Fu) : (op << 1);

        if (op == 15u) source = StandardSingles(source, false);
        if (!Run(context, fields | (opcode << 11) | ((quad || (amount & 0x40u) != 0) ? QUAD : 0u), ReadVector(state, vd, quad), source,
                 source, result)) return false;

        WriteVector(state, vd, quad, (op == 14u) ? StandardSingles(result, true) : result);
        return true;
    }

    if ((amount & 0x40u) != 0) return false;

    if (op == 8u || op == 9u)
    {
        if ((vm & 1u) != 0) return false;

        const CpuState::Vector source = ReadVector(state, vm, true);

        if (!Run(context, fields | (((op << 1) | (quad ? 1u : 0u)) << 11), source, source, source, result)) return false;

        WriteVector(state, vd, false, result);
        return true;
    }

    if (op != 10u || quad || (vd & 1u) != 0) return false;

    const CpuState::Vector source = ReadVector(state, vm, false);

    if (!Run(context, fields | (0x14u << 11), source, source, source, result)) return false;

    WriteVector(state, vd, true, result);
    return true;
}

static bool LongOperation(Arm32Internal::Context& context, Types::U32 vd, const CpuState::Vector& left, const CpuState::Vector& right,
                          Types::U32 unsignedBit, Types::U32 size, Types::U32 op, bool wideDestination)
{
    CpuState::Vector result;

    if (wideDestination && (vd & 1u) != 0) return false;
    if (!Run(context, 0x0E200000u | (unsignedBit << 29) | (size << 22) | (op << 12) | SOURCES,
             ReadVector(context.state, vd, wideDestination), left, right, result)) return false;

    WriteVector(context.state, vd, wideDestination, result);

    return true;
}

static bool ThreeDifferent(Arm32Internal::Context& context, Types::U32 instruction, Types::U32 vd, Types::U32 vn, Types::U32 vm)
{
    const Types::U32 op = (instruction >> 8) & 15u;
    const bool narrowing = op == 4u || op == 6u;
    const bool wideLeft = narrowing || op == 1u || op == 3u;

    if ((wideLeft && (vn & 1u) != 0) || (narrowing && (vm & 1u) != 0)) return false;

    return LongOperation(context, vd, ReadVector(context.state, vn, wideLeft), ReadVector(context.state, vm, narrowing),
                         (instruction >> 24) & 1u, (instruction >> 20) & 3u, op, !narrowing);
}

static bool ByScalar(Arm32Internal::Context& context, Types::U32 instruction, Types::U32 vd, Types::U32 vn)
{
    auto& state = context.state;
    const Types::U32 flag = (instruction >> 24) & 1u;
    const Types::U32 size = (instruction >> 20) & 3u;
    const Types::U32 op = (instruction >> 8) & 15u;

    if (size == 0) return false;

    const Types::U32 high = (instruction >> 5) & 1u;
    const Types::U32 reg = (size == 1u) ? (instruction & 7u) : (instruction & 15u);
    const Types::U32 index = (size == 1u) ? ((high << 1) | ((instruction >> 3) & 1u)) : high;
    CpuState::Vector element;

    if (size == 1u) element.lo = ((state.d[reg] >> (index * 16u)) & 0xFFFFu) * 0x0001000100010001ull;
    else element.lo = ((state.d[reg] >> (index * 32u)) & 0xFFFFFFFFu) * 0x0000000100000001ull;

    element.hi = element.lo;

    if (op == 2u || op == 3u || op == 6u || op == 7u || op == 10u || op == 11u)
    {
        static constexpr Types::U8 LONG_OPS[12] = {0, 0, 8, 9, 0, 0, 10, 11, 0, 0, 12, 13};

        if ((op & 1u) != 0 && flag != 0) return false;

        CpuState::Vector low = element;
        low.hi = 0;

        return LongOperation(context, vd, ReadVector(state, vn, false), low, flag, size, LONG_OPS[op], true);
    }

    const bool quad = flag != 0;
    Types::U32 raw = 0;

    if (op == 0u) raw = 0x0E209400u;
    if (op == 4u) raw = 0x2E209400u;
    if (op == 8u) raw = 0x0E209C00u;
    if (op == 12u) raw = 0x0E20B400u;
    if (op == 13u) raw = 0x2E20B400u;
    if (op == 14u) raw = 0x2E008400u;
    if (op == 15u) raw = 0x2E008C00u;
    if (raw == 0 || (quad && ((vd | vn) & 1u) != 0)) return false;

    return RunThreeSame(context, vd, ReadVector(state, vn, quad), element, quad, raw | (size << 22), false);
}

static bool TwoRegisters(Arm32Internal::Context& context, Types::U32 instruction, Types::U32 vd, Types::U32 vm)
{
    auto& state = context.state;
    const bool quad = (instruction & 64u) != 0;
    const Types::U32 size = (instruction >> 18) & 3u;
    const Types::U32 group = (instruction >> 16) & 3u;
    const Types::U32 op = (instruction >> 7) & 15u;
    CpuState::Vector result;
    Types::U32 raw = 0;
    bool floatInput = false;
    bool floatOutput = false;

    if (group == 0u)
    {
        if (size == 3u) return false;
        if (op == 8u) raw = 0x0E204800u;
        if (op == 14u) raw = 0x0E207800u;
        if (op == 15u) raw = 0x2E207800u;
        if (raw != 0) raw |= size << 22;
    }

    if (group == 2u && size == 1u && (op == 12u || op == 14u))
    {
        const bool widen = op == 14u;

        if (quad || ((widen ? vd : vm) & 1u) != 0) return false;

        CpuState::Vector source = ReadVector(state, vm, !widen);

        if (!widen) source = StandardSingles(source, false);
        if (!Run(context, (widen ? 0x0E217800u : 0x0E216800u) | (1u << 5), source, source, source, result)) return false;

        if (widen) result = StandardSingles(result, true);
        for (Types::U32 shift = 0; !widen && shift < 64; shift += 16)
        {
            if (((result.lo >> shift) & 0x7FFFu) > 0x7C00u) result.lo = (result.lo & ~(0xFFFFull << shift)) | (0x7E00ull << shift);
        }

        WriteVector(state, vd, widen, result);
        return true;
    }

    if (group == 2u && size == 2u && op >= 8u)
    {
        static constexpr Types::U32 ROUND[8] = {0x0E218800u, 0x2E219800u, 0x2E218800u, 0x0EA19800u, 0, 0x0E219800u, 0, 0x0EA18800u};

        raw = ROUND[op - 8u];
        floatInput = floatOutput = true;
    }

    if (group == 3u && size == 2u)
    {
        static constexpr Types::U32 CONVERT[12] = {0x0E21C800u, 0x2E21C800u, 0x0E21A800u, 0x2E21A800u, 0x0EA1A800u, 0x2EA1A800u,
                                                   0x0E21B800u, 0x2E21B800u, 0x0EA1C800u, 0x2EA1C800u, 0x0EA1D800u, 0x2EA1D800u};

        if (op >= 12u) return false;

        raw = CONVERT[op];
        floatInput = op < 8u || op >= 10u;
        floatOutput = op >= 10u;
    }

    if (raw == 0 || (quad && ((vd | vm) & 1u) != 0)) return false;

    CpuState::Vector source = ReadVector(state, vm, quad);

    if (floatInput) source = StandardSingles(source, false);
    if (!Run(context, raw | (1u << 5) | (quad ? QUAD : 0u), source, source, source, result)) return false;

    WriteVector(state, vd, quad, floatOutput ? StandardSingles(result, true) : result);

    return true;
}

bool Arm32Internal::ExecuteNeonBridge(Arm32Internal::Context& context, Types::U32 instruction)
{
    if ((instruction & 0xFE000000u) != 0xF2000000u) return false;

    const Types::U32 vd = ((instruction >> 12) & 15u) | ((instruction >> 18) & 16u);
    const Types::U32 vn = ((instruction >> 16) & 15u) | ((instruction >> 3) & 16u);
    const Types::U32 vm = (instruction & 15u) | ((instruction >> 1) & 16u);

    if ((instruction & 0x00800000u) == 0) return ThreeSame(context, instruction, vd, vn, vm);

    if ((instruction & 0x10u) != 0)
    {
        if ((instruction & 0x00380080u) != 0) return ShiftImmediate(context, instruction, vd, vm);
        if ((instruction & 0x00000F20u) != 0x00000F00u) return false;

        // VMOV.F32 immediate, the one modified immediate the direct path leaves out.
        const Types::U32 value = ((instruction >> 17) & 0x80u) | ((instruction >> 12) & 0x70u) | (instruction & 15u);
        const Types::U32 single = ((value & 0x80u) << 24) | ((value & 0x40u) != 0 ? 0x3E000000u : 0x40000000u) | ((value & 0x3Fu) << 19);
        const bool quad = (instruction & 64u) != 0;

        if (quad && (vd & 1u) != 0) return false;

        CpuState::Vector result;
        result.lo = result.hi = single * 0x0000000100000001ull;
        WriteVector(context.state, vd, quad, result);
        return true;
    }

    if ((instruction & 0x00300000u) == 0x00300000u)
    {
        if ((instruction & 0x01000800u) != 0x01000000u) return false;
        return TwoRegisters(context, instruction, vd, vm);
    }

    if ((instruction & 64u) != 0) return ByScalar(context, instruction, vd, vn);

    return ThreeDifferent(context, instruction, vd, vn, vm);
}
