#include <Arduino.h>
#include "driver/gpio.h"
#include <Wire.h>
#include "Adafruit_AS7341.h"
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Preferences.h>
#include <ArduinoJson.h>

// === Pin-Definitionen (ESP32-S3 N16R8) ===
const int I2C_SDA = 3;
const int I2C_SCL = 2;

#define TFT_SCLK    21
#define TFT_MOSI    47
#define TFT_RST     45
#define TFT_DC       40
#define TFT_CS       41
#define TFT_BL       42   // Display-Backlight

#define BTN_FREEZE   39
#define BTN_MODE     38
#define BTN_LOG      48

// === Objekte ===
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
Adafruit_AS7341 as7341;

// === Display palette (RGB565) ===
// Near-black surface, hairline dividers, one accent colour per screen -- follows the
// reference layout in file.webp: tiny grey label above a big white value.
const uint16_t COL_BG    = 0x0000;
const uint16_t COL_LINE  = 0x2145;  // #24282B hairline
const uint16_t COL_MUTED = 0x8C92;  // #8A9096 label
const uint16_t COL_DIM   = 0x5B0C;  // #5A6066 footer
const uint16_t COL_WHITE = 0xFFFF;
const uint16_t COL_MINT  = 0x5F13;  // #5FE39B plant accent
const uint16_t COL_AMBER = 0xF58A;  // #F2B356 status / warning
const uint16_t COL_SKY   = 0x7DDE;  // #7FB8F0 spectrum accent
const uint16_t COL_RED   = 0xF2AB;  // #F2555A saturation

// Per-channel colours F1..F8, violet -> dark red like the SPD gradient in the reference
const uint16_t CH_COLOR[8] = {0x8ADC, 0x2B5C, 0x2619, 0x4E4B, 0xBE47, 0xF447, 0xD9A7, 0xB105};

// Header icons are drawn from plain lines: no icon font, no bitmaps on flash
enum IconId : uint8_t { ICON_LEAF, ICON_WAVE, ICON_TRIANGLE };

// One full-screen canvas (240x320) replaces the six partial canvases: 153 KB instead of
// 170 KB, and every screen is composed in one place before a single blit.
GFXcanvas16 canvas(240, 320);

// === Sensor-Konfiguration ===
const as7341_color_channel_t CH_ENUM[8] = {
  AS7341_CHANNEL_415nm_F1, AS7341_CHANNEL_445nm_F2,
  AS7341_CHANNEL_480nm_F3, AS7341_CHANNEL_515nm_F4,
  AS7341_CHANNEL_555nm_F5, AS7341_CHANNEL_590nm_F6,
  AS7341_CHANNEL_630nm_F7, AS7341_CHANNEL_680nm_F8,
};

// === MLR-Koeffizienten fuer PPFD-Berechnung (NUR NOCH VERGLEICHSWERT, siehe "m" im Log) ===
// Rahman et al. (2025), doi:10.20944/preprints202504.1750.v1, Table 6
// GAIN_1X, ATIME=35, ASTEP=999 (100ms), R2=0.9998
// ACHTUNG: hat negative Gewichte (F1,F2,F6) -- bei Spektren, die den Trainingslampen nicht
// aehneln, liefert das spuerbar falsche Werte (z.B. mehr Weiss/Blau + weniger Rot bei
// gleicher Kanalsumme/Clear ergab ~32% zu wenig PPFD). Deshalb als Hauptwert ersetzt durch
// das physikalische Modell unten -- bleibt nur als Vergleichswert im Log ("m").
const float MLR_B0  = -1.83008f;
const float MLR_B[8] = {
  -0.10893f, -0.19323f,  0.149401f, 0.234282f,
   0.019283f, -0.162300f, 0.133297f, 0.087622f,
};

