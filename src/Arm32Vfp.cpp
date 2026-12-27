#include "Arm32Internal.hpp"

#include <bit>
#include <cfenv>
#include <cmath>
#include <limits>
#include <algorithm>

#pragma STDC FENV_ACCESS ON

static Types::U32 SingleBits(const Arm32::State& state, Types::U32 index)
{
    return static_cast<Types::U32>(state.d[index / 2] >> ((index & 1) * 32));
}

static void SetSingle(Arm32::State& state, Types::U32 index, Types::U32 value)
{
    const Types::U32 shift = (index & 1) * 32;
    state.d[index / 2] = (state.d[index / 2] & ~(0xFFFFFFFFULL << shift)) | (Types::U64(value) << shift);
}

static double ReadFloat(Arm32::State& state, Types::U32 index, bool wide)
{
    double value = wide ? std::bit_cast<double>(state.d[index]) : std::bit_cast<float>(SingleBits(state, index));
    if ((state.fpscr & (1U << 24)) && (wide ? std::fpclassify(value) : std::fpclassify(static_cast<float>(value))) == FP_SUBNORMAL)
    {
        state.fpscr |= 128;
        value = std::copysign(0.0, value);
    }
    return value;
}

static void WriteFloat(Arm32::State& state, Types::U32 index, bool wide, double value)
{
    if (wide)
    {
        if ((state.fpscr & (1U << 24)) && std::fpclassify(value) == FP_SUBNORMAL)
        {
            state.fpscr |= 8;
            value = std::copysign(0.0, value);
        }
        state.d[index] = std::isnan(value) && (state.fpscr & (1U << 25)) ? 0x7FF8000000000000ULL : std::bit_cast<Types::U64>(value);
    }
    else
    {
        float rounded = static_cast<float>(value);
        if ((state.fpscr & (1U << 24)) && std::fpclassify(rounded) == FP_SUBNORMAL)
        {
            state.fpscr |= 8;
            rounded = std::copysign(0.0F, rounded);
        }
        SetSingle(state, index, std::isnan(rounded) && (state.fpscr & (1U << 25)) ? 0x7FC00000 : std::bit_cast<Types::U32>(rounded));
    }
}

// x86 gives an invalid operation the negative default NaN; the Arm one is positive. A NaN operand is propagated instead.
static double InvalidResult(double value, bool operandNan)
{
    return std::isnan(value) && !operandNan ? std::numeric_limits<double>::quiet_NaN() : value;
}

static double HalfToValue(Types::U32 half)
{
    const Types::U32 exponent = (half >> 10) & 31, fraction = half & 1023;
    const double sign = half & 0x8000 ? -1.0 : 1.0;
    if (exponent == 31)
    {
        if (!fraction) return sign * std::numeric_limits<double>::infinity();
        return std::bit_cast<double>((Types::U64(half & 0x8000) << 48) | 0x7FF8000000000000ULL | (Types::U64(fraction) << 42));
    }
    return sign * (exponent ? std::ldexp(1024.0 + fraction, static_cast<int>(exponent) - 25) : std::ldexp(static_cast<double>(fraction), -24));
}

// Rounds in the current host mode.
static Types::U32 ValueToHalf(double value)
{
    const Types::U64 raw = std::bit_cast<Types::U64>(value);
    const Types::U32 sign = static_cast<Types::U32>(raw >> 48) & 0x8000;
    if (std::isnan(value)) return sign | 0x7E00 | (static_cast<Types::U32>(raw >> 42) & 0x3FF);
    if (std::isinf(value)) return sign | 0x7C00;
    if (value == 0) return sign;
    const int exponent = std::max(std::ilogb(value), -14);
    const double scaled = std::nearbyint(std::ldexp(value, 10 - exponent));
    const Types::U32 magnitude = static_cast<Types::U32>(std::fabs(scaled));
    const Types::U32 half = (static_cast<Types::U32>(exponent + 14) << 10) + magnitude;
    if (half < 0x7C00) return sign | half;
    const int mode = std::fegetround();
    const bool towardZero = mode == FE_TOWARDZERO || (mode == FE_UPWARD && sign) || (mode == FE_DOWNWARD && !sign);
    return sign | (towardZero ? 0x7BFF : 0x7C00);
}

