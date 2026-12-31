// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 watiexx
//
// Hardware:    ESP32-C3 + LIS2DW12 (I2C); Arduino Nano drives the siren over UART
// Sensor mode: 14-bit High-Performance, Low-Noise, +-2 g, 100 Hz ODR, FIFO
// Processing:  0.8-12 Hz band-pass + STA/LTA
// Noise floor: ~0.45 mg RMS (vector, band-passed; verify with GET /api/diagnostics)
//
// Wiring: LIS2DW12 VCC 3V3, GND, SDA GPIO4, SCL GPIO3, CS to VCC
//         GPIO5 (TX) -> Nano D8; GPIO6 -> Nano D4 (mute, 10 k pull-down); common GND
//         On-board LED GPIO8, active low

#include <WiFi.h>
#include <Wire.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <sys/time.h>

// Declared here so the Arduino-generated prototypes can see it
struct Snapshot { time_t end; time_t base; int start; int noiseFloor; };

// Put real credentials in an untracked secrets.h defining the same three symbols
#if __has_include("secrets.h")
#include "secrets.h"
#else
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
const char* NTFY_TOPIC = "YOUR_NTFY_TOPIC";
#endif

// Optional; nothing is sent while either one is empty
const char* TELEGRAM_TOKEN = "";
const char* TELEGRAM_CHAT_ID = "";

#define PIN_SDA 4
#define PIN_SCL 3
#define PIN_TX_NANO 5
#define PIN_RX_NANO 7        // not wired
#define PIN_MUTE 6
#define PIN_LED 8

const float FS_HZ = 100.0f;
const float HIGH_PASS_HZ = 0.8f;
const float LOW_PASS_HZ = 12.0f;
const float STA_WINDOW_S = 0.4f;
const float LTA_WINDOW_S = 12.0f;
const float STA_LTA_RATIO = 3.5f;
const float STA_MIN_MG = 2.4f;
const float STA_END_MG = 2.0f;
const unsigned long EVENT_END_MS = 3000UL;
const unsigned long MAX_EVENT_MS = 120000UL;
const float LTA_FLOOR_MG = 0.2f;
const unsigned long ALERT_HOLDOFF_MS = 30000UL;   // same level is not repeated within this window
const unsigned long CALIBRATION_MS = 14000UL;
const float RMS_WINDOW_S = 60.0f;

// Instantaneous peak thresholds for the upper alert levels (mg)
const float PEAK_MODERATE_MG = 32.0f;
const float PEAK_STRONG_MG = 95.0f;
const float PEAK_VERY_STRONG_MG = 210.0f;

const float STRONG_THRESHOLD_MG = PEAK_STRONG_MG;
const unsigned long SIREN_DURATION_MS = 6000UL;

// BMP rendering only. Stored data, detector and exports are never gated
const int FLOOR_PERCENTILE = 50;
const float FLOOR_FACTOR = 1.5f;
const float CLEANUP_FLOOR_MAX_MG = 5.0f;

// Raw 3-axis ring (0.1 mg units, gravity included), served by /api/raw
const uint32_t RAW_N = 2000;
int16_t rawRing[RAW_N][3];
volatile uint32_t rawTotal = 0;
volatile int64_t rawLastUs = 0;

WiFiClientSecure ntfyClient;
WebServer server(80);

const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = -7 * 3600;   // UTC-7, no DST; set your own offset
const int   daylightOffset_sec = 0;

// Event waveform: 6 s at 50 Hz (max of each sample pair)
const int MAX_SAMPLES = 300;
float waveBuffer[MAX_SAMPLES];
int bufIndex = 0;

bool recordingEvent = false;
int postSamplesRemaining = 0;
float currentPeakMg = 0.0f;
char eventStartTime[32] = "";

struct NtfyMessage {
  char title[64];
  char body[320];
  char priority[8];
  char tags[48];
};
const int NTFY_QUEUE_SIZE = 4;
NtfyMessage msgQueue[NTFY_QUEUE_SIZE];
int queueHead = 0;
int queueTail = 0;

unsigned long lastNtfyPing = 0;
bool ntfyTunnelActive = false;
int consecutivePingFails = 0;
unsigned long lastNtfyAttemptMs = 0;

volatile bool muteActive = false;
unsigned long muteUntilMs = 0;

void storeRawSample(const float* mg) {
  uint32_t i = rawTotal % RAW_N;
  for (int e = 0; e < 3; e++) rawRing[i][e] = (int16_t)(mg[e] * 10.0f);
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  rawLastUs = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
  rawTotal++;
}

void connectNtfyTLS() {
  Serial.println("Opening persistent TLS connection to ntfy.sh:443...");
  ntfyClient.stop();
  ntfyClient.setInsecure();   // certificate is not validated
  ntfyClient.setNoDelay(true);
  ntfyClient.setHandshakeTimeout(4);
  lastNtfyAttemptMs = millis();
  esp_task_wdt_reset();

  if (ntfyClient.connect("ntfy.sh", 443, 3000)) {
    ntfyTunnelActive = true;
    lastNtfyPing = millis();
    consecutivePingFails = 0;
    Serial.println("ntfy.sh TLS connection established");
  } else {
    ntfyTunnelActive = false;
    Serial.println("ntfy.sh TLS connection failed, will retry");
  }
}

void maintainNtfyConnection() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (!ntfyClient.connected() || !ntfyTunnelActive) {
    if (millis() - lastNtfyAttemptMs >= 10000UL) connectNtfyTLS();
    return;
  }

  if (millis() - lastNtfyPing <= 25000) return;
  lastNtfyPing = millis();

  char request[160];
  int length = snprintf(request, sizeof(request), "HEAD /%s HTTP/1.1\r\nHost: ntfy.sh\r\nConnection: keep-alive\r\n\r\n", NTFY_TOPIC);
  ntfyClient.write((const uint8_t*)request, length);

  unsigned long t0 = millis();
  bool gotResponse = false;
  while (ntfyClient.connected() && millis() - t0 < 1200) {
    if (ntfyClient.available()) {
      gotResponse = true;
      while (ntfyClient.available()) ntfyClient.read();
      break;
    }
    delay(10);
  }

  if (gotResponse) {
    consecutivePingFails = 0;
  } else if (++consecutivePingFails >= 2) {
    connectNtfyTLS();
  }
}

// Fixed-size queue; the oldest entry is dropped when full
void pushNtfyMessage(const char* title, const char* body, const char* priority, const char* tags) {
  NtfyMessage& msg = msgQueue[queueTail];
  snprintf(msg.title, sizeof(msg.title), "%s", title);
  snprintf(msg.body, sizeof(msg.body), "%s", body);
  snprintf(msg.priority, sizeof(msg.priority), "%s", priority);
  snprintf(msg.tags, sizeof(msg.tags), "%s", tags);
  queueTail = (queueTail + 1) % NTFY_QUEUE_SIZE;
  if (queueTail == queueHead) queueHead = (queueHead + 1) % NTFY_QUEUE_SIZE;
}

