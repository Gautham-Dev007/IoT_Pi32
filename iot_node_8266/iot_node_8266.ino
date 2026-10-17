/*
 * IoT hub node - ESP8266 (Wemos D1 / D1 mini / NodeMCU) + DHT11   (v1.0)
 *
 * The same node as the ESP32-S3 one (iot_node), for an ESP8266 board:
 *  - DHT11 temperature + humidity on GPIO 4 (see SENSOR_PIN below)
 *  - Finds the Pi hub on whatever network it joins:
 *      * Pi's own "IoTHub" Wi-Fi (Pi on Ethernet)  -> hub = gateway
 *      * any other network                         -> hub = iothub.local (mDNS),
 *        then the last address that worked, then MQTT_HOST from secrets.h
 *  - Store and forward: readings taken while the hub is unreachable are saved to
 *    flash with timestamps and sent when it returns (size depends on the flash
 *    layout: up to 8000 readings with a 1 MB file system)
 *  - Keeps its last ~6 minutes of sent readings and resends them after every
 *    reconnect, so a Pi power cut loses nothing
 *  - Firmware updates only from the hub it is connected to (iothub ota / deploy)
 *  - Blue on-board LED shows status (see below)
 *
 * Topics (base = home/<id>/):
 *   publishes : temp, hum, backlog, status, info, led/state, ota/status, log
 *   listens   : cmd, home/all/cmd, home/hub/time
 * Commands: reboot, info, identify, ota <url>, interval <s>, brightness <0-255>,
 *           clearbuffer, name <id>
 *
 * Wiring (DHT11):
 *   DHT11 VCC  -> 3V3          DHT11 GND -> GND
 *   DHT11 DATA -> GPIO 4, with a 10k resistor from DATA to 3V3
 *               (3-pin DHT11 modules on a small board already have it)
 *   GPIO 4 is the pin marked D2 on a D1 mini / NodeMCU, and SDA (also D4 or D14)
 *   on the Uno-shaped Wemos D1. The board's back usually prints the GPIO numbers.
 *   Do not use GPIO 0, 2 or 15: they decide how the chip boots.
 *
 * Build (arduino-cli, ESP8266 core 3.x, library DHTNEW):
 *   arduino-cli compile --fqbn esp8266:esp8266:generic \
 *     --board-options "FlashMode=dout,eesz=4M1M" --output-dir build iot_node_8266
 *   (eesz=4M1M: 4 MB flash, 1 MB for the offline buffer, room for OTA updates)
 *
 * Status LED (blue, on GPIO 2):
 *   slow breathing ......... online and healthy (short blink = reading sent)
 *   quick pulse ............ looking for Wi-Fi
 *   double blink ........... Wi-Fi OK, hub unreachable -> storing readings
 *   fast flicker ........... sending stored readings
 *   triple blink ........... sensor not reading
 *   steady on .............. firmware update
 *   fast strobe (10 s) ..... "Find node" from the dashboard
 */

#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <ESP8266httpUpdate.h>
#include <ESP8266HTTPClient.h>
#include <WiFiUdp.h>
#include <PubSubClient.h>
#include <LittleFS.h>
#include <dhtnew.h>
#include <time.h>
#include <sys/time.h>
#include "secrets.h"

// ---------- defaults (override in secrets.h) ----------
#ifndef SENSOR_PIN
#define SENSOR_PIN 4        // GPIO 4
#endif
#if defined(LED_PIN) && LED_PIN > 16   // an ESP32 secrets.h (LED_PIN 48): not a pin here
#undef LED_PIN
#endif
#ifndef LED_PIN
#define LED_PIN 2           // on-board blue LED (lights when the pin is LOW)
#endif
#ifndef LED_ACTIVE_LOW
#define LED_ACTIVE_LOW 1
#endif
#ifndef HUB_HOSTNAME
#define HUB_HOSTNAME "iothub"   // the Pi's hostname (iothub.local)
#endif
#ifndef AP_SSID
#define AP_SSID "IoTHub"        // Wi-Fi the Pi creates when it is on Ethernet
#endif
#ifndef AP_PASS
#define AP_PASS "iothub-nodes"
#endif
#ifndef MQTT_HOST
#define MQTT_HOST ""            // optional last-resort fixed IP
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#ifndef NODE_ID
#define NODE_ID ""              // e.g. "bedroom"; empty = esp-<chip id>
#endif
#define SENSOR_NAME "dht11"

