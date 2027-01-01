# Licht-Meter Spektralsensor

Ein tragbarer Spektralsensor mit Live-Datenübertragung und Logging für die Messung von Lichtzusammensetzung und PPFD (Photosynthetically Active Radiation).

## Hardware-Anforderungen

### Komponenten
- **MCU**: ESP32-S3 DevKitC-1 (Modul N16R8: 16 MB Flash, 8 MB PSRAM)
- **Sensor**: AS7341-V2 (10-Kanal Spektralsensor, I2C)
- **Display**: GMT020-02 (ST7789, 320x240 px, Querformat); ein 1.9"-Panel mit
  320x170 wird ebenfalls unterstuetzt, siehe "Panel-Aufloesung umschalten"
- **Tasten**: 3x Momentschalter (Taster)
- **Verbindung**: Micro-USB für Stromversorgung und Datenübertragung

### Pin-Belegung

#### I2C (Sensor-Kommunikation)
- **SDA**: GPIO1
- **SCL**: GPIO2

#### SPI (Display)
- **SCLK**: GPIO21
- **MOSI**: GPIO47
- **RST**: GPIO45
- **DC**: GPIO40
- **CS**: GPIO41
- **BL**: GPIO42 (Backlight, im Code fest auf HIGH)

#### Tasten
- **BTN_FREEZE** (Pause): GPIO39
- **BTN_MODE** (Modus): GPIO38
- **BTN_LOG** (Speichern): GPIO0

#### Stromversorgung
- **GND**: GND
- **3.3V**: 3V3
- **Backlight**: GPIO42, wird in `setup()` nach dem JTAG-Reset der Pins auf HIGH gesetzt
  (GPIO39-42 sind auf dem S3 die JTAG-Pins MTCK/MTDO/MTDI/MTMS)

#### Display-Orientierung und Farben
- `tft.setRotation(1)` dreht das Panel um 90 Grad, die logische Aufloesung wird 320x240
  (Querformat).
- MADCTL wird zusaetzlich mit MX|MY|MV|BGR (`0xE8`) beschrieben: das Panel ist
  gegenueber der ueblichen Richtung eingebaut (Spiegelung) und liefert die Farben in
  BGR-Reihenfolge -- ohne BGR-Bit sind Rot und Blau vertauscht.
- Falls das Bild nach dem Start kopfsteht oder gespiegelt ist, `LANDSCAPE_ROT` (1 oder 3)
  bzw. das MX-Bit in `LANDSCAPE_MADCTL` in `src/main.cpp` anpassen -- vier Kombinationen
  decken alle Richtungen ab.
- Die ST7789-Init-Tabelle von Adafruit sendet INVON, dadurch erscheint dieses Panel
  weiss auf schwarz-negativ; `setup()` schickt deshalb `tft.invertDisplay(false)`.

#### Panel-Aufloesung umschalten
Derselbe Code unterstuetzt 320x240 und 320x170; gewaehlt wird das ueber das Build-Flag
`-DLCD_320X170`. In `platformio.ini` liegen dafuer zwei Environments, die sich die
Board-Parameter teilen:

```bash
platformio run -e esp32s3_devkitc_1          # 320x240 (Standard, gilt fuer pio run)
platformio run -e esp32s3_devkitc_1_lcd170   # 320x170
```

- `PANEL_W` in `src/main.cpp` bestimmt Canvas-Hoehe und die Hochkant-Parameter von
  `tft.init()`; bei 320x170 berechnet die Adafruit-Library `colstart = 35` selbst.
- Fuer beide Aufloesungen gibt es ein eigenes vertikales Raster: bei 320x170 ruecken
  alle Bloecke nach oben, saemtliche Messwerte bleiben erhalten, nur Fusszeilen
  entfallen (Titel des PPFD-Balkens, Fusszeilen von Spektrum/Kanaelen, Farbtemperatur-
  Hinweis).
- Nach dem Tausch auf ein 320x170-Panel ggf. `LANDSCAPE_ROT` / MADCTL wie oben
  beschrieben nachziehen.

## Schaltschema

