// DingoScript v1 - linguagem de script do Dingo OS (ESP32 CYD, sem PSRAM)
// Interpretador leve, sem alocacao dinamica: buffers fixos, passo a passo
// (nao trava a interface), comandos em portugues, um comando por linha.
//
// Este cabecalho nao conhece TFT nem Arduino: quem desenha/toca e o
// "host" (main.cpp na placa, teste no PC). Assim a logica da linguagem
// pode ser testada fora da placa antes de gravar.
//
// Comandos (maiusculas/minusculas tanto faz, # comenta a linha):
//   MOSTRA texto {variavel}      escreve na tela, linha apos linha
//   TEXTO x y tamanho texto      escreve numa posicao (tamanho 1, 2 ou 3)
//   COR nome | COR numero        cor atual (0..9 = paleta)
//   FUNDO nome                   fundo novo (limpa a tela)
//   LIMPA                        limpa com a cor de fundo
//   PONTO x y [cor]              LINHA x1 y1 x2 y2 [cor]
//   CAIXA x y larg alt [cor]     caixa cheia
//   MOLDURA x y larg alt [cor]   caixa so no contorno
//   DISCO x y raio [cor]         circulo cheio
//   CIRCULO x y raio [cor]       circulo so no contorno
//   CAVEIRA x y escala           a caveirinha do Dingo OS (escala 1..6)
//   FAZ nome expressao           guarda valor (ou: nome = expressao)
//   SE condicao / SENAO / FIM    condicao: = < > <= >= <>
//   REPETE vezes / FIM           repete o bloco
//   ENQUANTO condicao / FIM      repete enquanto for verdade
//   ESPERA milissegundos         pausa sem travar o sistema
//   ESPERA_TOQUE                 espera o dedo; TOQUE_X/TOQUE_Y guardam onde
//   SOM frequencia milissegundos nota no alto-falante
//   BIP                          bipe curto
//   LED vermelho verde azul      LED RGB da placa (0 apaga, 1 acende)
//   TERMINA                      encerra o script
// Expressoes: + - * / % ( ), SORTEIA(a,b), ABS(x), RAIZ(x), MIN(a,b),
// MAX(a,b) e as variaveis prontas TOQUE_X, TOQUE_Y, TOCOU (1 se tocou
// desde a ultima leitura), TEMPO (segundos), LARGURA (240), ALTURA (320).
// Cores: PRETO BRANCO VERMELHO ROSA VERDE VERDE_ESCURO AZUL CIANO
//        AMARELO LARANJA ROXO CINZA MARROM
#pragma once
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <ctype.h>
#include <stdio.h>

#define DS_MAX_SCRIPT 1536
#define DS_MAX_LINES 140
#define DS_MAX_VARS 20
#define DS_MAX_DEPTH 6
#define DS_LINE_MAX 160
#define DS_MAX_STEPS 500000UL

struct DsHost {
  void* ctx;
  void (*clear)(void* ctx, uint16_t color);
  void (*text)(void* ctx, int x, int y, int size, const char* s, uint16_t color);
  void (*point)(void* ctx, int x, int y, uint16_t color);
  void (*line)(void* ctx, int x1, int y1, int x2, int y2, uint16_t color);
  void (*rect)(void* ctx, int x, int y, int w, int h, uint16_t color, bool filled);
  void (*circle)(void* ctx, int x, int y, int r, uint16_t color, bool filled);
  void (*skull)(void* ctx, int x, int y, int scale);
  void (*sound)(void* ctx, int freq, int ms);
  void (*led)(void* ctx, int r, int g, int b);
  uint32_t (*nowMs)(void* ctx);
  int (*randomInt)(void* ctx, int lo, int hi);
};

struct DsVar { char name[16]; float value; bool used; };
enum DsFrameKind { DS_F_REPETE, DS_F_ENQUANTO, DS_F_SE };
struct DsFrame { DsFrameKind kind; int line; int remaining; };

struct DsState {
  const DsHost* host;
  char script[DS_MAX_SCRIPT + 1];
  uint16_t lineOff[DS_MAX_LINES];
  int lineCount;
  int pc;
  DsFrame stack[DS_MAX_DEPTH];
  int depth;
  DsVar vars[DS_MAX_VARS];
  uint16_t color;
  uint16_t bg;
  int printY;
  bool running;
  bool finished;
  bool waitTouch;
  uint32_t waitUntil;
  int touchX;
  int touchY;
  bool touchedFlag;
  char error[72];
  int errorLine;  // 1-based, 0 = sem erro
  uint32_t stepsTotal;
};

