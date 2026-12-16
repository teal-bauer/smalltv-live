// SmallTV Live firmware for the GeekMagic SmallTV-Ultra (ESP-12F / ESP8266, 240x240 ST7789 IPS).
//
// The TV becomes a WiFi display. A host renders the screen and streams changed rectangles of RGB565
// pixels over TCP; they are written straight to the panel. There is no framebuffer and nothing is
// written to flash while streaming.
//
// Compatibility with the stock firmware:
//  - The flash layout matches the stock Ultra firmware (4M3M) and LittleFS is never mounted, so the
//    stock filesystem (its web UI, settings and images) stays intact and the stock firmware can be
//    flashed back through /update.
//  - WiFi uses the station credentials stored in the SDK config. If they are missing or fail, an open
//    "SmallTV-Live" access point serves a WiFi form and /update at 192.168.4.1.
//
// See docs/protocol.md for the wire format and docs/security.md for the threat model.
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <SPI.h>
#include "lz4_stream.h"
#include <EEPROM.h>
extern "C" {
#include <user_interface.h>
}
#if __has_include("pull_config.h")
#include "pull_config.h"          // PULL_HOST, PULL_PORT, PULL_PATH, PULL_TOKEN, PULL_KEY_PEM
#include <WiFiClientSecure.h>
#define PULL_ENABLED
#endif

#ifndef FW_VERSION
#define FW_VERSION "1.0.0"
#endif

namespace {

// Pins: SCLK 14 and MOSI 13 are the fixed hardware SPI pins.
constexpr uint8_t PIN_DC = 0;
constexpr uint8_t PIN_RST = 2;
constexpr uint8_t PIN_CS = 15;
constexpr uint8_t PIN_BL = 5;          // backlight, active low

constexpr uint16_t WIDTH = 240;
constexpr uint16_t HEIGHT = 240;
constexpr uint16_t STREAM_PORT = 7777;
constexpr uint8_t DEFAULT_BACKLIGHT = 160;
constexpr uint32_t MAINTENANCE_WINDOW_MS = 10UL * 60UL * 1000UL;   // firmware upload and WiFi change after power-on
constexpr uint32_t HOST_SILENT_MS = 15UL * 1000UL;          // drop a host that sends nothing
constexpr uint32_t IDLE_SCREEN_MS = 2UL * 60UL * 1000UL;      // host silent this long: show the IP
constexpr uint32_t WIFI_JOIN_MS = 15UL * 1000UL;                 // per known network in range
constexpr uint32_t WIFI_JOIN_HIDDEN_MS = 8UL * 1000UL;           // per known network not seen in the scan
constexpr uint32_t WIFI_JOIN_TOTAL_MS = 60UL * 1000UL;
constexpr uint32_t WIFI_RETRY_MS = 30UL * 1000UL;
constexpr uint32_t SETUP_RETRY_EVERY_MS = 2UL * 60UL * 1000UL;   // setup mode: try the saved network again
constexpr uint32_t SETUP_RETRY_FOR_MS = 15UL * 1000UL;
constexpr const char* HOSTNAME = "smalltv";
constexpr const char* SETUP_AP = "SmallTV-Live";

constexpr uint16_t COLOR_BLACK = 0x0000;
constexpr uint16_t COLOR_WHITE = 0xFFFF;
constexpr uint16_t COLOR_GREY = 0x4208;
constexpr uint16_t COLOR_GREEN = 0x07E0;
constexpr uint16_t COLOR_AMBER = 0xFD20;

ESP8266WebServer web(80);
WiFiServer streamServer(STREAM_PORT);
WiFiClient hostPlain;
WiFiClient* hostConn = &hostPlain;   // the connection currently serving as host
inline WiFiClient& hostRef() { return *hostConn; }
uint8_t streamIters = 32;           // reads per loop() pass; the endpoint may tune it (see PullTune)
#define STR_(x) #x
#define STR(x) STR_(x)
#ifdef PULL_ENABLED
constexpr uint32_t PULL_IDLE_RETRY_MS = 2UL * 1000UL;     // sender had nothing to show
constexpr uint32_t PULL_RETRY_MS = 1UL * 1000UL;          // after a session or a failed connect
constexpr uint32_t PULL_REFUSED_RETRY_MS = 15UL * 1000UL;  // wrong token or path
BearSSL::WiFiClientSecure hostSecure;
uint32_t nextPullMs = 0;
String pullResult = "waiting";   // last answer, shown on the status page

// Settings the endpoint may change at run time with an "X-Tune: rx=4096 tx=512 suite=0 iters=64" response
// header: TLS receive and send buffer sizes, the one cipher suite offered (0 ChaCha20, 1 AES-128-GCM), and
// how many reads one loop() pass may do. They last until the next restart, so the defaults always return.
struct PullTune {
  uint16_t rx = 1024;
  uint16_t tx = 512;
  uint8_t suite = 0;
  uint8_t iters = 32;
};
PullTune pullTune;

long tuneValue(const String& line, const char* key, long current, long low, long high) {
  const int at = line.indexOf(key);
  if (at < 0) return current;
  return constrain(line.substring(at + strlen(key)).toInt(), low, high);
}

// Returns true when the line changed something.
bool applyTune(const String& line) {
  const PullTune before = pullTune;
  pullTune.rx = tuneValue(line, "rx=", pullTune.rx, 512, 8192);
  pullTune.tx = tuneValue(line, "tx=", pullTune.tx, 512, 2048);
  pullTune.suite = tuneValue(line, "suite=", pullTune.suite, 0, 1);
  pullTune.iters = tuneValue(line, "iters=", pullTune.iters, 8, 255);
  streamIters = pullTune.iters;
  return before.rx != pullTune.rx || before.tx != pullTune.tx || before.suite != pullTune.suite || before.iters != pullTune.iters;
}
#endif

bool setupMode = false;

// Known networks, most recently used first, kept in the EEPROM sector (the stock file system is untouched).
struct KnownNetwork {
  char ssid[33];
  char pass[65];
};
constexpr size_t MAX_KNOWN = 5;
constexpr uint32_t KNOWN_MAGIC = 0x314C5453;   // "STL1"
constexpr size_t KNOWN_BYTES = 8 + MAX_KNOWN * sizeof(KnownNetwork) + 4;
KnownNetwork known[MAX_KNOWN];
size_t knownCount = 0;
int currentKnown = -1;               // index joined at boot, for the status page
void knownRemember(const String& ssid, const String& pass);
void knownForget(size_t index);
uint8_t backlight = DEFAULT_BACKLIGHT;
uint32_t lastFrameMs = 0;
uint32_t framesShown = 0;
uint32_t bytesIn = 0;
uint32_t lastRxMs = 0;
bool streamedSinceIdle = false;
bool partialFrame = false;
#ifdef PULL_ENABLED
uint32_t pullStallSince = 0;
#endif

// Firmware upload state
bool updateRejected = false;
String updateError;

// ------------------------------------------------------------------ panel

// A chip-select edge resets the panel's serial interface, so a stray clock edge (from pin setup at
// power-on, for example) can't leave it out of step with the byte stream.
inline void panelSelect() {
  digitalWrite(PIN_CS, HIGH);
  delayMicroseconds(1);
  digitalWrite(PIN_CS, LOW);
}

inline void panelCommand(uint8_t c) {
  panelSelect();
  digitalWrite(PIN_DC, LOW);
  SPI.write(c);
  digitalWrite(PIN_DC, HIGH);
}

inline void panelData(uint8_t d) { SPI.write(d); }

void setBacklight(uint8_t level) {
  backlight = level;
  analogWrite(PIN_BL, 255 - level);
}

// Opens a write window; pixel bytes (RGB565, big endian) follow with DC high.
void panelWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  const uint16_t x1 = x + w - 1;
  const uint16_t y1 = y + h - 1;
  panelCommand(0x2A);  // CASET
  panelData(x >> 8); panelData(x & 0xFF); panelData(x1 >> 8); panelData(x1 & 0xFF);
  panelCommand(0x2B);  // RASET
  panelData(y >> 8); panelData(y & 0xFF); panelData(y1 >> 8); panelData(y1 & 0xFF);
  panelCommand(0x2C);  // RAMWR
}