void processNtfyQueue() {
  if (queueHead == queueTail) return;
  static NtfyMessage msg;
  msg = msgQueue[queueHead];
  queueHead = (queueHead + 1) % NTFY_QUEUE_SIZE;

  if (!ntfyClient.connected()) {
    connectNtfyTLS();
    esp_task_wdt_reset();
  }
  if (!ntfyClient.connected()) return;

  static char request[768];
  int length = snprintf(request, sizeof(request),
                       "POST /%s HTTP/1.1\r\nHost: ntfy.sh\r\nConnection: keep-alive\r\n"
                       "Title: %s\r\nPriority: %s\r\nTags: %s\r\nContent-Length: %u\r\n\r\n%s",
                       NTFY_TOPIC, msg.title, msg.priority, msg.tags, (unsigned)strlen(msg.body), msg.body);
  ntfyClient.write((const uint8_t*)request, min(length, (int)sizeof(request) - 1));
  lastNtfyPing = millis();

  unsigned long t0 = millis();
  while (millis() - t0 < 1500) {
    if (ntfyClient.available()) {
      while (ntfyClient.available()) ntfyClient.read();
      break;
    }
    delay(5);
  }
}

void sendTelegram(const char* title, const char* body) {
  if (strlen(TELEGRAM_TOKEN) == 0 || strlen(TELEGRAM_CHAT_ID) == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;

  esp_task_wdt_reset();
  WiFiClientSecure telegramClient;
  telegramClient.setInsecure();
  telegramClient.setHandshakeTimeout(3);
  if (!telegramClient.connect("api.telegram.org", 443, 2500)) return;
  esp_task_wdt_reset();

  static char request[1400];
  size_t n = snprintf(request, sizeof(request), "GET /bot%s/sendMessage?chat_id=%s&text=", TELEGRAM_TOKEN, TELEGRAM_CHAT_ID);
  const char* parts[3] = {title, "\n", body};
  for (int p = 0; p < 3; p++) {
    for (const char* s = parts[p]; *s && n < sizeof(request) - 80; s++) {
      unsigned char c = *s;
      if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') request[n++] = c;
      else n += snprintf(request + n, 4, "%%%02X", c);
    }
  }
  n += snprintf(request + n, sizeof(request) - n, " HTTP/1.1\r\nHost: api.telegram.org\r\nConnection: close\r\n\r\n");
  telegramClient.write((const uint8_t*)request, min(n, sizeof(request) - 1));

  unsigned long t0 = millis();
  while (telegramClient.connected() && millis() - t0 < 1500) {
    if (telegramClient.available()) break;
    delay(5);
  }
  telegramClient.stop();
}

// Drill from the web panel: notifications and live view only, never the detector or stored history
bool simulating = false;
float simPeakTarget = 0.0f;
int simStep = 0;
unsigned long lastSimMillis = 0;
float simLiveMg = -1.0f;       // pending live-view sample, -1 = none
bool simLiveAlert = false;
char simTime[32] = "";

void startRealtimeSimulation(float targetPeak) {
  simulating = true;
  simPeakTarget = targetPeak;
  simStep = 0;
  lastSimMillis = millis();
}

void updateSimulation() {
  if (!simulating || millis() - lastSimMillis < 20) return;
  lastSimMillis = millis();
  int i = simStep;
  float val = random(-15, 15) / 10.0f;
  if (i == 15) {
    val = simPeakTarget * 0.35f;
    simLiveAlert = true;
    formatTime(simTime, sizeof(simTime));
    notifyQuake(val, simTime, "DRILL - ");
  } else if (i > 15 && i < 45) {
    val = (simPeakTarget * 0.35f) * sinf((i - 15) * 0.8f) * expf(-(i - 15) * 0.08f);
  } else if (i >= 90 && i < 200) {
    val = simPeakTarget * sinf((i - 90) * 0.5f) * expf(-(i - 90) * 0.03f);
  }
  simLiveMg = fabsf(val);

  if (++simStep >= MAX_SAMPLES) {
    simulating = false;
    notifyFinalReport(simPeakTarget, simTime, "DRILL - ");
  }
}

int levelOf(float mg) {
  if (mg < PEAK_MODERATE_MG) return 1;
  if (mg < PEAK_STRONG_MG) return 2;
  if (mg < PEAK_VERY_STRONG_MG) return 3;
  return 4;
}

// Level names are also used as CSS classes by the web panel
const char* classifyIntensity(float mg) {
  static const char* const names[] = {"Light", "Moderate", "Strong", "Very strong"};
  return names[levelOf(mg) - 1];
}

void formatTime(char* dest, size_t length) {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 50)) {
    snprintf(dest, length, "No NTP time (%lus)", millis() / 1000);
    return;
  }
  strftime(dest, length, "%Y-%m-%d %H:%M:%S", &timeinfo);
}

// Written by hand to avoid a large heap document per event
void saveEventToFlash(const char* level, float peakMg, const char* date) {
  char src[20], dest[20];
  LittleFS.remove("/event_9.json");
  for (int i = 8; i >= 0; i--) {
    snprintf(src, sizeof(src), "/event_%d.json", i);
    snprintf(dest, sizeof(dest), "/event_%d.json", i + 1);
    if (LittleFS.exists(src)) LittleFS.rename(src, dest);
  }

  File file = LittleFS.open("/event_0.json", "w");
  if (!file) return;
  file.printf("{\"level\":\"%s\",\"peak\":%.1f,\"date\":\"%s\",\"waveform\":[", level, peakMg, date);
  for (int i = 0; i < MAX_SAMPLES; i++) {
    file.printf(i ? ",%.1f" : "%.1f", waveBuffer[(bufIndex + i) % MAX_SAMPLES]);
    if (i % 50 == 0) esp_task_wdt_reset();
  }
  file.print("]}");
  file.close();
}

void notifyQuake(float initialMg, const char* timestamp, const char* prefix) {
  const char* level = classifyIntensity(initialMg);
  const char* tags = "rotating_light,fire,warning,exclamation";
  if (initialMg < PEAK_MODERATE_MG) tags = "earthquake,seedling";
  else if (initialMg < PEAK_STRONG_MG) tags = "bell,warning";

  char title[64], body[192];
  snprintf(title, sizeof(title), "%sSEISMIC ALERT (%s)", prefix, level);
  snprintf(body, sizeof(body), "Shaking detected\nEstimated level: %s (measuring peak...)\nTime: %s", level, timestamp);

  pushNtfyMessage(title, body, "max", tags);
  processNtfyQueue();
  sendTelegram(title, body);
}

void notifyFinalReport(float peakMg, const char* timestamp, const char* prefix) {
  const char* level = classifyIntensity(peakMg);
  char title[64], body[256];
  snprintf(title, sizeof(title), "%sFINAL REPORT (%s)", prefix, level);
  IPAddress ip = WiFi.localIP();
  snprintf(body, sizeof(body), "Level: %s\nPeak: %.1f mg\nTime: %s\nWeb panel: http://%u.%u.%u.%u",
           level, peakMg, timestamp, ip[0], ip[1], ip[2], ip[3]);

  pushNtfyMessage(title, body, (peakMg >= PEAK_MODERATE_MG) ? "max" : "default", "chart_with_upwards_trend");
  sendTelegram(title, body);
}

