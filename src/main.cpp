// Dingo OS v1.4 - desktop retro enxuto para ESP32 CYD (Cheap Yellow Display)
// ESP32 classico, 4MB flash, SEM PSRAM, tela 240x320 (ILI9341), toque XPT2046.
// Uma janela principal por vez, desenho direto com TFT_eSPI (sem framebuffer).
#include <Arduino.h>
#include <TFT_eSPI.h>
#include <SPI.h>
#include <SD.h>
#include <esp_system.h>
#include <XPT2046_Touchscreen.h>

TFT_eSPI tft;

// ---------- Toque XPT2046 (biblioteca, VSPI nos pinos do CYD) ----------
// CLK25 MOSI32 MISO39 CS33 IRQ36. O SD usa o mesmo VSPI em outros pinos
// (18/19/23/5) e e lido no boot, antes de inicializar o toque.
#define T_CLK 25
#define T_MOSI 32
#define T_MISO 39
#define T_CS 33
#define T_IRQ 36
#define RAW_MIN 200
#define RAW_MAX 3800
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(T_CS, T_IRQ);
bool touchOk = false;

static void initTouch() {
  touchSPI.begin(T_CLK, T_MISO, T_MOSI, T_CS);
  touchOk = ts.begin(touchSPI);
  ts.setRotation(0);  // mesma rotacao do display (retrato 240x320)
  Serial.printf("[DingoOS] toque XPT2046 %s\n", touchOk ? "OK" : "FALHOU");
}

// Retorna true se tocado, com coordenadas de tela 240x320.
static bool readTouch(int &sx, int &sy, int &rawX, int &rawY) {
  if (!touchOk || !ts.touched()) return false;
  TS_Point pt = ts.getPoint();
  rawX = pt.x; rawY = pt.y;
  if (pt.z < 20) return false;
  sx = constrain(map(pt.x, RAW_MIN, RAW_MAX, 0, 239), 0, 239);
  sy = constrain(map(pt.y, RAW_MIN, RAW_MAX, 0, 319), 0, 319);
  return true;
}

