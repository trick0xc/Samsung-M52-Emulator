#pragma once

#include "Types.hpp"

namespace Smem
{
    static constexpr Types::U16 GLOBAL_HOST = 0xFFFEu;
    static constexpr Types::U16 HOST_APPS = 0u;
    static constexpr Types::U16 HOST_MODEM = 1u;
    static constexpr Types::U16 HOST_ADSP = 2u;
    static constexpr Types::U16 HOST_CDSP = 5u;
    static constexpr Types::U16 HOST_SPSS = 8u;
    static constexpr Types::U16 HOST_WPSS = 13u;
    static constexpr Types::U32 EDGE_COUNT = 4u;

    static constexpr Types::U16 PRIVATE_CANARY = 0xA5A5u;
    static constexpr Types::U32 PARTITION_HEADER_BYTES = 32u;
    static constexpr Types::U32 PRIVATE_ENTRY_BYTES = 16u;
    static constexpr Types::U32 PTABLE_HEADER_BYTES = 32u;
    static constexpr Types::U32 PTABLE_ENTRY_BYTES = 48u;
    static constexpr Types::U32 SMEM_INFO_BYTES = 32u;
    static constexpr Types::U32 MAX_WALK_ENTRIES = 64u;

    static constexpr Types::U64 GLOBAL_PARTITION_OFFSET = 0x1000ull;
    static constexpr Types::U32 GLOBAL_PARTITION_SIZE = 0x000BF000u;
    static constexpr Types::U64 PARTITION0_OFFSET = 0x000C0000ull;
    static constexpr Types::U32 PARTITION_SIZE = 0x0003F000u;
    static constexpr Types::U64 PTABLE_TAIL_OFFSET = 0x1000ull;

    static constexpr Types::U64 HEADER_INITIALISED_OFFSET = 0x00C0ull;
    static constexpr Types::U64 HEADER_FREE_OFFSET = 0x00C4ull;
    static constexpr Types::U64 HEADER_AVAILABLE_OFFSET = 0x00C8ull;
    static constexpr Types::U64 HEADER_VERSION_OFFSET = 0x0040ull;
    static constexpr Types::U64 HEADER_TOC_OFFSET = 0x00D0ull;
    static constexpr Types::U32 HEADER_TOC_ENTRY_BYTES = 16u;
    static constexpr Types::U64 LEGACY_HEAP_OFFSET = 0x2000ull;
    static constexpr Types::U32 GLOBAL_PART_VERSION = 12u;
    static constexpr Types::U32 GLOBAL_HEAP_VERSION = 11u;
    static constexpr Types::U32 MASTER_SBL_VERSION_INDEX = 7u;
    static constexpr Types::U32 NUM_ITEMS = 1024u;

    static constexpr Types::U16 ITEM_SOCINFO = 137u;

