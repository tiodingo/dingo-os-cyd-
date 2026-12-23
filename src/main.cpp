// Dingo OS v2.0 - desktop retro enxuto para ESP32 CYD (Cheap Yellow Display)
// ESP32 classico, 4MB flash, SEM PSRAM, tela 240x320 ST7789, toque XPT2046.
// v2: boot terminal verde listando os apps um a um (cursor piscando),
// login fake com sessao, Breakout, Campo Minado, calculadora, editor
// salvando no SD, Arquivos navegando pastas, Synth piano, player Dingoamp
// (WAV do SD), Wi-Fi + NTP, pagina web na rede local (porta 80) e
// visualizador de memoria, Clima (link livre de servico de clima
// colado na pagina web), Backup Secreto (ponte de backup pelo
// navegador: upload/download de arquivos em /BACKUP no SD, estilo
// hacker preto/vermelho/verde) e expansao pelo cartao: configuracoes
// legiveis em /DINGOOS/CONFIG.TXT e perfis em /PERFIS/NOME/ (volume,
// nota e recordes), com a NVS como reserva sem cartao. Uma janela por vez.
// DingoScript v1: linguagem de script propria em portugues (interpretador
// em dingo_script.h), editor na tela, exemplos prontos e /SCRIPTS/MEU.DS.
#include <Arduino.h>
#include <TFT_eSPI.h>
#include <SPI.h>
#include <SD.h>
#include <sd_diskio.h>
#include <ff.h>
#include <diskio.h>
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <time.h>
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <XPT2046_Touchscreen.h>
#include "dingo_script.h"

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
bool playerPaused = false;   // volume/mudo sao gerais: sysVolume/sysMuted
// Nivel atual do DAC: mudo/parado tem que ficar em ZERO de verdade.
// DAC parado em 128 (centro) com o redesenho do relogio a cada segundo
// acoplando na caixinha = tec tec, mesmo no mudo (licao da v1).
static volatile int dacAtual = 0;
static void dacSet(int v) {
  dacAtual = constrain(v, 0, 255);
  dacWrite(SOM_PIN, dacAtual);
}
static void somRampaDC(int de, int para, int ms) {
  int passos = ms / 2;
  for (int i = 1; i <= passos; i++) {
    dacSet(de + (para - de) * i / passos);
    delay(2);
  }
}
// Silencio de verdade: rampa suave do nivel atual ate zero e fica em zero.
static void somSilencio(int ms = 40) {
  if (dacAtual != 0) somRampaDC(dacAtual, 0, ms);
  dacSet(0);
}
// Centro (128) so quando vai tocar de verdade e esta audivel.
static void somCentro() {
  if (sysMuted || sysVolume <= 0) { somSilencio(); return; }
  if (dacAtual != 128) somRampaDC(dacAtual, 128, 40);
}
static void somTask(void*) {
  Nota n;
  dacSet(0);
  for (;;) {
    if (xQueueReceive(somFila, &n, portMAX_DELAY) == pdTRUE) {
      if (n.freq == 0 || sysMuted || sysVolume <= 0) {
        somSilencio();  // fila com nota muda nao deixa o DAC em 128
        delay(n.ms);
        continue;
      }
      somCentro();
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
        dacSet(128 + (int)(amp * env * sinf(fase)));
        delayMicroseconds(passoUs);
      }
      if (sysMuted || sysVolume <= 0) somSilencio();
      else {
        dacSet(128);
        if (uxQueueMessagesWaiting(somFila) == 0) somSilencio();
      }
    }
  }
}
static void somInit() {
  dacSet(0);
  somFila = xQueueCreate(24, sizeof(Nota));
  xTaskCreatePinnedToCore(somTask, "som", 2048, nullptr, 1, nullptr, 0);
  Serial.println("[DingoOS] som DAC GPIO26 OK");
}
static void somNota(uint16_t f, uint16_t ms) {
  if (!somFila || playerPlaying || sysMuted || sysVolume <= 0) return;
  Nota n{f, ms};
  xQueueSend(somFila, &n, 0);
}
static void configSaveSoon();
static void profileSaveSoon();
static void salvarVolume() {
  prefs.begin("dingoos", false);
  prefs.putInt("volume", sysVolume);
  prefs.putBool("muted", sysMuted);
  prefs.end();
  configSaveSoon();   // /DINGOOS/CONFIG.TXT, se houver SD
  profileSaveSoon();  // volume proprio do perfil logado
}
static void definirVolume(int volume, bool tirarMudo = true) {
  sysVolume = constrain(volume, 0, 100);
  if (tirarMudo && sysVolume > 0) sysMuted = false;
  if (sysMuted || sysVolume <= 0) somSilencio();
  else if (playerPlaying && !playerPaused) somCentro();
  salvarVolume();
  Serial.printf("[DingoOS] Volume geral %d%%%s\n", sysVolume,
                sysMuted ? " (mudo)" : "");
}
static void alternarMudo() {
  sysMuted = !sysMuted;
  if (sysMuted) somSilencio();
  else if (playerPlaying && !playerPaused) somCentro();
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
             APP_SYNTH, APP_PLAYER, APP_WIFI, APP_SISTEMA, APP_CONFIG,
             APP_CLIMA, APP_LOJA, APP_SCRIPT, APP_COUNT };
const char* APP_NAMES[APP_COUNT] = {"Arquivos","Jogos","Calc","Editor","Synth",
                                    "Player","Wi-Fi","Sistema","Config","Clima",
                                    "Dingo Loja","Script"};
const uint16_t APP_COLORS[APP_COUNT] = {C_YELLOW, C_RED_LT, C_GREEN, C_CYAN,
  C_PURPLE, C_ORANGE, C_BLUE, C_GREEN, C_GREY, C_YELLOW, C_RED, C_GREEN};

enum Screen { SCR_BOOT, SCR_LOGIN, SCR_DESKTOP, SCR_MATRIX, SCR_KEYBOARD };
Screen screen = SCR_BOOT;
Screen screenAntesMatrix = SCR_DESKTOP;  // para onde o toque acorda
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
// Texto medido de verdade: encurta (com ~) ate caber na largura da
// caixa/janela. Usado nos rodapes, para nenhum escrito sair fora.
static String fitTextWidth(String s, int font, int maxW) {
  if (tft.textWidth(s.c_str(), font) <= maxW) return s;
  while (s.length() > 1 && tft.textWidth((s + "~").c_str(), font) > maxW)
    s.remove(s.length() - 1);
  return s + "~";
}
static void textCFit(const char* s, int cx, int y, int font,
                     uint16_t col, int maxW) {
  textC(fitTextWidth(String(s), font, maxW).c_str(), cx, y, font, col);
}
static void textLFit(const char* s, int x, int y, int font,
                     uint16_t col, int maxW) {
  textL(fitTextWidth(String(s), font, maxW).c_str(), x, y, font, col);
}


// ---------- Clima: link livre de servico de clima ----------
// A pessoa escolhe o servico que quiser: cola o link na pagina web,
// ele fica salvo na NVS e a placa busca periodicamente, extraindo
// temperatura e condicao de forma sintetizada. Aceita JSON simples
// (Open-Meteo, wttr.in j1, OpenWeather e afins) e texto simples.
// A busca roda em tarefa separada: nao trava tela, toque nem player.
// O link pode conter chave do servico: nunca vai para a serial.
#define CLIMA_URL_PADRAO "https://api.open-meteo.com/v1/forecast?latitude=-25.817&longitude=-48.533&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m&timezone=America%2FSao_Paulo"
static char climaUrl[384] = "";
static char climaTemp[24] = "";      // ex.: "28.4"
static char climaTempCurta[12] = ""; // ex.: "28C" (cabecalho)
static char climaCond[64] = "";
static char climaLocal[48] = "";
static char climaFonte[80] = "";     // so o dominio, sem chave
static char climaErro[80] = "";
static char climaAtualizado[24] = "";
static int climaUmidade = -1;
static int climaVento = -1;
static volatile bool climaTemDados = false;
static volatile bool climaBuscando = false;
static volatile bool climaDirty = false;
static volatile bool climaFetchSoon = false;
static uint32_t climaUltimaTentativa = 0;

static String asciiFold(const String &in) {
  String out;
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    if (c < 128) { if (c >= 32) out += (char)c; continue; }
    if (c == 0xC2 && i + 1 < in.length() && (uint8_t)in[i + 1] == 0xB0) { i++; continue; } // grau
    if (c == 0xC3 && i + 1 < in.length()) {
      uint8_t d = (uint8_t)in[i + 1]; i++;
      if ((d >= 0xA0 && d <= 0xA5) || (d >= 0x80 && d <= 0x85)) out += 'a';
      else if (d == 0xA7 || d == 0x87) out += 'c';
      else if ((d >= 0xA8 && d <= 0xAB) || (d >= 0x88 && d <= 0x8B)) out += 'e';
      else if ((d >= 0xAC && d <= 0xAF) || (d >= 0x8C && d <= 0x8F)) out += 'i';
      else if (d == 0xB1 || d == 0x91) out += 'n';
      else if ((d >= 0xB2 && d <= 0xB6) || (d >= 0x92 && d <= 0x96)) out += 'o';
      else if ((d >= 0xB9 && d <= 0xBC) || (d >= 0x99 && d <= 0x9C)) out += 'u';
      continue;
    }
    if ((c & 0xE0) == 0xC0) i += 1;
    else if ((c & 0xF0) == 0xE0) i += 2;
    else if ((c & 0xF8) == 0xF0) i += 3;
  }
  out.trim();
  return out;
}

// ---------- Expansao pelo cartao: config + perfis ----------
// O CYD e pequeno, o SD e a expansao: /DINGOOS/CONFIG.TXT guarda as
// configuracoes legiveis (Wi-Fi, sessao, volume e link do clima) e
// cada login ganha /PERFIS/NOME/ com volume, nota e recordes proprios.
// No boot o cartao manda; sem cartao, a NVS continua como reserva e
// tudo segue funcionando. ATENCAO: a senha do Wi-Fi fica LEGIVEL no
// CONFIG.TXT, por escolha do dono (ver README) -- quem pegar o cartao
// le a senha. Ela nunca aparece na tela, na pagina web nem na serial.
extern bool backupOpen;  // definido no Backup Secreto, mais abaixo
static String cfgWifiSsid = "";
static String cfgWifiPass = "";
static bool cfgRuntimeLoaded = false;  // config ja aplicada (SD ou criada)
static bool cfgFromSd = false;         // arquivo ja existia no cartao
static bool cfgCreatedOnSd = false;    // arquivo criado neste boot
static bool cfgDirty = false;          // salvar adiado (upload do cofre)
static bool profileDirty = false;
static bool profilePendingLoad = false;
static bool profileLoaded = false;
static String profileFolder = "";
static String profileDir = "";
static int profileBreakoutRecord = 0;
static int profileMinesWins = 0;
static int profileMinesBestSec = 0;  // 0 = ainda sem vitoria

