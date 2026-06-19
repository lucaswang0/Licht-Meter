#include <Arduino.h>
#include <Wire.h>
#include "Adafruit_AS7341.h"
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Preferences.h>
#include <ArduinoJson.h>

// === Pin-Definitionen ===
const int I2C_SDA = 3;
const int I2C_SCL = 2;

#define TFT_SCLK    21
#define TFT_MOSI    20
#define TFT_RST     10
#define TFT_DC       9
#define TFT_CS       8
#define LED_OUT_PIN  0

#define BTN_FREEZE   4
#define BTN_MODE     5
#define BTN_LOG      6

// === Objekte ===
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
Adafruit_AS7341 as7341;

// === Display-Canvases (240x320px, Portrait, rotation=0) ===
// y=0   h=48   Header "Spektrum" (textSize=3, Regenbogen, 10px Luft unten)
// y=48  h=86   PPFD: Label oben, Balken, Wert unten
// y=134 h=36   R:B (Zeile 1) + SAT/PAUSE (Zeile 2, farbig)
// y=170 h=75   Blau-Anteil (Balken + grosse %)
// y=245 h=75   Rot-Anteil  (Balken + grosse %)
// -> y=320 ok
GFXcanvas16 canvasHeader(240, 48);
GFXcanvas16 canvasPPFD(240, 86);
GFXcanvas16 canvasRB(240, 36);
GFXcanvas16 canvasBlau(240, 75);
GFXcanvas16 canvasRot(240, 75);
GFXcanvas16 canvasSpecRow(240, 34);

// === Sensor-Konfiguration ===
const as7341_color_channel_t CH_ENUM[8] = {
  AS7341_CHANNEL_415nm_F1, AS7341_CHANNEL_445nm_F2,
  AS7341_CHANNEL_480nm_F3, AS7341_CHANNEL_515nm_F4,
  AS7341_CHANNEL_555nm_F5, AS7341_CHANNEL_590nm_F6,
  AS7341_CHANNEL_630nm_F7, AS7341_CHANNEL_680nm_F8,
};

const uint16_t RAINBOW[8] = {
  0x780F, 0x001F, 0x03FF, 0x07E0,
  0xAFE0, 0xFC00, 0xF800, 0xC000,
};

// === MLR-Koeffizienten fuer PPFD-Berechnung ===
// Rahman et al. (2025), doi:10.20944/preprints202504.1750.v1, Table 6
// GAIN_1X, ATIME=35, ASTEP=999 (100ms), R2=0.9998
const float MLR_B0  = -1.83008f;
const float MLR_B[8] = {
  -0.10893f, -0.19323f,  0.149401f, 0.234282f,
   0.019283f, -0.162300f, 0.133297f, 0.087622f,
};

const float PPFD_MAX = 1000.0f;
const unsigned long READ_INTERVAL_MS = 1000;
unsigned long lastRead = 0;

// === Freeze-Status ===
bool frozen         = false;
bool spectrumMode   = false;
bool lastDisplayMode = false;

// === Logging ===
Preferences preferences;
const char* LOG_NAMESPACE = "lichtmeter";
const int MAX_RECORDS = 1000;

static uint16_t lastCh[8] = {0};
static float lastPpfd = 0.0f;
static uint8_t lastBluePct = 0;
static uint8_t lastRedPct = 0;
static bool lastSatStatus = false;
bool lastBtnState   = HIGH;
bool lastBtnMode    = HIGH;
unsigned long lastDebounceFreeze = 0;
unsigned long lastDebounceMod = 0;
float lastRb  = 0.0f;
bool  lastSat = false;

// === Logging Funktionen ===

void logMeasurement(uint16_t* ch, float ppfd, float rb, uint8_t bluePct, uint8_t redPct, bool sat) {
  preferences.begin(LOG_NAMESPACE, false);
  int count = preferences.getInt("count", 0);

  if (count >= MAX_RECORDS) {
    Serial.println("Speicher voll!");
    preferences.end();
    return;
  }

  StaticJsonDocument<256> doc;
  doc["t"] = millis() / 1000;
  doc["p"] = ppfd;
  doc["r"] = rb;
  doc["b"] = bluePct;
  doc["a"] = redPct;
  doc["s"] = sat;
  for (int i = 0; i < 8; i++) {
    doc["f"][i] = ch[i];
  }

  String json;
  serializeJson(doc, json);
  preferences.putString(("r" + String(count)).c_str(), json);
  preferences.putInt("count", count + 1);
  preferences.end();

  Serial.println("Datensatz gespeichert (" + String(count + 1) + "/" + String(MAX_RECORDS) + ")");
}