```
ESP32-S3              AS7341-V2
├─ GPIO1 (SDA) ────── SDA
├─ GPIO2 (SCL) ────── SCL
└─ GND ────────────── GND

ESP32-S3              GMT020-02 (ST7789)
├─ GPIO21 (SCLK) ──── SCLK
├─ GPIO47 (MOSI) ──── MOSI
├─ GPIO45 (RST) ───── RST
├─ GPIO40 (DC) ────── DC
├─ GPIO41 (CS) ────── CS
├─ GPIO42 (BL) ────── BL
├─ 3.3V ───────────── VCC
└─ GND ────────────── GND

ESP32-S3              Tasten
├─ GPIO39 ──── Button FREEZE (gegen GND)
├─ GPIO38 ──── Button MODE (gegen GND)
├─ GPIO0 ───── Button LOG (gegen GND)
└─ GND ────── Button GND (alle Tasten)
```

## Funktionen und Bedienung

### Display-Modi

Die Oberflaeche folgt dem Layout-Referenzbild `file.png`: schwarzer Grund, Haarlinien,
kleine graue Labels ueber grossen weissen Werten, pro Bildschirm eine Akzentfarbe
(Pflanzenlicht = gruen, Spektrum = blau, Kanaele/Profidaten = bernstein). Alle vier
Bildschirme sind Karten-Layouts im Querformat (320x240 bzw. 320x170, je Aufloesung
ein eigenes vertikales Raster -- siehe "Panel-Aufloesung umschalten"). Die Labels sind chinesisch
(aus dem Punktmatrix-Subset `include/cn_font.h`, ca. 8 KB), die Zahlen zeichnet weiterhin
die eingebaute ASCII-Schrift.

#### Chinesische Schrift
`include/cn_font.h` wird von `tools/gen_cn_font.py` erzeugt: das Skript sammelt alle
CJK-Zeichen aus den String-Literalen in `src/main.cpp`, rendert sie mit Microsoft YaHei
in 12 px / 16 px und schreibt sie als C-Arrays. Nach Textaenderungen einfach
`python tools/gen_cn_font.py` erneut ausfuehren (benoetigt Pillow).

#### 1. Pflanzenlicht (Standard)
- **PPFD**: Photosynthetically Active Radiation (0-1000 μmol/m²/s) als Hauptwert,
  darunter der Balken 0-1000 μmol/m²/s
- **R/FR**: Verhaeltnis F7 (630 nm) / F8 (680 nm)
- **PEAK / CENTROID**: Kanal mit dem hoechsten Rohwert bzw. spektraler Schwerpunkt (nm)
- **SAETTIGUNG**: gesaettigt ja/nein
- **Fusszeile**: Gain und Integrationszeit, Sensorstatus

#### 2. Spektrum
- **Obere drei Felder**: Peak-Wellenlaenge, spektraler Schwerpunkt, Saettigung
- **RELATIVE INTENSITAET**: Spektralkurve ueber die 8 Kanaele mit Gitterlinien
  0/50/100 und Achsenbeschriftung 415/555/680 nm
- **Farbband**: Farbverlauf der 8 Kanaele von 415 bis 680 nm
- **Fusszeile**: Kanalanzahl und Wellenbereich, Integrationszeit

#### 3. Flimmererkennung
- **Flimmerfrequenz**: Rohsamples des FD-Blocks werden per FIFO (128 Samples pro Fenster,
  ca. 1.67 kSa/s = 216 Schritte x 2.78 us) geholt und im Host per Schmitt-Trigger-Nulldurchgang
  gezaehlt. Anzeige mit einer Nachkommastelle; bei zu kleinem Spitze-Spitze-Wert oder
  inkonsistenten Perioden erscheint "kein Flimmern"
- **Netzfrequenz**: 100±3 Hz entspricht 50 Hz Netz, 120±3 Hz entspricht 60 Hz Netz
- **Band / Verfahren**: 9-830 Hz (Nyquist 833 Hz), FD-Rohdaten, Messung alle 3 s
- **Auto-Bereich**: Der ADC-Vollausschlag entspricht etwa FD_TIME (counts); zu hohe
  Verstaerkung clippt die Wellenform. Daher automatische Umschaltung zwischen 0.5x und 512x
  in 4x-Schritten: herunter nur nahe Vollausschlag, herauf nur wenn 4x noch unter Vollausschlag
  bleibt -- sonst bliebe die Verstaerkung in einer toten Zone haengen