// ---------- Cores ----------
struct DsColorName { const char* name; uint16_t rgb565; };
static const DsColorName DS_COLORS[] = {
  {"PRETO", 0x0000}, {"BRANCO", 0xFFFF}, {"VERMELHO", 0xD926},
  {"ROSA", 0xF9A6}, {"VERDE", 0x07E0}, {"VERDE_ESCURO", 0x03E0},
  {"AZUL", 0x2C7F}, {"CIANO", 0x07FF}, {"AMARELO", 0xFFE0},
  {"LARANJA", 0xFD20}, {"ROXO", 0x781F}, {"CINZA", 0xB596},
  {"MARROM", 0x8A22},
};
static const uint16_t DS_PALETTE[10] = {
  0xD926, 0xFD20, 0xFFE0, 0x07E0, 0x07FF,
  0x2C7F, 0x781F, 0xF9A6, 0xFFFF, 0xB596,
};
static bool dsColorByName(const char* name, uint16_t& out) {
  for (size_t i = 0; i < sizeof(DS_COLORS) / sizeof(DS_COLORS[0]); i++)
    if (strcmp(name, DS_COLORS[i].name) == 0) { out = DS_COLORS[i].rgb565; return true; }
  return false;
}

// ---------- Utilidades de leitura ----------
static const char* dsSkipSpaces(const char* p) {
  while (*p == ' ' || *p == '\t') p++;
  return p;
}
// Le uma palavra (letras, digitos, _) em maiusculas. Retorna o resto.
static const char* dsReadWord(const char* p, char* out, int outMax) {
  p = dsSkipSpaces(p);
  int n = 0;
  while (*p && (isalnum((unsigned char)*p) || *p == '_')) {
    if (n < outMax - 1) out[n++] = (char)toupper((unsigned char)*p);
    p++;
  }
  out[n] = 0;
  return p;
}
static void dsGetLine(const DsState* st, int idx, char* buf, int bufMax) {
  const char* src = st->script + st->lineOff[idx];
  int n = 0;
  while (src[n] && src[n] != '\n' && n < bufMax - 1) { buf[n] = src[n]; n++; }
  buf[n] = 0;
}
// Primeira palavra da linha (maiuscula), "" se vazia/comentario.
static void dsLineCommand(const DsState* st, int idx, char* out, int outMax) {
  char line[DS_LINE_MAX];
  dsGetLine(st, idx, line, sizeof(line));
  const char* p = dsSkipSpaces(line);
  if (*p == 0 || *p == '#') { out[0] = 0; return; }
  dsReadWord(p, out, outMax);
}
static bool dsIsOpener(const char* cmd) {
  return strcmp(cmd, "SE") == 0 || strcmp(cmd, "REPETE") == 0 ||
         strcmp(cmd, "ENQUANTO") == 0;
}

static void dsFail(DsState* st, const char* msg) {
  if (st->errorLine) return;
  snprintf(st->error, sizeof(st->error), "%s", msg);
  st->errorLine = st->pc + 1;
  st->running = false;
  st->finished = true;
}

// ---------- Variaveis ----------
static DsVar* dsFindVar(DsState* st, const char* name) {
  for (int i = 0; i < DS_MAX_VARS; i++)
    if (st->vars[i].used && strcmp(st->vars[i].name, name) == 0) return &st->vars[i];
  return nullptr;
}
static bool dsSetVar(DsState* st, const char* name, float value) {
  if (strcmp(name, "TEMPO") == 0 || strcmp(name, "TOCOU") == 0 ||
      strcmp(name, "LARGURA") == 0 || strcmp(name, "ALTURA") == 0 ||
      strcmp(name, "PI") == 0) {
    dsFail(st, "essa variavel e pronta, nao da pra mudar");
    return false;
  }
  DsVar* v = dsFindVar(st, name);
  if (!v) {
    for (int i = 0; i < DS_MAX_VARS; i++)
      if (!st->vars[i].used) { v = &st->vars[i]; break; }
    if (!v) { dsFail(st, "variaveis demais (maximo 20)"); return false; }
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->used = true;
  }
  v->value = value;
  return true;
}