// Helicorder history in RAM, lost on reboot.
// Each point: peak in 0.1 mg (bits 0-14), alert flag (bit 15), 0xFFFF = no data
const int SG_LIVE = 1000;     // 20 s at 50 Hz
const int SG_MEDIUM = 600;    // 10 min at 1 point/s
const int SG_LONG = 8640;     // 24 h at 1 point/10 s
uint16_t sgLive[SG_LIVE];
uint16_t sgMedium[SG_MEDIUM];
uint16_t sgLong[SG_LONG];
int sgLiveIdx = 0, sgMediumIdx = 0, sgLongIdx = 0;
uint16_t sgSecMax = 0;
bool sgSecAlert = false;
bool sgSecHasData = false;
uint16_t sgTenMax = 0;
bool sgTenAlert = false;
bool sgTenHasData = false;
int sgSeconds = 0;
unsigned long sgLastSecondMs = 0;
unsigned long sgLastSampleMs = 0;

void initSeismogram() {
  memset(sgLive, 0xFF, sizeof(sgLive));
  memset(sgMedium, 0xFF, sizeof(sgMedium));
  memset(sgLong, 0xFF, sizeof(sgLong));
}

// Capped at 32766 so that a flagged full-scale value never equals the 0xFFFF marker
uint16_t toTenths(float mg) {
  if (!(mg > 0.0f)) return 0;
  if (mg >= 3276.6f) return 32766;
  return (uint16_t)(mg * 10.0f);
}

// Closes every 1 s and 10 s bin that has elapsed; bins without samples stay empty
void advanceSeismogram(unsigned long now) {
  while ((long)(now - sgLastSecondMs) >= 1000L) {
    sgLastSecondMs += 1000UL;
    sgMedium[sgMediumIdx] = sgSecHasData ? (sgSecMax | (sgSecAlert ? 0x8000 : 0)) : 0xFFFF;
    sgMediumIdx = (sgMediumIdx + 1) % SG_MEDIUM;
    if (sgSecHasData) {
      if (sgSecMax > sgTenMax) sgTenMax = sgSecMax;
      if (sgSecAlert) sgTenAlert = true;
      sgTenHasData = true;
    }
    sgSecMax = 0;
    sgSecAlert = false;
    sgSecHasData = false;
    if (++sgSeconds >= 10) {
      sgSeconds = 0;
      sgLong[sgLongIdx] = sgTenHasData ? (sgTenMax | (sgTenAlert ? 0x8000 : 0)) : 0xFFFF;
      sgLongIdx = (sgLongIdx + 1) % SG_LONG;
      sgTenMax = 0;
      sgTenAlert = false;
      sgTenHasData = false;
    }
  }
}

void writeLive(uint16_t value, bool isAlert) {
  if (simLiveMg >= 0.0f) {
    value = max(value, toTenths(simLiveMg));
    isAlert = isAlert || simLiveAlert;
    simLiveMg = -1.0f;
    simLiveAlert = false;
  }
  sgLive[sgLiveIdx] = value | (isAlert ? 0x8000 : 0);
  sgLiveIdx = (sgLiveIdx + 1) % SG_LIVE;
}

void recordSeismogram(float mg, bool isAlert, unsigned long ms) {
  uint16_t value = toTenths(mg);
  if (sgLastSecondMs == 0) sgLastSecondMs = ms;
  advanceSeismogram(ms);
  sgLastSampleMs = millis();

  writeLive(value, isAlert);
  if (value > sgSecMax) sgSecMax = value;
  if (isAlert) sgSecAlert = true;
  sgSecHasData = true;
}

// Keeps the time axis moving if the sensor stops delivering samples
void watchSeismogram() {
  if (simLiveMg >= 0.0f && millis() - sgLastSampleMs > 200UL) writeLive(0, false);
  if (simulating || sgLastSecondMs == 0 || millis() - sgLastSampleMs < 15000UL) return;
  memset(sgLive, 0xFF, sizeof(sgLive));
  advanceSeismogram(millis());
}

void processSample(float mg, bool isAlert, unsigned long ms) {
  recordSeismogram(mg, isAlert, ms);
  waveBuffer[bufIndex] = mg;
  bufIndex = (bufIndex + 1) % MAX_SAMPLES;

  if (isAlert && !recordingEvent) {
    recordingEvent = true;
    postSamplesRemaining = 200;
    currentPeakMg = mg;
    formatTime(eventStartTime, sizeof(eventStartTime));
    notifyQuake(mg, eventStartTime, "");
  }

  if (!recordingEvent) return;

  if (isAlert && levelOf(mg) > levelOf(currentPeakMg)) {
    char title[64], body[96], timestamp[32];
    formatTime(timestamp, sizeof(timestamp));
    snprintf(title, sizeof(title), "SEISMIC ALERT UPGRADED (%s)", classifyIntensity(mg));
    snprintf(body, sizeof(body), "Peak: %.1f mg\nTime: %s", mg, timestamp);
    pushNtfyMessage(title, body, "max", "rotating_light,warning");
  }
  if (mg > currentPeakMg) currentPeakMg = mg;

  if (--postSamplesRemaining <= 0) {
    recordingEvent = false;
    saveEventToFlash(classifyIntensity(currentPeakMg), currentPeakMg, eventStartTime);
    notifyFinalReport(currentPeakMg, eventStartTime, "");
  }
}

void applyMute(bool active) {
  muteActive = active;
  digitalWrite(PIN_MUTE, active ? HIGH : LOW);
}

void handleMuteTimeout() {
  if (muteActive && (long)(millis() - muteUntilMs) >= 0) applyMute(false);
}

// Acquisition, detection and siren run in their own task, independent of Wi-Fi
enum SensorState { SENSOR_STARTING = 0, SENSOR_OK = 1, SENSOR_NOT_FOUND = 2, SENSOR_UNSUPPORTED = 3, SENSOR_NO_DATA = 4 };
volatile int sensorState = SENSOR_STARTING;
volatile uint8_t sensorId = 0;
volatile uint8_t sensorAddress = 0;
volatile float lastMotionMg = 0.0f;
volatile float lastStaMg = 0.0f;
volatile float lastLtaMg = 0.0f;
volatile float lastRatio = 0.0f;
volatile float noiseRmsMg = 0.0f;
volatile float measuredFsHz = 0.0f;
volatile unsigned long totalSamples = 0;
volatile unsigned long i2cErrors = 0;
volatile unsigned long fifoOverflows = 0;
volatile unsigned long alertCount = 0;
char i2cScan[64] = "";

struct SensorSample {
  float mg;
  unsigned long ms;
  bool alert;
};
QueueHandle_t sampleQueue;

bool sirenActive = false;
unsigned long sirenStartMs = 0;
float eventPeakMg = 0.0f;
bool strongSent = false;
unsigned long lastHeartbeatMs = 0;

