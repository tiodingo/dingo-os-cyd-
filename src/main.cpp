// Dingo OS v2.0 - desktop retro enxuto para ESP32 CYD (Cheap Yellow Display)
// ESP32 classico, 4MB flash, SEM PSRAM, tela 240x320 ST7789, toque XPT2046.
// v2: boot terminal verde listando os apps um a um (cursor piscando),
// login fake com sessao, Breakout, Campo Minado, calculadora, editor
// salvando no SD, Arquivos navegando pastas, Synth piano, player Dingoamp
// (WAV do SD), Wi-Fi + NTP, pagina web na rede local (porta 80) e
// visualizador de memoria. Uma janela por vez.
#include <Arduino.h>
#include <TFT_eSPI.h>
#include <SPI.h>
#include <SD.h>
#include <sd_diskio.h>
#include <ff.h>
#include <diskio.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <time.h>
#include <esp_system.h>
#include <XPT2046_Touchscreen.h>

TFT_eSPI tft;
Preferences prefs;

// ---------- Toque XPT2046 + SD dividindo o VSPI (pinos diferentes) ----------
// Toque: CLK25 MOSI32 MISO39 CS33 IRQ36. SD: SCK18 MISO19 MOSI23 CS5.
// So um dono do barramento por vez: sdBus()/touchBus() trocam os pinos.
#define T_CLK 25
#define T_MOSI 32
#define T_MISO 39
#define T_CS 33
#define T_IRQ 36
#define RAW_MIN 200
#define RAW_MAX 3800
SPIClass touchSPI(VSPI);
SPIClass sdSPI(VSPI);
XPT2046_Touchscreen ts(T_CS, T_IRQ);
bool touchOk = false;
bool sdOk = false;
enum BusOwner { BUS_NONE, BUS_TOUCH, BUS_SD };
BusOwner busOwner = BUS_NONE;

static void touchBus() {
  if (busOwner == BUS_TOUCH) return;
  if (busOwner == BUS_SD) sdSPI.end();
  touchSPI.begin(T_CLK, T_MISO, T_MOSI, T_CS);
  touchOk = ts.begin(touchSPI);
  ts.setRotation(0);  // mesma rotacao do display (retrato 240x320)
  busOwner = BUS_TOUCH;
}
static void sdBus() {
  if (busOwner == BUS_SD) return;
  if (busOwner == BUS_TOUCH) touchSPI.end();
  sdSPI.begin(18, 19, 23, 5);
  busOwner = BUS_SD;
}
static bool readTouch(int &sx, int &sy, int &rawX, int &rawY) {
  if (busOwner != BUS_TOUCH || !touchOk || !ts.touched()) return false;
  TS_Point pt = ts.getPoint();
  rawX = pt.x; rawY = pt.y;
  if (pt.z < 20) return false;
  sx = constrain(map(pt.x, RAW_MIN, RAW_MAX, 0, 239), 0, 239);
  sy = constrain(map(pt.y, RAW_MIN, RAW_MAX, 0, 319), 0, 319);
  return true;
}

// ---------- Som chiptune no DAC GPIO26 (caixinha do CYD) ----------
// Tarefa separada com fila de notas: nao trava a interface.
// Ocioso em zero com rampas suaves: sem tec tec (licao da v1).
#define SOM_PIN 26
#define SOM_AMP_MAX 28
#define SOM_VOLUME_PADRAO 35
volatile int sysVolume = SOM_VOLUME_PADRAO;  // volume geral: bipes, Synth e player
volatile bool sysMuted = false;
struct Nota { uint16_t freq; uint16_t ms; };
static QueueHandle_t somFila = nullptr;
bool playerPlaying = false;  // player usa o DAC direto; bipes pausam
static void somRampaDC(int de, int para, int ms) {
  int passos = ms / 2;
  for (int i = 1; i <= passos; i++) {
    dacWrite(SOM_PIN, de + (para - de) * i / passos);
    delay(2);
  }
}
static void somTask(void*) {
  Nota n;
  dacWrite(SOM_PIN, 0);
  for (;;) {
    if (xQueueReceive(somFila, &n, portMAX_DELAY) == pdTRUE) {
      if (n.freq == 0 || sysMuted || sysVolume <= 0) { delay(n.ms); continue; }
      somRampaDC(0, 128, 40);
      uint32_t totalUs = (uint32_t)n.ms * 1000UL;
      uint32_t passoUs = 1000000UL / ((uint32_t)n.freq * 24);
      uint32_t passos = totalUs / passoUs;
      for (uint32_t i = 0; i < passos; i++) {
        if (sysMuted || sysVolume <= 0) break;
        float env = 1.0f;
        uint32_t ataque = passos / 6 + 1;
        if (i < ataque) env = (float)i / ataque;
        else if (i > passos - ataque) env = (float)(passos - i) / ataque;
        float fase = 2.0f * PI * (i % 24) / 24.0f;
        float amp = SOM_AMP_MAX * (sysVolume / 100.0f);
        dacWrite(SOM_PIN, 128 + (int)(amp * env * sinf(fase)));
        delayMicroseconds(passoUs);
      }
      dacWrite(SOM_PIN, 128);
      if (uxQueueMessagesWaiting(somFila) == 0) somRampaDC(128, 0, 40);
    }
  }
}
static void somInit() {
  somFila = xQueueCreate(24, sizeof(Nota));
  xTaskCreatePinnedToCore(somTask, "som", 2048, nullptr, 1, nullptr, 0);
  Serial.println("[DingoOS] som DAC GPIO26 OK");
}
static void somNota(uint16_t f, uint16_t ms) {
  if (!somFila || playerPlaying || sysMuted || sysVolume <= 0) return;
  Nota n{f, ms};
  xQueueSend(somFila, &n, 0);
}
static void salvarVolume() {
  prefs.begin("dingoos", false);
  prefs.putInt("volume", sysVolume);
  prefs.putBool("muted", sysMuted);
  prefs.end();
}
static void definirVolume(int volume, bool tirarMudo = true) {
  sysVolume = constrain(volume, 0, 100);
  if (tirarMudo && sysVolume > 0) sysMuted = false;
  salvarVolume();
  Serial.printf("[DingoOS] Volume geral %d%%%s\n", sysVolume,
                sysMuted ? " (mudo)" : "");
}
static void alternarMudo() {
  sysMuted = !sysMuted;
  salvarVolume();
  Serial.printf("[DingoOS] Som geral %s (volume %d%%)\n",
                sysMuted ? "MUDO" : "ligado", sysVolume);
}
static void somBoot()   { somNota(660,90); somNota(880,90); somNota(1320,160); }
static void somClique() { somNota(1250,45); }
static void somAbrir()  { somNota(880,70); somNota(1320,110); }
static void somFechar() { somNota(660,70); somNota(440,110); }
static void somAcordar(){ somNota(523,80); somNota(784,80); somNota(1046,150); }
static void somPonto()  { somNota(1560,70); somNota(2090,110); }
static void somErro()   { somNota(220,140); somNota(185,200); }

// ---------- Cores (vermelho/preto do Dingo Blog) ----------
#define C_BG      0x1002
#define C_PANEL   0x2104
#define C_RED     0xD926
#define C_RED_LT  0xF9A6
#define C_WHITE   0xFFFF
#define C_GREY    0xB596
#define C_DARK    0x18C3
#define C_PURPLE  0x781F
#define C_GREEN   0x07E0
#define C_GREEN_D 0x03E0
#define C_ORANGE  0xFD20
#define C_YELLOW  0xFFE0
#define C_BLUE    0x2C7F
#define C_CYAN    0x07FF

// ---------- Apps / telas ----------
enum AppId { APP_NONE = -1, APP_ARQUIVOS, APP_JOGOS, APP_CALC, APP_EDITOR,
             APP_SYNTH, APP_PLAYER, APP_WIFI, APP_SISTEMA, APP_CONFIG, APP_COUNT };
const char* APP_NAMES[APP_COUNT] = {"Arquivos","Jogos","Calc","Editor","Synth",
                                    "Player","Wi-Fi","Sistema","Config"};
const uint16_t APP_COLORS[APP_COUNT] = {C_YELLOW, C_RED_LT, C_GREEN, C_CYAN,
  C_PURPLE, C_ORANGE, C_BLUE, C_GREEN, C_GREY};

enum Screen { SCR_BOOT, SCR_LOGIN, SCR_DESKTOP, SCR_MATRIX, SCR_KEYBOARD };
Screen screen = SCR_BOOT;
AppId openApp = APP_NONE;
bool startOpen = false;
bool volumeOpen = false;
uint32_t lastTouchMs = 0;
uint32_t bootStartMs = 0;
int lastRawX = 0, lastRawY = 0;
String userName = "";

// Matrix
struct Drop { int x, y, speed; };
Drop drops[24];

// ---------- Caveirinha (pixel map) ----------
static const char* SKULL[] = {
  "....XXXXXX....",
  "..XXXXXXXXXX..",
  ".XXXXXXXXXXXX.",
  ".XX..XXXX..XX.",
  ".XX..XXXX..XX.",
  ".XXXXXXXXXXXX.",
  "..XX.XX.XX.X..",
  "..XXXXXXXXXX..",
  "...X.X..X.X...",
  "....XXXXXX....",
};
static void drawSkull(int cx, int cy, int scale, uint16_t bone, uint16_t eye) {
  int w = 14 * scale, h = 10 * scale;
  int x0 = cx - w / 2, y0 = cy - h / 2;
  tft.fillRoundRect(x0 - 3 * scale, y0 - 3 * scale, w + 6 * scale, h + 7 * scale, 4 * scale, C_PURPLE);
  tft.fillTriangle(cx, y0 - 6 * scale, x0 - 2 * scale, y0, x0 + 4 * scale, y0 - scale, C_PURPLE);
  for (int r = 0; r < 10; r++)
    for (int c = 0; c < 14; c++)
      if (SKULL[r][c] == 'X')
        tft.fillRect(x0 + c * scale, y0 + r * scale, scale, scale, bone);
  tft.fillCircle(x0 + 3 * scale + scale / 2, y0 + 3 * scale + scale / 2, scale, eye);
  tft.fillCircle(x0 + 10 * scale + scale / 2, y0 + 3 * scale + scale / 2, scale, eye);
  tft.fillCircle(cx, y0 + h + 3 * scale, 2 * scale, C_ORANGE);
}

// ---------- Utilidades ----------
static void textC(const char* s, int cx, int y, int font, uint16_t col) {
  tft.setTextColor(col);
  tft.setTextDatum(TC_DATUM);
  tft.drawString(s, cx, y, font);
}
static void textL(const char* s, int x, int y, int font, uint16_t col) {
  tft.setTextColor(col);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(s, x, y, font);
}
static String elapsedStr() {
  uint32_t s = (millis() - bootStartMs) / 1000;
  char buf[16];
  snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
           (unsigned long)(s / 3600), (unsigned long)((s / 60) % 60), (unsigned long)(s % 60));
  return String(buf);
}
static bool ntpOk = false;
static String clockStr() {
  if (ntpOk) {
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year > 120) {
      char buf[16];
      snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
      return String(buf);
    }
  }
  return elapsedStr();
}
static String truncStr(const String &s, int n) {
  if ((int)s.length() <= n) return s;
  return s.substring(0, n - 1) + "~";
}

// ---------- Barra de tarefas (com sessao) ----------
#define VOL_BTN_X 150
#define VOL_BTN_Y 290
#define VOL_BTN_W 26
#define VOL_BTN_H 26
static void drawVolumePopup();
static void drawClock() {
  tft.fillRect(178, 290, 60, 26, C_PANEL);
  textC(clockStr().c_str(), 208, 296, 2, C_WHITE);
}
static void drawVolumeButton() {
  tft.fillRoundRect(VOL_BTN_X, VOL_BTN_Y, VOL_BTN_W, VOL_BTN_H, 4,
                    volumeOpen ? C_RED : C_DARK);
  tft.drawRoundRect(VOL_BTN_X, VOL_BTN_Y, VOL_BTN_W, VOL_BTN_H, 4,
                    sysMuted ? C_RED_LT : C_GREY);
  // alto-falante encostado no relogio/contador de tempo
  tft.fillRect(VOL_BTN_X + 4, VOL_BTN_Y + 10, 4, 6, C_WHITE);
  tft.fillTriangle(VOL_BTN_X + 8, VOL_BTN_Y + 13,
                   VOL_BTN_X + 14, VOL_BTN_Y + 7,
                   VOL_BTN_X + 14, VOL_BTN_Y + 19, C_WHITE);
  if (sysMuted || sysVolume <= 0) {
    tft.drawLine(VOL_BTN_X + 17, VOL_BTN_Y + 9,
                 VOL_BTN_X + 23, VOL_BTN_Y + 17, C_RED_LT);
    tft.drawLine(VOL_BTN_X + 23, VOL_BTN_Y + 9,
                 VOL_BTN_X + 17, VOL_BTN_Y + 17, C_RED_LT);
  } else {
    tft.drawArc(VOL_BTN_X + 15, VOL_BTN_Y + 13, 5, 4, 300, 60,
                C_GREEN, volumeOpen ? C_RED : C_DARK);
    if (sysVolume >= 45)
      tft.drawArc(VOL_BTN_X + 15, VOL_BTN_Y + 13, 8, 7, 300, 60,
                  C_GREEN, volumeOpen ? C_RED : C_DARK);
  }
}
static void drawTaskbar() {
  tft.fillRect(0, 286, 240, 34, C_PANEL);
  tft.drawFastHLine(0, 286, 240, C_RED);
  tft.fillRoundRect(4, 290, 72, 26, 4, startOpen ? C_RED_LT : C_RED);
  drawSkull(18, 300, 1, C_WHITE, C_PURPLE);
  textL("Iniciar", 32, 295, 2, C_WHITE);
  // sessao ativa (nome encurtado para caber o botao de volume)
  tft.fillCircle(86, 303, 4, C_GREEN);
  textL(truncStr(userName, 7).c_str(), 94, 295, 2, C_YELLOW);
  drawVolumeButton();
  drawClock();
}

