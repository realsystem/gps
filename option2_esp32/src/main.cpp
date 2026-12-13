/*
 * LC29H(DA) <-> ESP32-WROOM-32 <-> Bluetooth Classic SPP  (Pixel 6 / SW Maps / GNSS Master)
 *
 *   LC29H TXD -> GPIO16 (RX2)        LC29H RXD <- GPIO17 (TX2)
 *   LC29H VCC <- 3V3, GND <-> GND
 *   LED BT     GPIO25 (blue)   - solid when phone connected, slow blink when waiting
 *   LED NMEA   GPIO26 (green)  - lit while valid NMEA arrives from the LC29H
 *   LED RTCM   GPIO27 (yellow) - lit while bytes (RTCM3) arrive from the phone
 *   KEEPALIVE  GPIO33 -> MOSFET gate (optional power-bank load pulse)
 *   MODE JUMPER GPIO4 to GND at boot -> Wi-Fi AP + TCP:9000 instead of Bluetooth
 *                                       (BT and Wi-Fi are never run together, for SPP stability)
 *
 * USB serial console (115200):
 *   $PAIR050,200        -> checksum and CRLF are appended automatically, sent to the LC29H
 *   !baud 460800        -> change the ESP<->GNSS UART baud on the fly
 *   !autobaud           -> re-scan baud rates
 * Status line every 5 s: link, baud, byte counters, ring drops, GGA fix quality.
 */
#include <Arduino.h>
#include <WiFi.h>
#include <BluetoothSerial.h>

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Bluetooth is not enabled (use an original ESP32 and an Arduino-ESP32 build with Bluedroid)
#endif
#if !defined(CONFIG_BT_SPP_ENABLED)
#error Serial Bluetooth (SPP) not available or not enabled
#endif

// ======================= USER CONFIG =======================
static const char*    BT_NAME        = "RTK-Rover";
static const char*    AP_SSID        = "RTK-ROVER";
static const char*    AP_PASS        = "rtkrover123";
static const uint16_t TCP_PORT       = 9000;
static const uint32_t GNSS_BAUD_PREF = 115200;   // tried first; set 460800 for >2 Hz / full GSV
static const bool     AUTOBAUD       = true;     // scan 460800/115200/230400/921600 at boot if preferred fails
static const uint32_t CPU_MHZ        = 80;       // 80 is enough for BT + UART and saves ~40 mA vs 240
constexpr int PIN_GNSS_RX = 16, PIN_GNSS_TX = 17;
constexpr int PIN_LED_BT = 25, PIN_LED_NMEA = 26, PIN_LED_RTCM = 27;
constexpr int PIN_KEEPALIVE = 33;                // set -1 to disable
constexpr int PIN_WIFI_JUMPER = 4;
static const uint32_t KA_PERIOD_MS = 8000, KA_ON_MS = 600;
// ===========================================================

template <size_t N>
struct Ring {                                     // drops OLDEST bytes on overflow
  uint8_t b[N]; size_t head = 0, tail = 0, cnt = 0; uint32_t dropped = 0;
  size_t size() const { return cnt; }
  void clear() { head = tail = cnt = 0; }
  void push(uint8_t c) {
    if (cnt == N) { tail = (tail + 1) % N; cnt--; dropped++; }
    b[head] = c; head = (head + 1) % N; cnt++;
  }
  size_t contiguous(const uint8_t*& p) const { p = &b[tail]; size_t m = N - tail; return cnt < m ? cnt : m; }
  void pop(size_t k) { tail = (tail + k) % N; cnt -= k; }
};

static BluetoothSerial SerialBT;
static WiFiServer      server(TCP_PORT);
static WiFiClient      client;
static Ring<8192>      toPhone;
static bool            wifiMode = false;
static bool            wasUp = false;
static uint32_t        baud = GNSS_BAUD_PREF;
static uint32_t        bytesFromGnss = 0, bytesToGnss = 0, nmeaOk = 0, nmeaBad = 0;
static uint32_t        lastNmeaMs = 0, lastPhoneMs = 0;
static int             ggaQuality = -1;

// ---------- NMEA helpers ----------
static bool nmeaValid(const char* s) {            // "$....*HH"
  if (s[0] != '$') return false;
  uint8_t x = 0; const char* p = s + 1;
  while (*p && *p != '*') x ^= (uint8_t)*p++;
  if (*p != '*' || !isxdigit((uint8_t)p[1]) || !isxdigit((uint8_t)p[2])) return false;
  return x == (uint8_t)strtoul(String(p + 1).substring(0, 2).c_str(), nullptr, 16);
}
static void feedGnssByte(uint8_t c) {
  static char line[128]; static size_t n = 0;
  if (c == '$') n = 0;
  if (n < sizeof(line) - 1) line[n++] = (char)c;
  if (c == '\n') {
    line[n] = 0;
    if (n > 9 && nmeaValid(line)) {
      nmeaOk++; lastNmeaMs = millis();
      if (line[3] == 'G' && line[4] == 'G' && line[5] == 'A') {   // $xxGGA,t,lat,N,lon,E,Q,...
        int commas = 0; for (size_t i = 0; i < n; i++) if (line[i] == ',' && ++commas == 6) { ggaQuality = atoi(&line[i + 1]); break; }
      }
    } else nmeaBad++;
    n = 0;
  }
}
static void sendToGnssWithChecksum(String cmd) {
  cmd.trim();
  if (cmd.length() < 2 || cmd[0] != '$') return;
  if (cmd.indexOf('*') < 0) {
    uint8_t x = 0; for (size_t i = 1; i < cmd.length(); i++) x ^= (uint8_t)cmd[i];
    char t[6]; snprintf(t, sizeof t, "*%02X", x); cmd += t;
  }
  cmd += "\r\n";
  Serial2.print(cmd);
  Serial.print("-> GNSS: "); Serial.print(cmd);
}