// UART protocol to the Nano: H1/H0 heartbeat (sensor ok/fault), K sensor found,
// L calibration done, A alert, F strong shaking (continuous siren).
// Single write per line because both tasks call this.
void sendToNano(const char* message) {
  char line[8];
  int length = snprintf(line, sizeof(line), "%s\n", message);
  Serial1.write((const uint8_t*)line, length);
}

void nanoHeartbeat() {
  unsigned long now = millis();
  if (now - lastHeartbeatMs >= 1000UL) {
    lastHeartbeatMs = now;
    sendToNano(sensorState == SENSOR_OK ? "H1" : "H0");
  }
}

void setLed(bool on) {
  digitalWrite(PIN_LED, on ? LOW : HIGH);
}

void updateSiren() {
  if (sirenActive) {
    if (millis() - sirenStartMs >= SIREN_DURATION_MS) {
      sirenActive = false;
    } else if (!strongSent && eventPeakMg >= STRONG_THRESHOLD_MG) {
      strongSent = true;
      sendToNano("F");
    }
  }
  nanoHeartbeat();
}

bool i2cWriteReg(uint8_t address, uint8_t reg, uint8_t value) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool i2cReadRegs(uint8_t address, uint8_t reg, uint8_t* dest, uint8_t count) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint16_t)address, (size_t)count, true) != count) return false;
  for (uint8_t i = 0; i < count; i++) dest[i] = Wire.read();
  return true;
}

void resetI2cBus() {
  Wire.end();
  vTaskDelay(pdMS_TO_TICKS(50));
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(30);
}