static const char *FW_VERSION = "8266-1.1";

static const uint32_t INFO_EVERY_MS = 60000;
static const uint32_t BUF_MAX_RECORDS = 8000;
static const int DRAIN_BATCH = 20;
static const time_t VALID_EPOCH = 1700000000;   // anything earlier = clock not set

struct WifiNet { const char *ssid, *pass; };
static const WifiNet NETS[] = {{AP_SSID, AP_PASS}, {WIFI_SSID, WIFI_PASS}};   // priority order

WiFiClient netClient;
PubSubClient mqtt(netClient);
DHTNEW dht(SENSOR_PIN);
int dhtFails = 0;

String nodeId, base;
uint32_t intervalMs = 10000;
uint16_t bootId = 0;

// network
bool wifiWasUp = false;
uint32_t lastWifiAttempt = 0;
IPAddress brokerIP;
int mqttFails = 0;
uint32_t lastMqttTry = 0;

// sensor
bool sensorOk = false;
uint32_t lastSample = 0;
float lastTemp = NAN, lastHum = NAN;

// LED
uint8_t brightness = 40;
uint32_t identifyUntil = 0, pingAt = 0, lastLedFrame = 0;
int lastPwm = -1;

// OTA / misc
bool otaInProgress = false, rebootRequested = false, renamed = false;
String pendingOtaUrl;
uint32_t lastInfo = 0, lastDrain = 0;

String topic(const char *s) { return base + s; }
bool timeValid() { return time(nullptr) > VALID_EPOCH; }

void logMsg(const String &m) {
  Serial.println(m);
  if (mqtt.connected()) mqtt.publish(topic("log").c_str(), m.c_str());
}

// =====================================================================
// Settings: one small file per key in /cfg (the ESP8266 has no Preferences)
// =====================================================================
String prefGet(const char *key, const String &def) {
  File f = LittleFS.open(String("/cfg/") + key, "r");
  if (!f) return def;
  String v = f.readString();
  f.close();
  return v;
}
void prefPut(const char *key, const String &v) {
  if (prefGet(key, "\x01") == v) return;   // unchanged: save flash wear
  File f = LittleFS.open(String("/cfg/") + key, "w");
  if (!f) return;
  f.print(v);
  f.close();
}
long prefGetInt(const char *key, long def) {
  String v = prefGet(key, "");
  return v.length() ? v.toInt() : def;
}

// =====================================================================
// Store-and-forward buffer: ring of fixed-size records in /buf.bin
// (same record layout and backlog message as the ESP32 node)
// =====================================================================
struct __attribute__((packed)) Rec {
  uint32_t epoch;   // 0 if the clock was not set
  uint32_t upS;     // uptime (s) when taken
  uint16_t boot;    // boot counter, so uptime-only records can still be dated
  int16_t c100;     // temperature x100
  int16_t h100;     // humidity x100, NO_HUM if none
};
static const int16_t NO_HUM = INT16_MIN;
struct BufHdr { uint32_t magic, head, count, dropped, size; };
static const uint32_t BUF_MAGIC = 0x38425546;   // "FUB8"
static const char *BUF_PATH = "/buf.bin";
BufHdr hdr = {BUF_MAGIC, 0, 0, 0, 0};
bool fsReady = false, bufReady = false;

void bufSaveHdr(File &f) { f.seek(0, SeekSet); f.write((uint8_t *)&hdr, sizeof hdr); }

void bufInit() {
  if (!fsReady) { Serial.println("No file system - no offline buffer"); return; }
  // size the buffer to the file system: leave a quarter free for LittleFS itself
  FSInfo fi;
  LittleFS.info(fi);
  uint32_t fit = (uint32_t)((fi.totalBytes * 3 / 4) / sizeof(Rec));
  uint32_t want = fit < BUF_MAX_RECORDS ? fit : BUF_MAX_RECORDS;
  if (want < 50) { Serial.println("File system too small for an offline buffer"); return; }

  File f = LittleFS.open(BUF_PATH, "r");
  if (f) {
    f.read((uint8_t *)&hdr, sizeof hdr);
    bool ok = hdr.magic == BUF_MAGIC && hdr.size == want && hdr.head < want && hdr.count <= want &&
              f.size() == sizeof(BufHdr) + want * sizeof(Rec);
    f.close();
    if (ok) {
      bufReady = true;
      Serial.printf("Offline buffer: %u of %u stored readings\n", (unsigned)hdr.count, (unsigned)want);
      return;
    }
  }
  // create the full-size file once (avoids growing it later)
  f = LittleFS.open(BUF_PATH, "w");
  if (!f) return;
  hdr = {BUF_MAGIC, 0, 0, 0, want};
  f.write((uint8_t *)&hdr, sizeof hdr);
  uint8_t zero[256] = {0};
  size_t left = want * sizeof(Rec);
  while (left) { size_t n = left > sizeof zero ? sizeof zero : left; f.write(zero, n); left -= n; yield(); }
  f.close();
  bufReady = true;
  Serial.printf("Offline buffer created: room for %u readings\n", (unsigned)want);
}