// ---------- Icones ----------
static void drawAppIcon(AppId app, int cx, int cy) {
  uint16_t col = APP_COLORS[app];
  tft.fillRoundRect(cx - 24, cy - 24, 48, 48, 8, C_PANEL);
  tft.drawRoundRect(cx - 24, cy - 24, 48, 48, 8, col);
  switch (app) {
    case APP_ARQUIVOS:
      tft.fillRect(cx - 14, cy - 8, 28, 18, col);
      tft.fillRect(cx - 14, cy - 13, 12, 6, col);
      break;
    case APP_JOGOS:
      tft.fillRoundRect(cx - 17, cy - 9, 34, 18, 8, col);
      tft.fillRect(cx - 12, cy - 2, 10, 4, C_BG);
      tft.fillRect(cx - 9, cy - 5, 4, 10, C_BG);
      tft.fillCircle(cx + 8, cy - 3, 3, C_BG);
      tft.fillCircle(cx + 13, cy + 3, 3, C_BG);
      break;
    case APP_CALC:
      tft.drawRect(cx - 13, cy - 16, 26, 32, col);
      tft.fillRect(cx - 9, cy - 12, 18, 8, C_GREEN_D);
      for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
          tft.fillRect(cx - 9 + c * 7, cy - 1 + r * 6, 5, 4, col);
      break;
    case APP_EDITOR:
      tft.fillRect(cx - 12, cy - 16, 24, 32, C_WHITE);
      for (int i = 0; i < 4; i++)
        tft.drawFastHLine(cx - 8, cy - 9 + i * 7, 16, C_GREY);
      tft.drawLine(cx + 4, cy + 14, cx + 14, cy + 4, col);
      tft.drawLine(cx + 5, cy + 14, cx + 15, cy + 4, col);
      break;
    case APP_SYNTH:
      for (int i = 0; i < 4; i++) {
        tft.fillRect(cx - 16 + i * 8, cy - 14, 7, 28, C_WHITE);
        tft.drawRect(cx - 16 + i * 8, cy - 14, 7, 28, C_GREY);
      }
      for (int i = 0; i < 3; i++)
        tft.fillRect(cx - 11 + i * 8, cy - 14, 5, 16, TFT_BLACK);
      break;
    case APP_PLAYER:
      tft.fillCircle(cx, cy, 16, col);
      tft.fillCircle(cx, cy, 6, C_PANEL);
      tft.fillTriangle(cx - 4, cy - 6, cx - 4, cy + 6, cx + 7, cy, C_WHITE);
      break;
    case APP_WIFI:
      tft.fillCircle(cx, cy + 10, 3, col);
      for (int r = 8; r <= 20; r += 6)
        tft.drawArc(cx, cy + 10, r, r - 2, 300, 60, col, C_PANEL);
      break;
    case APP_SISTEMA:
      tft.drawRect(cx - 16, cy - 8, 32, 16, col);
      for (int i = 0; i < 5; i++)
        tft.fillRect(cx - 14 + i * 6, cy - 6, 4, 12, i < 3 ? C_GREEN : C_DARK);
      tft.fillRect(cx + 16, cy - 3, 3, 6, col);
      break;
    case APP_CONFIG:
      tft.fillCircle(cx, cy, 13, col);
      tft.fillCircle(cx, cy, 6, C_PANEL);
      for (int i = 0; i < 6; i++) {
        float a = i * PI / 3;
        tft.fillCircle(cx + cos(a) * 15, cy + sin(a) * 15, 4, col);
      }
      break;
    default: break;
  }
  textC(APP_NAMES[app], cx, cy + 28, 2, C_WHITE);
}
static void iconPos(int i, int &cx, int &cy) {
  cx = 42 + (i % 3) * 78;
  cy = 54 + (i / 3) * 82;
}
static void drawDesktop() {
  tft.fillScreen(C_BG);
  tft.fillRect(0, 0, 240, 26, C_DARK);
  textL("Dingo OS v2", 8, 5, 2, C_RED_LT);
  String st = String(sdOk ? "SD OK" : "sem SD");
  if (WiFi.status() == WL_CONNECTED) st += "  Wi-Fi";
  tft.setTextColor(C_GREY);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(st, 232, 5, 2);
  for (int i = 0; i < APP_COUNT; i++) {
    int cx, cy; iconPos(i, cx, cy);
    drawAppIcon((AppId)i, cx, cy);
  }
  drawTaskbar();
  if (volumeOpen) drawVolumePopup();
  tft.drawRect(0, 0, 240, 320, C_RED);
}

// ---------- Teclado na tela (login, editor, senha Wi-Fi) ----------
enum KbPurpose { KB_LOGIN, KB_EDITOR, KB_WIFI };
KbPurpose kbPurpose = KB_LOGIN;
String kbText = "";
String kbTitle = "";
bool kbMasked = false;
int kbMax = 12;
const char* KB_ROWS[4] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM.,!"};
#define KB_Y 150
#define KB_KEY_W 22
#define KB_KEY_H 28
static void drawKbInput() {
  tft.fillRoundRect(10, 92, 220, 44, 6, C_DARK);
  tft.drawRoundRect(10, 92, 220, 44, 6, C_RED);
  if (kbPurpose == KB_EDITOR) {
    // ultimas linhas do texto, fonte pequena
    int maxChars = 26, lines = 3;
    String t = kbText;
    int start = 0;
    if ((int)t.length() > maxChars * lines) start = t.length() - maxChars * lines;
    for (int i = 0; i < lines; i++) {
      String ln = t.substring(start + i * maxChars, start + (i + 1) * maxChars);
      textL(ln.c_str(), 16, 96 + i * 13, 2, C_WHITE);
    }
  } else {
    String show = kbMasked ? String("****************").substring(0, kbText.length()) : kbText;
    if (show.length() == 0) show = "_";
    textC(truncStr(show, 20).c_str(), 120, 104, 4, C_YELLOW);
  }
}
static void drawKeyboard() {
  tft.fillScreen(C_BG);
  if (kbPurpose == KB_LOGIN) drawSkull(120, 38, 2, C_WHITE, C_PURPLE);
  textC(kbTitle.c_str(), 120, kbPurpose == KB_LOGIN ? 66 : 18, 4, C_WHITE);
  if (kbPurpose == KB_EDITOR) {
    textC("Editor de texto - salva no SD", 120, 44, 2, C_GREY);
    textC("/NOTAS/NOTA.TXT", 120, 62, 2, C_GREY);
  } else if (kbPurpose == KB_WIFI) {
    textC("senha da rede (toque OK)", 120, 44, 2, C_GREY);
  } else {
    textC("quem vai usar?", 120, 84, 2, C_GREY);
  }
  drawKbInput();
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 10; c++) {
      int x = 2 + c * (KB_KEY_W + 2), y = KB_Y + r * (KB_KEY_H + 3);
      tft.fillRoundRect(x, y, KB_KEY_W, KB_KEY_H, 4, C_PANEL);
      tft.drawRoundRect(x, y, KB_KEY_W, KB_KEY_H, 4, C_GREY);
      char s[2] = {KB_ROWS[r][c], 0};
      textC(s, x + KB_KEY_W / 2, y + 6, 2, C_WHITE);
    }
  }
  int by = KB_Y + 4 * (KB_KEY_H + 3) + 2;
  // ESPACO | APAGAR | OK
  tft.fillRoundRect(2, by, 92, 30, 4, C_PANEL);
  tft.drawRoundRect(2, by, 92, 30, 4, C_GREY);
  textC("ESPACO", 48, by + 7, 2, C_WHITE);
  tft.fillRoundRect(98, by, 66, 30, 4, C_PANEL);
  tft.drawRoundRect(98, by, 66, 30, 4, C_ORANGE);
  textC("APAGAR", 131, by + 7, 2, C_ORANGE);
  tft.fillRoundRect(168, by, 70, 30, 4, C_RED);
  textC(kbPurpose == KB_LOGIN ? "ENTRAR" : "OK", 203, by + 7, 2, C_WHITE);
  if (kbPurpose == KB_EDITOR) {
    tft.fillRoundRect(2, by + 34, 116, 28, 4, C_GREEN_D);
    textC("SALVAR SD", 60, by + 40, 2, C_WHITE);
    tft.fillRoundRect(122, by + 34, 116, 28, 4, C_PANEL);
    tft.drawRoundRect(122, by + 34, 116, 28, 4, C_GREY);
    textC("VOLTAR", 180, by + 40, 2, C_WHITE);
  }
  tft.drawRect(0, 0, 240, 320, C_RED);
}
// retorna: 0 nada, 1 OK, 2 voltar, 3 salvar
static int kbTap(int x, int y) {
  for (int r = 0; r < 4; r++) {
    int ky = KB_Y + r * (KB_KEY_H + 3);
    if (y >= ky && y < ky + KB_KEY_H) {
      int c = (x - 2) / (KB_KEY_W + 2);
      if (c >= 0 && c < 10 && (int)kbText.length() < kbMax) {
        kbText += KB_ROWS[r][c];
        somClique();
        drawKbInput();
      }
      return 0;
    }
  }
  int by = KB_Y + 4 * (KB_KEY_H + 3) + 2;
  if (y >= by && y < by + 30) {
    if (x < 94) {
      if ((int)kbText.length() < kbMax) { kbText += ' '; somClique(); drawKbInput(); }
    } else if (x < 164) {
      if (kbText.length()) kbText.remove(kbText.length() - 1);
      somClique(); drawKbInput();
    } else {
      return 1;
    }
  }
  if (kbPurpose == KB_EDITOR && y >= by + 34 && y < by + 62) {
    return (x < 118) ? 3 : 2;
  }
  return 0;
}
static void openKeyboard(KbPurpose p, const String &title, const String &initial,
                         bool masked, int maxLen) {
  kbPurpose = p; kbTitle = title; kbText = initial; kbMasked = masked; kbMax = maxLen;
  screen = SCR_KEYBOARD;
  drawKeyboard();
}

// ---------- SD: pastas, exemplo, listagens ----------
static bool sdEnsureDirsAndExample();
struct DirEntry { String name; bool isDir; uint32_t size; };
DirEntry dirEntries[24];
int dirCount = 0;
String curPath = "/";
int dirPage = 0;

static void refreshDir() {
  dirCount = 0;
  if (!sdOk) return;
  sdBus();
  File dir = SD.open(curPath);
  if (dir && dir.isDirectory()) {
    File f;
    // pastas primeiro: duas passadas simples guardando tudo e ordenando na mao
    DirEntry tmp[24]; int tn = 0;
    while ((f = dir.openNextFile()) && tn < 24) {
      String nm = String(f.name());
      int slash = nm.lastIndexOf('/');
      if (slash >= 0) nm = nm.substring(slash + 1);
      tmp[tn].name = nm;
      tmp[tn].isDir = f.isDirectory();
      tmp[tn].size = f.isDirectory() ? 0 : f.size();
      tn++;
      f.close();
    }
    for (int i = 0; i < tn; i++) if (tmp[i].isDir) dirEntries[dirCount++] = tmp[i];
    for (int i = 0; i < tn; i++) if (!tmp[i].isDir) dirEntries[dirCount++] = tmp[i];
  }
  if (dir) dir.close();
  touchBus();
  Serial.printf("[DingoOS] Arquivos %s: %d itens\n", curPath.c_str(), dirCount);
}

// WAV de exemplo gerado pelo firmware se nao houver musica no cartao
static bool writeExampleWav(const char* path) {
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  const int rate = 22050;
  // melodia chiptune: notas (freq, ms)
  const uint16_t mel[][2] = {{523,180},{659,180},{784,180},{1046,320},
    {784,180},{880,180},{784,180},{659,320},{587,180},{659,180},
    {523,180},{587,320},{523,480},{0,120},{659,180},{784,180},
    {880,320},{784,180},{659,180},{587,180},{523,560}};
  uint32_t totalSamples = 0;
  for (auto &n : mel) totalSamples += (uint32_t)rate * n[1] / 1000;
  uint32_t dataBytes = totalSamples * 2;
  uint8_t hdr[44] = {0};
  memcpy(hdr, "RIFF", 4);
  uint32_t riffSize = 36 + dataBytes;
  memcpy(hdr + 4, &riffSize, 4);
  memcpy(hdr + 8, "WAVEfmt ", 8);
  uint32_t fmtSize = 16; memcpy(hdr + 16, &fmtSize, 4);
  uint16_t audioFmt = 1, channels = 1, bits = 16;
  memcpy(hdr + 20, &audioFmt, 2); memcpy(hdr + 22, &channels, 2);
  memcpy(hdr + 24, &rate, 4);
  uint32_t byteRate = rate * 2; memcpy(hdr + 28, &byteRate, 4);
  uint16_t blockAlign = 2; memcpy(hdr + 32, &blockAlign, 2);
  memcpy(hdr + 34, &bits, 2);
  memcpy(hdr + 36, "data", 4);
  memcpy(hdr + 40, &dataBytes, 4);
  f.write(hdr, 44);
  int16_t buf[256];
  for (auto &n : mel) {
    uint32_t samples = (uint32_t)rate * n[1] / 1000;
    uint32_t done = 0;
    while (done < samples) {
      int chunk = min<uint32_t>(256, samples - done);
      for (int i = 0; i < chunk; i++) {
        float t = (float)(done + i) / rate;
        float env = 1.0f;
        float frac = (float)(done + i) / samples;
        if (frac < 0.08f) env = frac / 0.08f;
        else if (frac > 0.85f) env = (1.0f - frac) / 0.15f;
        buf[i] = n[0] ? (int16_t)(9000 * env * sinf(2 * PI * n[0] * t)) : 0;
      }
      f.write((uint8_t*)buf, chunk * 2);
      done += chunk;
    }
  }
  f.close();
  return true;
}
static bool sdHasWav() {
  const char* dirs[2] = {"/MUSICAS", "/"};
  for (int d = 0; d < 2; d++) {
    File dir = SD.open(dirs[d]);
    if (!dir) continue;
    File f;
    while ((f = dir.openNextFile())) {
      String nm = String(f.name());
      nm.toLowerCase();
      bool isWav = !f.isDirectory() && nm.endsWith(".wav");
      f.close();
      if (isWav) { dir.close(); return true; }
    }
    dir.close();
  }
  return false;
}
static bool sdEnsureDirsAndExample() {
  if (!sdOk) return false;
  sdBus();
  if (!SD.exists("/MUSICAS")) SD.mkdir("/MUSICAS");
  if (!SD.exists("/NOTAS")) SD.mkdir("/NOTAS");
  bool created = false;
  if (!sdHasWav()) {
    created = writeExampleWav("/MUSICAS/EXEMPLO.WAV");
    Serial.printf("[DingoOS] WAV de exemplo %s\n", created ? "criado no SD" : "FALHOU");
  }
  touchBus();
  return created;
}

// ---------- Janela ----------
#define WIN_X 10
#define WIN_Y 34
#define WIN_W 220
#define WIN_H 242
static const char* windowTitle() {
  return APP_NAMES[openApp];
}
static void drawWindowFrame() {
  tft.fillRoundRect(WIN_X, WIN_Y, WIN_W, WIN_H, 8, C_PANEL);
  tft.drawRoundRect(WIN_X, WIN_Y, WIN_W, WIN_H, 8, C_RED);
  tft.fillRoundRect(WIN_X, WIN_Y, WIN_W, 32, 8, C_RED);
  tft.fillRect(WIN_X, WIN_Y + 20, WIN_W, 12, C_RED);
  textL(windowTitle(), WIN_X + 12, WIN_Y + 7, 4, C_WHITE);
  tft.fillRoundRect(WIN_X + WIN_W - 40, WIN_Y + 4, 34, 24, 4, C_BG);
  textC("X", WIN_X + WIN_W - 23, WIN_Y + 6, 4, C_WHITE);
}
static void clearWindowBody() {
  tft.fillRect(WIN_X + 2, WIN_Y + 34, WIN_W - 4, WIN_H - 36, C_PANEL);
}

