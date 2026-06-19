# Licht-Meter Spektralsensor

Ein tragbarer Spektralsensor mit Live-Datenübertragung und Logging für die Messung von Lichtzusammensetzung und PPFD (Photosynthetically Active Radiation).

## Hardware-Anforderungen

### Komponenten
- **MCU**: ESP32-C3 Super Mini (nologo_esp32c3_super_mini)
- **Sensor**: AS7341-V2 (10-Kanal Spektralsensor, I2C)
- **Display**: GMT020-02 (ST7789, 240x320px, Portrait)
- **Tasten**: 3x Momentschalter (Taster)
- **Verbindung**: Micro-USB für Stromversorgung und Datenübertragung

### Pin-Belegung

#### I2C (Sensor-Kommunikation)
- **SDA**: GPIO3
- **SCL**: GPIO2

#### SPI (Display)
- **SCLK**: GPIO21
- **MOSI**: GPIO20
- **RST**: GPIO10
- **DC**: GPIO9
- **CS**: GPIO8

#### Tasten
- **BTN_FREEZE** (Pause): GPIO4
- **BTN_MODE** (Modus): GPIO5
- **BTN_LOG** (Speichern): GPIO6

#### Stromversorgung
- **GND**: GND
- **3.3V**: 3V3 (Display Backlight ist fest verdrahtet)
- **LED_OUT**: GPIO0 (Boot-Strapping-Pin, momentan nicht genutzt)

## Schaltschema

```
ESP32-C3              AS7341-V2
├─ GPIO3 (SDA) ────── SDA
├─ GPIO2 (SCL) ────── SCL
└─ GND ────────────── GND

ESP32-C3              GMT020-02 (ST7789)
├─ GPIO21 (SCLK) ──── SCLK
├─ GPIO20 (MOSI) ──── MOSI
├─ GPIO10 (RST) ────── RST
├─ GPIO9 (DC) ─────── DC
├─ GPIO8 (CS) ──────── CS
├─ 3.3V ────────────── VCC
└─ GND ────────────── GND

ESP32-C3              Tasten
├─ GPIO4 ──── Button FREEZE (gegen GND)
├─ GPIO5 ──── Button MODE (gegen GND)
├─ GPIO6 ──── Button LOG (gegen GND)
└─ GND ────── Button GND (alle Tasten)
```

## Funktionen und Bedienung

### Display-Modi

#### 1. Summary-Modus (Standard)
Zeigt Zusammenfassung der Messwerte:
- **PPFD**: Photosynthetically Active Radiation (0-1000 μmol/m²/s)
- **R:B Ratio**: Verhaeltnis Rot zu Blau
- **Blau-Anteil**: Prozentsatz der blauen Spektralanteile
- **Rot-Anteil**: Prozentsatz der roten Spektralanteile
- **SAT**: Saturation-Warnung (wenn Sensor ueberlastet)
- **PAUSE**: Zeigt an, wenn Display gefroren ist

#### 2. Spectrum-Modus
Zeigt alle 8 Spektral-Kanaele als Balkendiagramme:
- **F1**: 415nm (Violett)
- **F2**: 445nm (Blau)
- **F3**: 480nm (Zyan)
- **F4**: 515nm (Gruen)
- **F5**: 555nm (Gelb)
- **F6**: 590nm (Orange)
- **F7**: 630nm (Rot)
- **F8**: 680nm (Dunkelrot)

Alle Werte in Prozent relativ zum staerksten Kanal.

### Tasten und ihre Funktionen

#### BTN_FREEZE (GPIO4) - Pausieren
- **Kurzes Druecken**: Schaltet Pause ein/aus
- **Effekt**: Display zeigt "PAUSE" und aktualisiert nicht mehr
- **Bemerkung**: Waehrend Pause ist aktiv, kann nicht zwischen Modi umgeschaltet werden
- **In beiden Modi verfuegbar**: Ja

#### BTN_MODE (GPIO5) - Modus wechseln
- **Kurzes Druecken**: Wechselt zwischen Summary und Spectrum
- **Effekt**: Display wechselt zur anderen Ansicht
- **Bemerkung**: Funktioniert nur wenn Pause NICHT aktiv ist
- **Verzoegerung**: Bis zu 1 Sekunde bis Wechsel sichtbar (beim naechsten Sensor-Read)

#### BTN_LOG (GPIO6) - Daten speichern
- **Kurzes Druecken**: Speichert aktuelle Messwerte in Flash
- **Feedback**: Serial-Ausgabe zeigt Bestaetigungsmeldung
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
4. Summary-View wird angezeigt (bereit fuer erste Messung)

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
   - Verbinde ESP32-C3 via USB-Kabel mit Computer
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
git clone https://github.com/DEIN_USERNAME/Licht-Meter.git
cd Licht-Meter

# Kompilieren und hochladen
platformio run -t upload -e nologo_esp32c3_super_mini
```

## Binaerdateien erstellen

Um Binaerdateien fuer den Web-Flasher zu erstellen:

```bash
platformio run -e nologo_esp32c3_super_mini
```

Die Binaerdatei befindet sich dann in:
```
.pio/build/nologo_esp32c3_super_mini/firmware.bin
```

Diese Datei kann direkt im [ESP32 Webflasher](https://espressif.github.io/esptool-js/) verwendet werden.

## Lizenz

Dieses Projekt steht unter der **MIT License** - siehe [LICENSE](LICENSE) Datei fuer Details.

Kurz zusammengefasst: Du kannst diesen Code frei verwenden, aendern und verteilen. Behalte die Lizenz und die Urheberangaben bei.

## Autor und Beitraege

Entwickelt als tragbarer Spektralsensor fuer Lichtzusammensetzungs-Messungen in Gewachshaeusern und Kunstlicht-Anwendungen.

**Beitraege sind willkommen!** Siehe [CONTRIBUTING.md](CONTRIBUTING.md) fuer Richtlinien.

## Referenzen

- **PPFD Berechnung**: Rahman et al. (2025), DOI: 10.20944/preprints202504.1750.v1
- **AS7341 Sensor**: https://www.ams.com/as7341
- **ESP32-C3**: https://www.espressif.com/
- **Chart.js**: https://www.chartjs.org/