void panelFill(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
  panelWindow(x, y, w, h);
  uint8_t chunk[64];
  for (size_t i = 0; i < sizeof(chunk); i += 2) {
    chunk[i] = color >> 8;
    chunk[i + 1] = color & 0xFF;
  }
  uint32_t left = static_cast<uint32_t>(w) * h * 2;
  while (left) {
    const uint32_t n = left > sizeof(chunk) ? sizeof(chunk) : left;
    SPI.writeBytes(chunk, n);
    left -= n;
  }
}

void panelInit() {
  pinMode(PIN_DC, OUTPUT);
  digitalWrite(PIN_DC, HIGH);
  pinMode(PIN_CS, OUTPUT);
  digitalWrite(PIN_CS, HIGH);
  pinMode(PIN_RST, OUTPUT);
  digitalWrite(PIN_RST, HIGH);

  // Set up SPI first, then reset the panel, so pin changes from SPI setup happen before the reset.
  SPI.begin();
  SPI.setFrequency(40000000);
  SPI.setDataMode(SPI_MODE3);
  delay(50);                           // panel supply settles after a cold power-on
  digitalWrite(PIN_RST, LOW); delay(20);
  digitalWrite(PIN_RST, HIGH); delay(150);

  panelCommand(0x01); delay(150);                     // SWRESET
  panelCommand(0x11); delay(120);                     // SLPOUT
  panelCommand(0x3A); panelData(0x55); delay(10);     // COLMOD: 16 bits per pixel
  panelCommand(0x36); panelData(0x00);                // MADCTL: RGB order, no rotation
  panelCommand(0x21);                                 // INVON: IPS panel
  panelCommand(0x13);                                 // NORON
  panelFill(0, 0, WIDTH, HEIGHT, COLOR_BLACK);
  panelCommand(0x29); delay(10);                      // DISPON
}