// ---------- Player Dingoamp (WAV do SD pelo DAC) ----------
struct Track { String path; String name; };
Track tracks[12];
int trackCount = 0, trackIdx = -1;
File wavFile;
bool wavOpen = false;
uint32_t wavRate = 22050;
int wavChannels = 1, wavBits = 16;
uint32_t wavDataLeft = 0, wavDataTotal = 0;
bool playerPaused = false;  // volume/mudo sao gerais: sysVolume/sysMuted
static void refreshTracks() {
  trackCount = 0;
  if (!sdOk) return;
  sdBus();
  const char* dirs[2] = {"/MUSICAS", "/"};
  for (int d = 0; d < 2 && trackCount < 12; d++) {
    File dir = SD.open(dirs[d]);
    if (!dir) continue;
    File f;
    while ((f = dir.openNextFile()) && trackCount < 12) {
      String nm = String(f.name());
      int slash = nm.lastIndexOf('/');
      if (slash >= 0) nm = nm.substring(slash + 1);
      String low = nm; low.toLowerCase();
      if (!f.isDirectory() && low.endsWith(".wav")) {
        tracks[trackCount].name = nm;
        tracks[trackCount].path = String(dirs[d]) + (d == 0 ? "/" : "") + nm;
        trackCount++;
      }
      f.close();
    }
    dir.close();
  }
  touchBus();
  Serial.printf("[DingoOS] Player: %d WAV no SD\n", trackCount);
}
static bool parseWavHeader(File &f) {
  uint8_t hdr[12];
  if (f.read(hdr, 12) != 12) return false;
  if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) return false;
  bool gotFmt = false;
  while (f.available() >= 8) {
    uint8_t ch[8];
    if (f.read(ch, 8) != 8) return false;
    uint32_t sz; memcpy(&sz, ch + 4, 4);
    if (memcmp(ch, "fmt ", 4) == 0) {
      uint8_t fmt[16];
      if (sz < 16 || f.read(fmt, 16) != 16) return false;
      uint16_t audioFmt; memcpy(&audioFmt, fmt, 2);
      if (audioFmt != 1) return false;  // so PCM
      memcpy(&wavChannels, fmt + 2, 2);
      memcpy(&wavRate, fmt + 4, 4);
      memcpy(&wavBits, fmt + 14, 2);
      if (sz > 16) f.seek(f.position() + (sz - 16) + (sz & 1));
      gotFmt = true;
    } else if (memcmp(ch, "data", 4) == 0) {
      wavDataTotal = wavDataLeft = sz;
      return gotFmt && (wavBits == 8 || wavBits == 16) &&
             (wavChannels == 1 || wavChannels == 2) && wavRate >= 4000 && wavRate <= 48000;
    } else {
      f.seek(f.position() + sz + (sz & 1));
    }
  }
  return false;
}
static void playerStop(bool silent = false) {
  if (wavOpen) {
    sdBus();
    wavFile.close();
    wavOpen = false;
    touchBus();
  }
  if (playerPlaying && !silent) somRampaDC(128, 0, 40);
  playerPlaying = false;
  playerPaused = false;
}
static bool playerPlayTrack(int idx) {
  if (idx < 0 || idx >= trackCount) return false;
  playerStop(true);
  sdBus();
  wavFile = SD.open(tracks[idx].path);
  bool ok = wavFile && parseWavHeader(wavFile);
  wavOpen = ok;
  if (!ok && wavFile) wavFile.close();
  touchBus();
  if (!ok) {
    Serial.printf("[DingoOS] Player: nao abriu %s\n", tracks[idx].path.c_str());
    somErro();
    return false;
  }
  trackIdx = idx;
  playerPlaying = true;
  playerPaused = false;
  somRampaDC(0, 128, 40);
  Serial.printf("[DingoOS] Player tocando %s %luHz %dch %dbit heap=%lu\n",
                tracks[idx].name.c_str(), (unsigned long)wavRate, wavChannels, wavBits,
                (unsigned long)ESP.getFreeHeap());
  return true;
}
static void playerStep() {
  if (!playerPlaying || playerPaused || !wavOpen) return;
  const int FRAMES = 256;
  static uint8_t buf[FRAMES * 4];
  int frameBytes = wavChannels * (wavBits / 8);
  uint32_t want = min<uint32_t>(FRAMES * frameBytes, wavDataLeft);
  if (want == 0) {  // fim da faixa: proxima ou para
    int next = trackIdx + 1;
    if (next < trackCount) playerPlayTrack(next);
    else { playerStop(); Serial.println("[DingoOS] Player: fim da lista"); }
    return;
  }
  sdBus();
  int got = wavFile.read(buf, want);
  touchBus();
  if (got <= 0) { playerStop(); return; }
  wavDataLeft -= got;
  int frames = got / frameBytes;
  uint32_t periodUs = 1000000UL / wavRate;
  uint32_t nextT = micros();
  float gain = sysMuted ? 0.0f : (sysVolume / 100.0f) * 110.0f;
  for (int i = 0; i < frames; i++) {
    int32_t acc = 0;
    for (int c = 0; c < wavChannels; c++) {
      uint8_t* p = buf + i * frameBytes + c * (wavBits / 8);
      if (wavBits == 16) { int16_t v; memcpy(&v, p, 2); acc += v; }
      else acc += ((int)p[0] - 128) * 256;
    }
    float norm = (float)acc / wavChannels / 32768.0f;
    int dac = 128 + (int)(norm * gain);
    dacWrite(SOM_PIN, constrain(dac, 0, 255));
    nextT += periodUs;
    while ((int32_t)(micros() - nextT) < 0) { /* espera o periodo da amostra */ }
  }
}
static String playerTimeStr() {
  if (!wavOpen || wavRate == 0) return "0:00 / 0:00";
  uint32_t bps = wavRate * wavChannels * (wavBits / 8);
  uint32_t total = bps ? wavDataTotal / bps : 0;
  uint32_t done = bps ? (wavDataTotal - wavDataLeft) / bps : 0;
  char buf[24];
  snprintf(buf, sizeof(buf), "%lu:%02lu / %lu:%02lu",
           (unsigned long)(done / 60), (unsigned long)(done % 60),
           (unsigned long)(total / 60), (unsigned long)(total % 60));
  return String(buf);
}

// ---------- Wi-Fi ----------
static void drawWindowContent();
String wifiSsids[6];
int wifiRssi[6];
int wifiCount = 0;
String wifiStatus = "Toque em PROCURAR";
bool wifiConnecting = false;
uint32_t wifiConnStart = 0;
String wifiPendingSsid = "";
String wifiPendingPass = "";
static void scanWifi() {
  wifiStatus = "Procurando redes...";
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);  // menos pico de corrente (USB fraca)
  WiFi.disconnect();
  int n = WiFi.scanNetworks();
  wifiCount = 0;
  for (int i = 0; i < n && wifiCount < 6; i++) {
    wifiSsids[wifiCount] = WiFi.SSID(i);
    wifiRssi[wifiCount] = WiFi.RSSI(i);
    wifiCount++;
  }
  WiFi.scanDelete();
  wifiStatus = wifiCount ? "Toque numa rede" : "Nenhuma rede achada";
  Serial.printf("[DingoOS] Wi-Fi scan: %d redes\n", wifiCount);
}
static void connectWifi(const String &ssid, const String &pass) {
  wifiPendingSsid = ssid;
  wifiPendingPass = pass;
  wifiConnecting = true;
  wifiConnStart = millis();
  wifiStatus = "Conectando em " + truncStr(ssid, 16) + "...";
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);  // menos pico de corrente (USB fraca)
  if (pass.length()) WiFi.begin(ssid.c_str(), pass.c_str());
  else WiFi.begin(ssid.c_str());
  Serial.printf("[DingoOS] Wi-Fi conectando em %s\n", ssid.c_str());
}
// Rede salva na NVS: reconecta sozinho no boot para a pagina web voltar
// sem digitar a senha de novo. A senha nunca vai para a pagina nem serial.
static void wifiAutoConnect() {
  prefs.begin("dingoos", true);
  String ssid = prefs.getString("wifiSsid", "");
  String pass = prefs.getString("wifiPass", "");
  prefs.end();
  if (!ssid.length()) return;
  wifiStatus = "Reconectando em " + truncStr(ssid, 14) + "...";
  Serial.printf("[DingoOS] Wi-Fi rede salva: %s (reconectando)\n", ssid.c_str());
  connectWifi(ssid, pass);
}
static void wifiLoopCheck() {
  if (!wifiConnecting) return;
  if (WiFi.status() == WL_CONNECTED) {
    wifiConnecting = false;
    wifiStatus = "Conectado! IP " + WiFi.localIP().toString();
    configTime(-3 * 3600, 0, "pool.ntp.org", "time.google.com");
    ntpOk = true;
    // guarda a rede para reconectar no proximo boot (pagina web sempre no ar)
    prefs.begin("dingoos", false);
    prefs.putString("wifiSsid", wifiPendingSsid);
    prefs.putString("wifiPass", wifiPendingPass);
    prefs.end();
    wifiPendingPass = "";
    Serial.printf("[DingoOS] Wi-Fi OK IP=%s heap=%lu\n",
                  WiFi.localIP().toString().c_str(), (unsigned long)ESP.getFreeHeap());
    Serial.printf("[DingoOS] Pagina web: http://%s/  (http://dingoos.local/)\n",
                  WiFi.localIP().toString().c_str());
    somPonto();
    if (screen == SCR_DESKTOP && openApp == APP_WIFI && !volumeOpen)
      drawWindowContent();
  } else if (millis() - wifiConnStart > 15000) {
    wifiConnecting = false;
    wifiPendingPass = "";
    wifiStatus = "Falhou. Senha certa?";
    Serial.println("[DingoOS] Wi-Fi falhou (timeout)");
    somErro();
    if (screen == SCR_DESKTOP && openApp == APP_WIFI && !volumeOpen)
      drawWindowContent();
  }
}

// ---------- Pagina web (servida pela placa, porta 80) ----------
// Preto e vermelho, igual ao tema v7 do Dingo Blog: fundo #0d0d0f,
// cards #17171b, borda #26262c, vermelho de destaque. Simples e leve:
// uma pagina so, sem arquivos externos, para caber sem PSRAM.
// Controles: volume geral, mudo e Dingoamp (tocar/pausar/parar).
// Roda no loop principal, entre os pedacos do player: nao trava a tela.
static WebServer web(80);
static bool webStarted = false;

static String htmlEsc(const String &s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}
static String fmtBytes(uint64_t b) {
  char buf[32];
  if (b >= 1048576ULL) snprintf(buf, sizeof(buf), "%.1f MB", b / 1048576.0);
  else if (b >= 1024ULL) snprintf(buf, sizeof(buf), "%.1f KB", b / 1024.0);
  else snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)b);
  return String(buf);
}
// Lista uma pasta do SD como linhas da pagina (limitado, sem recursao)
static void webListDir(String &h, const char* path, int maxItens) {
  if (!sdOk) { h += "<p class='dim'>Sem cartao SD.</p>"; return; }
  sdBus();
  File dir = SD.open(path);
  int n = 0;
  if (dir && dir.isDirectory()) {
    File f;
    while ((f = dir.openNextFile()) && n < maxItens) {
      String nm = String(f.name());
      int slash = nm.lastIndexOf('/');
      if (slash >= 0) nm = nm.substring(slash + 1);
      bool isDir = f.isDirectory();
      uint32_t sz = isDir ? 0 : (uint32_t)f.size();
      f.close();
      h += "<div class='row'><span>";
      h += isDir ? "&#128193; " : "&#128196; ";
      h += htmlEsc(nm);
      if (isDir) h += "/";
      h += "</span><span class='dim'>";
      if (!isDir) h += fmtBytes(sz);
      h += "</span></div>";
      n++;
    }
  }
  if (dir) dir.close();
  touchBus();
  if (!n) h += "<p class='dim'>(vazio)</p>";
}
static void webRedrawAfterControl() {
  if (screen != SCR_DESKTOP) return;
  if (!volumeOpen && (openApp == APP_PLAYER || openApp == APP_WIFI))
    drawWindowContent();
  drawTaskbar();  // icone de volume/mudo e sessao sempre certos
  if (volumeOpen) drawVolumePopup();
}
static void webRedirectHome() {
  web.sendHeader("Location", "/");
  web.send(303, "text/plain", "");
}
static void webHandleRoot() {
  uint32_t heap = ESP.getFreeHeap();
  uint32_t heapTotal = ESP.getHeapSize();
  int heapPct = heapTotal ? (int)((uint64_t)100 * heap / heapTotal) : 0;
  String ip = WiFi.localIP().toString();
  String h;
  h.reserve(7000);
  h += "<!DOCTYPE html><html lang='pt-BR'><head><meta charset='utf-8'>";
  h += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>Dingo OS</title><style>";
  h += "*{box-sizing:border-box}body{margin:0;background:#0d0d0f;color:#eee;"
       "font-family:Arial,Helvetica,sans-serif;padding:18px}";
  h += ".wrap{max-width:640px;margin:0 auto}";
  h += "header{border-bottom:3px solid #d92626;padding-bottom:10px;margin-bottom:14px}";
  h += "h1{margin:0;font-size:30px}h1 span{color:#ff4d4d}";
  h += ".sub{color:#999;margin-top:4px;font-size:14px}";
  h += ".card{background:#17171b;border:1px solid #26262c;border-radius:10px;"
       "padding:14px 16px;margin-bottom:14px}";
  h += "h2{margin:0 0 10px;font-size:17px;border-left:4px solid #d92626;padding-left:8px}";
  h += ".row{display:flex;justify-content:space-between;gap:12px;padding:5px 0;"
       "border-bottom:1px solid #26262c;font-size:15px;word-break:break-all}";
  h += ".row:last-child{border-bottom:none}";
  h += ".dim{color:#999}.red{color:#ff4d4d}.green{color:#7ee787}";
  h += ".bar{height:18px;background:#26262c;border-radius:5px;overflow:hidden;margin:8px 0}";
  h += ".bar i{display:block;height:100%;background:repeating-linear-gradient("
       "90deg,#d92626 0 10px,#8f1717 10px 13px)}";
  h += "a.btn,button{display:inline-block;background:#d92626;color:#fff;border:none;"
       "border-radius:7px;padding:9px 14px;font-size:15px;text-decoration:none;"
       "cursor:pointer;margin:3px 2px}";
  h += "a.btn.dark{background:#26262c}";
  h += "input[type=range]{width:65%;vertical-align:middle;accent-color:#d92626}";
  h += "footer{color:#777;text-align:center;font-size:13px;padding:8px 0 4px}";
  h += "</style></head><body><div class='wrap'>";
  h += "<header><h1>Dingo <span>OS</span></h1>";
  h += "<div class='sub'>desktop retro no ESP32 CYD &middot; pagina servida pela propria placa</div></header>";

  // Sessao / rede
  h += "<div class='card'><h2>Sessao</h2>";
  h += "<div class='row'><span>Usuario</span><b class='red'>";
  h += htmlEsc(userName.length() ? userName : String("(login na tela)"));
  h += "</b></div>";
  h += "<div class='row'><span>Rede Wi-Fi</span><span>";
  h += htmlEsc(WiFi.SSID());
  h += "</span></div>";
  h += "<div class='row'><span>Endereco</span><span>http://";
  h += ip;
  h += "/</span></div>";
  h += "<div class='row'><span>Relogio da placa</span><span>";
  h += clockStr();
  h += "</span></div></div>";

  // Memoria
  h += "<div class='card'><h2>Memoria</h2>";
  h += "<div class='row'><span>Heap livre</span><b>";
  h += String(heap / 1024);
  h += " KB de ";
  h += String(heapTotal / 1024);
  h += " KB (";
  h += String(heapPct);
  h += "%)</b></div>";
  h += "<div class='bar'><i style='width:";
  h += String(heapPct);
  h += "%'></i></div>";
  h += "<div class='row'><span>Maior bloco livre</span><span>";
  h += String(ESP.getMaxAllocHeap() / 1024);
  h += " KB</span></div>";
  h += "<div class='row'><span>App na flash</span><span>";
  h += String(ESP.getSketchSize() / 1024);
  h += " KB</span></div>";
  if (sdOk) {
    sdBus();
    uint64_t total = SD.totalBytes(), used = SD.usedBytes();
    touchBus();
    h += "<div class='row'><span>Cartao SD</span><span>";
    h += fmtBytes(used);
    h += " de ";
    h += fmtBytes(total);
    h += "</span></div>";
  } else {
    h += "<div class='row'><span>Cartao SD</span><span class='red'>nao achado</span></div>";
  }
  h += "</div>";

  // Som / Dingoamp
  if (sdOk && trackCount == 0 && !playerPlaying) refreshTracks();
  h += "<div class='card'><h2>Som e Dingoamp</h2>";
  h += "<form action='/vol' method='get'>";
  h += "<div class='row'><span>Volume geral</span><b>";
  h += String(sysVolume);
  h += "%";
  if (sysMuted) h += " (mudo)";
  h += "</b></div>";
  h += "<input type='range' name='v' min='0' max='100' value='";
  h += String(sysVolume);
  h += "'> <button type='submit'>Aplicar</button> ";
  h += "<a class='btn dark' href='/mute'>";
  h += sysMuted ? "Ligar som" : "Mudo";
  h += "</a></form>";
  h += "<div class='row'><span>Agora</span><span>";
  if (playerPlaying && trackIdx >= 0 && trackIdx < trackCount) {
    h += htmlEsc(tracks[trackIdx].name);
    h += playerPaused ? " <span class='dim'>(pausado)</span>" : " <span class='green'>(tocando)</span>";
  } else h += "<span class='dim'>parado</span>";
  h += "</span></div>";
  h += "<p><a class='btn' href='/pause'>";
  h += (playerPlaying && !playerPaused) ? "&#10074;&#10074; Pausar" : "&#9654; Tocar / continuar";
  h += "</a> <a class='btn dark' href='/stop'>&#9632; Parar</a></p>";
  if (trackCount > 0) {
    h += "<h2 style='margin-top:14px'>Musicas no SD</h2>";
    for (int i = 0; i < trackCount; i++) {
      h += "<div class='row'><span>";
      if (playerPlaying && i == trackIdx) h += "<b class='red'>&#9654; ";
      h += htmlEsc(tracks[i].name);
      if (playerPlaying && i == trackIdx) h += "</b>";
      h += "</span><a class='btn' href='/play?i=";
      h += String(i);
      h += "'>Tocar</a></div>";
    }
  } else {
    h += "<p class='dim'>Nenhuma musica WAV no SD (/MUSICAS).</p>";
  }
  h += "</div>";

  // Arquivos
  h += "<div class='card'><h2>Arquivos no SD</h2>";
  h += "<p class='dim' style='margin:0 0 6px'>Raiz do cartao</p>";
  webListDir(h, "/", 16);
  h += "<p class='dim' style='margin:12px 0 6px'>/MUSICAS</p>";
  webListDir(h, "/MUSICAS", 16);
  h += "<p class='dim' style='margin:12px 0 6px'>/NOTAS</p>";
  webListDir(h, "/NOTAS", 8);
  h += "</div>";

  h += "<footer>Dingo OS v2 &middot; ESP32 CYD sem PSRAM &middot; ";
  h += "<a class='red' href='/'>atualizar</a></footer>";
  h += "</div></body></html>";
  web.send(200, "text/html; charset=utf-8", h);
  Serial.printf("[DingoOS] Web GET / heap=%lu\n", (unsigned long)ESP.getFreeHeap());
}
static void webHandleStatus() {
  String j = "{\"usuario\":\"";
  j += userName;
  j += "\",\"ip\":\"";
  j += WiFi.localIP().toString();
  j += "\",\"heapLivreKB\":";
  j += String(ESP.getFreeHeap() / 1024);
  j += ",\"volume\":";
  j += String(sysVolume);
  j += ",\"mudo\":";
  j += sysMuted ? "true" : "false";
  j += ",\"tocando\":";
  j += (playerPlaying && !playerPaused) ? "true" : "false";
  j += ",\"musicas\":";
  j += String(trackCount);
  j += "}";
  web.send(200, "application/json", j);
}
static void webStart() {
  if (webStarted) return;
  static bool webRoutes = false;  // rotas registradas uma vez so
  if (!webRoutes) {
  webRoutes = true;
  web.on("/", webHandleRoot);
  web.on("/api/status", webHandleStatus);
  web.on("/vol", []() {
    if (web.hasArg("v")) definirVolume(web.arg("v").toInt());
    webRedrawAfterControl();
    webRedirectHome();
  });
  web.on("/mute", []() {
    alternarMudo();
    webRedrawAfterControl();
    webRedirectHome();
  });
  web.on("/play", []() {
    if (sdOk && trackCount == 0 && !playerPlaying) refreshTracks();
    int i = web.hasArg("i") ? web.arg("i").toInt() : 0;
    if (i >= 0 && i < trackCount) playerPlayTrack(i);
    webRedrawAfterControl();
    webRedirectHome();
  });
  web.on("/pause", []() {
    if (playerPlaying) {
      playerPaused = !playerPaused;
      if (playerPaused) somRampaDC(128, 0, 40);
      Serial.printf("[DingoOS] Web player %s\n", playerPaused ? "pause" : "play");
    } else {
      if (sdOk && trackCount == 0) refreshTracks();
      if (trackCount > 0) playerPlayTrack(trackIdx >= 0 ? trackIdx : 0);
    }
    webRedrawAfterControl();
    webRedirectHome();
  });
  web.on("/stop", []() {
    playerStop();
    Serial.println("[DingoOS] Web player stop");
    webRedrawAfterControl();
    webRedirectHome();
  });
  web.onNotFound([]() { web.send(404, "text/plain; charset=utf-8", "Dingo OS: pagina nao encontrada"); });
  }
  web.begin();
  webStarted = true;
  if (MDNS.begin("dingoos")) MDNS.addService("http", "tcp", 80);
  Serial.printf("[DingoOS] Web no ar: http://%s/ (dingoos.local) heap=%lu\n",
                WiFi.localIP().toString().c_str(), (unsigned long)ESP.getFreeHeap());
}
static void webLoopCheck() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!webStarted) webStart();
    web.handleClient();
  } else if (webStarted) {
    web.stop();
    MDNS.end();
    webStarted = false;
    Serial.println("[DingoOS] Web parada (sem Wi-Fi)");
  }
}

