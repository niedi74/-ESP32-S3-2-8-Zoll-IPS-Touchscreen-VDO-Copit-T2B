# Temp-Logger — 2× Typ-J Thermoelement mit Failsafe-Umschaltung

Stand-alone Projekt (eigener PlatformIO-Build, unabhängig vom
Touchscreen-/Uhr-Projekt im Repo-Root). Läuft auf einem normalen
ESP32 DevKit (WROOM-32).

## Prinzip

Zwei Typ-J-Thermoelemente (Zylinderkopf) laufen im Grundzustand über die
**NC-Kontakte** zweier Signal-Relais direkt auf den analogen Umschalter und
das VDO-Zeigerinstrument. Erst wenn der ESP32 die Relais anzieht, werden
die Fühler auf die MAX31856-Wandler umgeschaltet und geloggt.

```
Kein Strom / ESP32 aus / GPIO low  ──►  Analog-Anzeige funktioniert IMMER.
```

```
Sensor 1 (TC+) ── COM1 ─[Relais 1]─ NC1 ──► Analog-Umschalter ──► VDO
Sensor 1 (TC−) ── COM2 ─[  G6K   ]─ NC2 ──► Analog-Umschalter
                            │
                            ├────── NO1 ──► MAX31856 #1  T+
                            └────── NO2 ──► MAX31856 #1  T−

Sensor 2: identisch mit Relais 2 / MAX31856 #2
```

Beide Adern eines Fühlers gehen durch **dasselbe** Relais (differenziell) —
so heben sich die thermischen EMKs der Kontakte gegenseitig auf.

## Stückliste

| Bauteil | Typ | Anzahl |
|---|---|---|
| Signal-Relais (Goldkontakte, DPDT) | Omron **G6K-2F-Y-5VDC** | 2 |
| Relais-Treiber | **ULN2003A** (DIP-16) | 1 |
| Thermoelement-Wandler | **MAX31856** Breakout (SPI) | 2 |
| ESP32 | DevKit WROOM-32 o. ä. | 1 |

## Verdrahtung ESP32

| Signal | ESP32-GPIO | Hinweis |
|---|---|---|
| SPI SCK | 18 | VSPI, beide MAX31856 gemeinsam |
| SPI MISO | 19 | gemeinsam |
| SPI MOSI | 23 | gemeinsam |
| CS Sensor 1 | 5 | MAX31856 #1 |
| CS Sensor 2 | 17 | MAX31856 #2 |
| Relais 1 | 25 | → ULN2003A **IN1** |
| Relais 2 | 26 | → ULN2003A **IN2** |

ULN2003A: `OUT1/OUT2` → Relais-Spule −, Spule + → **5V** (VIN),
`COM` (Pin 9) → 5V (interne Freilaufdioden), `GND` → GND.
Die Relais-GPIOs werden beim Boot als Erstes definiert auf LOW gesetzt —
der Analog-Pfad bleibt dadurch auch während des Startens aktiv.

MAX31856-Module: VCC 3,3 V, GND, und die NO-Kontakte der Relais an
T+ / T−. In der Firmware ist **Typ J** konfiguriert (CR1 = 0x22,
4-fach-Mittelung, 50-Hz-Netzfilter).

## WLAN

`src/wifi_secret.example.h` nach `src/wifi_secret.h` kopieren und
Zugangsdaten eintragen. Ohne Datei (oder wenn die Verbindung fehlschlägt)
startet ein eigener Access-Point: **TempLogger** / `templog123`
(IP 192.168.4.1).

## Bedienung

| Weg | Aktion |
|---|---|
| `http://<ip>/` | Statusseite, Logging AN/AUS, CSV-Download |
| `http://<ip>/api` | JSON (Temperaturen, Faults, Cold-Junction) |
| `http://<ip>/log.csv` | Ringpuffer der letzten 30 min als CSV |
| Seriell 115200 | `log:on` \| `log:off` \| `status` |

Bei aktivem Logging wird 1× pro Sekunde gemessen und zusätzlich als
CSV-Zeile (`millis;temp1_c;temp2_c`) auf die serielle Konsole geschrieben.

## Build

```
cd templogger
pio run -t upload
pio device monitor
```