static String cfgValue(String v) {
  v.trim();
  return v;
}
static bool cfgBoolValue(const String &v) {
  String x = v; x.toLowerCase(); x.trim();
  return x == "1" || x == "true" || x == "sim" || x == "yes";
}
// Escreve via arquivo temporario e renomeia: queda de energia no meio
// nao deixa o CONFIG.TXT/PERFIL.TXT pela metade. Assume sdBus() ativo.
static bool sdWriteTextAtomic(const String &path, const String &content) {
  String tmp = path + ".TMP";
  File f = SD.open(tmp, FILE_WRITE);
  if (!f) return false;
  size_t wrote = f.print(content);
  f.close();
  if (wrote != content.length()) { SD.remove(tmp); return false; }
  if (SD.exists(path) && !SD.remove(path)) { SD.remove(tmp); return false; }
  if (!SD.rename(tmp, path)) { SD.remove(tmp); return false; }
  return true;
}
static String configContent() {
  String c;
  c += "# Dingo OS - configuracoes no cartao SD\n";
  c += "# Edite com cuidado: uma chave=valor por linha.\n";
  c += "# ATENCAO: wifi_senha fica legivel neste arquivo.\n";
  c += "wifi_ssid=" + cfgWifiSsid + "\n";
  c += "wifi_senha=" + cfgWifiPass + "\n";
  c += "sessao=" + userName + "\n";
  c += "volume=" + String(sysVolume) + "\n";
  c += String("mudo=") + (sysMuted ? "1" : "0") + "\n";
  c += "clima_url=" + String(climaUrl) + "\n";
  return c;
}
static bool configSaveNow() {
  if (!sdOk) return false;
  if (backupOpen) { cfgDirty = true; return false; }  // nao briga com o cofre
  sdBus();
  if (!SD.exists("/DINGOOS")) SD.mkdir("/DINGOOS");
  if (!SD.exists("/PERFIS")) SD.mkdir("/PERFIS");
  if (!SD.exists("/SCRIPTS")) SD.mkdir("/SCRIPTS");
  bool ok = sdWriteTextAtomic("/DINGOOS/CONFIG.TXT", configContent());
  touchBus();
  cfgDirty = !ok;
  Serial.printf("[DingoOS] Config SD %s /DINGOOS/CONFIG.TXT\n",
                ok ? "salva" : "FALHOU ao salvar");
  return ok;
}
static void configSaveSoon() {
  if (!sdOk) return;  // sem cartao, a NVS ja guardou
  if (backupOpen) { cfgDirty = true; return; }
  configSaveNow();
}
static String profileSanitizeFolder(const String &name) {
  String folded = asciiFold(name);
  folded.toUpperCase();
  String out;
  bool changed = false;
  for (size_t i = 0; i < folded.length() && out.length() < 12; i++) {
    char c = folded[i];
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
      out += c;
    else if (c == ' ') { out += '_'; changed = true; }
    else changed = true;
  }
  while (out.startsWith("_") || out.startsWith("-")) out.remove(0, 1);
  while (out.endsWith("_") || out.endsWith("-")) out.remove(out.length() - 1);
  if (!out.length()) out = "DINGO";
  if (changed) {  // evita dois nomes diferentes cairem na mesma pasta
    uint16_t h = 5381;
    for (size_t i = 0; i < name.length(); i++) h = h * 33 + (uint8_t)name[i];
    char suffix[8];
    snprintf(suffix, sizeof(suffix), "_%04X", h);
    if (out.length() > 7) out = out.substring(0, 7);
    out += suffix;
  }
  return out;
}
static String profileNotePath() {
  return profileDir.length() ? profileDir + "/NOTA.TXT" : String("/NOTAS/NOTA.TXT");
}
static String profileContent() {
  String c;
  c += "# Dingo OS - perfil no cartao SD\n";
  c += "nome=" + userName + "\n";
  c += "volume=" + String(sysVolume) + "\n";
  c += String("mudo=") + (sysMuted ? "1" : "0") + "\n";
  c += "recorde_breakout=" + String(profileBreakoutRecord) + "\n";
  c += "vitorias_campo_minado=" + String(profileMinesWins) + "\n";
  c += "melhor_tempo_campo_minado_s=" + String(profileMinesBestSec) + "\n";
  return c;
}
static bool profileSaveNow() {
  if (!sdOk || !profileDir.length()) return false;
  if (backupOpen) { profileDirty = true; return false; }
  sdBus();
  if (!SD.exists("/PERFIS")) SD.mkdir("/PERFIS");
  if (!SD.exists(profileDir)) SD.mkdir(profileDir);
  bool ok = sdWriteTextAtomic(profileDir + "/PERFIL.TXT", profileContent());
  touchBus();
  profileDirty = !ok;
  Serial.printf("[DingoOS] Perfil SD %s %s/PERFIL.TXT recordeBreakout=%d vitoriasMines=%d melhorMines=%ds\n",
                ok ? "salvo" : "FALHOU ao salvar", profileDir.c_str(),
                profileBreakoutRecord, profileMinesWins, profileMinesBestSec);
  return ok;
}
static void profileSaveSoon() {
  if (!sdOk || !profileDir.length()) return;
  if (backupOpen) { profileDirty = true; return; }
  profileSaveNow();
}
// Login le o perfil do cartao: cria a pastinha na primeira vez e
// aplica volume/mudo e recordes daquele nome.
static bool profileLoadForUser(const String &name) {
  profileFolder = profileSanitizeFolder(name);
  profileDir = "/PERFIS/" + profileFolder;
  profileLoaded = false;
  profileBreakoutRecord = 0;
  profileMinesWins = 0;
  profileMinesBestSec = 0;
  if (!sdOk) {
    Serial.printf("[DingoOS] Perfil %s sem SD: usando reserva NVS\n", profileDir.c_str());
    return false;
  }
  if (backupOpen) {  // nao rouba o barramento do upload do cofre
    profilePendingLoad = true;
    Serial.println("[DingoOS] Perfil adiado: Backup Secreto usando o SD");
    return false;
  }
  bool existed = false;
  int profVolume = sysVolume;
  bool profMuted = sysMuted;
  sdBus();
  if (!SD.exists("/PERFIS")) SD.mkdir("/PERFIS");
  if (!SD.exists(profileDir)) SD.mkdir(profileDir);
  File f = SD.open(profileDir + "/PERFIL.TXT");
  if (f) {
    existed = true;
    while (f.available()) {
      String line = f.readStringUntil('\n');
      line.trim();
      int eq = line.indexOf('=');
      if (eq <= 0 || line.startsWith("#")) continue;
      String key = line.substring(0, eq); key.trim(); key.toLowerCase();
      String val = cfgValue(line.substring(eq + 1));
      if (key == "volume") profVolume = constrain(val.toInt(), 0, 100);
      else if (key == "mudo") profMuted = cfgBoolValue(val);
      else if (key == "recorde_breakout") profileBreakoutRecord = max(0, (int)val.toInt());
      else if (key == "vitorias_campo_minado") profileMinesWins = max(0, (int)val.toInt());
      else if (key == "melhor_tempo_campo_minado_s") profileMinesBestSec = max(0, (int)val.toInt());
    }
    f.close();
  }
  if (!SD.exists(profileDir + "/NOTA.TXT")) {
    File note = SD.open(profileDir + "/NOTA.TXT", FILE_WRITE);
    if (note) note.close();
  }
  touchBus();
  sysVolume = profVolume;
  sysMuted = profMuted;
  prefs.begin("dingoos", false);
  prefs.putInt("volume", sysVolume);
  prefs.putBool("muted", sysMuted);
  prefs.end();
  profileLoaded = true;
  Serial.printf("[DingoOS] Perfil SD %s %s volume=%d%%%s recordeBreakout=%d vitoriasMines=%d melhorMines=%ds\n",
                existed ? "lido" : "criado", profileDir.c_str(), sysVolume,
                sysMuted ? " MUDO" : "", profileBreakoutRecord,
                profileMinesWins, profileMinesBestSec);
  if (!existed) profileSaveNow();
  configSaveSoon();  // sessao/volume atuais tambem no CONFIG.TXT
  return true;
}
static void configSyncNvs() {
  prefs.begin("dingoos", false);
  prefs.putString("wifiSsid", cfgWifiSsid);
  prefs.putString("wifiPass", cfgWifiPass);
  if (userName.length()) prefs.putString("user", userName);
  prefs.putInt("volume", sysVolume);
  prefs.putBool("muted", sysMuted);
  prefs.putString("climaUrl", String(climaUrl));
  prefs.end();
}
// Boot: com cartao, /DINGOOS/CONFIG.TXT manda e sincroniza a NVS.
// Sem arquivo, cria a partir da NVS. Sem cartao, nao mexe em nada.
static bool configLoadFromSd() {
  cfgFromSd = false;
  cfgCreatedOnSd = false;
  if (!sdOk) {
    cfgRuntimeLoaded = false;
    Serial.println("[DingoOS] Config sem SD: usando reserva NVS");
    return false;
  }
  // Base = NVS (reserva); o arquivo do cartao sobrescreve o que tiver.
  prefs.begin("dingoos", true);
  cfgWifiSsid = prefs.getString("wifiSsid", "");
  cfgWifiPass = prefs.getString("wifiPass", "");
  String nvsUser = prefs.getString("user", "");
  if (!userName.length()) userName = nvsUser;
  sysVolume = constrain(prefs.getInt("volume", SOM_VOLUME_PADRAO), 0, 100);
  sysMuted = prefs.getBool("muted", false);
  String nvsClima = prefs.isKey("climaUrl") ? prefs.getString("climaUrl", "")
                                            : String(CLIMA_URL_PADRAO);
  prefs.end();
  snprintf(climaUrl, sizeof(climaUrl), "%s", nvsClima.c_str());

  int recognized = 0;
  sdBus();
  if (!SD.exists("/DINGOOS")) SD.mkdir("/DINGOOS");
  if (!SD.exists("/PERFIS")) SD.mkdir("/PERFIS");
  File f = SD.open("/DINGOOS/CONFIG.TXT");
  if (f) {
    while (f.available()) {
      String line = f.readStringUntil('\n');
      line.trim();
      int eq = line.indexOf('=');
      if (eq <= 0 || line.startsWith("#")) continue;
      String key = line.substring(0, eq); key.trim(); key.toLowerCase();
      String val = cfgValue(line.substring(eq + 1));
      if (key == "wifi_ssid") { cfgWifiSsid = val; recognized++; }
      else if (key == "wifi_senha" || key == "wifi_pass") { cfgWifiPass = val; recognized++; }
      else if (key == "sessao" || key == "usuario") { if (val.length()) userName = val.substring(0, 12); recognized++; }
      else if (key == "volume") { sysVolume = constrain(val.toInt(), 0, 100); recognized++; }
      else if (key == "mudo") { sysMuted = cfgBoolValue(val); recognized++; }
      else if (key == "clima_url") {
        if (val.length() < sizeof(climaUrl))
          snprintf(climaUrl, sizeof(climaUrl), "%s", val.c_str());
        recognized++;
      }
    }
    f.close();
  }
  touchBus();
  cfgRuntimeLoaded = true;
  if (recognized > 0) {
    cfgFromSd = true;
    configSyncNvs();
    Serial.printf("[DingoOS] Config SD lida /DINGOOS/CONFIG.TXT rede=%s sessao=%s volume=%d%%%s clima=%s\n",
                  cfgWifiSsid.length() ? cfgWifiSsid.c_str() : "(sem rede)",
                  userName.length() ? userName.c_str() : "(sem sessao)",
                  sysVolume, sysMuted ? " MUDO" : "",
                  climaUrl[0] ? "link salvo" : "desativado");
    return true;
  }
  cfgCreatedOnSd = configSaveNow();
  configSyncNvs();
  Serial.printf("[DingoOS] Config SD %s /DINGOOS/CONFIG.TXT a partir da NVS rede=%s sessao=%s volume=%d%%\n",
                cfgCreatedOnSd ? "criada" : "FALHOU ao criar",
                cfgWifiSsid.length() ? cfgWifiSsid.c_str() : "(sem rede)",
                userName.length() ? userName.c_str() : "(sem sessao)", sysVolume);
  return cfgCreatedOnSd;
}
// Salva o que ficou adiado quando o Backup Secreto libera o SD.
static void sdConfigFlush() {
  if (backupOpen) return;
  if (profilePendingLoad) {
    profilePendingLoad = false;
    profileLoadForUser(userName);
  }
  if (cfgDirty) configSaveNow();
  if (profileDirty) profileSaveNow();
}