// ---------- Calculadora ----------
String calcDisp = "0";
double calcAcc = 0;
char calcOp = 0;
bool calcFresh = true;
static double calcApply(double a, double b, char op) {
  switch (op) {
    case '+': return a + b;
    case '-': return a - b;
    case '*': return a * b;
    case '/': return b == 0 ? 0 : a / b;
  }
  return b;
}
static String calcFmt(double v) {
  char buf[24];
  if (v == (long)v && fabs(v) < 1e9) snprintf(buf, sizeof(buf), "%ld", (long)v);
  else snprintf(buf, sizeof(buf), "%.4g", v);
  return String(buf);
}

// ---------- Sistema / memoria ----------
uint16_t heapHist[40] = {0};
int heapHistIdx = 0;

// ---------- Jogos: estado ----------
enum GameMode { GM_MENU, GM_BREAKOUT, GM_MINES, GM_ALVO };
GameMode gameMode = GM_MENU;
// Alvo (classico da v1)
int gameScore = 0, gameTX = 120, gameTY = 170;
// Breakout
bool brBricks[4][6];
float brBallX, brBallY, brVX, brVY;
int brPaddleX = 120, brScore = 0, brLives = 3;
bool brRunning = false, brOver = false;
uint32_t brLastMs = 0;
#define BR_TOP (WIN_Y + 86)
#define BR_BRICK_W 33
#define BR_BRICK_H 13
// Campo Minado 8x8
#define MN_N 8
#define MN_MINES 10
bool mnMine[MN_N][MN_N], mnOpen[MN_N][MN_N], mnFlag[MN_N][MN_N];
bool mnStarted = false, mnOver = false, mnWin = false;
int mnFlags = 0;
uint32_t mnStartMs = 0;
#define MN_CELL 24
#define MN_X (120 - MN_N * MN_CELL / 2)
#define MN_Y (WIN_Y + 78)

// ---------- Desenho das janelas ----------
static void drawArquivos() {
  int x = WIN_X + 12, y = WIN_Y + 42;
  if (!sdOk) {
    textL("Sem cartao SD", x, y, 4, C_YELLOW);
    textL("Coloque um microSD e", x, y + 36, 2, C_GREY);
    textL("reinicie a placa.", x, y + 54, 2, C_GREY);
    return;
  }
  textL(truncStr(curPath, 26).c_str(), x, y, 2, C_YELLOW);
  int perPage = 7;
  int pages = max(1, (dirCount + perPage - 1) / perPage);
  if (dirPage >= pages) dirPage = pages - 1;
  int start = dirPage * perPage;
  for (int i = 0; i < perPage; i++) {
    int idx = start + i;
    int iy = y + 22 + i * 24;
    if (idx >= dirCount) break;
    DirEntry &e = dirEntries[idx];
    tft.fillRoundRect(x, iy, WIN_W - 24, 21, 4, C_DARK);
    textL(e.isDir ? "[pasta]" : "[arq]", x + 6, iy + 3, 2, e.isDir ? C_YELLOW : C_GREY);
    textL(truncStr(e.name, 18).c_str(), x + 58, iy + 3, 2, C_WHITE);
    if (!e.isDir) {
      char buf[16];
      if (e.size >= 1048576) snprintf(buf, sizeof(buf), "%luMB", (unsigned long)(e.size / 1048576));
      else if (e.size >= 1024) snprintf(buf, sizeof(buf), "%luKB", (unsigned long)(e.size / 1024));
      else snprintf(buf, sizeof(buf), "%luB", (unsigned long)e.size);
      tft.setTextColor(C_GREY); tft.setTextDatum(TR_DATUM);
      tft.drawString(buf, WIN_X + WIN_W - 16, iy + 3, 2);
    }
  }
  int by = WIN_Y + WIN_H - 34;
  tft.fillRoundRect(x, by, 62, 26, 4, curPath == "/" ? C_DARK : C_RED);
  textC("VOLTAR", x + 31, by + 5, 2, C_WHITE);
  char buf[20];
  snprintf(buf, sizeof(buf), "pag %d/%d", dirPage + 1, pages);
  textC(buf, 120, by + 5, 2, C_GREY);
  tft.fillRoundRect(WIN_X + WIN_W - 74, by, 62, 26, 4, pages > 1 ? C_RED : C_DARK);
  textC("PROXIMA", WIN_X + WIN_W - 43, by + 5, 2, C_WHITE);
}
static void drawCalc() {
  int x = WIN_X + 14, y = WIN_Y + 44;
  tft.fillRoundRect(x, y, WIN_W - 28, 40, 6, C_GREEN_D);
  tft.setTextColor(C_WHITE); tft.setTextDatum(TR_DATUM);
  tft.drawString(truncStr(calcDisp, 14), WIN_X + WIN_W - 24, y + 8, 4);
  const char* keys[4][4] = {{"7","8","9","/"},{"4","5","6","*"},
                            {"1","2","3","-"},{"C","0","=","+"}};
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      int kx = x + c * 49, ky = y + 50 + r * 38;
      bool op = (c == 3 || (r == 3 && c != 1));
      tft.fillRoundRect(kx, ky, 44, 33, 5, op ? C_RED : C_DARK);
      textC(keys[r][c], kx + 22, ky + 6, 4, C_WHITE);
    }
}
static const uint16_t SYNTH_FREQ[8] = {523,587,659,698,784,880,988,1046};
static const char* SYNTH_NAMES[8] = {"DO","RE","MI","FA","SOL","LA","SI","DO"};
static void drawSynth(int highlight = -1) {
  int x = WIN_X + 10, y = WIN_Y + 96, kw = 25, kh = 108;
  textC("Synth - piano de 1 oitava", 120, WIN_Y + 46, 2, C_GREY);
  textC(highlight >= 0 ? SYNTH_NAMES[highlight] : "toque nas teclas", 120, WIN_Y + 66, 4,
        highlight >= 0 ? C_YELLOW : C_WHITE);
  for (int i = 0; i < 8; i++) {
    tft.fillRect(x + i * kw, y, kw - 1, kh, i == highlight ? C_YELLOW : C_WHITE);
    tft.drawRect(x + i * kw, y, kw - 1, kh, C_GREY);
    textC(SYNTH_NAMES[i], x + i * kw + kw / 2, y + kh - 18, 2, TFT_BLACK);
  }
  const int blackAfter[7] = {1,1,0,1,1,1,0};
  for (int i = 0; i < 7; i++)
    if (blackAfter[i])
      tft.fillRect(x + (i + 1) * kw - 7, y, 14, 62, TFT_BLACK);
}
static void drawPlayerEq() {
  int bx = WIN_X + 24, by = WIN_Y + 104;
  tft.fillRect(bx - 4, by - 34, 176, 36, TFT_BLACK);
  for (int i = 0; i < 12; i++) {
    int h = (playerPlaying && !playerPaused) ? random(6, 32) : 4;
    tft.fillRect(bx + i * 15, by - h, 11, h, i % 3 ? C_GREEN : C_YELLOW);
  }
}
static void drawPlayer() {
  int x = WIN_X + 12, y = WIN_Y + 42;
  tft.fillRoundRect(x, y, WIN_W - 24, 66, 6, TFT_BLACK);
  tft.drawRoundRect(x, y, WIN_W - 24, 66, 6, C_GREEN_D);
  textL("DINGOAMP", x + 8, y + 4, 2, C_GREEN);
  String now = (trackIdx >= 0 && trackIdx < trackCount) ? tracks[trackIdx].name : "nenhuma faixa";
  textL(truncStr(now, 24).c_str(), x + 8, y + 20, 2, C_WHITE);
  drawPlayerEq();
  // lista
  if (trackCount == 0) {
    textL(sdOk ? "Sem WAV no SD (/MUSICAS)" : "Sem cartao SD", x, y + 76, 2, C_YELLOW);
  } else {
    for (int i = 0; i < trackCount && i < 4; i++) {
      int iy = y + 74 + i * 20;
      if (i == trackIdx) tft.fillRoundRect(x, iy - 2, WIN_W - 24, 19, 3, C_DARK);
      textL(truncStr(tracks[i].name, 26).c_str(), x + 6, iy, 2,
            i == trackIdx ? C_YELLOW : C_WHITE);
    }
  }
  // controles
  int cy = WIN_Y + WIN_H - 62;
  const char* btns[5] = {"|<<", playerPlaying && !playerPaused ? "||" : ">", "[]", ">>|",
                         sysMuted ? "MUDO" : "SOM"};
  for (int i = 0; i < 5; i++) {
    int bx = x + i * 40;
    tft.fillRoundRect(bx, cy, 36, 28, 4, i == 1 ? C_RED : C_DARK);
    textC(btns[i], bx + 18, cy + 6, 2, C_WHITE);
  }
  // volume
  int vy = cy + 36;
  textL("VOL", x, vy, 2, C_GREY);
  tft.drawRect(x + 36, vy + 2, 130, 12, C_GREY);
  tft.fillRect(x + 37, vy + 3, (128 * sysVolume) / 100, 10, C_GREEN);
  char buf[24];
  snprintf(buf, sizeof(buf), "%d%%  %s", sysVolume, playerTimeStr().c_str());
  textL(buf, x + 36, vy + 18, 2, C_GREY);
}
static void drawWifi() {
  int x = WIN_X + 12, y = WIN_Y + 42;
  textL(truncStr(wifiStatus, 30).c_str(), x, y, 2, C_YELLOW);
  if (WiFi.status() == WL_CONNECTED) {
    // conectado: mostra o endereco da pagina para abrir no note
    int cy = y + 28;
    tft.fillRoundRect(x, cy, WIN_W - 24, 118, 6, C_DARK);
    tft.drawRoundRect(x, cy, WIN_W - 24, 118, 6, C_RED);
    textL("Pagina do Dingo OS", x + 10, cy + 8, 2, C_RED_LT);
    textL("No note, abra no navegador:", x + 10, cy + 30, 2, C_GREY);
    String addr = "http://" + WiFi.localIP().toString() + "/";
    textL(addr.c_str(), x + 10, cy + 50, 4, C_WHITE);
    textL("ou http://dingoos.local/", x + 10, cy + 82, 2, C_GREEN);
    String rede = "Rede: " + truncStr(WiFi.SSID(), 22);
    textL(rede.c_str(), x + 10, cy + 100, 2, C_GREY);
  } else {
  for (int i = 0; i < wifiCount; i++) {
    int iy = y + 24 + i * 26;
    tft.fillRoundRect(x, iy, WIN_W - 24, 23, 4, C_DARK);
    textL(truncStr(wifiSsids[i], 20).c_str(), x + 8, iy + 4, 2, C_WHITE);
    int bars = constrain(map(wifiRssi[i], -90, -40, 1, 4), 1, 4);
    for (int b = 0; b < 4; b++)
      tft.fillRect(WIN_X + WIN_W - 52 + b * 9, iy + 16 - b * 3, 6, 4 + b * 3,
                   b < bars ? C_GREEN : C_GREY);
  }
  }
  int by = WIN_Y + WIN_H - 34;
  tft.fillRoundRect(x, by, 110, 26, 4, C_RED);
  textC("PROCURAR", x + 55, by + 5, 2, C_WHITE);
  if (WiFi.status() == WL_CONNECTED) {
    tft.fillRoundRect(x + 118, by, 78, 26, 4, C_DARK);
    textC("DESCONECTAR", x + 157, by + 5, 2, C_WHITE);
  }
}
static void drawSistema() {
  int x = WIN_X + 14, y = WIN_Y + 44;
  char buf[48];
  uint32_t heap = ESP.getFreeHeap();
  uint32_t heapTotal = ESP.getHeapSize();
  snprintf(buf, sizeof(buf), "Heap livre: %lu KB", (unsigned long)(heap / 1024));
  textL(buf, x, y, 2, C_WHITE);
  // barrinha grafica de pixel segmentada
  int bw = WIN_W - 28;
  tft.drawRect(x, y + 20, bw, 18, C_GREY);
  int segs = 24, lit = heapTotal ? (int)((uint64_t)segs * heap / heapTotal) : 0;
  for (int i = 0; i < segs; i++) {
    int sx = x + 2 + i * (bw - 4) / segs;
    tft.fillRect(sx, y + 22, (bw - 4) / segs - 2, 14,
                 i < lit ? (i > segs * 2 / 3 ? C_GREEN : C_YELLOW) : C_DARK);
  }
  snprintf(buf, sizeof(buf), "Maior bloco: %lu KB",
           (unsigned long)(ESP.getMaxAllocHeap() / 1024));
  textL(buf, x, y + 46, 2, C_WHITE);
  snprintf(buf, sizeof(buf), "Minimo ja visto: %lu KB",
           (unsigned long)(ESP.getMinFreeHeap() / 1024));
  textL(buf, x, y + 66, 2, C_WHITE);
  snprintf(buf, sizeof(buf), "App na flash: %lu KB",
           (unsigned long)(ESP.getSketchSize() / 1024));
  textL(buf, x, y + 86, 2, C_WHITE);
  if (sdOk) {
    sdBus();
    uint64_t total = SD.totalBytes(), used = SD.usedBytes();
    touchBus();
    snprintf(buf, sizeof(buf), "SD: %llu/%llu MB", used / 1048576, total / 1048576);
  } else snprintf(buf, sizeof(buf), "SD: nao achado");
  textL(buf, x, y + 106, 2, C_WHITE);
  // historico
  int gy = y + 150;
  tft.drawRect(x, gy - 34, bw, 36, C_GREY);
  for (int i = 0; i < 40; i++) {
    uint16_t v = heapHist[(heapHistIdx + i) % 40];
    if (!v) continue;
    int h = constrain(map(v, 0, 340, 0, 32), 0, 32);
    tft.fillRect(x + 2 + i * (bw - 4) / 40, gy - h, 3, h, C_GREEN);
  }
  textL("historico do heap (KB)", x, gy + 4, 2, C_GREY);
}
static void drawConfig() {
  int x = WIN_X + 14, y = WIN_Y + 48;
  char buf[48];
  snprintf(buf, sizeof(buf), "Usuario: %s", userName.c_str());
  textL(buf, x, y, 2, C_YELLOW);
  snprintf(buf, sizeof(buf), "Chip: ESP32 rev %d", ESP.getChipRevision());
  textL(buf, x, y + 24, 2, C_WHITE);
  snprintf(buf, sizeof(buf), "Flash: %lu MB  CPU: %lu MHz",
           (unsigned long)(ESP.getFlashChipSize() / 1048576),
           (unsigned long)ESP.getCpuFreqMHz());
  textL(buf, x, y + 48, 2, C_WHITE);
  snprintf(buf, sizeof(buf), "RAM livre: %lu KB", (unsigned long)(ESP.getFreeHeap() / 1024));
  textL(buf, x, y + 72, 2, C_WHITE);
  textL(sdOk ? "SD: OK" : "SD: nao achado", x, y + 96, 2, C_WHITE);
  textL(WiFi.status() == WL_CONNECTED
          ? ("Wi-Fi: " + WiFi.localIP().toString()).c_str() : "Wi-Fi: desconectado",
        x, y + 120, 2, C_WHITE);
  tft.fillRoundRect(x, y + 148, 150, 30, 5, C_RED);
  textC("TROCAR USUARIO", x + 75, y + 155, 2, C_WHITE);
  textL("Dingo OS v2.0 - CYD", x, y + 188, 2, C_RED_LT);
}