// 2nd order Butterworth (bilinear transform, Q = 1/sqrt(2)), direct form II transposed
struct Biquad {
  float b0, b1, b2, a1, a2, z1, z2;
  void configure(float fc, float fs, bool isHighPass) {
    float w = 2.0f * PI * fc / fs;
    float c = cosf(w);
    float alpha = sinf(w) / (2.0f * 0.7071f);
    float a0 = 1.0f + alpha;
    if (isHighPass) {
      b0 = (1.0f + c) / 2.0f / a0;
      b1 = -(1.0f + c) / a0;
    } else {
      b0 = (1.0f - c) / 2.0f / a0;
      b1 = (1.0f - c) / a0;
    }
    b2 = b0;
    a1 = -2.0f * c / a0;
    a2 = (1.0f - alpha) / a0;
    z1 = 0.0f;
    z2 = 0.0f;
  }
  float process(float x) {
    float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

bool verifyReg(uint8_t address, uint8_t reg, uint8_t expected) {
  uint8_t readBack = 0;
  return i2cReadRegs(address, reg, &readBack, 1) && readBack == expected;
}

bool initSensor() {
  const uint8_t addresses[2] = {0x18, 0x19};
  bool anyResponse = false;
  for (int i = 0; i < 2; i++) {
    uint8_t addr = addresses[i];
    uint8_t id = 0;
    if (!i2cReadRegs(addr, 0x0F, &id, 1)) continue;      // WHO_AM_I
    anyResponse = true;
    sensorId = id;
    sensorAddress = addr;
    if (id != 0x44) continue;

    i2cWriteReg(addr, 0x21, 0x40);   // CTRL2: SOFT_RESET
    vTaskDelay(pdMS_TO_TICKS(10));
    i2cWriteReg(addr, 0x21, 0x0C);   // CTRL2: BDU | IF_ADD_INC
    i2cWriteReg(addr, 0x25, 0x44);   // CTRL6: BW_FILT=ODR/4 (25 Hz), FS=+-2g, low-pass path, LOW_NOISE
    i2cWriteReg(addr, 0x2E, 0x00);   // FIFO_CTRL: bypass, flushes the FIFO
    i2cWriteReg(addr, 0x20, 0x54);   // CTRL1: ODR=100 Hz, MODE=High-Performance (14-bit)
    i2cWriteReg(addr, 0x2E, 0xC0);   // FIFO_CTRL: FMode=110, continuous (32 samples)

    if (verifyReg(addr, 0x20, 0x54) && verifyReg(addr, 0x21, 0x0C) &&
        verifyReg(addr, 0x25, 0x44) && verifyReg(addr, 0x2E, 0xC0)) return true;
    sensorState = SENSOR_NO_DATA;
    return false;
  }
  sensorState = anyResponse ? SENSOR_UNSUPPORTED : SENSOR_NOT_FOUND;
  return false;
}

// Unread samples in the sensor FIFO, -1 on bus error
int fifoSampleCount() {
  uint8_t status = 0;
  if (!i2cReadRegs(sensorAddress, 0x2F, &status, 1)) return -1;   // FIFO_SAMPLES
  if (status & 0x40) fifoOverflows++;                               // FIFO_OVR
  return status & 0x3F;                                             // DIFF[5:0]
}

bool readAccelerationMg(float &ax, float &ay, float &az) {
  uint8_t d[6];
  if (!i2cReadRegs(sensorAddress, 0x28, d, 6)) return false;
  int16_t x = (int16_t)(((uint16_t)d[1] << 8) | d[0]);
  int16_t y = (int16_t)(((uint16_t)d[3] << 8) | d[2]);
  int16_t z = (int16_t)(((uint16_t)d[5] << 8) | d[4]);
  // 14-bit left-justified: 0.244 mg per 14-bit LSB = 0.061 mg per 16-bit count
  ax = x * 0.061f;
  ay = y * 0.061f;
  az = z * 0.061f;
  return true;
}

void queueSample(float mg, unsigned long ms, bool alert) {
  SensorSample m = {mg, ms, alert};
  if (xQueueSend(sampleQueue, &m, 0) != pdTRUE && alert) {
    SensorSample discarded;
    xQueueReceive(sampleQueue, &discarded, 0);   // an alert sample is never dropped
    xQueueSend(sampleQueue, &m, 0);
  }
}

void sensorTask(void* parameter) {
  const unsigned long PERIOD_MS = (unsigned long)(1000.0f / FS_HZ);
  esp_task_wdt_add(NULL);

  for (;;) {
    esp_task_wdt_reset();
    sensorState = SENSOR_STARTING;
    while (!initSensor()) {
      esp_task_wdt_reset();
      setLed(true);
      nanoHeartbeat();
      vTaskDelay(pdMS_TO_TICKS(250));
      setLed(false);
      nanoHeartbeat();
      resetI2cBus();
      vTaskDelay(pdMS_TO_TICKS(250));
    }
    sensorState = SENSOR_OK;
    sendToNano("K");
    vTaskDelay(pdMS_TO_TICKS(150));

    // Gravity baseline from about 1 s at rest; the first samples are discarded
    float sumX = 0.0f, sumY = 0.0f, sumZ = 0.0f;
    int discardCount = 20;
    int taken = 0;
    unsigned long baselineStartMs = millis();
    while (taken < 100 && millis() - baselineStartMs < 5000) {
      for (int n = fifoSampleCount(); n > 0; n--) {
        float ax, ay, az;
        if (!readAccelerationMg(ax, ay, az)) break;
        if (discardCount > 0) { discardCount--; continue; }
        sumX += ax;
        sumY += ay;
        sumZ += az;
        taken++;
      }
      updateSiren();
      esp_task_wdt_reset();
      vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (taken < 20) {
      sensorState = SENSOR_NO_DATA;
      resetI2cBus();
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    float baseX = sumX / taken;
    float baseY = sumY / taken;
    float baseZ = sumZ / taken;

    Biquad highPass[3], lowPass[3];
    for (int i = 0; i < 3; i++) {
      highPass[i].configure(HIGH_PASS_HZ, FS_HZ, true);
      lowPass[i].configure(LOW_PASS_HZ, FS_HZ, false);
    }

    // Recursive (exponential) averages of the band-passed vector magnitude
    const float ALPHA_STA = 1.0f / (STA_WINDOW_S * FS_HZ);
    const float ALPHA_LTA = 1.0f / (LTA_WINDOW_S * FS_HZ);
    const float ALPHA_RMS = 1.0f / (RMS_WINDOW_S * FS_HZ);

    float sta = 0.0f;
    float lta = 0.0f;
    float meanSquare = 0.0f;
    unsigned long ltaSamples = 0;
    bool inEvent = false;          // LTA is frozen while true
    int alertedLevel = 0;
    bool readySent = false;
    unsigned long lastAlertMs = 0;
    unsigned long eventStartMs = 0;
    unsigned long calmSinceMs = 0;
    unsigned long detectionStartMs = millis();
    unsigned long lastDataMs = millis();
    unsigned long sampleMs = millis();
    unsigned long fsStartMs = millis();
    unsigned long fsSamples = 0;
    float pairPeak = 0.0f;           // 50 Hz output: max of each sample pair
    bool pairAlert = false;
    int pairCount = 0;
    TickType_t lastWake = xTaskGetTickCount();

    for (;;) {
      vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(5));
      esp_task_wdt_reset();
      updateSiren();
      unsigned long now = millis();

      int pending = fifoSampleCount();
      if (pending <= 0) {
        if (pending < 0) i2cErrors++;
        if (now - lastDataMs > 2000) break;   // loose wire or stalled sensor: reinitialise
        continue;
      }

      // Sample timing comes from the sensor ODR; the FIFO absorbs task stalls (flash writes, Wi-Fi)
      for (int k = 0; k < pending; k++) {
        float axis[3];
        if (!readAccelerationMg(axis[0], axis[1], axis[2])) {
          i2cErrors++;
          break;
        }
        lastDataMs = now;
        unsigned long estimatedMs = now - (unsigned long)(pending - 1 - k) * PERIOD_MS;
        if ((long)(estimatedMs - sampleMs) > 0) sampleMs = estimatedMs;   // keep timestamps monotonic
        totalSamples++;
        fsSamples++;
        storeRawSample(axis);

        axis[0] -= baseX;
        axis[1] -= baseY;
        axis[2] -= baseZ;
        float sumSquares = 0.0f;
        for (int i = 0; i < 3; i++) {
          float f = lowPass[i].process(highPass[i].process(axis[i]));
          sumSquares += f * f;
        }
        float motionMg = sqrtf(sumSquares);

        sta += ALPHA_STA * (motionMg - sta);

        long sinceStart = (long)(sampleMs - detectionStartMs);
        bool calibrating = sinceStart < (long)CALIBRATION_MS;
        if (calibrating) {
          if (sinceStart > 2000L) {   // skip filter settling, then plain mean
            ltaSamples++;
            lta += (motionMg - lta) / (float)ltaSamples;
            meanSquare += (sumSquares - meanSquare) / (float)ltaSamples;
          }
        } else if (!inEvent) {
          lta += ALPHA_LTA * (motionMg - lta);
          if (sta < 2.0f * lta) meanSquare += ALPHA_RMS * (sumSquares - meanSquare);   // quiet samples only
        }
        float ratio = sta / (lta > LTA_FLOOR_MG ? lta : LTA_FLOOR_MG);

        lastMotionMg = motionMg;
        lastStaMg = sta;
        lastLtaMg = lta;
        lastRatio = ratio;
        noiseRmsMg = sqrtf(meanSquare);

        if (!calibrating && !readySent) {
          readySent = true;
          sendToNano("L");
        }

        // STA/LTA triggers the lowest level; higher levels trigger on the instantaneous peak
        bool byRatio = (ratio >= STA_LTA_RATIO) && (sta >= STA_MIN_MG);
        bool byPeak = motionMg >= PEAK_MODERATE_MG;
        int level = byPeak ? levelOf(motionMg) : 1;
        bool inHoldoff = (lastAlertMs != 0) && (sampleMs - lastAlertMs < ALERT_HOLDOFF_MS);

        bool alert = false;
        if (!calibrating && (byRatio || byPeak)) {
          bool newEvent = !inEvent && !inHoldoff;
          bool levelRaised = byPeak && (inEvent || inHoldoff) && level > alertedLevel;
          if (newEvent || levelRaised) {
            alert = true;
            alertedLevel = level;
            lastAlertMs = sampleMs;
            if (!inEvent) eventStartMs = sampleMs;
            inEvent = true;
            calmSinceMs = 0;
            alertCount++;
            sirenActive = true;
            strongSent = false;
            sirenStartMs = millis();
            eventPeakMg = motionMg;
            sendToNano("A");
          }
        }

        if (sirenActive && motionMg > eventPeakMg) eventPeakMg = motionMg;

        // LTA unfreezes after STA stays low; a permanent vibration becomes the new baseline
        if (inEvent) {
          if (sta < STA_END_MG) {
            if (calmSinceMs == 0) calmSinceMs = sampleMs;
            if (sampleMs - calmSinceMs >= EVENT_END_MS) inEvent = false;
          } else {
            calmSinceMs = 0;
          }
          if (sampleMs - eventStartMs >= MAX_EVENT_MS) {
            lta = sta;
            inEvent = false;
          }
        }

        setLed(calibrating || inEvent);

        if (motionMg > pairPeak) pairPeak = motionMg;
        if (alert) pairAlert = true;
        if (++pairCount >= 2) {
          queueSample(pairPeak, sampleMs, pairAlert);
          pairPeak = 0.0f;
          pairAlert = false;
          pairCount = 0;
        }
      }

      if (now - fsStartMs >= 10000UL) {
        measuredFsHz = fsSamples * 1000.0f / (now - fsStartMs);
        fsStartMs = now;
        fsSamples = 0;
      }
    }
    sensorState = SENSOR_NO_DATA;
    resetI2cBus();
  }
}

extern const char HTML_PAGE[];

// 24 h helicorder as a 4-bit BMP, rendered row by row
const int DAILY_SEND_HOUR = 20;
const int IMG_WIDTH = 752;             // 32 px hour labels + 360 columns of 2 px
const int IMG_ROW = 24;
const int IMG_MARGIN = 40;
const int IMG_HEIGHT = 25 * IMG_ROW + 2 * IMG_MARGIN;
const int IMG_BYTES = IMG_WIDTH / 2;
const uint32_t IMG_TOTAL = 118UL + (uint32_t)IMG_BYTES * IMG_HEIGHT;
bool manualSendPending = false;
int lastSentDay = -1;
uint8_t imgLine[IMG_BYTES];

// Display gate level (0.1 mg) derived from the 24 h percentile
int cleanupFloor() {
  static uint16_t histogram[256];
  memset(histogram, 0, sizeof(histogram));
  int validCount = 0;
  for (int i = 0; i < SG_LONG; i++) {
    if (sgLong[i] == 0xFFFF) continue;
    histogram[min(sgLong[i] & 0x7FFF, 255)]++;
    validCount++;
  }
  if (validCount == 0) return 0;
  int cumulative = 0, v = 0;
  while (v < 255) {
    cumulative += histogram[v];
    if (cumulative * 100 >= validCount * FLOOR_PERCENTILE) break;
    v++;
  }
  return (int)fminf(v * FLOOR_FACTOR, CLEANUP_FLOOR_MAX_MG * 10.0f);
}

Snapshot takeSnapshot(bool cleaned) {
  Snapshot f;
  long lag = 0;   // seconds since the last closed 10 s bin
  if (sgLastSecondMs != 0) lag = (long)(millis() - sgLastSecondMs) / 1000 + sgSeconds;
  f.end = time(nullptr) - lag;
  time_t oldest = f.end - (time_t)SG_LONG * 10;
  struct tm local;
  localtime_r(&oldest, &local);
  f.base = oldest - local.tm_min * 60 - local.tm_sec;
  f.start = sgLongIdx;
  f.noiseFloor = cleaned ? cleanupFloor() : 0;
  return f;
}

void writeBmpHeader(uint8_t* h) {
  memset(h, 0, 118);
  auto put32 = [h](int pos, uint32_t v) {
    for (int i = 0; i < 4; i++) h[pos + i] = (v >> (8 * i)) & 0xFF;
  };
  h[0] = 'B'; h[1] = 'M';
  put32(2, IMG_TOTAL);
  put32(10, 118);
  put32(14, 40);
  put32(18, IMG_WIDTH);
  put32(22, IMG_HEIGHT);
  h[26] = 1;
  h[28] = 4;
  put32(46, 16);
  put32(54, 0x00FFFFFF);   // 0 white
  put32(58, 0x00111111);   // 1 black
  put32(62, 0x001030D0);   // 2 blue
  put32(66, 0x00E02020);   // 3 red (alert)
  put32(70, 0x00B8B8B8);   // 4 grey (minute guides)
}

void setPixel(int x, uint8_t color) {
  if (x % 2 == 0) imgLine[x / 2] = (imgLine[x / 2] & 0x0F) | (color << 4);
  else imgLine[x / 2] = (imgLine[x / 2] & 0xF0) | color;
}

// 3x5 octal font: digits 0-9 and ':'
const uint16_t GLYPHS[11] = {075557, 026227, 071747, 071717, 055711,
                             074717, 074757, 071111, 075757, 075717, 002020};

// Row gy (0-9) of a glyph scaled to 6x10 px
void drawGlyph(int x, int gy, int glyph) {
  if (gy < 0 || gy >= 10) return;
  int bits = (GLYPHS[glyph] >> ((4 - gy / 2) * 3)) & 7;
  for (int px = 0; px < 6; px++) {
    if (bits & (4 >> (px / 2))) setPixel(x + px, 1);
  }
}

// Half height in px: linear 4 px/mg up to 6 mg, logarithmic above, max 36 px
int imgAmplitude(int tenths) {
  if (tenths <= 60) return max(tenths * 4 / 10, 1);
  float extra = 12.0f * logf(tenths / 60.0f) / logf(PEAK_VERY_STRONG_MG / 6.0f);
  return min(24 + (int)(extra + 0.5f), 36);
}

// Image line y (0 = top) into imgLine
void renderLine(int y, const Snapshot& f) {
  memset(imgLine, 0, IMG_BYTES);

  if (y >= IMG_MARGIN && y < IMG_HEIGHT - IMG_MARGIN && y % 4 < 2) {
    for (int m = 0; m <= 60; m += 15) setPixel(min(32 + 12 * m, IMG_WIDTH - 1), 4);
  }

  int labelRow = (y < IMG_MARGIN) ? y - 6 : y - (IMG_HEIGHT - 14);
  if (labelRow >= 0 && labelRow < 10) {
    for (int m = 0; m <= 60; m += 15) {
      int x = 32 + 12 * m - 11;
      if (m == 0) x = 32;
      if (m == 60) x = IMG_WIDTH - 22;
      int minute = m % 60;
      drawGlyph(x, labelRow, 10);
      drawGlyph(x + 8, labelRow, minute / 10);
      drawGlyph(x + 16, labelRow, minute % 10);
    }
  }

  for (int r = 0; r < 25; r++) {
    int center = IMG_MARGIN + r * IMG_ROW + IMG_ROW / 2;
    int d = abs(y - center);
    if (d > 36) continue;
    time_t hourStart = f.base + (time_t)r * 3600;
    for (int c = 0; c < 360; c++) {
      long age = (long)(f.end - (hourStart + c * 10));
      if (age <= 0) continue;
      long k = SG_LONG - (age + 9) / 10;
      if (k < 0) continue;
      uint16_t point = sgLong[(f.start + k) % SG_LONG];
      if (point == 0xFFFF) continue;
      bool alert = point & 0x8000;
      int tenths = point & 0x7FFF;
      if (!alert && tenths <= f.noiseFloor) tenths = 0;
      if (d > imgAmplitude(tenths)) continue;
      int x = 32 + 2 * c;
      if (!alert && (imgLine[x / 2] >> 4) == 3) continue;   // keep red from the adjacent row
      uint8_t color = alert ? 3 : ((r % 2) ? 2 : 1);
      setPixel(x, color);
      setPixel(x + 1, color);
    }
    int gy = y - (center - 5);
    if (gy >= 0 && gy < 10) {
      struct tm date;
      localtime_r(&hourStart, &date);
      drawGlyph(6, gy, date.tm_hour / 10);
      drawGlyph(16, gy, date.tm_hour % 10);
    }
  }
}

// /api/download (no gate), /api/download?clean=1 (display gate applied)
void handleDownload() {
  Snapshot f = takeSnapshot(server.arg("clean") == "1");
  uint8_t h[118];
  writeBmpHeader(h);
  server.sendHeader("Content-Disposition", "attachment; filename=\"seismogram_24h.bmp\"");
  server.setContentLength(IMG_TOTAL);
  server.send(200, "image/bmp", "");
  server.sendContent((const char*)h, 118);
  for (int y = IMG_HEIGHT - 1; y >= 0; y--) {   // BMP rows are stored bottom-up
    renderLine(y, f);
    server.sendContent((const char*)imgLine, IMG_BYTES);
    esp_task_wdt_reset();
  }
}

bool sendSeismogramNtfy() {
  if (!ntfyClient.connected()) connectNtfyTLS();
  if (!ntfyClient.connected()) return false;
  esp_task_wdt_reset();
  Snapshot f = takeSnapshot(false);
  uint8_t h[118];
  writeBmpHeader(h);

  char header[256];
  int length = snprintf(header, sizeof(header),
                       "PUT /%s HTTP/1.1\r\nHost: ntfy.sh\r\nConnection: close\r\n"
                       "Title: 24-hour seismogram\r\nFilename: seismogram_24h.bmp\r\nContent-Length: %lu\r\n\r\n",
                       NTFY_TOPIC, (unsigned long)IMG_TOTAL);
  ntfyClient.write((const uint8_t*)header, length);
  ntfyClient.write(h, 118);
  for (int y = IMG_HEIGHT - 1; y >= 0; y--) {
    renderLine(y, f);
    if (ntfyClient.write(imgLine, IMG_BYTES) != IMG_BYTES) break;
    esp_task_wdt_reset();
    delay(1);
  }

  char status[64] = "";
  unsigned long t0 = millis();
  while (millis() - t0 < 5000 && ntfyClient.connected()) {
    if (ntfyClient.available()) {
      ntfyClient.readBytesUntil('\n', status, sizeof(status) - 1);
      break;
    }
    delay(10);
  }
  ntfyClient.stop();
  ntfyTunnelActive = false;
  return strstr(status, " 200") != nullptr;
}

void handleSend() {
  manualSendPending = true;
  server.send(200, "text/plain", "Sending the seismogram to your phone (ntfy)...");
}

void checkDailySend() {
  static unsigned long lastCheckMs = 0;
  if (manualSendPending) {
    manualSendPending = false;
    sendSeismogramNtfy();
    return;
  }
  if (millis() - lastCheckMs < 60000UL) return;
  lastCheckMs = millis();
  struct tm date;
  if (!getLocalTime(&date, 10)) return;
  if (date.tm_hour == DAILY_SEND_HOUR && date.tm_yday != lastSentDay) {
    if (sendSeismogramNtfy()) lastSentDay = date.tm_yday;
  }
}

// /api/raw?since=N: 24-byte header (first, count, last timestamp us, total, fs) + int16 x,y,z
void handleRaw() {
  uint32_t total = rawTotal;
  int64_t lastUs = rawLastUs;
  uint32_t since = strtoul(server.arg("since").c_str(), nullptr, 10);
  uint32_t minIndex = total > RAW_N - 200 ? total - (RAW_N - 200) : 0;
  if (since < minIndex || since > total) since = minIndex;
  uint32_t n = total - since;
  if (n > 1000) n = 1000;
  uint8_t head[24];
  uint32_t data[2] = {since, n};
  memcpy(head, data, 8);
  memcpy(head + 8, &lastUs, 8);
  memcpy(head + 16, &total, 4);
  uint32_t fs = (uint32_t)FS_HZ;
  memcpy(head + 20, &fs, 4);
  server.setContentLength(24 + n * 6);
  server.send(200, "application/octet-stream", "");
  server.sendContent((const char*)head, 24);
  uint32_t sent = 0;
  while (sent < n) {
    uint32_t i = (since + sent) % RAW_N;
    uint32_t chunk = min(n - sent, RAW_N - i);
    server.sendContent((const char*)rawRing[i], chunk * 6);
    sent += chunk;
  }
}

void handleRoot() {
  server.send_P(200, "text/html", HTML_PAGE);
}

// 16-bit points, oldest first
void handleSeismogram() {
  String mode = server.arg("r");
  const uint16_t* data = sgLong;
  int total = SG_LONG;
  int start = sgLongIdx;
  const char* stepMs = "10000";
  if (mode == "live") {
    data = sgLive; total = SG_LIVE; start = sgLiveIdx; stepMs = "20";
  } else if (mode == "medium") {
    data = sgMedium; total = SG_MEDIUM; start = sgMediumIdx; stepMs = "1000";
  }
  server.sendHeader("X-Step-Ms", stepMs);
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(total * 2);
  server.send(200, "application/octet-stream", "");
  server.sendContent((const char*)(data + start), (size_t)(total - start) * 2);
  if (start > 0) server.sendContent((const char*)data, (size_t)start * 2);
}

void handleApiEvents() {
  static char block[512];
  char path[20];
  bool first = true;
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  server.sendContent("[");
  for (int i = 0; i < 10; i++) {
    snprintf(path, sizeof(path), "/event_%d.json", i);
    if (!LittleFS.exists(path)) continue;
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    if (f.size() > 0) {
      if (!first) server.sendContent(",");
      first = false;
      size_t n;
      while ((n = f.read((uint8_t*)block, sizeof(block))) > 0) server.sendContent(block, n);
    }
    f.close();
    esp_task_wdt_reset();
  }
  server.sendContent("]");
  server.sendContent("");
}

void handleSimulate() {
  float mg = server.hasArg("mg") ? server.arg("mg").toFloat() : 35.0f;
  startRealtimeSimulation(mg);
  sendToNano(mg >= PEAK_STRONG_MG ? "F" : "A");
  server.send(200, "text/plain", "OK");
}

void handleClear() {
  char path[20];
  for (int i = 0; i < 10; i++) {
    snprintf(path, sizeof(path), "/event_%d.json", i);
    if (LittleFS.exists(path)) LittleFS.remove(path);
  }
  server.send(200, "text/plain", "OK");
}

void handleMute() {
  int minutes = server.hasArg("min") ? server.arg("min").toInt() : 10;
  if (minutes <= 0) {
    applyMute(false);
  } else {
    if (minutes > 120) minutes = 120;
    muteUntilMs = millis() + (unsigned long)minutes * 60000UL;
    applyMute(true);
  }
  server.send(200, "text/plain", "OK");
}

const char* sensorName() {
  return sensorId == 0x44 ? "LIS2DW12" : "unknown";
}

const char* sensorStateText() {
  switch (sensorState) {
    case SENSOR_OK: return "ok";
    case SENSOR_STARTING: return "starting";
    case SENSOR_NOT_FOUND: return "no response at 0x18 or 0x19";
    case SENSOR_UNSUPPORTED: return "unrecognized chip";
    default: return "no data";
  }
}

void handleStatus() {
  long remainingSec = 0;
  if (muteActive) remainingSec = (long)(muteUntilMs - millis()) / 1000;
  if (remainingSec < 0) remainingSec = 0;

  static char json[768];
  snprintf(json, sizeof(json),
           "{\"muted\":%s,\"remaining\":%ld,\"sensor\":\"%s\",\"sensorState\":\"%s\",\"sensorOk\":%s,"
           "\"id\":\"0x%02X\",\"address\":\"0x%02X\",\"mg\":%.1f,\"sta\":%.2f,\"lta\":%.2f,\"ratio\":%.1f,"
           "\"rms\":%.2f,\"fs\":%.1f,\"samples\":%lu,\"errors\":%lu,\"overflows\":%lu,\"alerts\":%lu,"
           "\"scan\":\"%s\",\"staMin\":%.1f,\"moderatePeak\":%.1f,\"ratioThreshold\":%.1f,"
           "\"floorPct\":%d,\"floorFactor\":%.2f,\"floorMax\":%.1f}",
           muteActive ? "true" : "false", remainingSec, sensorName(), sensorStateText(),
           sensorState == SENSOR_OK ? "true" : "false", sensorId, sensorAddress,
           lastMotionMg, lastStaMg, lastLtaMg, lastRatio, noiseRmsMg, measuredFsHz,
           totalSamples, i2cErrors, fifoOverflows, alertCount,
           i2cScan, STA_MIN_MG, PEAK_MODERATE_MG, STA_LTA_RATIO,
           FLOOR_PERCENTILE, FLOOR_FACTOR, CLEANUP_FLOOR_MAX_MG);
  server.send(200, "application/json", json);
}

void handleDiagnostics() {
  static char text[768];
  snprintf(text, sizeof(text),
           "SENSOR DIAGNOSTICS\nState: %s\nChip: %s\nID (WHO_AM_I): 0x%02X  (LIS2DW12 = 0x44)\n"
           "I2C address: 0x%02X\nDevices on bus (SDA GPIO%d, SCL GPIO%d): %s\n"
           "Samples read: %lu\nMeasured rate: %.1f Hz\nRead errors: %lu\nFIFO overflows: %lu\n"
           "Current motion: %.1f mg\nSTA: %.2f mg  LTA: %.2f mg  Ratio: %.1f\n"
           "RMS noise (vector, 60 s quiet): %.2f mg\nAlerts detected: %lu\nSiren muted: %s\n"
           "Free heap: %u bytes (min %u)\n",
           sensorStateText(), sensorName(), sensorId, sensorAddress, PIN_SDA, PIN_SCL, i2cScan,
           totalSamples, measuredFsHz, i2cErrors, fifoOverflows,
           lastMotionMg, lastStaMg, lastLtaMg, lastRatio,
           noiseRmsMg, alertCount, muteActive ? "yes" : "no",
           (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
  server.send(200, "text/plain; charset=utf-8", text);
}

IPAddress lastNotifiedIp;
int wifiFailCount = 0;

void notifyOnline(IPAddress ip) {
  char body[160];
  snprintf(body, sizeof(body), "Monitoring active.\nWeb panel: http://%u.%u.%u.%u",
           ip[0], ip[1], ip[2], ip[3]);
  pushNtfyMessage("Seismograph online", body, "default", "white_check_mark");
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_MUTE, OUTPUT);
  digitalWrite(PIN_MUTE, LOW);
  Serial1.begin(9600, SERIAL_8N1, PIN_RX_NANO, PIN_TX_NANO);
  pinMode(PIN_LED, OUTPUT);
  setLed(false);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(100000);   // tolerant of long or loose wiring
  Wire.setTimeOut(30);
  size_t used = 0;
  for (uint8_t address = 1; address < 127 && used < sizeof(i2cScan) - 6; address++) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) {
      used += snprintf(i2cScan + used, sizeof(i2cScan) - used, used ? " 0x%02X" : "0x%02X", address);
    }
  }
  if (used == 0) snprintf(i2cScan, sizeof(i2cScan), "none");

  // The watchdog must be configured before the sensor task subscribes to it
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 8000,
    .idle_core_mask = (1 << 0),
    .trigger_panic = true
  };
  if (esp_task_wdt_init(&wdt_config) != ESP_OK) {
    esp_task_wdt_reconfigure(&wdt_config);
  }
  esp_task_wdt_add(NULL);

  initSeismogram();
  sampleQueue = xQueueCreate(600, sizeof(SensorSample));
  xTaskCreate(sensorTask, "sensor", 6144, NULL, 2, NULL);

  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed");
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setHostname("seismograph");
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);   // many C3 Super Mini boards only associate reliably at reduced power

