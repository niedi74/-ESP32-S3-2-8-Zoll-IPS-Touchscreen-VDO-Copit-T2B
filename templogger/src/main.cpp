// Stand-alone Temp-Logger fuer 2x Typ-J Thermoelement (Zylinderkopf).
//
// Prinzip (Failsafe):
//   Beide Sensoren laufen im Ruhezustand ueber die NC-Kontakte der
//   Signal-Relais (Omron G6K-2F-Y, Goldkontakte, differenziell verdrahtet)
//   direkt zum analogen Umschalter / VDO-Instrument. Erst wenn der ESP32
//   die Relais ueber den ULN2003A anzieht (Logging AN), werden die
//   Thermoelemente auf die MAX31856-Wandler umgeschaltet.
//   Kein Strom / ESP32 tot / GPIO low  ->  Analog-Anzeige funktioniert IMMER.
//
// Bedienung:
//   - Web:    http://<ip>/        Status + Logging AN/AUS
//             /api                JSON (fuer eigene Auswertung)
//             /log.csv            Aufgezeichnete Werte als CSV
//   - Seriell (115200): log:on | log:off | status
//
// Hardware siehe templogger/README.md.

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#if __has_include("wifi_secret.h")
  #include "wifi_secret.h"
#else
  #define WIFI_SSID     ""
  #define WIFI_PASSWORD ""
#endif

// ---- Pinbelegung (ESP32 DevKit / WROOM-32) ----
// SPI = Standard-VSPI: SCK=18, MISO=19, MOSI=23 (beide MAX31856 teilen den Bus)
#define PIN_CS1     5    // Chip-Select MAX31856 #1 (Sensor 1)
#define PIN_CS2     17   // Chip-Select MAX31856 #2 (Sensor 2)
#define PIN_RELAY1  25   // -> ULN2003A IN1 -> Relais 1 (Sensor 1 auf digital)
#define PIN_RELAY2  26   // -> ULN2003A IN2 -> Relais 2 (Sensor 2 auf digital)

// Nach dem Anziehen der Relais kurz warten, bis Kontakte + Filter des
// MAX31856 eingeschwungen sind, sonst ist der erste Messwert Muell.
#define RELAY_SETTLE_MS  500
#define SAMPLE_MS        1000   // 1 Messung/Sekunde pro Sensor

// ---- MAX31856 Register ----
#define MX_CR0     0x00
#define MX_CR1     0x01
#define MX_CJTH    0x0A
#define MX_LTCBH   0x0C
#define MX_SR      0x0F
// CR0: Auto-Conversion, Open-Circuit-Detection Mode 1, 50-Hz-Netzfilter
#define MX_CR0_VAL 0x91
// CR1: Mittelung ueber 4 Samples, Thermoelement TYP J (0x02)
#define MX_CR1_VAL 0x22

static SPISettings mxSpi(1000000, MSBFIRST, SPI_MODE1);

static uint8_t mxRead8(uint8_t cs, uint8_t reg) {
  SPI.beginTransaction(mxSpi);
  digitalWrite(cs, LOW);
  SPI.transfer(reg & 0x7F);
  uint8_t v = SPI.transfer(0x00);
  digitalWrite(cs, HIGH);
  SPI.endTransaction();
  return v;
}

static void mxReadN(uint8_t cs, uint8_t reg, uint8_t *buf, uint8_t n) {
  SPI.beginTransaction(mxSpi);
  digitalWrite(cs, LOW);
  SPI.transfer(reg & 0x7F);
  for (uint8_t i = 0; i < n; i++) buf[i] = SPI.transfer(0x00);
  digitalWrite(cs, HIGH);
  SPI.endTransaction();
}

static void mxWrite8(uint8_t cs, uint8_t reg, uint8_t val) {
  SPI.beginTransaction(mxSpi);
  digitalWrite(cs, LOW);
  SPI.transfer(reg | 0x80);
  SPI.transfer(val);
  digitalWrite(cs, HIGH);
  SPI.endTransaction();
}