// ---------- Jogos: desenho e logica ----------
static void drawGamesMenu() {
  int x = WIN_X + 20, y = WIN_Y + 52;
  const char* items[3] = {"BREAKOUT", "CAMPO MINADO", "ALVO (classico)"};
  for (int i = 0; i < 3; i++) {
    tft.fillRoundRect(x, y + i * 52, WIN_W - 40, 42, 8, C_DARK);
    tft.drawRoundRect(x, y + i * 52, WIN_W - 40, 42, 8, APP_COLORS[APP_JOGOS]);
    textC(items[i], 120, y + i * 52 + 12, 4, C_WHITE);
  }
}
static void breakoutReset(bool full) {
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 6; c++) brBricks[r][c] = true;
  brBallX = 120; brBallY = BR_TOP + 96;
  brVX = 1.6f; brVY = -2.2f;
  brPaddleX = 120;
  if (full) { brScore = 0; brLives = 3; }
  brRunning = true; brOver = false;
}
static void drawBreakout() {
  clearWindowBody();
  char buf[40];
  snprintf(buf, sizeof(buf), "Pontos %d   Vidas %d", brScore, brLives);
  textC(buf, 120, WIN_Y + 40, 2, C_YELLOW);
  textC("arraste o dedo p/ raquete", 120, WIN_Y + 58, 2, C_GREY);
  const uint16_t cols[4] = {C_RED, C_ORANGE, C_YELLOW, C_GREEN};
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 6; c++)
      if (brBricks[r][c])
        tft.fillRoundRect(WIN_X + 8 + c * BR_BRICK_W, BR_TOP + r * (BR_BRICK_H + 3),
                          BR_BRICK_W - 3, BR_BRICK_H, 3, cols[r]);
  tft.fillCircle((int)brBallX, (int)brBallY, 5, C_WHITE);
  tft.fillRoundRect(brPaddleX - 26, WIN_Y + WIN_H - 26, 52, 9, 4, C_CYAN);
  if (brOver) {
    tft.fillRoundRect(40, 150, 160, 64, 8, C_BG);
    tft.drawRoundRect(40, 150, 160, 64, 8, C_RED);
    textC(brLives > 0 ? "VOCE VENCEU!" : "FIM DE JOGO", 120, 160, 4, C_WHITE);
    textC("toque p/ jogar de novo", 120, 188, 2, C_GREY);
  }
}
static void breakoutStep() {
  if (!brRunning || brOver) return;
  float oldX = brBallX, oldY = brBallY;
  brBallX += brVX; brBallY += brVY;
  int left = WIN_X + 6, right = WIN_X + WIN_W - 6;
  int top = BR_TOP - 6, bottom = WIN_Y + WIN_H - 14;
  if (brBallX < left + 5) { brBallX = left + 5; brVX = fabs(brVX); }
  if (brBallX > right - 5) { brBallX = right - 5; brVX = -fabs(brVX); }
  if (brBallY < top + 5) { brBallY = top + 5; brVY = fabs(brVY); }
  // raquete
  int py = WIN_Y + WIN_H - 26;
  if (brVY > 0 && brBallY + 5 >= py && brBallY < py + 10 &&
      fabs(brBallX - brPaddleX) <= 30) {
    brVY = -fabs(brVY);
    brVX += (brBallX - brPaddleX) / 18.0f;
    brVX = constrain(brVX, -3.2f, 3.2f);
    somNota(900, 35);
  }
  // tijolos
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 6; c++) {
      if (!brBricks[r][c]) continue;
      int bx = WIN_X + 8 + c * BR_BRICK_W, by = BR_TOP + r * (BR_BRICK_H + 3);
      if (brBallX + 5 > bx && brBallX - 5 < bx + BR_BRICK_W - 3 &&
          brBallY + 5 > by && brBallY - 5 < by + BR_BRICK_H) {
        brBricks[r][c] = false;
        brScore += 10;
        brVY = -brVY;
        somNota(1400, 40);
        goto bricksDone;
      }
    }
  bricksDone:
  if (brBallY > bottom) {
    brLives--;
    somErro();
    if (brLives <= 0) { brOver = true; brRunning = false; }
    else { brBallX = 120; brBallY = BR_TOP + 96; brVX = 1.6f; brVY = -2.2f; }
  }
  bool anyLeft = false;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 6; c++) anyLeft |= brBricks[r][c];
  if (!anyLeft) { brOver = true; brRunning = false; somPonto(); }
  // redesenha so bola/raquete/placar (barato)
  tft.fillCircle((int)oldX, (int)oldY, 6, C_PANEL);
  tft.fillRect(WIN_X + 4, WIN_Y + WIN_H - 30, WIN_W - 8, 14, C_PANEL);
  tft.fillRoundRect(brPaddleX - 26, py, 52, 9, 4, C_CYAN);
  tft.fillCircle((int)brBallX, (int)brBallY, 5, C_WHITE);
  if (brOver) drawBreakout();
}
static int mnNeighbors(int r, int c) {
  int n = 0;
  for (int dr = -1; dr <= 1; dr++)
    for (int dc = -1; dc <= 1; dc++) {
      int rr = r + dr, cc = c + dc;
      if (rr >= 0 && rr < MN_N && cc >= 0 && cc < MN_N && mnMine[rr][cc]) n++;
    }
  return n;
}
static void minesReset() {
  memset(mnMine, 0, sizeof(mnMine));
  memset(mnOpen, 0, sizeof(mnOpen));
  memset(mnFlag, 0, sizeof(mnFlag));
  mnStarted = false; mnOver = false; mnWin = false; mnFlags = 0;
}
static void minesPlant(int safeR, int safeC) {
  int planted = 0;
  while (planted < MN_MINES) {
    int r = random(MN_N), c = random(MN_N);
    if (mnMine[r][c] || (abs(r - safeR) <= 1 && abs(c - safeC) <= 1)) continue;
    mnMine[r][c] = true;
    planted++;
  }
  mnStarted = true;
  mnStartMs = millis();
}
static void minesReveal(int r, int c) {
  if (r < 0 || r >= MN_N || c < 0 || c >= MN_N || mnOpen[r][c] || mnFlag[r][c]) return;
  mnOpen[r][c] = true;
  if (mnNeighbors(r, c) == 0 && !mnMine[r][c])
    for (int dr = -1; dr <= 1; dr++)
      for (int dc = -1; dc <= 1; dc++) minesReveal(r + dr, c + dc);
}
static void drawMines() {
  clearWindowBody();
  char buf[48];
  uint32_t secs = mnStarted && !mnOver ? (millis() - mnStartMs) / 1000 : 0;
  snprintf(buf, sizeof(buf), "Minas %d  Bandeiras %d  %lus",
           MN_MINES, mnFlags, (unsigned long)secs);
  textC(buf, 120, WIN_Y + 40, 2, C_YELLOW);
  textC("toque abre, segure = bandeira", 120, WIN_Y + 58, 2, C_GREY);
  const uint16_t numCols[9] = {C_WHITE, C_CYAN, C_GREEN, C_RED_LT, C_PURPLE,
                               C_ORANGE, C_YELLOW, C_WHITE, C_GREY};
  for (int r = 0; r < MN_N; r++)
    for (int c = 0; c < MN_N; c++) {
      int x = MN_X + c * MN_CELL, y = MN_Y + r * MN_CELL;
      if (mnOpen[r][c]) {
        tft.fillRect(x + 1, y + 1, MN_CELL - 2, MN_CELL - 2, C_DARK);
        if (mnMine[r][c]) {
          tft.fillCircle(x + MN_CELL / 2, y + MN_CELL / 2, 7, C_RED);
          textC("*", x + MN_CELL / 2, y + 4, 4, C_WHITE);
        } else {
          int n = mnNeighbors(r, c);
          if (n) {
            char s[2] = {(char)('0' + n), 0};
            textC(s, x + MN_CELL / 2, y + 4, 4, numCols[n]);
          }
        }
      } else {
        tft.fillRoundRect(x + 1, y + 1, MN_CELL - 2, MN_CELL - 2, 3, C_PANEL);
        tft.drawRoundRect(x + 1, y + 1, MN_CELL - 2, MN_CELL - 2, 3, C_GREY);
        if (mnFlag[r][c]) {
          tft.fillTriangle(x + 7, y + 5, x + 7, y + 15, x + 17, y + 10, C_RED);
          tft.drawFastVLine(x + 7, y + 5, 14, C_WHITE);
        }
      }
    }
  if (mnOver) {
    int by = MN_Y + MN_N * MN_CELL + 6;
    textC(mnWin ? "VOCE VENCEU! toque p/ de novo" : "BOOM! toque p/ de novo",
          120, by, 2, mnWin ? C_GREEN : C_RED_LT);
  }
}
static void drawAlvo() {
  clearWindowBody();
  char buf[32];
  snprintf(buf, sizeof(buf), "Pontos: %d", gameScore);
  textL(buf, WIN_X + 14, WIN_Y + 48, 4, C_YELLOW);
  textL("Toque no alvo!", WIN_X + 14, WIN_Y + 82, 2, C_GREY);
  tft.fillCircle(gameTX, gameTY, 20, C_RED);
  tft.fillCircle(gameTX, gameTY, 12, C_WHITE);
  tft.fillCircle(gameTX, gameTY, 6, C_RED);
}
static void drawJogos() {
  if (gameMode == GM_MENU) drawGamesMenu();
  else if (gameMode == GM_BREAKOUT) drawBreakout();
  else if (gameMode == GM_MINES) drawMines();
  else drawAlvo();
}
static void drawWindowContent() {
  if (openApp != APP_JOGOS) clearWindowBody();
  switch (openApp) {
    case APP_ARQUIVOS: drawArquivos(); break;
    case APP_JOGOS: drawJogos(); break;
    case APP_CALC: drawCalc(); break;
    case APP_SYNTH: drawSynth(); break;
    case APP_PLAYER: drawPlayer(); break;
    case APP_WIFI: drawWifi(); break;
    case APP_SISTEMA: drawSistema(); break;
    case APP_CONFIG: drawConfig(); break;
    default: break;
  }
}