  Serial.print("Connecting to Wi-Fi");
  unsigned long wifiStartMs = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStartMs < 25000UL) {
    delay(400);
    Serial.print(".");
    esp_task_wdt_reset();
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nConnected, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\nNo Wi-Fi yet: detector and siren keep running");
  }

  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);

  if (WiFi.status() == WL_CONNECTED) connectNtfyTLS();

  server.on("/", handleRoot);
  server.on("/api/events", handleApiEvents);
  server.on("/api/simulate", handleSimulate);
  server.on("/api/clear", handleClear);
  server.on("/api/mute", handleMute);
  server.on("/api/status", handleStatus);
  server.on("/api/diagnostics", handleDiagnostics);
  server.on("/api/seismogram", handleSeismogram);
  server.on("/api/download", handleDownload);
  server.on("/api/raw", handleRaw);
  server.on("/api/send", handleSend);
  server.begin();

  if (WiFi.status() == WL_CONNECTED) {
    lastNotifiedIp = WiFi.localIP();
    notifyOnline(lastNotifiedIp);
    processNtfyQueue();
  }
}

unsigned long lastWifiAttemptMs = 0;
unsigned long sensorFaultSinceMs = 0;
bool sensorAlertSent = false;

// Plain notification (not a seismic alert) when the sensor is silent for 90 s
void watchSensor() {
  if (sensorState == SENSOR_OK) {
    if (sensorAlertSent) {
      pushNtfyMessage("Sensor recovered", "The accelerometer is responding again.", "default", "white_check_mark");
      sensorAlertSent = false;
    }
    sensorFaultSinceMs = 0;
    return;
  }
  if (sensorFaultSinceMs == 0) {
    sensorFaultSinceMs = millis();
  } else if (!sensorAlertSent && millis() - sensorFaultSinceMs > 90000UL) {
    pushNtfyMessage("Warning: sensor not responding", "No data from the accelerometer. Check the wiring.", "high", "warning");
    sensorAlertSent = true;
  }
}

void loop() {
  esp_task_wdt_reset();

  server.handleClient();
  updateSimulation();
  checkDailySend();
  maintainNtfyConnection();
  processNtfyQueue();
  handleMuteTimeout();
  watchSensor();

  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiAttemptMs >= 10000UL) {
      lastWifiAttemptMs = millis();
      if (++wifiFailCount % 3 == 0) {
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASS);
        WiFi.setTxPower(WIFI_POWER_8_5dBm);
      } else {
        WiFi.reconnect();
      }
    }
  } else {
    wifiFailCount = 0;
    IPAddress currentIp = WiFi.localIP();
    if (!(currentIp == lastNotifiedIp)) {
      lastNotifiedIp = currentIp;
      notifyOnline(currentIp);
    }
  }

  SensorSample m;
  int processed = 0;
  while (processed < 60 && xQueueReceive(sampleQueue, &m, 0) == pdTRUE) {
    processSample(m.mg, m.alert, m.ms);
    processed++;
    esp_task_wdt_reset();
  }
  watchSeismogram();

  delay(1);
}

#include "index.h"