// ---------- Expressoes ----------
struct DsExpr {
  DsState* st;
  const char* p;
  bool err;
};
static float dsParseExpr(DsExpr* e);
static float dsParseAtom(DsExpr* e) {
  e->p = dsSkipSpaces(e->p);
  if (*e->p == '(') {
    e->p++;
    float v = dsParseExpr(e);
    e->p = dsSkipSpaces(e->p);
    if (*e->p == ')') e->p++;
    else e->err = true;
    return v;
  }
  if (isdigit((unsigned char)*e->p) || *e->p == '.') {
    char* end = nullptr;
    float v = strtof(e->p, &end);
    if (end == e->p) { e->err = true; return 0; }
    e->p = end;
    return v;
  }
  char word[20];
  const char* rest = dsReadWord(e->p, word, sizeof(word));
  if (!word[0]) { e->err = true; return 0; }
  e->p = rest;
  // Funcoes com parenteses
  const char* q = dsSkipSpaces(e->p);
  if (*q == '(') {
    e->p = q + 1;
    float a = dsParseExpr(e);
    float b = 0;
    bool two = false;
    e->p = dsSkipSpaces(e->p);
    if (*e->p == ',') { e->p++; b = dsParseExpr(e); two = true; }
    e->p = dsSkipSpaces(e->p);
    if (*e->p == ')') e->p++;
    else e->err = true;
    if (strcmp(word, "SORTEIA") == 0) {
      if (!two) { e->err = true; return 0; }
      int lo = (int)a, hi = (int)b;
      if (hi < lo) { int t = lo; lo = hi; hi = t; }
      return (float)e->st->host->randomInt(e->st->host->ctx, lo, hi);
    }
    if (strcmp(word, "ABS") == 0) return fabsf(a);
    if (strcmp(word, "RAIZ") == 0) return a < 0 ? 0 : sqrtf(a);
    if (strcmp(word, "MIN") == 0) return two ? (a < b ? a : b) : a;
    if (strcmp(word, "MAX") == 0) return two ? (a > b ? a : b) : a;
    e->err = true;
    return 0;
  }
  // Variaveis prontas
  if (strcmp(word, "TEMPO") == 0)
    return (float)e->st->host->nowMs(e->st->host->ctx) / 1000.0f;
  if (strcmp(word, "TOCOU") == 0) {
    float v = e->st->touchedFlag ? 1.0f : 0.0f;
    e->st->touchedFlag = false;
    return v;
  }
  if (strcmp(word, "LARGURA") == 0) return 240.0f;
  if (strcmp(word, "ALTURA") == 0) return 320.0f;
  if (strcmp(word, "PI") == 0) return 3.14159265f;
  DsVar* v = dsFindVar(e->st, word);
  if (!v) {
    char msg[72];
    snprintf(msg, sizeof(msg), "variavel nao existe: %s", word);
    dsFail(e->st, msg);
    e->err = true;
    return 0;
  }
  return v->value;
}
static float dsParseUnary(DsExpr* e) {
  e->p = dsSkipSpaces(e->p);
  if (*e->p == '-') { e->p++; return -dsParseUnary(e); }
  if (*e->p == '+') { e->p++; return dsParseUnary(e); }
  return dsParseAtom(e);
}
static float dsParseMul(DsExpr* e) {
  float v = dsParseUnary(e);
  for (;;) {
    e->p = dsSkipSpaces(e->p);
    char op = *e->p;
    if (op != '*' && op != '/' && op != '%') break;
    e->p++;
    float r = dsParseUnary(e);
    if (op == '*') v *= r;
    else if (r == 0) { dsFail(e->st, "divisao por zero"); e->err = true; return 0; }
    else if (op == '/') v /= r;
    else v = fmodf(v, r);
  }
  return v;
}
static float dsParseExpr(DsExpr* e) {
  float v = dsParseMul(e);
  for (;;) {
    e->p = dsSkipSpaces(e->p);
    char op = *e->p;
    if (op != '+' && op != '-') break;
    e->p++;
    float r = dsParseMul(e);
    v = (op == '+') ? v + r : v - r;
  }
  return v;
}
// Condicao: expressao [comparador expressao]. Sem comparador, vale != 0.
static bool dsParseCond(DsExpr* e) {
  float left = dsParseExpr(e);
  e->p = dsSkipSpaces(e->p);
  char op[3] = {0, 0, 0};
  if ((e->p[0] == '<' || e->p[0] == '>' || e->p[0] == '!') && e->p[1] == '=') {
    op[0] = e->p[0]; op[1] = '='; e->p += 2;
  } else if (e->p[0] == '<' && e->p[1] == '>') {
    op[0] = '<'; op[1] = '>'; e->p += 2;
  } else if (*e->p == '=' || *e->p == '<' || *e->p == '>') {
    op[0] = *e->p; e->p++;
  } else {
    return left != 0;
  }
  float right = dsParseExpr(e);
  if (strcmp(op, "=") == 0) return fabsf(left - right) < 0.0001f;
  if (strcmp(op, "<>") == 0 || strcmp(op, "!=") == 0)
    return fabsf(left - right) >= 0.0001f;
  if (strcmp(op, "<") == 0) return left < right;
  if (strcmp(op, ">") == 0) return left > right;
  if (strcmp(op, "<=") == 0) return left <= right;
  return left >= right;
}
static bool dsExprAtEnd(DsExpr* e) {
  e->p = dsSkipSpaces(e->p);
  return *e->p == 0 || *e->p == '#';
}
// Numero solto entre argumentos: pula espacos e virgula separadora.
static float dsParseArg(DsExpr* e) {
  float v = dsParseExpr(e);
  e->p = dsSkipSpaces(e->p);
  if (*e->p == ',') e->p++;
  return v;
}

