#include "Arm32Internal.hpp"

// The DSP and media instructions: saturating arithmetic, packed 8- and 16-bit lanes in core registers and the 16x16 multiplies.
// ExecuteDspArm and ExecuteDspThumb only decode; the operations below are shared by both encodings.

static constexpr Types::U32 FLAG_Q = 1u << 27;

enum class Lanes : Types::U8
{
    Add16,
    AddSubtract,
    SubtractAdd,
    Subtract16,
    Add8,
    Subtract8
};

enum class LaneKind : Types::U8
{
    Modulo,
    Saturating,
    Halving
};

static Types::I32 Half(Types::U32 value, bool top)
{
    return static_cast<Types::I16>(value >> (top ? 16u : 0u));
}

static Types::I64 Clamp(Arm32::State& state, Types::I64 value, Types::I64 minimum, Types::I64 maximum)
{
    if (value >= minimum && value <= maximum) return value;

    state.cpsr |= FLAG_Q;

    return value < minimum ? minimum : maximum;
}

static Types::U32 ClampWord(Arm32::State& state, Types::I64 value)
{
    return static_cast<Types::U32>(Clamp(state, value, -2147483648LL, 2147483647LL));
}

// An accumulate that overflows sets Q but keeps the wrapped result.
static Types::U32 WrapWord(Arm32::State& state, Types::I64 value)
{
    if (value < -2147483648LL || value > 2147483647LL) state.cpsr |= FLAG_Q;

    return static_cast<Types::U32>(value);
}

static bool Saturate(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 bits, bool unsignedResult, Types::U32 amount, bool arithmetic)
{
    if (rd == 15u || rn == 15u) return false;

    const Types::I32 source = static_cast<Types::I32>(state.r[rn]);
    const Types::I32 operand = arithmetic ? (source >> ((amount == 0) ? 31u : amount)) : static_cast<Types::I32>(state.r[rn] << amount);
    const Types::I64 maximum = unsignedResult ? ((Types::I64(1) << bits) - 1) : ((Types::I64(1) << bits) - 1);
    const Types::I64 minimum = unsignedResult ? 0 : -(Types::I64(1) << bits);

    state.r[rd] = static_cast<Types::U32>(Clamp(state, operand, minimum, maximum));

    return true;
}

static bool SaturateHalves(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 bits, bool unsignedResult)
{
    if (rd == 15u || rn == 15u) return false;

    const Types::I64 maximum = (Types::I64(1) << bits) - 1;
    const Types::I64 minimum = unsignedResult ? 0 : -(Types::I64(1) << bits);
    const Types::U32 value = state.r[rn];
    const Types::U32 low = static_cast<Types::U32>(Clamp(state, Half(value, false), minimum, maximum)) & 0xFFFFu;
    const Types::U32 high = static_cast<Types::U32>(Clamp(state, Half(value, true), minimum, maximum)) & 0xFFFFu;

    state.r[rd] = low | (high << 16);

    return true;
}

static bool SaturatingAdd(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 rm, bool subtract, bool doubled)
{
    if (rd == 15u || rn == 15u || rm == 15u) return false;

    Types::I64 right = static_cast<Types::I32>(state.r[rn]);

    if (doubled) right = static_cast<Types::I32>(ClampWord(state, right * 2));

    const Types::I64 left = static_cast<Types::I32>(state.r[rm]);

    state.r[rd] = ClampWord(state, subtract ? left - right : left + right);

    return true;
}