// === Physikalisches PPFD-Modell (ersetzt die MLR als Hauptwert) ===
// ppfd = K_CAL * Sum(K[i] * ch[i]), alle K[i] > 0 (reine Aufsummierung echter Photonenzahlen,
// kein Regressions-Fit mit Interaktionseffekten/negativen Gewichten mehr).
//
// Herleitung pro Kanal:
//   1) Rohwert [counts] -> Bestrahlungsstaerke im Kanal [uW/cm^2] ueber die Datenblatt-
//      Responsivity (siehe AS7341_REF_RESPONSIVITY unten), umgerechnet von den
//      Referenzbedingungen (AGAIN=64x, tint=27.8ms) auf unsere tatsaechlichen Einstellungen
//      (AGAIN=1x, tint=(ATIME+1)*(ASTEP+1)*2.78us) durch lineare Skalierung. Die Linearitaet
//      der Gain-Stufen ist im Datenblatt selbst durch die "Gain ratio"-Tabelle bestaetigt
//      (z.B. AGAIN=1x/64x ~= 1/64 = 0.015625, gemessener Typ-Wert 0.016) -- die Skalierung
//      ist also keine Erfindung, sondern direkt aus dem Datenblatt abgeleitet.
//   2) Bestrahlungsstaerke [W/m^2] -> Photonenfluss [Photonen/s/m^2] ueber die Photonenenergie
//      E = h*c/lambda bei der jeweiligen Kanal-Mittenwellenlaenge.
//   3) Photonenfluss -> PPFD [umol/m^2/s] ueber die Avogadro-Konstante (1 umol = 6.022e17
//      Teilchen).
//
// Quelle fuer Responsivity/Mittenwellenlaenge/FWHM: ams AS7341 Datasheet DS000504 v3-00
// (2020-06-25), Chapter 6 "Optical Characteristics", Figures 8-17 (Re_F1...Re_F8, jeweils
// AGAIN=64x, tint=27.8ms, LED "warm white 2700K", Ee=107.67uW/cm^2 Gesamtbestrahlungsstaerke).
//
// WICHTIGER VORBEHALT (keine Datenblattwerte erfunden, aber physikalisch zu nennen): Re_Fx
// wurde mit einer breitbandigen 2700K-Testlampe kalibriert, nicht monochromatisch bei genau
// lambda_i -- die Kanalbandbreite (FWHM) ist dadurch bereits implizit in Re_Fx enthalten
// (die Lampe liefert ja nur innerhalb der Filterbandbreite ueberhaupt ein Signal). Eine
// zusaetzliche Multiplikation mit FWHM wuerde die Bandbreite doppelt zaehlen, deshalb taucht
// FWHM_NM unten nur als dokumentierter Datenblattwert auf, nicht als eigener Faktor in K[i].
// Echte monochromatische Re-Werte je Kanal liegen in diesem Datenblatt nicht vor (nur die
// normierte Spektralkurve in Figure 18/19 als Diagramm, keine Zahlentabelle) -- TODO: falls
// spaeter eine monochromatische Kalibrierung (Logic-Analyzer/Referenzgeraet) verfuegbar ist,
// hier durch echte Re(lambda_i)-Werte ersetzen statt der breitbandigen Naeherung.
const float CENTER_WL_NM[8]  = { 415, 445, 480, 515, 555, 590, 630, 680 };
const float FWHM_NM[8]       = {  26,  30,  36,  39,  39,  40,  50,  52 };  // nur Dokumentation, siehe oben
// REF_RESPONSIVITY[8] sind die absoluten Datenblatt-Zaehlwerte Re_Fx -- gemessen bei der
// konkreten Testbestrahlung REF_IRRADIANCE_UWCM2 (107.67 uW/cm^2 Gesamtbestrahlung der
// 2700K-Testlampe), NICHT bereits "counts pro uW/cm^2"! Muss erst durch REF_IRRADIANCE_UWCM2
// geteilt werden, um die echte Kennzahl zu bekommen (fehlte in einer ersten Version und machte
// die PPFD-Werte zu klein).
const float REF_RESPONSIVITY[8] = { 55, 110, 210, 390, 590, 840, 1350, 1070 };  // counts, siehe Herleitung oben
const float REF_IRRADIANCE_UWCM2 = 107.67f;  // Ee der Testlampe bei der Re_Fx-Messung (Figures 8-15)
const float REF_GAIN_X      = 64.0f;   // AGAIN bei der Datenblatt-Kalibrierung
const float REF_TINT_MS     = 27.8f;   // Integrationszeit bei der Datenblatt-Kalibrierung
const float OUR_GAIN_X      = 1.0f;    // entspricht AS7341_GAIN_1X (siehe setup())

const double H_PLANCK = 6.62607015e-34;   // J*s
const double C_LIGHT  = 2.99792458e8;     // m/s
const double NA_UMOL  = 6.02214076e17;    // Teilchen pro Mikromol (1 umol = 1e-6 mol)

