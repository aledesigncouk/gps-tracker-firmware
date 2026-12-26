#include <DFRobot_SIM808.h>

#include "secrets.h"  // API_KEY, NOTIFY_PHONE_NUMBER, APN*, SERVER_*, API_PATH - gitignored, see secrets.h.example

#define GPS_POLL_INTERVAL_MS 2000

// 1 = full raw AT/HTTP dumps on every cycle (useful when debugging comms
// issues); 0 = concise one-line status only. Flip and reflash if something
// breaks in the field and the detailed logs are needed again.
#define DEBUG 0

// Pro Micro (ATmega32u4): Serial is USB, so the hardware UART Serial1 is free
// for the modem. Wiring: pin 1 (TX) -> SIM808 RXD, pin 0 (RX) -> SIM808 TXD.
HardwareSerial &modemSerial = Serial1;
DFRobot_SIM808 sim808(&modemSerial);

//************* status LEDs *************
// Wiring: pin -> 220k resistor -> LED anode, cathode -> GND.
//   SIM: off = modem not answering, blink = connecting, solid = GPRS+server up
//   GPS: off = GNSS not powered,    blink = searching,  solid = fix
#define LED_GPS_PIN 9
#define LED_SIM_PIN 10

enum LedState : uint8_t { LED_OFF, LED_BLINK, LED_ON };
volatile LedState gpsLed = LED_OFF;
volatile LedState simLed = LED_OFF;

// Driven from a Timer3 interrupt rather than loop(): setup() blocks for long
// stretches (init retries, up to 60s on AT+CIICR, connect retries), and the
// LEDs need to keep blinking through all of it. Timer3 is otherwise unused
// here (millis() is on Timer0; only tone() would clash).
static void writeLed(uint8_t pin, LedState state, bool phase) {
  digitalWrite(pin, state == LED_ON || (state == LED_BLINK && phase) ? HIGH : LOW);
}

ISR(TIMER3_COMPA_vect) {
  static bool phase = false;
  phase = !phase;
  writeLed(LED_GPS_PIN, gpsLed, phase);
  writeLed(LED_SIM_PIN, simLed, phase);
}

void initStatusLeds() {
  pinMode(LED_GPS_PIN, OUTPUT);
  pinMode(LED_SIM_PIN, OUTPUT);
  noInterrupts();
  TCCR3A = 0;
  TCCR3B = _BV(WGM32) | _BV(CS32);  // CTC mode, clk/256
  OCR3A = 15624;                     // 16MHz / 256 / 15625 = 4Hz tick -> 2Hz blink
  TCNT3 = 0;
  TIMSK3 = _BV(OCIE3A);
  interrupts();
}

// sized for the response only, not for high-volume data - this device just
// POSTs a single point and prints whatever comes back for visibility
char http_buffer[128];

// Send a raw AT command, capture the modem's exact reply into buf, and echo it
// to Serial - this is the capture loop proven reliable during GPS diagnostics
// (repeated clean AT+CGNSINF reads), reused here instead of a second one-off
// implementation since the DFRobot_SIM808 library's own helpers only return
// true/false and hide the actual response text.
//
// Returns as soon as the reply ends in a final result code ("OK" - which also
// covers "SHUT OK" - or "ERROR"); timeoutMs is only the upper bound for a
// modem that never answers. Previously the timer restarted on every byte, so
// each call always sat through the full timeout *after* the reply arrived -
// ~75s of dead time during boot (60s of it on AT+CIICR) and 3s per GPS poll.
// Commands with no final result code (AT+CIFSR replies with a bare IP) just
// run to the timeout, so give those a short one.
static bool endsWith(const char *s, size_t len, const char *suffix) {
  size_t n = strlen(suffix);
  return len >= n && memcmp(s + len - n, suffix, n) == 0;
}