static bool mxInit(uint8_t cs) {
  mxWrite8(cs, MX_CR0, 0x00);        // Conversion aus fuer Konfiguration
  mxWrite8(cs, MX_CR1, MX_CR1_VAL);  // Typ J + 4x Mittelung
  mxWrite8(cs, MX_CR0, MX_CR0_VAL);  // Auto-Conversion an
  // Praesenz-Check: CR1 muss den geschriebenen Wert zurueckliefern
  return mxRead8(cs, MX_CR1) == MX_CR1_VAL;
}

// Thermoelement-Temperatur lesen. Rueckgabe false bei Fehler (Fault-Bit
// gesetzt, z.B. offener Fuehler = Relais steht noch auf Analog).
static bool mxReadTemp(uint8_t cs, float *tcTemp, float *cjTemp, uint8_t *fault) {
  *fault = mxRead8(cs, MX_SR);
  uint8_t b[3];
  mxReadN(cs, MX_LTCBH, b, 3);
  // 19-Bit-Wert mit Vorzeichen, LSB = 2^-7 Grad C
  int32_t raw = ((int32_t)((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
                           (uint32_t)b[2] << 8)) >> 13;
  *tcTemp = raw * 0.0078125f;
  uint8_t c[2];
  mxReadN(cs, MX_CJTH, c, 2);
  // Cold-Junction: 14 Bit mit Vorzeichen, LSB = 2^-6 Grad C
  int16_t cjRaw = (int16_t)((uint16_t)c[0] << 8 | c[1]) >> 2;
  *cjTemp = cjRaw * 0.015625f;
  return *fault == 0;
}

// ---- Zustand ----
static bool     g_sensorOk[2]  = { false, false };
static bool     g_logActive    = false;    // Relais angezogen = digital
static uint32_t g_settleUntil  = 0;
static float    g_temp[2]      = { NAN, NAN };
static float    g_coldJ[2]     = { NAN, NAN };
static uint8_t  g_fault[2]     = { 0, 0 };
static uint32_t g_sampleCount  = 0;

// Ringpuffer: bei 1 Hz reichen 30 Minuten Historie fuer /log.csv
struct Sample {
  uint32_t ms;
  float    t1, t2;
};
#define LOG_CAPACITY 1800
static Sample   g_log[LOG_CAPACITY];
static uint16_t g_logHead  = 0;   // naechste Schreibposition
static uint16_t g_logCount = 0;

static WebServer webServer(80);
static bool g_apMode = false;

// Relais schalten. AUS = NC = Analog-Pfad (Failsafe-Grundzustand).
static void setLogging(bool on) {
  if (on == g_logActive) return;
  g_logActive = on;
  digitalWrite(PIN_RELAY1, on ? HIGH : LOW);
  digitalWrite(PIN_RELAY2, on ? HIGH : LOW);
  if (on) {
    g_settleUntil = millis() + RELAY_SETTLE_MS;
  } else {
    g_temp[0] = g_temp[1] = NAN;
  }
  Serial.printf("Relais: %s (%s)\n", on ? "ANGEZOGEN" : "ABGEFALLEN",
                on ? "Sensoren -> MAX31856/Logging" : "Sensoren -> Analog-Anzeige");
}

static void logAppend(uint32_t ms, float t1, float t2) {
  g_log[g_logHead] = { ms, t1, t2 };
  g_logHead = (uint16_t)((g_logHead + 1) % LOG_CAPACITY);
  if (g_logCount < LOG_CAPACITY) g_logCount++;
}

// ---- Web ----
static void handleRoot() {
  String html =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Temp-Logger</title><style>"
    "body{font-family:sans-serif;background:#111;color:#eee;margin:2em auto;max-width:26em;padding:0 1em}"
    "h1{font-size:1.3em}.v{font-size:2.2em;font-weight:bold}"
    ".card{background:#1d1d1d;border-radius:8px;padding:1em;margin:.8em 0}"
    ".ok{color:#5c5}.warn{color:#e93}.off{color:#888}"
    "a.btn{display:inline-block;background:#2a6;color:#fff;padding:.6em 1.2em;"
    "border-radius:6px;text-decoration:none;margin-right:.6em}"
    "a.btn.stop{background:#a33}a.btn.dl{background:#369}"
    "</style></head><body><h1>Temp-Logger (Typ J)</h1>";
  if (g_logActive) {
    for (int i = 0; i < 2; i++) {
      html += "<div class='card'>Sensor " + String(i + 1) + ": <span class='v ";
      if (!g_sensorOk[i])       html += "warn'>KEIN MODUL";
      else if (g_fault[i] != 0) html += "warn'>FEHLER 0x" + String(g_fault[i], HEX);
      else if (isnan(g_temp[i])) html += "off'>...";
      else html += "ok'>" + String(g_temp[i], 1) + " &deg;C";
      html += "</span></div>";
    }
    html += "<p><a class='btn stop' href='/log/off'>Logging AUS (zurueck auf Analog)</a></p>";
  } else {
    html += "<div class='card off'>Relais abgefallen &mdash; Sensoren laufen auf die "
            "<b>Analog-Anzeige</b> (Failsafe-Grundzustand).</div>"
            "<p><a class='btn' href='/log/on'>Logging AN (auf ESP32 umschalten)</a></p>";
  }
  html += "<p><a class='btn dl' href='/log.csv'>CSV herunterladen (" + String(g_logCount) +
          " Messungen)</a></p>"
          "<script>setTimeout(()=>location.reload(),3000)</script></body></html>";
  webServer.send(200, "text/html", html);
}

static void handleApi() {
  String json = "{";
  json += "\"logging\":" + String(g_logActive ? "true" : "false");
  for (int i = 0; i < 2; i++) {
    String n = String(i + 1);
    json += ",\"sensor" + n + "\":{";
    json += "\"present\":" + String(g_sensorOk[i] ? "true" : "false");
    json += ",\"fault\":" + String(g_fault[i]);
    json += ",\"temp\":" + (isnan(g_temp[i]) ? String("null") : String(g_temp[i], 2));
    json += ",\"coldJunction\":" + (isnan(g_coldJ[i]) ? String("null") : String(g_coldJ[i], 2));
    json += "}";
  }
  json += ",\"samples\":" + String(g_sampleCount);
  json += ",\"uptimeMs\":" + String(millis());
  json += "}";
  webServer.send(200, "application/json", json);
}

static void handleLogCsv() {
  String csv = "millis;temp1_c;temp2_c\n";
  csv.reserve(g_logCount * 24 + 32);
  uint16_t start = (uint16_t)((g_logHead + LOG_CAPACITY - g_logCount) % LOG_CAPACITY);
  for (uint16_t i = 0; i < g_logCount; i++) {
    const Sample &s = g_log[(start + i) % LOG_CAPACITY];
    csv += String(s.ms) + ";" +
           (isnan(s.t1) ? String("") : String(s.t1, 2)) + ";" +
           (isnan(s.t2) ? String("") : String(s.t2, 2)) + "\n";
  }
  webServer.sendHeader("Content-Disposition", "attachment; filename=templog.csv");
  webServer.send(200, "text/csv", csv);
}

static void startWeb() {
  webServer.on("/", handleRoot);
  webServer.on("/api", handleApi);
  webServer.on("/log.csv", handleLogCsv);
  webServer.on("/log/on",  []() { setLogging(true);  webServer.sendHeader("Location", "/"); webServer.send(303); });
  webServer.on("/log/off", []() { setLogging(false); webServer.sendHeader("Location", "/"); webServer.send(303); });
  webServer.begin();
}

static void wifiInit() {
  if (strlen(WIFI_SSID) > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("WiFi: verbinde mit '%s'...\n", WIFI_SSID);
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(250);
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("WiFi: verbunden, IP %s\n", WiFi.localIP().toString().c_str());
      return;
    }
    Serial.println("WiFi: keine Verbindung, starte Access-Point");
  }
  WiFi.mode(WIFI_AP);
  WiFi.softAP("TempLogger", "templog123");
  g_apMode = true;
  Serial.printf("WiFi: AP 'TempLogger' (templog123), IP %s\n",
                WiFi.softAPIP().toString().c_str());
}

