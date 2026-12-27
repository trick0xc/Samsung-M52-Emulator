#pragma once

#include "Types.hpp"
#include "K250a.hpp"
#include "Max77705.hpp"

namespace GeniI2c
{
#if defined(DM2Q_SOC_YUPIK)
    // Os seis qcom,i2c-geni ativos da dtb do M52 (reg e interrupts SPI de cada nó). Nenhum escravo do S23 entra aqui.
    // O registro do motor GENI que o driver do M52 usa é o mesmo do modelo: protocolo em 0x68 ((v >> 8) & 0xff == 3),
    // GENI_IF_DISABLE_RO 0x64 == 0 escolhe FIFO/SE-DMA em vez de GSI (a dtb declara dmas no GPI, mas o modo sai daqui),
    // M_CMD0 0x600, M_IRQ_STATUS/CLEAR 0x610/0x618, FIFO 0x700/0x780, DMA 0xC30..0xD44, HW_PARAM_0 0xE24 (desmontagem
    // de geni_i2c_prepare, get_se_proto, geni_setup_m_cmd, geni_i2c_irq e geni_se_tx_dma_prep do kernel do M52).
    static constexpr Types::U32 BUS_COUNT = 6;

    struct BusLayout
    {
        Types::U64 base;
        Types::U32 spi;
        const char* name;
    };

    static constexpr BusLayout M52_BUSES[BUS_COUNT] = {
        { 0x00980000ull, 0x259, "geni-i2c-980000" },
        { 0x00984000ull, 0x25A, "geni-i2c-984000" },
        { 0x0098C000ull, 0x25C, "geni-i2c-98c000" },
        { 0x00A80000ull, 0x161, "geni-i2c-a80000" },
        { 0x00A84000ull, 0x162, "geni-i2c-a84000" },
        { 0x00A94000ull, 0x166, "geni-i2c-a94000" },
    };

    // Samsung S2MPB03 (s2mpb03_pmic@56): seven regulators, one byte register each from 0x03 up, voltage step in bits 5:0 and
    // enable in bit 7 (the regulator table of s2mpb03.c in the M52's Image). They feed the camera sensors, and without them
    // no sensor driver probes, so the kernel never brings up its camera request manager.
    static constexpr Types::U32 CAMERA_PMIC_BUS = 0;
    static constexpr Types::U8 S2MPB03_ADDRESS = 0x56;
    static constexpr Types::U32 SM5714_MFD_BUS = 2;
    static constexpr Types::U32 SM5714_USBPD_BUS = 3;
    static constexpr Types::U32 TOUCH_BUS = 5;
    // NXP TFA9878 speaker amplifier (tfa98xx@34): 8-bit register numbers, 16-bit big-endian values. The sound card needs it:
    // machine_dlkm.ko ties the Quinary MI2S to "tfa98xx.18-0034". Revision: the phone's dmesg, "device specific (0x1a78)".
    static constexpr Types::U32 AMPLIFIER_BUS = 1;
    static constexpr Types::U8 TFA9878_ADDRESS = 0x34;
    // Bit fields from tfa9878_bit_names in snd-soc-tfa98xx.ko: 0x00 PWDN(0) I2CR(1) AMPE(3), 0x10 DCOCPOK(1) OTDS(2) UVDS(4) CLKS(6),
    // 0x13 OCPOxx(0-3) OVDS(8) MANOPER(15), 0x14 MANSTATE(3-6), 0xF0 MTPOTC(0) MTPEX(1), 0xF5 R25C in milliohms.
    static constexpr Types::U32 TFA9878_REG_CONTROL = 0x00;
    static constexpr Types::U32 TFA9878_POWER_DOWN = 1u << 0;
    static constexpr Types::U32 TFA9878_RESET = 1u << 1;
    static constexpr Types::U32 TFA9878_AMPLIFIER = 1u << 3;
    static constexpr Types::U32 TFA9878_REG_STATUS = 0x10;
    static constexpr Types::U32 TFA9878_STATUS_GOOD = 0x16;
    static constexpr Types::U32 TFA9878_STATUS_CLOCKS = 1u << 6;
    static constexpr Types::U32 TFA9878_REG_STATUS_POWER = 0x13;
    static constexpr Types::U32 TFA9878_STATUS_POWER_GOOD = 0x10F;
    static constexpr Types::U32 TFA9878_STATUS_OPERATING = 1u << 15;
    static constexpr Types::U32 TFA9878_REG_MANAGER = 0x14;
    static constexpr Types::U32 TFA9878_MANAGER_OPERATING = 9u << 3;
    static constexpr Types::U32 TFA9878_REG_CALIBRATED = 0xF0;
    static constexpr Types::U32 TFA9878_CALIBRATED = 0x3;
    static constexpr Types::U32 TFA9878_REG_IMPEDANCE = 0xF5;
    static constexpr Types::U32 TFA9878_IMPEDANCE_MILLIOHMS = 5685;
    static constexpr Types::U32 TFA9878_REG_REVISION = 0x03;
    static constexpr Types::U32 TFA9878_REVISION = 0x1A78;
    static constexpr Types::U8 SM5714_USBPD_ADDRESS = 0x33;
    // Linha INT do usbpd-sm5714 (usbpd,usbpd_int = <&tlmm 140 0>). O driver pede IRQF_TRIGGER_LOW | IRQF_ONESHOT
    // (0x2008): em repouso a linha tem que estar alta (dreno aberto com pull-up), senão é uma tempestade de IRQ.
    static constexpr Types::U32 SM5714_USBPD_INT_GPIO = 140;