void sendATRaw(const __FlashStringHelper *cmd, char *buf, size_t bufSize, unsigned long timeoutMs = 5000) {
  while (modemSerial.available()) modemSerial.read();
  modemSerial.print(cmd);
  modemSerial.print("\r\n");

  size_t len = 0;
  unsigned long start = millis();
  while (millis() - start < timeoutMs && len < bufSize - 1) {
    if (!modemSerial.available()) continue;
    buf[len++] = modemSerial.read();
    if (endsWith(buf, len, "OK\r\n") || endsWith(buf, len, "ERROR\r\n")) break;
  }
  buf[len] = '\0';

#if DEBUG
  Serial.print("> ");
  Serial.println(cmd);
  Serial.println(buf);
#endif
}

// Splits on ',' without collapsing adjacent delimiters, unlike strtok - needed
// because AT+CGNSINF leaves unset fields empty (e.g. "1,0,,,,,,,,,,,,,,,,,,,"),
// and strtok would silently skip those and misalign every field after them.
char *nextField(char **cursor) {
  if (!*cursor) return NULL;
  char *start = *cursor;
  char *comma = strchr(start, ',');
  if (comma) {
    *comma = '\0';
    *cursor = comma + 1;
  } else {
    *cursor = NULL;
  }
  return start;
}

struct GNSSFix {
  char utcDateTime[20];  // yyyyMMddhhmmss.sss
  float lat;
  float lon;
};

// Parses a raw AT+CGNSINF response (as captured by sendATRaw) into a GNSSFix.
// Fields: <run status>,<fix status>,<UTC time>,<lat>,<lon>,<alt>,<speed>,
// <course>,<fix mode>,<reserved>,<HDOP>,<PDOP>,<VDOP>,<reserved>,
// <GPS satellites in view>,<GNSS satellites used>,...
bool parseCGNSINF(char *buf, GNSSFix *fix) {
  char *p = strstr(buf, "+CGNSINF:");
  if (!p) return false;
  p += strlen("+CGNSINF:");

  nextField(&p);  // GNSS run status (unused)
  char *fixStatus = nextField(&p);
  char *utcTime = nextField(&p);
  char *lat = nextField(&p);
  char *lon = nextField(&p);

  if (!fixStatus || fixStatus[0] != '1') return false;
  if (!utcTime || !lat || !lon || !*utcTime || !*lat || !*lon) return false;
  if (strlen(utcTime) < 14) return false;  // yyyyMMddhhmmss - shorter means a corrupted/dropped read

  float parsedLat = atof(lat);
  float parsedLon = atof(lon);
  // A corrupted read (originally from SoftwareSerial dropping bytes; less
  // likely on the hardware UART but still possible, e.g. a brownout during a
  // GSM transmit burst) can still parse as *some* float, so sanity-check the
  // range instead of trusting whatever atof() gives.
  if (parsedLat < -90 || parsedLat > 90 || parsedLon < -180 || parsedLon > 180) return false;

  strncpy(fix->utcDateTime, utcTime, sizeof(fix->utcDateTime) - 1);
  fix->utcDateTime[sizeof(fix->utcDateTime) - 1] = '\0';
  fix->lat = parsedLat;
  fix->lon = parsedLon;
  return true;
}

//************* setup() steps *************

void silenceLeftoverGPSStream() {
  // The SIM808 module isn't power-cycled when the Arduino resets, so NMEA
  // streaming left on from a previous run keeps flooding the UART and
  // corrupts every AT command response until it's turned off. Deliberately
  // NOT sending AT+CGNSPWR=0 here: that fully powers down the GNSS engine
  // and forces a cold start next time it's turned back on, throwing away
  // any satellite lock across every re-upload during testing. Streaming
  // alone is enough to quiet the UART for init()/join()/connect() below.
  modemSerial.print(F("AT+CGNSTST=0\r\n"));
  delay(500);
  while (modemSerial.available()) modemSerial.read();
}