// ---------- Texto com {expressao} dentro ----------
static void dsFormatNumber(float v, char* out, int outMax) {
  if (fabsf(v - roundf(v)) < 0.001f) {
    snprintf(out, outMax, "%d", (int)roundf(v));
    return;
  }
  snprintf(out, outMax, "%.2f", v);
  int n = (int)strlen(out);
  while (n > 0 && out[n - 1] == '0') out[--n] = 0;
  if (n > 0 && out[n - 1] == '.') out[--n] = 0;
}
static void dsInterpolate(DsState* st, const char* text, char* out, int outMax) {
  int n = 0;
  for (const char* p = text; *p && n < outMax - 1; p++) {
    if (*p == '{') {
      const char* close = strchr(p, '}');
      if (close && close - p < 60) {
        char inner[64];
        int len = (int)(close - p - 1);
        memcpy(inner, p + 1, len);
        inner[len] = 0;
        DsExpr e{st, inner, false};
        float v = dsParseExpr(&e);
        char num[24];
        dsFormatNumber(v, num, sizeof(num));
        for (int i = 0; num[i] && n < outMax - 1; i++) out[n++] = num[i];
        p = close;
        continue;
      }
    }
    out[n++] = *p;
  }
  out[n] = 0;
}
// MOSTRA: escreve com quebra de linha simples, cursor descendo.
static void dsPrint(DsState* st, const char* text) {
  char full[192];
  dsInterpolate(st, text, full, sizeof(full));
  const int maxChars = 26;
  const char* p = full;
  if (!*p) p = " ";
  while (*p) {
    int len = (int)strlen(p);
    int take = len <= maxChars ? len : maxChars;
    if (len > maxChars) {
      int brk = -1;
      for (int i = take; i > 8; i--)
        if (p[i] == ' ') { brk = i; break; }
      if (brk > 0) take = brk;
    }
    char chunk[40];
    memcpy(chunk, p, take);
    chunk[take] = 0;
    if (st->printY > 296) st->printY = 14;  // volta pro topo
    st->host->text(st->host->ctx, 8, st->printY, 1, chunk, st->color);
    st->printY += 18;
    p += take;
    while (*p == ' ') p++;
  }
}

// ---------- Blocos: pular ate SENAO/FIM do mesmo nivel ----------
// Retorna a linha do SENAO ou FIM correspondente, ou -1 se nao achar.
static int dsFindElseOrEnd(DsState* st, int fromLine, bool& isElse) {
  int depth = 0;
  char cmd[20];
  for (int i = fromLine; i < st->lineCount; i++) {
    dsLineCommand(st, i, cmd, sizeof(cmd));
    if (dsIsOpener(cmd)) depth++;
    else if (strcmp(cmd, "FIM") == 0) {
      if (depth == 0) { isElse = false; return i; }
      depth--;
    } else if (strcmp(cmd, "SENAO") == 0 && depth == 0) {
      isElse = true;
      return i;
    }
  }
  return -1;
}
static bool dsPushFrame(DsState* st, DsFrameKind kind, int remaining) {
  if (st->depth >= DS_MAX_DEPTH) {
    dsFail(st, "bloco dentro de bloco demais (maximo 6)");
    return false;
  }
  st->stack[st->depth].kind = kind;
  st->stack[st->depth].line = st->pc;
  st->stack[st->depth].remaining = remaining;
  st->depth++;
  return true;
}

// Cor opcional no fim dos comandos de desenho.
static uint16_t dsOptionalColor(DsState* st, DsExpr* e) {
  const char* p = dsSkipSpaces(e->p);
  if (*p == 0 || *p == '#') return st->color;
  char word[20];
  dsReadWord(p, word, sizeof(word));
  uint16_t c;
  if (word[0] && dsColorByName(word, c)) return c;
  dsFail(st, "cor desconhecida no fim do comando");
  e->err = true;
  return st->color;
}
static int dsClampI(float v, int lo, int hi) {
  int i = (int)roundf(v);
  return i < lo ? lo : (i > hi ? hi : i);
}