// ------------------------------------------------------------------ status screen

// Seven-segment digits avoid shipping a font. Cell is 14x24 px with a 3 px stroke.
void drawDigit(int x, int y, char ch, uint16_t color) {
  static const uint8_t SEGMENTS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
  if (ch == '.') {
    panelFill(x + 2, y + 21, 3, 3, color);
    return;
  }
  if (ch < '0' || ch > '9') return;
  const uint8_t s = SEGMENTS[ch - '0'];
  if (s & 0x01) panelFill(x + 2, y, 10, 3, color);
  if (s & 0x02) panelFill(x + 11, y + 2, 3, 10, color);
  if (s & 0x04) panelFill(x + 11, y + 12, 3, 10, color);
  if (s & 0x08) panelFill(x + 2, y + 21, 10, 3, color);
  if (s & 0x10) panelFill(x, y + 12, 3, 10, color);
  if (s & 0x20) panelFill(x, y + 2, 3, 10, color);
  if (s & 0x40) panelFill(x + 2, y + 10, 10, 3, color);
}

// Green bars: online, waiting for the host. Amber bars: setup access point.
void drawStatusScreen() {
  const String ip = setupMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  const uint16_t accent = setupMode ? COLOR_AMBER : COLOR_GREEN;
  panelFill(0, 0, WIDTH, HEIGHT, COLOR_BLACK);
  panelFill(20, 70, 200, 4, accent);
  int width = 0;
  for (char ch : ip) width += (ch == '.') ? 7 : 17;
  int x = (WIDTH - width) / 2;
  for (char ch : ip) {
    drawDigit(x, 108, ch, COLOR_WHITE);
    x += (ch == '.') ? 7 : 17;
  }
  panelFill(20, 166, 200, 4, accent);
}

// ------------------------------------------------------------------ stream protocol

constexpr size_t HEADER_SIZE = 9;
constexpr size_t MAX_PARAMS = 4;

enum class StreamState { Header, Pixels, Params, Compressed };

StreamState streamState = StreamState::Header;
uint8_t header[HEADER_SIZE];
size_t headerFill = 0;
uint32_t payloadLeft = 0;
uint8_t panelCmd = 0;
uint8_t params[MAX_PARAMS];
size_t paramFill = 0;
uint8_t rxBuffer[1460];

// 'Z' messages carry a rectangle of at most ZMAX pixel bytes as one LZ4 block; it is decoded into zBuffer
// and written to the panel once complete.
constexpr size_t ZMAX = 2400;
uint8_t zBuffer[ZMAX];
Lz4Stream zDecoder;
size_t zBytes = 0;

void resetStream() {
  // The panel retains unfinished writes even if the first frame never reached F.
  if (partialFrame) {
    drawStatusScreen();
    partialFrame = false;
    streamedSinceIdle = false;
  }
  streamState = StreamState::Header;
  headerFill = 0;
  payloadLeft = 0;
  paramFill = 0;
}

void dropHost() {
  hostRef().stop();
  resetStream();
}

// Panel commands the host may send: inversion on/off and memory access control (colour order).
bool panelCommandAllowed(uint8_t c, uint32_t len) {
  return ((c == 0x20 || c == 0x21) && len == 0) || (c == 0x36 && len == 1);
}

void startMessage() {
  const uint8_t type = header[0];
  const uint16_t x = header[1];
  const uint16_t y = header[2];
  const uint16_t w = static_cast<uint16_t>(header[3]) + 1;
  const uint16_t h = static_cast<uint16_t>(header[4]) + 1;
  payloadLeft = static_cast<uint32_t>(header[5]) | (static_cast<uint32_t>(header[6]) << 8) |
                (static_cast<uint32_t>(header[7]) << 16) | (static_cast<uint32_t>(header[8]) << 24);

  switch (type) {
    case 'R':
      if (x + w > WIDTH || y + h > HEIGHT || payloadLeft != static_cast<uint32_t>(w) * h * 2) {
        dropHost();
        return;
      }
      panelWindow(x, y, w, h);
      streamState = StreamState::Pixels;
      return;
    case 'Z': {
      const uint32_t pixelBytes = static_cast<uint32_t>(w) * h * 2;
      // The bound on the compressed size is LZ4's worst case for ZMAX input bytes.
      if (x + w > WIDTH || y + h > HEIGHT || pixelBytes > ZMAX || payloadLeft == 0 || payloadLeft > ZMAX + ZMAX / 255 + 16) {
        dropHost();
        return;
      }
      panelWindow(x, y, w, h);
      zBytes = pixelBytes;
      zDecoder.begin(zBuffer, zBytes);
      streamState = StreamState::Compressed;
      return;
    }
    case 'F':
      if (payloadLeft != 0) { dropHost(); return; }
      hostRef().write('K');
      partialFrame = false;
#ifdef PULL_ENABLED
      pullStallSince = 0;
#endif
      framesShown++;
      lastFrameMs = millis();
      streamedSinceIdle = true;
      return;
    case 'B':
      if (payloadLeft != 0) { dropHost(); return; }
      setBacklight(static_cast<uint8_t>(x));
      return;
    case 'C':
      if (!panelCommandAllowed(static_cast<uint8_t>(x), payloadLeft)) { dropHost(); return; }
      panelCmd = static_cast<uint8_t>(x);
      paramFill = 0;
      if (payloadLeft == 0) {
        panelCommand(panelCmd);
      } else {
        streamState = StreamState::Params;
      }
      return;
    default:
      dropHost();
      return;
  }
}