float K_PPFD[8];           // zur Laufzeit in setup() berechnet, siehe computePpfdWeights()
// Kalibrierfaktor gegen ein spaeteres Referenzgeraet -- die Re_Fx-Werte selbst stammen aus
// einer breitbandigen Testlampen-Messung (kein monochromatischer Abgleich pro Kanal moeglich,
// siehe Vorbehalt oben), daher ist ein verbleibender systematischer Offset gegenueber einem
// echten PAR-Referenzmessgeraet zu erwarten -- hier mit echten Messwerten abgleichen, sobald
// eins verfuegbar ist, statt an der Datenblatt-Herleitung weiterzuraten.
const float K_CAL = 0.0731f;

void computePpfdWeights() {
  float ourTintMs = (35 + 1) * (999 + 1) * 2.78f / 1000.0f;  // ATIME/ASTEP wie in setup() gesetzt
  double scale = (OUR_GAIN_X / REF_GAIN_X) * (ourTintMs / REF_TINT_MS);
  for (int i = 0; i < 8; i++) {
    double rePerUwcm2Ref = REF_RESPONSIVITY[i] / REF_IRRADIANCE_UWCM2;  // echte counts/uW/cm^2 bei 64x/27.8ms
    double reOurs    = rePerUwcm2Ref * scale;                      // counts pro uW/cm^2, unsere Einstellungen
    double ePhotonJ  = H_PLANCK * C_LIGHT / (CENTER_WL_NM[i] * 1e-9);  // Joule pro Photon
    // 0.01 = Umrechnung uW/cm^2 -> W/m^2 (1 uW/cm^2 = 1e-6 W / 1e-4 m^2 = 1e-2 W/m^2)
    K_PPFD[i] = (float)(0.01 / (reOurs * ePhotonJ * NA_UMOL));
  }
}

// === Saettigungserkennung ===
// ADC-Vollausschlag = (ATIME+1)*(ASTEP+1), siehe AS7341-Datenblatt Equation 2 -- bei
// ATIME=35/ASTEP=999 also 36*1000 = 36000, NICHT 65535. Die alte feste Schwelle 60000 konnte
// dadurch nie erreicht werden (unerreichbare Saettigungserkennung). SAT_FRACTION = 0.97 wie
// gefordert, Clear-Kanal wird mitgeprueft (kann saettigen, auch wenn kein einzelner F-Kanal es
// tut, z.B. bei sehr breitbandigem/weissem Licht).
const uint32_t ADC_MAX = (uint32_t)(35 + 1) * (999 + 1);
const float    SAT_FRACTION = 0.97f;
const uint32_t SAT_THRESHOLD = (uint32_t)(ADC_MAX * SAT_FRACTION);

const float PPFD_MAX = 1000.0f;
const unsigned long READ_INTERVAL_MS = 1000;
unsigned long lastRead = 0;

// === Freeze / screen state ===
bool frozen         = false;
static bool sensorOk = false;
enum ScreenId : uint8_t { SCREEN_PLANT = 0, SCREEN_SPECTRUM = 1, SCREEN_CHANNELS = 2, SCREEN_COUNT = 3 };
uint8_t screenIndex = SCREEN_PLANT;

// === Logging ===
Preferences preferences;
const char* LOG_NAMESPACE = "lichtmeter";
const int MAX_RECORDS = 1000;

static uint16_t lastCh[8] = {0};
static uint16_t lastClear = 0;  // breitbandig, ohne Filter
static uint16_t lastNir   = 0;  // ~910nm
static float lastPpfd = 0.0f;
static float lastPpfdMlr = 0.0f;  // alte MLR-Berechnung, nur noch Vergleichswert (siehe "m" im Log)
static uint8_t lastBluePct = 0;
static uint8_t lastRedPct = 0;
static bool lastSatStatus = false;
bool lastBtnState   = HIGH;
bool lastBtnMode    = HIGH;
unsigned long lastDebounceFreeze = 0;
unsigned long lastDebounceMod = 0;
float lastRb  = 0.0f;
bool  lastSat = false;

// Cached values for the three screens (drawn from these, never straight from the sensor call)
static uint16_t lastPeakWl   = 0;
static float    lastCentroid = 0.0f;
static float    lastRfr      = 0.0f;
static int      logCount     = 0;

