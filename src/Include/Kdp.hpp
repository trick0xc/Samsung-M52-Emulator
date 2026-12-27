#pragma once

#include "CpuState.hpp"

namespace Kdp
{
    static constexpr Types::U64 FUNCTION_ID = 0xC300C002;

    struct Layout
    {
        Types::U64 readOnlyStart;
        Types::U64 readOnlyEnd;
        Types::U64 initialPageDirectory;
        Types::U32 credentialBytes;
        Types::U32 securityBytes;
        Types::U32 offsets[18];
        Types::U64 verifiedBootState;
        Types::U64 enforcingAddress;
        Types::U64 initializedAddress;
    };

    struct NamespaceLayout
    {
        Types::U32 slotSize;
        Types::U32 objectSize;
        Types::U32 backPointerOffset;
        Types::U32 superblockOffset;
        Types::U32 flagsOffset;
        Types::U32 dataOffset;
        Types::U32 userNamespaceOffset;
    };

    // How many u32 fields of NamespaceLayout the board's kernel passes with the mount layout command
    // (0x10). The S23's 5.15 kernel passes seven; the M52's 5.4 kernel passes the first six, with the
    // same meaning (mnt_root, mnt_sb and mnt_flags at data, superblock and flags), and no user
    // namespace offset.
#if defined(DM2Q_SOC_YUPIK)
    static constexpr Types::U32 NAMESPACE_LAYOUT_FIELDS = 6;
#else
    static constexpr Types::U32 NAMESPACE_LAYOUT_FIELDS = 7;
#endif
    static constexpr bool NAMESPACE_HAS_USER_NAMESPACE = NAMESPACE_LAYOUT_FIELDS >= 7;
    static_assert(NAMESPACE_LAYOUT_FIELDS * 4 <= sizeof(NamespaceLayout), "layout descriptor larger than NamespaceLayout");

    static constexpr Types::U32 MAX_SLAB_PAGES = 8192;

    struct SlabPage
    {
        Types::U64 address;
        Types::U32 type;
    };

    struct SavedState
    {
        Layout layout;
        NamespaceLayout namespaceLayout;
        SlabPage slabPages[MAX_SLAB_PAGES];
        Types::U32 credentialSlotSize;
        Types::U32 securitySlotSize;
        bool initialized;
    };

    void Reset();
    void SaveState(SavedState& destination);
    void RestoreState(const SavedState& source);
    bool GetLayout(Layout& layout);
    Types::U32 CredentialSlotSize();
    Types::U32 SecuritySlotSize();
    bool Service(CpuState::Core& core);
}
