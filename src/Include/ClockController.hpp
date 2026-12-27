#pragma once

#include "Types.hpp"
#include "Irq.hpp"

namespace ClockController
{
    enum class Block : Types::U32
    {
        Gcc = 0,
        Tcsrcc,
        Gpucc,
        Videocc,
        Dispcc,
        Camcc,
        AppsRsc,
        CamRsc,
        DispRsc,
        Epss,
        Aosscc,
        Apsscc,
        Lpassaoncc,
        Count
    };

    static constexpr Types::U32 BLOCK_COUNT = static_cast<Types::U32>(Block::Count);

    static constexpr Types::U32 CBCR_CLK_ENABLE = 1u << 0;
    static constexpr Types::U32 CBCR_NOC_HANDSHAKE_FSM = 1u << 28;
    static constexpr Types::U32 CBCR_NOC_FSM_STATUS = 0x7u << 28;
    static constexpr Types::U32 CBCR_CLK_OFF = 1u << 31;

    static constexpr Types::U32 RCG_UPDATE = 1u << 0;
    static constexpr Types::U32 RCG_ROOT_EN = 1u << 1;
    static constexpr Types::U32 RCG_ROOT_OFF = 1u << 31;

    static constexpr Types::U32 PLL_OUTCTRL = 1u << 0;
    static constexpr Types::U32 PLL_BYPASSNL = 1u << 1;
    static constexpr Types::U32 PLL_RESET_N = 1u << 2;
    static constexpr Types::U32 PLL_VOTE_FSM_ENA = 1u << 20;
#if defined(DM2Q_SOC_YUPIK)
    // Lucid (alpha_pll_lucid_set_rate no Image do M52): PLL_UPDATE pede a troca, ACK_LATCH confirma.
    static constexpr Types::U32 PLL_ACK_LATCH = 1u << 29;
    static constexpr Types::U32 PLL_LATCH_INPUT = 1u << 22;
#else
    static constexpr Types::U32 PLL_ACK_LATCH = 1u << 13;
    static constexpr Types::U32 PLL_LATCH_INPUT = 1u << 14;
#endif
    static constexpr Types::U32 PLL_ACTIVE_FLAG = 1u << 30;
    static constexpr Types::U32 PLL_LOCK_DET = 1u << 31;

    static constexpr Types::U64 LUCID_OLE_L_VAL = 0x10ull;
    static constexpr Types::U64 LUCID_OLE_ALPHA_VAL = 0x14ull;
    static constexpr Types::U64 LUCID_OLE_USER_CTL = 0x18ull;
    static constexpr Types::U64 GCC_GPLL0_BASE = 0x0ull;
    static constexpr Types::U32 GCC_GPLL0_L_VALUE = 0x1Fu;
    static constexpr Types::U32 GCC_GPLL0_ALPHA_VALUE = 0x4000u;
#if defined(DM2Q_SOC_YUPIK)
    // GPLL0 do Yupik é Lucid (clk_alpha_pll_regs do Image: L_VAL +0x04, USER_CTL +0x0C, ALPHA_VAL +0x40) a 600 MHz
    // (as freq_tbl do gcc-yupik.c tiram 200 MHz do ímpar sem divisor e 100 MHz do principal /6). Pós-divisores no
    // USER_CTL: par /2 (0x1 << 8) e ímpar /3 (0x3 << 12). Os outros GPLLs vêm do bootloader e ficam sem semente.
    static constexpr Types::U64 GCC_PLL_L_VAL = 0x04ull;
    static constexpr Types::U64 GCC_PLL_ALPHA_VAL = 0x40ull;
    static constexpr Types::U64 GCC_PLL_USER_CTL = 0x0Cull;
    static constexpr Types::U32 GCC_GPLL0_USER_CTL_VALUE = (0x1u << 8) | (0x3u << 12);
#else
    static constexpr Types::U64 GCC_PLL_L_VAL = LUCID_OLE_L_VAL;
    static constexpr Types::U64 GCC_PLL_ALPHA_VAL = LUCID_OLE_ALPHA_VAL;
    static constexpr Types::U64 GCC_PLL_USER_CTL = LUCID_OLE_USER_CTL;
    static constexpr Types::U32 GCC_GPLL0_USER_CTL_VALUE = 1u << 10;
#endif
    static constexpr Types::U64 GCC_GPLL4_BASE = 0x4000ull;
    static constexpr Types::U32 GCC_GPLL4_L_VALUE = 0x29u;
    static constexpr Types::U32 GCC_GPLL4_ALPHA_VALUE = 0xFAAAu;
    static constexpr Types::U64 GCC_GPLL9_BASE = 0x9000ull;
    static constexpr Types::U32 GCC_GPLL9_L_VALUE = 0x2Au;
    static constexpr Types::U32 GCC_GPLL9_ALPHA_VALUE = 0x1555u;

#if defined(DM2Q_SOC_YUPIK)
    static constexpr Types::U64 GCC_PLL_VOTE_REG = 0x52010ull; // enable_reg dos GPLLs no gcc_yupik_desc
#else
    static constexpr Types::U64 GCC_PLL_VOTE_REG = 0x52018ull;
#endif
    static constexpr Types::U64 GCC_VOTE_REG_0 = 0x52000ull;
    static constexpr Types::U64 GCC_VOTE_REG_1 = 0x52008ull;
    static constexpr Types::U64 GCC_VOTE_REG_2 = 0x52010ull;