#ifdef PULL_ENABLED
// With nothing connected, dial the configured endpoint over TLS, then send a bearer token. The sender
// answers 200 and streams the usual messages, or 204 when it has nothing to show. The server is
// authenticated by the SHA-1 fingerprint of its certificate; dates are not checked. (Pinning the bare
// public key through setKnownKey fails the key-exchange signature check on this core.)
void pullHost() {
  if (setupMode || WiFi.status() != WL_CONNECTED || static_cast<int32_t>(millis() - nextPullMs) < 0) return;
  nextPullMs = millis() + PULL_RETRY_MS;
  static const uint16_t suites[] = {0xCCA9, 0xC02B};   // ECDHE-ECDSA with ChaCha20-Poly1305 / AES-128-GCM
  hostSecure.stop();
  hostSecure.setBufferSizes(pullTune.rx, pullTune.tx);
  hostSecure.setTimeout(6000);
  hostSecure.setCiphers(&suites[pullTune.suite], 1);
  hostSecure.setFingerprint(PULL_CERT_FP);
  if (!hostSecure.connect(PULL_HOST, PULL_PORT)) {
    pullResult = String(F("SSL error ")) + hostSecure.getLastSSLError();
    nextPullMs = millis() + PULL_REFUSED_RETRY_MS;   // a blocked connect also stalls the web page
    return;
  }
  hostSecure.print(F("GET " PULL_PATH " HTTP/1.1\r\nHost: " PULL_HOST "\r\nAuthorization: Bearer " PULL_TOKEN
                     "\r\nX-Caps: lz4\r\nX-Display-ID: "));
  hostSecure.print(WiFi.macAddress());
  hostSecure.print(F("\r\nConnection: close\r\n\r\n"));
  const String status = hostSecure.readStringUntil('\n');
  bool retune = false;
  for (int i = 0; i < 16; i++) {                // skip the response headers
    const String line = hostSecure.readStringUntil('\n');
    if (line.length() <= 1) break;
    if (line.startsWith(F("X-Tune:"))) retune = applyTune(line) || retune;
  }
  pullResult = status;
  pullResult.trim();
  if (retune) {                                 // reconnect right away with the new settings
    hostSecure.stop();
    nextPullMs = millis();
    return;
  }
  // Reassociate if TLS succeeds repeatedly but even the first frame stalls.
  const bool streaming = status.startsWith(F("HTTP/1.1 200"));
  if (!streaming && pullResult.length()) {
    pullStallSince = 0;
  } else if (!pullStallSince) {
    pullStallSince = millis();
  } else if (millis() - pullStallSince > IDLE_SCREEN_MS) {
    pullStallSince = 0;
    hostSecure.stop();
    WiFi.reconnect();
    return;
  }
  if (!streaming) {
    nextPullMs = millis() + (status.startsWith(F("HTTP/1.1 204")) ? PULL_IDLE_RETRY_MS : PULL_REFUSED_RETRY_MS);
    hostSecure.stop();
    return;
  }
  hostSecure.setNoDelay(true);
  hostConn = &hostSecure;
  resetStream();
  lastRxMs = millis();
}
#endif

