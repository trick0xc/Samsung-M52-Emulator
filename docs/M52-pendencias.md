# Galaxy M52 5G: o que falta

Situação em 27/12/2026. O emulador liga o Android 13 do SM-M526B no Windows usando só a ROM de fábrica
(`M526BXXS7CYD2`, ZTO) e chega ao assistente de configuração. As notas de cada bloco de hardware estão em
[M52-notas-tecnicas.md](M52-notas-tecnicas.md).

## O que foi conferido

| Item | Como foi conferido |
| --- | --- |
| Primeira partida só com a ROM | Disco de fábrica até o "¡Bienvenido!", cerca de 45 minutos (o Android compila os aplicativos) |
| Tela, toque e teclas | Navegação no assistente e na Acessibilidade |
| Som | A voz do TalkBack saiu do Android e foi gravada com `DM2Q_SOUND_FILE` |
| Salvar e reabrir | Várias vezes seguidas; `tools/test-snapshot-32bit.py` cobre o caso que falhava |
| Serviço de câmera | Não reinicia mais. A câmera não dá imagem, de propósito |

## Pendências, em ordem de importância

### 1. Wi-Fi: conectar numa rede

O driver sobe e desliga sem erro (antes falhava ao acordar). Falta conectar: a rede emulada se chama
`EmulatorWiFi` e sai pela internet do PC. O teste é passar do assistente e escolher essa rede.
Código: `src/Wlan*.cpp`, `src/Qca6490.cpp`, `src/NetStack.cpp`.

### 2. Bluetooth, NFC e leitor de digital: testar o ramo `bluetooth-nfc`

As duas correções estão no ramo `bluetooth-nfc` porque **ainda não foram confirmadas** no Android. Com elas a
partida passou dos 17 s sem erro, e parou ali porque o teste foi encerrado.

- **Bluetooth:** o serviço `android.hardware.bluetooth@1.0-service-qti` caía com `stack corruption detected`
  depois do comando `0x28` (`PatchConfigReq`), que o chip emulado recusava. O ramo responde "sucesso", como o
  `HandleEdlCmdResEvt` do HAL espera. Falta ver se ele carrega o rampatch e a NVM. `DM2Q_BT_TRACE=1` mostra a conversa.
- **NFC:** o HAL não acha o chip, o `NfcService` espera 90 s, aborta e recomeça sem parar. O ramo tira da dtb o
  `compatible` do NFC e do leitor de digital. Falta ver se o serviço desiste sem abortar.

Se der certo: `git merge bluetooth-nfc`.

### 3. Vídeo por hardware

O modelo de `src/Video.cpp` fala o protocolo do decodificador do S23 (Iris3), e o do M52 usa outro. O driver do
kernel espera 1 s por tentativa, 14 vezes por partida (`msm_vidc: Failed to create instance`), e o serviço de
codecs só registra aos 35 s.

- **Caminho curto, ainda não testado:** tirar o `compatible` do nó `/soc/qcom,vidc` (tabela `PATH_DELETIONS` de
  `src/Machine.cpp`, só no perfil do M52). Sem `/dev/video32`, a ideia é o Android ficar só com os decodificadores
  por software (`c2.android.*`). Falta ver se o serviço `vendor-qti-media-c2-hal-1-0` aceita viver sem o dispositivo.
- **Caminho longo:** implementar o protocolo do M52 e um decodificador do Windows em `src/Platform/`.

### 4. Som picotado com o telefone ocupado

O caminho está certo, mas o Android não entrega as amostras a tempo quando está sobrecarregado, sobretudo logo
depois da primeira partida. Falta medir com o telefone já assentado. Áudio comprimido (offload) fica mudo e sai um
aviso no log (`plays the compressed format`). O microfone grava silêncio.

### 5. Lentidão depois da primeira partida

Logo que o Android liga pela primeira vez aparece "UI do sistema não responde". São as tarefas de primeira partida.
O build com perfil (`tools/windows/build-pgo.sh`) ganha só uns 3%.

### 6. Ainda não testado

- O caminho completo de outra pessoa: baixar o `.exe` do Actions, montar a ROM e abrir com `run-m52.ps1` até o
  assistente. Cada parte foi testada, mas não o conjunto num PC limpo.
- USB e adb no M52.
- Outras versões da ROM e outras regiões.

### Fora do escopo

Imagem da câmera, modem (chamadas, chip, dados móveis), GPS, NFC e leitor de digital. Sem modem, o `cass` e o rádio
repetem avisos no log. É esperado.

## Como investigar

```powershell
# grava o que o telefone toca, sem precisar ouvir
$env:DM2Q_SOUND_FILE = "som.wav"
```

```powershell
# copia a memória do telefone ligado (8 GB) e extrai o logcat dela, sem adb
py tools\dm2q-ctl.py --ram-dump memoria.bin
py tools\m52\ram-logcat.py memoria.bin logcat.txt
```

```powershell
# lê um arquivo de dentro da ROM (vendor, system, product...)
py tools\m52\rom-files.py boot-inputs\M52\disk.img vendor find bluetooth
```

- Tirar foto da tela: `py tools\dm2q-ctl.py --screenshot foto.png` (precisa da janela; `DM2Q_WINDOW_HIDDEN=1` a esconde).
- Depois de mexer no código, rodar os testes de `docs/WindowsPort.md`. Eles usam o build do S23.
