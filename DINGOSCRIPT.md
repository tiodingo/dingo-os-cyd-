# DingoScript — a linguagem do Dingo OS

Linguagem de script própria do [Dingo OS](README.md), em português, um
comando por linha, feita para o ESP32 CYD **sem PSRAM**: interpretador leve,
buffers fixos, sem alocação dinâmica de memória, executando em fatias curtas
para nunca travar o toque nem o resto do sistema.

Tu escreve `MOSTRA Ola, Dingo!`, toca em **RODAR** e a tela obedece. É para
programar **dentro da própria plaquinha**, sem voltar para o computador e
sem compilar firmware novo a cada ideia.

- 📦 Instalar o Dingo OS com DingoScript pela **Dingo Loja**:
  https://dingo-loja.vercel.app
- 🌐 Página do projeto: https://tiodingo.github.io/dingo-os-cyd-/
- 📝 Matéria completa no Dingo Blog:
  https://www.dingoblog.com/2026/12/dingoscript-dingo-os-esp32-cyd.html
- 💻 Código: [`src/dingo_script.h`](src/dingo_script.h) (o interpretador) e
  `src/main.cpp` (o app **Script** na placa)

> **Estado em 23/12/2026:** v1 implementada, testada no PC (interpretador
> rodando fora da placa, com os 5 exemplos e os casos de erro), compilada
> com sucesso (flash 91,2% da partição do app, RAM estática 18,3%),
> publicada no catálogo da Dingo Loja e **rodando na placa de verdade** —
> o Rodrigo instalou pela loja, abriu o app Script e rodou exemplo na tela
> real (vídeo da bancada em 23/12/2026). A validação completa, item a item
> (editor, salvar/carregar no SD, LED, todos os exemplos), ainda está em
> andamento. Veja [Estado honesto](#estado-honesto).

![Prévia desenhada do DingoScript v1: desktop do Dingo OS com o app Script, janela de exemplos e o joguinho Toque no alvo](https://tiodingo.github.io/dingo-os-cyd-/#dingoscript)

*Prévia desenhada a partir do código — não é foto da placa.*

## Como instalar

### Pela Dingo Loja (sem cabo, recomendado)

1. Com o launcher da **Dingo Loja** instalado no CYD e o Wi-Fi configurado,
   abra a grade de projetos.
2. Toque em **Dingo OS** e depois em **INSTALAR**.
3. A placa baixa o firmware pelo Wi-Fi, instala na partição livre e reinicia
   já no Dingo OS atualizado, com o app **Script** no desktop.
4. Para voltar: dentro do Dingo OS há o botão **voltar pra loja**, que troca
   a partição de boot e devolve você para a grade.

> ⚠️ O botão de voltar funciona quando o projeto foi instalado pela loja,
> porque é aí que o launcher fica guardado na outra partição. Se você gravar
> um firmware direto pelo cabo por cima do launcher, o botão avisa que não
> achou a loja — sem apagar nada e sem travar. E como sempre na bancada:
> **backup da flash antes de mexer**.

Página da loja: https://dingo-loja.vercel.app

### Compilando você mesmo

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

> 💡 Backup antes de gravar por cima de qualquer firmware:
> `esptool --port /dev/ttyUSB0 --baud 460800 read-flash 0x0 0x400000 backup.bin`
> (no Windows, troque `/dev/ttyUSB0` por `COM3`).

## Como usar: o app Script

1. No desktop do Dingo OS, toque no ícone **Script** (terminalzinho verde
   `>_`, última linha da grade).
2. Toque num exemplo para carregar e depois **RODAR**. O script roda em tela
   cheia; o botão **PARAR** no canto superior direito encerra quando você
   quiser. Quando termina, uma faixa embaixo avisa e um toque volta.
3. **EDITAR** abre o editor na própria tela: teclado com página de símbolos
   (botão **SIMB**), **LINHA** quebra a linha, e embaixo **RODAR**,
   **SALVAR** (grava em `/SCRIPTS/MEU.DS` no cartão SD) e **VOLTAR**
   (guarda só na memória).
4. **AJUDA** mostra os comandos em 3 páginas, na própria placa, sem precisar
   abrir o computador.
5. **Meu script (SD)** recarrega o que foi salvo em `/SCRIPTS/MEU.DS`. Sem
   cartão, o script vive só na memória enquanto a placa estiver ligada.

Erro de script não trava nada: a execução para e a faixa embaixo mostra
**o número da linha e o motivo em português** — falta de `FIM`, comando
desconhecido, divisão por zero, variável que não existe, laço infinito.

## Teu primeiro script

Isso aqui é o começo do exemplo **Ola, caveira**, do jeitinho que está
dentro do firmware:

```text
FUNDO PRETO
COR AMARELO
MOSTRA Ola, Dingo!
MOSTRA Eu sou o DingoScript.
CAVEIRA 120 150 4
SOM 880 120
ESPERA 300
SOM 1320 220
COR VERDE
TEXTO 52 252 2 Toca na tela
ESPERA_TOQUE
COR CIANO
TEXTO 30 285 1 Voce tocou em {TOQUE_X}, {TOQUE_Y}
```

Lê de cima para baixo e você já sabe o filme inteiro: fundo preto, texto
amarelo, caveirinha no meio, dois bipes, espera o dedo e mostra as
coordenadas do toque. Sem ponto e vírgula, sem chave abrindo e fechando,
sem import. Comandos e variáveis não ligam para maiúscula/minúscula.

## Comandos da v1

| Comando | O que faz |
|---|---|
| `MOSTRA texto {VAR}` | escreve na tela, linha após linha (`{VAR}` mostra o valor da variável) |
| `TEXTO x y tamanho texto` | escreve numa posição (tamanho 1, 2 ou 3) |
| `COR nome` ou `COR 0..9` | cor atual dos desenhos e textos (nome ou número da paleta) |
| `FUNDO nome` | troca a cor de fundo e limpa a tela |
| `LIMPA` | limpa a tela com a cor de fundo |
| `PONTO x y [cor]` | um pontinho |
| `LINHA x1 y1 x2 y2 [cor]` | uma linha |
| `CAIXA x y larg alt [cor]` | retângulo cheio |
| `MOLDURA x y larg alt [cor]` | retângulo só no contorno |
| `DISCO x y raio [cor]` | círculo cheio |
| `CIRCULO x y raio [cor]` | círculo só no contorno |
| `CAVEIRA x y escala` | a caveirinha do Dingo OS (escala de 1 a 6) |
| `FAZ NOME valor` ou `NOME = valor` | guarda um valor numa variável |
| `SE condição` / `SENAO` / `FIM` | decisão (comparações `= < > <= >= <>`) |
| `REPETE vezes` / `FIM` | repete o bloco |
| `ENQUANTO condição` / `FIM` | repete enquanto a condição for verdade |
| `ESPERA milissegundos` | pausa sem travar o sistema |
| `ESPERA_TOQUE` | espera o dedo; guarda onde tocou em `TOQUE_X`/`TOQUE_Y` |
| `SOM frequência ms` / `BIP` | nota na caixinha de som / bipe curto |
| `LED vermelho verde azul` | LED RGB da placa (0 apaga, 1 acende) |
| `TERMINA` | encerra o script |
| `# comentário` | linha ignorada |

Nos comandos de desenho, a cor entre colchetes é opcional: sem ela, usa a
cor atual do `COR`. Coordenadas da tela cheia: **x de 0 a 239, y de 0 a
319** (a tela em pé, 240×320).

### Expressões, variáveis prontas e cores

- Conta completa: `+ - * / % ( )` e as funções `SORTEIA(a,b)`, `ABS(x)`,
  `RAIZ(x)`, `MIN(a,b)` e `MAX(a,b)`.
- Variáveis prontas: `TOQUE_X`, `TOQUE_Y`, `TOCOU` (1 se tocou desde a
  última leitura), `TEMPO` (segundos), `LARGURA` (240), `ALTURA` (320) e
  `PI`.
- Cores em português: `PRETO BRANCO VERMELHO ROSA VERDE VERDE_ESCURO AZUL
  CIANO AMARELO LARANJA ROXO CINZA MARROM` — ou `COR 0` até `COR 9` para
  girar pela paleta, como no exemplo Arco-iris (`COR I % 10`).

## Os 5 exemplos que já vêm dentro

Código real, exatamente como está no firmware (`DS_EXAMPLES` em
`src/dingo_script.h`).

### 1. Ola, caveira

Texto, caveirinha desenhada, som e espera o toque mostrando onde você
tocou. O código completo está em [Teu primeiro script](#teu-primeiro-script).

### 2. Chuva de estrelas

`REPETE` com `SORTEIA` desenhando 140 estrelas coloridas:

```text
# Chuva de estrelas: REPETE + SORTEIA
FUNDO PRETO
COR BRANCO
MOSTRA Chuva de estrelas!
REPETE 140
FAZ X SORTEIA(0, 239)
FAZ Y SORTEIA(0, 319)
FAZ R SORTEIA(1, 3)
COR SORTEIA(0, 9)
DISCO X Y R
ESPERA 25
FIM
CAVEIRA 120 170 3
COR AMARELO
TEXTO 62 262 2 Pronto!
```

### 3. Toque no alvo

Um joguinho inteiro em script: 5 rodadas, pontos, som de acerto e de erro,
usando `ENQUANTO`, `SE/SENAO` e `ESPERA_TOQUE`. Se dá para fazer jogo, dá
para fazer o resto:

```text
# Toque no alvo: um joguinho inteiro
FUNDO PRETO
FAZ PONTOS 0
FAZ RODADA 0
ENQUANTO RODADA < 5
FAZ RODADA RODADA + 1
LIMPA
FAZ ALVOX SORTEIA(45, 195)
FAZ ALVOY SORTEIA(70, 255)
DISCO ALVOX ALVOY 24 VERMELHO
DISCO ALVOX ALVOY 14 BRANCO
DISCO ALVOX ALVOY 7 VERMELHO
COR AMARELO
TEXTO 10 10 2 Pontos: {PONTOS}
ESPERA_TOQUE
FAZ DX TOQUE_X - ALVOX
FAZ DY TOQUE_Y - ALVOY
SE DX * DX + DY * DY < 900
FAZ PONTOS PONTOS + 1
SOM 1560 90
SENAO
SOM 220 170
FIM
FIM
LIMPA
CAVEIRA 120 120 4
COR AMARELO
TEXTO 52 212 2 Fim de jogo!
COR BRANCO
TEXTO 72 248 2 Pontos: {PONTOS}
```

### 4. Arco-iris

Círculos crescendo, trocando de cor pela paleta:

```text
# Arco-iris: circulos crescendo
FUNDO PRETO
COR BRANCO
MOSTRA Arco-iris da bancada
FAZ I 1
REPETE 22
COR I % 10
CIRCULO 120 175 I * 6
FAZ I I + 1
ESPERA 70
FIM
CAVEIRA 120 175 3
```

### 5. Musiquinha

Notas na caixinha de som com o LED RGB da placa piscando junto:

```text
# Musiquinha: notas e LED piscando
FUNDO PRETO
COR AMARELO
MOSTRA Musiquinha do Dingo
CAVEIRA 120 150 4
LED 1 0 0
SOM 523 220
ESPERA 250
LED 0 1 0
SOM 659 220
ESPERA 250
LED 0 0 1
SOM 784 220
ESPERA 250
LED 1 1 0
SOM 1046 340
ESPERA 380
LED 0 1 1
SOM 784 220
ESPERA 250
LED 1 0 1
SOM 880 220
ESPERA 250
LED 1 0 0
SOM 784 220
ESPERA 250
LED 0 1 0
SOM 659 420
ESPERA 460
LED 0 0 0
COR VERDE
TEXTO 78 262 2 Acabou!
```

## Estado honesto

Porcentagens do que a v1 se propôs a ser, em 23/12/2026:

| Parte | Estado |
|---|---|
| Interpretador e comandos da v1 | **100%** — implementado, testado no PC, compilado e rodando na placa |
| App Script (exemplos, RODAR/PARAR, AJUDA) | **100%** — na placa, exemplo rodado na tela real |
| Editor na tela e salvar/carregar no SD | **90%** — implementado e compilado; validação completa na placa em andamento |
| LED RGB pelo script | **90%** — implementado (GPIO 4/16/17, acende com nível baixo); conferir pino a pino no teste físico |
| Validação física completa, item a item | **em andamento** — começou em 23/12/2026 |
| Funções próprias, listas, variável de texto, arquivos e Wi-Fi pelo script | **0%** — não existe ainda (ver abaixo) |

**Funciona:** o interpretador inteiro rodou fora da placa, com os 5 exemplos
até o fim, o Toque no alvo pontuando certo (5 acertos e 0 erros no teste
automático) e os erros — falta de `FIM`, comando desconhecido, divisão por
zero, variável que não existe, laço infinito — apontando a linha sem travar
nada. Compilou ocupando 91,2% da partição do app, com a RAM estática em
18,3%. A versão está no catálogo da Dingo Loja e o app com exemplo já rodou
na placa de verdade.

**Em andamento:** a prova física completa aqui na bancada — editor digitando
na tela real, salvar e recarregar `/SCRIPTS/MEU.DS` no SD, LED nos pinos
dele e os 5 exemplos um por um. Quando fechar, esta seção é atualizada com
o resultado real.

**Não existe ainda:** funções próprias, listas, variável de texto, ler e
gravar arquivos pelo script, Wi-Fi pelo script e som de vários canais. São
ideias para as próximas versões, se fizer sentido — e a partição em 91,2%
avisa que recurso grande novo vai pedir economia em outro lugar. Sobram
cerca de 115 KB: cada novidade daqui para frente é escolha, não
empilhamento.

## Limites honestos da v1

- Script de até **1.536 letras**, **140 linhas** e **20 variáveis**, com
  blocos aninhados até **6 níveis**.
- Proteção contra laço infinito: para sozinho depois de **500 mil passos**.
- O teclado da placa só tem maiúsculas: o texto digitado sai em maiúsculas
  (os exemplos internos têm maiúsculas e minúsculas). Comandos e variáveis
  não ligam para isso.
- O editor não tem desfazer nem cursor no meio do texto: apaga do fim, como
  o editor de notas.
- O comando `LED` usa os pinos do LED RGB do CYD (GPIO 4/16/17, acende com
  nível baixo) — em outras revisões da placa os pinos podem mudar.
- A partição do app está em 91,2%: sobram cerca de 115 KB.

É uma v1 de verdade: pequena, limitada e funcionando dentro do que promete.
Use por sua conta e risco, como todo firmware de bancada — backup antes de
gravar.

## Para quem for mexer no código

- [`src/dingo_script.h`](src/dingo_script.h) — o interpretador inteiro, sem
  depender de TFT nem de Arduino: quem desenha, toca som e acende LED é o
  "host" (`src/main.cpp` na placa). Buffers fixos, sem alocação dinâmica,
  execução em fatias para não travar a interface.
- Teste no PC, com host falso que registra desenho/som/toque (pasta
  `dingoscript-teste/` no repositório de trabalho):

  ```bash
  g++ -std=c++17 -Wall -Wextra -o /tmp/teste_ds teste_dingoscript.cpp -lm
  ```

- Comando serial `script` roda a Chuva de estrelas sem tocar na tela
  (bancada); `script parar` encerra.

## Veja também

- [README do Dingo OS](README.md) — o sistema inteiro
- Página do projeto: https://tiodingo.github.io/dingo-os-cyd-/
- Dingo Loja (instalar na plaquinha pelo Wi-Fi): https://dingo-loja.vercel.app
- Matéria do DingoScript no Dingo Blog:
  https://www.dingoblog.com/2026/12/dingoscript-dingo-os-esp32-cyd.html
- Matéria do Dingo OS: https://www.dingoblog.com/2026/12/dingo-os-esp32-cyd.html
- Mais bancada em www.dingoblog.com

Licença MIT, a mesma do Dingo OS — veja [LICENSE](LICENSE). Feito por
Rodrigo Ribeiro (Dingo Blog), Matinhos-PR, com o dingoo na bancada.
