# Dingo OS — desktop retrô para ESP32 CYD

Um desktopzinho retrô que roda no **Cheap Yellow Display (CYD)**, a plaquinha
ESP32 com tela de 2,8" que muito maker tem na gaveta. Projeto de fim de semana
do [Dingo Blog](https://www.dingoblog.com), inspirado na ideia do V OS
(Volos Projects) para ESP32-S3 — mas feito do zero e enxuto para o ESP32
clássico, **sem PSRAM**.

## A placa

- ESP32 clássico (testado no ESP32-D0WD-V3 rev 3.1), 4 MB de flash, sem PSRAM
- Tela 240×320 em pé (retrato), controlador ST7789 neste exemplar
- Toque resistivo XPT2046
- Slot microSD
- Caixinha de som no DAC, GPIO26

> ⚠️ O CYD tem revisões com controladores de tela diferentes (ILI9341 e
> ST7789). Este firmware foi ajustado e testado na placa do Rodrigo:
> `ST7789_DRIVER`, rotação 0 (retrato), sem inversão de cor. Se a sua placa
> mostrar cores invertidas ou faixa branca, troque o driver/inversão no
> `platformio.ini` e no `main.cpp`.

## O que funciona (v1)

- Boot com o caveirinha do Dingo Blog e checagens (tela, toque, SD)
- Área de trabalho vermelho/preto com ícones: Arquivos, Relógio, Música,
  Rádio, Planilha, Jogos e Config
- Barra de tarefas com botão **Iniciar**, bateria (indicador fixo) e relógio
  (tempo ligado; NTP vem na v2)
- Toque abre janela (uma por vez) com barra de título e botão fechar
- Menu Iniciar com a lista de aplicativos
- **Arquivos** lista o microSD de verdade, se houver cartão
- **Jogos**: mini-jogo "toque no alvo" com pontos
- **Música**: espectro animado (demo); **Rádio** e **Planilha**: telas demo
- **Config**: chip, flash, RAM livre, CPU, SD e toque bruto
- Protetor de tela **Matrix** (verde no preto) após 30 s sem toque;
  tocar acorda
- **Sons chiptune** na caixinha (DAC GPIO26): boot, clique, abrir/fechar
  janela, acordar do protetor e ponto no jogo — sem estalos, DAC em zero
  quando ocioso
- Log na serial (115200): boot, toques e heap livre

## Pinos (CYD)

| Função | Pinos |
|---|---|
| Tela (HSPI) | SCLK 14, MOSI 13, MISO 12, CS 15, DC 2, backlight 21 |
| Toque XPT2046 (VSPI) | CLK 25, MOSI 32, MISO 39, CS 33, IRQ 36 |
| microSD (VSPI) | SCK 18, MOSI 23, MISO 19, CS 5 |
| Som (DAC) | GPIO26 |

O SD e o toque dividem o VSPI em pinos diferentes: o SD é lido no boot,
antes de inicializar o toque.

## Como compilar e gravar

Pré-requisitos: [PlatformIO](https://platformio.org/) (CLI ou VS Code) e a
placa espetada no USB (CH340).

```bash
pio run              # compila
pio run -t upload    # grava (porta /dev/ttyUSB0, ajuste no platformio.ini)
pio device monitor   # serial 115200
```

> 💡 Antes de gravar por cima de qualquer firmware, faça backup da flash:
> `esptool --port /dev/ttyUSB0 --baud 460800 read-flash 0x0 0x400000 backup.bin`

## Estrutura

```
platformio.ini   # ambiente, driver da tela e pinos via build_flags
src/main.cpp     # o Dingo OS inteiro (interface, toque, som, Matrix)
```

Bibliotecas: [TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) e
[XPT2046_Touchscreen](https://github.com/PaulStoffregen/XPT2046_Touchscreen).
Plataforma fixada em `espressif32@6.9.0` (Arduino 2.x), leve e estável.

## Vem na v2

- Relógio de verdade por Wi-Fi/NTP
- Player de MP3 do SD e rádio streaming
- Planilha editável, temas, arrastar janela
- Calibração do toque na própria tela

## Licença

MIT — veja [LICENSE](LICENSE). Feito por Rodrigo Ribeiro (Dingo Blog),
Matinhos-PR, com o dingoo (Muse) na bancada.