void setup() {
  // ZUERST die Relais-Pins definiert auf LOW -> Analog-Pfad bleibt aktiv,
  // egal was der Rest des Boots macht.
  pinMode(PIN_RELAY1, OUTPUT); digitalWrite(PIN_RELAY1, LOW);
  pinMode(PIN_RELAY2, OUTPUT); digitalWrite(PIN_RELAY2, LOW);
  pinMode(PIN_CS1, OUTPUT); digitalWrite(PIN_CS1, HIGH);
  pinMode(PIN_CS2, OUTPUT); digitalWrite(PIN_CS2, HIGH);

  Serial.begin(115200);
  delay(200);
  Serial.println("\nTemp-Logger: 2x Typ-J via MAX31856, Failsafe-Relais G6K-2F-Y");

  SPI.begin();  // VSPI: SCK=18, MISO=19, MOSI=23
  g_sensorOk[0] = mxInit(PIN_CS1);
  g_sensorOk[1] = mxInit(PIN_CS2);
  Serial.printf("MAX31856 #1: %s, #2: %s\n",
                g_sensorOk[0] ? "OK" : "NICHT GEFUNDEN",
                g_sensorOk[1] ? "OK" : "NICHT GEFUNDEN");

  wifiInit();
  startWeb();
  Serial.println("Befehle: log:on | log:off | status");
}