void printStats() {
  preferences.begin(LOG_NAMESPACE, true);
  int count = preferences.getInt("count", 0);
  preferences.end();

  int freeSpace = (MAX_RECORDS - count) * 100;
  Serial.println("\n=== Logging Statistik ===");
  Serial.println("Gespeicherte Saetze: " + String(count) + "/" + String(MAX_RECORDS));
  Serial.println("Speicher verfuegbar: " + String(MAX_RECORDS - count) + " Saetze");
  Serial.println("Auslastung: " + String((count * 100) / MAX_RECORDS) + "%\n");
}

void transferData() {
  preferences.begin(LOG_NAMESPACE, true);
  int count = preferences.getInt("count", 0);

  Serial.println("\n=== Datenuebertragung Start ===");
  Serial.println("DATENSAETZE:" + String(count));
  Serial.println("\nErklaerung der Felder:");
  Serial.println("  t  = Zeitstempel (Sekunden seit Start)");
  Serial.println("  p  = PPFD (umol/m2/s)");
  Serial.println("  r  = R:B Ratio (Rot/Blau)");
  Serial.println("  b  = Blau-Anteil (%)");
  Serial.println("  a  = Rot-Anteil (%)");
  Serial.println("  s  = Saturation (1=ja, 0=nein)");
  Serial.println("  f  = Spektrum-Kanaele [F1-415nm, F2-445nm, F3-480nm, F4-515nm, F5-555nm, F6-590nm, F7-630nm, F8-680nm]\n");

  for (int i = 0; i < count; i++) {
    String json = preferences.getString(("r" + String(i)).c_str(), "");
    Serial.println(json);
  }

  Serial.println("\n=== Datenuebertragung Ende ===\n");
  preferences.end();
}

void clearData() {
  preferences.begin(LOG_NAMESPACE, false);
  preferences.clear();
  preferences.putInt("count", 0);
  preferences.end();
  Serial.println("Alle Daten geloescht!");
  printStats();
}

void handleSerialCommands() {
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();

    if (cmd == "LOG") {
      transferData();
    } else if (cmd == "CLEAR") {
      clearData();
    } else if (cmd == "STATS") {
      printStats();
    } else if (cmd == "HELP") {
      Serial.println("\n=== Befehle ===");
      Serial.println("LOG   - Alle Daten uebertragen");
      Serial.println("CLEAR - Alle Daten loeschen");
      Serial.println("STATS - Statistik anzeigen");
      Serial.println("HELP  - Diese Hilfe\n");
    }
  }
}

// === Hilfsfunktionen ===

// PPFD: "PPFD" oben zentriert, Balken, Wert unten zentriert
void drawPPFD(float ppfd, bool sat) {
  canvasPPFD.fillScreen(ST77XX_BLACK);

  // Label "PPFD" (textSize=2 -> 12px/Zeichen, 16px hoch), linksbuendig
  canvasPPFD.setTextSize(2);
  canvasPPFD.setTextColor(ST77XX_YELLOW);
  canvasPPFD.setCursor(10, 1);
  canvasPPFD.print("PPFD");

  // Balken (volle Breite)
  const int bX = 6, bY = 18, bW = 228, bH = 22;
  uint16_t barColor = sat ? ST77XX_RED : ST77XX_GREEN;
  float frac = ppfd / PPFD_MAX;
  if (frac > 1.0f) frac = 1.0f;
  if (frac < 0.0f) frac = 0.0f;
  canvasPPFD.drawRect(bX, bY, bW, bH, ST77XX_YELLOW);
  int fillW = (int)(frac * (bW - 2));
  if (fillW > 0) canvasPPFD.fillRect(bX + 1, bY + 1, fillW, bH - 2, barColor);

  // Wert (textSize=4 -> 24px/Zeichen, 32px hoch), linksbuendig x=10
  char buf[8];
  snprintf(buf, sizeof(buf), "%d", (int)ppfd);
  canvasPPFD.setTextSize(4);
  canvasPPFD.setTextColor(ST77XX_YELLOW);
  canvasPPFD.setCursor((240 - (int)strlen(buf) * 24) / 2, 42);
  canvasPPFD.print(buf);

  tft.drawRGBBitmap(0, 48, canvasPPFD.getBuffer(), 240, 86);
}