void bufPush(float c, float h) {
  if (!bufReady) return;
  Rec r;
  r.epoch = timeValid() ? (uint32_t)time(nullptr) : 0;
  r.upS = millis() / 1000;
  r.boot = bootId;
  r.c100 = (int16_t)lroundf(c * 100);
  r.h100 = isnan(h) ? NO_HUM : (int16_t)lroundf(h * 100);
  uint32_t idx = (hdr.head + hdr.count) % hdr.size;
  if (hdr.count == hdr.size) { hdr.head = (hdr.head + 1) % hdr.size; hdr.dropped++; }
  else hdr.count++;
  File f = LittleFS.open(BUF_PATH, "r+");
  if (!f) return;
  f.seek(sizeof(BufHdr) + idx * sizeof(Rec), SeekSet);
  f.write((uint8_t *)&r, sizeof r);
  bufSaveHdr(f);
  f.close();
}

// Send up to DRAIN_BATCH stored readings as one message; drop them once published.
void bufDrainOnce() {
  if (!bufReady || hdr.count == 0) return;
  File f = LittleFS.open(BUF_PATH, "r+");
  if (!f) return;
  uint32_t n = hdr.count < (uint32_t)DRAIN_BATCH ? hdr.count : DRAIN_BATCH;
  String json = "{\"r\":[";
  uint32_t nowUp = millis() / 1000, sent = 0, lost = 0;
  time_t now = time(nullptr);
  for (uint32_t i = 0; i < n; i++) {
    Rec r;
    f.seek(sizeof(BufHdr) + ((hdr.head + i) % hdr.size) * sizeof(Rec), SeekSet);
    f.read((uint8_t *)&r, sizeof r);
    long t;
    if (r.epoch > VALID_EPOCH) t = r.epoch;                                         // real time
    else if (r.boot == bootId && timeValid()) t = (long)(now - (nowUp - r.upS));    // dated now
    else if (r.boot == bootId) t = -(long)(nowUp - r.upS);                          // "N s ago"
    else { lost++; continue; }                                                      // undatable
    char item[48];
    if (r.h100 == NO_HUM)
      snprintf(item, sizeof item, "%s[%ld,%.2f]", sent ? "," : "", t, r.c100 / 100.0);
    else
      snprintf(item, sizeof item, "%s[%ld,%.2f,%.2f]", sent ? "," : "", t, r.c100 / 100.0, r.h100 / 100.0);
    json += item;
    sent++;
  }
  json += "]}";
  bool ok = sent == 0 || mqtt.publish(topic("backlog").c_str(), json.c_str());
  if (ok) {
    hdr.head = (hdr.head + n) % hdr.size;
    hdr.count -= n;
    hdr.dropped += lost;
    bufSaveHdr(f);
    if (hdr.count == 0) logMsg("stored readings all delivered");
  }
  f.close();
}

// =====================================================================
// LED (single colour, PWM)
// =====================================================================
static float phase(uint32_t period) { return (float)(millis() % period) / period; }
static float breathe(uint32_t period, float lo) {
  float s = 0.5f - 0.5f * cosf(2.0f * PI * phase(period));
  return lo + (1.0f - lo) * s;
}
static float bump(float t, float c, float w) {
  float d = (t - c) / w;
  return d > -1 && d < 1 ? 0.5f + 0.5f * cosf(PI * d) : 0.0f;
}
static float blinks(uint32_t period, int count) {   // `count` short pulses, then a pause
  float t = phase(period), v = 0;
  for (int i = 0; i < count; i++) v += bump(t, 0.08f + i * 0.16f, 0.06f);
  return v > 1 ? 1 : v;
}