    // STUB MÍNIMO do SM5714 (PD/CC) do M52, não emulação do carregador. O sm5714_check_cc_state do kernel faz
    // "Do soft reset" e chama sm5714_usbpd_reg_init, que chama de novo o check_cc_state, a menos que leia esta
    // assinatura: (0x17 | 2) == 3, 0x1C == 0x98, 0x1D == 0x08. Qualquer leitura com erro ou valor diferente
    // reativa a recursão, e o sintoma é "kernel stack overflow", não erro de I2C. O resto lê 0 (nada conectado,
    // sem PD) e as escritas ficam guardadas.
    // Nomes e papel dos registradores pela fonte (drivers/usb/typec/sm/sm5714/sm5714_typec.{c,h}, espelho Mesa-Labs):
    // 0x18 FACTORY (RID): 0x07 = REG_RID_OPEN, nada conectado; com ele a probe faz 0x17 |= 0x02 (JIGON 0x01 -> 0x03).
    // 0x29 CC_CNTL1: 0x45 no power-on (SNK only; o irq thread trata 0x45 como "surge reset"), o reg_init grava 0x41.
    // 0x1B SYS_CNTL: 0x80 é o soft reset do driver; o stub volta aos valores iniciais.
    // 0x1C COMP_CNTL e 0x1D CLK_CNTL: o driver só lê; 0x98/0x08 são valores que o chip apresenta sozinho.
    static constexpr Types::U32 SM5714_REG_JIGON = 0x17;
    static constexpr Types::U32 SM5714_REG_FACTORY = 0x18;
    static constexpr Types::U32 SM5714_REG_SYS_CNTL = 0x1B;
    static constexpr Types::U32 SM5714_REG_COMP = 0x1C;
    static constexpr Types::U32 SM5714_REG_CLK = 0x1D;
    static constexpr Types::U32 SM5714_REG_CC_CNTL1 = 0x29;
    static constexpr Types::U32 SM5714_JIGON_VALUE = 0x01;
    static constexpr Types::U32 SM5714_RID_OPEN = 0x07;
    static constexpr Types::U32 SM5714_COMP_VALUE = 0x98;
    static constexpr Types::U32 SM5714_CLK_VALUE = 0x08;
    static constexpr Types::U32 SM5714_CC_CNTL1_POWER_ON = 0x45;
    static constexpr Types::U32 SM5714_SOFT_RESET = 0x80;
#else
    static constexpr Types::U32 BUS_COUNT = 9;
#endif
    static constexpr Types::U32 HAPTICS_BUS = 0;
    static constexpr Types::U32 CIRRUS_AMP_BUS = 1;
    static constexpr Types::U32 IFPMIC_BUS = 2;
    static constexpr Types::U32 NFC_BUS = 3;
    static constexpr Types::U32 SECURE_ELEMENT_BUS = 4;
    static constexpr Types::U32 CAMERA_SENSOR_BUS = 5;
    static constexpr Types::U32 CAMERA_OIS_BUS = 6;
    static constexpr Types::U32 CAMERA_ACTUATOR_BUS = 7;
    static constexpr Types::U32 USB_REPEATER_BUS = 8;
    static constexpr Types::U8 EUSB2_REPEATER_ADDRESS = 0x4F;