static bool Parallel(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 rm, Lanes lanes, LaneKind kind, bool unsignedLanes)
{
    if (rd == 15u || rn == 15u || rm == 15u) return false;

    const Types::U32 width = (lanes == Lanes::Add8 || lanes == Lanes::Subtract8) ? 8u : 16u;
    const Types::U32 mask = (1u << width) - 1u;
    const bool exchange = lanes == Lanes::AddSubtract || lanes == Lanes::SubtractAdd;
    const Types::U32 left = state.r[rn];
    const Types::U32 right = exchange ? ((state.r[rm] >> 16) | (state.r[rm] << 16)) : state.r[rm];
    Types::U32 result = 0;
    Types::U32 ge = 0;

    for (Types::U32 shift = 0; shift < 32u; shift += width)
    {
        const bool subtract = lanes == Lanes::Subtract16 || lanes == Lanes::Subtract8 || (lanes == Lanes::AddSubtract && shift == 0)
            || (lanes == Lanes::SubtractAdd && shift != 0);
        const Types::U32 rawLeft = (left >> shift) & mask;
        const Types::U32 rawRight = (right >> shift) & mask;
        const Types::I32 a = unsignedLanes ? static_cast<Types::I32>(rawLeft) : static_cast<Types::I32>(rawLeft << (32u - width)) >> (32u - width);
        const Types::I32 b = unsignedLanes ? static_cast<Types::I32>(rawRight) : static_cast<Types::I32>(rawRight << (32u - width)) >> (32u - width);
        Types::I32 lane = subtract ? a - b : a + b;

        if ((unsignedLanes && !subtract) ? lane > static_cast<Types::I32>(mask) : lane >= 0) ge |= ((width == 16u) ? 3u : 1u) << (shift / 8u);

        if (kind == LaneKind::Halving) lane >>= 1;
        if (kind == LaneKind::Saturating)
        {
            const Types::I32 minimum = unsignedLanes ? 0 : -(1 << (width - 1u));
            const Types::I32 maximum = unsignedLanes ? static_cast<Types::I32>(mask) : (1 << (width - 1u)) - 1;

            lane = lane < minimum ? minimum : (lane > maximum ? maximum : lane);
        }

        result |= (static_cast<Types::U32>(lane) & mask) << shift;
    }

    state.r[rd] = result;
    if (kind == LaneKind::Modulo) state.cpsr = (state.cpsr & ~0xF0000u) | (ge << 16);

    return true;
}

static bool AbsoluteDifferences(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 rm, Types::U32 ra)
{
    if (rd == 15u || rn == 15u || rm == 15u) return false;

    Types::U32 total = (ra == 15u) ? 0u : state.r[ra];

    for (Types::U32 shift = 0; shift < 32u; shift += 8u)
    {
        const Types::U32 a = (state.r[rn] >> shift) & 255u;
        const Types::U32 b = (state.r[rm] >> shift) & 255u;

        total += (a > b) ? (a - b) : (b - a);
    }

    state.r[rd] = total;

    return true;
}

static Types::I64 DualProduct(const Arm32::State& state, Types::U32 rn, Types::U32 rm, bool exchange, bool subtract)
{
    const Types::U32 left = state.r[rn];
    const Types::U32 right = state.r[rm];
    const Types::I64 first = Types::I64(Half(left, false)) * Half(right, exchange);
    const Types::I64 second = Types::I64(Half(left, true)) * Half(right, !exchange);

    return subtract ? first - second : first + second;
}

static bool DualMultiply(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 rm, Types::U32 ra, bool exchange, bool subtract)
{
    if (rd == 15u || rn == 15u || rm == 15u) return false;

    const Types::I64 accumulator = (ra == 15u) ? 0 : static_cast<Types::I32>(state.r[ra]);

    state.r[rd] = WrapWord(state, DualProduct(state, rn, rm, exchange, subtract) + accumulator);

    return true;
}

static bool AccumulateLong(Arm32::State& state, Types::U32 low, Types::U32 high, Types::U32 rn, Types::U32 rm, Types::I64 product)
{
    if (low == 15u || high == 15u || rn == 15u || rm == 15u || low == high) return false;

    const Types::U64 value = ((Types::U64(state.r[high]) << 32) | state.r[low]) + static_cast<Types::U64>(product);

    state.r[low] = static_cast<Types::U32>(value);
    state.r[high] = static_cast<Types::U32>(value >> 32);

    return true;
}

