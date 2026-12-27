#pragma once

#include "Types.hpp"

namespace CpuState
{
    struct Flags
    {
        Types::U8 n;
        Types::U8 z;
        Types::U8 c;
        Types::U8 v;
    };

    struct Vector
    {
        Types::U64 lo;
        Types::U64 hi;
    };

    struct PacKeys
    {
        Types::U64 apiaLo;
        Types::U64 apiaHi;
        Types::U64 apibLo;
        Types::U64 apibHi;
        Types::U64 apdaLo;
        Types::U64 apdaHi;
        Types::U64 apdbLo;
        Types::U64 apdbHi;
        Types::U64 apgaLo;
        Types::U64 apgaHi;
    };

    struct Core
    {
        Types::U64 x[31];
        Types::U64 pc;
        Types::U64 sp[4];

        Flags flags;

        Types::U8 currentEl;
        Types::U8 spSel;
        Types::U8 daif;
        Types::U8 btype;
        Types::U8 tco;
        Types::U8 pan;
        Types::U8 uao;
        Types::U8 ssbs;

        Vector v[32];

        Types::U32 fpcr;
        Types::U32 fpsr;

        PacKeys pac;

        Types::U64 instructionsRetired;
        Types::U32 exitRequest;
        Types::U32 coreIndex;

        Types::U64 elr[4];
        Types::U64 spsr[4];
        Types::U64 esr[4];
        Types::U64 far[4];
        Types::U64 vbar[4];
    };

    void Reset(Core& core, Types::U32 coreIndex);

    inline Types::U64 ReadGpr(const Core& core, Types::U32 n);
    inline void WriteGpr(Core& core, Types::U32 n, Types::U64 value);

    inline Types::U64 ReadGprOrSp(const Core& core, Types::U32 n);
    inline void WriteGprOrSp(Core& core, Types::U32 n, Types::U64 value);

    inline Types::U64 ReadCurrentSp(const Core& core);
    inline void WriteCurrentSp(Core& core, Types::U64 value);

    Types::ExceptionLevel CurrentExceptionLevel(const Core& core);

    Types::U32 PackNzcv(const Core& core);
    void UnpackNzcv(Core& core, Types::U32 nzcv);

    inline bool TestCondition(const Core& core, Types::U32 condition);
}

// Inline because the interpreter calls these several times per guest instruction.
inline Types::U64 CpuState::ReadCurrentSp(const Core& core)
{
    if (core.spSel == 0) return core.sp[0];

    return core.sp[core.currentEl & 3u];
}

inline void CpuState::WriteCurrentSp(Core& core, Types::U64 value)
{
    if (core.spSel == 0)
    {
        core.sp[0] = value;
        return;
    }

    core.sp[core.currentEl & 3u] = value;
}

inline Types::U64 CpuState::ReadGpr(const Core& core, Types::U32 n)
{
    if (n >= 31u) return 0;

    return core.x[n];
}

inline void CpuState::WriteGpr(Core& core, Types::U32 n, Types::U64 value)
{
    if (n >= 31u) return;

    core.x[n] = value;
}

inline Types::U64 CpuState::ReadGprOrSp(const Core& core, Types::U32 n)
{
    if (n == 31u) return ReadCurrentSp(core);
    if (n > 31u) return 0;

    return core.x[n];
}

inline void CpuState::WriteGprOrSp(Core& core, Types::U32 n, Types::U64 value)
{
    if (n == 31u)
    {
        WriteCurrentSp(core, value);
        return;
    }

    if (n > 31u) return;

    core.x[n] = value;
}

inline bool CpuState::TestCondition(const Core& core, Types::U32 condition)
{
    const Types::U32 code = condition & 15u;
    const bool n = core.flags.n != 0;
    const bool z = core.flags.z != 0;
    const bool c = core.flags.c != 0;
    const bool v = core.flags.v != 0;

    bool result = true;

    switch (code >> 1)
    {
        case 0: result = z; break;
        case 1: result = c; break;
        case 2: result = n; break;
        case 3: result = v; break;
        case 4: result = c && !z; break;
        case 5: result = n == v; break;
        case 6: result = (n == v) && !z; break;
        default: result = true; break;
    }

    if ((code & 1) != 0 && code != 15u)
    {
        return !result;
    }

    return result;
}