    static constexpr Types::U64 REGION_SIZE = 0x4000ull;

    static constexpr Types::U32 SLAVES_PER_BUS = 5;
    static constexpr Types::U32 SLAVE_SLOTS = 512;
    static constexpr Types::U32 MESSAGE_BYTES = 512;

    static constexpr Types::U8 CS40L26A_ADDRESS = 0x40;
    static constexpr Types::U8 CS35L43_RIGHT_ADDRESS = 0x40;
    static constexpr Types::U8 CS35L43_LEFT_ADDRESS = 0x41;

    static constexpr Types::U8 MAX77705_PMIC_ADDRESS = 0x66;
    static constexpr Types::U8 MAX77705_MUIC_ADDRESS = 0x25;
    static constexpr Types::U8 MAX77705_CHARGER_ADDRESS = 0x69;
    static constexpr Types::U8 MAX77705_FUELGAUGE_ADDRESS = 0x36;
    static constexpr Types::U8 MAX77705_DEBUG_ADDRESS = 0x62;

    static constexpr Types::U64 GENI_FORCE_DEFAULT_REG = 0x020;
    static constexpr Types::U64 GENI_OUTPUT_CTRL = 0x024;
    static constexpr Types::U64 GENI_CGC_CTRL = 0x028;
    static constexpr Types::U64 SE_GENI_STATUS = 0x040;
    static constexpr Types::U64 SE_GENI_TEST_BUS_CTRL = 0x044;
    static constexpr Types::U64 GENI_SER_M_CLK_CFG = 0x048;
    static constexpr Types::U64 GENI_SER_S_CLK_CFG = 0x04C;
    static constexpr Types::U64 GENI_IF_DISABLE_RO = 0x064;
    static constexpr Types::U64 GENI_FW_REVISION_RO = 0x068;
    static constexpr Types::U64 SE_GENI_CLK_SEL = 0x07C;
    static constexpr Types::U64 SE_GENI_CFG_REG68 = 0x210;
    static constexpr Types::U64 SE_GENI_DMA_MODE_EN = 0x258;
    static constexpr Types::U64 SE_I2C_TX_TRANS_LEN = 0x26C;
    static constexpr Types::U64 SE_I2C_RX_TRANS_LEN = 0x270;
    static constexpr Types::U64 SE_I2C_SCL_COUNTERS = 0x278;
    static constexpr Types::U64 SE_GENI_M_CMD0 = 0x600;
    static constexpr Types::U64 SE_GENI_M_CMD_CTRL_REG = 0x604;
    static constexpr Types::U64 SE_GENI_M_IRQ_STATUS = 0x610;
    static constexpr Types::U64 SE_GENI_M_IRQ_EN = 0x614;
    static constexpr Types::U64 SE_GENI_M_IRQ_CLEAR = 0x618;
    static constexpr Types::U64 SE_GENI_S_CMD0 = 0x630;
    static constexpr Types::U64 SE_GENI_S_CMD_CTRL_REG = 0x634;
    static constexpr Types::U64 SE_GENI_S_IRQ_STATUS = 0x640;
    static constexpr Types::U64 SE_GENI_S_IRQ_EN = 0x644;
    static constexpr Types::U64 SE_GENI_S_IRQ_CLEAR = 0x648;
    static constexpr Types::U64 SE_GENI_TX_FIFO = 0x700;
    static constexpr Types::U64 SE_GENI_TX_FIFO_END = 0x780;
    static constexpr Types::U64 SE_GENI_RX_FIFO = 0x780;
    static constexpr Types::U64 SE_GENI_RX_FIFO_END = 0x800;
    static constexpr Types::U64 SE_GENI_TX_FIFO_STATUS = 0x800;
    static constexpr Types::U64 SE_GENI_RX_FIFO_STATUS = 0x804;
    static constexpr Types::U64 SE_GENI_TX_WATERMARK_REG = 0x80C;
    static constexpr Types::U64 SE_GENI_RX_WATERMARK_REG = 0x810;
    static constexpr Types::U64 SE_GENI_RX_RFR_WATERMARK_REG = 0x814;
    static constexpr Types::U64 SE_GENI_IOS = 0x908;
    static constexpr Types::U64 SE_GENI_M_GP_LENGTH = 0x910;
    static constexpr Types::U64 SE_DMA_TX_PTR_L = 0xC30;
    static constexpr Types::U64 SE_DMA_TX_PTR_H = 0xC34;
    static constexpr Types::U64 SE_DMA_TX_LEN = 0xC3C;
    static constexpr Types::U64 SE_DMA_TX_IRQ_STAT = 0xC40;
    static constexpr Types::U64 SE_DMA_TX_IRQ_CLR = 0xC44;
    static constexpr Types::U64 SE_DMA_TX_IRQ_EN = 0xC48;
    static constexpr Types::U64 SE_DMA_TX_IRQ_EN_SET = 0xC4C;
    static constexpr Types::U64 SE_DMA_TX_IRQ_EN_CLR = 0xC50;
    static constexpr Types::U64 SE_DMA_TX_FSM_RST = 0xC58;
    static constexpr Types::U64 SE_DMA_RX_PTR_L = 0xD30;
    static constexpr Types::U64 SE_DMA_RX_PTR_H = 0xD34;
    static constexpr Types::U64 SE_DMA_RX_LEN = 0xD3C;
    static constexpr Types::U64 SE_DMA_RX_IRQ_STAT = 0xD40;
    static constexpr Types::U64 SE_DMA_RX_IRQ_CLR = 0xD44;
    static constexpr Types::U64 SE_DMA_RX_IRQ_EN = 0xD48;
    static constexpr Types::U64 SE_DMA_RX_IRQ_EN_SET = 0xD4C;
    static constexpr Types::U64 SE_DMA_RX_IRQ_EN_CLR = 0xD50;
    static constexpr Types::U64 SE_DMA_RX_FSM_RST = 0xD58;
    static constexpr Types::U32 SE_DMA_DONE = 1u << 0;
    static constexpr Types::U32 SE_DMA_EOT = 1u << 1;
    static constexpr Types::U32 SE_DMA_RESET_DONE = 1u << 3;
    static constexpr Types::U32 SE_DMA_MAX_BYTES = 0x10000;
    static constexpr Types::U32 QUPV3_2_STREAM_ID = 0x423;
    static constexpr Types::U32 NO_STREAM = 0xFFFFFFFFu;
    static constexpr Types::U64 SE_HW_PARAM_0 = 0xE24;
    static constexpr Types::U64 SE_HW_PARAM_1 = 0xE28;

