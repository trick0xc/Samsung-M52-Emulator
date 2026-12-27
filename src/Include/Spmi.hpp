#pragma once

#include "Types.hpp"
#include "Irq.hpp"
#include "PmicPbs.hpp"

namespace Spmi
{
    static constexpr Types::U32 MAX_CHANNELS = 1024;
    static constexpr Types::U32 MAX_SLAVES = 16;
    static constexpr Types::U32 MAX_PERIPHS = 256;
    static constexpr Types::U32 PERIPH_SIZE = 256;
    static constexpr Types::U32 PPID_COUNT = MAX_SLAVES * MAX_PERIPHS;
    static constexpr Types::U32 ACC_STATUS_WORDS = MAX_CHANNELS / 32;
    static constexpr Types::U16 APID_INVALID = 0xFFFFu;

    static constexpr Types::U32 VERSION_V5 = 0x50000000u;
    static constexpr Types::U32 VERSION_V7 = 0x70010000u;
    // Valor que o árbitro do SM7325 entrega: "PMIC arbiter version v5 (0x50020000)" no log de boot público de um
    // Yupik QRD (o SM8350 dá o mesmo). O do M52 não foi medido (o dmesg do aparelho começa nos 85 s).
    static constexpr Types::U32 VERSION_V5_YUPIK = 0x50020000u;

    // Árbitro v5 (perfil yupik). Offsets tirados da desmontagem do spmi-pmic-arb do kernel do M52
    // (5.4.233-qgki, tabela de ops "v5"), não do upstream:
    //   versão          readl(core + 0); <= 0x2000ffff é v1, depois só o nibble alto conta (>= 5 é v5)
    //   mapa de APID    core + 0x900 + 4n, enquanto o offset couber na janela core (0x1100 -> 512 APIDs);
    //                   PPID nos bits 19:8, bit 24 = dono da IRQ
    //   dono            cnfg + 0x700 + 4n, & 7; escrita só sai se o dono for o EE do nó (qcom,ee = 0)
    //   canal RW        chnls + 0x10000 * apid (CMD 0, STATUS 8, WDATA 0x10/0x14), escritas
    //   observador      obsrvr + 0x10000 * ee + 0x80 * apid (CMD 0, STATUS 8, RDATA 0x18/0x1C), leituras
    //   PIC             chnls + 0x10000 * apid + 0x100 (ACC_ENABLE) / 0x104 (STATUS) / 0x108 (CLEAR)
    //   acumulador      intr + 0x10000 * ee + 4 * palavra
    //   STATUS          bit 0 DONE, 1 FAILURE, 2 DENIED, 3 DROPPED; 1000 voltas de 1 us até dar -ETIMEDOUT
    static constexpr Types::U32 V5_MAX_APIDS = 512;
    static constexpr Types::U64 V5_CORE_VERSION = 0x0ull;
    static constexpr Types::U64 V5_CORE_APID_MAP = 0x900ull;
    static constexpr Types::U64 V5_CNFG_OWNER = 0x700ull;
    static constexpr Types::U32 V5_OWNER_MASK = 0x7u;
    static constexpr Types::U64 V5_CHNL_STRIDE = 0x10000ull;
    static constexpr Types::U64 V5_OBSRVR_EE_STRIDE = 0x10000ull;
    static constexpr Types::U64 V5_OBSRVR_APID_STRIDE = 0x80ull;
    static constexpr Types::U64 V5_INTR_EE_STRIDE = 0x10000ull;
    static constexpr Types::U32 V5_APPS_EE = 0;
    // Escravo ausente: o barramento não reconhece a transação e o árbitro conclui com DONE|FAILURE (-EIO no kernel),
    // como o pmr735a@4 do Yupik QRD ("read ... failed", probe -5).
    static constexpr Types::U32 V5_ABSENT_SLAVE_STATUS = (1u << 0) | (1u << 1);

    static constexpr Types::U64 REG_VERSION = 0x0000ull;
    static constexpr Types::U64 REG_FEATURES = 0x0004ull;
    static constexpr Types::U64 REG_FEATURES1 = 0x0008ull;