void pumpStream() {
  // The newest connection wins: a host that reconnects must not be locked out by a stale session.
  WiFiClient incoming = streamServer.accept();
  if (incoming) {
    hostRef().stop();
    hostConn = &hostPlain;
    hostPlain = incoming;
    hostPlain.setNoDelay(true);
    resetStream();
    lastRxMs = millis();
  } else if (!hostRef().connected()) {
    if (partialFrame) resetStream();
#ifdef PULL_ENABLED
    pullHost();
#endif
  }
  if (!hostRef() || !hostRef().connected()) {
    if (hostRef()) dropHost();
    return;
  }
  if (millis() - lastRxMs > HOST_SILENT_MS) {   // half-open or hung connection
    dropHost();
    return;
  }

  // Bounded work per loop() so the web server and WiFi stack keep running.
  for (int i = 0; i < streamIters; i++) {
    const int available = hostRef().available();
    if (available <= 0) return;

    if (streamState == StreamState::Header) {
      const int n = hostRef().read(header + headerFill, min(static_cast<size_t>(available), HEADER_SIZE - headerFill));
      if (n <= 0) return;
      headerFill += n;
      bytesIn += n;
      lastRxMs = millis();
      if (headerFill == HEADER_SIZE) {
        headerFill = 0;
        startMessage();
      }
      continue;
    }

    const size_t want = min(static_cast<size_t>(available), min(static_cast<size_t>(payloadLeft), sizeof(rxBuffer)));
    const int n = hostRef().read(rxBuffer, want);
    if (n <= 0) return;
    payloadLeft -= n;
    bytesIn += n;
    lastRxMs = millis();

    if (streamState == StreamState::Pixels) {
      partialFrame = true;
      SPI.writeBytes(rxBuffer, n);
    } else if (streamState == StreamState::Compressed) {
      for (int k = 0; k < n; k++) {
        if (!zDecoder.feed(rxBuffer[k])) { dropHost(); return; }
      }
      if (payloadLeft == 0) {
        if (!zDecoder.complete()) { dropHost(); return; }
        partialFrame = true;
        SPI.writeBytes(zBuffer, zBytes);
      }
    } else {
      for (int k = 0; k < n && paramFill < MAX_PARAMS; k++) params[paramFill++] = rxBuffer[k];
      if (payloadLeft == 0) {
        panelCommand(panelCmd);
        for (size_t k = 0; k < paramFill; k++) panelData(params[k]);
      }
    }
    if (payloadLeft == 0) streamState = StreamState::Header;
  }
}

// ------------------------------------------------------------------ web

// Power-cycling the TV opens a 10 minute window for firmware upload and WiFi changes: physical access
// to the TV is the authorisation.
bool maintenanceWindowOpen() { return millis() < MAINTENANCE_WINDOW_MS; }
bool wifiChangeAllowed() { return setupMode || maintenanceWindowOpen(); }

// Defence against cross-site requests from a web page the user happens to have open:
//  - the Host header must name the TV itself (blocks DNS rebinding, where a hostile name points at the TV)
//  - a browser's Origin header, when sent, must be this TV
//  - requests a browser marks as cross-site are refused
// Command line tools send neither Origin nor Sec-Fetch-Site and are allowed.
bool hostIsThisTv(String host) {
  host.toLowerCase();
  const int colon = host.indexOf(':');
  if (colon >= 0) host.remove(colon);
  if (host.endsWith(".")) host.remove(host.length() - 1);
  const String ip = setupMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  return host == ip || host == F("smalltv.local") || host == F("smalltv");
}

// Per-boot secret for the TV's own forms. Another site can't read it (same-origin policy), so a forged
// form post can't include it. Scripts use the X-SmallTV-Live header instead, which a browser won't send
// cross-site without a CORS preflight that this server never approves.
String formToken;

void makeFormToken() {
  char buf[33];
  for (int i = 0; i < 4; i++) snprintf(buf + i * 8, 9, "%08x", ESP.random());
  formToken = buf;
}

bool requestIsSameOrigin() {
  if (!hostIsThisTv(web.hostHeader())) return false;
  if (web.header(F("Sec-Fetch-Site")) == F("cross-site")) return false;
  const String origin = web.header(F("Origin"));
  if (origin.length() == 0) return true;
  if (!origin.startsWith(F("http://"))) return false;
  return hostIsThisTv(origin.substring(7));
}

// State-changing requests: addressed to this TV, not cross-site, and carrying the form token or the
// scripting header.
bool requestTrusted() {
  if (!requestIsSameOrigin()) return false;
  if (web.hasHeader(F("X-SmallTV-Live"))) return true;
  return formToken.length() && web.arg(F("t")) == formToken;
}

String htmlEscape(const String& in) {
  String out;
  out.reserve(in.length() + 8);
  for (const char c : in) {
    switch (c) {
      case '&': out += F("&amp;"); break;
      case '<': out += F("&lt;"); break;
      case '>': out += F("&gt;"); break;
      case '"': out += F("&quot;"); break;
      case '\'': out += F("&#39;"); break;
      default: out += c;
    }
  }
  return out;
}