static void ledLevel(float level, float scale) {
  float lv = powf(level < 0 ? 0 : level > 1 ? 1 : level, 2.2f) * scale;   // gamma 2.2
  uint32_t since = millis() - pingAt;   // short blink when a reading is sent
  if (pingAt && since < 120) lv = scale > 60 ? scale : 60;
  int pwm = (int)(lv > 255 ? 255 : lv);
  if (pwm == lastPwm) return;
  lastPwm = pwm;
  analogWrite(LED_PIN, LED_ACTIVE_LOW ? 255 - pwm : pwm);
}

void updateLed() {
  if (millis() - lastLedFrame < 15) return;
  lastLedFrame = millis();
  float scale = brightness;
  if (otaInProgress) { ledLevel(1, scale); return; }
  if (millis() < identifyUntil) { ledLevel((millis() / 80) % 2, 255); return; }   // "find node"
  if (WiFi.status() != WL_CONNECTED) ledLevel(breathe(1400, 0), scale);            // looking for Wi-Fi
  else if (!mqtt.connected())        ledLevel(blinks(2400, 2), scale);             // hub unreachable
  else if (!sensorOk)                ledLevel(blinks(2000, 3), scale);             // sensor not reading
  else if (hdr.count > 0)            ledLevel(breathe(400, 0.1f), scale);          // sending stored readings
  else                               ledLevel(breathe(4500, 0.05f), scale);        // all good
}

void publishLedState() {
  char buf[48];
  snprintf(buf, sizeof buf, "brightness=%u mode=status", brightness);
  mqtt.publish(topic("led/state").c_str(), buf, true);
}

// =====================================================================
// Sensor (DHT11)
// =====================================================================
struct Recent { uint32_t epoch; uint32_t upS; int16_t c100, h100; };
static const int RECENT_N = 40;   // ~6.5 min at the default 10 s interval
Recent recentBuf[RECENT_N];
int recentHead = 0, recentCount = 0;

void recentPush(float c, float h) {
  Recent &r = recentBuf[recentHead];
  r.epoch = timeValid() ? (uint32_t)time(nullptr) : 0;
  r.upS = millis() / 1000;
  r.c100 = (int16_t)lroundf(c * 100);
  r.h100 = isnan(h) ? NO_HUM : (int16_t)lroundf(h * 100);
  recentHead = (recentHead + 1) % RECENT_N;
  if (recentCount < RECENT_N) recentCount++;
}

void resendRecent() {
  if (!recentCount) return;
  uint32_t nowUp = millis() / 1000;
  time_t now = time(nullptr);
  int first = (recentHead - recentCount + RECENT_N) % RECENT_N;
  for (int i = 0; i < recentCount; i += DRAIN_BATCH) {
    String json = "{\"r\":[";
    int last = i + DRAIN_BATCH < recentCount ? i + DRAIN_BATCH : recentCount;
    for (int j = i; j < last; j++) {
      const Recent &r = recentBuf[(first + j) % RECENT_N];
      long t = r.epoch > VALID_EPOCH ? (long)r.epoch
             : timeValid() ? (long)(now - (nowUp - r.upS)) : -(long)(nowUp - r.upS);
      char item[48];
      if (r.h100 == NO_HUM) snprintf(item, sizeof item, "%s[%ld,%.2f]", j > i ? "," : "", t, r.c100 / 100.0);
      else snprintf(item, sizeof item, "%s[%ld,%.2f,%.2f]", j > i ? "," : "", t, r.c100 / 100.0, r.h100 / 100.0);
      json += item;
    }
    json += "]}";
    mqtt.publish(topic("backlog").c_str(), json.c_str());
    mqtt.loop();
  }
  recentCount = 0;
}

void handleReading(float c, float h) {
  lastTemp = c;
  lastHum = h;
  bool sent = false;
  if (mqtt.connected()) {
    char b[16];
    snprintf(b, sizeof b, "%.2f", c);
    sent = mqtt.publish(topic("temp").c_str(), b);
    if (sent && !isnan(h)) {
      snprintf(b, sizeof b, "%.2f", h);
      mqtt.publish(topic("hum").c_str(), b);
    }
  }
  if (sent) { pingAt = millis(); recentPush(c, h); }
  else bufPush(c, h);
}

void sensorBegin() {
  dht.setType(11);
  dht.setDisableIRQ(true);   // the DHT bit timing must not be interrupted by Wi-Fi
  sensorOk = false;
  Serial.printf("DHT11 on GPIO %d\n", SENSOR_PIN);
}

