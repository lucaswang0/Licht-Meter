#include <Arduino.h>
#include "driver/gpio.h"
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

#define TFT_SCLK    0
#define TFT_MOSI    1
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

// === Freeze-Status ===
bool frozen         = false;
static bool sensorOk = false;
bool spectrumMode   = false;
bool lastDisplayMode = false;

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

void drawPPFD(float ppfd, bool sat) {
  canvasPPFD.fillScreen(ST77XX_BLACK);

  canvasPPFD.setTextSize(2);
  canvasPPFD.setTextColor(ST77XX_YELLOW);
  canvasPPFD.setCursor(10, 1);
  canvasPPFD.print("PPFD");

  const int bX = 6, bY = 18, bW = 228, bH = 22;
  uint16_t barColor = sat ? ST77XX_RED : ST77XX_GREEN;
  float frac = ppfd / PPFD_MAX;
  if (frac > 1.0f) frac = 1.0f;
  if (frac < 0.0f) frac = 0.0f;
  canvasPPFD.drawRect(bX, bY, bW, bH, ST77XX_YELLOW);
  int fillW = (int)(frac * (bW - 2));
  if (fillW > 0) canvasPPFD.fillRect(bX + 1, bY + 1, fillW, bH - 2, barColor);

  char buf[8];
  snprintf(buf, sizeof(buf), "%d", (int)ppfd);
  canvasPPFD.setTextSize(4);
  canvasPPFD.setTextColor(ST77XX_YELLOW);
  canvasPPFD.setCursor((240 - (int)strlen(buf) * 24) / 2, 42);
  canvasPPFD.print(buf);

  tft.drawRGBBitmap(0, 48, canvasPPFD.getBuffer(), 240, 86);
}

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
    canvasRB.setCursor(240 - 5 * 12, 19);
    canvasRB.print("PAUSE");
  }

  tft.drawRGBBitmap(0, 134, canvasRB.getBuffer(), 240, 36);
}

void drawColorSection(GFXcanvas16* canvas, int y_tft,
                      uint8_t pct, uint16_t color) {
  canvas->fillScreen(ST77XX_BLACK);

  const int bX = 6, bW = 228, bH = 14;
  canvas->drawRect(bX, 0, bW, bH, ST77XX_WHITE);
  int fillW = (int)((float)pct / 100.0f * (bW - 2));
  if (fillW > 0) canvas->fillRect(bX + 1, 1, fillW, bH - 2, color);

  char buf[6];
  snprintf(buf, sizeof(buf), "%d%%", pct);
  canvas->setTextSize(4);
  canvas->setTextColor(color);
  canvas->setCursor((240 - (int)strlen(buf) * 24) / 2, 20);
  canvas->print(buf);

  tft.drawRGBBitmap(0, y_tft, canvas->getBuffer(), 240, 75);
}

void drawSpectrum(uint16_t* ch) {
  const char* labels[8] = {"F1 415nm", "F2 445nm", "F3 480nm", "F4 515nm",
                           "F5 555nm", "F6 590nm", "F7 630nm", "F8 680nm"};
  uint16_t colors[8] = {0x780F, 0x001F, 0x03FF, 0x07E0,
                        0xAFE0, 0xFC00, 0xF800, 0xC000};

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (ch[i] > maxVal) maxVal = ch[i];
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
  delay(500);
  Serial.println("\n[MAIN] Licht-Meter startet...");

  Wire.begin(I2C_SDA, I2C_SCL);

  pinMode(LED_OUT_PIN, OUTPUT);
  digitalWrite(LED_OUT_PIN, LOW);

  // GPIO 4/5/6 sind JTAG-Pins (MTDO/MTDI/MTCK) — vor Nutzung als GPIO explizit freigeben
  gpio_reset_pin(GPIO_NUM_4);
  gpio_reset_pin(GPIO_NUM_5);
  gpio_reset_pin(GPIO_NUM_6);
  pinMode(BTN_FREEZE, INPUT_PULLUP);
  pinMode(BTN_MODE,   INPUT_PULLUP);
  pinMode(BTN_LOG,    INPUT_PULLUP);

  SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);
  tft.init(240, 320);
  tft.setRotation(0);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);

  if (!as7341.begin()) {
    Serial.println("AS7341: nicht gefunden!");
    // Fehlermeldung auf Display
    tft.setTextSize(2);
    tft.setTextColor(ST77XX_RED);
    tft.setCursor(10, 60);
    tft.println("Kein Sensor");
    tft.setCursor(10, 85);
    tft.println("erkannt!");
    tft.setTextSize(1);
    tft.setTextColor(ST77XX_YELLOW);
    tft.setCursor(10, 120);
    tft.println("Kein Sensor erkannt");
  } else {
    Serial.println("AS7341: gefunden");
    sensorOk = true;
    as7341.setATIME(35);
    as7341.setASTEP(999);
    as7341.setGain(AS7341_GAIN_1X);
  }

  computePpfdWeights();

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
  bool btnNow = digitalRead(BTN_FREEZE);
  if (btnNow == LOW && lastBtnState == HIGH &&
      millis() - lastDebounceFreeze > 200) {
    frozen = !frozen;
    lastDebounceFreeze = millis();
    if (!spectrumMode) drawRB(lastRb, lastSat, frozen);
  }
  lastBtnState = btnNow;

  handleSerialCommands();

  bool btnMode = digitalRead(BTN_MODE);
  if (btnMode == LOW && lastBtnMode == HIGH &&
      millis() - lastDebounceMod > 200 && !frozen) {
    spectrumMode = !spectrumMode;
    lastDebounceMod = millis();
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