// === Logging Funktionen ===

void logMeasurement(uint16_t* ch, float ppfd, float ppfdMlr, float rb, uint8_t bluePct, uint8_t redPct, bool sat,
                    uint16_t clearVal, uint16_t nirVal) {
  preferences.begin(LOG_NAMESPACE, false);
  int count = preferences.getInt("count", 0);

  if (count >= MAX_RECORDS) {
    Serial.println("Speicher voll!");
    preferences.end();
    return;
  }

  // 256 war mit den zusaetzlichen Feldern c/i zu knapp -- ArduinoJson meldet keinen Fehler bei
  // Speicherueberlauf, sondern laesst beim Serialisieren stillschweigend das letzte Element im
  // f[]-Array weg (genau das Symptom, das zum Vergroessern gefuehrt hat). Mit "m" dazu auf 512
  // statt nur 384, um beim naechsten zusaetzlichen Feld nicht wieder knapp zu werden.
  StaticJsonDocument<512> doc;
  doc["t"] = millis() / 1000;
  doc["p"] = ppfd;      // physikalisches Modell (Hauptwert, siehe computePpfdWeights())
  doc["m"] = ppfdMlr;   // alte MLR-Berechnung, nur noch Vergleichswert
  doc["r"] = rb;
  doc["b"] = bluePct;
  doc["a"] = redPct;
  doc["s"] = sat;
  doc["c"] = clearVal;
  doc["i"] = nirVal;  // nicht "n" -- das ist in Tools/spektrum_chart_named.html schon der Messungs-Name
  for (int i = 0; i < 8; i++) {
    doc["f"][i] = ch[i];
  }

  String json;
  serializeJson(doc, json);
  preferences.putString(("r" + String(count)).c_str(), json);
  preferences.putInt("count", count + 1);
  preferences.end();

  Serial.println("Datensatz gespeichert (" + String(count + 1) + "/" + String(MAX_RECORDS) + ")");
  logCount = count + 1;
}