void initModem() {
  while (!sim808.init()) {
    delay(1000);
    Serial.print("Sim808 init error\r\n");
  }
  Serial.println("Sim808 OK");
  simLed = LED_BLINK;  // modem alive, network not up yet
}

// Bypasses DFRobot_SIM808::join() and drives the AT+CSTT/CIICR/CIFSR
// sequence directly. join() hard-codes a 5s timeout on AT+CIICR (the actual
// PDP context activation step), but per the SIMCom AT command manual that
// step can legitimately take up to 85s - so join() was reporting "join
// error" purely from giving up too early, not from signal or credit.
void connectGPRS() {
  char buf[48];
  while (true) {
    // Clears any half-open PDP context from a previous failed attempt -
    // without this, AT+CSTT below can itself return ERROR on retry.
    sendATRaw(F("AT+CIPSHUT"), buf, sizeof(buf), 5000);
    sendATRaw(F("AT+CSTT=\"" APN "\",\"" APN_USER "\",\"" APN_PASS "\""), buf, sizeof(buf), 5000);
    sendATRaw(F("AT+CIICR"), buf, sizeof(buf), 60000);
    if (strstr(buf, "OK")) break;

    int signalStrength;
    sim808.getSignalStrength(&signalStrength);
    Serial.print("GPRS join error, signal (AT+CSQ raw, 0-31, 99=unknown): ");
    Serial.println(signalStrength);
    delay(1000);
  }
  sendATRaw(F("AT+CIFSR"), buf, sizeof(buf), 1000);  // bare IP reply, no OK - runs to timeout
  Serial.println("GPRS OK");
}

void connectServer() {
  // Plain HTTP on port 80 - the SIM808 module has no reliable TLS/HTTPS
  // support, so the backend needs to accept plain HTTP for this endpoint.
  while (!sim808.connect(TCP, SERVER_HOST, SERVER_PORT)) {
    Serial.println("Connect error");
    delay(1000);
  }
  Serial.println("Server OK");
  simLed = LED_ON;
}

void powerOnGPS() {
  // power the GNSS engine only - streaming (AT+CGNSTST) is deliberately left
  // off, we poll AT+CGNSINF for fixes instead (see parseCGNSINF)
  char buf[32];
  sendATRaw(F("AT+CGNSPWR=1"), buf, sizeof(buf), 2000);
  bool ok = strstr(buf, "OK");
  Serial.println(ok ? "GPS power success" : "GPS power error (no OK)");
  if (ok) gpsLed = LED_BLINK;  // searching for fix
}

void setup() {
  initStatusLeds();  // first, so the LEDs reflect state through every blocking step below
  modemSerial.begin(9600);
  Serial.begin(9600);
  // USB serial on the 32u4 only exists once the host opens the port; wait
  // briefly so boot messages aren't lost, but don't block when running
  // without a computer attached.
  while (!Serial && millis() < 3000) {}

  silenceLeftoverGPSStream();
  initModem();
  // GPS goes on before the network so satellite acquisition (the slow part
  // of time-to-first-fix) overlaps with GPRS/TCP setup instead of starting
  // after it. Safe now that streaming is forced off above and fixes are
  // polled: the original "GPS last" ordering (SIM808_DEBUGGING.md #2) only
  // existed because NMEA streaming was flooding the AT replies.
  powerOnGPS();
  connectGPRS();
  connectServer();
}

//************* loop() steps *************

bool pollGPSFix(GNSSFix *fix) {
  // static: keeps this large buffer off the call stack, which was
  // overflowing on this 2KB-RAM chip when it was a local alive at the same
  // time as snprintf()/dtostrf()'s own stack usage - see SIM808_DEBUGGING.md
  static char atBuf[128];
  sendATRaw(F("AT+CGNSINF"), atBuf, sizeof(atBuf), 3000);
  return parseCGNSINF(atBuf, fix);
}