- **Rauschunterdrueckung**: Schmitt-Trigger (mean±pp/4) plus Periodenkonsistenz -- weichen die
  Abstaende aufeinanderfolgender steigender Flanken um mehr als 30 % vom Mittel ab, gilt das
  Signal als Rauschen. Die Toleranz waechst mit der Sample-Dichte (1.5 + 0.15 Samples/Periode),
  damit die Quantisierung bei wenigen Samples pro Periode echte Signale nicht verwirft.
  Gleichlicht (Taschenlampe, Sonne) zeigt damit stabil "kein Flimmern" statt einer Scheinfrequenz
- **Schutz vor Ueberlicht**: Starkes Licht laesst den FD-Analogteil verriegeln (Messwert
  haengt auf einem angehobenen Konstantwert oder das Fenster ist komplett 0). Nach drei
  auffaelligen Fenstern folgt ein Tiefen-Reset: PON=0 mit 200 ms Entladung, FIFO_CLR,
  Saturationsflags loeschen, ROM_RESET, Integrationszeit/Verstaerkung neu setzen -- ohne
  Neustart des Geraets
- **Spektrum-Lesen blockiert nicht mehr**: `readAllChannels()` der Bibliothek wartet intern
  unbegrenzt (`delayForData(0)`). Stattdessen wird die nicht-blockierende API mit 400-ms-Timeout
  genutzt; bei Timeout werden ENABLE/STATUS2/STATUS6 ausgegeben und der Sensor zurueckgesetzt

#### 4. Kanaele
- **F1-F8**: Rohwerte (counts) als 4x2-Raster, jeweils mit Wellenlaenge und Prozentanteil
- **CLEAR / NIR / LOG**: Breitband-Kanal, NIR-Kanal und Anzahl gespeicherter Datensaetze
- **Fusszeile**: Saettigungsschwelle und Hinweis auf Rohwerte

#### 5. Profidaten
- **PEAK / CENTROID / BLAU / ROT**: direkt aus den 8 Kanaelen berechnet
- **R/FR / R:B**: Verhaeltnis 630/680 nm bzw. Rot/Blau
- **CLEAR / NIR / SAT LIMIT**: Breitband-Kanal, NIR-Kanal, ADC-Saettigungsschwelle
- **Hinweis**: CCT, Duv, Ra und R1-R14 fehlen bewusst -- dafuer waere ein vollstaendiges
  SPD mit 5-nm-Aufloesung noetig, das die 8 Breitbandkanaele des AS7341 nicht liefern

### Farbtest-Seite
Mit `TEST_COLORS = true` in `src/main.cpp` zeigen alle Bildschirme statt der UI sieben
Farbbalken (rot, orange, gelb, gruen, cyan, blau, violett) samt RGB565- und RGB-Werten.
Damit laesst sich die Kanalfolge des Panels pruefen (dieses Panel ist BGR, daher das
BGR-Bit in MADCTL). Nach der Pruefung wieder auf `false` setzen.

### Tasten und ihre Funktionen

#### BTN_FREEZE (GPIO39) - Pausieren
- **Kurzes Druecken**: Schaltet Pause ein/aus
- **Effekt**: Status zeigt "PAUSE" (bernstein) und das Display aktualisiert nicht mehr
- **Bemerkung**: Waehrend Pause ist aktiv, kann nicht zwischen Modi umgeschaltet werden
- **In allen Modi verfuegbar**: Ja

#### BTN_MODE (GPIO38) - Modus wechseln
- **Kurzes Druecken**: Wechselt zyklisch zwischen Pflanzenlicht, Spektrum,
  Flimmererkennung, Kanaelen und Profidaten
- **Effekt**: Display zeichnet sofort den naechsten Bildschirm
- **Bemerkung**: Funktioniert nur wenn Pause NICHT aktiv ist

#### BTN_LOG (GPIO0) - Daten speichern
- **Kurzes Druecken**: Speichert aktuelle Messwerte in Flash
- **Feedback**: Zaehler "LOG n/1000" im Display (Plant-Light- und Channels-View) und Serial-Ausgabe
- **Kapazitaet**: Bis zu 1000 Datensaetze moglich
- **Speicher**: Nutzt 75% des freien Flash-Speichers

## Datenlogging und Uebertragung