void printStats() {
  preferences.begin(LOG_NAMESPACE, true);
  int count = preferences.getInt("count", 0);
  preferences.end();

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
  Serial.println("  p  = PPFD (umol/m2/s), physikalisches Modell (Responsivity+Photonenenergie)");
  Serial.println("  m  = PPFD (umol/m2/s), alte MLR-Berechnung (nur Vergleichswert)");
  Serial.println("  r  = R:B Ratio (Rot/Blau)");
  Serial.println("  b  = Blau-Anteil (%)");
  Serial.println("  a  = Rot-Anteil (%)");
  Serial.println("  s  = Saturation (1=ja, 0=nein)");
  Serial.println("  c  = Clear (breitbandig, ohne Filter)");
  Serial.println("  i  = NIR (~910nm)");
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
  logCount = 0;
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

// Built-in font metrics: advance = 6 px per char, line height = 8 px, scaled by size
int getTextWidth(const char* text, uint8_t size) {
  return (int)strlen(text) * 6 * size;
}

void drawText(int x, int y, const char* text, uint16_t color, uint8_t size) {
  canvas.setTextSize(size);
  canvas.setTextColor(color);
  canvas.setCursor(x, y);
  canvas.print(text);
}

// The 5x7 built-in font has no bold face: a second pass offset by one pixel fakes the weight
void drawBoldText(int x, int y, const char* text, uint16_t color, uint8_t size) {
  drawText(x, y, text, color, size);
  drawText(x + 1, y, text, color, size);
}

void drawRightText(int right, int y, const char* text, uint16_t color, uint8_t size) {
  drawBoldText(right - getTextWidth(text, size), y, text, color, size);
}

void drawHairline(int y) {
  canvas.fillRect(10, y, 220, 1, COL_LINE);
}

void drawChip(int x, int y, const char* label, bool active) {
  uint16_t color = active ? COL_AMBER : COL_DIM;
  canvas.drawRoundRect(x, y, getTextWidth(label, 1) + 10, 15, 4, color);
  drawText(x + 5, y + 4, label, color, 1);
}

void drawHeaderIcon(IconId icon) {
  switch (icon) {
    case ICON_LEAF:
      canvas.drawLine(13, 25, 17, 17, COL_MINT);
      canvas.drawLine(17, 17, 25, 13, COL_MINT);
      canvas.drawLine(25, 13, 25, 21, COL_MINT);
      canvas.drawLine(25, 21, 21, 25, COL_MINT);
      canvas.drawLine(21, 25, 13, 25, COL_MINT);
      canvas.drawLine(15, 24, 23, 16, COL_MINT);
      break;
    case ICON_WAVE:
      canvas.drawLine(10, 23, 13, 23, COL_SKY);
      canvas.drawLine(13, 23, 16, 14, COL_SKY);
      canvas.drawLine(16, 14, 19, 23, COL_SKY);
      canvas.drawLine(19, 23, 22, 17, COL_SKY);
      canvas.drawLine(22, 17, 25, 23, COL_SKY);
      canvas.drawLine(25, 23, 29, 23, COL_SKY);
      break;
    default:
      canvas.drawLine(17, 12, 25, 24, COL_AMBER);
      canvas.drawLine(25, 24, 9, 24, COL_AMBER);
      canvas.drawLine(9, 24, 17, 12, COL_AMBER);
      break;
  }
}

void drawScreenHeader(IconId icon, const char* title, bool paused) {
  drawHeaderIcon(icon);
  drawBoldText(31, 8, title, COL_WHITE, 2);

  uint16_t statusColor = paused ? COL_AMBER : (sensorOk ? COL_MINT : COL_RED);
  const char* status = paused ? "PAUSE" : (sensorOk ? "LIVE" : "OFF");
  canvas.fillCircle(198, 15, 2, statusColor);
  drawText(204, 12, status, statusColor, 1);
  drawHairline(34);
}

// Screen 1 -- plant light: PPFD as the single hero value, R:FR beside it, key facts below
void drawScreenPlant() {
  char buf[16];
  drawScreenHeader(ICON_LEAF, "PLANT LIGHT", frozen);

  drawText(12, 42, "PPFD", COL_MUTED, 1);
  if (lastPpfd >= 100.0f) snprintf(buf, sizeof(buf), "%.0f", lastPpfd);
  else                   snprintf(buf, sizeof(buf), "%.1f", lastPpfd);
  drawBoldText(12, 52, buf, COL_WHITE, 4);
  drawText(12, 86, "umol/m2/s", COL_MUTED, 1);

  drawText(132, 42, "R/FR", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%.2f", lastRfr);
  drawBoldText(132, 54, buf, COL_WHITE, 3);
  drawText(132, 80, "630/680", COL_DIM, 1);
  drawHairline(100);

  drawText(12, 112, "PEAK", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawRightText(232, 110, buf, COL_WHITE, 2);
  drawHairline(132);

  drawText(12, 140, "CENTROID", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawRightText(232, 138, buf, COL_WHITE, 2);
  drawHairline(160);

  drawText(12, 168, "BLUE / RED", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%u%% / %u%%", (unsigned)lastBluePct, (unsigned)lastRedPct);
  drawRightText(232, 166, buf, COL_WHITE, 2);
  drawHairline(188);

  drawText(12, 196, "CLEAR / NIR", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%u / %u", (unsigned)lastClear, (unsigned)lastNir);
  drawRightText(232, 194, buf, COL_WHITE, 2);
  drawHairline(216);

  drawText(12, 226, "PPFD SCALE 0-1000", COL_MUTED, 1);
  canvas.drawRect(12, 238, 216, 7, COL_LINE);
  int fillW = (int)(lastPpfd / PPFD_MAX * 214.0f);
  if (fillW < 0) fillW = 0;
  if (fillW > 214) fillW = 214;
  if (fillW > 0) canvas.fillRect(13, 239, fillW, 5, lastSat ? COL_RED : COL_MINT);
  drawText(12, 250, "0", COL_DIM, 1);
  drawText(110, 250, "500", COL_DIM, 1);
  drawRightText(228, 250, "1000", COL_DIM, 1);
  drawHairline(266);

  drawChip(12, 274, "PAUSE", frozen);
  drawChip(58, 274, "SAT", lastSat);
  snprintf(buf, sizeof(buf), "LOG %d/1000", logCount);
  drawRightText(232, 276, buf, COL_MUTED, 1);

  drawText(12, 306, "GAIN 1x 100ms ASTEP 999", COL_DIM, 1);
  drawRightText(232, 306, sensorOk ? "AS7341 OK" : "NO SENSOR", COL_DIM, 1);
}

// Screen 2 -- spectrum: SPD curve over eight channels plus a gradient band
void drawScreenSpectrum() {
  char buf[16];
  drawScreenHeader(ICON_WAVE, "SPECTRUM", frozen);

  drawText(12, 42, "PEAK (nm)", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastPeakWl);
  drawBoldText(12, 52, buf, COL_WHITE, 3);
  drawText(12, 84, "CENTROID", COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "%u", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(12, 94, buf, COL_WHITE, 3);
  drawText(12, 126, "SATURATED", COL_MUTED, 1);
  drawBoldText(12, 136, lastSat ? "YES" : "NO", lastSat ? COL_RED : COL_MUTED, 2);

  drawText(96, 42, "SPD %", COL_MUTED, 1);
  const int cx0 = 100, cx1 = 230, cyTop = 56, cyBot = 192;
  canvas.drawFastHLine(cx0, cyTop, cx1 - cx0 + 1, COL_LINE);
  canvas.drawFastHLine(cx0, 124, cx1 - cx0 + 1, COL_LINE);
  canvas.drawFastHLine(cx0, cyBot, cx1 - cx0 + 1, COL_LINE);
  drawRightText(96, 51, "100", COL_DIM, 1);
  drawRightText(96, 119, "50", COL_DIM, 1);
  drawRightText(96, 187, "0", COL_DIM, 1);

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (lastCh[i] > maxVal) maxVal = lastCh[i];
  if (maxVal < 5) maxVal = 5;

  int px[8], py[8];
  for (int i = 0; i < 8; i++) {
    px[i] = cx0 + (i * (cx1 - cx0)) / 7;
    py[i] = cyBot - (int)((float)lastCh[i] / (float)maxVal * (float)(cyBot - cyTop));
  }
  for (int i = 0; i < 7; i++) {
    canvas.drawLine(px[i], py[i], px[i + 1], py[i + 1], CH_COLOR[i]);
    canvas.drawLine(px[i], py[i] + 1, px[i + 1], py[i + 1] + 1, CH_COLOR[i + 1]);
  }
  for (int i = 0; i < 8; i++) canvas.fillRect(px[i] - 1, py[i] - 1, 2, 2, CH_COLOR[i]);

  drawText(91, 196, "415", COL_DIM, 1);
  drawText(165, 196, "555", COL_DIM, 1);
  drawText(212, 196, "680", COL_DIM, 1);
  drawHairline(212);

  const int bx = 12, by = 222, bw = 216, bh = 9;
  for (int i = 0; i < 8; i++) {
    int sx = bx + (i * bw) / 8;
    int sw = bx + ((i + 1) * bw) / 8 - sx;
    canvas.fillRect(sx, by, sw, bh, CH_COLOR[i]);
  }
  for (int i = 1; i < 8; i++) canvas.drawFastVLine(bx + (i * bw) / 8, by, bh, COL_BG);

  for (int i = 0; i < 8; i++) {
    int x = 12 + i * 27;
    snprintf(buf, sizeof(buf), "F%d", i + 1);
    drawText(x, 240, buf, COL_MUTED, 1);
    snprintf(buf, sizeof(buf), "%d", (int)((float)lastCh[i] / (float)maxVal * 100.0f));
    drawText(x, 250, buf, CH_COLOR[i], 1);
  }

  drawHairline(268);
  drawText(12, 278, "AGC 1x 100ms", COL_MUTED, 1);
  drawRightText(232, 278, "380-780nm", COL_DIM, 1);
  drawText(12, 306, "BTN MODE = NEXT", COL_DIM, 1);
  snprintf(buf, sizeof(buf), "UP %lus", millis() / 1000);
  drawRightText(232, 306, buf, COL_DIM, 1);
}

// Screen 3 -- raw counts: dense 4x2 KPI grid, relative percentage on the right
void drawScreenChannels() {
  char buf[16];
  drawScreenHeader(ICON_TRIANGLE, "CHANNELS", frozen);

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (lastCh[i] > maxVal) maxVal = lastCh[i];
  if (maxVal < 5) maxVal = 5;

  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 2; c++) {
      int idx = r * 2 + c;
      int x = 18 + c * 112;
      int y = 40 + r * 62;
      canvas.fillRect(x - 8, y + 4, 2, 40, CH_COLOR[idx]);
      snprintf(buf, sizeof(buf), "F%d  %unm", idx + 1, (unsigned)CENTER_WL_NM[idx]);
      drawText(x, y + 2, buf, COL_MUTED, 1);
      snprintf(buf, sizeof(buf), "%u", (unsigned)lastCh[idx]);
      drawBoldText(x, y + 12, buf, COL_WHITE, 3);
      snprintf(buf, sizeof(buf), "%d%%", (int)((float)lastCh[idx] / (float)maxVal * 100.0f));
      drawRightText(x + 94, y + 30, buf, COL_DIM, 1);
    }
    if (r < 3) drawHairline(40 + r * 62 + 48);
  }

  drawHairline(270);
  snprintf(buf, sizeof(buf), "CLEAR %u", (unsigned)lastClear);
  drawText(12, 280, buf, COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "NIR %u", (unsigned)lastNir);
  drawRightText(120, 280, buf, COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "LOG %d", logCount);
  drawRightText(232, 280, buf, COL_MUTED, 1);
  snprintf(buf, sizeof(buf), "SAT LIMIT %lu", (unsigned long)SAT_THRESHOLD);
  drawText(12, 306, buf, COL_DIM, 1);
  drawRightText(232, 306, "RAW COUNTS", COL_DIM, 1);
}

void drawActiveScreen() {
  canvas.fillScreen(COL_BG);
  switch (screenIndex) {
    case SCREEN_SPECTRUM: drawScreenSpectrum(); break;
    case SCREEN_CHANNELS: drawScreenChannels(); break;
    default:              drawScreenPlant();    break;
  }
  tft.drawRGBBitmap(0, 0, canvas.getBuffer(), 240, 320);
}

// === Setup ===
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n[MAIN] Licht-Meter startet...");

  Wire.begin(I2C_SDA, I2C_SCL);

  // GPIO 39/40/41/42 sind auf dem S3 die JTAG-Pins (MTCK/MTDO/MTDI/MTMS) — vor Nutzung
  // als GPIO explizit freigeben
  gpio_reset_pin(GPIO_NUM_39);
  gpio_reset_pin(GPIO_NUM_40);
  gpio_reset_pin(GPIO_NUM_41);
  gpio_reset_pin(GPIO_NUM_42);

  // Backlight nach dem Reset der JTAG-Pins einschalten, sonst bleibt das Display dunkel
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  pinMode(BTN_FREEZE, INPUT_PULLUP);
  pinMode(BTN_MODE,   INPUT_PULLUP);
  pinMode(BTN_LOG,    INPUT_PULLUP);

  SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);
  tft.init(240, 320);
  tft.setRotation(2);
  // setRotation(2) schreibt MADCTL = 0x00; MX zusaetzlich setzen spiegelt das Bild horizontal,
  // die Ausrichtung von setRotation(2) bleibt dabei erhalten (0x40 = MX|RGB)
  uint8_t madctl = ST77XX_MADCTL_MX | ST77XX_MADCTL_RGB;
  tft.sendCommand(ST77XX_MADCTL, &madctl, 1);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);

  if (!as7341.begin()) {
    Serial.println("AS7341: nicht gefunden!");
  } else {
    Serial.println("AS7341: gefunden");
    sensorOk = true;
    as7341.setATIME(35);
    as7341.setASTEP(999);
    as7341.setGain(AS7341_GAIN_1X);
  }

  computePpfdWeights();

  preferences.begin(LOG_NAMESPACE, true);
  logCount = preferences.getInt("count", 0);
  preferences.end();

  printStats();
  drawActiveScreen();
  Serial.println("Befehle: LOG, CLEAR, STATS, HELP");
}

// === Loop ===
void loop() {
  bool btnNow = digitalRead(BTN_FREEZE);
  if (btnNow == LOW && lastBtnState == HIGH &&
      millis() - lastDebounceFreeze > 200) {
    frozen = !frozen;
    lastDebounceFreeze = millis();
    drawActiveScreen();  // redraw so the PAUSE chip and status dot follow the state
  }
  lastBtnState = btnNow;

  handleSerialCommands();

  bool btnMode = digitalRead(BTN_MODE);
  if (btnMode == LOW && lastBtnMode == HIGH &&
      millis() - lastDebounceMod > 200 && !frozen) {
    screenIndex = (uint8_t)((screenIndex + 1) % SCREEN_COUNT);
    lastDebounceMod = millis();
    drawActiveScreen();
  }
  lastBtnMode = btnMode;

  static unsigned long lastDebounceLog = 0;
  static bool lastBtnLog = HIGH;
  bool btnLog = digitalRead(BTN_LOG);
  if (btnLog == LOW && lastBtnLog == HIGH &&
      millis() - lastDebounceLog > 200) {
    logMeasurement(lastCh, lastPpfd, lastPpfdMlr, lastRb, lastBluePct, lastRedPct, lastSat, lastClear, lastNir);
    lastDebounceLog = millis();
  }
  lastBtnLog = btnLog;

  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  if (!sensorOk) return;

  if (!as7341.readAllChannels()) {
    Serial.println("AS7341: Lesefehler!");
    return;
  }

  uint16_t ch[8];
  for (int i = 0; i < 8; i++) ch[i] = as7341.getChannel(CH_ENUM[i]);
  uint16_t clearVal = as7341.getChannel(AS7341_CHANNEL_CLEAR);
  uint16_t nirVal   = as7341.getChannel(AS7341_CHANNEL_NIR);

  // Physikalisches Modell (Hauptwert, siehe computePpfdWeights() oben) -- reine Summe aus
  // positiven Gewichten, kein Regressions-Fit mehr.
  float ppfd = 0.0f;
  for (int i = 0; i < 8; i++) ppfd += K_PPFD[i] * (float)ch[i];
  ppfd *= K_CAL;
  if (ppfd < 0.0f) ppfd = 0.0f;

  // MLR nur noch als Vergleichswert (siehe "m" im Log) -- negative Gewichte, siehe Kommentar
  // bei MLR_B oben.
  float ppfdMlr = MLR_B0;
  for (int i = 0; i < 8; i++) ppfdMlr += MLR_B[i] * (float)ch[i];
  if (ppfdMlr < 0.0f) ppfdMlr = 0.0f;

  uint32_t parSum = 0;
  for (int i = 0; i < 8; i++) parSum += ch[i];

  uint32_t blueSum = (uint32_t)ch[0] + ch[1] + ch[2];
  uint32_t redSum  = (uint32_t)ch[6] + ch[7];

  float rb = (parSum > 500 && blueSum > 0) ? (float)redSum / blueSum : 0.0f;

  uint8_t bluePct = (parSum > 500) ? (uint8_t)((float)blueSum / parSum * 100.0f) : 0;
  uint8_t redPct  = (parSum > 500) ? (uint8_t)((float)redSum  / parSum * 100.0f) : 0;

  bool sat = (clearVal > SAT_THRESHOLD);
  for (int i = 0; i < 8; i++) {
    if (ch[i] > SAT_THRESHOLD) sat = true;
  }

  // Peak channel and spectral centroid straight from the eight channel counts (no fit,
  // no invented data -- both values follow directly from what the sensor delivers).
  uint16_t peakIdx = 0;
  uint32_t maxRaw = 0;
  uint32_t chSum = 0;
  float centroidAcc = 0.0f;
  for (int i = 0; i < 8; i++) {
    if (ch[i] > maxRaw) { maxRaw = ch[i]; peakIdx = (uint16_t)i; }
    chSum += ch[i];
    centroidAcc += CENTER_WL_NM[i] * (float)ch[i];
  }
  uint16_t peakWl = (uint16_t)(CENTER_WL_NM[peakIdx] + 0.5f);
  float centroid = (chSum > 0) ? centroidAcc / (float)chSum : 0.0f;

  // R:FR approximated by F7 (630 nm) / F8 (680 nm), the closest pair this sensor offers
  float rfr = (ch[7] > 0) ? (float)ch[6] / (float)ch[7] : 0.0f;

  for (int i = 0; i < 8; i++) lastCh[i] = ch[i];
  lastClear = clearVal;
  lastNir   = nirVal;
  lastPpfd = ppfd;
  lastPpfdMlr = ppfdMlr;
  lastBluePct = bluePct;
  lastRedPct = redPct;
  lastSatStatus = sat;
  lastRb  = rb;
  lastSat = sat;
  lastPeakWl = peakWl;
  lastCentroid = centroid;
  lastRfr = rfr;

  if (!frozen) drawActiveScreen();
}
