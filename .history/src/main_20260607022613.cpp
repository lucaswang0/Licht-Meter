#include <Arduino.h>
#include <Wire.h>
#include "Adafruit_AS7341.h"
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>

// === Pin-Definitionen ===
const int I2C_SDA = 3;
const int I2C_SCL = 4;

#define TFT_SCLK  21
#define TFT_MOSI  20
#define TFT_RST    10
#define TFT_DC    9
#define TFT_CS    8
#define LED_OUT_PIN 0

// === Objekte ===
Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_MOSI, TFT_SCLK, TFT_RST);
Adafruit_AS7341 as7341;

// === Display-Canvases ===
// Layout 160×128px (rotation=1), linke 3px nicht sichtbar → x-Offset +3:
// y=0   h=14  Header "AS7341 Spektrum"
// y=14  h=20  PPFD-Balken (µmol/m²/s, MLR-kalibriert)
// y=34  h=10  R:B-Verhältnis + SAT-Warnung
// y=44  h=42  Blau-Anteil (mini-Bar + grosse %)
// y=86  h=42  Rot-Anteil  (mini-Bar + grosse %)
// → y=128 ✓
GFXcanvas16 canvasHeader(160, 14);
GFXcanvas16 canvasPPFD(160, 20);
GFXcanvas16 canvasRB(160, 10);
GFXcanvas16 canvasBlau(160, 42);
GFXcanvas16 canvasRot(160, 42);

// === Sensor-Konfiguration ===
const as7341_color_channel_t CH_ENUM[8] = {
  AS7341_CHANNEL_415nm_F1,
  AS7341_CHANNEL_445nm_F2,
  AS7341_CHANNEL_480nm_F3,
  AS7341_CHANNEL_515nm_F4,
  AS7341_CHANNEL_555nm_F5,
  AS7341_CHANNEL_590nm_F6,
  AS7341_CHANNEL_630nm_F7,
  AS7341_CHANNEL_680nm_F8,
};

// Regenbogenfarben für Header (RGB565)
const uint16_t RAINBOW[8] = {
  0x780F,  // Violett
  0x001F,  // Blau
  0x03FF,  // Hellblau
  0x07E0,  // Grün
  0xAFE0,  // Gelbgrün
  0xFC00,  // Orange
  0xF800,  // Rot
  0xC000,  // Dunkelrot
};

// === MLR-Koeffizienten für PPFD-Berechnung ===
// Quelle: Rahman et al. (2025), doi:10.20944/preprints202504.1750.v1, Table 6
// Kalibriert gegen Apogee SQ-500SS, Grow Light (Mars Hydro TS-1000)
// Sensor-Einstellungen: GAIN_1X, ATIME=35, ASTEP=999 (100ms), R²=0.9998, Fehler <1%
const float MLR_B0  = -1.83008f;
const float MLR_B[8] = {
  -0.10893f,   // b1: 415nm
  -0.19323f,   // b2: 445nm
   0.149401f,  // b3: 480nm
   0.234282f,  // b4: 515nm
   0.019283f,  // b5: 555nm
  -0.162300f,  // b6: 590nm
   0.133297f,  // b7: 630nm
   0.087622f,  // b8: 680nm (Paper: 690nm, AS7341 F8=680nm)
};

// PPFD-Balken Skalierung (µmol/m²/s)
// Typische Werte: Sämling 200, Vegetativ 400-600, Blüte 600-900
const float PPFD_MAX = 1000.0f;

const unsigned long READ_INTERVAL_MS = 1000;
unsigned long lastRead = 0;

// === Hilfsfunktionen ===

// PPFD-Balken: Label + Balken + Wert in µmol/m²/s
void drawPPFD(float ppfd, bool sat) {
  canvasPPFD.fillScreen(ST77XX_BLACK);

  canvasPPFD.setTextSize(1);
  canvasPPFD.setTextColor(ST77XX_WHITE);
  canvasPPFD.setCursor(5, 6);
  canvasPPFD.print("PPFD");

  const int bX = 32, bY = 2, bW = 88, bH = 16;
  uint16_t barColor = sat ? ST77XX_RED : ST77XX_GREEN;
  float frac = ppfd / PPFD_MAX;
  if (frac > 1.0f) frac = 1.0f;
  if (frac < 0.0f) frac = 0.0f;
  canvasPPFD.drawRect(bX, bY, bW, bH, ST77XX_WHITE);
  int fillW = (int)(frac * (bW - 2));
  if (fillW > 0) canvasPPFD.fillRect(bX + 1, bY + 1, fillW, bH - 2, barColor);

  // Wert rechts (4 Stellen, µmol/m²/s)
  char buf[8];
  snprintf(buf, sizeof(buf), "%4d", (int)ppfd);
  canvasPPFD.setCursor(122, 6);
  canvasPPFD.print(buf);

  tft.drawRGBBitmap(0, 14, canvasPPFD.getBuffer(), 160, 20);
}

// R:B-Verhältnis-Zeile
void drawRB(float rb, bool sat) {
  canvasRB.fillScreen(ST77XX_BLACK);
  canvasRB.setTextSize(1);
  canvasRB.setTextColor(ST77XX_WHITE);
  canvasRB.setCursor(5, 1);
  char buf[32];
  if (sat) {
    snprintf(buf, sizeof(buf), "R:B = %.2f   [SAETTIGUNG!]", rb);
  } else {
    snprintf(buf, sizeof(buf), "R:B = %.2f", rb);
  }
  canvasRB.print(buf);
  tft.drawRGBBitmap(0, 34, canvasRB.getBuffer(), 160, 10);
}