void handleStatus() {
  String s;
  s.reserve(640);
  s += F("SmallTV Live " FW_VERSION "\n");
  s += F("mode: "); s += setupMode ? F("setup access point") : F("station"); s += '\n';
  s += F("ip: "); s += setupMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString(); s += '\n';
  if (knownCount > 0) {
    s += F("known networks:");
    for (size_t i = 0; i < knownCount; i++) { s += i ? F(", ") : F(" "); s += known[i].ssid; }
    s += '\n';
  }
  if (!setupMode) {
    s += F("ssid: "); s += WiFi.SSID(); s += '\n';
    s += F("rssi: "); s += WiFi.RSSI(); s += F(" dBm\n");
  }
  s += F("host: "); s += (hostRef() && hostRef().connected()) ? hostRef().remoteIP().toString() : String(F("none")); s += '\n';
#ifdef PULL_ENABLED
  s += F("pull: " PULL_HOST ":" STR(PULL_PORT) ", last answer: "); s += pullResult; s += '\n';
  s += F("tune: rx="); s += pullTune.rx; s += F(" tx="); s += pullTune.tx; s += F(" suite="); s += pullTune.suite;
  s += F(" iters="); s += pullTune.iters; s += '\n';
  s += F("largest free block: "); s += ESP.getMaxFreeBlockSize(); s += '\n';
#endif
  s += F("frames: "); s += framesShown; s += '\n';
  s += F("bytes received: "); s += bytesIn; s += '\n';
  s += F("backlight: "); s += backlight; s += '\n';
  s += F("free heap: "); s += ESP.getFreeHeap(); s += '\n';
  s += F("uptime: "); s += millis() / 1000; s += F(" s\n");
  s += F("firmware upload and WiFi change: ");
  s += wifiChangeAllowed() ? F("open") : F("closed (power-cycle the TV, then use them within 10 minutes)");
  s += F("\n\n/update  firmware upload\n/wifi    WiFi network\n");
  web.send(200, F("text/plain; charset=utf-8"), s);
}

// Network page. Nearby network names come from the air, so they are escaped before going into HTML.
void sendWifiForm() {
  const int found = WiFi.scanNetworks();
  String page;
  page.reserve(1600);
  page += F("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
            "<title>SmallTV Live WiFi</title>"
            "<form method=post style='font:16px system-ui,sans-serif;max-width:320px;margin:40px auto'>"
            "<h3>WiFi network (2.4 GHz)</h3>");
  page.replace(F("<form method=post"), String(F("<form method=post action='/wifi?t=")) + formToken + "'");
  if (!setupMode) {
    page += F("<p>Connected to <b>");
    page += htmlEscape(WiFi.SSID());
    page += F("</b>.</p>");
  }
  page += F("<p>Network<br><input name=s list=nets maxlength=32 required autocomplete=off style='width:100%'>"
            "<datalist id=nets>");
  for (int i = 0; i < found && i < 20; i++) {
    const String name = WiFi.SSID(i);
    if (name.length() == 0) continue;
    page += F("<option value=\"");
    page += htmlEscape(name);
    page += F("\">");
  }
  WiFi.scanDelete();
  page += F("</datalist></p><p>Password<br><input name=p type=password maxlength=64 style='width:100%'></p>"
            "<p><button>Save and join now</button> <button name=later value=1 formnovalidate>Add for later</button></p>"
            "<p style='font-size:13px;color:#666'>If the TV can't join the network, it opens the SmallTV-Live "
            "network again after 30 seconds. \"Add for later\" only stores the network.</p></form>");
  if (knownCount > 0) {
    page += String(F("<form method=post action='/wifi?t=")) + formToken +
            F("' style='font:16px system-ui,sans-serif;max-width:320px;margin:0 auto 40px'><p>Known networks<br><select name=f>");
    for (size_t i = 0; i < knownCount; i++) {
      page += F("<option value=");
      page += i;
      page += '>';
      page += htmlEscape(known[i].ssid);
      page += F("</option>");
    }
    page += F("</select> <button>Forget</button></p></form>");
  }
  web.send(200, F("text/html; charset=utf-8"), page);
}

void handleWifi() {
  if (!wifiChangeAllowed()) {
    web.send(403, F("text/plain"), F("WiFi settings are closed. Power-cycle the TV and change them within 10 minutes."));
    return;
  }
  if (web.method() != HTTP_POST) {
    sendWifiForm();
    return;
  }
  if (!requestTrusted()) {
    web.send(403, F("text/plain"), F("Request refused: reload the page and try again."));
    return;
  }
  if (web.hasArg("f")) {                // forget a known network
    knownForget(static_cast<size_t>(web.arg("f").toInt()));
    web.send(200, F("text/plain"), F("Forgotten."));
    return;
  }
  const String ssid = web.arg("s");
  const String pass = web.arg("p");
  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 64 || (pass.length() > 0 && pass.length() < 8)) {
    web.send(400, F("text/plain"), F("Invalid network name or password (WPA passwords are 8 to 64 characters)."));
    return;
  }
  knownRemember(ssid, pass);
  if (web.hasArg("later")) {            // keep it for when that network is in range, and stay where we are
    web.send(200, F("text/plain"), F("Saved. The TV joins it whenever it starts where that network is in range."));
    return;
  }
  web.send(200, F("text/plain"), F("Saved. The TV restarts and joins the new network."));
  delay(300);
  dropHost();
  WiFi.persistent(true);              // stored in the SDK config, where the stock firmware keeps it
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  delay(500);
  ESP.restart();
}