### Speicher
- **Kapazitaet**: Bis zu 1000 Messdatensaetze
- **Pro Satz**: ~32 Bytes (Zeitstempel + 8 Kanaele + berechnete Werte)
- **Speicherort**: Flash-Memory via NVS (Non-Volatile Storage)

### Datensatz-Struktur
```json
{
  "t": 120,           // Zeitstempel in Sekunden seit Start
  "p": 45.5,          // PPFD (umol/m2/s)
  "r": 1.23,          // R:B Ratio
  "b": 35,            // Blau-Anteil (%)
  "a": 42,            // Rot-Anteil (%)
  "s": false,         // Saturation (1=ja, 0=nein)
  "f": [22, 99, 76, 147, 213, 250, 205, 75]  // F1-F8 Rohwerte
}
```

### USB-Befehle

Verbindung: **115200 Baud, 8N1**

#### LOG
- **Befehl**: `LOG`
- **Effekt**: Uebertraegt alle gespeicherten Datensaetze
- **Ausgabe**: JSON-Format mit Erklaerung der Felder

#### STATS
- **Befehl**: `STATS`
- **Effekt**: Zeigt Speicherstatistik
- **Ausgabe**: Anzahl gespeicherter Saetze und Auslastung

#### CLEAR
- **Befehl**: `CLEAR`
- **Effekt**: Loescht alle Datensaetze
- **Vorsicht**: Operation kann nicht rueckgaengig gemacht werden!

#### HELP
- **Befehl**: `HELP`
- **Effekt**: Zeigt alle verfuegbaren Befehle

## Startup-Verhalten

Beim Einschalten:
1. Serial-Ausgabe mit Erklaerung
2. AS7341-Sensor wird initialisiert
3. Logging-Statistik wird angezeigt
4. Plant-Light-View wird angezeigt (bereit fuer erste Messung)

## Sensor-Kalibrierung und Parameter

- **Integrationsdauer (ATIME)**: 35 (100ms)
- **Gain**: 1X
- **Abtastschritte (ASTEP)**: 999
- **Update-Verzoegerung**: ~1 Sekunde zwischen Messungen
- **Dunkelstrom-Schwelle**: 100 (Werte unter 100 werden als "kein Licht" behandelt)

## PPFD-Berechnung

Verwendet Multiple Linear Regression nach:
- Rahman et al. (2025)
- DOI: 10.20944/preprints202504.1750.v1
- Kalibriert fuer: GAIN_1X, 100ms Integration
- R²: 0.9998

## Fehlerbehebung

### Display zeigt nichts
- Pruefe USB-Stromversorgung
- Pruefe Display-Kabel (SPI-Verbindung)
- Pruefe Pin-Definitionen in Code

### Sensor wird nicht erkannt
- Pruefe I2C-Kabel (SDA/SCL)
- Pruefe Sensoradresse (Standard: 0x39)
- Serialmonitor auf "AS7341: nicht gefunden" Meldung ueberpruefen

### Tasten reagieren nicht
- Erhoehe Debounce-Zeit (momentan 200ms)
- Pruefe Verbindung gegen GND
- Pruefe GPIO-Pins

### Speicher voll
- Uebertrage Daten mit `LOG` Befehl
- Losche alte Daten mit `CLEAR` Befehl

## Spektrum-Analyse und Visualisierung

### Spektrum-Chart Tool
Im Ordner `html/` befindet sich ein interaktives Web-Tool zur Visualisierung der Spektraldaten.

**Datei**: `spektrum_chart.html`

**Features**:
- Visualisiert bis zu 8 Spektral-Kanäle (415nm - 680nm)
- Physikalisch korrekte Farb-Kodierung der Wellenlängen
- Mehrere Messungen gleichzeitig vergleichbar
- Live-Bearbeitung: Namen, Farben und Werte anpassbar
- Dark-Mode Support
- Responsive Design (Desktop/Tablet/Mobile)

**Verwendung**:
1. Oeffne `html/spektrum_chart.html` im Browser
2. Gebe deine Messwerte kommagetrennt ein (z.B. "22,69,58,125,194,277,212,96")
3. Passe Name und Farbe der Datenreihe an
4. Mehrere Messungen vergleichen mit "+ Datenreihe"