void postFixToServer(const GNSSFix &fix) {
  // AT+CGNSINF's UTC datetime (yyyyMMddhhmmss.sss) reformatted to ISO 8601
  static char isoTimestamp[21];
  snprintf(isoTimestamp, sizeof(isoTimestamp), "%.4s-%.2s-%.2sT%.2s:%.2s:%.2sZ",
      fix.utcDateTime, fix.utcDateTime + 4, fix.utcDateTime + 6,
      fix.utcDateTime + 8, fix.utcDateTime + 10, fix.utcDateTime + 12);

  static char latStr[12];
  static char lonStr[12];
  dtostrf(fix.lat, 1, 6, latStr);
  dtostrf(fix.lon, 1, 6, lonStr);

  static char http_post[256];
  int post_length = snprintf(http_post, sizeof(http_post),
      "POST " API_PATH "?lat=%s&lon=%s&timestamp=%s HTTP/1.1\r\n"
      "Host: " SERVER_HOST "\r\n"
      "X-API-KEY: " API_KEY "\r\n"
      "Content-Length: 0\r\n"
      "\r\n",
      latStr, lonStr, isoTimestamp);

#if DEBUG
  Serial.println("[POST] Request:");
  Serial.println(http_post);
#endif
  sim808.send(http_post, post_length);

  int ret = sim808.recv(http_buffer, sizeof(http_buffer) - 1);
  if (ret <= 0) {
    Serial.println("[POST] No response received, reconnecting...");
    // The socket only gets opened once, in connectServer() at boot; if the
    // server (or an idle timeout on the connection) closes it, every POST
    // after that fails the same way forever unless we reopen it here.
    simLed = LED_BLINK;
    sim808.close();
    connectServer();  // sets the LED back to solid once reconnected
  } else {
    http_buffer[ret] = '\0';
#if DEBUG
    Serial.print("[POST] Recv ");
    Serial.print(ret);
    Serial.print(" bytes: ");
    Serial.println(http_buffer);
#else
    char *statusStart = strstr(http_buffer, "HTTP/1.1 ");
    Serial.print("[POST] ");
    if (statusStart) {
      Serial.write(statusStart + 9, 3);  // 3-digit status code
      Serial.println();
    } else {
      Serial.println("response received");
    }
#endif
  }
}

void loop() {
  static unsigned long lastPoll = 0;
  if (millis() - lastPoll < GPS_POLL_INTERVAL_MS) return;
  lastPoll = millis();

  static GNSSFix fix;
  // Consecutive failed polls; the GPS LED only drops back to blinking after
  // a few in a row so one corrupted AT+CGNSINF read doesn't make it flicker.
  static uint8_t missedPolls = 0;
  if (pollGPSFix(&fix)) {
    missedPolls = 0;
    gpsLed = LED_ON;
#if !DEBUG
    Serial.print("[GPS] Fix: ");
    Serial.print(fix.lat, 6);
    Serial.print(",");
    Serial.println(fix.lon, 6);
#endif

    // one-time notification once network + GPS are both confirmed working -
    // sent here rather than at the end of setup() because setup() only
    // confirms the network, not GPS. Attempted once only, success or not:
    // the library doesn't document whether SMS is safe with the TCP socket
    // already open (see SIM808_DEBUGGING.md), so this also doubles as the
    // one real-world test of that - watch that postFixToServer() below
    // still gets a response right after this, on this same fix.
    static bool trackingStartedNotified = false;
    if (!trackingStartedNotified) {
      trackingStartedNotified = true;
      bool sent = sim808.sendSMS((char *)NOTIFY_PHONE_NUMBER, (char *)"GPS tracker: tracking started");
      Serial.println(sent ? "[SMS] Tracking-started notification sent" : "[SMS] Notification failed, continuing");
    }

    postFixToServer(fix);
  } else {
    if (missedPolls < 3 && ++missedPolls == 3 && gpsLed == LED_ON) gpsLed = LED_BLINK;
#if DEBUG
    Serial.println("[GPS] No fix yet, retrying...");
#endif
  }
}