void sensorLoop() {
  uint32_t every = intervalMs < 2500 ? 2500 : intervalMs;   // DHT11: at most one read per ~2 s
  if (millis() - lastSample < every) return;
  lastSample = millis();
  int rc = dht.read();
  float c = dht.getTemperature(), h = dht.getHumidity();
  // DHT11 range: 0..50 C, 20..90 %RH (allow a little outside for cheap clones)
  if (rc != DHTLIB_OK || isnan(c) || c < -10 || c > 60 || h < 0 || h > 100) {
    if (++dhtFails == 3) logMsg("DHT11 not responding (code " + String(rc) + ") - check wiring / 10k pull-up");
    if (dhtFails >= 3) sensorOk = false;
    return;
  }
  if (!sensorOk && dhtFails >= 3) logMsg("DHT11 OK again");
  dhtFails = 0;
  sensorOk = true;
  handleReading(c, h);
}

// =====================================================================
// Info + commands
// =====================================================================
static const char *resetReason() {
  switch (ESP.getResetInfoPtr()->reason) {
    case REASON_DEFAULT_RST: return "power_on";
    case REASON_EXT_SYS_RST: return "ext";
    case REASON_SOFT_RESTART: return "software";
    case REASON_EXCEPTION_RST: return "panic";
    case REASON_WDT_RST: case REASON_SOFT_WDT_RST: return "watchdog";
    case REASON_DEEP_SLEEP_AWAKE: return "deepsleep";
    default: return "other";
  }
}

void publishInfo() {
  char buf[560];
  snprintf(buf, sizeof buf,
           "{\"id\":\"%s\",\"fw\":\"%s\",\"built\":\"%s %s\",\"ip\":\"%s\",\"wifi\":\"%s\",\"rssi\":%d,"
           "\"hub\":\"%s\",\"uptime_s\":%lu,\"heap\":%u,\"interval_s\":%lu,\"sensor\":\"%s\",\"chip\":\"esp8266\","
           "\"hum\":%s,\"buffered\":%lu,\"dropped\":%lu,\"time_ok\":%s,"
           "\"boot\":%u,\"reset\":\"%s\"}",
           nodeId.c_str(), FW_VERSION, __DATE__, __TIME__, WiFi.localIP().toString().c_str(),
           WiFi.SSID().c_str(), (int)WiFi.RSSI(), brokerIP.toString().c_str(),
           (unsigned long)(millis() / 1000), (unsigned)ESP.getFreeHeap(),
           (unsigned long)(intervalMs / 1000), sensorOk ? SENSOR_NAME : "missing",
           isnan(lastHum) ? "null" : String(lastHum, 1).c_str(), (unsigned long)hdr.count,
           (unsigned long)hdr.dropped, timeValid() ? "true" : "false", (unsigned)bootId, resetReason());
  mqtt.publish(topic("info").c_str(), buf, true);
}

void handleCommand(String msg, bool broadcast) {
  msg.trim();
  if (msg.isEmpty()) return;
  String cmd = msg, arg;
  int sp = msg.indexOf(' ');
  if (sp > 0) { cmd = msg.substring(0, sp); arg = msg.substring(sp + 1); arg.trim(); }
  cmd.toLowerCase();

  if (cmd == "reboot") {
    rebootRequested = true;
  } else if (cmd == "info") {
    publishInfo();
  } else if (cmd == "identify") {
    identifyUntil = millis() + 10000;
    logMsg("LED strobe for 10 s (find node)");
  } else if (cmd == "ota") {
    String allowed = "http://" + brokerIP.toString() + ":";
    if (!arg.startsWith(allowed)) { logMsg("ota refused: firmware must come from the hub (" + allowed + ")"); return; }
    pendingOtaUrl = arg;
  } else if (cmd == "interval") {
    long s = arg.toInt();
    if (s < 2 || s > 3600) { logMsg("interval must be 2..3600 seconds"); return; }
    intervalMs = s * 1000;
    prefPut("interval", String(intervalMs));
    publishInfo();
  } else if (cmd == "brightness") {
    long v = arg.toInt();
    if (v < 0 || v > 255) { logMsg("brightness must be 0..255"); return; }
    brightness = v;
    prefPut("bright", String(brightness));
    lastPwm = -1;
    publishLedState();
  } else if (cmd == "clearbuffer") {
    hdr.head = hdr.count = 0;
    File f = LittleFS.open(BUF_PATH, "r+");
    if (f) { bufSaveHdr(f); f.close(); }
    logMsg("offline buffer cleared");
  } else if (cmd == "name") {
    if (broadcast) { logMsg("refusing to rename every node at once"); return; }
    arg.toLowerCase();
    bool ok = arg.length() > 0 && arg.length() <= 24;
    for (unsigned i = 0; i < arg.length(); i++) {
      char c = arg[i];
      ok = ok && (isalnum((unsigned char)c) || c == '-' || c == '_');
    }
    if (!ok) { logMsg("name: 1-24 chars, a-z 0-9 - _"); return; }
    prefPut("id", arg);
    logMsg("renamed to " + arg + ", rebooting");
    mqtt.publish(topic("status").c_str(), "", true);
    mqtt.publish(topic("info").c_str(), "", true);
    mqtt.publish(topic("led/state").c_str(), "", true);
    renamed = true;
    rebootRequested = true;
  } else {
    logMsg("unknown command '" + msg + "' (reboot, info, identify, ota <url>, interval <s>, "
           "brightness <0-255>, clearbuffer, name <id>)");
  }
}