// ---------- Volume geral: popup junto do relogio ----------
#define VOL_POP_X 112
#define VOL_POP_Y 162
#define VOL_POP_W 122
#define VOL_POP_H 116
static void drawVolumePopup() {
  tft.fillRoundRect(VOL_POP_X, VOL_POP_Y, VOL_POP_W, VOL_POP_H, 8, C_PANEL);
  tft.drawRoundRect(VOL_POP_X, VOL_POP_Y, VOL_POP_W, VOL_POP_H, 8, C_RED);
  textL("Volume", VOL_POP_X + 10, VOL_POP_Y + 8, 4, C_WHITE);
  tft.fillRoundRect(VOL_POP_X + VOL_POP_W - 28, VOL_POP_Y + 6, 22, 22, 4, C_DARK);
  textC("X", VOL_POP_X + VOL_POP_W - 17, VOL_POP_Y + 8, 2, C_WHITE);

  char buf[20];
  if (sysMuted) snprintf(buf, sizeof(buf), "MUDO");
  else snprintf(buf, sizeof(buf), "%d%%", sysVolume);
  textC(buf, VOL_POP_X + VOL_POP_W / 2, VOL_POP_Y + 34, 4,
        sysMuted ? C_RED_LT : C_YELLOW);

  int sx = VOL_POP_X + 14, sy = VOL_POP_Y + 64, sw = VOL_POP_W - 28;
  tft.drawRect(sx, sy, sw, 12, C_GREY);
  tft.fillRect(sx + 1, sy + 1, ((sw - 2) * sysVolume) / 100, 10,
               sysMuted ? C_GREY : C_GREEN);

  int by = VOL_POP_Y + 84;
  tft.fillRoundRect(VOL_POP_X + 10, by, 28, 24, 4, C_DARK);
  textC("-", VOL_POP_X + 24, by + 3, 4, C_WHITE);
  tft.fillRoundRect(VOL_POP_X + 42, by, 28, 24, 4, C_DARK);
  textC("+", VOL_POP_X + 56, by + 3, 4, C_WHITE);
  tft.fillRoundRect(VOL_POP_X + 74, by, 38, 24, 4, sysMuted ? C_RED : C_DARK);
  textC("MUDO", VOL_POP_X + 93, by + 5, 2, C_WHITE);
}
static void closeVolumePopup() {
  volumeOpen = false;
  drawDesktop();
  if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
}
static bool volumeTap(int x, int y) {
  bool noBotao = x >= VOL_BTN_X - 2 && x < VOL_BTN_X + VOL_BTN_W + 2 &&
                 y >= 286;
  if (!volumeOpen) {
    if (!noBotao) return false;
    startOpen = false;
    volumeOpen = true;
    drawDesktop();
    if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
    drawVolumePopup();
    drawTaskbar();
    somClique();
    Serial.printf("[DingoOS] Volume aberto: %d%%%s\n", sysVolume,
                  sysMuted ? " (mudo)" : "");
    return true;
  }

  if (noBotao) { closeVolumePopup(); somClique(); return true; }
  bool dentro = x >= VOL_POP_X && x < VOL_POP_X + VOL_POP_W &&
                y >= VOL_POP_Y && y < VOL_POP_Y + VOL_POP_H;
  if (!dentro) { closeVolumePopup(); return true; }

  // fechar no X
  if (x >= VOL_POP_X + VOL_POP_W - 30 && y < VOL_POP_Y + 32) {
    closeVolumePopup();
    somClique();
    return true;
  }
  // slider
  int sx = VOL_POP_X + 14, sy = VOL_POP_Y + 64, sw = VOL_POP_W - 28;
  if (x >= sx - 4 && x <= sx + sw + 4 && y >= sy - 8 && y <= sy + 20) {
    definirVolume(map(x, sx, sx + sw, 0, 100));
    drawVolumePopup();
    drawTaskbar();
    somClique();
    return true;
  }
  // -, + e mudo
  int by = VOL_POP_Y + 84;
  if (y >= by && y < by + 24) {
    if (x >= VOL_POP_X + 10 && x < VOL_POP_X + 38) {
      definirVolume(sysVolume - 10);
      drawVolumePopup(); drawTaskbar(); somClique();
      return true;
    }
    if (x >= VOL_POP_X + 42 && x < VOL_POP_X + 70) {
      definirVolume(sysVolume + 10);
      drawVolumePopup(); drawTaskbar(); somClique();
      return true;
    }
    if (x >= VOL_POP_X + 74 && x < VOL_POP_X + 112) {
      alternarMudo();
      drawVolumePopup(); drawTaskbar();
      if (!sysMuted) somClique();
      return true;
    }
  }
  return true;  // toque dentro do popup nao atravessa para o desktop/janela
}

// ---------- Abrir/fechar, menu Iniciar ----------
static void openEditor() {
  String initial = "";
  if (sdOk) {
    sdBus();
    File f = SD.open("/NOTAS/NOTA.TXT");
    if (f) {
      while (f.available() && initial.length() < 480) initial += (char)f.read();
      f.close();
    }
    touchBus();
  }
  openApp = APP_NONE;
  openKeyboard(KB_EDITOR, "Editor", initial, false, 480);
  Serial.printf("[DingoOS] Editor aberto, %d caracteres\n", initial.length());
}
static void openWindow(AppId app) {
  if (app == APP_EDITOR) { startOpen = false; openEditor(); somAbrir(); return; }
  openApp = app;
  startOpen = false;
  if (app == APP_ARQUIVOS) { dirPage = 0; refreshDir(); }
  if (app == APP_PLAYER) refreshTracks();
  if (app == APP_JOGOS) gameMode = GM_MENU;
  drawDesktop();
  drawWindowFrame();
  drawWindowContent();
  somAbrir();
  Serial.printf("[DingoOS] janela aberta: %s heap=%lu\n", APP_NAMES[app],
                (unsigned long)ESP.getFreeHeap());
}
static void closeWindow() {
  openApp = APP_NONE;
  gameMode = GM_MENU;
  drawDesktop();
  somFechar();
  Serial.println("[DingoOS] janela fechada");
}
static void drawStartMenu() {
  int mx = 0, mh = 40 + APP_COUNT * 21 + 6, my = 286 - mh, mw = 176;
  tft.fillRoundRect(mx, my, mw, mh, 6, C_PANEL);
  tft.drawRoundRect(mx, my, mw, mh, 6, C_RED);
  tft.fillRect(mx, my, mw, 40, C_RED);
  drawSkull(mx + 24, my + 18, 1, C_WHITE, C_PURPLE);
  textL(truncStr(userName, 12).c_str(), mx + 44, my + 6, 4, C_WHITE);
  textL("Dingo OS v2.0", mx + 44, my + 26, 2, 0xFDB8);
  for (int i = 0; i < APP_COUNT; i++) {
    int iy = my + 46 + i * 21;
    tft.fillCircle(mx + 16, iy + 7, 6, APP_COLORS[i]);
    textL(APP_NAMES[i], mx + 30, iy, 2, C_WHITE);
  }
}

// ---------- Matrix ----------
static void startMatrix() {
  volumeOpen = false;
  screen = SCR_MATRIX;
  tft.fillScreen(TFT_BLACK);
  for (int i = 0; i < 24; i++) {
    drops[i].x = i * 10 + 2;
    drops[i].y = random(0, 320);
    drops[i].speed = random(4, 12);
  }
  tft.fillRoundRect(50, 132, 140, 56, 8, C_BG);
  tft.drawRoundRect(50, 132, 140, 56, 8, C_RED);
  textC("Dingo OS", 120, 142, 4, C_WHITE);
  textC("toque p/ acordar", 120, 166, 2, C_GREY);
  tft.drawRect(0, 0, 240, 320, C_RED);
  Serial.println("[DingoOS] protetor Matrix");
}
static void stepMatrix() {
  for (int i = 0; i < 24; i++) {
    Drop &d = drops[i];
    char c[2] = {(char)random(33, 127), 0};
    tft.setTextColor(C_GREEN, TFT_BLACK);
    tft.setTextDatum(TL_DATUM);
    tft.drawString(c, d.x, d.y, 2);
    tft.fillRect(d.x, d.y - 42, 9, 14, TFT_BLACK);
    d.y += d.speed;
    if (d.y > 330) { d.y = random(-60, 0); d.speed = random(4, 12); }
  }
}

// ---------- Toques dentro dos apps ----------
static void arquivosTap(int x, int y) {
  int lx = WIN_X + 12, ly = WIN_Y + 42;
  int by = WIN_Y + WIN_H - 34;
  if (y >= by && y < by + 26) {
    if (x < lx + 62 && curPath != "/") {
      int slash = curPath.lastIndexOf('/');
      curPath = slash <= 0 ? "/" : curPath.substring(0, slash);
      dirPage = 0; refreshDir(); drawWindowContent(); somClique();
    } else if (x >= WIN_X + WIN_W - 74) {
      int pages = max(1, (dirCount + 6) / 7);
      dirPage = (dirPage + 1) % pages;
      drawWindowContent(); somClique();
    }
    return;
  }
  int row = (y - (ly + 22)) / 24;
  int idx = dirPage * 7 + row;
  if (row >= 0 && row < 7 && idx < dirCount && y >= ly + 22) {
    DirEntry &e = dirEntries[idx];
    if (e.isDir) {
      curPath = (curPath == "/" ? "" : curPath) + "/" + e.name;
      dirPage = 0; refreshDir(); drawWindowContent(); somAbrir();
      Serial.printf("[DingoOS] Arquivos entrou em %s\n", curPath.c_str());
    } else {
      somClique();
      Serial.printf("[DingoOS] Arquivos arquivo %s (%lu bytes)\n",
                    e.name.c_str(), (unsigned long)e.size);
    }
  }
}
static void calcTap(int x, int y) {
  int kx0 = WIN_X + 14, ky0 = WIN_Y + 44 + 50;
  int c = (x - kx0) / 49, r = (y - ky0) / 38;
  if (c < 0 || c > 3 || r < 0 || r > 3) return;
  const char* keys[4][4] = {{"7","8","9","/"},{"4","5","6","*"},
                            {"1","2","3","-"},{"C","0","=","+"}};
  char k = keys[r][c][0];
  somClique();
  if (k >= '0' && k <= '9') {
    if (calcFresh || calcDisp == "0") calcDisp = String(k);
    else if (calcDisp.length() < 14) calcDisp += k;
    calcFresh = false;
  } else if (k == 'C') {
    calcDisp = "0"; calcAcc = 0; calcOp = 0; calcFresh = true;
  } else if (k == '=') {
    if (calcOp) {
      calcDisp = calcFmt(calcApply(calcAcc, calcDisp.toDouble(), calcOp));
      calcOp = 0; calcFresh = true;
      somPonto();
    }
  } else {
    double cur = calcDisp.toDouble();
    if (calcOp && !calcFresh) cur = calcApply(calcAcc, cur, calcOp);
    calcAcc = cur;
    calcDisp = calcFmt(cur);
    calcOp = k;
    calcFresh = true;
  }
  drawWindowContent();
}
static void synthTap(int x, int y) {
  int kx = WIN_X + 10, ky = WIN_Y + 96, kw = 25, kh = 108;
  if (y < ky || y > ky + kh || x < kx || x >= kx + 8 * kw) return;
  int idx = (x - kx) / kw;
  // teclas pretas tem prioridade na parte de cima
  if (y < ky + 62) {
    const int blackAfter[7] = {1,1,0,1,1,1,0};
    for (int i = 0; i < 7; i++)
      if (blackAfter[i] && abs(x - (kx + (i + 1) * kw)) <= 7) {
        somNota((uint16_t)(SYNTH_FREQ[i] * 1.0595f), 420);
        drawSynth(i);
        Serial.printf("[DingoOS] Synth tecla preta apos %s\n", SYNTH_NAMES[i]);
        return;
      }
  }
  somNota(SYNTH_FREQ[idx], 520);
  drawSynth(idx);
  Serial.printf("[DingoOS] Synth %s %dHz\n", SYNTH_NAMES[idx], SYNTH_FREQ[idx]);
}
static void playerTap(int x, int y) {
  int lx = WIN_X + 12, ly = WIN_Y + 42;
  int cy = WIN_Y + WIN_H - 62;
  // lista de faixas
  int row = (y - (ly + 74)) / 20;
  if (row >= 0 && row < 4 && row < trackCount && y >= ly + 74 && y < cy) {
    if (playerPlayTrack(row)) drawWindowContent();
    return;
  }
  // controles
  if (y >= cy && y < cy + 28) {
    int btn = (x - lx) / 40;
    if (btn < 0 || btn > 4) return;
    switch (btn) {
      case 0: if (trackIdx > 0 && playerPlayTrack(trackIdx - 1)) {} break;
      case 1:
        if (playerPlaying) {
          playerPaused = !playerPaused;
          if (playerPaused) somRampaDC(128, 0, 40);
          else somRampaDC(0, 128, 40);
          Serial.printf("[DingoOS] Player %s\n", playerPaused ? "pause" : "play");
        } else if (trackCount) {
          playerPlayTrack(trackIdx >= 0 ? trackIdx : 0);
        }
        break;
      case 2: playerStop(); Serial.println("[DingoOS] Player stop"); break;
      case 3: if (trackIdx + 1 < trackCount) playerPlayTrack(trackIdx + 1); break;
      case 4: alternarMudo(); break;
    }
    drawWindowContent();
    drawTaskbar();
    return;
  }
  // volume geral (mesmo controle do botao junto do relogio)
  int vy = cy + 36;
  if (y >= vy - 4 && y < vy + 22 && x >= lx + 36 && x <= lx + 166) {
    definirVolume(map(x, lx + 36, lx + 166, 0, 100));
    drawWindowContent();
    drawTaskbar();
  }
}
static void wifiTap(int x, int y) {
  int lx = WIN_X + 12, ly = WIN_Y + 42;
  int by = WIN_Y + WIN_H - 34;
  if (y >= by && y < by + 26) {
    if (x < lx + 110) {
      wifiStatus = "Procurando redes...";
      drawWindowContent();
      scanWifi();
      drawWindowContent();
      somClique();
    } else if (WiFi.status() == WL_CONNECTED) {
      WiFi.disconnect();
      ntpOk = false;
      wifiStatus = "Desconectado";
      drawWindowContent();
      drawDesktop(); drawWindowFrame(); drawWindowContent();
    }
    return;
  }
  if (WiFi.status() == WL_CONNECTED) return;  // conectado: so os botoes
  int row = (y - (ly + 24)) / 26;
  if (row >= 0 && row < wifiCount && y >= ly + 24) {
    wifiPendingSsid = wifiSsids[row];
    somClique();
    openKeyboard(KB_WIFI, truncStr(wifiPendingSsid, 18), "", true, 32);
  }
}
static void jogosTap(int x, int y) {
  if (gameMode == GM_MENU) {
    int my = WIN_Y + 52;
    int idx = (y - my) / 52;
    if (idx >= 0 && idx < 3 && y >= my && x >= WIN_X + 20 && x < WIN_X + WIN_W - 20) {
      somAbrir();
      if (idx == 0) { gameMode = GM_BREAKOUT; breakoutReset(true); }
      else if (idx == 1) { gameMode = GM_MINES; minesReset(); }
      else { gameMode = GM_ALVO; gameScore = 0; }
      drawJogos();
      Serial.printf("[DingoOS] Jogo aberto: %d\n", idx);
    }
    return;
  }
  if (gameMode == GM_BREAKOUT && brOver) {
    breakoutReset(true);
    drawBreakout();
    somAbrir();
    return;
  }
  if (gameMode == GM_ALVO) {
    int dx = x - gameTX, dy = y - gameTY;
    if (dx * dx + dy * dy <= 24 * 24) {
      gameScore++;
      gameTX = random(WIN_X + 34, WIN_X + WIN_W - 34);
      gameTY = random(WIN_Y + 130, WIN_Y + WIN_H - 40);
      drawAlvo();
      somPonto();
    }
  }
  // Campo Minado e tratado no soltar (toque curto abre, segurar bandeira)
}
static void minesRelease(int x, int y, uint32_t heldMs) {
  if (mnOver) {
    minesReset();
    drawMines();
    somAbrir();
    return;
  }
  int c = (x - MN_X) / MN_CELL, r = (y - MN_Y) / MN_CELL;
  if (r < 0 || r >= MN_N || c < 0 || c >= MN_N) return;
  if (!mnStarted) minesPlant(r, c);
  if (heldMs > 500) {
    if (!mnOpen[r][c]) {
      mnFlag[r][c] = !mnFlag[r][c];
      mnFlags += mnFlag[r][c] ? 1 : -1;
      somClique();
    }
  } else if (!mnFlag[r][c]) {
    if (mnMine[r][c]) {
      mnOver = true; mnWin = false;
      for (int i = 0; i < MN_N; i++)
        for (int j = 0; j < MN_N; j++) if (mnMine[i][j]) mnOpen[i][j] = true;
      somErro();
      Serial.println("[DingoOS] Campo Minado: BOOM");
    } else {
      minesReveal(r, c);
      somClique();
      int opened = 0;
      for (int i = 0; i < MN_N; i++)
        for (int j = 0; j < MN_N; j++) if (mnOpen[i][j]) opened++;
      if (opened == MN_N * MN_N - MN_MINES) {
        mnOver = true; mnWin = true;
        somPonto();
        Serial.println("[DingoOS] Campo Minado: venceu!");
      }
    }
  }
  drawMines();
}
static void appTap(int x, int y) {
  switch (openApp) {
    case APP_ARQUIVOS: arquivosTap(x, y); break;
    case APP_JOGOS: jogosTap(x, y); break;
    case APP_CALC: calcTap(x, y); break;
    case APP_SYNTH: synthTap(x, y); break;
    case APP_PLAYER: playerTap(x, y); break;
    case APP_WIFI: wifiTap(x, y); break;
    case APP_CONFIG: {
      int bx = WIN_X + 14, by = WIN_Y + 48 + 148;
      if (x >= bx && x < bx + 150 && y >= by && y < by + 30) {
        somClique();
        openApp = APP_NONE;
        openKeyboard(KB_LOGIN, "Trocar usuario", userName, false, 12);
      }
      break;
    }
    default: break;
  }
}

