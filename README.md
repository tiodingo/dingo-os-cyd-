# Dingo OS — desktop retrô para ESP32 CYD

Um desktopzinho retrô que roda no **Cheap Yellow Display (CYD)**, a plaquinha
ESP32 com tela de 2,8" que muito maker tem na gaveta. Projeto de fim de semana
do [Dingo Blog](https://www.dingoblog.com), inspirado na ideia do V OS
(Volos Projects) para ESP32-S3 — mas feito do zero e enxuto para o ESP32
clássico, **sem PSRAM**.

**Versão atual: 2.0** (18/12/2026).

## 🌐 Página do projeto

**👉 https://tiodingo.github.io/dingo-os-cyd-/**

Lá tem a apresentação completa do sistema, com prints e explicação de cada
parte, simulador, a cópia navegável de exemplo da página WebServer da placa
e o **Web Flasher** para gravar o Dingo OS direto pelo navegador.

Matéria do projeto:
https://www.dingoblog.com/2026/12/dingo-os-esp32-cyd.html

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

## O que funciona (v2)

- **Boot terminal**: ao ligar, caveirinha e "carregando...", com uma janela
  estilo terminal em verde embaixo listando o cartão SD e os aplicativos um
  a um, nome digitado letra a letra com cursor piscando ao fim de cada linha.
  Fecha com "Pronto!" e entra no login. A linha do cartão mostra o resultado
  real da montagem.
- **Login com sessão e perfil no cartão**: pede o nome no teclado da tela e
  o nome fica como sessão ativa na barra de tarefas. Cada nome ganha sua
  pastinha `/PERFIS/NOME/` no SD, com volume/mudo próprios, nota do Editor
  (`NOTA.TXT`) e recordes dos jogos (`PERFIL.TXT`). Trocar usuário em Config.
  Sem cartão, a sessão continua guardada na NVS como reserva.
- **Área de trabalho** vermelho/preto com 12 ícones: Arquivos, Jogos, Calc,
  Editor, Synth, Player, Wi-Fi, Sistema, Config, Clima, Dingo Loja e Script. Barra de tarefas com botão
  **Iniciar**, nome da sessão, volume e relógio. Toque abre janela (uma por
  vez) com barra de título e botão fechar; menu Iniciar lista os aplicativos.
- **Volume geral no canto**: botão de alto-falante na barra de tarefas,
  encostado no relógio. Toque abre controle rápido com slider, `-`, `+` e
  `MUDO`, valendo para bipes, Synth e player. Padrão inicial de **35%** e a
  escolha fica salva no perfil do cartão, no `CONFIG.TXT` e na NVS.
- **Jogos**: Breakout (raquete arrastando o dedo), Campo Minado 8×8 (toque
  abre, segurar põe bandeira) e o Alvo clássico da v1. Os recordes ficam no
  perfil do cartão: maior pontuação do Breakout, vitórias e melhor tempo
  do Campo Minado.
- **Calc**: calculadora simples.
- **Editor**: texto digitado no teclado da tela, salva na nota do perfil
  logado (`/PERFIS/NOME/NOTA.TXT`) e reabre o que salvou. Sem login/perfil,
  usa a nota geral `/NOTAS/NOTA.TXT`.
- **DingoScript** (ícone **Script**): linguagem de script própria em
  português, um comando por linha — texto, desenho, som, LED RGB, toque,
  variáveis, `SE/SENAO`, `REPETE` e `ENQUANTO`. Editor na própria tela
  (com página de símbolos), 5 exemplos prontos (incluindo o joguinho
  Toque no alvo), ajuda em 3 páginas e salvar em `/SCRIPTS/MEU.DS`.
  Detalhes e limites em [DINGOSCRIPT.md](DINGOSCRIPT.md). Compilada em
  23/12/2026 e já rodando na placa de verdade (validação completa em
  andamento).
- **Arquivos**: navega nas pastas do SD de verdade, com voltar e paginação.
- **Synth**: piano de uma oitava no DAC da caixinha.
- **Player Dingoamp**: cara de Winamp antigo, lista os `.wav` de `/MUSICAS`
  e da raiz do SD, com play/pause/stop/anterior/próxima/mudo/volume. Toca
  WAV PCM (8/16 bits, mono/estéreo) lido em pedaços, sem travar a tela. Se
  não houver música no cartão, o firmware cria `/MUSICAS/EXEMPLO.WAV`
  sozinho no boot. MP3 ficou para depois de medir memória na placa.
- **Wi-Fi com NTP**: procura redes, conecta com senha pelo teclado, mostra
  IP e acerta o relógio por NTP (fuso -3). A rede conectada fica salva no
  `CONFIG.TXT` do cartão e na NVS, e reconecta sozinha no boot. A senha
  nunca aparece na tela, na página web nem na serial — mas fica legível no
  arquivo do cartão (veja o aviso abaixo).
- **Página web preta e vermelha**: com o Wi-Fi conectado, a própria placa
  serve uma página na porta 80, simples e no estilo do Dingo Blog (fundo
  escuro, cards, vermelho nos detalhes), sem arquivo externo. A tela de
  Wi-Fi mostra o endereço para abrir no navegador do note/celular na mesma
  rede: `http://IP-da-placa/` ou `http://dingoos.local/`. A página mostra
  sessão, rede/IP, relógio, heap livre com barrinha, uso do SD, arquivos do
  cartão e músicas, o card do Clima (colar/trocar o link do serviço) e
  controla volume geral, mudo e o Dingoamp
  (tocar/pausar/parar). Tem também `/api/status` em JSON.
- **Clima com link livre**: a pessoa escolhe o serviço de clima que quiser,
  cola o link no card **Clima** da página web e ele fica salvo no
  `CONFIG.TXT` do cartão e na NVS, dentro do Dingo OS. A placa busca a cada 15 minutos (em tarefa separada,
  sem travar a tela) e o ícone **Clima** mostra temperatura, condição,
  umidade/vento quando o serviço manda, última atualização e a fonte; a
  temperatura também aparece no topo da área de trabalho. Já vem
  preenchido, sem chave, com o Open-Meteo de Matinhos. O link precisa
  devolver JSON ou texto bem sintetizado (não a página visual do site):
  aceita Open-Meteo, wttr.in (`https://wttr.in/Matinhos?format=j1`),
  OpenWeather/outro JSON com `temp`/`temperature` +
  `description`/`condition` (a chave vai no próprio link e nunca aparece
  na serial) e texto simples tipo `28 °C ensolarado`. Campo vazio desativa.
- **Backup Secreto**: ponte de backup pelo navegador, em destaque na
  página com ar de hacker (preto/vermelho e terminal verde, cursor
  piscando). A placa pode ficar numa bateria em qualquer lugar da casa ou
  na rua conectada no hotspot do celular: pela página a pessoa envia
  foto, texto ou qualquer arquivo direto para `/BACKUP` no SD (upload em
  pedaços, sem carregar o arquivo na RAM), cola texto rápido, vê a lista
  do cofre com tamanhos e baixa de volta pelo navegador. O nome é
  preservado quando couber no FAT (espaço/acento viram `_`); se já
  existir um igual, o novo ganha `_1`, `_2`... sem apagar o antigo. A
  página mostra o espaço livre e erro claro se faltar espaço ou o SD não
  estiver montado. A música pausa durante envio/download e volta depois.
- **Sistema**: visualizador de memória em tempo real, barrinha gráfica de
  pixel segmentada, maior bloco, tamanho do app na flash, uso do SD e
  histórico do heap.
- **Config**: chip, flash, RAM livre, CPU, SD, toque bruto e trocar usuário.
- Protetor de tela **Matrix** (verde no preto) após 30 s sem toque;
  tocar acorda.
- **Sons chiptune** na caixinha (DAC GPIO26): boot, clique, abrir/fechar
  janela, acordar do protetor e ponto no jogo — sem estalos nem tec tec,
  DAC em zero quando ocioso.
- Log na serial (115200): boot, toques, heap livre e comandos (abaixo).

Tamanho na placa do Rodrigo (v2 + Clima + Backup Secreto + config/perfis
no cartão): **1.174.165 bytes de flash** (89,6% da partição do app; o
HTTPS do clima pesa), RAM estática de 55.800 bytes (17,0%) e heap livre
em torno de 289 KB no boot. Com o DingoScript (compilado em 23/12/2026,
já rodando na placa): **1.194.965 bytes de flash**
(91,2% da partição) e RAM estática de 59.924 bytes (18,3%).

## DingoScript — programe dentro da plaquinha, em português

O Dingo OS tem linguagem própria: o **DingoScript**, um script em português,
um comando por linha, feito sob medida para o ESP32 CYD **sem PSRAM**
(interpretador leve, buffers fixos, sem alocação dinâmica, executando em
fatias curtas para nunca travar o toque nem o sistema).

```text
FUNDO PRETO
COR AMARELO
MOSTRA Ola, Dingo!
CAVEIRA 120 150 4
SOM 880 120
ESPERA_TOQUE
COR CIANO
TEXTO 30 285 1 Voce tocou em {TOQUE_X}, {TOQUE_Y}
```

No desktop, o ícone **Script** (terminalzinho verde `>_`):

- **5 exemplos prontos** — Ola, caveira; Chuva de estrelas; o joguinho
  Toque no alvo (5 rodadas, pontos, som de acerto/erro); Arco-iris; e
  Musiquinha com o LED RGB piscando.
- **RODAR** em tela cheia, com botão **PARAR**; erro mostra a linha e o
  motivo em português, sem travar nada.
- **EDITAR** na própria tela, com página de símbolos, e **SALVAR** em
  `/SCRIPTS/MEU.DS` no cartão SD (**Meu script (SD)** recarrega depois).
- **AJUDA** com os comandos em 3 páginas, na própria placa.
- Comandos de texto, desenho, som, LED RGB e toque, variáveis,
  `SE/SENAO`, `REPETE`, `ENQUANTO`, expressões com `SORTEIA/ABS/RAIZ/MIN/MAX`
  e cores em português.

**Estado honesto (23/12/2026):** v1 testada no PC, compilada (flash 91,2%
da partição do app, RAM estática 18,3%), publicada no catálogo da
[Dingo Loja](https://dingo-loja.vercel.app) e já rodando na placa de
verdade; a validação completa item a item (editor, SD, LED, os 5 exemplos)
está em andamento. Limites da v1: script de até 1.536 letras, 140 linhas e
20 variáveis; ainda não tem funções próprias, listas, variável de texto,
arquivos nem Wi-Fi pelo script.

📖 Documentação completa, com todos os comandos e o código dos 5 exemplos:
**[DINGOSCRIPT.md](DINGOSCRIPT.md)** ·
Matéria no Dingo Blog:
https://www.dingoblog.com/2026/12/dingoscript-dingo-os-esp32-cyd.html ·
Instalar pela Dingo Loja, sem cabo: https://dingo-loja.vercel.app

## Cartão de memória

O cartão precisa estar em **FAT32**. exFAT e NTFS não montam no ESP32 — foi
o que aconteceu no teste real: um cartão de 64 GB em NTFS só passou a
funcionar depois de formatado em FAT32 pelo próprio firmware (comando
`FORMATAR SD`, abaixo). Ao montar, o sistema cria `/MUSICAS`, `/NOTAS`,
`/BACKUP` (o cofre do Backup Secreto), `/DINGOOS`, `/PERFIS` e
`/SCRIPTS` (o `MEU.DS` do DingoScript).

### Configurações e perfis no cartão (expansão)

A placa é pequena, o cartão é a expansão. No boot, se houver cartão, o
sistema lê **`/DINGOOS/CONFIG.TXT`** — arquivo de texto legível, uma
`chave=valor` por linha — e usa rede Wi-Fi (`wifi_ssid`/`wifi_senha`),
sessão (`sessao`), `volume`, `mudo` e link do clima (`clima_url`) de lá,
sincronizando a memória interna. Se o arquivo não existir, ele é criado a
partir do que já estava salvo na placa. Ao mudar rede, sessão, volume ou
link do clima, o arquivo é gravado de volta. Sem cartão, a memória interna
(NVS) continua como reserva e o sistema funciona igual. Espetar o cartão
em outra placa com Dingo OS traz as configurações junto.

> ⚠️ **A senha do Wi-Fi fica legível no `CONFIG.TXT`.** É a escolha do
> dono para o cartão funcionar como expansão/backup das configurações:
> quem pegar o cartão e abrir o arquivo lê a senha da rede (e a chave do
> serviço de clima, se o link tiver uma). Guarde o cartão como guardaria
> a senha anotada. A senha continua nunca aparecendo na tela, na página
> web nem na serial.

Cada nome de login ganha **`/PERFIS/NOME/`** com `PERFIL.TXT` (volume,
mudo e recordes do Breakout/Campo Minado) e `NOTA.TXT` (a nota do Editor
daquela pessoa). O login lê o perfil do cartão; nome novo cria a pastinha
na hora.

Para tocar no Dingoamp, salve WAVs leves em `/MUSICAS` (mono, taxa baixa,
por exemplo 16 kHz 8 bits) pelo computador ou pelo comando serial `UPLOAD`.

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

Para Linux:

```bash
git clone https://github.com/tiodingo/dingo-os-cyd-.git
cd dingo-os-cyd-
pio run              # compila
pio run -t upload    # grava (porta /dev/ttyUSB0, ajuste no platformio.ini)
pio device monitor   # serial 115200
```

Para Windows (troque `COM3` pela porta da sua placa no Gerenciador de
Dispositivos; se a placa não aparecer, instale o driver CH340):

```powershell
git clone https://github.com/tiodingo/dingo-os-cyd-.git
cd dingo-os-cyd-
pio run
pio run -t upload --upload-port COM3
pio device monitor --port COM3
```

> 💡 Antes de gravar por cima de qualquer firmware, faça backup da flash:
> `esptool --port /dev/ttyUSB0 --baud 460800 read-flash 0x0 0x400000 backup.bin`
> (no Windows, troque `/dev/ttyUSB0` por `COM3`).

## Comandos seriais

No monitor serial (115200), uma linha por comando:

- `t` — autoteste: desenha todos os apps e registra o heap de cada um.
- `web` — mostra o estado do servidor da página web.
- `clima` — mostra temperatura/condição/fonte e força uma nova busca.
- `config` — mostra a fonte das configurações (SD ou NVS), rede, sessão,
  volume, clima, perfil e recordes (sem mostrar senha nem link).
- `perfil NOME` — troca a sessão e carrega/cria o perfil daquele nome no SD.
- `sdinfo` — tipo/tamanho do cartão; se não montar, lê o setor 0/partição
  e identifica a assinatura (ex.: NTFS/exFAT) sem apagar nada.
- `listar` — lista recursivamente o cartão montado.
- `FORMATAR SD` — **apaga tudo do cartão** e cria FAT32 pelo próprio ESP32;
  depois remonta e cria `/MUSICAS`, `/NOTAS` e o WAV de exemplo. A frase
  precisa ser exata, em maiúsculas.
- `UPLOAD /MUSICAS/NOME.WAV tamanho crc32hex` — recebe um WAV pela serial
  em blocos de 256 bytes, com confirmação por bloco e CRC32 no fim. Só
  aceita `.WAV` dentro de `/MUSICAS`, até 2 MB.
- `REMOVER /MUSICAS/NOME.WAV` — apaga um WAV de `/MUSICAS` (sem subpastas).

## Estrutura

```
platformio.ini   # ambiente, driver da tela e pinos via build_flags
src/main.cpp     # o Dingo OS inteiro (boot, interface, toque, som, web)
```

Bibliotecas: [TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) e
[XPT2046_Touchscreen](https://github.com/PaulStoffregen/XPT2046_Touchscreen).
Plataforma fixada em `espressif32@6.9.0` (Arduino 2.x), leve e estável.

## Histórico

- **v1** (18/12/2026): desktop retrô com ícones, Arquivos listando o SD,
  jogo do alvo, protetor Matrix e sons chiptune — 387 KB, sem PSRAM.
- **v2.0** (18/12/2026): boot terminal verde, login com sessão, Breakout e
  Campo Minado, calculadora, editor salvando no SD, Arquivos nas pastas,
  Synth, Dingoamp WAV, volume geral no canto, Wi-Fi com NTP, visualizador
  de memória, página web preta e vermelha e comandos seriais do cartão.
  Depois: Clima por link livre, Backup Secreto pelo navegador, autocura
  do barramento toque/SD (upload abortado não mata mais o toque nem
  prende o protetor Matrix; comandos seriais `matrix`, `acordar`, `status`)
  e expansão pelo cartão: `CONFIG.TXT` legível e perfis com volume, nota
  e recordes em `/PERFIS/NOME/`.

Ideias para depois: MP3 no player (medindo memória), rádio streaming,
planilha editável, temas e calibração do toque na própria tela.

## Licença

MIT — veja [LICENSE](LICENSE). Feito por Rodrigo Ribeiro (Dingo Blog),
Matinhos-PR, com o dingoo (Muse) na bancada.