    static constexpr Types::U32 M_CMD_DONE_EN = 1u << 0;
    static constexpr Types::U32 M_CMD_OVERRUN_EN = 1u << 1;
    static constexpr Types::U32 M_ILLEGAL_CMD_EN = 1u << 2;
    static constexpr Types::U32 M_CMD_FAILURE_EN = 1u << 3;
    static constexpr Types::U32 M_CMD_CANCEL_EN = 1u << 4;
    static constexpr Types::U32 M_CMD_ABORT_EN = 1u << 5;
    static constexpr Types::U32 M_GP_IRQ_1_EN = 1u << 10;
    static constexpr Types::U32 M_RX_FIFO_WATERMARK_EN = 1u << 26;
    static constexpr Types::U32 M_RX_FIFO_LAST_EN = 1u << 27;
    static constexpr Types::U32 M_TX_FIFO_WATERMARK_EN = 1u << 30;

    static constexpr Types::U32 M_GENI_CMD_ACTIVE = 1u << 0;
    static constexpr Types::U32 S_GENI_CMD_ACTIVE = 1u << 12;

    static constexpr Types::U32 GENI_CMD_DISABLE = 1u << 0;
    static constexpr Types::U32 GENI_CMD_ABORT = 1u << 1;
    static constexpr Types::U32 GENI_CMD_CANCEL = 1u << 2;

