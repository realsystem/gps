/*
 * LC29H(DA)  <->  ESP8266  <->  Wi-Fi TCP   transparent bidirectional bridge
 *
 *   LC29H TXD  -> GPIO13 (D7)  = UART0 "swapped" RX
 *   LC29H RXD  <- GPIO15 (D8)  = UART0 "swapped" TX
 *   LC29H VCC  <- 3V3,  GND <-> GND
 *
 * Why swapped UART0 instead of SoftwareSerial:
 *   - SoftwareSerial is unreliable above ~57600-115200 baud once Wi-Fi is running
 *     and cannot do 460800 at all.  The LC29H ships at 460800 8N1.
 *   - Serial.swap() moves the hardware UART0 off GPIO1/3 (USB chip, boot-ROM
 *     garbage at 74880 baud) onto GPIO13/15, so flashing never fights the GNSS.
 *
 * Phone side:  connect GNSS Master (TCP client) to  192.168.4.1:9000  (AP mode)
 *              NMEA flows out; RTCM3 sent by the app flows back into the LC29H.
 *
 * LED (GPIO2, active low):  slow blink = waiting for client
 *                           solid on   = client connected (dips off when data moves)
 *                           fast blink = STA mode and Wi-Fi not connected
 */
#include <Arduino.h>
#include <ESP8266WiFi.h>

// ======================= USER CONFIG =======================
#define WIFI_MODE_AP 1                       // 1 = ESP makes its own AP, 0 = join phone hotspot (2.4 GHz!)
static const char*    AP_SSID   = "RTK-ROVER";
static const char*    AP_PASS   = "rtkrover123";   // >= 8 chars
static const uint8_t  AP_CHAN   = 6;
static const char*    STA_SSID  = "Pixel6-Hotspot";
static const char*    STA_PASS  = "change-me";
static const uint16_t TCP_PORT  = 9000;
static const uint32_t GNSS_BAUD = 460800;    // LC29H default. Use 115200 only if you reconfigured the module.
static const int      LED_PIN   = 2;         // on-board LED, active LOW
static const int      KEEPALIVE_PIN = -1;    // e.g. 5 (D1) -> MOSFET + resistor load; -1 = disabled
static const uint32_t KA_PERIOD_MS = 8000;   // power-bank keep-alive: load on for KA_ON_MS every period
static const uint32_t KA_ON_MS     = 600;
// ===========================================================

// Fixed-size byte ring. When full, the OLDEST byte is dropped (fresh NMEA beats stale NMEA).
template <size_t N>
struct Ring {
  uint8_t  b[N];
  size_t   head = 0, tail = 0, cnt = 0;
  uint32_t dropped = 0;
  size_t size() const { return cnt; }
  void clear() { head = tail = cnt = 0; }
  void push(uint8_t c) {
    if (cnt == N) { tail = (tail + 1) % N; cnt--; dropped++; }
    b[head] = c; head = (head + 1) % N; cnt++;
  }
  size_t contiguous(const uint8_t*& p) const { p = &b[tail]; size_t m = N - tail; return cnt < m ? cnt : m; }
  void pop(size_t k) { tail = (tail + k) % N; cnt -= k; }
};

static WiFiServer server(TCP_PORT);
static WiFiClient client;
static Ring<4096> toNet;                    // GNSS -> TCP
static uint32_t   lastActivity = 0;

static void ledWrite(bool on) { digitalWrite(LED_PIN, on ? LOW : HIGH); }

void setup() {
  pinMode(LED_PIN, OUTPUT);
  ledWrite(false);
  if (KEEPALIVE_PIN >= 0) { pinMode(KEEPALIVE_PIN, OUTPUT); digitalWrite(KEEPALIVE_PIN, LOW); }

  Serial.setRxBufferSize(2048);             // must precede begin()
  Serial.begin(GNSS_BAUD, SERIAL_8N1);
  Serial.swap();                            // UART0 -> GPIO13 (RX) / GPIO15 (TX)
  Serial.setDebugOutput(false);

  WiFi.persistent(false);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);       // lowest latency; costs ~15-20 mA
#if WIFI_MODE_AP
  WiFi.mode(WIFI_AP);
  IPAddress ip(192, 168, 4, 1);
  WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0));
  WiFi.softAP(AP_SSID, AP_PASS, AP_CHAN, false, 2);
#else
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(STA_SSID, STA_PASS);
#endif
  server.setNoDelay(true);
  server.begin();
}

void loop() {
  const uint32_t now = millis();

  // 1) accept a (new) client - newest connection wins
  WiFiClient nc = server.available();
  if (nc) {
    if (client) client.stop();
    client = nc;
    client.setNoDelay(true);
    toNet.clear();
  }
  const bool linked = client && client.connected();

  // 2) UART -> ring (bounded per pass so Wi-Fi stack keeps getting CPU)
  int n = Serial.available();
  if (n > 512) n = 512;
  while (n-- > 0) {
    int c = Serial.read();
    if (c < 0) break;
    if (linked) toNet.push((uint8_t)c);     // no client: just discard
  }

  if (linked) {
    // 3) ring -> TCP, never more than the socket can take right now (non-blocking)
    size_t room = client.availableForWrite();
    if (room && toNet.size()) {
      const uint8_t* p;
      size_t len = toNet.contiguous(p);
      if (len > room) len = room;
      if (len > 1024) len = 1024;
      size_t w = client.write(p, len);
      toNet.pop(w);
      if (w) lastActivity = now;
    }
    // 4) TCP -> UART (RTCM3 corrections), limited to free TX FIFO space
    int avail = client.available();
    int txRoom = Serial.availableForWrite();
    int k = avail < txRoom ? avail : txRoom;
    if (k > 256) k = 256;
    if (k > 0) {
      uint8_t buf[256];
      int r = client.read(buf, k);
      if (r > 0) { Serial.write(buf, r); lastActivity = now; }
    }
  } else {
    if (client) client.stop();
    toNet.clear();
  }

  // 5) LED
#if !WIFI_MODE_AP
  if (WiFi.status() != WL_CONNECTED) { ledWrite((now / 125) & 1); goto ka; }
#endif
  if (linked) ledWrite(!(now - lastActivity < 40));
  else        ledWrite((now % 1000) < 100);
#if !WIFI_MODE_AP
ka:
#endif
  // 6) power-bank keep-alive pulse
  if (KEEPALIVE_PIN >= 0) digitalWrite(KEEPALIVE_PIN, (now % KA_PERIOD_MS) < KA_ON_MS);
}