void onMessage(char *t, byte *payload, unsigned int len) {
  String tp(t), msg;
  msg.reserve(len);
  for (unsigned int i = 0; i < len; i++) msg += (char)payload[i];
  if (tp == "home/hub/time") {   // hub's clock, used when NTP is not reachable
    long e = msg.toInt();
    if (e > VALID_EPOCH && (!timeValid() || labs((long)time(nullptr) - e) > 120)) {
      struct timeval tv = {e, 0};
      settimeofday(&tv, nullptr);
      Serial.println("Clock set from hub");
    }
    return;
  }
  Serial.printf("<- %s: %s\n", t, msg.c_str());
  bool broadcast = tp.startsWith("home/all/");
  if (tp.endsWith("/cmd")) handleCommand(msg, broadcast);
}

// =====================================================================
// OTA (pull from hub only). The ESP8266 has no automatic rollback: an image
// that fails to boot needs a USB re-flash, so keep the USB build handy.
// =====================================================================
// An ESP32 image would brick this board until a USB re-flash: look at its first bytes first.
// ESP32 app images carry their app description (magic 0xABCD5432) at byte 32.
static bool imageIsForEsp8266(const String &url, String &why) {
  WiFiClient c;
  HTTPClient http;
  if (!http.begin(c, url)) { why = "can't open " + url; return false; }
  http.addHeader("Range", "bytes=0-63");
  int code = http.GET();
  if (code != 200 && code != 206) { why = "download failed (" + String(code) + ")"; http.end(); return false; }
  uint8_t b[40] = {0};
  WiFiClient *st = http.getStreamPtr();
  size_t got = 0;
  uint32_t t0 = millis();
  while (got < sizeof b && millis() - t0 < 3000) { if (st->available()) got += st->read(b + got, sizeof b - got); else delay(5); }
  http.end();
  if (got < sizeof b || b[0] != 0xE9) { why = "not a firmware image"; return false; }
  if (b[32] == 0x32 && b[33] == 0x54 && b[34] == 0xCD && b[35] == 0xAB) { why = "that is ESP32 firmware, this node is an ESP8266"; return false; }
  return true;
}

void performHttpOta(const String &url) {
  String why;
  if (!imageIsForEsp8266(url, why)) {
    String msg = "failed: refused - " + why;
    mqtt.publish(topic("ota/status").c_str(), msg.c_str());
    logMsg(msg);
    return;
  }
  otaInProgress = true;
  updateLed();
  String st = topic("ota/status");
  mqtt.publish(st.c_str(), ("downloading " + url).c_str());
  mqtt.loop();

  WiFiClient client;
  ESPhttpUpdate.rebootOnUpdate(false);
  ESPhttpUpdate.setLedPin(-1);
  t_httpUpdate_return r = ESPhttpUpdate.update(client, url);
  if (r == HTTP_UPDATE_OK) {
    mqtt.publish(st.c_str(), "written, rebooting");
    mqtt.publish(topic("status").c_str(), "offline", true);
    mqtt.loop();
    delay(300);
    ESP.restart();
  }
  String err = "failed: " + ESPhttpUpdate.getLastErrorString();
  mqtt.publish(st.c_str(), err.c_str());
  Serial.println(err);
  otaInProgress = false;
}