    static constexpr Types::U64 CORE_WINDOW_END = 0x1000ull;
    static constexpr Types::U64 MAPPING_TABLE_BASE = 0x0B00ull;
    static constexpr Types::U32 MAPPING_TABLE_SIZE = 256;
    static constexpr Types::U64 MAPPING_TABLE_END = MAPPING_TABLE_BASE + static_cast<Types::U64>(MAPPING_TABLE_SIZE) * 4ull;

    static constexpr Types::U64 APID_MAP_BASE = 0x2000ull;
    static constexpr Types::U64 APID_MAP_END = APID_MAP_BASE + static_cast<Types::U64>(MAX_CHANNELS) * 4ull;
    static constexpr Types::U32 APID_MAP_PPID_SHIFT = 8;
    static constexpr Types::U32 APID_MAP_PPID_MASK = 0xFFFu;
    static constexpr Types::U32 APID_MAP_IRQ_OWNER = 1u << 24;
    static constexpr Types::U64 APID_OWNER_BASE = 0x2D000ull;
    static constexpr Types::U64 APID_OWNER_END = APID_OWNER_BASE + static_cast<Types::U64>(MAX_CHANNELS) * 4ull;

    static constexpr Types::U64 INTR_BASE = 0xC0000ull;
    static constexpr Types::U64 INTR_END = 0xE0000ull;
    static constexpr Types::U64 INTR_EE_STRIDE = 0x1000ull;

    static constexpr Types::U64 OBSERVER_BASE = 0x40000ull;
    static constexpr Types::U64 OBSERVER_SIZE = 0x80000ull;
    static constexpr Types::U64 OBSERVER_STRIDE = 0x20ull;

    static constexpr Types::U64 CHANNEL_BASE = 0x100000ull;
    static constexpr Types::U64 CHANNEL_WINDOW_SIZE = 0x400000ull;
    static constexpr Types::U64 CHANNEL_STRIDE = 0x1000ull;

    static constexpr Types::U64 LEGACY_BASE = 0x10000ull;
    static constexpr Types::U64 LEGACY_SIZE = 0x80000ull;
    static constexpr Types::U64 LEGACY_STRIDE = 0x80ull;

    static constexpr Types::U64 CHNL_CMD = 0x00ull;
    static constexpr Types::U64 CHNL_CONFIG = 0x04ull;
    static constexpr Types::U64 CHNL_STATUS = 0x08ull;
    static constexpr Types::U64 CHNL_WDATA0 = 0x10ull;
    static constexpr Types::U64 CHNL_WDATA1 = 0x14ull;
    static constexpr Types::U64 CHNL_RDATA0 = 0x18ull;
    static constexpr Types::U64 CHNL_RDATA1 = 0x1Cull;

    static constexpr Types::U64 PIC_ACC_ENABLE = 0x100ull;
    static constexpr Types::U64 PIC_IRQ_STATUS = 0x104ull;
    static constexpr Types::U64 PIC_IRQ_CLEAR = 0x108ull;
    static constexpr Types::U32 PIC_ACC_ENABLE_BIT = 1u << 0;

    static constexpr Types::U32 STATUS_DONE = 1u << 0;
    static constexpr Types::U32 STATUS_FAILURE = 1u << 1;
    static constexpr Types::U32 STATUS_DENIED = 1u << 2;
    static constexpr Types::U32 STATUS_DROPPED = 1u << 3;

    static constexpr Types::U32 CMD_OPCODE_SHIFT = 27;
    static constexpr Types::U32 CMD_OPCODE_MASK = 0x1Fu;
    static constexpr Types::U32 CMD_PRIORITY_SHIFT = 26;
    static constexpr Types::U32 CMD_SID_SHIFT = 20;
    static constexpr Types::U32 CMD_ADDR_SHIFT = 4;
    static constexpr Types::U32 CMD_BC_SHIFT = 0;
    static constexpr Types::U32 CMD_BC_MASK = 0x7u;

    static constexpr Types::U32 OP_EXT_WRITEL = 0;
    static constexpr Types::U32 OP_EXT_READL = 1;
    static constexpr Types::U32 OP_EXT_WRITE = 2;
    static constexpr Types::U32 OP_EXT_READ = 13;
    static constexpr Types::U32 OP_WRITE = 14;
    static constexpr Types::U32 OP_READ = 15;
    static constexpr Types::U32 OP_ZERO_WRITE = 16;