    static constexpr Types::U32 GENI_DMA_MODE_EN = 1u << 0;

    static constexpr Types::U32 OPCODE_SHIFT = 27;
    static constexpr Types::U32 PARAMS_MASK = 0x07FFFFFFu;
    static constexpr Types::U32 SLAVE_ADDRESS_SHIFT = 9;
    static constexpr Types::U32 SLAVE_ADDRESS_MASK = 0x7Fu;

    static constexpr Types::U32 OPCODE_NONE = 0;
    static constexpr Types::U32 OPCODE_WRITE = 1;
    static constexpr Types::U32 OPCODE_READ = 2;
    static constexpr Types::U32 OPCODE_WRITE_READ = 3;
    static constexpr Types::U32 OPCODE_ADDR_ONLY = 4;
    static constexpr Types::U32 OPCODE_BUS_CLEAR = 6;
    static constexpr Types::U32 OPCODE_STOP_ON_BUS = 7;

    static constexpr Types::U32 PROTOCOL_I2C = 3;
    static constexpr Types::U32 FW_REVISION_SHIFT = 8;
    static constexpr Types::U32 FW_REVISION_VALUE = (PROTOCOL_I2C << FW_REVISION_SHIFT) | 1u;

    static constexpr Types::U32 TX_FIFO_DEPTH_WORDS = 63;
    static constexpr Types::U32 RX_FIFO_DEPTH_WORDS = 16;
    static constexpr Types::U32 FIFO_WIDTH_BITS = 32;
    static constexpr Types::U32 BYTES_PER_FIFO_WORD = 4;

    static constexpr Types::U32 HW_PARAM_0_VALUE = ((TX_FIFO_DEPTH_WORDS & 0x3Fu) << 16) |
                                                   ((FIFO_WIDTH_BITS & 0x3Fu) << 24);
    static constexpr Types::U32 HW_PARAM_1_VALUE = (RX_FIFO_DEPTH_WORDS & 0x3Fu) << 16;

    static constexpr Types::U32 IOS_IDLE_VALUE = 0x3u;

    static constexpr Types::U32 RX_FIFO_WC_MASK = 0x01FFFFFFu;
    static constexpr Types::U32 RX_LAST = 1u << 31;
    static constexpr Types::U32 RX_LAST_BYTE_VALID_SHIFT = 28;
    static constexpr Types::U32 RX_LAST_BYTE_VALID_MASK = 0x70000000u;

    enum class Part : Types::U32
    {
        None = 0,
        Cs40l26a,
        Cs35l43,
        Max77705Pmic,
        Max77705Muic,
        Max77705Charger,
        Max77705Fuelgauge,
        Max77705Debug,
        K250a,
        CameraModule,
        Eusb2Repeater,
        Sm5714Usbpd,
        // M52: carregador, MUIC e medidor de carga do SM5714 (Sm5714.hpp).
        Sm5714Charger,
        Sm5714Muic,
        Sm5714Fuelgauge,
        // M52: touch controller (SynapticsTcm.hpp).
        SynapticsTcm,
        // M52: speaker amplifier.
        Tfa9878,
        // M52: the regulators of the cameras.
        S2mpb03
    };