// =====================================================================
// Hub discovery: minimal mDNS lookup of <HUB_HOSTNAME>.local
// (the ESP8266 core has no queryHost(); this sends one "legacy unicast"
//  question and reads the A record from the answer, which Avahi supports)
// =====================================================================
IPAddress mdnsLookup(const char *host, uint32_t timeoutMs) {
  WiFiUDP udp;
  IPAddress none(0, 0, 0, 0);
  if (!udp.begin(40000 + (ESP.random() % 20000))) return none;
  uint8_t q[64];
  size_t n = 0;
  const uint8_t head[12] = {0x12, 0x34, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};   // id, flags, 1 question
  memcpy(q, head, 12); n = 12;
  size_t hl = strlen(host);
  if (hl > 40) return none;
  q[n++] = hl; memcpy(q + n, host, hl); n += hl;
  q[n++] = 5; memcpy(q + n, "local", 5); n += 5;
  q[n++] = 0;
  q[n++] = 0; q[n++] = 1;      // type A
  q[n++] = 0; q[n++] = 1;      // class IN
  udp.beginPacketMulticast(IPAddress(224, 0, 0, 251), 5353, WiFi.localIP());
  udp.write(q, n);
  udp.endPacket();

  uint32_t t0 = millis();
  uint8_t r[512];
  while (millis() - t0 < timeoutMs) {
    int len = udp.parsePacket();
    if (len <= 0) { delay(10); continue; }
    len = udp.read(r, sizeof r);
    if (len < 12) continue;
    int qd = (r[4] << 8) | r[5], an = (r[6] << 8) | r[7];
    int p = 12;
    auto skipName = [&](int &pos) {
      while (pos < len) {
        uint8_t l = r[pos];
        if (l == 0) { pos++; return; }
        if ((l & 0xC0) == 0xC0) { pos += 2; return; }
        pos += l + 1;
      }
    };
    for (int i = 0; i < qd && p < len; i++) { skipName(p); p += 4; }
    for (int i = 0; i < an && p + 10 <= len; i++) {
      skipName(p);
      if (p + 10 > len) break;
      int type = (r[p] << 8) | r[p + 1];
      int rdlen = (r[p + 8] << 8) | r[p + 9];
      p += 10;
      if (type == 1 && rdlen == 4 && p + 4 <= len) {
        IPAddress ip(r[p], r[p + 1], r[p + 2], r[p + 3]);
        udp.stop();
        return ip;
      }
      p += rdlen;
    }
  }
  udp.stop();
  return none;
}

// =====================================================================
// Wi-Fi + MQTT
// =====================================================================
void resolveBroker() {
  IPAddress ip;
  if (WiFi.SSID() == AP_SSID) {
    ip = WiFi.gatewayIP();   // on the Pi's own network the Pi is the gateway
  } else {
    ip = mdnsLookup(HUB_HOSTNAME, 2000);
    if (ip[0] == 0) {   // mDNS failed: last address that worked on this network, then secrets
      if (prefGet("bkSsid", "") == WiFi.SSID()) ip.fromString(prefGet("bkIp", ""));
      if (ip[0] == 0 && strlen(MQTT_HOST)) ip.fromString(MQTT_HOST);
    }
  }
  brokerIP = ip;
  Serial.printf("Hub address: %s\n", ip[0] ? ip.toString().c_str() : "not found");
  if (ip[0]) mqtt.setServer(brokerIP, MQTT_PORT);
}

void onWifiUp() {
  wifiWasUp = true;
  Serial.printf("WiFi: %s, IP %s, %d dBm\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
                (int)WiFi.RSSI());
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  MDNS.end();
  MDNS.begin(nodeId.c_str());
  mqttFails = 0;
  lastMqttTry = 0;
  resolveBroker();
}

void ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiWasUp) onWifiUp();
    return;
  }
  if (wifiWasUp) {
    wifiWasUp = false;
    lastWifiAttempt = 0;
    Serial.println("WiFi lost");
  }
  if (lastWifiAttempt && millis() - lastWifiAttempt < 15000) return;   // give the last attempt time
  lastWifiAttempt = millis();

  // Scan and join the highest-priority known network that is in range.
  WiFi.disconnect(false);
  int n = WiFi.scanNetworks();
  for (const auto &net : NETS) {
    if (!strlen(net.ssid)) continue;
    for (int i = 0; i < n; i++) {
      if (WiFi.SSID(i) == net.ssid) {
        Serial.printf("WiFi: joining %s\n", net.ssid);
        WiFi.scanDelete();
        WiFi.begin(net.ssid, net.pass);
        return;
      }
    }
  }
  WiFi.scanDelete();
  Serial.println("WiFi: no known network in range");
}