    static constexpr Types::U8 QPNPINT_RT_STS = 0x10;
    static constexpr Types::U8 QPNPINT_SET_TYPE = 0x11;
    static constexpr Types::U8 QPNPINT_POLARITY_HIGH = 0x12;
    static constexpr Types::U8 QPNPINT_POLARITY_LOW = 0x13;
    static constexpr Types::U32 PON_SID = 0;
    static constexpr Types::U32 PON_PERIPH = 0x13;
    static constexpr Types::U32 PON_KPDPWR_IRQ = 7;
    static constexpr Types::U32 PON_RESIN_IRQ = 6;
    static constexpr Types::U32 VOLUME_UP_SID = 1;
    static constexpr Types::U32 VOLUME_UP_PERIPH = 0x8D;
    static constexpr Types::U32 GPIO_INPUT_IRQ = 0;
    static constexpr Types::U32 PON_PBS_PERIPH = 0x08;
    static constexpr Types::U8 PERIPH_DIG_MINOR = 0x00;
    static constexpr Types::U8 PERIPH_DIG_MAJOR = 0x01;
    static constexpr Types::U8 TRILED_DIG_MINOR = 0x00;
    static constexpr Types::U8 TRILED_DIG_MAJOR = 0x01;
    static constexpr Types::U8 PERIPH_TYPE = 0x04;
    static constexpr Types::U8 PERIPH_SUBTYPE = 0x05;
    static constexpr Types::U8 PON_TYPE_VALUE = 0x01;
    static constexpr Types::U8 PON_SUBTYPE_GEN3_PBS = 0x08;
    static constexpr Types::U8 PON_SUBTYPE_GEN3_HLOS = 0x09;
    static constexpr Types::U8 PON_PBS_SEQUENCE_STATUS = 0xDA;
    static constexpr Types::U8 PON_SEQUENCE_COMPLETE = 0x04;
    static constexpr Types::U8 QPNPINT_LATCHED_CLR = 0x14;
    static constexpr Types::U8 QPNPINT_EN_SET = 0x15;
    static constexpr Types::U8 QPNPINT_EN_CLR = 0x16;
    static constexpr Types::U8 QPNPINT_LATCHED_STS = 0x18;

    static constexpr Types::U8 GPIO_STATUS = 0x10;
    static constexpr Types::U8 GPIO_STATUS_VAL = 1u << 0;
    static constexpr Types::U8 GPIO_BANK_COUNT = 12;
    static constexpr Types::U8 GPIO_BANK_BASE_LOW = 0x88;
    static constexpr Types::U8 GPIO_BANK_BASE_HIGH = 0xB8;
    static constexpr Types::U8 GPIO_TYPE_VALUE = 0x10;
#if defined(DM2Q_SOC_YUPIK)
    // O pinctrl-spmi-gpio do kernel do M52 só aceita os subtipos 0x01, 0x05, 0x09, 0x0D, 0x10 e 0x11 (tabela de saltos
    // indexada por subtipo-1); o 0x12 (LV_VIN2) do SM8550 dá "unknown GPIO type" e a probe não vincula. O subtipo de
    // cada banco fica em GPIO_BANKS (Spmi.cpp).
    static constexpr Types::U8 GPIO_SUBTYPE_LV = 0x10;
    static constexpr Types::U8 GPIO_SUBTYPE_MV = 0x11;
    static constexpr Types::U8 GPIO_SUBTYPE_VALUE = GPIO_SUBTYPE_LV;
#else
    static constexpr Types::U8 GPIO_SUBTYPE_VALUE = 0x12;
#endif