// ---------- Teclado: conclusao ----------
static void finishLogin() {
  userName = kbText;
  userName.trim();
  if (userName.length() == 0) userName = "DINGO";
  prefs.begin("dingoos", false);
  prefs.putString("user", userName);
  prefs.end();
  screen = SCR_DESKTOP;
  tft.fillScreen(C_BG);
  drawSkull(120, 110, 4, C_WHITE, C_PURPLE);
  textC("bem-vindo,", 120, 176, 4, C_GREY);
  textC(userName.c_str(), 120, 206, 6, C_YELLOW);
  tft.drawRect(0, 0, 240, 320, C_RED);
  somAcordar();
  Serial.printf("[DingoOS] sessao iniciada: %s\n", userName.c_str());
  delay(1000);
  drawDesktop();
}
static void saveEditor() {
  bool ok = false;
  if (sdOk) {
    sdBus();
    if (!SD.exists("/NOTAS")) SD.mkdir("/NOTAS");
    File f = SD.open("/NOTAS/NOTA.TXT", FILE_WRITE);
    if (f) {
      f.print(kbText);
      f.close();
      ok = true;
    }
    touchBus();
  }
  screen = SCR_DESKTOP;
  tft.fillScreen(C_BG);
  drawSkull(120, 110, 3, C_WHITE, C_PURPLE);
  textC(ok ? "salvo no cartao!" : "sem SD: nao salvou", 120, 180, 4,
        ok ? C_GREEN : C_YELLOW);
  textC("/NOTAS/NOTA.TXT", 120, 212, 2, C_GREY);
  tft.drawRect(0, 0, 240, 320, C_RED);
  if (ok) somPonto(); else somErro();
  Serial.printf("[DingoOS] Editor %s (%d caracteres)\n",
                ok ? "salvou no SD" : "FALHOU", kbText.length());
  delay(1100);
  drawDesktop();
}
static void keyboardAction(int act) {
  if (act == 0) return;
  if (kbPurpose == KB_LOGIN && act == 1) { finishLogin(); return; }
  if (kbPurpose == KB_WIFI && act == 1) {
    String pass = kbText;
    screen = SCR_DESKTOP;
    openApp = APP_WIFI;
    drawDesktop();
    drawWindowFrame();
    connectWifi(wifiPendingSsid, pass);
    drawWindowContent();
    return;
  }
  if (kbPurpose == KB_EDITOR) {
    if (act == 3 || act == 1) { saveEditor(); return; }
    if (act == 2) {
      screen = SCR_DESKTOP;
      drawDesktop();
      somFechar();
      return;
    }
  }
}

// ---------- Toque geral ----------
static void handleTap(int x, int y) {
  lastTouchMs = millis();
  if (screen == SCR_MATRIX) {
    screen = SCR_DESKTOP;
    drawDesktop();
    if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
    somAcordar();
    Serial.println("[DingoOS] acordou do Matrix");
    return;
  }
  if (screen == SCR_KEYBOARD) {
    keyboardAction(kbTap(x, y));
    return;
  }
  if (screen != SCR_DESKTOP) return;
  if (volumeTap(x, y)) return;
  if (startOpen) {
    int mh = 40 + APP_COUNT * 21 + 6, my = 286 - mh;
    if (x < 176 && y >= my + 46 && y < my + 46 + APP_COUNT * 21) {
      openWindow((AppId)((y - (my + 46)) / 21));
      return;
    }
    startOpen = false;
    drawDesktop();
    if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
    return;
  }
  if (y >= 286 && x < 80) {
    startOpen = true;
    drawTaskbar();
    drawStartMenu();
    somClique();
    Serial.println("[DingoOS] menu Iniciar");
    return;
  }
  if (openApp != APP_NONE) {
    if (x >= WIN_X + WIN_W - 44 && x <= WIN_X + WIN_W && y >= WIN_Y && y <= WIN_Y + 36) {
      closeWindow();
      return;
    }
    if (x >= WIN_X && x < WIN_X + WIN_W && y >= WIN_Y && y < WIN_Y + WIN_H)
      appTap(x, y);
    return;
  }
  for (int i = 0; i < APP_COUNT; i++) {
    int cx, cy; iconPos(i, cx, cy);
    if (abs(x - cx) <= 38 && abs(y - cy) <= 40) {
      openWindow((AppId)i);
      return;
    }
  }
}

// ---------- Boot ----------
// Ao ligar: "carregando..." no topo e, embaixo, uma janela estilo
// terminal em verde listando os aplicativos um a um, nome digitado
// letra a letra com o cursor piscando ao fim de cada linha. Depois
// o setup entra na tela de login (por o nome).
#define BOOT_TERM_X 8
#define BOOT_TERM_Y 130
#define BOOT_TERM_W 224
#define BOOT_TERM_H 182
#define BOOT_LINE_X 16
#define BOOT_LINE_Y 152
#define BOOT_LINE_H 13
static int bootLine = 0;

static void drawBootCarregando(int fase) {
  tft.fillRect(0, 108, 240, 20, C_BG);
  String s = "carregando";
  for (int i = 0; i < (fase % 4); i++) s += ".";
  textC(s.c_str(), 120, 110, 2, C_RED_LT);
}
static void bootCursor(int x, int y, bool on) {
  tft.fillRect(x, y + 2, 8, 11, on ? C_GREEN : 0x0000);
}
static void bootBlinkCursor(int x, int y, int vezes) {
  for (int i = 0; i < vezes; i++) {
    bootCursor(x, y, true);  delay(110);
    bootCursor(x, y, false); delay(110);
  }
  bootCursor(x, y, true);
}
// Digita "> Nome", completa com pontinhos + status e pisca o cursor.
static void bootTermLine(const char* nome, const char* status) {
  int y = BOOT_LINE_Y + bootLine * BOOT_LINE_H;
  drawBootCarregando(bootLine + 1);
  String prefixo = String("> ") + nome;
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_GREEN, 0x0000);
  String parcial = "";
  for (size_t i = 0; i < prefixo.length(); i++) {
    parcial += prefixo[i];
    tft.drawString(parcial, BOOT_LINE_X, y, 2);
    bootCursor(BOOT_LINE_X + tft.textWidth(parcial, 2) + 2, y, true);
    delay(15);
  }
  String linha = prefixo;
  while (linha.length() < 19) linha += ".";
  linha += " ";
  linha += status;
  tft.drawString(linha, BOOT_LINE_X, y, 2);
  int cx = BOOT_LINE_X + tft.textWidth(linha, 2) + 3;
  bootBlinkCursor(cx, y, 2);
  bootCursor(cx, y, false);
  Serial.printf("[DingoOS] boot: %s %s\n", nome, status);
  bootLine++;
}
static void runBoot() {
  screen = SCR_BOOT;
  bootLine = 0;
  tft.fillScreen(C_BG);
  tft.drawRect(0, 0, 240, 320, C_RED);
  drawSkull(120, 44, 3, C_WHITE, C_PURPLE);
  textC("Dingo OS", 120, 82, 4, C_WHITE);
  drawBootCarregando(0);

  // Janela terminal verde embaixo
  tft.fillRect(BOOT_TERM_X, BOOT_TERM_Y, BOOT_TERM_W, BOOT_TERM_H, 0x0000);
  tft.drawRect(BOOT_TERM_X, BOOT_TERM_Y, BOOT_TERM_W, BOOT_TERM_H, C_GREEN);
  tft.fillRect(BOOT_TERM_X + 1, BOOT_TERM_Y + 1, BOOT_TERM_W - 2, 17, 0x0320);
  tft.fillCircle(BOOT_TERM_X + 12, BOOT_TERM_Y + 9, 4, C_RED);
  tft.fillCircle(BOOT_TERM_X + 26, BOOT_TERM_Y + 9, 4, C_YELLOW);
  tft.fillCircle(BOOT_TERM_X + 40, BOOT_TERM_Y + 9, 4, C_GREEN);
  textL("dingo@boot:~$", BOOT_TERM_X + 52, BOOT_TERM_Y + 2, 2, C_GREEN);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(C_GREEN_D);
  tft.drawString("v2.0", BOOT_TERM_X + BOOT_TERM_W - 8, BOOT_TERM_Y + 2, 2);
  bootBlinkCursor(BOOT_LINE_X, BOOT_LINE_Y, 2);
  bootCursor(BOOT_LINE_X, BOOT_LINE_Y, false);

  // Cartao de verdade primeiro: a linha mostra o resultado real
  sdBus();
  sdOk = SD.begin(5, sdSPI, 4000000);
  if (!sdOk) { delay(200); sdOk = SD.begin(5, sdSPI, 1000000); }
  if (!sdOk) { delay(200); sdOk = SD.begin(5, sdSPI, 400000); }
  Serial.printf("[DingoOS] SD %s\n", sdOk ? "OK" : "ausente");
  bootTermLine("Cartao SD", sdOk ? "OK" : "sem");
  if (sdOk) sdEnsureDirsAndExample();  // cria /MUSICAS, /NOTAS e WAV exemplo

  // Aplicativos um a um
  bootTermLine("Arquivos", "OK");
  bootTermLine("Jogos", "OK");
  bootTermLine("Calculadora", "OK");
  bootTermLine("Editor", "OK");
  bootTermLine("Synth", "OK");
  bootTermLine("Dingoamp", "OK");
  bootTermLine("Wi-Fi", "OK");
  bootTermLine("Sistema", "OK");
  bootTermLine("Config", "OK");
  bootTermLine("Pagina web", "OK");

  // Fecha o boot e o setup abre o login de por o nome
  int y = BOOT_LINE_Y + bootLine * BOOT_LINE_H;
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_GREEN, 0x0000);
  tft.drawString("> Pronto!", BOOT_LINE_X, y, 2);
  int cx = BOOT_LINE_X + tft.textWidth("> Pronto!", 2) + 3;
  bootBlinkCursor(cx, y, 3);
  Serial.println("[DingoOS] boot terminal pronto, indo para o login");
  delay(350);
}

