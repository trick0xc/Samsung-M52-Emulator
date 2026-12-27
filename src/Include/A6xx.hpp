#pragma once

#include "Types.hpp"

// O Adreno 642L do M52 é um a6xx; o rasterizador foi escrito para o a7xx do S23. Dos registradores que ele usa, 23 mudam entre
// as duas gerações (comparação feita com o a6xx.xml do Mesa). A maioria só muda de endereço: o fluxo de comandos do a6xx é
// gravado direto no endereço que o rasterizador lê. O resto (campos que mudam de registrador) é derivado antes de cada desenho.
namespace A6xx
{
    struct Alias
    {
        Types::U32 first;
        Types::U32 count;
        Types::U32 target;
    };

    static constexpr Alias ALIASES[] = {
        { 0xB800u, 1u, 0xA827u },  // SP_VS_CONST_CONFIG
        { 0xB983u, 4u, 0xA9C8u },  // SP_REG_PROG_ID_0..3
        { 0xB987u, 1u, 0xA9CDu },  // SP_CS_CONST_CONFIG
        { 0xB990u, 7u, 0xA9D4u },  // SP_CS_NDRANGE_0..6
        { 0xB998u, 4u, 0xA9DBu },  // SP_CS_WGE_CNTL, SP_CS_KERNEL_GROUP_X/Y/Z
        { 0xACC0u, 1u, 0xA9BFu },  // SP_A2D_OUTPUT_INFO
        { 0xA9F2u, 2u, 0xA9F8u },  // SP_CS_UAV_BASE
        { 0xAB10u, 10u, 0xAB0Au }, // SP_GFX_BINDLESS_BASE[5]
        { 0xB4C0u, 13u, 0xB2C0u }, // TPL1_A2D_SRC_TEXTURE_*
        { 0xB4D1u, 1u, 0xB2D1u },  // SP_WINDOW_OFFSET, que no a7xx o blit 2D lê em TPL1_A2D_WINDOW_OFFSET
        { 0xBB10u, 1u, 0xAB03u },  // SP_PS_CONST_CONFIG
    };

    inline Types::U32 Canonical(Types::U32 reg)
    {
        if (reg < 0xA9F2u || reg > 0xBB10u) return reg;

        for (const Alias& alias : ALIASES)
        {
            if (reg - alias.first < alias.count) return alias.target + (reg - alias.first);
        }

        return reg;
    }

    static constexpr Types::U32 RB_CNTL = 0x8800u;
    static constexpr Types::U32 RB_CNTL_BUFFERS_SHIFT = 22u; // 0 = GMEM, 3 = memória do sistema
    static constexpr Types::U32 RB_RENDER_CNTL_FLAG_DEPTH = 14u;
    static constexpr Types::U32 RB_RENDER_CNTL_FLAG_MRTS = 16u;
    static constexpr Types::U32 RB_NC_MODE_CNTL = 0x8E08u;

    static constexpr Types::U32 VSC_CHANNEL_VISIBILITY = 0x0C38u;
    static constexpr Types::U32 VSC_CHANNELS = 32u;

    static constexpr Types::U32 EVENT_TIMESTAMP = 1u << 30;
    static constexpr Types::U32 EVENT_INTERRUPT = 1u << 31;
    static constexpr Types::U32 EVENT_ZPASS_DONE = 0x15u;

    inline Types::U32 HighestBankBit(Types::U32 ncMode)
    {
        return 13u + (((ncMode >> 1) & 3u) | (((ncMode >> 10) & 1u) << 2));
    }

    // Registradores do CP usados pelo ringbuffer (a6xx_reg.h do kernel do M52), em dwords a partir de 0x3d00000.
    static constexpr Types::U32 RBBM_INT_CLEAR_CMD = 0x037u;
    static constexpr Types::U32 RBBM_INT_0_MASK = 0x038u;
    static constexpr Types::U32 RBBM_SW_RESET_CMD = 0x043u;
    static constexpr Types::U32 RBBM_INT_0_STATUS = 0x201u;
    static constexpr Types::U32 RBBM_PERFCTR_SRAM_INIT_STATUS = 0x50Fu;
    static constexpr Types::U32 CP_RB_BASE = 0x800u;
    static constexpr Types::U32 CP_RB_BASE_HI = 0x801u;
    static constexpr Types::U32 CP_RB_CNTL = 0x802u;
    static constexpr Types::U32 CP_RB_RPTR_ADDR = 0x804u;
    static constexpr Types::U32 CP_RB_RPTR = 0x806u;
    static constexpr Types::U32 CP_RB_WPTR = 0x807u;
    static constexpr Types::U32 CP_SQE_CNTL = 0x808u;
    static constexpr Types::U32 CP_CONTEXT_SWITCH_CNTL = 0x8A0u;
    static constexpr Types::U32 CP_CONTEXT_SWITCH_SMMU_INFO = 0x8A1u;
    static constexpr Types::U32 CP_CONTEXT_SWITCH_RESTORE_ADDR = 0x8A3u;
    static constexpr Types::U32 CP_CONTEXT_SWITCH_LEVEL_STATUS = 0x8ABu;
    // Guardado no espelho dos registradores (dwords sem uso no a6xx) para entrar no snapshot sem mudar o formato dele.
    static constexpr Types::U32 SHADOW_SAVE_ADDR = 0x8B0u;

    static constexpr Types::U32 INT_CP_SW = 1u << 8;
    static constexpr Types::U32 INT_CP_CACHE_FLUSH_TS = 1u << 20;

    static constexpr Types::U32 GMU_PWR_COL_KEEPALIVE = 0x1F8C3u;
    static constexpr Types::U32 GMU_PWR_COL_PREEMPT_KEEPALIVE = 0x1F8C4u;
    static constexpr Types::U32 GMU_AO_HOST_INTERRUPT_CLR = 0x23B04u;
    static constexpr Types::U32 GMU_AHB_FENCE_STATUS = 0x23B13u;
    static constexpr Types::U32 GMU_RBBM_INT_UNMASKED_STATUS = 0x23B15u;
    // SPTPRAC_POWER_OFF | SP_CLK_OFF | GX_GDSC_POWER_OFF | GX_CLK_OFF
    static constexpr Types::U32 GFX_PWR_CLK_OFF = (1u << 2) | (1u << 4) | (1u << 6) | (1u << 7);

    // struct a6xx_cp_preemption_record e struct a6xx_cp_smmu_info, em bytes.
    static constexpr Types::U32 RECORD_INFO = 4u;
    static constexpr Types::U32 RECORD_CNTL = 16u;
    static constexpr Types::U32 RECORD_RPTR = 20u;
    static constexpr Types::U32 RECORD_WPTR = 24u;
    static constexpr Types::U32 RECORD_RPTR_ADDR = 32u;
    static constexpr Types::U32 RECORD_RBASE = 40u;
    static constexpr Types::U32 RECORD_MAGIC = 0xAE399D6Eu;
    static constexpr Types::U32 SMMU_INFO_TTBR0 = 8u;
    static constexpr Types::U32 SMMU_INFO_MAGIC = 0x241350D5u;

    static constexpr Types::U32 PSEUDO_NON_SECURE_SAVE_ADDR = 1u;
    static constexpr Types::U32 RINGS = 4u;
}