    static constexpr Types::U8 ADC_SDAM0 = 0x90;
    static constexpr Types::U8 ADC_SDAM1 = 0x91;
    static constexpr Types::U8 ADC_HS = 0x45;
    static constexpr Types::U8 ADC_HS_READY = 1u << 0;
    static constexpr Types::U8 ADC_STATUS1 = 0x46;
    static constexpr Types::U8 ADC_STATUS1_EOC = 1u << 0;
    static constexpr Types::U8 ADC_EOC_STS = 0x4A;
    static constexpr Types::U8 ADC_EOC_CHAN_0 = 1u << 0;
    static constexpr Types::U8 ADC_EOC_CLR = 0x4B;
    static constexpr Types::U8 ADC_SID = 0x4F;
    static constexpr Types::U8 ADC_SID_MASK = 0x0F;
    static constexpr Types::U8 ADC_PERPH_CH = 0x50;
    static constexpr Types::U8 ADC_CHAN_CONV_REQ = 1u << 7;
    static constexpr Types::U8 ADC_CH_SEL_CTL = 0x54;
    static constexpr Types::U8 ADC_CH0_DATA0 = 0x5C;
    static constexpr Types::U8 ADC_CH0_DATA1 = 0x5D;
    static constexpr Types::U8 ADC_CONV_REQ = 0xE5;
    static constexpr Types::U8 ADC_CONV_REQ_REQ = 1u << 0;
    static constexpr Types::U32 ADC_IRQ_EOC = 1;

#if defined(DM2Q_SOC_YUPIK)
    // vadc@3100 do PMK8350 (qcom,spmi-adc7, SID 0 periférico 0x31): registradores do adc7_do_conversion do kernel 5.4.
    // O pedido de conversão vai em CONV_REQ (bit 7); o término chega pela IRQ do periférico (hwirq 0, "eoc-int-en-set",
    // dtb <0 0x31 0 1>), que o adc5_isr só usa para completar a completion da espera (504 ms de timeout sem ela).
    static constexpr Types::U8 ADC7_PERIPH = 0x31;
    static constexpr Types::U8 ADC7_STATUS1 = 0x08;
    static constexpr Types::U8 ADC7_STATUS1_EOC = 1u << 0;
    static constexpr Types::U8 ADC7_CFG_SID = 0x42;
    static constexpr Types::U8 ADC7_CFG_CHAN = 0x44;
    static constexpr Types::U8 ADC7_CONV_REQ = 0x47;
    static constexpr Types::U8 ADC7_CONV_REQ_START = 1u << 7;
    static constexpr Types::U8 ADC7_DATA0 = 0x50;
    static constexpr Types::U8 ADC7_DATA1 = 0x51;
    static constexpr Types::U32 ADC7_IRQ_EOC = 0;
    static constexpr Types::U8 ADC7_CFG_SID_SHIFT = 4;
    static constexpr Types::U8 ADC7_CFG_SID_MASK = 0x0F;

    static constexpr Types::U16 ADC7_CODE_REF_GND = 0x0000;
    static constexpr Types::U16 ADC7_CODE_VREF_1P25 = 0x4B43;
    static constexpr Types::U16 ADC7_CODE_DIE_TEMP = 0x254E;
    static constexpr Types::U16 ADC7_CODE_XO_THERM = 0x1CCF;
    static constexpr Types::U16 ADC7_CODE_THERM = 0x2000;
    static constexpr Types::U16 ADC7_CODE_VPH_PWR = 0x4F46;
    static constexpr Types::U8 ADC7_CHAN_REF_GND = 0x00;
    static constexpr Types::U8 ADC7_CHAN_VREF_1P25 = 0x01;
    static constexpr Types::U8 ADC7_CHAN_DIE_TEMP = 0x03;
    static constexpr Types::U8 ADC7_CHAN_XO_THERM = 0x44;
    static constexpr Types::U8 ADC7_CHAN_VPH_PWR = 0x8E;
    static constexpr Types::U32 ADC7_SID_PM7325 = 1;
#endif

    static constexpr Types::U8 ADC_SID_PMK8550 = 0;
    static constexpr Types::U8 ADC_SID_PM8550 = 1;
    static constexpr Types::U8 ADC_SID_PM8550VS_C = 2;
    static constexpr Types::U8 ADC_SID_PM8550VS_D = 3;
    static constexpr Types::U8 ADC_SID_PM8550VS_E = 4;
    static constexpr Types::U8 ADC_SID_PM8550VE = 5;
    static constexpr Types::U8 ADC_SID_PM8550VS_G = 6;