    static constexpr Types::U32 GDSC_SW_COLLAPSE = 1u << 0;
    static constexpr Types::U32 GDSC_POWER_DOWN_COMPLETE = 1u << 15;
    static constexpr Types::U32 GDSC_POWER_UP_COMPLETE = 1u << 16;
    static constexpr Types::U32 GDSC_PWR_ON = 1u << 31;

#if defined(DM2Q_SOC_YUPIK)
    // GDSCs da GPU do M52 (dtb): gpu_gx_gdsc@3d9100c e gpu_cx_gdsc@3d9106c (CFG logo depois, como no SM8550);
    // hw-ctrl-addr do CX = syscon@3d91540.
    static constexpr Types::U64 GPUCC_GX_GDSCR = 0x100Cull;
    static constexpr Types::U64 GPUCC_GX_CFG_GDSCR = 0x1010ull;
    static constexpr Types::U64 GPUCC_CX_GDSCR = 0x106Cull;
    static constexpr Types::U64 GPUCC_CX_CFG_GDSCR = 0x1070ull;
    static constexpr Types::U64 GPUCC_CX_GDSC_HW_CTRL = 0x1540ull;
#else
    static constexpr Types::U64 GPUCC_GX_GDSCR = 0x905Cull;
    static constexpr Types::U64 GPUCC_GX_CFG_GDSCR = 0x9060ull;
    static constexpr Types::U64 GPUCC_CX_GDSCR = 0x9108ull;
    static constexpr Types::U64 GPUCC_CX_CFG_GDSCR = 0x910Cull;
    static constexpr Types::U64 GPUCC_CX_GDSC_HW_CTRL = 0x953Cull;
#endif

    static constexpr Types::U32 EPSS_DOMAIN_COUNT = 3;
    static constexpr Types::U64 EPSS_DOMAIN_STRIDE = 0x1000ull;
    static constexpr Types::U64 EPSS_REG_ENABLE = 0x000ull;
    static constexpr Types::U64 EPSS_REG_DOMAIN_STATE = 0x020ull;
    static constexpr Types::U64 EPSS_REG_FREQ_LUT = 0x100ull;
    static constexpr Types::U64 EPSS_REG_VOLT_LUT = 0x200ull;
    static constexpr Types::U64 EPSS_REG_PERF_STATE = 0x320ull;
    static constexpr Types::U64 EPSS_REG_CYCLE_COUNTER = 0x3C4ull;
    static constexpr Types::U32 EPSS_CYCLE_COUNTER_SLOTS = 4;
    static constexpr Types::U32 EPSS_LUT_ROWS = 40;
    static constexpr Types::U32 EPSS_LUT_SOURCE_PLL = 1u << 30;
    static constexpr Types::U32 EPSS_LUT_CORE_SHIFT = 16;
    static constexpr Types::U32 EPSS_LUT_L_VALUE_MASK = 0xFFu;
    static constexpr Types::U32 EPSS_XO_KHZ = 19200;

    static constexpr Types::U32 RSC_MAX_TCS = 10;
    static constexpr Types::U32 RSC_MAX_CMDS_PER_TCS = 16;

