#pragma once

#include "StateBlob.hpp"
#include "Types.hpp"

#include <vector>

namespace WlanWmi
{
    static constexpr Types::U8 MAC_ADDRESS[6] = { 0x02, 0x11, 0x23, 0x58, 0xAC, 0x01 };

    void Reset();
    void Start();
    void HandleCommand(const Types::U8* data, Types::U32 length);
    void HostAwake();
    void Service(Types::U64 periods);
    bool NextWork(Types::U64& periods);
    void SaveState(std::vector<Types::U8>& blob);
    bool RestoreState(StateBlob::Cursor& cursor);
}