    static constexpr Types::U8 ADC_CHAN_OFFSET_REF = 0x00;
    static constexpr Types::U8 ADC_CHAN_1P25VREF = 0x01;
    static constexpr Types::U8 ADC_CHAN_DIE_TEMP = 0x03;
    static constexpr Types::U8 ADC_CHAN_AMUX1_THM_100K_PU = 0x44;
    static constexpr Types::U8 ADC_CHAN_AMUX2_THM_100K_PU = 0x45;
    static constexpr Types::U8 ADC_CHAN_AMUX3_THM_100K_PU = 0x46;
    static constexpr Types::U8 ADC_CHAN_AMUX5_THM_100K_PU = 0x48;
    static constexpr Types::U8 ADC_CHAN_AMUX6_THM_100K_PU = 0x49;
    static constexpr Types::U8 ADC_CHAN_AMUX4_GPIO_100K_PU = 0x4D;
    static constexpr Types::U8 ADC_CHAN_VPH_PWR = 0x8E;

    static constexpr Types::U16 ADC_INVALID_CODE = 0x8000;

    static constexpr Types::U16 ADC_CODE_OFFSET_REF = 0x0000;
    static constexpr Types::U16 ADC_CODE_VREF_1P25 = 0x4B43;
    static constexpr Types::U16 ADC_CODE_VPH_PWR = 0x4F46;
    static constexpr Types::U16 ADC_CODE_DIE_TEMP = 0x254E;
    static constexpr Types::U16 ADC_CODE_XO_THERM = 0x1CCF;
    static constexpr Types::U16 ADC_CODE_BATT_THERM = 0x200D;
    static constexpr Types::U16 ADC_CODE_USB_THERM = 0x1F40;
    static constexpr Types::U16 ADC_CODE_CHG_THERM = 0x1DBD;
    static constexpr Types::U16 ADC_CODE_AP_THERM = 0x1A17;
    static constexpr Types::U16 ADC_CODE_CF_THERM = 0x1D8B;
    static constexpr Types::U16 ADC_CODE_CP_THERM = 0x1C8B;
    static constexpr Types::U16 ADC_CODE_PA_THERM = 0x1BFC;
    static constexpr Types::U16 ADC_CODE_WF_THERM = 0x1E05;
    static constexpr Types::U16 ADC_CODE_VBATT = 0x4D45;
    static constexpr Types::U16 ADC_CODE_NO_INPUT = 0x0000;
    static constexpr Types::U16 ADC_CODE_BATT_THERM_PU_30K = 0x3138;
    static constexpr Types::U16 ADC_CODE_BATT_THERM_PU_400K = 0x0CCD;
    static constexpr Types::U16 ADC_CODE_BATT_ID_PU_100K = 0x0BA3;
    static constexpr Types::U16 ADC_CODE_BATT_ID_PU_30K = 0x1000;
    static constexpr Types::U16 ADC_CODE_BATT_ID_PU_400K = 0x018F;
    static constexpr Types::U16 ADC_CODE_HW_ID = 0x2000;

    static constexpr Types::U8 ADC_SID_PM8550B = 7;
    static constexpr Types::U8 ADC_CHAN_AMUX3 = 0x06;
    static constexpr Types::U8 ADC_CHAN_CHG_TEMP = 0x10;
    static constexpr Types::U8 ADC_CHAN_USB_IN_V = 0x11;
    static constexpr Types::U8 ADC_CHAN_VWLS = 0x12;
    static constexpr Types::U8 ADC_CHAN_USB_IN_I = 0x17;
    static constexpr Types::U8 ADC_CHAN_AMUX1_THM_30K_PU = 0x24;
    static constexpr Types::U8 ADC_CHAN_AMUX2_THM_30K_PU = 0x25;
    static constexpr Types::U8 ADC_CHAN_AMUX4_THM_100K_PU = 0x47;
    static constexpr Types::U8 ADC_CHAN_AMUX1_THM_400K_PU = 0x64;
    static constexpr Types::U8 ADC_CHAN_AMUX2_THM_400K_PU = 0x65;
    static constexpr Types::U8 ADC_CHAN_VBATT = 0x8F;
    static constexpr Types::U8 ADC_CHAN_VBATT_2S_MID = 0x96;

    struct AdcChannel
    {
        Types::U8 sid;
        Types::U8 channel;
        Types::U16 code;
    };