// ---------- Execucao de uma linha ----------
static void dsExecLine(DsState* st) {
  char line[DS_LINE_MAX];
  dsGetLine(st, st->pc, line, sizeof(line));
  const char* p = dsSkipSpaces(line);
  if (*p == 0 || *p == '#') { st->pc++; return; }
  char cmd[20];
  const char* rest = dsReadWord(p, cmd, sizeof(cmd));
  if (!cmd[0]) { dsFail(st, "linha estranha, nao entendi"); return; }
  DsExpr e{st, rest, false};
  const DsHost* h = st->host;

  if (strcmp(cmd, "MOSTRA") == 0) {
    const char* text = dsSkipSpaces(rest);
    dsPrint(st, text);
    st->pc++;
  } else if (strcmp(cmd, "TEXTO") == 0) {
    int x = dsClampI(dsParseArg(&e), -40, 280);
    int y = dsClampI(dsParseArg(&e), -20, 340);
    int size = dsClampI(dsParseArg(&e), 1, 3);
    if (e.err) { if (!st->errorLine) dsFail(st, "TEXTO precisa de x y tamanho texto"); return; }
    char out[160];
    dsInterpolate(st, dsSkipSpaces(e.p), out, sizeof(out));
    h->text(h->ctx, x, y, size, out, st->color);
    st->pc++;
  } else if (strcmp(cmd, "COR") == 0) {
    char word[20];
    const char* after = dsReadWord(rest, word, sizeof(word));
    uint16_t c;
    if (word[0] && dsColorByName(word, c) && dsSkipSpaces(after)[0] == 0) {
      st->color = c;
    } else {
      float v = dsParseExpr(&e);
      if (e.err || !dsExprAtEnd(&e)) { if (!st->errorLine) dsFail(st, "COR precisa de nome ou numero"); return; }
      int idx = ((int)roundf(v) % 10 + 10) % 10;
      st->color = DS_PALETTE[idx];
    }
    st->pc++;
  } else if (strcmp(cmd, "FUNDO") == 0) {
    char word[20];
    dsReadWord(rest, word, sizeof(word));
    uint16_t c;
    if (!dsColorByName(word, c)) { dsFail(st, "FUNDO precisa de uma cor"); return; }
    st->bg = c;
    st->printY = 14;
    h->clear(h->ctx, c);
    st->pc++;
  } else if (strcmp(cmd, "LIMPA") == 0) {
    st->printY = 14;
    h->clear(h->ctx, st->bg);
    st->pc++;
  } else if (strcmp(cmd, "PONTO") == 0) {
    int x = dsClampI(dsParseArg(&e), -10, 250);
    int y = dsClampI(dsParseArg(&e), -10, 330);
    uint16_t c = dsOptionalColor(st, &e);
    if (e.err) { if (!st->errorLine) dsFail(st, "PONTO precisa de x y"); return; }
    h->point(h->ctx, x, y, c);
    st->pc++;
  } else if (strcmp(cmd, "LINHA") == 0) {
    int x1 = dsClampI(dsParseArg(&e), -60, 300);
    int y1 = dsClampI(dsParseArg(&e), -60, 380);
    int x2 = dsClampI(dsParseArg(&e), -60, 300);
    int y2 = dsClampI(dsParseArg(&e), -60, 380);
    uint16_t c = dsOptionalColor(st, &e);
    if (e.err) { if (!st->errorLine) dsFail(st, "LINHA precisa de x1 y1 x2 y2"); return; }
    h->line(h->ctx, x1, y1, x2, y2, c);
    st->pc++;
  } else if (strcmp(cmd, "CAIXA") == 0 || strcmp(cmd, "MOLDURA") == 0) {
    bool filled = strcmp(cmd, "CAIXA") == 0;
    int x = dsClampI(dsParseArg(&e), -60, 300);
    int y = dsClampI(dsParseArg(&e), -60, 380);
    int w = dsClampI(dsParseArg(&e), 0, 320);
    int hh = dsClampI(dsParseArg(&e), 0, 400);
    uint16_t c = dsOptionalColor(st, &e);
    if (e.err) { if (!st->errorLine) dsFail(st, "CAIXA precisa de x y largura altura"); return; }
    h->rect(h->ctx, x, y, w, hh, c, filled);
    st->pc++;
  } else if (strcmp(cmd, "DISCO") == 0 || strcmp(cmd, "CIRCULO") == 0) {
    bool filled = strcmp(cmd, "DISCO") == 0;
    int x = dsClampI(dsParseArg(&e), -60, 300);
    int y = dsClampI(dsParseArg(&e), -60, 380);
    int r = dsClampI(dsParseArg(&e), 0, 200);
    uint16_t c = dsOptionalColor(st, &e);
    if (e.err) { if (!st->errorLine) dsFail(st, "DISCO precisa de x y raio"); return; }
    h->circle(h->ctx, x, y, r, c, filled);
    st->pc++;
  } else if (strcmp(cmd, "CAVEIRA") == 0) {
    int x = dsClampI(dsParseArg(&e), 0, 240);
    int y = dsClampI(dsParseArg(&e), 0, 320);
    int scale = dsClampI(dsParseArg(&e), 1, 6);
    if (e.err) { if (!st->errorLine) dsFail(st, "CAVEIRA precisa de x y escala"); return; }
    h->skull(h->ctx, x, y, scale);
    st->pc++;
  } else if (strcmp(cmd, "FAZ") == 0) {
    char name[20];
    const char* after = dsReadWord(rest, name, sizeof(name));
    if (!name[0]) { dsFail(st, "FAZ precisa do nome da variavel"); return; }
    after = dsSkipSpaces(after);
    if (*after == '=') after++;
    DsExpr ve{st, after, false};
    float v = dsParseExpr(&ve);
    if (ve.err || !dsExprAtEnd(&ve)) { if (!st->errorLine) dsFail(st, "valor estranho no FAZ"); return; }
    if (!dsSetVar(st, name, v)) return;
    st->pc++;
  } else if (strcmp(cmd, "SE") == 0) {
    bool cond = dsParseCond(&e);
    if (e.err || !dsExprAtEnd(&e)) { if (!st->errorLine) dsFail(st, "condicao estranha no SE"); return; }
    if (cond) {
      if (!dsPushFrame(st, DS_F_SE, 0)) return;
      st->pc++;
    } else {
      bool isElse = false;
      int target = dsFindElseOrEnd(st, st->pc + 1, isElse);
      if (target < 0) { dsFail(st, "SE sem FIM"); return; }
      if (isElse) {
        // Entra no SENAO: a moldura faz o FIM fechar certinho.
        int savedPc = st->pc;
        st->pc = target;
        if (!dsPushFrame(st, DS_F_SE, 0)) return;
        st->stack[st->depth - 1].line = savedPc;
        st->pc = target + 1;
      } else {
        st->pc = target + 1;
      }
    }
  } else if (strcmp(cmd, "SENAO") == 0) {
    // Chegou aqui vindo do bloco verdadeiro: pula ate o FIM.
    if (st->depth == 0 || st->stack[st->depth - 1].kind != DS_F_SE) {
      dsFail(st, "SENAO sem SE");
      return;
    }
    st->depth--;
    bool isElse = false;
    int target = dsFindElseOrEnd(st, st->pc + 1, isElse);
    if (target < 0 || isElse) { dsFail(st, "SE sem FIM"); return; }
    st->pc = target + 1;
  } else if (strcmp(cmd, "REPETE") == 0) {
    float v = dsParseExpr(&e);
    if (e.err || !dsExprAtEnd(&e)) { if (!st->errorLine) dsFail(st, "REPETE precisa de um numero"); return; }
    int times = dsClampI(v, 0, 100000);
    if (times <= 0) {
      bool isElse = false;
      int target = dsFindElseOrEnd(st, st->pc + 1, isElse);
      if (target < 0 || isElse) { dsFail(st, "REPETE sem FIM"); return; }
      st->pc = target + 1;
    } else {
      if (!dsPushFrame(st, DS_F_REPETE, times)) return;
      st->pc++;
    }
  } else if (strcmp(cmd, "ENQUANTO") == 0) {
    bool cond = dsParseCond(&e);
    if (e.err || !dsExprAtEnd(&e)) { if (!st->errorLine) dsFail(st, "condicao estranha no ENQUANTO"); return; }
    bool jaDentro = st->depth > 0 &&
                    st->stack[st->depth - 1].kind == DS_F_ENQUANTO &&
                    st->stack[st->depth - 1].line == st->pc;
    if (cond) {
      if (!jaDentro && !dsPushFrame(st, DS_F_ENQUANTO, 0)) return;
      st->pc++;
    } else {
      if (jaDentro) st->depth--;
      bool isElse = false;
      int target = dsFindElseOrEnd(st, st->pc + 1, isElse);
      if (target < 0 || isElse) { dsFail(st, "ENQUANTO sem FIM"); return; }
      st->pc = target + 1;
    }
  } else if (strcmp(cmd, "FIM") == 0) {
    if (st->depth == 0) { dsFail(st, "FIM sem bloco aberto"); return; }
    DsFrame& f = st->stack[st->depth - 1];
    if (f.kind == DS_F_REPETE) {
      f.remaining--;
      if (f.remaining > 0) st->pc = f.line + 1;
      else { st->depth--; st->pc++; }
    } else if (f.kind == DS_F_ENQUANTO) {
      st->pc = f.line;  // reavalia a condicao
    } else {
      st->depth--;
      st->pc++;
    }
  } else if (strcmp(cmd, "ESPERA") == 0) {
    float v = dsParseExpr(&e);
    if (e.err || !dsExprAtEnd(&e)) { if (!st->errorLine) dsFail(st, "ESPERA precisa dos milissegundos"); return; }
    int ms = dsClampI(v, 0, 60000);
    st->waitUntil = h->nowMs(h->ctx) + (uint32_t)ms;
    st->pc++;
  } else if (strcmp(cmd, "ESPERA_TOQUE") == 0) {
    st->waitTouch = true;
    st->pc++;
  } else if (strcmp(cmd, "SOM") == 0) {
    int freq = dsClampI(dsParseArg(&e), 50, 5000);
    int ms = dsClampI(dsParseArg(&e), 10, 2000);
    if (e.err) { if (!st->errorLine) dsFail(st, "SOM precisa de frequencia e tempo"); return; }
    h->sound(h->ctx, freq, ms);
    st->pc++;
  } else if (strcmp(cmd, "BIP") == 0) {
    h->sound(h->ctx, 1250, 70);
    st->pc++;
  } else if (strcmp(cmd, "LED") == 0) {
    int r = dsParseArg(&e) != 0 ? 1 : 0;
    int g = dsParseArg(&e) != 0 ? 1 : 0;
    int b = dsParseArg(&e) != 0 ? 1 : 0;
    if (e.err) { if (!st->errorLine) dsFail(st, "LED precisa de vermelho verde azul"); return; }
    h->led(h->ctx, r, g, b);
    st->pc++;
  } else if (strcmp(cmd, "TERMINA") == 0) {
    st->pc = st->lineCount;
  } else {
    // Atalho: NOME = expressao
    const char* q = dsSkipSpaces(rest);
    if (*q == '=' && q[1] != '=') {
      DsExpr ve{st, q + 1, false};
      float v = dsParseExpr(&ve);
      if (ve.err || !dsExprAtEnd(&ve)) { if (!st->errorLine) dsFail(st, "valor estranho na atribuicao"); return; }
      if (!dsSetVar(st, cmd, v)) return;
      st->pc++;
    } else {
      char msg[72];
      snprintf(msg, sizeof(msg), "comando desconhecido: %s", cmd);
      dsFail(st, msg);
    }
  }
}