    // Samsung's SMEM items, which the bootloader fills on the phone (include/linux/samsung/sec_smem.h of
    // the M52 kernel, CONFIG_SEC_SMEM_VENDOR1_VERSION 7). The M52 kernel panics in sec_smem_probe when
    // VENDOR1 is missing; no reader checks magic, version, size or a checksum. The values are the M52's
    // own, read on the phone (M526BXXS7CYD2) from /sys/class/sec/sec_hw_param/ddr_info and eye_rd_info:
    // replicated data, not an emulation of what the bootloader measures.
#if defined(DM2Q_SOC_YUPIK)
    static constexpr bool SAMSUNG_VENDOR_ITEMS = true;
#else
    static constexpr bool SAMSUNG_VENDOR_ITEMS = false;
#endif
    static constexpr Types::U16 ITEM_VENDOR0 = 134u;
    static constexpr Types::U16 ITEM_VENDOR1 = 135u;
    static constexpr Types::U32 VENDOR0_BYTES = 96u;             // sizeof(sec_smem_id_vendor0_v2_t)
    static constexpr Types::U32 VENDOR1_BYTES = 288u;            // sizeof(sec_smem_id_vendor1_v7_t)
    static constexpr Types::U32 VENDOR1_DECLARED_BYTES = VENDOR1_BYTES;  // the entry's size; 0 makes qcom_smem_get fail
    static constexpr bool VENDOR0_PRESENT = true;
    static constexpr Types::U64 VENDOR0_MAGIC = 0x304E4556304E4556ull;  // "VEN0VEN0"
    static constexpr Types::U64 VENDOR0_VERSION = 2u;
    static constexpr Types::U64 VENDOR1_MAGIC = 0x314E4556314E4556ull;  // "VEN1VEN1"
    static constexpr Types::U64 VENDOR1_VERSION = 7u;
    // VENDOR0 +0x10: vendor in [3:0] (1 = "SEC"), revision id 1 in [15:8], 2 in [23:16], density in [31:24].
    static constexpr Types::U32 VENDOR0_DDR_VENDOR = 0x06010701u;
    static constexpr Types::U8 VENDOR1_HW_REV = 5u;                     // ro.boot.revision, (board-id,05)
    static constexpr Types::U32 VENDOR1_DDR_TRAINING_VERSION = 0x0106002Au;  // "DSF":"262.42"
    static constexpr Types::U32 VENDOR1_OFFSET_HW_REV = 0x10u;
    static constexpr Types::U32 VENDOR1_OFFSET_DDR_TRAINING = 0x68u;
    static constexpr Types::U16 ITEM_MINIDUMP = 602u;
    static constexpr Types::U16 ITEM_QMP_TME = 629u;

    static constexpr Types::U32 SOCINFO_BYTES = 384u;
    static constexpr Types::U32 SOCINFO_FORMAT = 16u;
#if defined(DM2Q_SOC_YUPIK)
    // The M52's own socinfo, read from /sys/devices/soc0 on the phone (M526BXXS7CYD2): YUPIK, revision
    // 1.0, raw id 402, chip family 0x76, raw device family 0x6 and number 0x18, SM_KODIAK, IDP (34,
    // the devicetree's qcom,board-id 0x22).
    static constexpr Types::U32 SOCINFO_ID = 475u;
    static constexpr Types::U32 SOCINFO_VERSION = 0x10000u;
    static constexpr Types::U32 SOCINFO_RAW_ID = 402u;
    static constexpr Types::U32 SOCINFO_RAW_VERSION = 0u;
    static constexpr Types::U32 SOCINFO_HW_PLATFORM = 34u;
    static constexpr Types::U32 SOCINFO_CHIP_FAMILY = 0x76u;
    static constexpr Types::U32 SOCINFO_RAW_DEVICE_FAMILY = 0x6u;
    static constexpr Types::U32 SOCINFO_RAW_DEVICE_NUMBER = 0x18u;
    static constexpr const char* SOCINFO_BUILD_ID = "QEMU-SM7325";
    static constexpr const char* SOCINFO_CHIP_NAME = "SM_KODIAK";
#else
    static constexpr Types::U32 SOCINFO_ID = 519u;
    static constexpr Types::U32 SOCINFO_VERSION = 0x20000u;
    static constexpr Types::U32 SOCINFO_RAW_ID = SOCINFO_ID;
    static constexpr Types::U32 SOCINFO_RAW_VERSION = SOCINFO_VERSION;
    static constexpr Types::U32 SOCINFO_HW_PLATFORM = 8u;
    static constexpr Types::U32 SOCINFO_CHIP_FAMILY = 6u;
    static constexpr Types::U32 SOCINFO_RAW_DEVICE_FAMILY = 6u;
    static constexpr Types::U32 SOCINFO_RAW_DEVICE_NUMBER = SOCINFO_ID;
    static constexpr const char* SOCINFO_BUILD_ID = "QEMU-SM8550";
    static constexpr const char* SOCINFO_CHIP_NAME = "kalama";
#endif
    static constexpr Types::U32 SOCINFO_SUBSET_PART_COUNT = 17u;
    static constexpr Types::U32 SOCINFO_SUBSET_PART_OFFSET = 192u;