// R:B-Zeile: Zeile 1 = Wert (textSize=2), Zeile 2 = SAT/PAUSE farbig
void drawRB(float rb, bool sat, bool paused) {
  canvasRB.fillScreen(ST77XX_BLACK);

  char buf[16];
  snprintf(buf, sizeof(buf), "R:B = %.2f", rb);
  canvasRB.setTextSize(2);
  canvasRB.setTextColor(ST77XX_BLUE);
  canvasRB.setCursor(6, 1);
  canvasRB.print(buf);

  if (sat) {
    canvasRB.setTextColor(ST77XX_RED);
    canvasRB.setCursor(6, 19);
    canvasRB.print("SAT!");
  }
  if (paused) {
    canvasRB.setTextColor(ST77XX_YELLOW);
    canvasRB.setCursor(240 - 5 * 12, 19);  // rechtsbuendig
    canvasRB.print("PAUSE");
  }

  tft.drawRGBBitmap(0, 134, canvasRB.getBuffer(), 240, 36);
}

// Farb-Abschnitt: nur Balken + grosse Prozentzahl, kein Textlabel
void drawColorSection(GFXcanvas16* canvas, int y_tft,
                      uint8_t pct, uint16_t color) {
  canvas->fillScreen(ST77XX_BLACK);

  // Balken (volle Breite)
  const int bX = 6, bW = 228, bH = 14;
  canvas->drawRect(bX, 0, bW, bH, ST77XX_WHITE);
  int fillW = (int)((float)pct / 100.0f * (bW - 2));
  if (fillW > 0) canvas->fillRect(bX + 1, 1, fillW, bH - 2, color);

  // Grosse Zahl: textSize=4 -> 24px/Zeichen, 32px hoch, linksbuendig x=10
  char buf[6];
  snprintf(buf, sizeof(buf), "%d%%", pct);
  canvas->setTextSize(4);
  canvas->setTextColor(color);
  canvas->setCursor((240 - (int)strlen(buf) * 24) / 2, 20);
  canvas->print(buf);

  tft.drawRGBBitmap(0, y_tft, canvas->getBuffer(), 240, 75);
}

// Spektrum-Ansicht: alle 8 Kanäle mit Row-Canvas
void drawSpectrum(uint16_t* ch) {
  const char* labels[8] = {"F1 415nm", "F2 445nm", "F3 480nm", "F4 515nm",
                           "F5 555nm", "F6 590nm", "F7 630nm", "F8 680nm"};
  uint16_t colors[8] = {0x780F, 0x001F, 0x03FF, 0x07E0,
                        0xAFE0, 0xFC00, 0xF800, 0xC000};

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (ch[i] > maxVal) maxVal = ch[i];

  // If signal too weak (dark), use high reference so bars stay small
  if (maxVal < 5) maxVal = 5000;

  for (int i = 0; i < 8; i++) {
    canvasSpecRow.fillScreen(ST77XX_BLACK);

    canvasSpecRow.setTextSize(1);
    canvasSpecRow.setTextColor(ST77XX_WHITE);
    canvasSpecRow.setCursor(4, 0);
    canvasSpecRow.print(labels[i]);

    int bX = 75, bY = 1, bW = 160, bH = 18;
    canvasSpecRow.drawRect(bX, bY, bW, bH, ST77XX_WHITE);
    int pct = (int)((float)ch[i] / maxVal * 100.0f);
    int fillW = (int)((float)pct / 100.0f * (bW - 2));
    if (fillW > 0) canvasSpecRow.fillRect(bX + 1, bY + 1, fillW, bH - 2, colors[i]);

    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    canvasSpecRow.setTextSize(1);
    canvasSpecRow.setTextColor(colors[i]);
    canvasSpecRow.setCursor(238 - (int)strlen(buf) * 6, 5);
    canvasSpecRow.print(buf);

    int y_tft = 48 + i * 34;
    tft.drawRGBBitmap(0, y_tft, canvasSpecRow.getBuffer(), 240, 34);
  }
}