void loop() {
  webServer.handleClient();

  // Serielle Befehle
  static String line;
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      line.trim(); line.toLowerCase();
      if      (line == "log:on")  setLogging(true);
      else if (line == "log:off") setLogging(false);
      else if (line == "status") {
        Serial.printf("Logging=%s T1=%.2f T2=%.2f Fault1=0x%02X Fault2=0x%02X Samples=%lu IP=%s\n",
                      g_logActive ? "AN" : "AUS", g_temp[0], g_temp[1],
                      g_fault[0], g_fault[1], (unsigned long)g_sampleCount,
                      g_apMode ? WiFi.softAPIP().toString().c_str()
                               : WiFi.localIP().toString().c_str());
      } else if (line.length() > 0) {
        Serial.println("Befehle: log:on | log:off | status");
      }
      line = "";
    } else if (line.length() < 32) {
      line += c;
    }
  }

  // Messen (nur wenn Relais angezogen und eingeschwungen)
  static uint32_t lastSample = 0;
  if (g_logActive && millis() >= g_settleUntil && millis() - lastSample >= SAMPLE_MS) {
    lastSample = millis();
    const uint8_t cs[2] = { PIN_CS1, PIN_CS2 };
    for (int i = 0; i < 2; i++) {
      if (!g_sensorOk[i]) { g_temp[i] = NAN; continue; }
      float t, cj; uint8_t f;
      bool ok = mxReadTemp(cs[i], &t, &cj, &f);
      g_fault[i] = f;
      g_coldJ[i] = cj;
      g_temp[i]  = ok ? t : NAN;
    }
    logAppend(lastSample, g_temp[0], g_temp[1]);
    g_sampleCount++;
    // CSV auch live auf Seriell, gleiche Spalten wie /log.csv
    Serial.printf("%lu;%.2f;%.2f\n", (unsigned long)lastSample, g_temp[0], g_temp[1]);
  }

  delay(5);
}