    static constexpr Types::U32 SOCINFO_OFFSET_NMODEM_SUPPORTED = 172u;
    static constexpr Types::U32 SOCINFO_OFFSET_FEATURE_CODE = 176u;
    static constexpr Types::U32 SOCINFO_OFFSET_PCODE = 180u;
    static constexpr Types::U32 SOCINFO_OFFSET_PARTNAME_MAP = 184u;
    static constexpr Types::U32 SOCINFO_OFFSET_PARTNAME_COUNT = 188u;
    static constexpr Types::U32 SOCINFO_VERSION_16_BYTES = 192u;

    static constexpr Types::U32 SOCINFO_FEATURE_CODE_UNKNOWN = 0u;
    static constexpr Types::U32 SOCINFO_PCODE_UNKNOWN = 0u;
    static constexpr Types::U32 SOCINFO_NMODEM_SUPPORTED = 0u;

    static constexpr Types::U32 SOCINFO_PART_NAME_BYTES = 32u;
    static constexpr Types::U32 SOCINFO_PARTNAME_ENTRY_BYTES = 12u + SOCINFO_PART_NAME_BYTES;
    static constexpr Types::U32 SOCINFO_PARTNAME_MAP_OFFSET = 260u;
    static constexpr Types::U32 SOCINFO_PARTNAME_MAP_COUNT = 1u;
    static constexpr Types::U32 SOCINFO_PART_MAX_TYPE = 17u;
    static constexpr Types::U32 SOCINFO_PART_GPU = 1u;
    static constexpr Types::U32 SOCINFO_GPU_CHIP_ID = 0x43050A01u;
    static constexpr Types::U32 SOCINFO_GPU_VULKAN_ID = 0u;
    static constexpr const char* SOCINFO_GPU_PART_NAME = "Adreno740v2";
    static constexpr Types::U32 MINIDUMP_BYTES = 0x200u;
    static constexpr Types::U32 MINIDUMP_REVISION = 1u;
    static constexpr Types::U32 MINIDUMP_ENABLE_STATUS = 0x454E424Cu;
    static constexpr Types::U32 QMP_TME_BYTES = 0x2000u;
    static constexpr Types::U32 QMP_TME_DATA_OFFSET =
        PARTITION_HEADER_BYTES + PRIVATE_ENTRY_BYTES + SOCINFO_BYTES + PRIVATE_ENTRY_BYTES + MINIDUMP_BYTES + PRIVATE_ENTRY_BYTES;

    static constexpr Types::U16 SMP2P_MODEM_IN_ITEM = 435u;
    static constexpr Types::U16 SMP2P_MODEM_OUT_ITEM = 428u;
    static constexpr Types::U16 SMP2P_ADSP_IN_ITEM = 443u;
    static constexpr Types::U16 SMP2P_ADSP_OUT_ITEM = 429u;
    static constexpr Types::U16 SMP2P_CDSP_IN_ITEM = 94u;
    static constexpr Types::U16 SMP2P_CDSP_OUT_ITEM = 432u;
    // The Wi-Fi subsystem of the M52 (qcom,smp2p-wpss in its devicetree).
    static constexpr Types::U16 SMP2P_WPSS_IN_ITEM = 617u;
    static constexpr Types::U16 SMP2P_WPSS_OUT_ITEM = 616u;
    static constexpr Types::U32 SMP2P_MAGIC = 0x504D5324u;
    static constexpr Types::U32 SMP2P_ITEM_BYTES = 344u;
    static constexpr Types::U32 SMP2P_MAX_ENTRY = 16u;
    static constexpr Types::U32 SMP2P_ENTRY_NAME_BYTES = 16u;
    static constexpr Types::U32 SMP2P_HEADER_BYTES = 20u;
    static constexpr Types::U32 SMP2P_INBOUND_ENTRIES = 3u;
    static constexpr Types::U32 SMP2P_READY_BIT = 1u;
    static constexpr Types::U32 SMP2P_FATAL_BIT = 0u;
    static constexpr Types::U32 SMP2P_HANDOVER_BIT = 2u;
    static constexpr Types::U32 SMP2P_STOP_ACK_BIT = 3u;