// ---------- Som chiptune no DAC GPIO26 (caixinha do CYD) ----------
// Tarefa separada com fila de notas: nao trava a interface.
// GPIO26 = DAC2, nao conflita com tela/toque/SD neste firmware.
#define SOM_PIN 26
#define SOM_AMP 28  // volume moderado (0-127 em torno do meio)
struct Nota { uint16_t freq; uint16_t ms; };
static QueueHandle_t somFila = nullptr;
static void somRampaDC(int de, int para, int ms) {
  int passos = ms / 2;
  for (int i = 1; i <= passos; i++) {
    dacWrite(SOM_PIN, de + (para - de) * i / passos);
    delay(2);
  }
}
static void somTask(void*) {
  Nota n;
  dacWrite(SOM_PIN, 0);  // ocioso em zero: sem DC para acoplar ruido/tec
  for (;;) {
    if (xQueueReceive(somFila, &n, portMAX_DELAY) == pdTRUE) {
      if (n.freq == 0) { delay(n.ms); continue; }
      // sobe o nivel DC devagar (sem estalo), toca senoide com envelope
      // de ataque/saida, e volta devagar para zero.
      somRampaDC(0, 128, 40);
      uint32_t totalUs = (uint32_t)n.ms * 1000UL;
      uint32_t passoUs = 1000000UL / ((uint32_t)n.freq * 24);
      uint32_t passos = totalUs / passoUs;
      for (uint32_t i = 0; i < passos; i++) {
        float env = 1.0f;
        uint32_t ataque = passos / 6 + 1;
        if (i < ataque) env = (float)i / ataque;
        else if (i > passos - ataque) env = (float)(passos - i) / ataque;
        float fase = 2.0f * PI * (i % 24) / 24.0f;
        dacWrite(SOM_PIN, 128 + (int)(SOM_AMP * env * sinf(fase)));
        delayMicroseconds(passoUs);
      }
      dacWrite(SOM_PIN, 128);
      // se nao ha proxima nota na fila, desce para zero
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
  if (!somFila) return;
  Nota n{f, ms};
  xQueueSend(somFila, &n, 0);
}
static void somBoot()   { somNota(660,90); somNota(880,90); somNota(1320,160); }
static void somClique() { somNota(1250,45); }
static void somAbrir()  { somNota(880,70); somNota(1320,110); }
static void somFechar() { somNota(660,70); somNota(440,110); }
static void somAcordar(){ somNota(523,80); somNota(784,80); somNota(1046,150); }
static void somPonto()  { somNota(1560,70); somNota(2090,110); }

// ---------- Cores (vermelho/preto do Dingo Blog) ----------
#define C_BG      0x1002  // quase preto avermelhado
#define C_PANEL   0x2104
#define C_RED     0xD926
#define C_RED_LT  0xF9A6
#define C_WHITE   0xFFFF
#define C_GREY    0xB596
#define C_DARK    0x18C3
#define C_PURPLE  0x781F
#define C_GREEN   0x07E0
#define C_ORANGE  0xFD20
#define C_YELLOW  0xFFE0
#define C_BLUE    0x2C7F

// ---------- Apps ----------
enum AppId { APP_NONE = -1, APP_ARQUIVOS, APP_RELOGIO, APP_MUSICA, APP_RADIO,
             APP_PLANILHA, APP_JOGOS, APP_CONFIG, APP_COUNT };
const char* APP_NAMES[APP_COUNT] = {"Arquivos","Relogio","Musica","Radio","Planilha","Jogos","Config"};
const uint16_t APP_COLORS[APP_COUNT] = {C_YELLOW, C_BLUE, C_PURPLE, C_ORANGE, C_GREEN, C_RED_LT, C_GREY};

enum Screen { SCR_BOOT, SCR_DESKTOP, SCR_MATRIX };
Screen screen = SCR_BOOT;
AppId openApp = APP_NONE;
bool startOpen = false;
uint32_t lastTouchMs = 0;
uint32_t bootStartMs = 0;
int lastRawX = 0, lastRawY = 0;

// SD
bool sdOk = false;
String sdFiles[12];
int sdCount = 0;

// Jogo do alvo
int gameScore = 0, gameTX = 120, gameTY = 150;
uint32_t gameNextMs = 0;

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
  // capuz roxo atras
  tft.fillRoundRect(x0 - 3 * scale, y0 - 3 * scale, w + 6 * scale, h + 7 * scale, 4 * scale, C_PURPLE);
  tft.fillTriangle(cx, y0 - 6 * scale, x0 - 2 * scale, y0, x0 + 4 * scale, y0 - scale, C_PURPLE);
  for (int r = 0; r < 10; r++)
    for (int c = 0; c < 14; c++)
      if (SKULL[r][c] == 'X')
        tft.fillRect(x0 + c * scale, y0 + r * scale, scale, scale, bone);
  // olhos roxos brilhantes
  tft.fillCircle(x0 + 3 * scale + scale / 2, y0 + 3 * scale + scale / 2, scale, eye);
  tft.fillCircle(x0 + 10 * scale + scale / 2, y0 + 3 * scale + scale / 2, scale, eye);
  // broche de abobora
  tft.fillCircle(cx, y0 + h + 3 * scale, 2 * scale, C_ORANGE);
}

// ---------- Utilidades de desenho ----------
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

// ---------- Barra de tarefas ----------
static void drawTaskbar() {
  tft.fillRect(0, 286, 240, 34, C_PANEL);
  tft.drawFastHLine(0, 286, 240, C_RED);
  // Botao Iniciar
  tft.fillRoundRect(4, 290, 84, 26, 4, startOpen ? C_RED_LT : C_RED);
  drawSkull(20, 300, 1, C_WHITE, C_PURPLE);
  textL("Iniciar", 34, 295, 2, C_WHITE);
  // Bateria (indicador fixo na v1: CYD nao tem leitura confiavel)
  tft.drawRect(150, 296, 24, 12, C_GREY);
  tft.fillRect(174, 299, 3, 6, C_GREY);
  tft.fillRect(152, 298, 16, 8, C_GREEN);
  // Relogio (tempo ligado)
  tft.fillRect(180, 290, 58, 26, C_PANEL);
  textC(elapsedStr().c_str(), 209, 296, 2, C_WHITE);
}

// ---------- Icones ----------
static void drawAppIcon(AppId app, int cx, int cy) {
  uint16_t col = APP_COLORS[app];
  tft.fillRoundRect(cx - 24, cy - 24, 48, 48, 8, C_PANEL);
  tft.drawRoundRect(cx - 24, cy - 24, 48, 48, 8, col);
  switch (app) {
    case APP_ARQUIVOS: // pasta
      tft.fillRect(cx - 14, cy - 8, 28, 18, col);
      tft.fillRect(cx - 14, cy - 13, 12, 6, col);
      break;
    case APP_RELOGIO:
      tft.drawCircle(cx, cy, 15, col); tft.drawCircle(cx, cy, 14, col);
      tft.drawLine(cx, cy, cx, cy - 10, C_WHITE);
      tft.drawLine(cx, cy, cx + 7, cy + 3, C_WHITE);
      break;
    case APP_MUSICA:
      tft.fillCircle(cx - 7, cy + 9, 6, col);
      tft.fillCircle(cx + 10, cy + 6, 6, col);
      tft.fillRect(cx - 2, cy - 13, 3, 22, col);
      tft.fillRect(cx + 13, cy - 16, 3, 22, col);
      tft.fillRect(cx - 2, cy - 16, 18, 5, col);
      break;
    case APP_RADIO:
      tft.drawCircle(cx, cy + 6, 4, col);
      tft.drawCircle(cx, cy + 6, 10, col);
      tft.drawCircle(cx, cy + 6, 16, col);
      break;
    case APP_PLANILHA:
      tft.drawRect(cx - 15, cy - 14, 30, 28, col);
      tft.drawFastVLine(cx - 5, cy - 14, 28, col);
      tft.drawFastVLine(cx + 5, cy - 14, 28, col);
      tft.drawFastHLine(cx - 15, cy - 5, 30, col);
      tft.drawFastHLine(cx - 15, cy + 5, 30, col);
      break;
    case APP_JOGOS: // controle
      tft.fillRoundRect(cx - 17, cy - 9, 34, 18, 8, col);
      tft.fillRect(cx - 12, cy - 2, 10, 4, C_BG);
      tft.fillRect(cx - 9, cy - 5, 4, 10, C_BG);
      tft.fillCircle(cx + 8, cy - 3, 3, C_BG);
      tft.fillCircle(cx + 13, cy + 3, 3, C_BG);
      break;
    case APP_CONFIG: // engrenagem simples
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
  cy = 58 + (i / 3) * 86;
}

// ---------- Desktop ----------
static void drawDesktop() {
  tft.fillScreen(C_BG);
  // faixa do topo
  tft.fillRect(0, 0, 240, 26, C_DARK);
  textL("Dingo OS", 8, 5, 2, C_RED_LT);
  textC("CYD", 216, 5, 2, C_GREY);
  for (int i = 0; i < APP_COUNT; i++) {
    int cx, cy; iconPos(i, cx, cy);
    drawAppIcon((AppId)i, cx, cy);
  }
  drawTaskbar();
  tft.drawRect(0, 0, 240, 320, C_RED);
}

// ---------- Janela ----------
#define WIN_X 10
#define WIN_Y 34
#define WIN_W 220
#define WIN_H 242
static void drawWindowFrame() {
  tft.fillRoundRect(WIN_X, WIN_Y, WIN_W, WIN_H, 8, C_PANEL);
  tft.drawRoundRect(WIN_X, WIN_Y, WIN_W, WIN_H, 8, C_RED);
  tft.fillRoundRect(WIN_X, WIN_Y, WIN_W, 32, 8, C_RED);
  tft.fillRect(WIN_X, WIN_Y + 20, WIN_W, 12, C_RED);
  textL(APP_NAMES[openApp], WIN_X + 12, WIN_Y + 7, 4, C_WHITE);
  // botao fechar
  tft.fillRoundRect(WIN_X + WIN_W - 40, WIN_Y + 4, 34, 24, 4, C_BG);
  textC("X", WIN_X + WIN_W - 23, WIN_Y + 6, 4, C_WHITE);
}
static void clearWindowBody() {
  tft.fillRect(WIN_X + 2, WIN_Y + 34, WIN_W - 4, WIN_H - 36, C_PANEL);
}

static void drawWindowContent() {
  clearWindowBody();
  int x = WIN_X + 14, y = WIN_Y + 48;
  char buf[64];
  switch (openApp) {
    case APP_ARQUIVOS:
      if (!sdOk) {
        textL("Sem cartao SD", x, y, 4, C_YELLOW);
        textL("Coloque um microSD e", x, y + 36, 2, C_GREY);
        textL("reinicie a placa.", x, y + 54, 2, C_GREY);
      } else if (sdCount == 0) {
        textL("SD vazio", x, y, 4, C_YELLOW);
      } else {
        textL("Arquivos do SD:", x, y, 2, C_GREY);
        for (int i = 0; i < sdCount && i < 9; i++)
          textL(sdFiles[i].c_str(), x, y + 24 + i * 20, 2, C_WHITE);
      }
      break;
    case APP_RELOGIO:
      textC("Tempo ligado", 120, y + 10, 2, C_GREY);
      textC(elapsedStr().c_str(), 120, y + 44, 7, C_WHITE);
      textC("Relogio NTP na v2", 120, y + 110, 2, C_GREY);
      break;
    case APP_MUSICA:
      textL("Tocando (demo v1):", x, y, 2, C_GREY);
      textL("chiptune-do-dingo.mp3", x, y + 24, 2, C_WHITE);
      textL("Player real do SD na v2", x, y + 150, 2, C_GREY);
      break;
    case APP_RADIO:
      textL("Radios (demo v1):", x, y, 2, C_GREY);
      textL("1. Lo-fi Maker FM", x, y + 28, 2, C_WHITE);
      textL("2. Chiptune 24h", x, y + 52, 2, C_WHITE);
      textL("3. Rock de bancada", x, y + 76, 2, C_WHITE);
      textL("Streaming Wi-Fi na v2", x, y + 130, 2, C_GREY);
      break;
    case APP_PLANILHA: {
      textL("Planilha demo", x, y, 2, C_GREY);
      const char* rows[4][3] = {{"Item","Qtd","R$"},{"PLA","2","120"},
                                {"ESP32","3","90"},{"Total","","210"}};
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 3; c++) {
          int cxp = x + c * 64, cyp = y + 28 + r * 30;
          tft.drawRect(cxp, cyp, 64, 30, C_GREY);
          if (r == 0) tft.fillRect(cxp + 1, cyp + 1, 62, 28, C_RED);
          textC(rows[r][c], cxp + 32, cyp + 7, 2, C_WHITE);
        }
      break;
    }
    case APP_JOGOS:
      snprintf(buf, sizeof(buf), "Pontos: %d", gameScore);
      textL(buf, x, y, 4, C_YELLOW);
      textL("Toque no alvo!", x, y + 34, 2, C_GREY);
      tft.fillCircle(gameTX, gameTY, 20, C_RED);
      tft.fillCircle(gameTX, gameTY, 12, C_WHITE);
      tft.fillCircle(gameTX, gameTY, 6, C_RED);
      break;
    case APP_CONFIG:
      snprintf(buf, sizeof(buf), "Chip: ESP32 rev %d", ESP.getChipRevision());
      textL(buf, x, y, 2, C_WHITE);
      snprintf(buf, sizeof(buf), "Flash: %lu MB", (unsigned long)(ESP.getFlashChipSize() / 1048576));
      textL(buf, x, y + 24, 2, C_WHITE);
      snprintf(buf, sizeof(buf), "RAM livre: %lu KB", (unsigned long)(ESP.getFreeHeap() / 1024));
      textL(buf, x, y + 48, 2, C_WHITE);
      snprintf(buf, sizeof(buf), "CPU: %lu MHz", (unsigned long)ESP.getCpuFreqMHz());
      textL(buf, x, y + 72, 2, C_WHITE);
      textL(sdOk ? "SD: OK" : "SD: nao achado", x, y + 96, 2, C_WHITE);
      snprintf(buf, sizeof(buf), "Toque raw: %d,%d", lastRawX, lastRawY);
      textL(buf, x, y + 120, 2, C_GREY);
      textL("Dingo OS v1.4 - CYD", x, y + 150, 2, C_RED_LT);
      break;
    default: break;
  }
}
static void openWindow(AppId app) {
  openApp = app;
  startOpen = false;
  drawDesktop();
  drawWindowFrame();
  drawWindowContent();
  somAbrir();
  Serial.printf("[DingoOS] janela aberta: %s heap=%lu\n", APP_NAMES[app],
                (unsigned long)ESP.getFreeHeap());
}
static void closeWindow() {
  openApp = APP_NONE;
  drawDesktop();
  somFechar();
  Serial.println("[DingoOS] janela fechada");
}

// ---------- Menu Iniciar ----------
static void drawStartMenu() {
  int mx = 0, my = 286 - 196, mw = 176, mh = 196;
  tft.fillRoundRect(mx, my, mw, mh, 6, C_PANEL);
  tft.drawRoundRect(mx, my, mw, mh, 6, C_RED);
  tft.fillRect(mx, my, mw, 40, C_RED);
  drawSkull(mx + 24, my + 18, 1, C_WHITE, C_PURPLE);
  textL("dingo", mx + 44, my + 6, 4, C_WHITE);
  textL("Dingo OS v1.4", mx + 44, my + 26, 2, 0xFDB8);
  for (int i = 0; i < APP_COUNT; i++) {
    int iy = my + 48 + i * 21;
    tft.fillCircle(mx + 16, iy + 7, 6, APP_COLORS[i]);
    textL(APP_NAMES[i], mx + 30, iy, 2, C_WHITE);
  }
}

// ---------- Boot ----------
static void drawBootStep(int pct, const char* msg) {
  tft.fillRect(30, 238, 180, 16, C_DARK);
  tft.drawRect(30, 238, 180, 16, C_RED);
  tft.fillRect(32, 240, (176 * pct) / 100, 12, C_RED);
  tft.fillRect(0, 262, 240, 20, C_BG);
  textC(msg, 120, 262, 2, C_GREY);
}
static void runBoot() {
  tft.fillScreen(C_BG);
  drawSkull(120, 96, 4, C_WHITE, C_PURPLE);
  textC("Dingo OS", 120, 150, 6, C_WHITE);
  textC("desktop retro do CYD", 120, 196, 2, C_RED_LT);
  drawBootStep(15, "Tela 240x320 OK");      delay(500);
  drawBootStep(40, "Toque XPT2046 OK");     delay(500);
  // SD (VSPI: SCK18 MISO19 MOSI23 CS5)
  drawBootStep(65, "Procurando SD...");
  SPIClass sdSPI(VSPI);
  sdSPI.begin(18, 19, 23, 5);
  sdOk = SD.begin(5, sdSPI, 4000000);
  if (sdOk) {
    File root = SD.open("/");
    File f;
    while ((f = root.openNextFile()) && sdCount < 12) {
      sdFiles[sdCount++] = String(f.name());
      f.close();
    }
    root.close();
  }
  Serial.printf("[DingoOS] SD %s, %d arquivos\n", sdOk ? "OK" : "ausente", sdCount);
  drawBootStep(85, sdOk ? "SD OK" : "Sem SD (segue sem)");
  delay(500);
  drawBootStep(100, "Pronto!");
  delay(450);
}

// ---------- Matrix ----------
static void startMatrix() {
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
  tft.setTextFont(2);
  for (int i = 0; i < 24; i++) {
    Drop &d = drops[i];
    char c[2] = {(char)random(33, 127), 0};
    tft.setTextColor(C_GREEN, TFT_BLACK);
    tft.setTextDatum(TL_DATUM);
    tft.drawString(c, d.x, d.y, 2);
    tft.fillRect(d.x, d.y - 42, 9, 14, TFT_BLACK); // apaga rastro
    d.y += d.speed;
    if (d.y > 330) { d.y = random(-60, 0); d.speed = random(4, 12); }
  }
}

// ---------- Toque: acoes ----------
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
  // Menu Iniciar aberto?
  if (startOpen) {
    int mx = 0, my = 286 - 196, mw = 176;
    if (x < mw && y >= my + 48 && y < my + 48 + APP_COUNT * 21) {
      int idx = (y - (my + 48)) / 21;
      openWindow((AppId)idx);
      return;
    }
    startOpen = false;
    drawDesktop();
    if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
    return;
  }
  // Botao Iniciar
  if (y >= 286 && x < 92) {
    startOpen = true;
    drawTaskbar();
    drawStartMenu();
    somClique();
    Serial.println("[DingoOS] menu Iniciar");
    return;
  }
  // Janela aberta
  if (openApp != APP_NONE) {
    if (x >= WIN_X + WIN_W - 44 && x <= WIN_X + WIN_W && y >= WIN_Y && y <= WIN_Y + 36) {
      closeWindow();
      return;
    }
    if (openApp == APP_JOGOS) {
      int dx = x - gameTX, dy = y - gameTY;
      if (dx * dx + dy * dy <= 24 * 24) {
        gameScore++;
        gameTX = random(WIN_X + 34, WIN_X + WIN_W - 34);
        gameTY = random(WIN_Y + 110, WIN_Y + WIN_H - 40);
        drawWindowContent();
        somPonto();
        Serial.printf("[DingoOS] jogo: ponto! total=%d\n", gameScore);
      }
    }
    return;
  }
  // Icones do desktop
  for (int i = 0; i < APP_COUNT; i++) {
    int cx, cy; iconPos(i, cx, cy);
    if (abs(x - cx) <= 38 && abs(y - cy) <= 42) {
      openWindow((AppId)i);
      return;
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
  Serial.println(" Dingo OS v1.4 - ESP32 CYD");
  Serial.printf(" Chip rev %d, flash %lu MB, heap livre %lu\n",
                ESP.getChipRevision(),
                (unsigned long)(ESP.getFlashChipSize() / 1048576),
                (unsigned long)ESP.getFreeHeap());
  Serial.println("======================================");

  somInit();
  tft.init();
  tft.setRotation(0);            // retrato 240x320 (ST7789)
  tft.invertDisplay(false);      // sem inversao: fundo preto, Matrix verde
  tft.fillScreen(C_BG);
  randomSeed(esp_random());

  runBoot();
  initTouch();                   // depois do SD (mesmo VSPI, pinos diferentes)
  screen = SCR_DESKTOP;
  lastTouchMs = millis();
  drawDesktop();
  Serial.println("[DingoOS] desktop pronto. Toque num icone!");
  somBoot();
}

void loop() {
  static bool wasTouched = false;
  static uint32_t lastClockMs = 0, lastAnimMs = 0;
  int sx, sy, rx, ry;
  bool touched = readTouch(sx, sy, rx, ry);
  if (touched && !wasTouched) {
    lastRawX = rx; lastRawY = ry;
    Serial.printf("[DingoOS] toque raw=%d,%d tela=%d,%d\n", rx, ry, sx, sy);
    tft.fillCircle(sx, sy, 7, C_YELLOW);
    tft.drawCircle(sx, sy, 10, C_WHITE);
    handleTap(sx, sy);
  }
  wasTouched = touched;

  uint32_t now = millis();
  if (screen == SCR_DESKTOP && now - lastTouchMs > 30000) startMatrix();

  if (screen == SCR_MATRIX && now - lastAnimMs > 70) {
    lastAnimMs = now;
    stepMatrix();
  }
  if (screen == SCR_DESKTOP && now - lastClockMs > 1000) {
    lastClockMs = now;
    if (!startOpen) {  // so o relogio, sem redesenhar a barra toda
      tft.fillRect(180, 290, 58, 26, C_PANEL);
      textC(elapsedStr().c_str(), 209, 296, 2, C_WHITE);
    }
    if (openApp == APP_RELOGIO) drawWindowContent();
  }
  if (screen == SCR_DESKTOP && openApp == APP_MUSICA && now - lastAnimMs > 130) {
    lastAnimMs = now;
    // espectro demo
    int bx = WIN_X + 24, by = WIN_Y + 150;
    tft.fillRect(bx - 4, by - 62, 180, 64, C_PANEL);
    for (int i = 0; i < 12; i++) {
      int h = random(8, 58);
      tft.fillRect(bx + i * 15, by - h, 11, h, i % 3 ? C_PURPLE : C_RED_LT);
    }
  }
  delay(10);
}