static bool MostSignificantMultiply(Arm32::State& state, Types::U32 rd, Types::U32 rn, Types::U32 rm, Types::U32 ra, bool subtract, bool round)
{
    if (rd == 15u || rn == 15u || rm == 15u || (subtract && ra == 15u)) return false;

    const Types::U64 product = static_cast<Types::U64>(Types::I64(static_cast<Types::I32>(state.r[rn])) * static_cast<Types::I32>(state.r[rm]));
    const Types::U64 accumulator = (ra == 15u) ? 0u : (Types::U64(state.r[ra]) << 32);
    const Types::U64 value = (subtract ? accumulator - product : accumulator + product) + (round ? 0x80000000ull : 0u);

    state.r[rd] = static_cast<Types::U32>(value >> 32);

    return true;
}

static bool HalfMultiply(Arm32::State& state, Types::U32 instruction, Types::U32 rd, Types::U32 ra, Types::U32 rm, Types::U32 rn)
{
    const Types::U32 op = (instruction >> 21) & 3u;
    const bool x = (instruction & 0x20u) != 0;
    const bool y = (instruction & 0x40u) != 0;

    if (rd == 15u || rm == 15u || rn == 15u) return false;

    const Types::I64 right = Half(state.r[rm], y);

    if (op == 1u)
    {
        const Types::I64 product = (static_cast<Types::I32>(state.r[rn]) * right) >> 16;

        if (x)
        {
            state.r[rd] = static_cast<Types::U32>(product);
            return true;
        }

        if (ra == 15u) return false;
        state.r[rd] = WrapWord(state, product + static_cast<Types::I32>(state.r[ra]));
        return true;
    }

    const Types::I64 product = Half(state.r[rn], x) * right;

    if (op == 2u) return AccumulateLong(state, ra, rd, rn, rm, product);
    if (op == 0u && ra == 15u) return false;

    state.r[rd] = (op == 0u) ? WrapWord(state, product + static_cast<Types::I32>(state.r[ra])) : static_cast<Types::U32>(product);

    return true;
}

bool Arm32Internal::ExecuteDspArm(Arm32Internal::Context& context, Types::U32 instruction)
{
    auto& state = context.state;
    const Types::U32 high = (instruction >> 16) & 15u;
    const Types::U32 middle = (instruction >> 12) & 15u;
    const Types::U32 second = (instruction >> 8) & 15u;
    const Types::U32 low = instruction & 15u;

    if ((instruction & 0x0FA00030u) == 0x06A00010u)
    {
        const bool unsignedResult = (instruction & 0x00400000u) != 0;
        const Types::U32 bits = (instruction >> 16) & 31u;

        return Saturate(state, middle, low, bits, unsignedResult, (instruction >> 7) & 31u, (instruction & 0x40u) != 0);
    }

    if ((instruction & 0x0FB00FF0u) == 0x06A00F30u) return SaturateHalves(state, middle, low, high, (instruction & 0x00400000u) != 0);

    if ((instruction & 0x0F800F10u) == 0x06000F10u)
    {
        static constexpr Lanes LANES[8] = {Lanes::Add16, Lanes::AddSubtract, Lanes::SubtractAdd, Lanes::Subtract16,
                                           Lanes::Add8, Lanes::Add8, Lanes::Add8, Lanes::Subtract8};
        const Types::U32 kind = (instruction >> 20) & 3u;
        const Types::U32 lanes = (instruction >> 5) & 7u;

        if (kind == 0 || lanes == 5u || lanes == 6u) return false;

        return Parallel(state, middle, high, low, LANES[lanes], static_cast<LaneKind>(kind - 1u), (instruction & 0x00400000u) != 0);
    }

    if ((instruction & 0x0FF00FF0u) == 0x06800FB0u)
    {
        if (middle == 15u || high == 15u || low == 15u) return false;

        Types::U32 value = 0;

        for (Types::U32 byte = 0; byte < 4u; ++byte)
        {
            value |= state.r[(state.cpsr & (1u << (16u + byte))) != 0 ? high : low] & (255u << (byte * 8u));
        }

        state.r[middle] = value;
        return true;
    }

    if ((instruction & 0x0F900FF0u) == 0x01000050u)
    {
        return SaturatingAdd(state, middle, high, low, (instruction & 0x00200000u) != 0, (instruction & 0x00400000u) != 0);
    }

    if ((instruction & 0x0F900090u) == 0x01000080u) return HalfMultiply(state, instruction, high, middle, second, low);

    if ((instruction & 0x0FF00090u) == 0x07000010u)
    {
        return DualMultiply(state, high, low, second, middle, (instruction & 0x20u) != 0, (instruction & 0x40u) != 0);
    }

    if ((instruction & 0x0FF00090u) == 0x07400010u)
    {
        if (low == 15u || second == 15u) return false;
        return AccumulateLong(state, middle, high, low, second,
                              DualProduct(state, low, second, (instruction & 0x20u) != 0, (instruction & 0x40u) != 0));
    }

    if ((instruction & 0x0FF000D0u) == 0x07500010u || (instruction & 0x0FF000D0u) == 0x075000D0u)
    {
        return MostSignificantMultiply(state, high, low, second, middle, (instruction & 0x40u) != 0, (instruction & 0x20u) != 0);
    }

    if ((instruction & 0x0FF000F0u) == 0x07800010u) return AbsoluteDifferences(state, high, low, second, middle);

    return false;
}