    static constexpr AdcChannel ADC_CHANNELS[] = {
        { ADC_SID_PMK8550, ADC_CHAN_OFFSET_REF, ADC_CODE_OFFSET_REF },
        { ADC_SID_PMK8550, ADC_CHAN_1P25VREF, ADC_CODE_VREF_1P25 },
        { ADC_SID_PMK8550, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PMK8550, ADC_CHAN_AMUX1_THM_100K_PU, ADC_CODE_XO_THERM },
        { ADC_SID_PMK8550, ADC_CHAN_AMUX2_THM_100K_PU, ADC_CODE_BATT_THERM },
        { ADC_SID_PMK8550, ADC_CHAN_AMUX3_THM_100K_PU, ADC_CODE_CF_THERM },
        { ADC_SID_PMK8550, ADC_CHAN_AMUX6_THM_100K_PU, ADC_CODE_PA_THERM },
        { ADC_SID_PM8550, ADC_CHAN_OFFSET_REF, ADC_CODE_OFFSET_REF },
        { ADC_SID_PM8550, ADC_CHAN_1P25VREF, ADC_CODE_VREF_1P25 },
        { ADC_SID_PM8550, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550, ADC_CHAN_AMUX1_THM_100K_PU, ADC_CODE_USB_THERM },
        { ADC_SID_PM8550, ADC_CHAN_AMUX2_THM_100K_PU, ADC_CODE_CHG_THERM },
        { ADC_SID_PM8550, ADC_CHAN_AMUX5_THM_100K_PU, ADC_CODE_AP_THERM },
        { ADC_SID_PM8550, ADC_CHAN_AMUX6_THM_100K_PU, ADC_CODE_CP_THERM },
        { ADC_SID_PM8550, ADC_CHAN_AMUX4_GPIO_100K_PU, ADC_CODE_WF_THERM },
        { ADC_SID_PM8550, ADC_CHAN_VPH_PWR, ADC_CODE_VPH_PWR },
        { ADC_SID_PM8550VS_C, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550VS_D, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550VS_E, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550VE, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550VS_G, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550B, ADC_CHAN_OFFSET_REF, ADC_CODE_OFFSET_REF },
        { ADC_SID_PM8550B, ADC_CHAN_1P25VREF, ADC_CODE_VREF_1P25 },
        { ADC_SID_PM8550B, ADC_CHAN_DIE_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX3, ADC_CODE_HW_ID },
        { ADC_SID_PM8550B, ADC_CHAN_CHG_TEMP, ADC_CODE_DIE_TEMP },
        { ADC_SID_PM8550B, ADC_CHAN_USB_IN_V, ADC_CODE_NO_INPUT },
        { ADC_SID_PM8550B, ADC_CHAN_VWLS, ADC_CODE_NO_INPUT },
        { ADC_SID_PM8550B, ADC_CHAN_USB_IN_I, ADC_CODE_NO_INPUT },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX1_THM_30K_PU, ADC_CODE_BATT_THERM_PU_30K },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX2_THM_30K_PU, ADC_CODE_BATT_ID_PU_30K },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX1_THM_100K_PU, ADC_CODE_BATT_THERM },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX2_THM_100K_PU, ADC_CODE_BATT_ID_PU_100K },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX4_THM_100K_PU, ADC_CODE_HW_ID },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX1_THM_400K_PU, ADC_CODE_BATT_THERM_PU_400K },
        { ADC_SID_PM8550B, ADC_CHAN_AMUX2_THM_400K_PU, ADC_CODE_BATT_ID_PU_400K },
        { ADC_SID_PM8550B, ADC_CHAN_VPH_PWR, ADC_CODE_VPH_PWR },
        { ADC_SID_PM8550B, ADC_CHAN_VBATT, ADC_CODE_VBATT },
        { ADC_SID_PM8550B, ADC_CHAN_VBATT_2S_MID, ADC_CODE_VBATT }
    };

    static constexpr Types::U32 ADC_CHANNEL_COUNT = sizeof(ADC_CHANNELS) / sizeof(ADC_CHANNELS[0]);

    static constexpr Types::U8 SDAM_REG_SIZE = 0x44;
