#pragma once

#include "Types.hpp"

// SM5714 do M52 (carregador, MUIC e medidor de carga), a parte que fica no i2c@98c000. O bloco USB-PD do mesmo chip está no
// outro barramento e é o stub mínimo do GeniI2c. Sem este modelo o "sm5714mfd" não sobe, o sec-battery não acha
// "sm5714-fuelgauge", o Android lê 0% e se desliga no fim do boot.
//
// Registradores e fórmulas: drivers/mfd/sm/sm5714, drivers/battery/{fuelgauge,charger}/sm5714_* (espelho Mesa-Labs). Valores
// iniciais: despejo do próprio driver no dmesg do M52 (sm5714_fg_all_srams, "regmap:"), menos os medidos, que aqui descrevem
// um telefone no carregador com a bateria a 100% e 28 graus (escolha do dono).
namespace Sm5714
{
    static constexpr Types::U8 CHARGER_ADDRESS = 0x49;
    static constexpr Types::U8 MUIC_ADDRESS = 0x25;
    static constexpr Types::U8 FUELGAUGE_ADDRESS = 0x71;

    // sm5714,irq-gpio = <&tlmm 54 0>, IRQF_TRIGGER_LOW: em repouso a linha fica alta.
    static constexpr Types::U32 INTERRUPT_GPIO = 54;

    // O medidor usa palavras de 16 bits. A SRAM dele é lida pondo o endereço em SRAM_RADDR e lendo SRAM_RDATA, e escrita
    // pondo o endereço em SRAM_WADDR e o dado em SRAM_WDATA.
    static constexpr Types::U32 FG_SRAM_RADDR = 0x8C;
    static constexpr Types::U32 FG_SRAM_RDATA = 0x8D;
    static constexpr Types::U32 FG_SRAM_WADDR = 0x8E;
    static constexpr Types::U32 FG_SRAM_WDATA = 0x8F;
    static constexpr Types::U32 FG_RESET = 0x91;
    // Até aqui a SRAM é medição do chip (SOC, OCV, tensão, corrente, temperatura): o driver só lê.
    static constexpr Types::U32 FG_SRAM_MEASURED_END = 0x20;
    // Chave das palavras de SRAM no banco de registradores do escravo I2C.
    static constexpr Types::U32 FG_SRAM_KEY = 0x100;

    Types::U32 ChargerDefault(Types::U32 reg);
    Types::U32 MuicDefault(Types::U32 reg);
    // Registradores (abaixo de FG_SRAM_KEY) e SRAM (FG_SRAM_KEY + endereço).
    Types::U32 FuelgaugeDefault(Types::U32 key);
}