static void climaLoad() {
  if (cfgRuntimeLoaded) {  // link ja veio do CONFIG.TXT (ou foi criado dele)
    Serial.printf("[DingoOS] Clima link %s\n",
                  climaUrl[0] ? "salvo na config SD" : "desativado na config SD");
    return;
  }
  prefs.begin("dingoos", true);
  String u = prefs.isKey("climaUrl") ? prefs.getString("climaUrl", "")
                                     : String(CLIMA_URL_PADRAO);
  prefs.end();
  snprintf(climaUrl, sizeof(climaUrl), "%s", u.c_str());
  Serial.printf("[DingoOS] Clima link %s\n", climaUrl[0] ? "salvo na NVS" : "desativado");
}
static void climaSave(const String &u) {
  snprintf(climaUrl, sizeof(climaUrl), "%s", u.c_str());
  prefs.begin("dingoos", false);
  prefs.putString("climaUrl", u);
  prefs.end();
  configSaveSoon();  // link novo tambem no /DINGOOS/CONFIG.TXT
}
static String climaHost(const String &url) {
  int a = url.indexOf("://");
  if (a < 0) return "";
  int b = url.indexOf('/', a + 3);
  String h = b < 0 ? url.substring(a + 3) : url.substring(a + 3, b);
  int at = h.lastIndexOf('@');
  if (at >= 0) h = h.substring(at + 1);
  return h;
}
// Busca sem ligar para maiusculas, sem copiar o corpo inteiro
// (heap apertado sem PSRAM: nada de copia minuscula de 30 KB).
static int climaFindCI(const String &s, const char* needle, int from) {
  int n = strlen(needle);
  for (int i = from; i + n <= (int)s.length(); i++) {
    int j = 0;
    while (j < n && tolower((uint8_t)s[i + j]) == tolower((uint8_t)needle[j])) j++;
    if (j == n) return i;
  }
  return -1;
}
// Acha "chave" a partir de 'from'; devolve posicao apos ':' ou -1/-2.
// Repete a busca porque servicos como o Open-Meteo listam as
// unidades antes dos valores.
static int climaKeyPos(const String &s, const char* key, int from) {
  String k = String("\"") + key + "\"";
  int i = climaFindCI(s, k.c_str(), from);
  if (i < 0) return -1;
  int colon = s.indexOf(':', i + k.length());
  if (colon < 0 || colon > i + (int)k.length() + 4) return -2;
  return colon + 1;
}
static bool climaNum(const String &s, const char* const* keys, int n, float &out) {
  for (int i = 0; i < n; i++) {
    int from = 0;
    while (true) {
      int pos = climaKeyPos(s, keys[i], from);
      if (pos == -1) break;
      if (pos == -2) { from++; continue; }
      from = pos;
      int q = pos;
      while (q < (int)s.length() && (s[q] == ' ' || s[q] == '"')) q++;
      if (q >= (int)s.length()) break;
      char c = s[q];
      if (!(c == '-' || (c >= '0' && c <= '9'))) continue;
      out = strtof(s.c_str() + q, nullptr);
      return true;
    }
  }
  return false;
}
static bool climaStrFrom(const String &s, const char* const* keys, int n,
                         String &out, int from0) {
  for (int i = 0; i < n; i++) {
    int from = from0;
    while (true) {
      int pos = climaKeyPos(s, keys[i], from);
      if (pos == -1) break;
      if (pos == -2) { from++; continue; }
      from = pos;
      int q = pos;
      while (q < (int)s.length() && s[q] == ' ') q++;
      if (q >= (int)s.length() || s[q] != '"') continue;
      out = "";
      for (int j = q + 1; j < (int)s.length() && out.length() < 80; j++) {
        if (s[j] == '\\' && j + 1 < (int)s.length()) { out += s[j + 1]; j++; continue; }
        if (s[j] == '"') break;
        out += s[j];
      }
      out = asciiFold(out);
      if (out.length()) return true;
    }
  }
  return false;
}
static bool climaStr(const String &s, const char* const* keys, int n, String &out) {
  return climaStrFrom(s, keys, n, out, 0);
}
static const char* climaWmo(int code) {
  if (code == 0) return "ceu limpo";
  if (code == 1) return "quase limpo";
  if (code == 2) return "parcialmente nublado";
  if (code == 3) return "nublado";
  if (code == 45 || code == 48) return "nevoeiro";
  if (code >= 51 && code <= 57) return "garoa";
  if (code >= 61 && code <= 67) return "chuva";
  if (code >= 71 && code <= 77) return "neve";
  if (code >= 80 && code <= 82) return "pancadas de chuva";
  if (code >= 95 && code <= 99) return "tempestade";
  return "";
}
// Texto simples: numero seguido de grau/C/graus + palavra de condicao
static bool climaTexto(const String &s, float &temp, String &cond) {
  bool achou = false;
  for (int i = 0; i < (int)s.length() && !achou; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c == '-' && i + 1 < (int)s.length() &&
          s[i + 1] >= '0' && s[i + 1] <= '9'))) continue;
    if (i > 0 && ((s[i - 1] >= '0' && s[i - 1] <= '9') || s[i - 1] == '.')) continue;
    char* end = nullptr;
    float v = strtof(s.c_str() + i, &end);
    if (!end || v < -30 || v > 60) continue;
    String depois = s.substring(end - s.c_str(), (end - s.c_str()) + 10);
    depois.toLowerCase();
    if (depois.indexOf("\xC2\xB0") >= 0 || depois.startsWith("c ") ||
        depois.startsWith("c\n") || depois.indexOf("graus") >= 0 ||
        depois.indexOf("celsius") >= 0) { temp = v; achou = true; }
  }
  const char* palavras[][2] = {
    {"tempestade","tempestade"},{"thunder","tempestade"},{"chuva","chuva"},
    {"rain","chuva"},{"garoa","garoa"},{"drizzle","garoa"},
    {"nevoeiro","nevoeiro"},{"fog","nevoeiro"},{"nublado","nublado"},
    {"cloud","nublado"},{"overcast","nublado"},{"ensolarado","ensolarado"},
    {"sunny","ensolarado"},{"ceu limpo","ceu limpo"},{"clear","ceu limpo"},
    {"sol","sol"},{"neve","neve"},{"snow","neve"}};
  for (auto &par : palavras)
    if (climaFindCI(s, par[0], 0) >= 0) { cond = par[1]; break; }
  return achou;
}
static void climaParse(const String &body, const String &url) {
  float temp = 0, v = 0;
  const char* tempKeys[] = {"temperature_2m","temp_c","temperature","temp",
                            "temperatura","current_temperature","tempC"};
  bool ok = climaNum(body, tempKeys, 7, temp) && temp > -60 && temp < 70;
  String cond = "", local = "";
  const char* condKeys[] = {"weatherDesc","condition","description","descricao",
                            "condicao","weather_description","summary","text"};
  climaStr(body, condKeys, 8, cond);
  if (!cond.length()) {  // wttr.in: "weatherDesc":[{"value":"Light drizzle"}]
    int wd = climaFindCI(body, "weatherdesc", 0);
    if (wd >= 0) {
      const char* valueKey[] = {"value"};
      climaStrFrom(body, valueKey, 1, cond, wd);
    }
  }
  if (cond.length()) {  // sintetiza/traduz a condicao quando da
    String condPt = ""; float dummy = 0;
    climaTexto(cond, dummy, condPt);
    if (condPt.length()) cond = condPt;
  }
  if (!cond.length()) {
    const char* codeKeys[] = {"weather_code","weathercode","weatherCode"};
    if (climaNum(body, codeKeys, 3, v)) cond = climaWmo((int)v);
  }
  if (!ok) ok = climaTexto(body, temp, cond);
  else if (!cond.length()) { float t2; climaTexto(body, t2, cond); }
  if (!ok) {
    snprintf(climaErro, sizeof(climaErro), "nao achei temperatura nesse link");
    Serial.println("[DingoOS] Clima: temperatura nao encontrada na resposta");
    return;
  }
  const char* humKeys[] = {"relative_humidity_2m","humidity","umidade"};
  climaUmidade = climaNum(body, humKeys, 3, v) ? (int)(v + 0.5f) : -1;
  const char* windKeys[] = {"wind_speed_10m","wind_kph","windspeedKmph","vento","wind_speed"};
  climaVento = climaNum(body, windKeys, 5, v) ? (int)(v + 0.5f) : -1;
  const char* localKeys[] = {"city","cidade","name","location_name"};
  climaStr(body, localKeys, 4, local);
  if (!local.length()) {  // wttr.in: "areaName":[{"value":"Matinhos"}]
    int an = climaFindCI(body, "areaname", 0);
    if (an >= 0) {
      const char* valueKey[] = {"value"};
      climaStrFrom(body, valueKey, 1, local, an);
    }
  }
  if (!local.length())
    local = (url.indexOf("open-meteo") >= 0) ? "Matinhos" : climaHost(url);
  snprintf(climaTemp, sizeof(climaTemp), "%.1f", temp);
  snprintf(climaTempCurta, sizeof(climaTempCurta), "%dC", (int)lroundf(temp));
  snprintf(climaCond, sizeof(climaCond), "%s",
           cond.length() ? cond.c_str() : "sem descricao");
  snprintf(climaLocal, sizeof(climaLocal), "%s", local.c_str());
  snprintf(climaFonte, sizeof(climaFonte), "%s", climaHost(url).c_str());
  snprintf(climaAtualizado, sizeof(climaAtualizado), "%s", clockStr().c_str());
  climaErro[0] = 0;
  climaTemDados = true;
  Serial.printf("[DingoOS] Clima %sC %s (%s)\n", climaTemp, climaCond, climaFonte);
}
static void climaTask(void*) {
  String url = String(climaUrl);
  climaUltimaTentativa = millis();
  HTTPClient http;
  http.setTimeout(8000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  bool https = url.startsWith("https://");
  WiFiClient plain;
  WiFiClientSecure secure;
  secure.setInsecure();  // sem validar certificado: servico escolhido pela pessoa
  bool begun = https ? http.begin(secure, url) : http.begin(plain, url);
  if (!begun) {
    snprintf(climaErro, sizeof(climaErro), "link invalido");
  } else {
    http.addHeader("User-Agent", "DingoOS/2.0 (ESP32 CYD)");
    http.addHeader("Accept", "application/json, text/plain, */*");
    int code = http.GET();
    if (code != 200) {
      snprintf(climaErro, sizeof(climaErro), "servico respondeu HTTP %d", code);
      Serial.printf("[DingoOS] Clima HTTP %d\n", code);
    } else if (http.getSize() > 65536) {
      snprintf(climaErro, sizeof(climaErro), "resposta grande demais: use JSON/texto");
      Serial.println("[DingoOS] Clima resposta grande demais");
    } else {
      String body = http.getString();
      if (body.length() > 24576) body = body.substring(0, 24576);
      climaParse(body, url);
    }
    http.end();
  }
  climaBuscando = false;
  climaDirty = true;
  vTaskDelete(nullptr);
}
static bool climaRequestFetch() {
  if (climaBuscando || !climaUrl[0]) return false;
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(climaErro, sizeof(climaErro), "sem Wi-Fi conectado");
    climaDirty = true;
    return false;
  }
  climaBuscando = true;
  climaDirty = true;
  return xTaskCreatePinnedToCore(climaTask, "clima", 12288, nullptr, 1,
                                 nullptr, 0) == pdPASS;
}
static void climaLoopCheck() {
  if (!climaUrl[0] || climaBuscando) return;
  if (WiFi.status() != WL_CONNECTED) return;
  bool venceu = climaUltimaTentativa == 0 ||
                millis() - climaUltimaTentativa > 15UL * 60UL * 1000UL;
  if ((climaFetchSoon || venceu) && !playerPlaying) {
    climaFetchSoon = false;
    climaRequestFetch();
  }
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
// Grade do desktop: 3 colunas x 4 linhas entre o cabecalho (26 px)
// e a barra de tarefas (286 px). Cada linha tem 64 px: caixa de
// 40 px, nome logo abaixo e respiro antes da proxima linha. Assim
// nenhum icone cobre o nome do aplicativo da linha anterior.
#define DESKTOP_ICON_SIZE 40
#define DESKTOP_ROW_H 64
static void drawAppIcon(AppId app, int cx, int cy) {
  uint16_t col = APP_COLORS[app];
  tft.fillRoundRect(cx - 20, cy - 20, DESKTOP_ICON_SIZE,
                    DESKTOP_ICON_SIZE, 7, C_PANEL);
  tft.drawRoundRect(cx - 20, cy - 20, DESKTOP_ICON_SIZE,
                    DESKTOP_ICON_SIZE, 7, col);
  switch (app) {
    case APP_ARQUIVOS:
      tft.fillRect(cx - 12, cy - 6, 24, 16, col);
      tft.fillRect(cx - 12, cy - 11, 10, 5, col);
      break;
    case APP_JOGOS:
      tft.fillRoundRect(cx - 15, cy - 8, 30, 16, 7, col);
      tft.fillRect(cx - 11, cy - 2, 9, 4, C_BG);
      tft.fillRect(cx - 8, cy - 5, 4, 10, C_BG);
      tft.fillCircle(cx + 7, cy - 3, 2, C_BG);
      tft.fillCircle(cx + 11, cy + 3, 2, C_BG);
      break;
    case APP_CALC:
      tft.drawRect(cx - 11, cy - 14, 22, 28, col);
      tft.fillRect(cx - 8, cy - 11, 16, 7, C_GREEN_D);
      for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
          tft.fillRect(cx - 8 + c * 6, cy + r * 5, 4, 3, col);
      break;
    case APP_EDITOR:
      tft.fillRect(cx - 10, cy - 14, 20, 28, C_WHITE);
      for (int i = 0; i < 4; i++)
        tft.drawFastHLine(cx - 7, cy - 8 + i * 6, 14, C_GREY);
      tft.drawLine(cx + 3, cy + 12, cx + 12, cy + 3, col);
      tft.drawLine(cx + 4, cy + 12, cx + 13, cy + 3, col);
      break;
    case APP_SYNTH:
      for (int i = 0; i < 4; i++) {
        tft.fillRect(cx - 14 + i * 7, cy - 12, 6, 24, C_WHITE);
        tft.drawRect(cx - 14 + i * 7, cy - 12, 6, 24, C_GREY);
      }
      for (int i = 0; i < 3; i++)
        tft.fillRect(cx - 10 + i * 7, cy - 12, 4, 14, TFT_BLACK);
      break;
    case APP_PLAYER:
      tft.fillCircle(cx, cy, 13, col);
      tft.fillCircle(cx, cy, 5, C_PANEL);
      tft.fillTriangle(cx - 3, cy - 5, cx - 3, cy + 5, cx + 6, cy, C_WHITE);
      break;
    case APP_WIFI:
      // No TFT_eSPI, 0 grau fica as 6h e 180 graus as 12h. O leque
      // vai de 132 a 228 graus, centrado no topo (180), com centro
      // dos arcos em cy+6 e raio maximo de 15 px. Coordenadas na
      // caixa de 40x40 (cx-20..cx+19, cy-20..cy+19): topo em cy-9,
      // laterais ate cx+-12 e ponto ate cy+9. Sobram 11 px acima e
      // abaixo, 8 px dos lados e 12 px ate o nome em cy+21.
      tft.fillCircle(cx, cy + 6, 3, col);
      for (int r = 7; r <= 15; r += 4)
        tft.drawArc(cx, cy + 6, r, r - 2, 132, 228, col, C_PANEL);
      break;
    case APP_SISTEMA:
      tft.drawRect(cx - 14, cy - 7, 28, 14, col);
      for (int i = 0; i < 5; i++)
        tft.fillRect(cx - 12 + i * 5, cy - 5, 3, 10, i < 3 ? C_GREEN : C_DARK);
      tft.fillRect(cx + 14, cy - 2, 2, 4, col);
      break;
    case APP_CLIMA:
      tft.fillCircle(cx - 6, cy - 7, 7, C_YELLOW);
      for (int i = 0; i < 8; i++) {
        float a = i * PI / 4;
        tft.drawLine(cx - 6 + cos(a) * 9, cy - 7 + sin(a) * 9,
                     cx - 6 + cos(a) * 11, cy - 7 + sin(a) * 11, C_YELLOW);
      }
      tft.fillCircle(cx + 3, cy + 7, 8, C_WHITE);
      tft.fillCircle(cx + 11, cy + 9, 6, C_WHITE);
      tft.fillRect(cx - 5, cy + 7, 22, 8, C_WHITE);
      break;
    case APP_CONFIG:
      tft.fillCircle(cx, cy, 11, col);
      tft.fillCircle(cx, cy, 5, C_PANEL);
      for (int i = 0; i < 6; i++) {
        float a = i * PI / 3;
        tft.fillCircle(cx + cos(a) * 13, cy + sin(a) * 13, 3, col);
      }
      break;
    case APP_LOJA:
      // lojinha: toldo listrado vermelho/branco, corpo e porta
      for (int i = 0; i < 4; i++)
        tft.fillRect(cx - 14 + i * 7, cy - 13, 7, 7,
                     i % 2 ? C_WHITE : col);
      tft.fillRect(cx - 11, cy - 6, 22, 19, C_WHITE);
      tft.fillRect(cx - 4, cy + 1, 8, 12, col);
      tft.fillCircle(cx + 2, cy + 7, 1, C_WHITE);
      break;
    case APP_SCRIPT:
      // terminalzinho verde com ">_" do DingoScript
      tft.fillRect(cx - 14, cy - 11, 28, 22, TFT_BLACK);
      tft.drawRect(cx - 14, cy - 11, 28, 22, col);
      textL(">_", cx - 10, cy - 7, 2, col);
      break;
    default: break;
  }
  // Nome comecando 1 px abaixo da caixa; a fonte 2 ocupa cerca de
  // 16 px e ainda sobram 7 px ate o icone da linha seguinte.
  textC(APP_NAMES[app], cx, cy + 21, 2, C_WHITE);
}
static void iconPos(int i, int &cx, int &cy) {
  cx = 40 + (i % 3) * 80;
  cy = 48 + (i / 3) * DESKTOP_ROW_H;
}
static void drawDesktop() {
  tft.fillScreen(C_BG);
  tft.fillRect(0, 0, 240, 26, C_DARK);
  textL("Dingo OS v2", 8, 5, 2, C_RED_LT);
  String st = String(sdOk ? "SD OK" : "sem SD");
  if (WiFi.status() == WL_CONNECTED) st += "  Wi-Fi";
  if (climaTemDados) { st += "  "; st += climaTempCurta; }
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

// ---------- Teclado na tela (login, editor, senha Wi-Fi, DingoScript) ----------
enum KbPurpose { KB_LOGIN, KB_EDITOR, KB_WIFI, KB_SCRIPT };
KbPurpose kbPurpose = KB_LOGIN;
String kbText = "";
String kbTitle = "";
bool kbMasked = false;
bool kbSymbols = false;  // pagina de simbolos do editor DingoScript
int kbMax = 12;
const char* KB_ROWS[4] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM.,!"};
const char* KB_SYMBOL_ROWS[3] = {"=+*/%()<>:",";_#@$&?|^~","[]{}'\"\\!,."};
static const char* kbRow(int r) {
  if (kbPurpose == KB_SCRIPT && kbSymbols && r < 3) return KB_SYMBOL_ROWS[r];
  return KB_ROWS[r];
}
#define KB_Y 140
#define KB_KEY_W 22
#define KB_KEY_H 24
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
  } else if (kbPurpose == KB_SCRIPT) {
    // ultimas 3 linhas do script, respeitando as quebras de linha
    String linhas[3] = {"", "", ""};
    int atual = 0;
    for (size_t i = 0; i < kbText.length(); i++) {
      if (kbText[i] == '\n') {
        atual++;
        if (atual > 2) { linhas[0] = linhas[1]; linhas[1] = linhas[2]; atual = 2; }
        linhas[atual] = "";
      } else if (linhas[atual].length() < 26) {
        linhas[atual] += kbText[i];
      }
    }
    for (int i = 0; i < 3; i++)
      textL(linhas[i].c_str(), 16, 96 + i * 13, 2,
            i == atual ? C_GREEN : C_GREY);
    // cursor no fim da linha atual
    int cx = 16 + tft.textWidth(linhas[atual].c_str(), 2) + 2;
    if (cx < 224) tft.fillRect(cx, 98 + atual * 13, 7, 10, C_GREEN);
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
  } else if (kbPurpose == KB_SCRIPT) {
    textC("DingoScript - um comando por linha", 120, 44, 2, C_GREY);
    textC("LINHA quebra, SIMB mostra simbolos", 120, 62, 2, C_GREY);
  } else if (kbPurpose == KB_WIFI) {
    textC("senha da rede (toque OK)", 120, 44, 2, C_GREY);
  } else {
    textC("quem vai usar?", 120, 84, 2, C_GREY);
  }
  drawKbInput();
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 10; c++) {
      int x = 2 + c * (KB_KEY_W + 2), y = KB_Y + r * (KB_KEY_H + 2);
      tft.fillRoundRect(x, y, KB_KEY_W, KB_KEY_H, 4, C_PANEL);
      tft.drawRoundRect(x, y, KB_KEY_W, KB_KEY_H, 4, C_GREY);
      char s[2] = {kbRow(r)[c], 0};
      textC(s, x + KB_KEY_W / 2, y + 4, 2, C_WHITE);
    }
  }
  int by = KB_Y + 4 * (KB_KEY_H + 2) + 2;
  if (kbPurpose == KB_SCRIPT) {
    // SIMB/ABC | ESPACO | APAGAR | LINHA
    tft.fillRoundRect(2, by, 44, 28, 4, C_PANEL);
    tft.drawRoundRect(2, by, 44, 28, 4, C_CYAN);
    textC(kbSymbols ? "ABC" : "SIMB", 24, by + 6, 2, C_CYAN);
    tft.fillRoundRect(50, by, 56, 28, 4, C_PANEL);
    tft.drawRoundRect(50, by, 56, 28, 4, C_GREY);
    textC("ESPACO", 78, by + 6, 2, C_WHITE);
    tft.fillRoundRect(110, by, 58, 28, 4, C_PANEL);
    tft.drawRoundRect(110, by, 58, 28, 4, C_ORANGE);
    textC("APAGAR", 139, by + 6, 2, C_ORANGE);
    tft.fillRoundRect(172, by, 66, 28, 4, C_RED);
    textC("LINHA", 205, by + 6, 2, C_WHITE);
    // RODAR | SALVAR | VOLTAR
    tft.fillRoundRect(2, by + 32, 76, 28, 4, C_GREEN_D);
    textC("RODAR", 40, by + 38, 2, C_WHITE);
    tft.fillRoundRect(82, by + 32, 76, 28, 4, C_PANEL);
    tft.drawRoundRect(82, by + 32, 76, 28, 4, C_GREY);
    textC("SALVAR", 120, by + 38, 2, C_WHITE);
    tft.fillRoundRect(162, by + 32, 76, 28, 4, C_PANEL);
    tft.drawRoundRect(162, by + 32, 76, 28, 4, C_GREY);
    textC("VOLTAR", 200, by + 38, 2, C_WHITE);
  } else {
    // ESPACO | APAGAR | OK
    tft.fillRoundRect(2, by, 92, 28, 4, C_PANEL);
    tft.drawRoundRect(2, by, 92, 28, 4, C_GREY);
    textC("ESPACO", 48, by + 6, 2, C_WHITE);
    tft.fillRoundRect(98, by, 66, 28, 4, C_PANEL);
    tft.drawRoundRect(98, by, 66, 28, 4, C_ORANGE);
    textC("APAGAR", 131, by + 6, 2, C_ORANGE);
    tft.fillRoundRect(168, by, 70, 28, 4, C_RED);
    textC(kbPurpose == KB_LOGIN ? "ENTRAR" : "OK", 203, by + 6, 2, C_WHITE);
  }
  if (kbPurpose == KB_EDITOR) {
    tft.fillRoundRect(2, by + 32, 116, 28, 4, C_GREEN_D);
    textC("SALVAR SD", 60, by + 38, 2, C_WHITE);
    tft.fillRoundRect(122, by + 32, 116, 28, 4, C_PANEL);
    tft.drawRoundRect(122, by + 32, 116, 28, 4, C_GREY);
    textC("VOLTAR", 180, by + 38, 2, C_WHITE);
  }
  tft.drawRect(0, 0, 240, 320, C_RED);
}
// retorna: 0 nada, 1 OK, 2 voltar, 3 salvar, 4 rodar (DingoScript)
static int kbTap(int x, int y) {
  for (int r = 0; r < 4; r++) {
    int ky = KB_Y + r * (KB_KEY_H + 2);
    if (y >= ky && y < ky + KB_KEY_H) {
      int c = (x - 2) / (KB_KEY_W + 2);
      if (c >= 0 && c < 10 && (int)kbText.length() < kbMax) {
        kbText += kbRow(r)[c];
        somClique();
        drawKbInput();
      }
      return 0;
    }
  }
  int by = KB_Y + 4 * (KB_KEY_H + 2) + 2;
  if (kbPurpose == KB_SCRIPT) {
    if (y >= by && y < by + 28) {
      if (x < 46) {
        kbSymbols = !kbSymbols;
        somClique();
        drawKeyboard();
      } else if (x < 106) {
        if ((int)kbText.length() < kbMax) { kbText += ' '; somClique(); drawKbInput(); }
      } else if (x < 168) {
        if (kbText.length()) kbText.remove(kbText.length() - 1);
        somClique(); drawKbInput();
      } else {
        if ((int)kbText.length() < kbMax) { kbText += '\n'; somClique(); drawKbInput(); }
      }
      return 0;
    }
    if (y >= by + 32 && y < by + 60) {
      if (x < 78) return 4;        // RODAR
      if (x < 158) return 3;       // SALVAR
      return 2;                    // VOLTAR
    }
    return 0;
  }
  if (y >= by && y < by + 28) {
    if (x < 94) {
      if ((int)kbText.length() < kbMax) { kbText += ' '; somClique(); drawKbInput(); }
    } else if (x < 164) {
      if (kbText.length()) kbText.remove(kbText.length() - 1);
      somClique(); drawKbInput();
    } else {
      return 1;
    }
  }
  if (kbPurpose == KB_EDITOR && y >= by + 32 && y < by + 60) {
    return (x < 118) ? 3 : 2;
  }
  return 0;
}
static void openKeyboard(KbPurpose p, const String &title, const String &initial,
                         bool masked, int maxLen) {
  kbPurpose = p; kbTitle = title; kbText = initial; kbMasked = masked; kbMax = maxLen;
  kbSymbols = false;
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
  if (!SD.exists("/BACKUP")) SD.mkdir("/BACKUP");
  if (!SD.exists("/DINGOOS")) SD.mkdir("/DINGOOS");
  if (!SD.exists("/PERFIS")) SD.mkdir("/PERFIS");
  if (!SD.exists("/SCRIPTS")) SD.mkdir("/SCRIPTS");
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

static void drawWindowContent();  // definida mais abaixo, com os outros apps

// ---------- DingoScript: app, editor e tela de execucao ----------
// Interpretador em dingo_script.h. Aqui ficam o desenho de verdade
// (TFT, som, LED RGB), a janela do app e o salvar/carregar no SD.
static DsState dsState;
static char dsCurrent[DS_MAX_SCRIPT + 1] = "";
static String dsCurrentName = "Ola, caveira";
static String dsStatus = "";
static bool dsLoadedOnce = false;
static bool dsHelpOpen = false;
static int dsHelpPage = 0;
static bool dsCanvasActive = false;  // script rodando em tela cheia
static bool dsCanvasDone = false;    // terminou/erro: toque volta
static uint16_t dsCanvasBg = 0x0000;
static bool dsLedReady = false;

static void dsHostClear(void*, uint16_t color) {
  dsCanvasBg = color;
  tft.fillScreen(color);
}
static void dsHostText(void*, int x, int y, int size, const char* s, uint16_t color) {
  int font = size <= 1 ? 2 : (size == 2 ? 4 : 6);
  tft.setTextColor(color, dsCanvasBg);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(s, x, y, font);
}
static void dsHostPoint(void*, int x, int y, uint16_t color) {
  tft.fillRect(x, y, 2, 2, color);
}
static void dsHostLine(void*, int x1, int y1, int x2, int y2, uint16_t color) {
  tft.drawLine(x1, y1, x2, y2, color);
}
static void dsHostRect(void*, int x, int y, int w, int h, uint16_t color, bool filled) {
  if (filled) tft.fillRect(x, y, w, h, color);
  else tft.drawRect(x, y, w, h, color);
}
static void dsHostCircle(void*, int x, int y, int r, uint16_t color, bool filled) {
  if (filled) tft.fillCircle(x, y, r, color);
  else tft.drawCircle(x, y, r, color);
}
static void dsHostSkull(void*, int x, int y, int scale) {
  drawSkull(x, y, scale, C_WHITE, C_PURPLE);
}
static void dsHostSound(void*, int freq, int ms) { somNota((uint16_t)freq, (uint16_t)ms); }
static void dsLedOff() {
  if (!dsLedReady) return;
  digitalWrite(4, HIGH); digitalWrite(16, HIGH); digitalWrite(17, HIGH);
}
static void dsHostLed(void*, int r, int g, int b) {
  // LED RGB do CYD: GPIO 4/16/17, acende com nivel baixo.
  if (!dsLedReady) {
    pinMode(4, OUTPUT); pinMode(16, OUTPUT); pinMode(17, OUTPUT);
    dsLedReady = true;
  }
  digitalWrite(4, r ? LOW : HIGH);
  digitalWrite(16, g ? LOW : HIGH);
  digitalWrite(17, b ? LOW : HIGH);
}
static uint32_t dsHostNow(void*) { return millis(); }
static int dsHostRandom(void*, int lo, int hi) { return (int)random(lo, hi + 1); }
static const DsHost DS_HOST = {nullptr, dsHostClear, dsHostText, dsHostPoint,
  dsHostLine, dsHostRect, dsHostCircle, dsHostSkull, dsHostSound, dsHostLed,
  dsHostNow, dsHostRandom};

static void dsDrawPararButton() {
  tft.fillRoundRect(192, 4, 44, 24, 4, C_BG);
  tft.drawRoundRect(192, 4, 44, 24, 4, C_RED);
  textC("PARAR", 214, 9, 2, C_WHITE);
}
static void dsCanvasFinishBar() {
  dsLedOff();
  tft.fillRect(0, 288, 240, 32, C_DARK);
  tft.drawFastHLine(0, 288, 240, C_RED);
  if (dsState.errorLine) {
    char buf[96];
    snprintf(buf, sizeof(buf), "Erro na linha %d: %s",
             dsState.errorLine, dsState.error);
    textCFit(buf, 120, 292, 2, C_RED_LT, 232);
    textC("toque para voltar e corrigir", 120, 306, 2, C_GREY);
    somErro();
  } else {
    textC("Script terminou - toque p/ voltar", 120, 297, 2, C_GREEN);
    somPonto();
  }
  Serial.printf("[DingoOS] DingoScript %s passos=%lu heap=%lu\n",
                dsState.errorLine ? "ERRO" : "terminou",
                (unsigned long)dsState.stepsTotal,
                (unsigned long)ESP.getFreeHeap());
}
static void dsRunCurrent() {
  dsInit(&dsState, &DS_HOST);
  dsCanvasActive = true;
  dsCanvasDone = false;
  startOpen = false;
  volumeOpen = false;
  screen = SCR_DESKTOP;
  openApp = APP_SCRIPT;
  lastTouchMs = millis();
  if (!dsLoad(&dsState, dsCurrent)) {
    dsCanvasBg = 0x0000;
    tft.fillScreen(TFT_BLACK);
    dsCanvasDone = true;
    dsCanvasFinishBar();
    return;
  }
  dsStart(&dsState);
  dsDrawPararButton();
  somAbrir();
  Serial.printf("[DingoOS] DingoScript rodando: %s (%d linhas)\n",
                dsCurrentName.c_str(), dsState.lineCount);
}
static void dsCloseCanvas() {
  dsStop(&dsState);
  dsLedOff();
  dsCanvasActive = false;
  dsCanvasDone = false;
  screen = SCR_DESKTOP;
  openApp = APP_SCRIPT;
  drawDesktop();
  drawWindowFrame();
  drawWindowContent();
  somFechar();
}
static bool dsSaveToSd() {
  if (!sdOk || backupOpen) return false;
  sdBus();
  if (!SD.exists("/SCRIPTS")) SD.mkdir("/SCRIPTS");
  File f = SD.open("/SCRIPTS/MEU.DS", FILE_WRITE);
  bool ok = false;
  if (f) {
    ok = f.print(dsCurrent) == strlen(dsCurrent);
    f.close();
  }
  touchBus();
  Serial.printf("[DingoOS] DingoScript %s /SCRIPTS/MEU.DS\n",
                ok ? "salvou" : "NAO salvou");
  return ok;
}
static bool dsLoadFromSd() {
  if (!sdOk) return false;
  sdBus();
  File f = SD.open("/SCRIPTS/MEU.DS");
  bool ok = false;
  if (f && !f.isDirectory()) {
    size_t n = 0;
    while (f.available() && n < DS_MAX_SCRIPT) dsCurrent[n++] = (char)f.read();
    dsCurrent[n] = 0;
    ok = n > 0;
    f.close();
  }
  touchBus();
  if (ok) dsCurrentName = "Meu script (SD)";
  return ok;
}
static void dsAppOpen() {
  dsHelpOpen = false;
  if (!dsLoadedOnce) {
    dsLoadedOnce = true;
    if (!dsLoadFromSd()) {
      snprintf(dsCurrent, sizeof(dsCurrent), "%s", DS_EXAMPLES[0]);
      dsCurrentName = DS_EXAMPLE_NAMES[0];
    }
  }
}
static const char* DS_HELP_PAGES[3][11] = {
  {"MOSTRA texto {VAR}", "TEXTO x y tam texto", "COR nome ou 0..9",
   "FUNDO nome    LIMPA", "PONTO x y [cor]", "LINHA x1 y1 x2 y2",
   "CAIXA x y larg alt", "MOLDURA x y larg alt", "DISCO x y raio",
   "CIRCULO x y raio", "CAVEIRA x y escala"},
  {"FAZ NOME valor", "NOME = valor + 1", "SE NOME > 10",
   "SENAO ... FIM", "REPETE 10 ... FIM", "ENQUANTO ... FIM",
   "ESPERA 500 (ms)", "ESPERA_TOQUE", "SOM 880 200   BIP",
   "LED 1 0 0     TERMINA", "# comentario"},
  {"Variaveis prontas:", "TOQUE_X  TOQUE_Y", "TOCOU  TEMPO",
   "LARGURA  ALTURA", "SORTEIA(1, 6)", "ABS RAIZ MIN MAX",
   "Cores: VERMELHO VERDE", "AZUL AMARELO CIANO", "ROXO ROSA LARANJA",
   "BRANCO PRETO CINZA", "Um comando por linha!"},
};
static void drawScript() {
  int x = WIN_X + 12;
  if (dsHelpOpen) {
    char buf[32];
    snprintf(buf, sizeof(buf), "Comandos %d/3", dsHelpPage + 1);
    textL(buf, x, WIN_Y + 40, 4, C_GREEN);
    for (int i = 0; i < 11; i++)
      textL(DS_HELP_PAGES[dsHelpPage][i], x, WIN_Y + 64 + i * 13, 2, C_WHITE);
    int by = WIN_Y + WIN_H - 34;
    tft.fillRoundRect(x, by, 92, 26, 4, C_RED);
    textC(dsHelpPage < 2 ? "PROXIMA" : "VOLTAR", x + 46, by + 5, 2, C_WHITE);
    return;
  }
  textL("DingoScript", x, WIN_Y + 40, 4, C_GREEN);
  textLFit((String("atual: ") + dsCurrentName).c_str(), x, WIN_Y + 66, 2,
           C_YELLOW, WIN_W - 24);
  // Exemplos prontos + meu script do SD
  for (int i = 0; i < DS_EXAMPLE_COUNT + 1; i++) {
    int iy = WIN_Y + 82 + i * 18;
    bool meu = i == DS_EXAMPLE_COUNT;
    tft.fillRoundRect(x, iy, WIN_W - 24, 16, 3, C_DARK);
    tft.fillCircle(x + 10, iy + 8, 4, meu ? C_YELLOW : C_GREEN);
    textL(meu ? "Meu script (SD)" : DS_EXAMPLE_NAMES[i], x + 20, iy + 1, 2, C_WHITE);
  }
  if (dsStatus.length())
    textLFit(dsStatus.c_str(), x, WIN_Y + 192, 2, C_GREY, WIN_W - 24);
  int by = WIN_Y + WIN_H - 34;
  tft.fillRoundRect(x, by, 62, 26, 4, C_GREEN_D);
  textC("RODAR", x + 31, by + 5, 2, C_WHITE);
  tft.fillRoundRect(x + 67, by, 62, 26, 4, C_PANEL);
  tft.drawRoundRect(x + 67, by, 62, 26, 4, C_GREY);
  textC("EDITAR", x + 98, by + 5, 2, C_WHITE);
  tft.fillRoundRect(x + 134, by, 62, 26, 4, C_PANEL);
  tft.drawRoundRect(x + 134, by, 62, 26, 4, C_GREY);
  textC("AJUDA", x + 165, by + 5, 2, C_WHITE);
}
static void scriptTap(int x, int y) {
  int lx = WIN_X + 12;
  int by = WIN_Y + WIN_H - 34;
  if (dsHelpOpen) {
    if (y >= by && y < by + 26 && x >= lx && x < lx + 92) {
      somClique();
      if (dsHelpPage < 2) dsHelpPage++;
      else { dsHelpOpen = false; dsHelpPage = 0; }
      drawWindowContent();
    }
    return;
  }
  int row = (y - (WIN_Y + 82)) / 18;
  if (row >= 0 && row < DS_EXAMPLE_COUNT + 1 && y >= WIN_Y + 82 && y < by - 6 &&
      x >= lx && x < lx + WIN_W - 24) {
    somClique();
    if (row < DS_EXAMPLE_COUNT) {
      snprintf(dsCurrent, sizeof(dsCurrent), "%s", DS_EXAMPLES[row]);
      dsCurrentName = DS_EXAMPLE_NAMES[row];
      dsStatus = "exemplo carregado, toque RODAR";
    } else if (dsLoadFromSd()) {
      dsStatus = "carregado de /SCRIPTS/MEU.DS";
    } else {
      dsStatus = sdOk ? "sem /SCRIPTS/MEU.DS ainda" : "sem SD na placa";
      somErro();
    }
    drawWindowContent();
    return;
  }
  if (y >= by && y < by + 26) {
    if (x >= lx && x < lx + 62) {
      dsRunCurrent();
    } else if (x >= lx + 67 && x < lx + 129) {
      somClique();
      openKeyboard(KB_SCRIPT, "DingoScript", String(dsCurrent), false, 1200);
    } else if (x >= lx + 134 && x < lx + 196) {
      somClique();
      dsHelpOpen = true;
      dsHelpPage = 0;
      drawWindowContent();
    }
  }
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
  if (!silent) somSilencio();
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
  somCentro();  // mudo/volume zero: continua em zero, sem tec tec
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
    // Mudo tocando: amostra em ZERO, nao no centro 128 (tec tec no relogio)
    int dac = (sysMuted || sysVolume <= 0) ? 0 : 128 + (int)(norm * gain);
    dacSet(dac);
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
  String ssid, pass;
  if (cfgRuntimeLoaded) {  // rede do /DINGOOS/CONFIG.TXT manda no boot
    ssid = cfgWifiSsid;
    pass = cfgWifiPass;
  } else {                 // sem cartao: reserva da NVS
    prefs.begin("dingoos", true);
    ssid = prefs.getString("wifiSsid", "");
    pass = prefs.getString("wifiPass", "");
    prefs.end();
    cfgWifiSsid = ssid;
    cfgWifiPass = pass;
  }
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
    cfgWifiSsid = wifiPendingSsid;
    cfgWifiPass = wifiPendingPass;
    prefs.begin("dingoos", false);
    prefs.putString("wifiSsid", wifiPendingSsid);
    prefs.putString("wifiPass", wifiPendingPass);
    prefs.end();
    configSaveSoon();  // rede nova tambem no /DINGOOS/CONFIG.TXT
    wifiPendingPass = "";
    Serial.printf("[DingoOS] Wi-Fi OK IP=%s heap=%lu\n",
                  WiFi.localIP().toString().c_str(), (unsigned long)ESP.getFreeHeap());
    climaFetchSoon = true;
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

// ---------- Backup Secreto: ponte de backup pelo navegador ----------
// A placa pode ficar numa bateria em qualquer lugar da casa, ou na rua
// conectada na internet do celular (hotspot): pela pagina web a pessoa
// envia foto, texto ou qualquer arquivo direto para /BACKUP no SD e
// baixa de volta. Upload multipart gravado em pedacos (o buffer do
// WebServer e pequeno, ~1,4 KB), sem carregar o arquivo na RAM: cabe
// sem PSRAM. A musica pausa durante o envio/download e volta depois,
// para nao estalar no DAC nem disputar o SD com o player.
static String webBackupMsg = "";      // ultimo resultado, mostrado na pagina
static bool webBackupErro = false;
static File backupFile;
bool backupOpen = false;  // extern: config/perfis respeitam o upload
static bool backupFalhou = false;
static bool backupRetomarPlayer = false;
static String backupNome = "";
static String backupPath = "";
static uint32_t backupBytes = 0;
static uint32_t backupUltimoPedacoMs = 0;  // vigia de upload travado
static uint64_t backupLivreInicio = 0;

// Nome seguro para o FAT: preserva o nome quando couber; o que nao
// couber (espaco, acento, simbolo) vira "_". Sem pasta, sem "..".
static String backupSanitize(String raw, bool forceTxt = false) {
  int slash = max(raw.lastIndexOf('/'), raw.lastIndexOf('\\'));
  if (slash >= 0) raw = raw.substring(slash + 1);
  raw.trim();
  String out;
  for (size_t i = 0; i < raw.length(); i++) {
    char c = raw[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
      out += c;
    else
      out += '_';
  }
  while (out.startsWith(".")) out = "_" + out.substring(1);
  if (!out.length() || out == "." || out == "..") out = "arquivo";
  if (forceTxt) {
    String low = out; low.toLowerCase();
    if (!low.endsWith(".txt")) out += ".txt";
  }
  if (out.length() > 48) {  // preserva a extensao, corta o miolo
    int dot = out.lastIndexOf('.');
    if (dot > 0 && out.length() - dot <= 10)
      out = out.substring(0, 48 - (out.length() - dot)) + out.substring(dot);
    else
      out = out.substring(0, 48);
  }
  return out;
}
// Caminho livre em /BACKUP (sdBus ja ativo): nao sobrescreve nada,
// se ja existir ganha _1, _2... antes da extensao.
static String backupUniquePath(const String &nome, String &nomeFinal) {
  String cand = nome;
  for (int i = 1; SD.exists("/BACKUP/" + cand) && i < 100; i++) {
    int dot = nome.lastIndexOf('.');
    if (dot > 0)
      cand = nome.substring(0, dot) + "_" + String(i) + nome.substring(dot);
    else
      cand = nome + "_" + String(i);
  }
  nomeFinal = cand;
  return "/BACKUP/" + cand;
}
static bool webPausarPlayer() {
  if (playerPlaying && !playerPaused) {
    playerPaused = true;
    somSilencio(30);  // sem estalo enquanto o SD esta ocupado
    return true;
  }
  return false;
}
static void webRetomarPlayer(bool retomar) {
  if (retomar && playerPlaying && playerPaused) {
    playerPaused = false;
    somCentro();
  }
}
static void backupFalhar(const String &msg) {
  backupFalhou = true;
  webBackupErro = true;
  webBackupMsg = msg;
  Serial.printf("[DingoOS] Backup secreto ERRO: %s\n", msg.c_str());
}
// Lista o cofre (/BACKUP) com tamanho e link para baixar de volta.
static void webListBackup(String &h) {
  if (!sdOk) {
    h += "<p class='errmsg'>Sem cartao SD montado: espete um microSD "
         "FAT32 e reinicie a placa para usar o cofre.</p>";
    return;
  }
  sdBus();
  if (!SD.exists("/BACKUP")) SD.mkdir("/BACKUP");
  File dir = SD.open("/BACKUP");
  int n = 0;
  uint64_t total = 0;
  String linhas;
  if (dir && dir.isDirectory()) {
    File f;
    while ((f = dir.openNextFile()) && n < 40) {
      String nm = String(f.name());
      int slash = nm.lastIndexOf('/');
      if (slash >= 0) nm = nm.substring(slash + 1);
      bool isDir = f.isDirectory();
      uint32_t sz = isDir ? 0 : (uint32_t)f.size();
      f.close();
      if (isDir) continue;
      total += sz;
      linhas += "<div class='row'><span>&#128274; ";
      linhas += htmlEsc(nm);
      linhas += "</span><span class='dim'>";
      linhas += fmtBytes(sz);
      linhas += " <a class='btn dark' href='/backup/baixar?f=";
      linhas += htmlEsc(nm);
      linhas += "'>Baixar</a></span></div>";
      n++;
    }
  }
  if (dir) dir.close();
  touchBus();
  if (!n) h += "<p class='dim'>Cofre vazio. Envie o primeiro arquivo acima.</p>";
  else {
    h += linhas;
    h += "<p class='dim'>";
    h += String(n);
    h += " arquivo(s) no cofre, ";
    h += fmtBytes(total);
    h += " no total.</p>";
  }
}
// Recebe o upload em pedacos e grava direto no SD.
static void webHandleBackupUpload() {
  HTTPUpload &up = web.upload();
  if (up.status == UPLOAD_FILE_START) {
    backupOpen = false;
    backupFalhou = false;
    backupBytes = 0;
    backupNome = "";
    backupPath = "";
    backupRetomarPlayer = webPausarPlayer();
    if (!sdOk) {
      backupFalhar("Erro: cartao SD nao montado. Espete um microSD FAT32 "
                   "e reinicie a placa.");
      return;
    }
    sdBus();
    if (!SD.exists("/BACKUP")) SD.mkdir("/BACKUP");
    uint64_t total = SD.totalBytes(), used = SD.usedBytes();
    backupLivreInicio = total > used ? total - used : 0;
    if (backupLivreInicio < 65536ULL) {
      touchBus();
      backupFalhar("Erro: cartao SD sem espaco livre para o backup.");
      return;
    }
    String nome = backupSanitize(up.filename);
    backupPath = backupUniquePath(nome, backupNome);
    backupFile = SD.open(backupPath, FILE_WRITE);
    if (!backupFile) {
      touchBus();
      backupFalhar("Erro: nao consegui criar o arquivo no SD.");
      return;
    }
    backupOpen = true;  // barramento fica com o SD ate o fim do envio
    backupUltimoPedacoMs = millis();
    Serial.printf("[DingoOS] Backup secreto recebendo %s (livre %llu bytes)\n",
                  backupPath.c_str(),
                  (unsigned long long)backupLivreInicio);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!backupOpen || backupFalhou) return;  // descarta os pedacos
    if ((uint64_t)backupBytes + up.currentSize + 32768ULL >
        backupLivreInicio) {
      backupFile.close();
      backupOpen = false;
      SD.remove(backupPath);  // nao deixa arquivo pela metade no cofre
      touchBus();
      backupFalhar("Erro: espaco insuficiente no SD para esse arquivo. "
                   "Envio cancelado, nada ficou pela metade.");
      return;
    }
    size_t wrote = backupFile.write(up.buf, up.currentSize);
    if (wrote != up.currentSize) {
      backupFile.close();
      backupOpen = false;
      SD.remove(backupPath);
      touchBus();
      backupFalhar("Erro de escrita no SD durante o envio. "
                   "Confira o cartao e tente de novo.");
      return;
    }
    backupBytes += wrote;
    backupUltimoPedacoMs = millis();
    yield();  // pedaco gravado: respira sem travar o sistema
  } else if (up.status == UPLOAD_FILE_END) {
    if (backupOpen) {
      backupFile.close();
      backupOpen = false;
      touchBus();
    }
    if (!backupFalhou) {
      webBackupErro = false;
      webBackupMsg = "Backup secreto salvo: /BACKUP/" + backupNome +
                     " (" + fmtBytes(backupBytes) + ")";
      Serial.printf("[DingoOS] Backup secreto OK %s %lu bytes heap=%lu\n",
                    backupPath.c_str(), (unsigned long)backupBytes,
                    (unsigned long)ESP.getFreeHeap());
    }
    webRetomarPlayer(backupRetomarPlayer);
    backupRetomarPlayer = false;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (backupOpen) {
      backupFile.close();
      backupOpen = false;
      SD.remove(backupPath);
      touchBus();
    }
    if (!backupFalhou)
      backupFalhar("Envio cancelado no meio. Nada ficou pela metade.");
    webRetomarPlayer(backupRetomarPlayer);
    backupRetomarPlayer = false;
  }
}
// Baixa um arquivo do cofre de volta pelo navegador.
static void webHandleBackupDownload() {
  String nome = backupSanitize(web.hasArg("f") ? web.arg("f") : "");
  if (!sdOk) {
    web.send(503, "text/plain; charset=utf-8",
             "Dingo OS: cartao SD nao montado");
    return;
  }
  bool retomar = webPausarPlayer();
  sdBus();
  File f = SD.open("/BACKUP/" + nome);
  if (!f || f.isDirectory()) {
    if (f) f.close();
    touchBus();
    webRetomarPlayer(retomar);
    web.send(404, "text/plain; charset=utf-8",
             "Dingo OS: arquivo nao achado no cofre");
    return;
  }
  uint32_t sz = (uint32_t)f.size();
  web.sendHeader("Content-Disposition",
                 "attachment; filename=\"" + nome + "\"");
  web.streamFile(f, "application/octet-stream");  // envia em pedacos
  f.close();
  touchBus();
  webRetomarPlayer(retomar);
  Serial.printf("[DingoOS] Backup secreto download %s %lu bytes\n",
                nome.c_str(), (unsigned long)sz);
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
  h.reserve(12000);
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
  h += "input[type=url]{width:100%;background:#0d0d0f;color:#eee;border:1px solid #26262c;"
       "border-radius:7px;padding:10px;font-size:14px;margin:6px 0}";
  h += "small{color:#999;line-height:1.5}code{color:#ff4d4d;word-break:break-all}";
  // Backup Secreto: hacker, preto/vermelho com terminal verde do boot
  h += ".secret{background:#050807;border:1px solid #1f7a3a;"
       "box-shadow:0 0 14px rgba(0,230,118,.18),inset 0 0 22px rgba(0,0,0,.7)}";
  h += ".secret h2{color:#7ee787;border-left-color:#00c853;"
       "font-family:Consolas,Menlo,monospace;letter-spacing:1px}";
  h += ".term{font-family:Consolas,Menlo,monospace;color:#7ee787;"
       "background:#000;border:1px solid #14532d;border-radius:7px;"
       "padding:10px 12px;font-size:13px;line-height:1.6;margin-bottom:10px;"
       "word-break:break-all}";
  h += ".term .red{color:#ff4d4d}";
  h += ".cursor{display:inline-block;width:9px;height:16px;background:#00e676;"
       "vertical-align:-2px;animation:blink 1s steps(1) infinite}";
  h += "@keyframes blink{50%{opacity:0}}";
  h += "input[type=file],input[type=text],textarea{width:100%;background:#000;"
       "color:#7ee787;border:1px solid #14532d;border-radius:7px;padding:10px;"
       "font-size:14px;margin:6px 0;font-family:Consolas,Menlo,monospace}";
  h += ".okmsg{color:#7ee787;border:1px solid #1f7a3a;border-radius:7px;"
       "padding:9px 12px;background:#04120a}";
  h += ".errmsg{color:#ffb3b3;border:1px solid #d92626;border-radius:7px;"
       "padding:9px 12px;background:#170505}";
  h += "footer{color:#777;text-align:center;font-size:13px;padding:8px 0 4px}";
  h += "</style></head><body><div class='wrap'>";
  h += "<header><h1>Dingo <span>OS</span></h1>";
  h += "<div class='sub'>desktop retro no ESP32 CYD &middot; pagina servida pela propria placa</div></header>";

  // Sessao / rede
  h += "<div class='card'><h2>Sessao</h2>";
  h += "<div class='row'><span>Usuario</span><b class='red'>";
  h += htmlEsc(userName.length() ? userName : String("(login na tela)"));
  h += "</b></div>";
  h += "<div class='row'><span>Configuracao</span><span>";
  h += sdOk ? "/DINGOOS/CONFIG.TXT no SD" : "reserva NVS (sem SD)";
  h += "</span></div>";
  h += "<div class='row'><span>Perfil</span><span>";
  h += htmlEsc(profileDir.length() ? profileDir : String("(faca login)"));
  h += "</span></div>";
  h += "<div class='row'><span>Recordes</span><span>Breakout ";
  h += String(profileBreakoutRecord);
  h += " &middot; Campo Minado ";
  h += String(profileMinesWins);
  h += " vitoria(s)";
  if (profileMinesBestSec > 0) {
    h += " &middot; melhor ";
    h += String(profileMinesBestSec);
    h += "s";
  }
  h += "</span></div>";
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
    h += " (livre ";
    h += fmtBytes(total > used ? total - used : 0);
    h += ")</span></div>";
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


  // Clima: link livre do servico que a pessoa escolher
  h += "<div class='card'><h2>Clima</h2>";
  if (climaTemDados) {
    h += "<div class='row'><span>Agora</span><b class='red'>";
    h += climaTemp;
    h += " &deg;C &middot; ";
    h += htmlEsc(String(climaCond));
    h += "</b></div>";
    h += "<div class='row'><span>Local / fonte</span><span>";
    h += htmlEsc(String(climaLocal));
    h += " &middot; ";
    h += htmlEsc(String(climaFonte));
    h += "</span></div>";
    h += "<div class='row'><span>Atualizado</span><span>";
    h += climaAtualizado;
    h += "</span></div>";
  } else {
    h += "<p class='dim'>";
    h += climaBuscando ? "Buscando o clima..." :
         (climaErro[0] ? htmlEsc(String(climaErro)) : String("Ainda sem dados de clima."));
    h += "</p>";
  }
  h += "<form action='/clima' method='post'>";
  h += "<label>Link do servico de clima que voce quiser usar:</label>";
  h += "<input type='url' name='url' placeholder='https://...' value='";
  h += htmlEsc(String(climaUrl));
  h += "'>";
  h += "<button type='submit'>Salvar e buscar</button> ";
  h += "<a class='btn dark' href='/clima/atualizar'>Atualizar agora</a> ";
  h += "<a class='btn dark' href='/clima/padrao'>Padrao Matinhos</a></form>";
  h += "<p><small>O link fica salvo dentro do Dingo OS e aparece no icone "
       "<b>Clima</b> da tela. Ele precisa devolver <b>JSON ou texto bem "
       "sintetizado</b> (nao a pagina visual do site). Formatos aceitos, "
       "por exemplo:<br>"
       "&middot; Open-Meteo sem chave (ja vem preenchido, Matinhos): "
       "<code>api.open-meteo.com/v1/forecast?latitude=-25.817&amp;longitude=-48.533&amp;current=temperature_2m,weather_code</code><br>"
       "&middot; wttr.in: <code>https://wttr.in/Matinhos?format=j1</code><br>"
       "&middot; OpenWeather ou outro JSON com <code>temp</code>/"
       "<code>temperature</code> + <code>description</code>/<code>condition</code> "
       "(a chave vai no proprio link)<br>"
       "&middot; Texto simples: <code>28 &deg;C ensolarado</code><br>"
       "Deixe o campo vazio e salve para desativar.</small></p></div>";


  // Backup Secreto: ponte de backup pelo navegador (upload/download SD)
  h += "<div class='card secret' id='backup'>";
  h += "<h2>&gt;_ BACKUP SECRETO <span class='cursor'></span></h2>";
  h += "<div class='term'>$ ponte de backup // acesso autorizado<br>";
  h += "$ destino: <span class='red'>/BACKUP</span> no cartao SD<br>";
  if (sdOk) {
    sdBus();
    uint64_t total = SD.totalBytes(), used = SD.usedBytes();
    touchBus();
    h += "$ status: SD montado &middot; livre ";
    h += fmtBytes(total > used ? total - used : 0);
    h += " de ";
    h += fmtBytes(total);
    h += "<br>";
  } else {
    h += "$ status: <span class='red'>SEM SD MONTADO</span> "
         "(microSD FAT32 + reiniciar)<br>";
  }
  h += "$ a placa pode ficar na bateria, em qualquer canto da casa ou "
       "na rua no hotspot do celular: salvou aqui, ficou no cofre.</div>";
  if (webBackupMsg.length()) {
    h += webBackupErro ? "<p class='errmsg'>" : "<p class='okmsg'>";
    h += htmlEsc(webBackupMsg);
    h += "</p>";
  }
  h += "<form action='/backup' method='post' enctype='multipart/form-data'>";
  h += "<label>Enviar foto, texto ou qualquer arquivo pro cofre:</label>";
  h += "<input type='file' name='arquivo' required>";
  h += "<button type='submit'>&#128274; Enviar pro cofre</button></form>";
  h += "<p><small>O arquivo sobe em pedacos direto pro SD, sem passar "
       "pela memoria da placa. O nome e preservado quando couber no FAT "
       "(espaco e acento viram <code>_</code>); se ja existir um igual, "
       "o novo ganha <code>_1</code>, <code>_2</code>... sem apagar o "
       "antigo. A musica pausa durante o envio e volta depois.</small></p>";
  h += "<form action='/backup/texto' method='post'>";
  h += "<label>Ou cole um texto rapido:</label>";
  h += "<input type='text' name='nome' placeholder='segredo.txt' "
       "maxlength='40'>";
  h += "<textarea name='texto' rows='4' maxlength='8000' "
       "placeholder='cole o texto aqui...'></textarea>";
  h += "<button type='submit'>Salvar texto no cofre</button></form>";
  h += "<h2 style='margin-top:16px'>Arquivos no cofre (/BACKUP)</h2>";
  webListBackup(h);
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
  j += ",\"sdOk\":";
  j += sdOk ? "true" : "false";
  j += ",\"sdLivreMB\":";
  if (sdOk) {
    sdBus();
    uint64_t total = SD.totalBytes(), used = SD.usedBytes();
    touchBus();
    j += String((unsigned long)((total > used ? total - used : 0) / 1048576ULL));
  } else j += "0";
  j += ",\"tela\":";
  j += String((int)screen);
  j += ",\"barramento\":";
  j += String((int)busOwner);
  j += ",\"toqueOk\":";
  j += touchOk ? "true" : "false";
  j += ",\"backupAberto\":";
  j += backupOpen ? "true" : "false";
  j += ",\"configSd\":";
  j += (sdOk && cfgRuntimeLoaded) ? "true" : "false";
  j += ",\"perfil\":\"";
  j += profileDir;
  j += "\",\"recordeBreakout\":";
  j += String(profileBreakoutRecord);
  j += ",\"vitoriasCampoMinado\":";
  j += String(profileMinesWins);
  j += ",\"melhorTempoCampoMinadoS\":";
  j += String(profileMinesBestSec);
  j += ",\"climaTemp\":\"";
  j += climaTemp;
  j += "\",\"climaCond\":\"";
  j += climaCond;
  j += "\"}";
  web.send(200, "application/json", j);
}
static void webStart() {
  if (webStarted) return;
  static bool webRoutes = false;  // rotas registradas uma vez so
  if (!webRoutes) {
  webRoutes = true;
  web.on("/", webHandleRoot);
  web.on("/api/status", webHandleStatus);
  web.on("/clima", HTTP_POST, []() {
    String u = web.hasArg("url") ? web.arg("url") : "";
    u.trim();
    bool ok = u.length() == 0 ||
              ((u.startsWith("http://") || u.startsWith("https://")) &&
               u.length() < 380 && u.indexOf(' ') < 0 &&
               u.indexOf('\n') < 0 && u.indexOf('\r') < 0);
    if (ok) {
      climaSave(u);
      climaTemDados = false;
      climaErro[0] = 0;
      climaUltimaTentativa = 0;
      Serial.println("[DingoOS] Clima link salvo pela pagina web");
      climaRequestFetch();
    }
    webRedirectHome();
  });
  web.on("/clima/atualizar", []() {
    climaRequestFetch();
    webRedirectHome();
  });
  web.on("/clima/padrao", []() {
    climaSave(String(CLIMA_URL_PADRAO));
    climaTemDados = false;
    climaErro[0] = 0;
    climaUltimaTentativa = 0;
    climaRequestFetch();
    webRedirectHome();
  });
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
      if (playerPaused) somSilencio(); else somCentro();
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

  // Backup Secreto: upload em pedacos, texto rapido e download
  web.on("/backup", HTTP_POST, []() {
    webRetomarPlayer(backupRetomarPlayer);  // seguranca se algo falhar
    backupRetomarPlayer = false;
    if (screen == SCR_DESKTOP && !volumeOpen && openApp == APP_ARQUIVOS) {
      refreshDir();
      drawWindowContent();
    }
    web.sendHeader("Location", "/#backup");
    web.send(303, "text/plain", "");
  }, webHandleBackupUpload);
  web.on("/backup/baixar", webHandleBackupDownload);
  web.on("/backup/texto", HTTP_POST, []() {
    String nome = web.hasArg("nome") ? web.arg("nome") : "";
    String texto = web.hasArg("texto") ? web.arg("texto") : "";
    if (!sdOk) {
      backupFalhar("Erro: cartao SD nao montado. Espete um microSD FAT32 "
                   "e reinicie a placa.");
    } else if (!texto.length()) {
      backupFalhar("Erro: texto vazio, nada foi salvo.");
    } else if (texto.length() > 8000) {
      backupFalhar("Erro: texto grande demais (maximo 8000 caracteres). "
                   "Envie como arquivo.");
    } else {
      bool retomar = webPausarPlayer();
      sdBus();
      if (!SD.exists("/BACKUP")) SD.mkdir("/BACKUP");
      uint64_t total = SD.totalBytes(), used = SD.usedBytes();
      uint64_t livre = total > used ? total - used : 0;
      if ((uint64_t)texto.length() + 32768ULL > livre) {
        touchBus();
        backupFalhar("Erro: espaco insuficiente no SD para esse texto.");
      } else {
        String nomeFinal;
        String path = backupUniquePath(
            backupSanitize(nome.length() ? nome : String("segredo.txt"),
                           true),
            nomeFinal);
        File f = SD.open(path, FILE_WRITE);
        bool ok = f && f.print(texto) == texto.length();
        if (f) f.close();
        if (!ok) SD.remove(path);
        touchBus();
        if (ok) {
          webBackupErro = false;
          webBackupMsg = "Texto secreto salvo: /BACKUP/" + nomeFinal +
                         " (" + fmtBytes(texto.length()) + ")";
          Serial.printf("[DingoOS] Backup secreto texto OK %s %u bytes\n",
                        path.c_str(), (unsigned)texto.length());
        } else {
          backupFalhar("Erro de escrita no SD ao salvar o texto.");
        }
      }
      webRetomarPlayer(retomar);
    }
    web.sendHeader("Location", "/#backup");
    web.send(303, "text/plain", "");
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
#define MN_CELL 19
#define MN_X (120 - MN_N * MN_CELL / 2)
#define MN_Y (WIN_Y + 68)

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
  int perPage = 6;  // a 7a linha caia sobre o rodape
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
  textCFit("VOLTAR", x + 31, by + 5, 2, C_WHITE, 54);
  char buf[20];
  snprintf(buf, sizeof(buf), "pag %d/%d", dirPage + 1, pages);
  textCFit(buf, 120, by + 5, 2, C_GREY, 56);
  tft.fillRoundRect(WIN_X + WIN_W - 74, by, 62, 26, 4, pages > 1 ? C_RED : C_DARK);
  textCFit("PROXIMA", WIN_X + WIN_W - 43, by + 5, 2, C_WHITE, 54);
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
      int kx = x + c * 49, ky = y + 48 + r * 37;
      bool op = (c == 3 || (r == 3 && c != 1));
      tft.fillRoundRect(kx, ky, 44, 32, 5, op ? C_RED : C_DARK);
      textC(keys[r][c], kx + 22, ky + 4, 4, C_WHITE);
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
  textLFit(playerTimeStr().c_str(), x + 124, y + 4, 2, C_GREY, 68);
  String now = (trackIdx >= 0 && trackIdx < trackCount) ? tracks[trackIdx].name : "nenhuma faixa";
  textL(truncStr(now, 24).c_str(), x + 8, y + 20, 2, C_WHITE);
  drawPlayerEq();
  // lista
  if (trackCount == 0) {
    textL(sdOk ? "Sem WAV no SD (/MUSICAS)" : "Sem cartao SD", x, y + 76, 2, C_YELLOW);
  } else {
    for (int i = 0; i < trackCount && i < 4; i++) {
      int iy = y + 70 + i * 17;
      if (i == trackIdx) tft.fillRoundRect(x, iy - 1, WIN_W - 24, 17, 3, C_DARK);
      textL(truncStr(tracks[i].name, 26).c_str(), x + 6, iy, 2,
            i == trackIdx ? C_YELLOW : C_WHITE);
    }
  }
  // controles (rodape inteiro dentro da janela: botoes, barra e texto)
  int cy = WIN_Y + WIN_H - 60;
  const char* btns[5] = {"|<<", playerPlaying && !playerPaused ? "||" : ">", "[]", ">>|",
                         sysMuted ? "MUDO" : "SOM"};
  for (int i = 0; i < 5; i++) {
    int bx = x + i * 40;
    tft.fillRoundRect(bx, cy, 36, 24, 4, i == 1 ? C_RED : C_DARK);
    textCFit(btns[i], bx + 18, cy + 4, 2, C_WHITE, 32);
  }
  // volume no rodape, medido para caber dentro da janela
  int vy = cy + 28;
  textL("VOL", x, vy, 2, C_GREY);
  tft.drawRect(x + 36, vy + 2, 82, 12, C_GREY);
  tft.fillRect(x + 37, vy + 3, (80 * sysVolume) / 100, 10, C_GREEN);
  char buf[24];
  snprintf(buf, sizeof(buf), "%d%%", sysVolume);
  textLFit(buf, x + 124, vy, 2, C_GREY, 44);
}
static void drawWifi() {
  int x = WIN_X + 12, y = WIN_Y + 42;
  bool conectado = (WiFi.status() == WL_CONNECTED);
  // conectado: o IP vai no card abaixo, sem repetir (e sem estourar) aqui
  textL(conectado ? "Conectado!" : truncStr(wifiStatus, 30).c_str(),
        x, y, 2, C_YELLOW);
  if (conectado) {
    // conectado: mostra o endereco da pagina para abrir no note
    int cy = y + 28;
    const int cardW = WIN_W - 24;        // 196 px
    const int innerW = cardW - 20;       // margem de 10 px de cada lado
    const int cx = x + cardW / 2;
    String addr = "http://" + WiFi.localIP().toString() + "/";
    // fonte proporcional ao endereco: grande so se couber inteira no card;
    // senao fonte menor e, se ainda nao couber, quebra em duas linhas
    // num ponto do IP, para nunca sair fora da caixa
    int addrFont = (tft.textWidth(addr, 4) <= innerW) ? 4 : 2;
    String addrLinha1 = addr, addrLinha2 = "";
    if (tft.textWidth(addr, addrFont) > innerW) {
      int corte = -1;
      for (int i = 10; i < (int)addr.length() - 2; i++) {
        if (addr[i] != '.') continue;
        String a = addr.substring(0, i + 1);
        String b = addr.substring(i + 1);
        if (tft.textWidth(a, 2) <= innerW && tft.textWidth(b, 2) <= innerW) {
          corte = i;
          break;
        }
      }
      if (corte >= 0) {
        addrLinha1 = addr.substring(0, corte + 1);
        addrLinha2 = addr.substring(corte + 1);
      }
    }
    int addrAltura = addrLinha2.length() ? 36 : (addrFont == 4 ? 30 : 20);
    int cardH = 48 + addrAltura + 40;
    tft.fillRoundRect(x, cy, cardW, cardH, 6, C_DARK);
    tft.drawRoundRect(x, cy, cardW, cardH, 6, C_RED);
    textC("Pagina do Dingo OS", cx, cy + 7, 2, C_RED_LT);
    textC("Abra no navegador do note:", cx, cy + 27, 2, C_GREY);
    textC(addrLinha1.c_str(), cx, cy + 47, addrFont, C_WHITE);
    if (addrLinha2.length())
      textC(addrLinha2.c_str(), cx, cy + 65, addrFont, C_WHITE);
    int ouY = cy + 47 + addrAltura;
    textC("ou http://dingoos.local/", cx, ouY, 2, C_GREEN);
    String rede = "Rede: " + truncStr(WiFi.SSID(), 18);
    textC(rede.c_str(), cx, ouY + 18, 2, C_GREY);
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
  tft.fillRoundRect(x, by, 92, 26, 4, C_RED);
  textCFit("PROCURAR", x + 46, by + 5, 2, C_WHITE, 84);
  if (WiFi.status() == WL_CONNECTED) {
    tft.fillRoundRect(x + 100, by, 96, 26, 4, C_DARK);
    textCFit("DESCONECTAR", x + 148, by + 5, 2, C_WHITE, 88);
  }
}

static void drawClima() {
  int x = WIN_X + 12, y = WIN_Y + 42;
  if (!climaUrl[0]) {
    textL("Sem link de clima", x, y, 4, C_YELLOW);
    textL("Cole o link do servico que", x, y + 40, 2, C_GREY);
    textL("voce quiser na pagina web:", x, y + 58, 2, C_GREY);
    textL("http://dingoos.local/", x, y + 84, 2, C_GREEN);
    textL("Ele fica salvo no Dingo OS", x, y + 110, 2, C_GREY);
    textL("e o clima aparece aqui.", x, y + 128, 2, C_GREY);
    return;
  }
  if (climaTemDados) {
    // solzinho
    tft.fillCircle(120, y + 26, 16, C_YELLOW);
    for (int i = 0; i < 8; i++) {
      float a = i * PI / 4;
      tft.drawLine(120 + cos(a) * 20, y + 26 + sin(a) * 20,
                   120 + cos(a) * 26, y + 26 + sin(a) * 26, C_YELLOW);
    }
    String t = String(climaTemp) + " C";
    textC(t.c_str(), 120, y + 48, 6, C_WHITE);
    textCFit(climaCond, 120, y + 98, 4, C_YELLOW, WIN_W - 24);
    String linha = String(climaLocal);
    if (climaUmidade >= 0) linha += "  umid " + String(climaUmidade) + "%";
    if (climaVento >= 0) linha += "  vento " + String(climaVento) + "km/h";
    textCFit(linha.c_str(), 120, y + 124, 2, C_GREY, WIN_W - 24);
    String upd = String("atualizado ") + climaAtualizado;
    textCFit(upd.c_str(), 120, y + 140, 2, C_GREY, WIN_W - 24);
    textCFit((String("fonte: ") + climaFonte).c_str(), 120, y + 156, 2, C_GREY, WIN_W - 24);
  } else {
    textC(climaBuscando ? "Buscando clima..." : "Sem dados ainda",
          120, y + 30, 4, C_YELLOW);
    if (climaErro[0])
      textC(truncStr(String(climaErro), 32).c_str(), 120, y + 66, 2, C_RED_LT);
    textC(WiFi.status() == WL_CONNECTED ? "toque em ATUALIZAR"
                                        : "conecte no Wi-Fi primeiro",
          120, y + 92, 2, C_GREY);
    textC("link salvo na pagina web", 120, y + 118, 2, C_GREY);
    textC(truncStr(climaHost(String(climaUrl)), 32).c_str(), 120, y + 136, 2, C_GREEN);
  }
  int by = WIN_Y + WIN_H - 26;
  tft.fillRoundRect(x, by, 120, 20, 4, climaBuscando ? C_DARK : C_RED);
  textCFit(climaBuscando ? "BUSCANDO..." : "ATUALIZAR", x + 60, by + 2, 2, C_WHITE, 112);
}
static void climaTap(int x, int y) {
  int by = WIN_Y + WIN_H - 26;
  if (y >= by && y < by + 20 && x >= WIN_X + 12 && x < WIN_X + 132) {
    if (climaRequestFetch()) { drawWindowContent(); somClique(); }
    else somErro();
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
  textL(buf, x, y + 22, 2, C_WHITE);
  snprintf(buf, sizeof(buf), "Flash: %lu MB  CPU: %lu MHz",
           (unsigned long)(ESP.getFlashChipSize() / 1048576),
           (unsigned long)ESP.getCpuFreqMHz());
  textL(buf, x, y + 44, 2, C_WHITE);
  snprintf(buf, sizeof(buf), "RAM livre: %lu KB", (unsigned long)(ESP.getFreeHeap() / 1024));
  textL(buf, x, y + 66, 2, C_WHITE);
  textL(sdOk ? "SD: OK config+perfil" : "SD: nao achado (NVS)", x, y + 88, 2, C_WHITE);
  textL(WiFi.status() == WL_CONNECTED
          ? ("Wi-Fi: " + WiFi.localIP().toString()).c_str() : "Wi-Fi: desconectado",
        x, y + 110, 2, C_WHITE);
  tft.fillRoundRect(x, y + 134, 150, 28, 5, C_RED);
  textCFit("TROCAR USUARIO", x + 75, y + 140, 2, C_WHITE, 142);
  textLFit("Dingo OS v2.0 - CYD", x, y + 170, 2, C_RED_LT, WIN_W - 28);
}

// ---------- Dingo Loja: voltar para o launcher ----------
// Instalado pela loja, o Dingo OS roda numa particao OTA e o
// launcher continua guardado na outra. Voltar e so apontar o
// boot para a outra particao e reiniciar - nada e apagado.
// Se a outra particao nao tiver firmware valido (ex.: Dingo OS
// gravado direto pelo cabo, sem loja), avisa e nao reinicia.
#define LOJA_BTN_X (WIN_X + 20)
#define LOJA_BTN_Y (WIN_Y + 190)
#define LOJA_BTN_W (WIN_W - 40)
#define LOJA_BTN_H 40
static String lojaErro = "";
static void drawLoja() {
  int y = WIN_Y + 40;
  drawSkull(120, y + 18, 2, C_WHITE, C_PURPLE);
  textCFit("Voltar pra Dingo Loja?", 120, y + 44, 4, C_WHITE, WIN_W - 20);
  textCFit("A placa reinicia na loja,", 120, y + 76, 2, C_GREY, WIN_W - 20);
  textCFit("sem apagar o Dingo OS.", 120, y + 94, 2, C_GREY, WIN_W - 20);
  const esp_partition_t* atual = esp_ota_get_running_partition();
  const esp_partition_t* outra = esp_ota_get_next_update_partition(NULL);
  char buf[64];
  snprintf(buf, sizeof(buf), "rodando: %s  loja: %s",
           atual ? atual->label : "?", outra ? outra->label : "nenhuma");
  textCFit(buf, 120, y + 114, 2, C_GREEN, WIN_W - 20);
  if (lojaErro.length())
    textCFit(lojaErro.c_str(), 120, y + 132, 2, C_RED_LT, WIN_W - 20);
  tft.fillRoundRect(LOJA_BTN_X, LOJA_BTN_Y, LOJA_BTN_W, LOJA_BTN_H, 8, C_RED);
  tft.drawRoundRect(LOJA_BTN_X, LOJA_BTN_Y, LOJA_BTN_W, LOJA_BTN_H, 8, C_WHITE);
  textCFit("VOLTAR PRA LOJA", 120, LOJA_BTN_Y + 11, 4, C_WHITE, LOJA_BTN_W - 16);
}
static void voltarPraLoja() {
  const esp_partition_t* atual = esp_ota_get_running_partition();
  const esp_partition_t* outra = esp_ota_get_next_update_partition(NULL);
  Serial.printf("[DingoOS] voltar pra loja: atual=%s outra=%s\n",
                atual ? atual->label : "?", outra ? outra->label : "nenhuma");
  uint8_t magic = 0;
  bool valida = outra && outra != atual &&
                esp_partition_read(outra, 0, &magic, 1) == ESP_OK &&
                magic == 0xE9;  // cabecalho de imagem ESP32
  if (!valida) {
    lojaErro = "Loja nao achada na outra particao";
    somErro();
    drawWindowContent();
    return;
  }
  esp_err_t err = esp_ota_set_boot_partition(outra);
  if (err != ESP_OK) {
    lojaErro = String("Falha ao trocar o boot: ") + esp_err_to_name(err);
    somErro();
    drawWindowContent();
    return;
  }
  tft.fillScreen(C_BG);
  drawSkull(120, 110, 4, C_WHITE, C_PURPLE);
  textCFit("Voltando pra", 120, 176, 4, C_WHITE, 220);
  textCFit("Dingo Loja...", 120, 204, 4, C_RED_LT, 220);
  tft.drawRect(0, 0, 240, 320, C_RED);
  somFechar();
  Serial.println("[DingoOS] boot apontado pra loja, reiniciando");
  delay(900);
  ESP.restart();
}
static void lojaTap(int x, int y) {
  if (x >= LOJA_BTN_X && x < LOJA_BTN_X + LOJA_BTN_W &&
      y >= LOJA_BTN_Y && y < LOJA_BTN_Y + LOJA_BTN_H)
    voltarPraLoja();
}

// ---------- Jogos: desenho e logica ----------
static void drawGamesMenu() {
  // Caixa mais larga (196 px) e fonte medida pelo texto: fonte 4 so
  // entra se couber inteira com margem, senao fonte 2. Assim nenhum
  // nome de jogo sai fora da caixa, qualquer que seja o nome.
  int x = WIN_X + 12, y = WIN_Y + 52;
  const int boxW = WIN_W - 24, boxH = 42;
  const char* items[3] = {"BREAKOUT", "CAMPO MINADO", "ALVO (classico)"};
  for (int i = 0; i < 3; i++) {
    int by = y + i * 52;
    tft.fillRoundRect(x, by, boxW, boxH, 8, C_DARK);
    tft.drawRoundRect(x, by, boxW, boxH, 8, APP_COLORS[APP_JOGOS]);
    int font = (tft.textWidth(items[i], 4) <= boxW - 16) ? 4 : 2;
    int ty = by + (font == 4 ? 8 : 13);  // centraliza na caixa de 42 px
    textC(items[i], WIN_X + WIN_W / 2, ty, font, C_WHITE);
  }
  char rec[56];
  if (profileMinesBestSec > 0)
    snprintf(rec, sizeof(rec), "Recordes %s: Breakout %d | Minas %d vit. %ds",
             profileFolder.c_str(), profileBreakoutRecord,
             profileMinesWins, profileMinesBestSec);
  else
    snprintf(rec, sizeof(rec), "Recordes %s: Breakout %d | Minas %d vit.",
             profileFolder.c_str(), profileBreakoutRecord, profileMinesWins);
  // Encurta ate caber na largura da janela, sem sair da caixa.
  String recS = String(rec);
  while (recS.length() > 4 && tft.textWidth(recS.c_str(), 2) > WIN_W - 16)
    recS.remove(recS.length() - 1);
  textC(recS.c_str(), 120, y + 3 * 52 + 4, 2, C_GREY);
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
  snprintf(buf, sizeof(buf), "Pontos %d   Vidas %d   Recorde %d",
           brScore, brLives, profileBreakoutRecord);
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
    const char* fim = brLives > 0 ? "VOCE VENCEU!" : "FIM DE JOGO";
    int fimFont = (tft.textWidth(fim, 4) <= 144) ? 4 : 2;
    textC(fim, 120, fimFont == 4 ? 160 : 165, fimFont, C_WHITE);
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
        if (brScore > profileBreakoutRecord) {
          profileBreakoutRecord = brScore;
          profileDirty = true;  // grava no perfil ao fim da partida
        }
        brVY = -brVY;
        somNota(1400, 40);
        goto bricksDone;
      }
    }
  bricksDone:
  if (brBallY > bottom) {
    brLives--;
    somErro();
    if (brLives <= 0) {
      brOver = true; brRunning = false;
      if (profileDirty) profileSaveSoon();
    }
    else { brBallX = 120; brBallY = BR_TOP + 96; brVX = 1.6f; brVY = -2.2f; }
  }
  bool anyLeft = false;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 6; c++) anyLeft |= brBricks[r][c];
  if (!anyLeft) {
    brOver = true; brRunning = false; somPonto();
    if (profileDirty) profileSaveSoon();
  }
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
  textCFit(buf, 120, WIN_Y + 36, 2, C_YELLOW, WIN_W - 16);
  if (profileMinesBestSec > 0)
    snprintf(buf, sizeof(buf), "recorde: %d vit. | melhor %ds",
             profileMinesWins, profileMinesBestSec);
  else
    snprintf(buf, sizeof(buf), "recorde: %d vitoria(s)", profileMinesWins);
  textCFit(buf, 120, WIN_Y + 52, 2, C_GREY, WIN_W - 16);
  const uint16_t numCols[9] = {C_WHITE, C_CYAN, C_GREEN, C_RED_LT, C_PURPLE,
                               C_ORANGE, C_YELLOW, C_WHITE, C_GREY};
  for (int r = 0; r < MN_N; r++)
    for (int c = 0; c < MN_N; c++) {
      int x = MN_X + c * MN_CELL, y = MN_Y + r * MN_CELL;
      if (mnOpen[r][c]) {
        tft.fillRect(x + 1, y + 1, MN_CELL - 2, MN_CELL - 2, C_DARK);
        if (mnMine[r][c]) {
          tft.fillCircle(x + MN_CELL / 2, y + MN_CELL / 2, 6, C_RED);
          textC("*", x + MN_CELL / 2, y + 2, 2, C_WHITE);
        } else {
          int n = mnNeighbors(r, c);
          if (n) {
            char s[2] = {(char)('0' + n), 0};
            textC(s, x + MN_CELL / 2, y + 2, 2, numCols[n]);
          }
        }
      } else {
        tft.fillRoundRect(x + 1, y + 1, MN_CELL - 2, MN_CELL - 2, 3, C_PANEL);
        tft.drawRoundRect(x + 1, y + 1, MN_CELL - 2, MN_CELL - 2, 3, C_GREY);
        if (mnFlag[r][c]) {
          tft.fillTriangle(x + 5, y + 4, x + 5, y + 12, x + 13, y + 8, C_RED);
          tft.drawFastVLine(x + 5, y + 4, 12, C_WHITE);
        }
      }
    }
  if (mnOver) {
    int by = MN_Y + MN_N * MN_CELL + 4;
    textCFit(mnWin ? "VOCE VENCEU! toque p/ de novo" : "BOOM! toque p/ de novo",
             120, by, 2, mnWin ? C_GREEN : C_RED_LT, WIN_W - 16);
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
    case APP_CLIMA: drawClima(); break;
    case APP_LOJA: drawLoja(); break;
    case APP_SCRIPT: drawScript(); break;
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
  String notePath = profileNotePath();  // nota propria do perfil logado
  if (sdOk) {
    sdBus();
    File f = SD.open(notePath);
    if (f) {
      while (f.available() && initial.length() < 480) initial += (char)f.read();
      f.close();
    }
    touchBus();
  }
  openApp = APP_NONE;
  openKeyboard(KB_EDITOR, "Editor", initial, false, 480);
  Serial.printf("[DingoOS] Editor aberto %s, %d caracteres\n",
                notePath.c_str(), initial.length());
}
static void openWindow(AppId app) {
  if (app == APP_EDITOR) { startOpen = false; openEditor(); somAbrir(); return; }
  openApp = app;
  startOpen = false;
  if (app == APP_ARQUIVOS) { dirPage = 0; refreshDir(); }
  if (app == APP_PLAYER) refreshTracks();
  if (app == APP_JOGOS) gameMode = GM_MENU;
  if (app == APP_CLIMA && !climaTemDados) climaRequestFetch();
  if (app == APP_SCRIPT) dsAppOpen();
  drawDesktop();
  drawWindowFrame();
  drawWindowContent();
  somAbrir();
  Serial.printf("[DingoOS] janela aberta: %s heap=%lu\n", APP_NAMES[app],
                (unsigned long)ESP.getFreeHeap());
}
static void closeWindow() {
  if (profileDirty) profileSaveSoon();  // recorde do Breakout no perfil
  openApp = APP_NONE;
  gameMode = GM_MENU;
  drawDesktop();
  somFechar();
  Serial.println("[DingoOS] janela fechada");
}
static void drawStartMenu() {
  int mx = 0, mh = 40 + APP_COUNT * 19 + 6, my = 286 - mh, mw = 176;
  tft.fillRoundRect(mx, my, mw, mh, 6, C_PANEL);
  tft.drawRoundRect(mx, my, mw, mh, 6, C_RED);
  tft.fillRect(mx, my, mw, 40, C_RED);
  drawSkull(mx + 24, my + 18, 1, C_WHITE, C_PURPLE);
  textL(truncStr(userName, 12).c_str(), mx + 44, my + 6, 4, C_WHITE);
  textL("Dingo OS v2.0", mx + 44, my + 26, 2, 0xFDB8);
  for (int i = 0; i < APP_COUNT; i++) {
    int iy = my + 46 + i * 19;
    tft.fillCircle(mx + 16, iy + 7, 6, APP_COLORS[i]);
    textL(APP_NAMES[i], mx + 30, iy, 2, C_WHITE);
  }
}

// ---------- Matrix ----------
static void startMatrix() {
  volumeOpen = false;
  if (screen != SCR_MATRIX) screenAntesMatrix = screen;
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
  Serial.printf("[DingoOS] protetor Matrix heap=%lu barramento=%d toque=%d\n",
                (unsigned long)ESP.getFreeHeap(), (int)busOwner, touchOk ? 1 : 0);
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
      int pages = max(1, (dirCount + 5) / 6);
      dirPage = (dirPage + 1) % pages;
      drawWindowContent(); somClique();
    }
    return;
  }
  int row = (y - (ly + 22)) / 24;
  int idx = dirPage * 6 + row;
  if (row >= 0 && row < 6 && idx < dirCount && y >= ly + 22 && y < by) {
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
  int kx0 = WIN_X + 14, ky0 = WIN_Y + 44 + 48;
  int c = (x - kx0) / 49, r = (y - ky0) / 37;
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
  int cy = WIN_Y + WIN_H - 60;
  // lista de faixas
  int row = (y - (ly + 70)) / 17;
  if (row >= 0 && row < 4 && row < trackCount && y >= ly + 70 && y < cy) {
    if (playerPlayTrack(row)) drawWindowContent();
    return;
  }
  // controles
  if (y >= cy && y < cy + 24) {
    int btn = (x - lx) / 40;
    if (btn < 0 || btn > 4) return;
    switch (btn) {
      case 0: if (trackIdx > 0 && playerPlayTrack(trackIdx - 1)) {} break;
      case 1:
        if (playerPlaying) {
          playerPaused = !playerPaused;
          if (playerPaused) somSilencio();
          else somCentro();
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
  int vy = cy + 28;
  if (y >= vy - 4 && y < vy + 20 && x >= lx + 36 && x <= lx + 118) {
    definirVolume(map(x, lx + 36, lx + 118, 0, 100));
    drawWindowContent();
    drawTaskbar();
  }
}
static void wifiTap(int x, int y) {
  int lx = WIN_X + 12, ly = WIN_Y + 42;
  int by = WIN_Y + WIN_H - 34;
  if (y >= by && y < by + 26) {
    if (x < lx + 96) {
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
    if (idx >= 0 && idx < 3 && y >= my && x >= WIN_X + 12 && x < WIN_X + WIN_W - 12) {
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
        uint32_t secs = (millis() - mnStartMs) / 1000;
        if (secs == 0) secs = 1;
        profileMinesWins++;
        if (profileMinesBestSec == 0 || (int)secs < profileMinesBestSec)
          profileMinesBestSec = (int)secs;
        profileSaveSoon();  // recorde no perfil do cartao
        somPonto();
        Serial.printf("[DingoOS] Campo Minado: venceu em %lus! vitorias=%d melhor=%ds\n",
                      (unsigned long)secs, profileMinesWins, profileMinesBestSec);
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
    case APP_CLIMA: climaTap(x, y); break;
    case APP_LOJA: lojaTap(x, y); break;
    case APP_SCRIPT: scriptTap(x, y); break;
    case APP_CONFIG: {
      int bx = WIN_X + 14, by = WIN_Y + 48 + 134;
      if (x >= bx && x < bx + 150 && y >= by && y < by + 28) {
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
  profileLoadForUser(userName);  // pastinha, volume, nota e recordes do SD
  configSaveSoon();              // sessao nova no /DINGOOS/CONFIG.TXT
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
  String notePath = profileNotePath();  // nota propria do perfil logado
  if (sdOk && !backupOpen) {
    sdBus();
    if (profileDir.length()) {
      if (!SD.exists("/PERFIS")) SD.mkdir("/PERFIS");
      if (!SD.exists(profileDir)) SD.mkdir(profileDir);
    } else if (!SD.exists("/NOTAS")) SD.mkdir("/NOTAS");
    File f = SD.open(notePath, FILE_WRITE);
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
  textC(truncStr(notePath, 34).c_str(), 120, 212, 2, C_GREY);
  tft.drawRect(0, 0, 240, 320, C_RED);
  if (ok) somPonto(); else somErro();
  Serial.printf("[DingoOS] Editor %s %s (%d caracteres)\n",
                ok ? "salvou no SD" : "FALHOU", notePath.c_str(), kbText.length());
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
  if (kbPurpose == KB_SCRIPT) {
    // O texto editado vira o script atual nos tres caminhos;
    // SALVAR grava no SD, RODAR executa, VOLTAR so guarda na memoria.
    snprintf(dsCurrent, sizeof(dsCurrent), "%s", kbText.c_str());
    dsCurrentName = "Meu script";
    if (act == 4) { dsRunCurrent(); return; }
    if (act == 3) {
      bool ok = dsSaveToSd();
      dsStatus = ok ? "salvo em /SCRIPTS/MEU.DS"
                    : (sdOk ? "nao salvou no SD" : "sem SD: ficou na memoria");
      if (ok) dsCurrentName = "Meu script (SD)";
    }
    screen = SCR_DESKTOP;
    openApp = APP_SCRIPT;
    drawDesktop();
    drawWindowFrame();
    drawWindowContent();
    somFechar();
    return;
  }
}

// ---------- Toque geral ----------
static void handleTap(int x, int y) {
  lastTouchMs = millis();
  if (dsCanvasActive) {
    // Script em tela cheia: PARAR no canto, resto e toque pro script.
    if (dsCanvasDone) { dsCloseCanvas(); return; }
    if (x >= 190 && y < 32) {
      dsStop(&dsState);
      dsCanvasDone = true;
      dsCanvasFinishBar();
      Serial.println("[DingoOS] DingoScript parado no botao PARAR");
      return;
    }
    dsTouch(&dsState, x, y);
    return;
  }
  if (screen == SCR_MATRIX) {
    if (screenAntesMatrix == SCR_KEYBOARD) {
      screen = SCR_KEYBOARD;
      drawKeyboard();
    } else {
      screen = SCR_DESKTOP;
      drawDesktop();
      if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
    }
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
    int mh = 40 + APP_COUNT * 19 + 6, my = 286 - mh;
    if (x < 176 && y >= my + 46 && y < my + 46 + APP_COUNT * 19) {
      openWindow((AppId)((y - (my + 46)) / 19));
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
    if (abs(x - cx) <= 39 && abs(y - cy) <= 32) {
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
#define BOOT_LINE_H 10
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
  if (sdOk) {
    sdEnsureDirsAndExample();  // cria pastas e WAV exemplo
    configLoadFromSd();        // /DINGOOS/CONFIG.TXT manda no boot
  }

  // Aplicativos um a um
  bootTermLine("Arquivos", "OK");
  bootTermLine("Jogos", "OK");
  bootTermLine("Calculadora", "OK");
  bootTermLine("Editor", "OK");
  bootTermLine("DingoScript", "OK");
  bootTermLine("Synth", "OK");
  bootTermLine("Dingoamp", "OK");
  bootTermLine("Wi-Fi", "OK");
  bootTermLine("Sistema", "OK");
  bootTermLine("Config", cfgFromSd ? "SD" : (cfgCreatedOnSd ? "novo" : "OK"));
  bootTermLine("Pagina web", "OK");
  bootTermLine("Clima", "OK");
  bootTermLine("Backup secreto", "OK");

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
                        APP_SISTEMA, APP_CONFIG, APP_CLIMA, APP_SCRIPT};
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
    configLoadFromSd();  // cartao novo: recria CONFIG.TXT da NVS/runtime
    if (userName.length()) profileLoadForUser(userName);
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
  else if (line == "matrix") { startMatrix(); }
  else if (line == "script") {
    // Bancada: roda a Chuva de estrelas sem precisar tocar na tela.
    if (screen == SCR_DESKTOP && !dsCanvasActive) {
      snprintf(dsCurrent, sizeof(dsCurrent), "%s", DS_EXAMPLES[1]);
      dsCurrentName = DS_EXAMPLE_NAMES[1];
      dsRunCurrent();
    } else {
      Serial.println("[DingoOS] script: entre no desktop primeiro");
    }
  }
  else if (line == "script parar") {
    if (dsCanvasActive) { dsStop(&dsState); dsCanvasDone = true; dsCanvasFinishBar(); }
  }
  else if (line == "acordar") { handleTap(120, 160); }
  else if (line == "status") {
    Serial.printf("[DingoOS] status tela=%d barramento=%d toque=%d backup=%d heap=%lu\n",
                  (int)screen, (int)busOwner, touchOk ? 1 : 0,
                  backupOpen ? 1 : 0, (unsigned long)ESP.getFreeHeap());
  }
  else if (line == "clima") {
    Serial.printf("[DingoOS] Clima %s %sC %s fonte=%s erro=%s\n",
                  climaTemDados ? "OK" : "sem dados", climaTemp, climaCond,
                  climaFonte, climaErro);
    climaRequestFetch();
  }
  else if (line == "config") {
    Serial.printf("[DingoOS] config fonte=%s rede=%s sessao=%s volume=%d%%%s clima=%s perfil=%s recordeBreakout=%d vitoriasMines=%d melhorMines=%ds\n",
                  sdOk && cfgRuntimeLoaded ? "/DINGOOS/CONFIG.TXT" : "NVS reserva",
                  cfgWifiSsid.length() ? cfgWifiSsid.c_str() : "(sem rede)",
                  userName.length() ? userName.c_str() : "(sem sessao)",
                  sysVolume, sysMuted ? " MUDO" : "",
                  climaUrl[0] ? "link salvo" : "desativado",
                  profileDir.length() ? profileDir.c_str() : "(sem perfil)",
                  profileBreakoutRecord, profileMinesWins, profileMinesBestSec);
  }
  else if (line.startsWith("perfil ")) {
    String nome = line.substring(7); nome.trim();
    if (nome.length()) {
      userName = nome.substring(0, 12);
      prefs.begin("dingoos", false);
      prefs.putString("user", userName);
      prefs.end();
      profileLoadForUser(userName);
      configSaveSoon();
      if (screen == SCR_DESKTOP) {
        drawDesktop();
        if (openApp != APP_NONE) { drawWindowFrame(); drawWindowContent(); }
      }
    }
  }
  else if (line == "sdinfo") sdInfoCommand();
  else if (line == "listar") sdListAll();
  else if (line == "FORMATAR SD") sdFormatCommand();
  else if (line.startsWith("UPLOAD ")) sdUploadCommand(line);
  else if (line.startsWith("REMOVER ")) sdRemoveCommand(line);
  else if (line == "ajuda") {
    Serial.println("[DingoOS] comandos: t | web | clima | config | perfil NOME | matrix | acordar | script | script parar | status | sdinfo | listar | FORMATAR SD | UPLOAD /MUSICAS/NOME.WAV tamanho crc32hex | REMOVER /MUSICAS/NOME.WAV");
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

  String saved;
  if (cfgRuntimeLoaded) saved = userName;  // sessao do CONFIG.TXT
  else {
    prefs.begin("dingoos", true);
    saved = prefs.getString("user", "");
    prefs.end();
  }
  lastTouchMs = millis();
  climaLoad();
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
  sdConfigFlush();  // config/perfil adiados pelo Backup Secreto

  // Player primeiro: le um pedaco do SD e toca (toque entre pedacos)
  playerStep();

  // DingoScript roda em fatias curtas: nao trava toque nem o sistema.
  if (dsCanvasActive && !dsCanvasDone) {
    static uint32_t lastPararMs = 0;
    int pcAntes = dsState.pc;
    dsStep(&dsState);
    lastTouchMs = millis();  // rodando nao e inatividade: sem Matrix
    if (dsState.finished) {
      dsCanvasDone = true;
      dsCanvasFinishBar();
    } else if (dsState.pc != pcAntes && now - lastPararMs > 200) {
      lastPararMs = now;
      dsDrawPararButton();  // desenho do script pode cobrir o botao
    }
  }

  // Autocura do barramento toque/SD: upload do Backup Secreto abortado
  // pelo navegador (aba fechada, hotspot caiu) nao pode deixar o SD dono
  // do barramento para sempre, senao o toque morre e a Matrix nao acorda.
  if (backupOpen && now - backupUltimoPedacoMs > 10000) {
    backupFile.close();
    backupOpen = false;
    SD.remove(backupPath);
    backupFalhar("Envio interrompido: nada ficou pela metade no cofre.");
    webRetomarPlayer(backupRetomarPlayer);
    backupRetomarPlayer = false;
    Serial.println("[DingoOS] Backup secreto: upload travado abortado, toque de volta");
  }
  if (busOwner != BUS_TOUCH && !backupOpen) touchBus();
  // Na Matrix, reinicia o toque de tempos em tempos por seguranca
  static uint32_t lastTouchHealMs = 0;
  if (screen == SCR_MATRIX && now - lastTouchHealMs > 2000) {
    lastTouchHealMs = now;
    if (!backupOpen) { busOwner = BUS_NONE; touchBus(); }
  }

  int sx, sy, rx, ry;
  bool touched = readTouch(sx, sy, rx, ry);
  if (touched) lastTouchMs = now;  // dedo na tela e atividade, nao inatividade
  // Matrix acorda com qualquer nivel de toque, nao so na borda de subida
  if (touched && screen == SCR_MATRIX) {
    lastTouchMs = now;
    handleTap(sx, sy);
    wasTouched = true;
    delay(5);
    return;
  }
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
  webLoopCheck();
  climaLoopCheck();
  if (climaDirty) {
    climaDirty = false;
    if (screen == SCR_DESKTOP && !volumeOpen && !startOpen && !dsCanvasActive) {
      if (openApp == APP_CLIMA) drawWindowContent();
      else if (openApp == APP_NONE) drawDesktop();
    }
  }  // pagina web na porta 80 quando conectado

  // Idle com now fresco e diferenca SINALIZADA: handleTap grava
  // lastTouchMs=millis() depois do now do inicio do loop; com subtracao
  // sem sinal isso estourava para um numero gigante e a Matrix abria
  // no toque, em qualquer coisa. Descanso so apos 30s sem toque mesmo.
  now = millis();
  int32_t ociosoMs = (int32_t)(now - lastTouchMs);
  if (!touched && !backupOpen && screen == SCR_DESKTOP && !volumeOpen &&
      !playerPlaying && !dsCanvasActive && ociosoMs > 30000)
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
    // so o tempo, no cabecalho do Dingoamp
    tft.fillRect(WIN_X + 136, WIN_Y + 46, 68, 16, TFT_BLACK);
    textLFit(playerTimeStr().c_str(), WIN_X + 136, WIN_Y + 46,
             2, C_GREY, 68);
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
    if (!startOpen && !dsCanvasActive) drawClock();
  }
  delay(5);
}