#if defined(DM2Q_SOC_YUPIK)
    // O qcom-spmi-sdam do M52 faz tamanho = SDAM_SIZE * 32 e aceita dados de 0x40 a 0x40+tamanho-1, mais 0xE5/0xE6
    // (gatilhos do PBS) à parte. 4 blocos = 128 bytes: é o "SDAM base=0x.. size=128" dos logs de boot públicos de um
    // Yupik QRD e de um SM8350 (mesmo PMK8350). No M52 não foi medido (sem nvmem no sysfs, dmesg começa nos 85 s).
    static constexpr Types::U8 SDAM_SIZE_BLOCKS = 4;
#else
    static constexpr Types::U8 SDAM_SIZE_BLOCKS = 6;
#endif
    static constexpr Types::U8 SDAM_REG_PUSH_PTR = 0x46;
    static constexpr Types::U8 SDAM_FIFO_DATA_START = 0x4B;

    static constexpr Types::U8 RTC_PERIPH = 0x61;
    static constexpr Types::U8 RTC_CTRL = 0x46;
    static constexpr Types::U8 RTC_READ = 0x48;
    static constexpr Types::U8 RTC_ENABLE = 0x80;
#if defined(DM2Q_SOC_YUPIK)
    // O kernel do M52 usa o contador como tempo Unix. Na partida o rtc_hctosys da Samsung põe sempre o ano 2021; a rede acerta.
    static constexpr Types::U64 RTC_POWER_ON_EPOCH = 0;
#else
    static constexpr Types::U64 RTC_POWER_ON_EPOCH = 1577836800;
#endif

    static constexpr Types::U8 REVID_PERIPH = 0x01;
    static constexpr Types::U8 PMIC_TYPE_VALUE = 0x51;
    static constexpr Types::U8 REVID_SUBTYPE = 0x05;
    static constexpr Types::U8 REVID_SLAVE_COUNT = 0x06;
    static constexpr Types::U8 PMIC_SLAVES_PER_DEVICE = 1;

    static constexpr Types::U8 PMIC_SUBTYPE_PM8010 = 0x41;
    static constexpr Types::U8 PMIC_SUBTYPE_PM8550VS = 0x45;
    static constexpr Types::U8 PMIC_SUBTYPE_PM8550VE = 0x46;
    static constexpr Types::U8 PMIC_SUBTYPE_PM8550B = 0x47;
    static constexpr Types::U8 PMIC_SUBTYPE_PMR735D = 0x48;
    static constexpr Types::U8 PMIC_SUBTYPE_PM8550 = 0x49;
    static constexpr Types::U8 PMIC_SUBTYPE_PMK8550 = 0x4A;

    struct SlaveModel
    {
        Types::U8 sid;
        Types::U8 subtype;
        Types::U8 major;
        Types::U8 minor;
    };

    static constexpr Types::U8 REVID_REV2 = 0x01;
    static constexpr Types::U8 REVID_REV3_MINOR = 0x02;
    static constexpr Types::U8 REVID_REV4_MAJOR = 0x03;

#if defined(DM2Q_SOC_YUPIK)
    // PMICs presentes no M52. O kernel do M52 não consome o subtipo: a tabela do qcom-spmi-pmic termina no pm8005 e
    // só serve a um dev_dbg. Medidos: o subtipo do PMK8350 (0x2F, pmic_model 0x1002F no socinfo do aparelho) e as
    // revisões PMK8350 2.0, PM7325 1.0 e PM8350C 2.2 (log do XBL). PM8350C = 0x31 é o índice do modelo no socinfo
    // do kernel (inferido igual ao REVID, como nos pares conferidos); o do PM7325 não foi encontrado e fica 0.
    // O pmr735a@4 da dtb não existe nesta placa e fica fora desta lista (ver BOARD_PPIDS em Spmi.cpp).
    static constexpr Types::U8 PMIC_SUBTYPE_PMK8350 = 0x2F;
    static constexpr Types::U8 PMIC_SUBTYPE_PM8350C = 0x31;
    static constexpr Types::U8 PMIC_SUBTYPE_UNMEASURED = 0x00;

    static constexpr SlaveModel SLAVE_MODELS[] =
    {
        { 0x0, PMIC_SUBTYPE_PMK8350, 2, 0 },
        { 0x1, PMIC_SUBTYPE_UNMEASURED, 1, 0 },
        { 0x2, PMIC_SUBTYPE_PM8350C, 2, 2 },
    };