    static constexpr Types::U32 MODEM_IPCC_CLIENT = 2u;
    static constexpr Types::U32 MODEM_SMP2P_SIGNAL = 2u;
    static constexpr Types::U32 ADSP_IPCC_CLIENT = 3u;
    static constexpr Types::U32 ADSP_SMP2P_SIGNAL = 2u;
    static constexpr Types::U32 CDSP_IPCC_CLIENT = 6u;
    static constexpr Types::U32 CDSP_SMP2P_SIGNAL = 2u;
    static constexpr Types::U32 WPSS_IPCC_CLIENT = 0x18u;
    static constexpr Types::U32 WPSS_SMP2P_SIGNAL = 2u;

    static constexpr Types::U32 MODEM_PAS_ID = 4u;
    static constexpr Types::U32 ADSP_PAS_ID = 1u;
    static constexpr Types::U32 CDSP_PAS_ID = 18u;
    static constexpr Types::U32 WPSS_PAS_ID = 6u;

    struct Config
    {
        Types::GuestPhys base;
        Types::U64 size;
    };

    struct Entry
    {
        Types::U16 item;
        Types::U32 size;
        Types::U32 reportedSize;
        Types::U32 entryOffset;
        Types::GuestPhys dataAddress;
    };

    using ResetSink = void (*)(void* context, Types::U16 host);

    Config DefaultConfig();

    Types::Status Initialise(const Config& config);
    void Shutdown();
    bool IsInitialised();

    Types::GuestPhys Base();
    Types::U64 Size();

    Types::GuestPhys GlobalPartition();
    Types::GuestPhys HostPartition(Types::U16 host);
    Types::U16 EdgeHost(Types::U32 index);

    bool PartitionValid(Types::GuestPhys partition);
    Types::U32 PartitionSize(Types::GuestPhys partition);
    Types::U32 PartitionFreeUncached(Types::GuestPhys partition);
    Types::U32 PartitionFreeCached(Types::GuestPhys partition);

    Types::U32 WalkPartition(Types::GuestPhys partition, Entry* entries, Types::U32 maxEntries);
    bool FindItem(Types::GuestPhys partition, Types::U16 item, Entry& entry);
    bool AllocateItem(Types::GuestPhys partition, Types::U16 item, Types::U32 size, Entry& entry);
    Types::GuestPhys ItemAddress(Types::GuestPhys partition, Types::U16 item, Types::U32 allocateSize);
    Types::U32 ItemSize(Types::GuestPhys partition, Types::U16 item);

    bool ReadBytes(Types::GuestPhys address, void* destination, Types::U32 length);
    bool WriteBytes(Types::GuestPhys address, const void* source, Types::U32 length);
    bool FillBytes(Types::GuestPhys address, Types::U8 value, Types::U32 length);
    Types::U32 ReadWord(Types::GuestPhys address);
    bool WriteWord(Types::GuestPhys address, Types::U32 value);
    Types::U16 ReadHalf(Types::GuestPhys address);
    bool WriteHalf(Types::GuestPhys address, Types::U16 value);

    Types::Status SetResetSink(ResetSink sink, void* context);

    bool Smp2pPublish(Types::U16 host, Types::U16 item);
    bool Smp2pSetBit(Types::U16 host, Types::U16 item, Types::U32 ipccClient, Types::U32 ipccSignal, Types::U32 bit);
    bool Smp2pAdspSetBit(Types::U32 bit);
    bool Smp2pCdspSetBit(Types::U32 bit);
    void PasEvent(Types::U32 pasId, bool start);
    Types::U32 Smp2pValue(Types::U16 host, Types::U16 item);

    Types::U32 PartitionFullEvents();
    Types::U32 RedundantDoorbellEvents();

    struct SavedState
    {
        Types::U64 base;
        Types::U64 size;
        Types::U32 partitionFullEvents;
        Types::U32 redundantDoorbellEvents;
        Types::U32 initialised;
        Types::U32 reserved;
    };

    void SaveState(SavedState& state);
    bool RestoreState(const SavedState& state);
}