bool Arm32Internal::ExecuteVfp(Arm32Internal::Context& context, Types::U32 instruction)
{
    if ((instruction & 0x0F000E10) != 0x0E000A00) return false;
    auto& state = context.state;
    const bool wide = instruction & 0x100;
    const Types::U32 rd = (instruction >> 12) & 15;
    const Types::U32 rn = (instruction >> 16) & 15;
    const Types::U32 rm = instruction & 15;
    const Types::U32 vd = wide ? rd | ((instruction >> 18) & 16) : rd * 2 + ((instruction >> 22) & 1);
    const Types::U32 vn = wide ? rn | ((instruction >> 3) & 16) : rn * 2 + ((instruction >> 7) & 1);
    const Types::U32 vm = wide ? rm | ((instruction >> 1) & 16) : rm * 2 + ((instruction >> 5) & 1);
    if ((instruction & 0xFF800E50) == 0xFE000A00)
    {
        const Types::U32 condition = (instruction >> 20) & 3;
        const bool zero = state.cpsr & 0x40000000;
        const bool overflow = state.cpsr & 0x10000000;
        const bool equalSigns = ((state.cpsr >> 31) & 1) == ((state.cpsr >> 28) & 1);
        const bool selectFirst = condition == 0 ? zero : condition == 1 ? overflow : condition == 2 ? equalSigns : equalSigns && !zero;
        const Types::U32 source = selectFirst ? vn : vm;
        if (wide) state.d[vd] = state.d[source];
        else SetSingle(state, vd, SingleBits(state, source));
        return true;
    }
    if ((instruction & 0xFFB00E10) == 0xFE800A00)
    {
        const bool minimum = instruction & 0x40;
        const bool leftSignaling = wide ? (state.d[vn] & 0x7FF8000000000000ULL) == 0x7FF0000000000000ULL && (state.d[vn] << 12)
                                        : (SingleBits(state, vn) & 0x7FC00000U) == 0x7F800000U && (SingleBits(state, vn) << 9);
        const bool rightSignaling = wide ? (state.d[vm] & 0x7FF8000000000000ULL) == 0x7FF0000000000000ULL && (state.d[vm] << 12)
                                         : (SingleBits(state, vm) & 0x7FC00000U) == 0x7F800000U && (SingleBits(state, vm) << 9);
        const double left = ReadFloat(state, vn, wide);
        const double right = ReadFloat(state, vm, wide);
        double result = left;
        if (leftSignaling || rightSignaling)
        {
            state.fpscr |= 1;
            result = (leftSignaling ? left : right) + 0.0;
        }
        else if (std::isnan(left) && std::isnan(right)) result = left;
        else if (std::isnan(left)) result = right;
        else if (std::isnan(right)) result = left;
        else if (left == right) result = std::signbit(left) == minimum ? left : right;
        else result = (left < right) == minimum ? left : right;
        WriteFloat(state, vd, wide, result);
        return true;
    }
    const Types::U32 op = instruction & 0x0FB00040;
    if (op == 0x0EB00000)
    {
        const Types::U32 immediate = (rn << 4) | rm;
        const Types::U32 bit = (immediate >> 6) & 1;
        const Types::U32 bits = ((immediate & 128) << 24) | ((!bit) << 30) | ((bit ? 31U : 0U) << 25) |
                               ((immediate & 63) << 19);
        WriteFloat(state, vd, wide, std::bit_cast<float>(bits));
        return true;
    }
    const bool arithmetic = op == 0x0E300000 || op == 0x0E300040 || op == 0x0E200000 || op == 0x0E800000;
    const bool multiplyAccumulate = op == 0x0E000000 || op == 0x0E000040 || op == 0x0E100000 || op == 0x0E100040;
    const bool negateMultiply = op == 0x0E200040;
    const bool fused = op == 0x0E900000 || op == 0x0E900040 || op == 0x0EA00000 || op == 0x0EA00040;
    const bool unary = op == 0x0EB00040;
    const bool explicitRound = (instruction >> 28) == 15 && unary && rn >= 8;
    if (!arithmetic && !unary && !multiplyAccumulate && !negateMultiply && !fused) return false;
    if (unary && !explicitRound && rn == 9) return false;
    std::fenv_t environment;
    std::fegetenv(&environment);
    const int modes[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
    std::fesetround(modes[(state.fpscr >> 22) & 3]);
    std::feclearexcept(FE_ALL_EXCEPT);
    if (fused)
    {
        double left = ReadFloat(state, vn, wide);
        const double right = ReadFloat(state, vm, wide);
        double accumulator = ReadFloat(state, vd, wide);
        if (op & 0x40) left = -left;
        if (op & 0x100000) accumulator = -accumulator;
        const bool operandNan = std::isnan(left) || std::isnan(right) || std::isnan(accumulator);
        const bool invalid = (std::isinf(left) && right == 0.0) || (left == 0.0 && std::isinf(right));
        const double value = invalid ? std::numeric_limits<double>::quiet_NaN() :
                             operandNan ? (std::isnan(accumulator) ? accumulator : std::isnan(left) ? left : right) + 0.0 : wide ? std::fma(left, right, accumulator) :
                             std::fma(static_cast<float>(left), static_cast<float>(right), static_cast<float>(accumulator));
        WriteFloat(state, vd, wide, InvalidResult(value, operandNan));
    }
    else if (multiplyAccumulate || negateMultiply)
    {
        const double left = ReadFloat(state, vn, wide), right = ReadFloat(state, vm, wide);
        volatile double roundedProduct = wide ? left * right : static_cast<double>(static_cast<float>(left * right));
        double product = InvalidResult(roundedProduct, std::isnan(left) || std::isnan(right));
        if ((state.fpscr & (1U << 24)) && (wide ? std::fpclassify(product) : std::fpclassify(static_cast<float>(product))) == FP_SUBNORMAL)
        {
            state.fpscr |= 8;
            product = std::copysign(0.0, product);
        }
        if (negateMultiply) WriteFloat(state, vd, wide, -product);
        else
        {
            double accumulator = ReadFloat(state, vd, wide);
            if (op & 0x00100000) accumulator = -accumulator;
            if (op & 0x40) product = -product;
            const bool operandNan = std::isnan(accumulator) || std::isnan(product);
            const double value = operandNan ? (std::isnan(accumulator) ? accumulator : product) + 0.0 : accumulator + product;
            WriteFloat(state, vd, wide, InvalidResult(value, operandNan));
        }
    }
    else if (arithmetic)
    {
        const double left = ReadFloat(state, vn, wide), right = ReadFloat(state, vm, wide);
        const double value = op == 0x0E300000 ? left + right : op == 0x0E300040 ? left - right :
                             op == 0x0E200000 ? left * right : left / right;
        WriteFloat(state, vd, wide, InvalidResult(value, std::isnan(left) || std::isnan(right)));
    }
    else if (rn == 8 && !explicitRound)
    {
        const Types::U32 bits = SingleBits(state, rm * 2 + ((instruction >> 5) & 1));
        const double value = instruction & 128 ? static_cast<double>(static_cast<Types::I32>(bits)) : static_cast<double>(bits);
        WriteFloat(state, vd, wide, value);
    }
    else if (rn == 12 || rn == 13 || explicitRound)
    {
        const double value = ReadFloat(state, vm, wide);
        if (explicitRound) std::fesetround(FE_TONEAREST);
        const double rounded = explicitRound ? ((rn & 3) == 0 ? std::round(value) : (rn & 3) == 1 ? std::nearbyint(value) :
                                               (rn & 3) == 2 ? std::ceil(value) : std::floor(value)) :
                                               instruction & 128 ? std::trunc(value) : std::nearbyint(value);
        const bool signedResult = explicitRound ? instruction & 128 : rn == 13;
        const double minimum = signedResult ? -2147483648.0 : 0.0;
        const double maximum = signedResult ? 2147483647.0 : 4294967295.0;
        Types::U32 bits = 0;
        if (explicitRound && rn < 12) WriteFloat(state, vd, wide, rounded);
        else if (std::isnan(rounded)) state.fpscr |= 1;
        else if (rounded < minimum || rounded > maximum)
        {
            state.fpscr |= 1;
            bits = static_cast<Types::U32>(static_cast<Types::I64>(rounded < minimum ? minimum : maximum));
        }
        else
        {
            bits = static_cast<Types::U32>(static_cast<Types::I64>(rounded));
            if (rounded != value) state.fpscr |= 16;
        }
        if (!explicitRound || rn >= 12) SetSingle(state, rd * 2 + ((instruction >> 22) & 1), bits);
    }
    else if (rn == 2)
    {
        const Types::U32 source = SingleBits(state, rm * 2 + ((instruction >> 5) & 1));
        WriteFloat(state, vd, wide, HalfToValue((instruction & 128 ? source >> 16 : source) & 0xFFFF));
    }
    else if (rn == 3)
    {
        const Types::U32 target = rd * 2 + ((instruction >> 22) & 1), half = ValueToHalf(ReadFloat(state, vm, wide));
        const Types::U32 old = SingleBits(state, target);
        SetSingle(state, target, instruction & 128 ? (old & 0xFFFF) | (half << 16) : (old & 0xFFFF0000) | half);
    }
    else if (rn == 6 || (rn == 7 && !(instruction & 128)))
    {
        const double value = ReadFloat(state, vm, wide);
        if (rn == 6 && (instruction & 128)) std::fesetround(FE_TOWARDZERO);
        WriteFloat(state, vd, wide, std::nearbyint(value));
    }
    else if (rn == 10 || rn == 11 || rn == 14 || rn == 15)
    {
        // Fixed point: the integer sits in the destination register, with "size - imm" fraction bits.
        const Types::U32 size = instruction & 128 ? 32 : 16;
        const int fraction = static_cast<int>(size) - static_cast<int>((rm << 1) | ((instruction >> 5) & 1));
        const bool isUnsigned = rn & 1;
        if (fraction < 0) { std::fesetenv(&environment); return false; }
        if (rn < 14)
        {
            const Types::U32 raw = wide ? static_cast<Types::U32>(state.d[vd]) : SingleBits(state, vd);
            const double value = size == 16 ? (isUnsigned ? static_cast<double>(raw & 0xFFFF) : static_cast<double>(static_cast<Types::I16>(raw))) :
                                              (isUnsigned ? static_cast<double>(raw) : static_cast<double>(static_cast<Types::I32>(raw)));
            std::fesetround(FE_TONEAREST);
            WriteFloat(state, vd, wide, std::ldexp(value, -fraction));
        }
        else
        {
            const double source = ReadFloat(state, vd, wide), value = std::trunc(std::ldexp(source, fraction));
            const double minimum = isUnsigned ? 0.0 : -std::ldexp(1.0, static_cast<int>(size) - 1);
            const double maximum = std::ldexp(1.0, static_cast<int>(size) - (isUnsigned ? 0 : 1)) - 1.0;
            const Types::I64 integer = std::isnan(value) ? 0 : static_cast<Types::I64>(std::clamp(value, minimum, maximum));
            if (std::isnan(value) || value < minimum || value > maximum) state.fpscr |= 1;
            if (wide) state.d[vd] = isUnsigned ? static_cast<Types::U32>(integer) : static_cast<Types::U64>(integer);
            else SetSingle(state, vd, static_cast<Types::U32>(integer));
        }
    }
    else if (rn == 7)
    {
        const Types::U32 target = wide ? rd * 2 + ((instruction >> 22) & 1) : rd | ((instruction >> 18) & 16);
        WriteFloat(state, target, !wide, ReadFloat(state, vm, wide));
    }
    else if (rn == 4 || rn == 5)
    {
        const double left = ReadFloat(state, vd, wide), right = rn == 5 ? 0 : ReadFloat(state, vm, wide);
        const Types::U32 flags = std::isnan(left) || std::isnan(right) ? 0x30000000 :
                                left == right ? 0x60000000 : left < right ? 0x80000000 : 0x20000000;
        if ((instruction & 128) && (std::isnan(left) || std::isnan(right))) state.fpscr |= 1;
        state.fpscr = (state.fpscr & 0x0FFFFFFF) | flags;
    }
    else
    {
        const double source = ReadFloat(state, vm, wide);
        const double value = rn == 0 ? (instruction & 128 ? std::fabs(source) : source) :
                             instruction & 128 ? std::sqrt(source) : -source;
        WriteFloat(state, vd, wide, InvalidResult(value, std::isnan(source)));
    }
    const int exceptions = std::fetestexcept(FE_ALL_EXCEPT);
    if (exceptions & FE_INVALID) state.fpscr |= 1;
    if (exceptions & FE_DIVBYZERO) state.fpscr |= 2;
    if (exceptions & FE_OVERFLOW) state.fpscr |= 4;
    if (exceptions & FE_UNDERFLOW) state.fpscr |= 8;
    if (exceptions & FE_INEXACT) state.fpscr |= 16;
    std::fesetenv(&environment);
    return true;
}