// ---------- API ----------
static void dsInit(DsState* st, const DsHost* host) {
  memset(st, 0, sizeof(*st));
  st->host = host;
  st->bg = 0x0000;
  st->color = 0xFFFF;
  st->printY = 14;
}
// Carrega e confere os blocos. Retorna false com error/errorLine se ruim.
static bool dsLoad(DsState* st, const char* script) {
  st->error[0] = 0;
  st->errorLine = 0;
  st->running = false;
  st->finished = false;
  size_t len = strlen(script);
  if (len > DS_MAX_SCRIPT) {
    snprintf(st->error, sizeof(st->error), "script grande demais (maximo %d letras)", DS_MAX_SCRIPT);
    st->errorLine = 1;
    return false;
  }
  memcpy(st->script, script, len + 1);
  st->lineCount = 0;
  st->lineOff[st->lineCount++] = 0;
  for (size_t i = 0; i < len; i++) {
    if (st->script[i] == '\r') st->script[i] = ' ';
    if (st->script[i] == '\n' && i + 1 < len) {
      if (st->lineCount >= DS_MAX_LINES) {
        snprintf(st->error, sizeof(st->error), "linhas demais (maximo %d)", DS_MAX_LINES);
        st->errorLine = st->lineCount;
        return false;
      }
      st->lineOff[st->lineCount++] = (uint16_t)(i + 1);
    }
  }
  // Confere linha comprida e equilibrio SE/REPETE/ENQUANTO x FIM.
  int depth = 0;
  char cmd[20];
  for (int i = 0; i < st->lineCount; i++) {
    const char* src = st->script + st->lineOff[i];
    int linelen = 0;
    while (src[linelen] && src[linelen] != '\n') linelen++;
    if (linelen >= DS_LINE_MAX) {
      snprintf(st->error, sizeof(st->error), "linha comprida demais");
      st->errorLine = i + 1;
      return false;
    }
    dsLineCommand(st, i, cmd, sizeof(cmd));
    if (dsIsOpener(cmd)) {
      depth++;
      if (depth > DS_MAX_DEPTH) {
        snprintf(st->error, sizeof(st->error), "bloco dentro de bloco demais (maximo 6)");
        st->errorLine = i + 1;
        return false;
      }
    } else if (strcmp(cmd, "FIM") == 0) {
      depth--;
      if (depth < 0) {
        snprintf(st->error, sizeof(st->error), "FIM sem bloco aberto");
        st->errorLine = i + 1;
        return false;
      }
    }
  }
  if (depth > 0) {
    snprintf(st->error, sizeof(st->error), "falta FIM pra fechar o bloco");
    st->errorLine = st->lineCount;
    return false;
  }
  return true;
}
static void dsStart(DsState* st) {
  st->pc = 0;
  st->depth = 0;
  st->color = 0xFFFF;
  st->bg = 0x0000;
  st->printY = 14;
  st->waitTouch = false;
  st->waitUntil = 0;
  st->touchedFlag = false;
  st->touchX = 0;
  st->touchY = 0;
  st->stepsTotal = 0;
  st->error[0] = 0;
  st->errorLine = 0;
  for (int i = 0; i < DS_MAX_VARS; i++) st->vars[i].used = false;
  dsSetVar(st, "TOQUE_X", 0);
  dsSetVar(st, "TOQUE_Y", 0);
  st->running = true;
  st->finished = false;
  st->host->clear(st->host->ctx, st->bg);
}
static void dsStop(DsState* st) {
  st->running = false;
  st->finished = true;
  st->waitTouch = false;
}
static void dsTouch(DsState* st, int x, int y) {
  st->touchX = x;
  st->touchY = y;
  st->touchedFlag = true;
  DsVar* vx = dsFindVar(st, "TOQUE_X");
  DsVar* vy = dsFindVar(st, "TOQUE_Y");
  if (vx) vx->value = (float)x;
  if (vy) vy->value = (float)y;
  st->waitTouch = false;
}
// Executa um punhado de linhas por chamada: nunca trava a interface.
static void dsStep(DsState* st) {
  if (!st->running || st->waitTouch) return;
  uint32_t now = st->host->nowMs(st->host->ctx);
  if ((int32_t)(now - st->waitUntil) < 0) return;
  int budget = 30;
  while (budget-- > 0 && st->running) {
    if (st->pc >= st->lineCount) {
      st->running = false;
      st->finished = true;
      return;
    }
    if (++st->stepsTotal > DS_MAX_STEPS) {
      dsFail(st, "script rodou demais, parei por seguranca");
      return;
    }
    dsExecLine(st);
    if (st->waitTouch) return;
    if ((int32_t)(st->host->nowMs(st->host->ctx) - st->waitUntil) < 0) return;
  }
}