    static constexpr Types::U64 RSC_DRV_ID = 0x00ull;
    static constexpr Types::U64 RSC_DRV_SOLVER_CONFIG = 0x04ull;
    static constexpr Types::U64 RSC_DRV_PRNT_CHLD_CONFIG = 0x0Cull;
#if defined(DM2Q_SOC_YUPIK)
    // The M52's RSC is version 2.7 (lahaina generation), the S23's is 3.0; see the TCS layout below.
    static constexpr Types::U32 RSC_DRV_ID_VALUE = (2u << 16) | (7u << 8);
#else
    static constexpr Types::U32 RSC_DRV_ID_VALUE = 3u << 16;
#endif
    static constexpr Types::U32 RSC_PRNT_CHLD_CONFIG_VALUE = (16u << 27) | (10u << 12) | (3u << 6) | 4u;

    static constexpr Types::U64 TCS_IRQ_ENABLE = 0x00ull;
    static constexpr Types::U64 TCS_IRQ_STATUS = 0x04ull;
    static constexpr Types::U64 TCS_IRQ_CLEAR = 0x08ull;
    static constexpr Types::U64 TCS_REGION_BASE = 0x10ull;
    static constexpr Types::U64 TCS_STRIDE = 672ull;
#if defined(DM2Q_SOC_YUPIK)
    // RSC 2.7 per-TCS registers (rpmh-rsc's rpmh_rsc_reg_offset_ver_2_7). The M52 kernel writes
    // RSC_DRV_CONTROL at 0x14 and polls it back until it reads what it wrote, with no time limit,
    // so a 3.0 layout here hangs its first triggered (AMC) request.
    static constexpr Types::U64 TCS_CMD_WAIT_FOR_CMPL = 0x10ull;
    static constexpr Types::U64 TCS_CONTROL = 0x14ull;
    static constexpr Types::U64 TCS_STATUS = 0x18ull;
    static constexpr Types::U64 TCS_CMD_ENABLE = 0x1Cull;
    static constexpr Types::U64 TCS_CMD_MSGID = 0x30ull;
    static constexpr Types::U64 TCS_CMD_OFFSET = 20ull;
#else
    // RSC 3.0 per-TCS registers (rpmh_rsc_reg_offset_ver_3_0).
    static constexpr Types::U64 TCS_CMD_WAIT_FOR_CMPL = 0x20ull;
    static constexpr Types::U64 TCS_CONTROL = 0x24ull;
    static constexpr Types::U64 TCS_STATUS = 0x28ull;
    static constexpr Types::U64 TCS_CMD_ENABLE = 0x2Cull;
    static constexpr Types::U64 TCS_CMD_MSGID = 0x34ull;
    static constexpr Types::U64 TCS_CMD_OFFSET = 24ull;
#endif

    static constexpr Types::U32 TCS_AMC_MODE_ENABLE = 1u << 16;
    static constexpr Types::U32 TCS_AMC_MODE_TRIGGER = 1u << 24;
    static constexpr Types::U32 TCS_STATUS_IDLE = 1u;
    static constexpr Types::U32 CMD_STATUS_ISSUED = 1u << 8;
    static constexpr Types::U32 CMD_STATUS_COMPL = 1u << 16;

    static constexpr Types::U32 APPS_RSC_DRV_STRIDE = 0x10000u;
    static constexpr Types::U32 APPS_RSC_TCS_OFFSET = 0xD00u;
    static constexpr Types::U32 CAM_RSC_DRV_STRIDE = 0x1000u;
    static constexpr Types::U32 CAM_RSC_TCS_OFFSET = 0x520u;
    static constexpr Types::U32 DISP_RSC_DRV_STRIDE = 0x10000u;
    static constexpr Types::U32 DISP_RSC_TCS_OFFSET = 0x1C00u;

    struct Config
    {
        bool registerMmio;
    };

    Config DefaultConfig();

    Types::Status Initialise(const Config& config);
    void Shutdown();
    void Reset();

    bool IsInitialised();

    const char* BlockName(Block block);
    Types::GuestPhys BlockBase(Block block);
    Types::U64 BlockSize(Block block);
    Types::I32 BlockInterruptId(Block block);
    Irq::Line InterruptLine(Block block);

    Types::U64 Read(Block block, Types::U64 offset, Types::AccessSize size, Types::Status& status);
    void Write(Block block, Types::U64 offset, Types::U64 value, Types::AccessSize size, Types::Status& status);

    Types::U32 EpssFrequencyKhz(Types::U32 domain);

    Types::U64 StateBytes();
    bool SaveState(Types::U8* buffer, Types::U64 bytes);
    bool RestoreState(const Types::U8* buffer, Types::U64 bytes);
}