// ---------- baud detection ----------
static bool probeBaud(uint32_t b) {
  Serial2.updateBaudRate(b);
  while (Serial2.available()) Serial2.read();
  uint32_t ok0 = nmeaOk, t0 = millis();
  while (millis() - t0 < 1500) {
    while (Serial2.available()) feedGnssByte((uint8_t)Serial2.read());
    if (nmeaOk - ok0 >= 2) return true;
    delay(2);
  }
  return false;
}
static void autoDetectBaud() {
  const uint32_t cand[] = { GNSS_BAUD_PREF, 460800, 115200, 230400, 921600 };
  for (uint32_t b : cand) if (probeBaud(b)) { baud = b; Serial.printf("GNSS baud detected: %u\n", b); return; }
  baud = GNSS_BAUD_PREF; Serial2.updateBaudRate(baud);
  Serial.println("No valid NMEA seen at any baud - check wiring/power. Using preferred baud.");
}

// ---------- link abstraction ----------
static bool linkUp() {
  if (!wifiMode) return SerialBT.hasClient();
  WiFiClient nc = server.available();
  if (nc) { if (client) client.stop(); client = nc; client.setNoDelay(true); }
  return client && client.connected();
}

void setup() {
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  pinMode(PIN_LED_BT, OUTPUT); pinMode(PIN_LED_NMEA, OUTPUT); pinMode(PIN_LED_RTCM, OUTPUT);
  pinMode(PIN_KEEPALIVE, OUTPUT); digitalWrite(PIN_KEEPALIVE, LOW);
  pinMode(PIN_WIFI_JUMPER, INPUT_PULLUP);
  wifiMode = (digitalRead(PIN_WIFI_JUMPER) == LOW);

  Serial2.setRxBufferSize(8192);                  // must precede begin()
  Serial2.begin(GNSS_BAUD_PREF, SERIAL_8N1, PIN_GNSS_RX, PIN_GNSS_TX);
  if (AUTOBAUD) autoDetectBaud();

  if (wifiMode) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS, 6, 0, 2);
    server.begin();
    Serial.printf("Wi-Fi mode: AP '%s' -> %s:%u\n", AP_SSID, WiFi.softAPIP().toString().c_str(), TCP_PORT);
  } else {
    SerialBT.begin(BT_NAME);                      // Wi-Fi radio is never started in this mode
    Serial.printf("Bluetooth SPP up, name '%s' (pair in Android settings)\n", BT_NAME);
  }
}

static void pumpGnss() {                          // UART -> ring
  const bool up = linkUp();
  if (up && !wasUp) toPhone.clear();
  wasUp = up;
  uint8_t tmp[256];
  int n = Serial2.available(); if (n > 1024) n = 1024;
  while (n > 0) {
    int k = Serial2.readBytes(tmp, n > 256 ? 256 : n);
    if (k <= 0) break;
    n -= k; bytesFromGnss += k;
    for (int i = 0; i < k; i++) { feedGnssByte(tmp[i]); if (up) toPhone.push(tmp[i]); }
  }
}
static void pumpOut() {                           // ring -> BT/TCP, non-blocking: keep what isn't accepted
  if (!linkUp()) { toPhone.clear(); return; }
  const uint8_t* p; size_t len = toPhone.contiguous(p);
  if (!len) return;
  if (len > 512) len = 512;
  size_t w = wifiMode ? client.write(p, len) : SerialBT.write(p, len);
  toPhone.pop(w);
}
static void pumpIn() {                            // BT/TCP -> UART (RTCM3 corrections)
  int avail = wifiMode ? client.available() : SerialBT.available();
  if (avail <= 0) return;
  uint8_t buf[128];
  int k = avail > 128 ? 128 : avail;
  k = wifiMode ? client.read(buf, k) : (int)SerialBT.readBytes(buf, k);
  if (k > 0) { Serial2.write(buf, k); bytesToGnss += k; lastPhoneMs = millis(); }
}
static void console() {
  static String s;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c != '\n' && c != '\r') { s += c; continue; }
    if (s.startsWith("$")) sendToGnssWithChecksum(s);
    else if (s.startsWith("!baud ")) { baud = s.substring(6).toInt(); Serial2.updateBaudRate(baud); Serial.printf("baud=%u\n", baud); }
    else if (s.startsWith("!autobaud")) autoDetectBaud();
    s = "";
  }
}
static void ledsAndKeepalive(uint32_t now) {
  bool up = linkUp();
  digitalWrite(PIN_LED_BT, up ? HIGH : ((now % 1000) < 120));
  digitalWrite(PIN_LED_NMEA, (now - lastNmeaMs) < 1500 && nmeaOk);
  digitalWrite(PIN_LED_RTCM, (now - lastPhoneMs) < 2000 && bytesToGnss);
  if (PIN_KEEPALIVE >= 0) digitalWrite(PIN_KEEPALIVE, (now % KA_PERIOD_MS) < KA_ON_MS);
}
static void status(uint32_t now) {
  static uint32_t t = 0;
  if (now - t < 5000) return; t = now;
  Serial.printf("[%s] link=%d baud=%u fromGNSS=%u toGNSS=%u nmeaOK=%u bad=%u drops=%u GGAq=%d (1=GPS 2=DGPS 4=RTKfix 5=float)\n",
                wifiMode ? "WiFi" : "BT", linkUp(), baud, bytesFromGnss, bytesToGnss, nmeaOk, nmeaBad, toPhone.dropped, ggaQuality);
}

void loop() {
  uint32_t now = millis();
  pumpGnss();
  pumpOut();
  pumpIn();
  console();
  ledsAndKeepalive(now);
  status(now);
}