#else
    static constexpr SlaveModel SLAVE_MODELS[] =
    {
        { 0x0, PMIC_SUBTYPE_PMK8550, 2, 1 },
        { 0x1, PMIC_SUBTYPE_PM8550, 2, 1 },
        { 0x2, PMIC_SUBTYPE_PM8550VS, 2, 1 },
        { 0x3, PMIC_SUBTYPE_PM8550VS, 2, 1 },
        { 0x4, PMIC_SUBTYPE_PM8550VS, 2, 1 },
        { 0x5, PMIC_SUBTYPE_PM8550VE, 2, 1 },
        { 0x6, PMIC_SUBTYPE_PM8550VS, 2, 1 },
        { 0x7, PMIC_SUBTYPE_PM8550B, 2, 1 },
        { 0xA, PMIC_SUBTYPE_PMR735D, 2, 1 },
        { 0xB, PMIC_SUBTYPE_PMR735D, 2, 1 },
        { 0xC, PMIC_SUBTYPE_PM8010, 2, 1 },
        { 0xD, PMIC_SUBTYPE_PM8010, 2, 1 },
    };
#endif

    struct Config
    {
        Types::GuestPhys base;
        Types::U64 size;
        Types::U32 interruptId;
        bool registerMmio;
        Types::U64 rtcEpochSeconds;
    };

    Config DefaultConfig();

    Types::Status Initialise(const Config& config);
    void Shutdown();
    void Reset();

    Irq::Line InterruptLine();
    bool InterruptPending();

    Types::U64 Read(Types::U64 offset, Types::AccessSize size, Types::Status& status);
    void Write(Types::U64 offset, Types::U64 value, Types::AccessSize size, Types::Status& status);

    Types::U16 MakePpid(Types::U32 sid, Types::U32 periph);
    Types::U16 ApidToPpid(Types::U32 apid);
    Types::U16 PpidToApid(Types::U16 ppid);

    Types::U8 PeripheralRegister(Types::U32 sid, Types::U32 periph, Types::U32 reg);
    bool SetPeripheralRegister(Types::U32 sid, Types::U32 periph, Types::U32 reg, Types::U8 value);

    bool RaisePeripheralInterrupt(Types::U32 sid, Types::U32 periph, Types::U32 irqId);
    bool LowerPeripheralInterrupt(Types::U32 sid, Types::U32 periph, Types::U32 irqId);
    void SetPowerKey(bool pressed);
    void SetVolumeDownKey(bool pressed);
    void SetVolumeUpKey(bool pressed);
    // Lets go of the keys whose release came before the guest had looked at them. Called between slices.
    void PollKeys();

    Types::U32 AccumulatorEnable(Types::U32 apid);
    Types::U32 AccumulatorStatus(Types::U32 apid);
    Types::U32 OwnerAccumulator(Types::U32 word);

    bool SlaveIsPopulated(Types::U32 sid);
    bool PeripheralIsDeclared(Types::U32 sid, Types::U32 periph);

    struct SavedChannel
    {
        Types::U32 cmd;
        Types::U32 config;
        Types::U32 status;
        Types::U32 wdata[2];
        Types::U32 rdata[2];
    };

    struct SavedState
    {
        Types::U64 rtcEpochSeconds;
        Types::U32 version;
        Types::U32 features;
        Types::U32 features1;
        Types::U32 irqAsserted;
        SavedChannel channels[MAX_CHANNELS];
        Types::U32 mappingTable[MAPPING_TABLE_SIZE];
        Types::U32 picAccEnable[MAX_CHANNELS];
        Types::U32 picIrqStatus[MAX_CHANNELS];
        Types::U32 ownerAccStatus[ACC_STATUS_WORDS];
        Types::U16 apidPpid[MAX_CHANNELS];
        Types::U16 ppidApid[PPID_COUNT];
        Types::U32 apidMap[MAX_CHANNELS];
        Types::U32 apidOwner[MAX_CHANNELS];
        Types::U8 pmicRegs[MAX_SLAVES][MAX_PERIPHS][PERIPH_SIZE];
        PmicPbs::SavedState pbs;
    };

    void SaveState(SavedState& state);
    bool RestoreState(const SavedState& state);
}