    static constexpr Types::U32 CS40L26_DEVID_REG = 0x0000;
    static constexpr Types::U32 CS40L26_REVID_REG = 0x0004;
    static constexpr Types::U32 CS40L26_TST_DAC_MSM_CONFIG_REG = 0x7404;
    static constexpr Types::U32 CS40L26_DEVID_VALUE = 0x0040A260u;
    static constexpr Types::U32 CS40L26_REVID_VALUE = 0x000000A1u;
    static constexpr Types::U32 CS40L26_TST_DAC_MSM_CONFIG_VALUE = 0x11330000u;

    static constexpr Types::U32 CS35L43_DEVID_REG = 0x0000;
    static constexpr Types::U32 CS35L43_REVID_REG = 0x0004;
    static constexpr Types::U32 CS35L43_DEVID_VALUE = 0x0035A430u;
    static constexpr Types::U32 CS35L43_REVID_VALUE = 0x000000B0u;

    struct SlaveState
    {
        Types::U32 address;
        Types::U32 part;
        Types::U32 present;
        Types::U32 pointer;
        Types::U32 keys[SLAVE_SLOTS];
        Types::U32 values[SLAVE_SLOTS];
        Types::U8 used[SLAVE_SLOTS];
        Types::U32 stored;
    };

    struct BusState
    {
        Types::U32 geniStatus;
        Types::U32 mIrqLatched;
        Types::U32 mIrqEnable;
        Types::U32 sIrqLatched;
        Types::U32 sIrqEnable;
        Types::U32 mCmd0;
        Types::U32 sCmd0;
        Types::U32 txTransLen;
        Types::U32 rxTransLen;
        Types::U32 txWatermark;
        Types::U32 rxWatermark;
        Types::U32 rxRfrWatermark;
        Types::U32 clkCfg;
        Types::U32 outputCtrl;
        Types::U32 clkSel;
        Types::U32 dmaModeEnable;
        Types::U32 gpLength;
        Types::U32 activeOpcode;
        Types::U32 activeAddress;
        Types::U32 commandActive;
        Types::U32 txCount;
        Types::U32 txStreamed;
        Types::U32 rxCount;
        Types::U32 rxRead;
        Types::U32 interruptLevel;
        Types::U64 dmaTxAddress;
        Types::U64 dmaRxAddress;
        Types::U32 dmaTxStatus;
        Types::U32 dmaTxEnable;
        Types::U32 dmaRxStatus;
        Types::U32 dmaRxEnable;
        Types::U8 txBytes[MESSAGE_BYTES];
        Types::U8 rxBytes[MESSAGE_BYTES];
        Types::U64 transferCount;
        Types::U64 nackCount;
    };

    struct Config
    {
        Types::GuestPhys base[BUS_COUNT];
        Types::U32 interruptId[BUS_COUNT];
        Types::U32 streamId[BUS_COUNT];
        bool registerMmio;
    };

    Config DefaultConfig();

    Types::Status Initialise(const Config& config);
    void Shutdown();
    void Reset();

    bool IsInitialised();
    Types::U32 RegionCount();

    Types::U64 Read(Types::U32 bus, Types::U64 offset, Types::AccessSize size, Types::Status& status);
    void Write(Types::U32 bus, Types::U64 offset, Types::U64 value, Types::AccessSize size, Types::Status& status);

    Types::U32 SlaveCount(Types::U32 bus);
    bool FindSlave(Types::U32 bus, Types::U8 address, Types::U32& slaveIndex);
    bool ReadSlaveRegister(Types::U32 bus, Types::U8 address, Types::U32 reg, Types::U32& value);
    bool WriteSlaveRegister(Types::U32 bus, Types::U8 address, Types::U32 reg, Types::U32 value);

    Types::U64 TransferCount(Types::U32 bus);
    Types::U64 NackCount(Types::U32 bus);
    bool InterruptLevel(Types::U32 bus);
    Types::U32 IrqStatus(Types::U32 bus);

    struct SavedState
    {
        K250a::State secureElement;
        Max77705::State powerIc;
        BusState buses[BUS_COUNT];
        SlaveState slaves[BUS_COUNT][SLAVES_PER_BUS];
    };

    void SaveState(SavedState& state);
    bool RestoreState(const SavedState& state);
}