// ---------- Exemplos prontos ----------
static const char* DS_EXAMPLE_NAMES[] = {
  "Ola, caveira", "Chuva de estrelas", "Toque no alvo",
  "Arco-iris", "Musiquinha",
};
static const char* DS_EXAMPLES[] = {
  "# Ola, caveira: texto, desenho, som e toque\n"
  "FUNDO PRETO\n"
  "COR AMARELO\n"
  "MOSTRA Ola, Dingo!\n"
  "MOSTRA Eu sou o DingoScript.\n"
  "CAVEIRA 120 150 4\n"
  "SOM 880 120\n"
  "ESPERA 300\n"
  "SOM 1320 220\n"
  "COR VERDE\n"
  "TEXTO 52 252 2 Toca na tela\n"
  "ESPERA_TOQUE\n"
  "COR CIANO\n"
  "TEXTO 30 285 1 Voce tocou em {TOQUE_X}, {TOQUE_Y}\n",

  "# Chuva de estrelas: REPETE + SORTEIA\n"
  "FUNDO PRETO\n"
  "COR BRANCO\n"
  "MOSTRA Chuva de estrelas!\n"
  "REPETE 140\n"
  "FAZ X SORTEIA(0, 239)\n"
  "FAZ Y SORTEIA(0, 319)\n"
  "FAZ R SORTEIA(1, 3)\n"
  "COR SORTEIA(0, 9)\n"
  "DISCO X Y R\n"
  "ESPERA 25\n"
  "FIM\n"
  "CAVEIRA 120 170 3\n"
  "COR AMARELO\n"
  "TEXTO 62 262 2 Pronto!\n",

  "# Toque no alvo: um joguinho inteiro\n"
  "FUNDO PRETO\n"
  "FAZ PONTOS 0\n"
  "FAZ RODADA 0\n"
  "ENQUANTO RODADA < 5\n"
  "FAZ RODADA RODADA + 1\n"
  "LIMPA\n"
  "FAZ ALVOX SORTEIA(45, 195)\n"
  "FAZ ALVOY SORTEIA(70, 255)\n"
  "DISCO ALVOX ALVOY 24 VERMELHO\n"
  "DISCO ALVOX ALVOY 14 BRANCO\n"
  "DISCO ALVOX ALVOY 7 VERMELHO\n"
  "COR AMARELO\n"
  "TEXTO 10 10 2 Pontos: {PONTOS}\n"
  "ESPERA_TOQUE\n"
  "FAZ DX TOQUE_X - ALVOX\n"
  "FAZ DY TOQUE_Y - ALVOY\n"
  "SE DX * DX + DY * DY < 900\n"
  "FAZ PONTOS PONTOS + 1\n"
  "SOM 1560 90\n"
  "SENAO\n"
  "SOM 220 170\n"
  "FIM\n"
  "FIM\n"
  "LIMPA\n"
  "CAVEIRA 120 120 4\n"
  "COR AMARELO\n"
  "TEXTO 52 212 2 Fim de jogo!\n"
  "COR BRANCO\n"
  "TEXTO 72 248 2 Pontos: {PONTOS}\n",

  "# Arco-iris: circulos crescendo\n"
  "FUNDO PRETO\n"
  "COR BRANCO\n"
  "MOSTRA Arco-iris da bancada\n"
  "FAZ I 1\n"
  "REPETE 22\n"
  "COR I % 10\n"
  "CIRCULO 120 175 I * 6\n"
  "FAZ I I + 1\n"
  "ESPERA 70\n"
  "FIM\n"
  "CAVEIRA 120 175 3\n",

  "# Musiquinha: notas e LED piscando\n"
  "FUNDO PRETO\n"
  "COR AMARELO\n"
  "MOSTRA Musiquinha do Dingo\n"
  "CAVEIRA 120 150 4\n"
  "LED 1 0 0\n"
  "SOM 523 220\n"
  "ESPERA 250\n"
  "LED 0 1 0\n"
  "SOM 659 220\n"
  "ESPERA 250\n"
  "LED 0 0 1\n"
  "SOM 784 220\n"
  "ESPERA 250\n"
  "LED 1 1 0\n"
  "SOM 1046 340\n"
  "ESPERA 380\n"
  "LED 0 1 1\n"
  "SOM 784 220\n"
  "ESPERA 250\n"
  "LED 1 0 1\n"
  "SOM 880 220\n"
  "ESPERA 250\n"
  "LED 1 0 0\n"
  "SOM 784 220\n"
  "ESPERA 250\n"
  "LED 0 1 0\n"
  "SOM 659 420\n"
  "ESPERA 460\n"
  "LED 0 0 0\n"
  "COR VERDE\n"
  "TEXTO 78 262 2 Acabou!\n",
};
#define DS_EXAMPLE_COUNT 5