const char UPDATE_FORM[] PROGMEM =
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
    "<title>SmallTV Live update</title>"
    "<form method=post enctype=multipart/form-data style='font:16px system-ui,sans-serif;max-width:360px;margin:40px auto'>"
    "<h3>Firmware update</h3><p>Upload a .bin or .bin.gz built for the SmallTV-Ultra (ESP8266).</p>"
    "<p><input type=file accept='.bin,.bin.gz' name=firmware required></p>"
    "<p><button>Update</button></p></form>";

void handleUpdateForm() {
  if (!maintenanceWindowOpen()) {
    web.send(403, F("text/plain"), F("Firmware upload is closed. Power-cycle the TV and upload within 10 minutes."));
    return;
  }
  String page = FPSTR(UPDATE_FORM);
  page.replace(F("<form method=post"), String(F("<form method=post action='/update?t=")) + formToken + "'");
  web.send(200, F("text/html; charset=utf-8"), page);
}

void handleUpdateUpload() {
  HTTPUpload& upload = web.upload();
  if (upload.status == UPLOAD_FILE_START) {
    updateError = "";
    updateRejected = !maintenanceWindowOpen() || !requestTrusted();
    if (updateRejected) return;
    dropHost();
    WiFiUDP::stopAll();
    const uint32_t maxSize = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if (!Update.begin(maxSize, U_FLASH)) updateError = Update.getErrorString();
  } else if (updateRejected || updateError.length()) {
    if (upload.status == UPLOAD_FILE_ABORTED) Update.end();
    return;
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) updateError = Update.getErrorString();
  } else if (upload.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) updateError = Update.getErrorString();
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.end();
    updateError = F("upload aborted");
  }
  yield();
}

void handleUpdateDone() {
  if (updateRejected) {
    web.send(403, F("text/plain"), maintenanceWindowOpen()
        ? F("Request refused: reload the update page and try again.")
        : F("Firmware upload is closed. Power-cycle the TV and upload within 10 minutes."));
    return;
  }
  if (updateError.length()) {
    web.send(500, F("text/plain"), String(F("Update failed: ")) + updateError);
    return;
  }
  web.send(200, F("text/plain"), F("Update complete. Restarting..."));
  delay(500);
  ESP.restart();
}

// ------------------------------------------------------------------ WiFi

uint32_t knownChecksum() {
  uint32_t sum = 0x811C9DC5;
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(known);
  for (size_t i = 0; i < sizeof(known); i++) sum = (sum ^ bytes[i]) * 16777619u;
  return sum ^ static_cast<uint32_t>(knownCount);
}

void knownSave() {
  EEPROM.put(0, KNOWN_MAGIC);
  EEPROM.put(4, static_cast<uint32_t>(knownCount));
  EEPROM.put(8, known);
  EEPROM.put(8 + sizeof(known), knownChecksum());
  EEPROM.commit();
}

void knownLoad() {
  EEPROM.begin(KNOWN_BYTES);
  uint32_t magic = 0, count = 0, sum = 0;
  EEPROM.get(0, magic);
  EEPROM.get(4, count);
  EEPROM.get(8, known);
  EEPROM.get(8 + sizeof(known), sum);
  knownCount = count <= MAX_KNOWN ? count : 0;
  if (magic != KNOWN_MAGIC || count > MAX_KNOWN || sum != knownChecksum()) {
    knownCount = 0;
    memset(known, 0, sizeof(known));
  }
  for (size_t i = 0; i < MAX_KNOWN; i++) {   // never trust stored strings to be terminated
    known[i].ssid[sizeof(known[i].ssid) - 1] = 0;
    known[i].pass[sizeof(known[i].pass) - 1] = 0;
  }
}

int knownFind(const char* ssid) {
  for (size_t i = 0; i < knownCount; i++) if (strcmp(known[i].ssid, ssid) == 0) return i;
  return -1;
}

// Put a network first, replacing its password if it is already known. Writes flash only on a change.
void knownRemember(const String& ssid, const String& pass) {
  const int at = knownFind(ssid.c_str());
  if (at == 0 && pass == known[0].pass) return;
  KnownNetwork entry{};
  strlcpy(entry.ssid, ssid.c_str(), sizeof(entry.ssid));
  strlcpy(entry.pass, pass.c_str(), sizeof(entry.pass));
  size_t last = at >= 0 ? at : (knownCount < MAX_KNOWN ? knownCount++ : MAX_KNOWN - 1);
  for (size_t i = last; i > 0; i--) known[i] = known[i - 1];
  known[0] = entry;
  knownSave();
}

// First boot with an empty list: adopt the network stored in the SDK config (the one used so far), so
// updating from the single-network firmware keeps the TV online. Once there is a list, it is the list that counts.
void knownLearnFromSdk() {
  if (knownCount > 0) return;
  station_config sdk{};
  if (!wifi_station_get_config_default(&sdk) || sdk.ssid[0] == 0) return;
  char ssid[33]{}, pass[65]{};
  memcpy(ssid, sdk.ssid, 32);
  memcpy(pass, sdk.password, 64);
  strlcpy(known[knownCount].ssid, ssid, sizeof(known[0].ssid));
  strlcpy(known[knownCount].pass, pass, sizeof(known[0].pass));
  knownCount++;
  knownSave();
}