void ensureMqtt() {
  if (mqtt.connected() || WiFi.status() != WL_CONNECTED) return;
  if (lastMqttTry && millis() - lastMqttTry < 5000) return;
  lastMqttTry = millis();
  if (brokerIP[0] == 0 || mqttFails >= 3) {   // re-discover the hub
    resolveBroker();
    mqttFails = 0;
    if (brokerIP[0] == 0) return;
  }

  String st = topic("status");
  if (!mqtt.connect(nodeId.c_str(), MQTT_USER, MQTT_PASS, st.c_str(), 1, true, "offline")) {
    mqttFails++;
    Serial.printf("MQTT connect to %s failed, rc=%d\n", brokerIP.toString().c_str(), mqtt.state());
    return;
  }
  mqttFails = 0;
  Serial.printf("MQTT connected to hub %s as %s\n", brokerIP.toString().c_str(), nodeId.c_str());
  if (WiFi.SSID() != AP_SSID) {   // remember the hub's address on this network
    prefPut("bkSsid", WiFi.SSID());
    prefPut("bkIp", brokerIP.toString());
  }
  mqtt.publish(st.c_str(), "online", true);
  mqtt.publish(topic("cmd").c_str(), "", true);   // drop any retained command
  mqtt.subscribe(topic("cmd").c_str());
  mqtt.subscribe("home/all/cmd");
  mqtt.subscribe("home/hub/time");

  String booted = String("booted fw=") + FW_VERSION + " built=" + __DATE__ + " " + __TIME__;
  mqtt.publish(topic("ota/status").c_str(), booted.c_str());
  resendRecent();   // in case the hub lost the last few minutes (power cut)
  if (hdr.count) logMsg("hub back - sending " + String(hdr.count) + " stored readings");
  publishInfo();
  publishLedState();
  lastInfo = millis();
}

// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(200);
  pinMode(LED_PIN, OUTPUT);
  analogWriteRange(255);
  analogWrite(LED_PIN, LED_ACTIVE_LOW ? 245 : 10);   // dim = booting

  fsReady = LittleFS.begin();
  if (!fsReady) { Serial.println("Formatting file system..."); LittleFS.format(); fsReady = LittleFS.begin(); }

  nodeId = prefGet("id", NODE_ID);
  if (nodeId.isEmpty()) {
    char b[16];
    snprintf(b, sizeof b, "esp-%06x", (unsigned)ESP.getChipId());
    nodeId = b;
  }
  base = "home/" + nodeId + "/";
  bootId = (uint16_t)(prefGetInt("boot", 0) + 1);
  prefPut("boot", String(bootId));
  brightness = (uint8_t)prefGetInt("bright", 40);
  intervalMs = (uint32_t)prefGetInt("interval", 10000);
  Serial.printf("\nNode %s, fw %s, boot #%u, reset: %s\n", nodeId.c_str(), FW_VERSION, bootId, resetReason());

  bufInit();
  sensorBegin();

  WiFi.persistent(false);   // don't rewrite Wi-Fi settings to flash on every join
  WiFi.mode(WIFI_STA);
  WiFi.hostname(nodeId);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.setAutoReconnect(false);   // ensureWifi() picks the network

  mqtt.setCallback(onMessage);
  mqtt.setBufferSize(1024);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(5);
  lastSample = millis() - intervalMs;   // first reading right away
}

void loop() {
  ensureWifi();
  if (WiFi.status() == WL_CONNECTED) { ensureMqtt(); MDNS.update(); }
  mqtt.loop();
  sensorLoop();

  if (mqtt.connected()) {
    if (hdr.count && millis() - lastDrain >= 150) { lastDrain = millis(); bufDrainOnce(); }
    if (millis() - lastInfo >= INFO_EVERY_MS) { lastInfo = millis(); publishInfo(); }
  }

  if (pendingOtaUrl.length()) {
    String url = pendingOtaUrl;
    pendingOtaUrl = "";
    performHttpOta(url);
  }
  if (rebootRequested) {
    if (!renamed) mqtt.publish(topic("status").c_str(), "offline", true);
    mqtt.disconnect();
    delay(200);
    ESP.restart();
  }
  updateLed();
  delay(2);
}