// Autoteste serial: envie 't' no monitor para desenhar todos os apps
// e registrar heap de cada um (validacao sem depender de toque).
static void selfTest() {
  volumeOpen = false;
  Serial.println("[DingoOS] AUTOTESTE inicio");
  if (userName.length() == 0) userName = "TESTE";
  screen = SCR_DESKTOP;
  const AppId apps[] = {APP_ARQUIVOS, APP_CALC, APP_SYNTH, APP_PLAYER,
                        APP_SISTEMA, APP_CONFIG};
  for (AppId a : apps) {
    openWindow(a);
    Serial.printf("[DingoOS] autoteste %s heap=%lu\n", APP_NAMES[a],
                  (unsigned long)ESP.getFreeHeap());
    delay(250);
  }
  openWindow(APP_JOGOS);
  gameMode = GM_BREAKOUT; breakoutReset(true); drawBreakout();
  for (int i = 0; i < 20; i++) { breakoutStep(); delay(20); }
  Serial.printf("[DingoOS] autoteste Breakout heap=%lu\n", (unsigned long)ESP.getFreeHeap());
  gameMode = GM_MINES; minesReset(); minesPlant(0, 0); minesReveal(0, 0); drawMines();
  Serial.printf("[DingoOS] autoteste CampoMinado heap=%lu\n", (unsigned long)ESP.getFreeHeap());
  delay(250);
  openWindow(APP_WIFI);
  Serial.println("[DingoOS] autoteste Wi-Fi scan...");
  scanWifi();
  drawWindowContent();
  Serial.printf("[DingoOS] autoteste Wi-Fi redes=%d heap=%lu\n",
                wifiCount, (unsigned long)ESP.getFreeHeap());
  delay(250);
  openEditor();
  Serial.printf("[DingoOS] autoteste Editor heap=%lu\n", (unsigned long)ESP.getFreeHeap());
  delay(250);
  screen = SCR_DESKTOP;
  openApp = APP_NONE;
  drawDesktop();
  Serial.printf("[DingoOS] AUTOTESTE fim heap=%lu maiorBloco=%lu\n",
                (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMaxAllocHeap());
}


// ---------- Comandos seriais do SD (inspecao, formatacao e upload) ----------
// Seguranca: formatar exige a frase exata "FORMATAR SD" numa linha so.
// Upload aceita apenas WAV em /MUSICAS, com tamanho e CRC32 conferidos.
static const char* sdCardTypeName(sdcard_type_t t) {
  switch (t) {
    case CARD_MMC: return "MMC";
    case CARD_SD: return "SD";
    case CARD_SDHC: return "SDHC/SDXC";
    case CARD_UNKNOWN: return "desconhecido";
    default: return "nenhum";
  }
}
static void sdListRecursive(const String &path, int depth, int &count) {
  if (depth > 4 || count >= 200) return;
  File dir = SD.open(path);
  if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }
  File f;
  while ((f = dir.openNextFile()) && count < 200) {
    String nm = String(f.name());
    int slash = nm.lastIndexOf('/');
    if (slash >= 0) nm = nm.substring(slash + 1);
    String full = path == "/" ? "/" + nm : path + "/" + nm;
    bool isDir = f.isDirectory();
    uint32_t sz = isDir ? 0 : (uint32_t)f.size();
    f.close();
    count++;
    Serial.printf("[DingoOS] SD %s %s %lu bytes\n", isDir ? "DIR " : "FILE",
                  full.c_str(), (unsigned long)sz);
    if (isDir) sdListRecursive(full, depth + 1, count);
  }
  dir.close();
}
static void sdListAll() {
  if (!sdOk) {
    Serial.println("[DingoOS] SD nao montado: nao deu para listar o conteudo");
    return;
  }
  sdBus();
  int count = 0;
  Serial.println("[DingoOS] SD listagem inicio");
  sdListRecursive("/", 0, count);
  Serial.printf("[DingoOS] SD listagem fim itens=%d\n", count);
  touchBus();
}
static void sdPrintBootSignature(const uint8_t *sec, const char *where) {
  char oem[9] = {0};
  memcpy(oem, sec + 3, 8);
  Serial.printf("[DingoOS] SD %s OEM='%s' assinatura=%02X%02X\n", where, oem,
                sec[510], sec[511]);
  if (memcmp(sec + 3, "EXFAT   ", 8) == 0)
    Serial.println("[DingoOS] SD sistema detectado: exFAT (nao monta neste firmware)");
  else if (memcmp(sec + 82, "FAT32   ", 8) == 0)
    Serial.println("[DingoOS] SD sistema detectado: FAT32");
  else if (memcmp(sec + 54, "FAT16   ", 8) == 0 || memcmp(sec + 54, "FAT12   ", 8) == 0)
    Serial.println("[DingoOS] SD sistema detectado: FAT12/FAT16");
}
static uint8_t sdLowLevelInit(uint32_t &usedHz) {
  const uint32_t speeds[] = {4000000, 1000000, 400000};
  for (uint32_t hz : speeds) {
    uint8_t pdrv = sdcard_init(5, &sdSPI, hz);
    if (pdrv == 0xFF) continue;
    DSTATUS st = disk_initialize(pdrv);
    if (!(st & STA_NOINIT)) { usedHz = hz; return pdrv; }
    sdcard_uninit(pdrv);
    delay(100);
  }
  usedHz = 0;
  return 0xFF;
}
static void sdInfoCommand() {
  if (sdOk) {
    sdBus();
    Serial.printf("[DingoOS] SD montado tipo=%s tamanho=%llu bytes total=%llu usados=%llu\n",
                  sdCardTypeName(SD.cardType()),
                  (unsigned long long)SD.cardSize(),
                  (unsigned long long)SD.totalBytes(),
                  (unsigned long long)SD.usedBytes());
    touchBus();
    sdListAll();
    return;
  }
  playerStop(true);
  sdBus();
  uint32_t hz = 0;
  uint8_t pdrv = sdLowLevelInit(hz);
  if (pdrv == 0xFF) {
    Serial.println("[DingoOS] SD nao respondeu na inspecao bruta");
    touchBus();
    return;
  }
  uint32_t sectors = sdcard_num_sectors(pdrv);
  Serial.printf("[DingoOS] SD bruto tipo=%s setores=%lu tamanho=%llu bytes velocidade=%lu\n",
                sdCardTypeName(sdcard_type(pdrv)), (unsigned long)sectors,
                (unsigned long long)sectors * 512ULL, (unsigned long)hz);
  static uint8_t sec[512];
  if (sd_read_raw(pdrv, sec, 0)) {
    sdPrintBootSignature(sec, "setor0");
    for (int i = 0; i < 4; i++) {
      const uint8_t *e = sec + 446 + i * 16;
      uint8_t type = e[4];
      uint32_t lba, count;
      memcpy(&lba, e + 8, 4); memcpy(&count, e + 12, 4);
      if (type && count) {
        Serial.printf("[DingoOS] SD particao%d tipo=0x%02X inicio=%lu setores=%lu tamanho=%llu bytes\n",
                      i + 1, type, (unsigned long)lba, (unsigned long)count,
                      (unsigned long long)count * 512ULL);
        static uint8_t psec[512];
        if (sd_read_raw(pdrv, psec, lba)) sdPrintBootSignature(psec, "particao");
      }
    }
  } else {
    Serial.println("[DingoOS] SD falha ao ler setor 0");
  }
  sdcard_uninit(pdrv);
  Serial.println("[DingoOS] SD nao montado: conteudo/arquivos nao puderam ser listados antes");
  touchBus();
}
static void sdFormatCommand() {
  Serial.println("[DingoOS] FORMATAR SD: apagando o cartao e criando FAT32...");
  playerStop(true);
  volumeOpen = false;
  sdBus();
  if (sdOk) { SD.end(); sdOk = false; }
  uint32_t hz = 0;
  uint8_t pdrv = sdLowLevelInit(hz);
  if (pdrv == 0xFF) {
    Serial.println("[DingoOS] FORMATAR SD FALHOU: cartao nao respondeu");
    touchBus();
    return;
  }
  uint32_t sectors = sdcard_num_sectors(pdrv);
  Serial.printf("[DingoOS] FORMATAR SD cartao tipo=%s setores=%lu tamanho=%llu bytes\n",
                sdCardTypeName(sdcard_type(pdrv)), (unsigned long)sectors,
                (unsigned long long)sectors * 512ULL);
  char drv[4];
  snprintf(drv, sizeof(drv), "%u:", pdrv);
  BYTE *work = (BYTE*)malloc(FF_MAX_SS);
  if (!work) {
    Serial.println("[DingoOS] FORMATAR SD FALHOU: sem memoria para f_mkfs");
    sdcard_uninit(pdrv);
    touchBus();
    return;
  }
  FRESULT res = f_mkfs(drv, FM_FAT32, 0, work, FF_MAX_SS);
  free(work);
  Serial.printf("[DingoOS] f_mkfs FAT32 resultado=%d\n", (int)res);
  sdcard_uninit(pdrv);
  if (res != FR_OK) {
    Serial.println("[DingoOS] FORMATAR SD FALHOU no f_mkfs");
    touchBus();
    return;
  }
  delay(200);
  sdBus();
  sdOk = SD.begin(5, sdSPI, 4000000);
  if (!sdOk) { delay(200); sdOk = SD.begin(5, sdSPI, 1000000); }
  if (!sdOk) { delay(200); sdOk = SD.begin(5, sdSPI, 400000); }
  Serial.printf("[DingoOS] SD apos formatar: %s\n", sdOk ? "montou" : "NAO montou");
  if (sdOk) {
    sdBus();
    Serial.printf("[DingoOS] SD FAT32 tipo=%s tamanho=%llu total=%llu usados=%llu\n",
                  sdCardTypeName(SD.cardType()),
                  (unsigned long long)SD.cardSize(),
                  (unsigned long long)SD.totalBytes(),
                  (unsigned long long)SD.usedBytes());
    touchBus();
    sdEnsureDirsAndExample();
    refreshTracks();
    sdListAll();
    Serial.println("[DingoOS] FORMATAR SD OK");
  }
  touchBus();
}
static uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)-(int32_t)(crc & 1));
  }
  return ~crc;
}
static void sdUploadCommand(const String &line) {
  // UPLOAD /MUSICAS/NOME.WAV tamanho crc32hex
  int p1 = line.indexOf(' ');
  int p2 = line.indexOf(' ', p1 + 1);
  int p3 = line.indexOf(' ', p2 + 1);
  if (p1 < 0 || p2 < 0 || p3 < 0) { Serial.println("[DingoOS] UPLOAD ERRO formato"); return; }
  String path = line.substring(p1 + 1, p2);
  uint32_t size = (uint32_t)line.substring(p2 + 1, p3).toInt();
  uint32_t expectedCrc = (uint32_t)strtoul(line.substring(p3 + 1).c_str(), nullptr, 16);
  String upper = path; upper.toUpperCase();
  if (!sdOk || !upper.startsWith("/MUSICAS/") || upper.indexOf("..") >= 0 ||
      !upper.endsWith(".WAV") || size < 44 || size > 2000000) {
    Serial.println("[DingoOS] UPLOAD ERRO caminho/tamanho/SD");
    return;
  }
  playerStop(true);
  sdBus();
  if (!SD.exists("/MUSICAS")) SD.mkdir("/MUSICAS");
  File f = SD.open(path, FILE_WRITE);
  if (!f) {
    Serial.println("[DingoOS] UPLOAD ERRO nao abriu arquivo");
    touchBus();
    return;
  }
  Serial.printf("[DingoOS] UPLOAD READY %s %lu\n", path.c_str(), (unsigned long)size);
  Serial.flush();
  uint32_t done = 0, crc = 0;
  bool ok = true;
  static uint8_t buf[256];
  while (done < size && ok) {
    uint32_t want = min<uint32_t>(sizeof(buf), size - done);
    uint32_t got = 0;
    uint32_t start = millis();
    while (got < want) {
      if (Serial.available()) {
        int r = Serial.readBytes(buf + got, want - got);
        if (r > 0) { got += r; start = millis(); }
      } else if (millis() - start > 10000) { ok = false; break; }
      else delay(1);
    }
    if (!ok) break;
    if (f.write(buf, want) != want) { ok = false; break; }
    crc = crc32Update(crc, buf, want);
    done += want;
    Serial.write('.');
    Serial.flush();
  }
  f.close();
  uint32_t savedSize = 0;
  if (ok) {
    File check = SD.open(path);
    if (check) { savedSize = (uint32_t)check.size(); check.close(); }
    ok = (savedSize == size && crc == expectedCrc);
  }
  if (!ok) SD.remove(path);
  Serial.printf("\n[DingoOS] UPLOAD %s %s tamanho=%lu crc=%08lx esperado=%08lx\n",
                ok ? "OK" : "ERRO", path.c_str(), (unsigned long)savedSize,
                (unsigned long)crc, (unsigned long)expectedCrc);
  touchBus();
  if (ok) refreshTracks();
}
static void sdRemoveCommand(const String &line) {
  // REMOVER /MUSICAS/NOME.WAV  (so WAV dentro de /MUSICAS, sem subpastas)
  String path = line.substring(8);
  path.trim();
  String upper = path; upper.toUpperCase();
  String rest = upper.substring(9);  // depois de "/MUSICAS/"
  if (!sdOk || !upper.startsWith("/MUSICAS/") || !upper.endsWith(".WAV") ||
      rest.length() <= 4 || rest.indexOf('/') >= 0 || rest.indexOf("..") >= 0) {
    Serial.println("[DingoOS] REMOVER ERRO caminho/SD (so /MUSICAS/NOME.WAV)");
    return;
  }
  if (playerPlaying && trackIdx >= 0 && trackIdx < trackCount) {
    String cur = tracks[trackIdx].path; cur.toUpperCase();
    if (cur == upper) playerStop(true);
  }
  sdBus();
  bool existed = SD.exists(path);
  bool ok = existed && SD.remove(path);
  bool gone = ok && !SD.exists(path);
  Serial.printf("[DingoOS] REMOVER %s %s existia=%d sumiu=%d\n",
                (ok && gone) ? "OK" : "ERRO", path.c_str(),
                existed ? 1 : 0, gone ? 1 : 0);
  touchBus();
  if (ok) refreshTracks();
}
static void handleSerialLine(String line) {
  line.trim();
  if (!line.length()) return;
  if (line == "t" || line == "T") selfTest();
  else if (line == "web") {
    if (WiFi.status() == WL_CONNECTED)
      Serial.printf("[DingoOS] Web %s http://%s/ rede=%s heap=%lu\n",
                    webStarted ? "no ar" : "parada",
                    WiFi.localIP().toString().c_str(), WiFi.SSID().c_str(),
                    (unsigned long)ESP.getFreeHeap());
    else Serial.println("[DingoOS] Web sem Wi-Fi: conecte na tela Wi-Fi");
  }
  else if (line == "sdinfo") sdInfoCommand();
  else if (line == "listar") sdListAll();
  else if (line == "FORMATAR SD") sdFormatCommand();
  else if (line.startsWith("UPLOAD ")) sdUploadCommand(line);
  else if (line.startsWith("REMOVER ")) sdRemoveCommand(line);
  else if (line == "ajuda") {
    Serial.println("[DingoOS] comandos: t | sdinfo | listar | FORMATAR SD | UPLOAD /MUSICAS/NOME.WAV tamanho crc32hex | REMOVER /MUSICAS/NOME.WAV");
  } else {
    Serial.printf("[DingoOS] comando serial desconhecido: %s\n", line.c_str());
  }
}
static void serialPoll() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      handleSerialLine(line);
      line = "";
    } else if (c != '\r') {
      if (line.length() < 180) line += c;
    }
  }
}

// ---------- Setup / Loop ----------
void setup() {
  Serial.begin(115200);
  delay(300);
  bootStartMs = millis();
  Serial.println();
  Serial.println("======================================");
  Serial.println(" Dingo OS v2.0 - ESP32 CYD");
  Serial.printf(" Chip rev %d, flash %lu MB, heap livre %lu\n",
                ESP.getChipRevision(),
                (unsigned long)(ESP.getFlashChipSize() / 1048576),
                (unsigned long)ESP.getFreeHeap());
  Serial.println(" Serial: t | sdinfo | listar | ajuda");
  Serial.println("======================================");

  prefs.begin("dingoos", true);
  sysVolume = constrain(prefs.getInt("volume", SOM_VOLUME_PADRAO), 0, 100);
  sysMuted = prefs.getBool("muted", false);
  prefs.end();
  Serial.printf("[DingoOS] volume geral %d%%%s (padrao %d%%)\n", sysVolume,
                sysMuted ? " MUDO" : "", SOM_VOLUME_PADRAO);

  somInit();
  tft.init();
  tft.setRotation(0);            // retrato 240x320 (ST7789)
  tft.invertDisplay(false);      // sem inversao: fundo preto, Matrix verde
  tft.fillScreen(C_BG);
  randomSeed(esp_random());

  runBoot();
  touchBus();                    // garante toque apos o SD
  Serial.printf("[DingoOS] toque XPT2046 %s\n", touchOk ? "OK" : "FALHOU");

  prefs.begin("dingoos", true);
  String saved = prefs.getString("user", "");
  prefs.end();
  lastTouchMs = millis();
  wifiAutoConnect();  // rede salva: pagina web volta sem digitar senha
  openKeyboard(KB_LOGIN, "Dingo OS", saved, false, 12);
  Serial.println("[DingoOS] login fake: digite o nome e toque ENTRAR");
  somBoot();
}

void loop() {
  static bool wasTouched = false;
  static uint32_t touchStartMs = 0;
  static int touchStartX = 0, touchStartY = 0;
  static uint32_t lastClockMs = 0, lastAnimMs = 0, lastSysMs = 0, lastEqMs = 0;
  uint32_t now = millis();

  serialPoll();

  // Player primeiro: le um pedaco do SD e toca (toque entre pedacos)
  playerStep();

  int sx, sy, rx, ry;
  bool touched = readTouch(sx, sy, rx, ry);
  if (touched && !wasTouched) {
    lastRawX = rx; lastRawY = ry;
    touchStartMs = now; touchStartX = sx; touchStartY = sy;
    lastTouchMs = now;
    Serial.printf("[DingoOS] toque raw=%d,%d tela=%d,%d\n", rx, ry, sx, sy);
    bool mines = (!volumeOpen && screen == SCR_DESKTOP && openApp == APP_JOGOS && gameMode == GM_MINES);
    if (!mines) handleTap(sx, sy);
  }
  if (touched && !volumeOpen && screen == SCR_DESKTOP && openApp == APP_JOGOS && gameMode == GM_BREAKOUT) {
    brPaddleX = constrain(sx, WIN_X + 32, WIN_X + WIN_W - 32);
    lastTouchMs = now;
  }
  if (!touched && wasTouched) {
    uint32_t held = now - touchStartMs;
    if (!volumeOpen && screen == SCR_DESKTOP && openApp == APP_JOGOS && gameMode == GM_MINES) {
      lastTouchMs = now;
      minesRelease(touchStartX, touchStartY, held);
    }
  }
  wasTouched = touched;

  wifiLoopCheck();
  webLoopCheck();  // pagina web na porta 80 quando conectado

  if (screen == SCR_DESKTOP && !volumeOpen && !playerPlaying && now - lastTouchMs > 30000)
    startMatrix();
  if (screen == SCR_MATRIX && now - lastAnimMs > 70) {
    lastAnimMs = now;
    stepMatrix();
  }
  if (screen == SCR_DESKTOP && !volumeOpen && openApp == APP_JOGOS && gameMode == GM_BREAKOUT &&
      brRunning && now - brLastMs > 30) {
    brLastMs = now;
    breakoutStep();
  }
  if (screen == SCR_DESKTOP && !volumeOpen && openApp == APP_PLAYER && now - lastEqMs > 160) {
    lastEqMs = now;
    drawPlayerEq();
    // tempo da faixa
    tft.fillRect(WIN_X + 48, WIN_Y + WIN_H - 62 + 54, 150, 16, C_PANEL);
    textL(playerTimeStr().c_str(), WIN_X + 48, WIN_Y + WIN_H - 62 + 54, 2, C_GREY);
  }
  if (screen == SCR_DESKTOP && now - lastSysMs > 500) {
    lastSysMs = now;
    heapHist[heapHistIdx] = ESP.getFreeHeap() / 1024;
    heapHistIdx = (heapHistIdx + 1) % 40;
    if (!volumeOpen && openApp == APP_SISTEMA) drawWindowContent();
    if (!volumeOpen && openApp == APP_WIFI && wifiConnecting) drawWindowContent();
  }
  if (screen == SCR_DESKTOP && now - lastClockMs > 1000) {
    lastClockMs = now;
    if (!startOpen) drawClock();
  }
  delay(5);
}