void knownForget(size_t index) {
  if (index >= knownCount) return;
  for (size_t i = index; i + 1 < knownCount; i++) known[i] = known[i + 1];
  memset(&known[--knownCount], 0, sizeof(known[0]));
  knownSave();
}

// Join the first known network that works: those in range first (most recent first), then the rest, since
// a hidden network doesn't show up in a scan. Returns the index, or -1.
int joinKnownNetwork() {
  WiFi.disconnect();
  const int found = WiFi.scanNetworks();
  const uint32_t begin = millis();
  for (int round = 0; round < 2; round++) {
    for (size_t i = 0; i < knownCount; i++) {
      bool visible = false;
      for (int n = 0; n < found && !visible; n++) visible = WiFi.SSID(n) == known[i].ssid;
      if ((round == 0) != visible) continue;
      if (millis() - begin > WIFI_JOIN_TOTAL_MS) break;
      WiFi.begin(known[i].ssid, known[i].pass);
      const uint32_t attempt = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - attempt < (round == 0 ? WIFI_JOIN_MS : WIFI_JOIN_HIDDEN_MS)) delay(250);
      if (WiFi.status() == WL_CONNECTED) {
        WiFi.scanDelete();
        return i;
      }
    }
  }
  WiFi.scanDelete();
  return -1;
}

void startWifi() {
  WiFi.persistent(false);             // don't rewrite the stored config on every boot
  WiFi.mode(WIFI_STA);
  WiFi.hostname(HOSTNAME);
  knownLoad();
  knownLearnFromSdk();                // the network stored in the SDK config, as before
  currentKnown = joinKnownNetwork();
  if (currentKnown > 0) {
    const KnownNetwork joined = known[currentKnown];   // most recently used first from now on
    knownRemember(joined.ssid, joined.pass);
    currentKnown = 0;
  }
  if (WiFi.status() != WL_CONNECTED) {
    // Setup mode. The known networks are still retried now and then (see retryKnownNetworks), so a TV that
    // booted before the router after a power cut goes back to normal on its own.
    setupMode = true;
    wifi_station_disconnect();
    WiFi.setAutoReconnect(false);
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(SETUP_AP);
  }
  WiFi.setSleepMode(WIFI_NONE_SLEEP);   // lower latency while streaming
}

// In setup mode, try one known network for 15 s every 2 minutes, in turn; restart into normal mode once one
// works. Between attempts the station is idle so phones connected to the setup network aren't disturbed.
void retryKnownNetworks() {
  static uint32_t attemptStart = 0;
  static bool attempting = false;
  static size_t next = 0;
  if (knownCount == 0) return;
  if (!attempting && millis() - attemptStart > SETUP_RETRY_EVERY_MS) {
    attempting = true;
    attemptStart = millis();
    const KnownNetwork& network = known[next++ % knownCount];
    WiFi.begin(network.ssid, network.pass);
  } else if (attempting && WiFi.status() == WL_CONNECTED) {
    ESP.restart();
  } else if (attempting && millis() - attemptStart > SETUP_RETRY_FOR_MS) {
    attempting = false;
    attemptStart = millis();
    wifi_station_disconnect();
  }
}

}  // namespace

void setup() {
  pinMode(PIN_BL, OUTPUT);
  analogWriteRange(255);
  analogWriteFreq(1000);
  setBacklight(0);                    // dark until the panel holds a defined image
  panelInit();
  setBacklight(DEFAULT_BACKLIGHT);
  panelFill(20, 118, 200, 4, COLOR_GREY);   // joining WiFi

  startWifi();
  if (!setupMode) MDNS.begin(HOSTNAME);

  web.on("/", HTTP_GET, handleStatus);
  web.on("/wifi", handleWifi);
  web.on("/update", HTTP_GET, handleUpdateForm);
  web.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  web.onNotFound([]() { web.send(404, F("text/plain"), F("Not found")); });
  web.collectHeaders("Origin", "Sec-Fetch-Site", "X-SmallTV-Live");
  makeFormToken();
  web.begin();

  streamServer.begin();
  streamServer.setNoDelay(true);
  if (!setupMode) MDNS.addService("smalltv-live", "tcp", STREAM_PORT);

  drawStatusScreen();
}

void loop() {
  web.handleClient();
  if (!setupMode) MDNS.update();
  pumpStream();

  if (streamedSinceIdle && millis() - lastFrameMs > IDLE_SCREEN_MS) {
    dropHost();
    if (streamedSinceIdle) drawStatusScreen();
    streamedSinceIdle = false;
  }

  if (setupMode) retryKnownNetworks();
  static uint32_t lastRetry = 0;
  if (!setupMode && WiFi.status() != WL_CONNECTED && millis() - lastRetry > WIFI_RETRY_MS) {
    lastRetry = millis();
    WiFi.reconnect();
  }
  yield();
}