// Farb-Abschnitt: kleines Label + Mini-Bar + grosse Prozentzahl
void drawColorSection(GFXcanvas16* canvas, int y_tft,
                      const char* label, uint8_t pct, uint16_t color) {
  canvas->fillScreen(ST77XX_BLACK);

  canvas->setTextSize(1);
  canvas->setTextColor(color);
  canvas->setCursor(5, 0);
  canvas->print(label);

  int labelW = (int)strlen(label) * 6;
  int barX = 5 + labelW + 3;
  int barW = 152 - barX;
  canvas->drawRect(barX, 0, barW, 8, ST77XX_WHITE);
  int fillW = (int)((float)pct / 100.0f * (barW - 2));
  if (fillW > 0) canvas->fillRect(barX + 1, 1, fillW, 6, color);

  canvas->setTextSize(3);
  canvas->setTextColor(color);
  char buf[5];
  snprintf(buf, sizeof(buf), "%2d%%", pct);
  canvas->setCursor(5, 10);
  canvas->print(buf);

  tft.drawRGBBitmap(0, y_tft, canvas->getBuffer(), 160, 42);
}

// === Setup ===
void setup() {
  Serial.begin(115200);
  Wire.begin(I2C_SDA, I2C_SCL);

  //pinMode(TFT_BL, OUTPUT);
  //digitalWrite(TFT_BL, HIGH);

  pinMode(LED_OUT_PIN, OUTPUT);
  digitalWrite(LED_OUT_PIN, LOW);

  // AS7341 initialisieren
  if (!as7341.begin()) {
    Serial.println("AS7341: nicht gefunden - Verkabelung prüfen!");
    while (1) delay(100);
  }
  Serial.println("AS7341: gefunden");

  // Sensor-Parameter wie im Paper (Rahman et al. 2025, Table 6):
  // GAIN_1X, ATIME=35, ASTEP=999 → (35+1)×(999+1)×2.78µs = 100ms Integrationszeit
  as7341.setATIME(35);
  as7341.setASTEP(999);
  as7341.setGain(AS7341_GAIN_1X);

  // TFT initialisieren
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);

  // Header einmalig mit Regenbogenfarben zeichnen
  canvasHeader.fillScreen(ST77XX_BLACK);
  canvasHeader.setTextSize(1);
  const char* title = "AS7341 Spektrum ";
  int x = 5;
  for (size_t i = 0; i < strlen(title); i++) {
    canvasHeader.setTextColor(RAINBOW[i % 8]);
    canvasHeader.setCursor(x, 4);
    canvasHeader.print(title[i]);
    x += 6;
  }
  tft.drawRGBBitmap(0, 0, canvasHeader.getBuffer(), 160, 14);
}

// === Loop ===
void loop() {
  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  if (!as7341.readAllChannels()) {
    Serial.println("AS7341: Lesefehler!");
    return;
  }

  // Kanalwerte auslesen
  uint16_t ch[8];
  for (int i = 0; i < 8; i++) {
    ch[i] = as7341.getChannel(CH_ENUM[i]);
  }
  uint16_t clearVal = as7341.getChannel(AS7341_CHANNEL_CLEAR);
  uint16_t nirVal   = as7341.getChannel(AS7341_CHANNEL_NIR);

  // PPFD-Berechnung per Multiple Linear Regression (Rahman et al. 2025, Table 6)
  // PPFD = b0 + b1*x1 + b2*x2 + ... + b8*x8  [µmol/m²/s]
  float ppfd = MLR_B0;
  for (int i = 0; i < 8; i++) ppfd += MLR_B[i] * (float)ch[i];
  if (ppfd < 0.0f) ppfd = 0.0f;

  // PAR-Summe (für Prozentrechnungen)
  uint32_t parSum = 0;
  for (int i = 0; i < 8; i++) parSum += ch[i];

  // Blau (F1-F3: 415-480nm) und Rot (F7-F8: 630-680nm)
  uint32_t blueSum = (uint32_t)ch[0] + ch[1] + ch[2];
  uint32_t redSum  = (uint32_t)ch[6] + ch[7];

  // R:B-Verhältnis
  float rb = (blueSum > 0) ? (float)redSum / blueSum : 0.0f;

  // Anteile in Prozent
  uint8_t bluePct = (parSum > 0) ? (uint8_t)((float)blueSum / parSum * 100.0f) : 0;
  uint8_t redPct  = (parSum > 0) ? (uint8_t)((float)redSum  / parSum * 100.0f) : 0;

  // Sättigung prüfen (>60000 bei GAIN_1X sehr unwahrscheinlich, aber sicher ist sicher)
  bool sat = false;
  for (int i = 0; i < 8; i++) {
    if (ch[i] > 60000) sat = true;
  }

  // Debug-Serial
  Serial.print("F1-F8:");
  for (int i = 0; i < 8; i++) {
    Serial.print(' '); Serial.print(ch[i]);
  }
  Serial.print("  CLR:"); Serial.print(clearVal);
  Serial.print("  NIR:"); Serial.print(nirVal);
  Serial.print("  PPFD:"); Serial.print(ppfd, 1);
  Serial.print(" umol/m2/s");
  Serial.print("  R:B:"); Serial.print(rb, 2);
  if (sat) Serial.print("  [SAETTIGUNG]");
  Serial.println();

  // Display aktualisieren
  drawPPFD(ppfd, sat);
  drawRB(rb, sat);
  drawColorSection(&canvasBlau, 44, "Blau:", bluePct, 0x001F);
  drawColorSection(&canvasRot,  86, "Rot:",  redPct,  0xF800);
}