// === Setup ===
void setup() {
  Serial.begin(115200);
  Wire.begin(I2C_SDA, I2C_SCL);

  pinMode(LED_OUT_PIN, OUTPUT);
  digitalWrite(LED_OUT_PIN, LOW);

  pinMode(BTN_FREEZE, INPUT_PULLUP);
  pinMode(BTN_MODE,   INPUT_PULLUP);
  pinMode(BTN_LOG,    INPUT_PULLUP);

  if (!as7341.begin()) {
    Serial.println("AS7341: nicht gefunden - Verkabelung prüfen!");
    while (1) delay(100);
  }
  Serial.println("AS7341: gefunden");

  as7341.setATIME(35);
  as7341.setASTEP(999);
  as7341.setGain(AS7341_GAIN_1X);

  SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);
  tft.init(240, 320);
  tft.setRotation(0);  // Portrait 240x320 (Display 90° nach links gedreht)
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);

  // Header: "Spektrum" textSize=3 (18px/Zeichen, 24px hoch), Regenbogenfarben
  // 8 Zeichen * 18px = 144px -> Startx = (240-144)/2 = 48, Starty = (38-24)/2 = 7
  canvasHeader.fillScreen(ST77XX_BLACK);
  canvasHeader.setTextSize(3);
  const char* title = "Spektrum";
  int x = (240 - (int)strlen(title) * 18) / 2;
  for (size_t i = 0; i < strlen(title); i++) {
    canvasHeader.setTextColor(RAINBOW[i % 8]);
    canvasHeader.setCursor(x, 7);
    canvasHeader.print(title[i]);
    x += 18;
  }
  tft.drawRGBBitmap(0, 0, canvasHeader.getBuffer(), 240, 48);

  printStats();
  Serial.println("Befehle: LOG, CLEAR, STATS, HELP");
}

// === Loop ===
void loop() {
  // Freeze-Taster: jede Iteration pruefen
  bool btnNow = digitalRead(BTN_FREEZE);
  if (btnNow == LOW && lastBtnState == HIGH &&
      millis() - lastDebounceFreeze > 200) {
    frozen = !frozen;
    lastDebounceFreeze = millis();
    if (!spectrumMode) drawRB(lastRb, lastSat, frozen);
  }
  lastBtnState = btnNow;

  // Serial Befehle verarbeiten
  handleSerialCommands();

  // Mode-Taster (GPIO5): Toggle Spectrum/Summary (nur wenn nicht gefroren)
  bool btnMode = digitalRead(BTN_MODE);
  if (btnMode == LOW && lastBtnMode == HIGH &&
      millis() - lastDebounceMod > 200 && !frozen) {
    spectrumMode = !spectrumMode;
    lastDebounceMod = millis();
  }
  lastBtnMode = btnMode;

  // Log-Taster (GPIO6): Speichere aktuelle Daten
  static unsigned long lastDebounceLog = 0;
  static bool lastBtnLog = HIGH;
  bool btnLog = digitalRead(BTN_LOG);
  if (btnLog == LOW && lastBtnLog == HIGH &&
      millis() - lastDebounceLog > 200) {
    logMeasurement(lastCh, lastPpfd, lastRb, lastBluePct, lastRedPct, lastSat);
    lastDebounceLog = millis();
  }
  lastBtnLog = btnLog;

  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  if (!as7341.readAllChannels()) {
    Serial.println("AS7341: Lesefehler!");
    return;
  }

  uint16_t ch[8];
  for (int i = 0; i < 8; i++) ch[i] = as7341.getChannel(CH_ENUM[i]);

  float ppfd = MLR_B0;
  for (int i = 0; i < 8; i++) ppfd += MLR_B[i] * (float)ch[i];
  if (ppfd < 0.0f) ppfd = 0.0f;

  uint32_t parSum = 0;
  for (int i = 0; i < 8; i++) parSum += ch[i];

  uint32_t blueSum = (uint32_t)ch[0] + ch[1] + ch[2];
  uint32_t redSum  = (uint32_t)ch[6] + ch[7];

  float rb = (parSum > 500 && blueSum > 0) ? (float)redSum / blueSum : 0.0f;

  uint8_t bluePct = (parSum > 500) ? (uint8_t)((float)blueSum / parSum * 100.0f) : 0;
  uint8_t redPct  = (parSum > 500) ? (uint8_t)((float)redSum  / parSum * 100.0f) : 0;

  bool sat = false;
  for (int i = 0; i < 8; i++) {
    if (ch[i] > 60000) sat = true;
  }


  for (int i = 0; i < 8; i++) lastCh[i] = ch[i];
  lastPpfd = ppfd;
  lastBluePct = bluePct;
  lastRedPct = redPct;
  lastSatStatus = sat;
  lastRb  = rb;
  lastSat = sat;

  // Only clear screen when mode changes
  if (spectrumMode != lastDisplayMode) {
    tft.fillScreen(ST77XX_BLACK);
    lastDisplayMode = spectrumMode;
  }

  if (!frozen) {
    if (spectrumMode) {
      tft.drawRGBBitmap(0, 0, canvasHeader.getBuffer(), 240, 48);
      drawSpectrum(ch);
    } else {
      drawPPFD(ppfd, sat);
      drawRB(rb, sat, false);
      drawColorSection(&canvasBlau, 170, bluePct, 0x001F);
      drawColorSection(&canvasRot,  245, redPct,  0xF800);
    }
  }
}