bool Arm32Internal::ExecuteDspThumb(Arm32Internal::Context& context, Types::U32 instruction)
{
    auto& state = context.state;
    const Types::U32 first = instruction >> 16;
    const Types::U32 second = instruction & 0xFFFFu;
    const Types::U32 rn = first & 15u;
    const Types::U32 ra = second >> 12;
    const Types::U32 rd = (second >> 8) & 15u;
    const Types::U32 rm = second & 15u;

    if ((first & 0xFF50u) == 0xF300u && (second & 0x8020u) == 0)
    {
        const bool unsignedResult = (first & 0x80u) != 0;
        const bool arithmetic = (first & 0x20u) != 0;
        const Types::U32 amount = ((second >> 10) & 0x1Cu) | ((second >> 6) & 3u);
        const Types::U32 bits = second & 31u;

        if (arithmetic && amount == 0) return bits < 16u && SaturateHalves(state, rd, rn, bits, unsignedResult);

        return Saturate(state, rd, rn, bits, unsignedResult, amount, arithmetic);
    }

    if ((first & 0xFF80u) == 0xFA80u && (second & 0xF080u) == 0xF000u)
    {
        const Types::U32 op = (first >> 4) & 7u;
        const Types::U32 kind = (second >> 4) & 3u;

        if (kind == 3u || (op != 2u && op != 6u)) return false;

        return Parallel(state, rd, rn, rm, (op == 2u) ? Lanes::AddSubtract : Lanes::SubtractAdd, static_cast<LaneKind>(kind), (second & 0x40u) != 0);
    }

    if ((first & 0xFFF0u) == 0xFA80u && (second & 0xF0C0u) == 0xF080u)
    {
        return SaturatingAdd(state, rd, rn, rm, (second & 0x20u) != 0, (second & 0x10u) != 0);
    }

    if (((first & 0xFFF0u) == 0xFB20u || (first & 0xFFF0u) == 0xFB40u) && (second & 0xE0u) == 0)
    {
        return DualMultiply(state, rd, rn, rm, ra, (second & 0x10u) != 0, (first & 0x40u) != 0);
    }

    if ((first & 0xFFF0u) == 0xFB70u && (second & 0xF0u) == 0) return AbsoluteDifferences(state, rd, rn, rm, ra);

    if ((first & 0xFFF0u) == 0xFBC0u && (second & 0xC0u) == 0x80u)
    {
        if (rn == 15u || rm == 15u) return false;
        return AccumulateLong(state, ra, rd, rn, rm, Types::I64(Half(state.r[rn], (second & 0x20u) != 0)) * Half(state.r[rm], (second & 0x10u) != 0));
    }

    if ((first & 0xFFE0u) == 0xFBC0u && (second & 0xE0u) == 0xC0u)
    {
        if (rn == 15u || rm == 15u) return false;
        return AccumulateLong(state, ra, rd, rn, rm, DualProduct(state, rn, rm, (second & 0x10u) != 0, (first & 0x10u) != 0));
    }

    return false;
}