**Daten vom Gerät importieren**:
1. Verbinde ESP32 via USB
2. Oeffne Serial-Terminal (115200 baud)
3. Gebe `LOG` ein um alle gespeicherten Daten zu erhalten
4. Die Ausgabe erfolgt in JSON-Format
5. Extrahiere die "f" Werte (Spektral-Kanäle F1-F8) aus jedem JSON-Objekt
6. Fuege die Werte kommagetrennt ins HTML-Tool ein

**Beispiel JSON zu Daten**:
```json
{"t":120,"p":45.5,"r":1.23,"b":35,"a":42,"s":false,"f":[22,69,58,125,194,277,212,96]}
```
→ Werte eingeben: `22,69,58,125,194,277,212,96`

## Firmware Installation

### Option 1: Web-Flasher (Einfach - Kein Download noetig!)

1. **ESP32 Webflasher oeffnen**: https://espressif.github.io/esptool-js/
2. **Firmware herunter laden**: 
   - Kompiliere selbst mit PlatformIO (Option 2)
   - ODER: Warte auf erste [Release](../../releases) mit vorkompilierter `firmware.bin`
3. **Gerät verbinden**:
   - Verbinde ESP32-S3 via USB-Kabel mit Computer
   - Waehle den seriellen Port (COM...)
4. **Flashen**:
   - Klicke "Choose file" und waehle `firmware.bin`
   - Klicke "Program" 
   - Warte bis "Done" angezeigt wird
5. **Fertig!** Gerät startet automatisch

**Vorteil**: Funktioniert im Browser, kein Setup notwendig

### Option 2: PlatformIO (Entwickler)

**Erforderliche Libraries**:
- Adafruit AS7341 (@^1.2.2)
- Adafruit GFX Library (@^1.12.1)
- Adafruit ST7735/ST7789 Library (@^1.11.0)
- ArduinoJson (@^6.21.0)

**Installation und Upload**:
```bash
# PlatformIO IDE installieren
# https://platformio.org/

# Projekt klonen
git clone git@github.com:lucaswang0/Licht-Meter.git
cd Licht-Meter

# Kompilieren und hochladen (320x240-Panel)
platformio run -t upload -e esp32s3_devkitc_1
```

**IDE-Setup (optional)**:
Das Repo enthaelt eine `.clangd`-Datei. Sie ergaenzt clangd-basierte Editoren um das
Toolchain-Makro `__XTENSA__` und den newlib-Pfad (`sys-include`) der xtensa-Toolchain.
Ohne diese Angaben meldet der Editor falsche Fehler wie `'../hal.h' file not found`
oder unbekannte `GPIO_NUM_xx`, obwohl `platformio run` fehlerfrei baut. Fuer die
Include-Pfade im Editor einmalig `platformio run -t compiledb` ausfuehren; die dabei
erzeugte `compile_commands.json` ist per `.gitignore` ausgeschlossen.

## Binaerdateien erstellen

Um Binaerdateien fuer den Web-Flasher zu erstellen:

```bash
platformio run -e esp32s3_devkitc_1
```

Die Binaerdatei befindet sich dann in:
```
.pio/build/esp32s3_devkitc_1/firmware.bin
```

Diese Datei kann direkt im [ESP32 Webflasher](https://espressif.github.io/esptool-js/) verwendet werden.

## Lizenz

Dieses Projekt steht unter der **MIT License** - siehe [LICENSE](LICENSE) Datei fuer Details.

Kurz zusammengefasst: Du kannst diesen Code frei verwenden, aendern und verteilen. Behalte die Lizenz und die Urheberangaben bei.

## Autor und Beitraege

Entwickelt als tragbarer Spektralsensor fuer Lichtzusammensetzungs-Messungen in Gewachshaeusern und Kunstlicht-Anwendungen.

**Beitraege sind willkommen!** Siehe [CONTRIBUTING.md](CONTRIBUTING.md) (auf Englisch) fuer Richtlinien.

## Referenzen

- **PPFD Berechnung**: Rahman et al. (2025), DOI: 10.20944/preprints202504.1750.v1
- **AS7341 Sensor**: https://www.ams.com/as7341
- **ESP32-S3**: https://www.espressif.com/
- **Chart.js**: https://www.chartjs.org/
