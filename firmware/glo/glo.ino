// Glo v0.1.4 - first prototype firmware
// Board: Waveshare ESP32-S3-Touch-LCD-1.28 (GC9A01 round LCD, CST816S touch, QMI8658 IMU)
//
// Behaviour
//   idle   : Glo floats in the warp zone, smug
//   tap    : poke reaction
//   shake  : hype reaction (stand-in for a bump until there are two Glos)
//   45 s with nothing happening : Glo curls up and rests, screen dims
//   tap or shake while resting  : wakes up
// The pink ring around the screen carries the mood: brighter = more excited.

#include <SPI.h>
#include <Wire.h>
#include "glo_images.h"
#include "gc9a01_init.h"
#include "QMI8658.h"  // Waveshare's own motion-sensor driver

// ---------- pins (from Waveshare's own example code) ----------
static const int PIN_LCD_DC = 8, PIN_LCD_CS = 9, PIN_LCD_CLK = 10, PIN_LCD_MOSI = 11,
                 PIN_LCD_MISO = 12, PIN_LCD_RST = 14, PIN_LCD_BL = 2;
static const int PIN_SDA = 6, PIN_SCL = 7, PIN_TP_INT = 5, PIN_TP_RST = 13;

// ---------- display: plain SPI driver, same init as Waveshare's demo ----------
static SPIClass lcdSpi(FSPI);
static void lcdCmd(uint8_t c) { digitalWrite(PIN_LCD_DC, LOW); lcdSpi.write(c); }
static void lcdData(const uint8_t *d, size_t n) { digitalWrite(PIN_LCD_DC, HIGH); lcdSpi.writeBytes(d, n); }
static void lcdData8(uint8_t v) { lcdData(&v, 1); }

static void lcdInit() {
  pinMode(PIN_LCD_DC, OUTPUT); pinMode(PIN_LCD_CS, OUTPUT); pinMode(PIN_LCD_RST, OUTPUT);
  digitalWrite(PIN_LCD_CS, HIGH);
  lcdSpi.begin(PIN_LCD_CLK, PIN_LCD_MISO, PIN_LCD_MOSI, -1);
  lcdSpi.beginTransaction(SPISettings(80000000, MSBFIRST, SPI_MODE0));
  digitalWrite(PIN_LCD_RST, HIGH); delay(100);
  digitalWrite(PIN_LCD_RST, LOW); delay(100);
  digitalWrite(PIN_LCD_RST, HIGH);
  digitalWrite(PIN_LCD_CS, LOW);  // the panel is the only device on this bus
  delay(100);
  lcdCmd(0x36); lcdData8(0xC8);  // scan direction, as Waveshare sets it
  for (const auto &c : GC9A01_INIT) {
    lcdCmd(c.cmd);
    if (c.len) lcdData(c.data, c.len);
    if (c.delayMs) delay(c.delayMs);
  }
}

// Sends a full 240x240 frame. Pixels are RGB565 stored high byte first.
static void lcdPush(const uint16_t *px) {
  const uint8_t ca[4] = {0, 0, 0, 239};
  lcdCmd(0x2A); lcdData(ca, 4);
  lcdCmd(0x2B); lcdData(ca, 4);
  lcdCmd(0x2C);
  const uint8_t *p = (const uint8_t *)px;
  digitalWrite(PIN_LCD_DC, HIGH);
  for (size_t off = 0; off < 240 * 240 * 2; off += 4096) lcdSpi.writeBytes(p + off, 4096 < 240 * 240 * 2 - off ? 4096 : 240 * 240 * 2 - off);
}

static void backlight(uint8_t v) { analogWrite(PIN_LCD_BL, v); }

static uint16_t *frameBuf = nullptr;
static uint16_t *bgBuf = nullptr;   // pre-rendered warp-zone background (byte-swapped RGB565)

static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); }
static inline uint16_t sw(uint16_t c) { return (c >> 8) | (c << 8); }
static inline uint16_t blend(uint16_t fg, uint16_t bg, uint8_t a) {
  uint32_t ia = 255 - a;
  uint32_t r = (((fg >> 11) & 31) * a + ((bg >> 11) & 31) * ia) / 255;
  uint32_t g = (((fg >> 5) & 63) * a + ((bg >> 5) & 63) * ia) / 255;
  uint32_t b = ((fg & 31) * a + (bg & 31) * ia) / 255;
  return (r << 11) | (g << 5) | b;
}

// ---------- warp-zone background ----------
struct Star { uint8_t x, y, base, phase; };
static Star stars[70];

static void buildBackground() {
  bgBuf = psramFound() ? (uint16_t *)ps_malloc(240 * 240 * 2) : nullptr;
  if (!bgBuf) bgBuf = (uint16_t *)malloc(240 * 240 * 2);
  if (!bgBuf) return;
  for (int y = 0; y < 240; y++)
    for (int x = 0; x < 240; x++) {
      float dx = x - 120, dy = y - 110, d = sqrtf(dx * dx + dy * dy) / 125.f;
      if (d > 1) d = 1;
      float t = 1 - d * d;  // centre glow
      uint8_t r = 12 + 34 * t, g = 9 + 22 * t, b = 24 + 70 * t;
      bgBuf[y * 240 + x] = sw(rgb(r, g, b));
    }
  randomSeed(42);
  for (auto &s : stars) { s.x = random(10, 230); s.y = random(10, 230); s.base = random(60, 200); s.phase = random(0, 255); }
}

static void drawStars(uint16_t *buf, uint32_t ms) {
  for (auto &s : stars) {
    float tw = 0.5f + 0.5f * sinf(ms / 700.f + s.phase);
    uint8_t v = s.base * (0.35f + 0.65f * tw);
    int i = s.y * 240 + s.x;
    buf[i] = sw(blend(rgb(255, 245, 255), sw(buf[i]), v));
  }
}

// Pink ring at the screen edge. level 0..1 = mood brightness.
// The ring shape is worked out once at start-up; each frame only blends it.
static uint32_t *ringIdx = nullptr;
static uint8_t *ringK = nullptr;
static int ringN = 0;
static void buildRing() {
  int cap = 240 * 240 / 4;
  ringIdx = (uint32_t *)malloc(cap * 4); ringK = (uint8_t *)malloc(cap);
  for (int y = 0; y < 240; y++)
    for (int x = 0; x < 240; x++) {
      float dx = x - 119.5f, dy = y - 119.5f, d = sqrtf(dx * dx + dy * dy);
      if (d < 104 || d > 121) continue;
      float k = 1 - fabsf(d - 116) / (d < 116 ? 12.f : 5.f);
      if (k <= 0 || ringN >= cap) continue;
      ringIdx[ringN] = y * 240 + x; ringK[ringN] = 255 * k * k; ringN++;
    }
}
static void drawRing(uint16_t *buf, float level) {
  const uint16_t pink = rgb(255, 143, 208);
  int lv = level * 256;
  for (int n = 0; n < ringN; n++) {
    uint8_t a = (ringK[n] * lv) >> 8;
    uint32_t i = ringIdx[n];
    buf[i] = sw(blend(pink, sw(buf[i]), a));
  }
}

static void drawGlo(uint16_t *buf, const GloImg &img, int cx, int cy, float scale) {
  int w = img.w * scale, h = img.h * scale;
  int x0 = cx - (int)(img.ax * scale), y0 = cy - h / 2;  // centre on the body, not the tail
  for (int y = 0; y < h; y++) {
    int py = y0 + y; if (py < 0 || py >= 240) continue;
    int sy = y * img.h / h;
    for (int x = 0; x < w; x++) {
      int px = x0 + x; if (px < 0 || px >= 240) continue;
      int si = sy * img.w + x * img.w / w;
      uint8_t a = img.a[si]; if (!a) continue;
      int i = py * 240 + px;
      buf[i] = (a == 255) ? sw(img.px[si]) : sw(blend(img.px[si], sw(buf[i]), a));
    }
  }
}

// ---------- touch (CST816S) ----------
static SemaphoreHandle_t i2cLock = nullptr;  // touch and motion share one I2C bus across two tasks
static volatile bool touchFlag = false;
static void IRAM_ATTR onTouch() { touchFlag = true; }
static bool i2cRead(uint8_t addr, uint8_t reg, uint8_t *d, uint8_t n) {
  Wire.beginTransmission(addr); Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, n) != n) return false;
  for (int i = 0; i < n; i++) d[i] = Wire.read();
  return true;
}
static void i2cWrite(uint8_t addr, uint8_t reg, uint8_t v) {
  Wire.beginTransmission(addr); Wire.write(reg); Wire.write(v); Wire.endTransmission();
}
static void touchBegin() {
  pinMode(PIN_TP_INT, INPUT);
  pinMode(PIN_TP_RST, OUTPUT);
  digitalWrite(PIN_TP_RST, LOW); delay(5); digitalWrite(PIN_TP_RST, HIGH); delay(50);
  attachInterrupt(PIN_TP_INT, onTouch, FALLING);
}

// ---------- motion (QMI8658, Waveshare driver) ----------
// Runs on its own task at 100 Hz so drawing never makes it miss a jolt.
static bool imuOk = false;
static volatile bool shakeFlag = false;
static volatile float lastPeak = 0;

static void motionTask(void *) {
  float grav[3] = {0, 0, 9.807f};
  float a[3];
  QMI8658_read_acc_xyz(a);
  for (int i = 0; i < 3; i++) grav[i] = a[i];
  uint32_t hits[8] = {0};
  int hi = 0;
  uint32_t cooldownUntil = 0;
  for (;;) {
    xSemaphoreTake(i2cLock, portMAX_DELAY);
    QMI8658_read_acc_xyz(a);
    xSemaphoreGive(i2cLock);
    float d2 = 0;
    for (int i = 0; i < 3; i++) {
      grav[i] += 0.04f * (a[i] - grav[i]);  // slow low-pass = gravity
      float d = a[i] - grav[i];
      d2 += d * d;
    }
    float m = sqrtf(d2) / 9.807f;  // movement in g, gravity removed
    uint32_t now = millis();
    if (m > 0.45f) {
      hits[hi] = now; hi = (hi + 1) % 8;
      int recent = 0;
      for (uint32_t t : hits) if (t && now - t < 500) recent++;
      // a shake: one strong jolt, or 3+ medium ones within half a second
      if (now > cooldownUntil && (m > 1.1f || recent >= 3)) {
        shakeFlag = true; lastPeak = m;
        cooldownUntil = now + 400;
        memset(hits, 0, sizeof(hits));
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

static void imuBegin() {
  imuOk = QMI8658_init() != 0;
  Serial.printf("IMU %s\n", imuOk ? "ok" : "NOT FOUND");
  if (imuOk) xTaskCreatePinnedToCore(motionTask, "motion", 4096, nullptr, 2, nullptr, 0);
}

// ---------- mood state ----------
enum Mood { CALM, POKED, HYPE, REST };
static Mood mood = CALM;
static uint32_t moodSince = 0, lastActivity = 0;
static const uint32_t REST_AFTER_MS = 45000;

static void setMood(int mi) {
  Mood m = (Mood)mi;
  mood = m; moodSince = millis();
  backlight(m == REST ? 70 : 255);
  Serial.printf("mood -> %d\n", m);
}

static void fillColor(uint16_t c) {
  static uint16_t line[240];
  for (auto &p : line) p = (c >> 8) | (c << 8);
  const uint8_t ca[4] = {0, 0, 0, 239};
  lcdCmd(0x2A); lcdData(ca, 4); lcdCmd(0x2B); lcdData(ca, 4); lcdCmd(0x2C);
  digitalWrite(PIN_LCD_DC, HIGH);
  for (int y = 0; y < 240; y++) lcdSpi.writeBytes((uint8_t *)line, sizeof(line));
}

// Error: screen turns solid red and the backlight blinks.
static void fatal(const char *msg) {
  fillColor(rgb(200, 30, 40));
  while (true) { Serial.printf("GLO ERROR: %s\n", msg); backlight(255); delay(500); backlight(40); delay(500); }
}

void setup() {
  pinMode(PIN_LCD_BL, OUTPUT);
  digitalWrite(PIN_LCD_BL, HIGH);
  Serial.begin(115200);
  delay(300);
  Serial.println("Glo v0.1.4 booting");
  lcdInit();
  backlight(255);
  fillColor(rgb(255, 143, 208));  // pink splash: proves the screen works
  Serial.printf("PSRAM found: %d, free PSRAM: %u, free heap: %u\n", psramFound(), ESP.getFreePsram(), ESP.getFreeHeap());
  delay(600);
  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  i2cLock = xSemaphoreCreateMutex();
  touchBegin();
  imuBegin();
  buildBackground();
  buildRing();
  if (!bgBuf) fatal("not enough memory (background)");
  frameBuf = psramFound() ? (uint16_t *)ps_malloc(240 * 240 * 2) : nullptr;
  if (!frameBuf) frameBuf = (uint16_t *)malloc(240 * 240 * 2);
  if (!frameBuf) fatal("not enough memory (frame)");
  Serial.println("Glo ready");
  lastActivity = millis();
  setMood(CALM);
}

void loop() {
  uint32_t now = millis();
  bool tapped = false, shook = false;

  if (touchFlag) {
    touchFlag = false;
    uint8_t d[6];
    xSemaphoreTake(i2cLock, portMAX_DELAY);
    bool ok = i2cRead(0x15, 0x01, d, 6);
    xSemaphoreGive(i2cLock);
    if (ok && (d[1] > 0 || d[0] != 0)) tapped = true;
  }
  if (shakeFlag) { shakeFlag = false; shook = true; Serial.printf("shake %.2fg\n", (float)lastPeak); }
  if (tapped || shook) lastActivity = now;
  uint32_t inMood = now - moodSince;
  switch (mood) {
    case CALM:
      if (shook) setMood(HYPE);
      else if (tapped) setMood(POKED);
      else if (now - lastActivity > REST_AFTER_MS) setMood(REST);
      break;
    case POKED:
      if (shook) setMood(HYPE);
      else if (tapped && inMood > 400) setMood(POKED);
      else if (inMood > 1600) setMood(CALM);
      break;
    case HYPE:
      if (shook && inMood > 600) moodSince = now;  // keep the party going
      else if (inMood > 2600) setMood(CALM);
      break;
    case REST:
      if (tapped || shook) setMood(POKED);
      break;
  }

  // ---- render ----
  uint16_t *buf = frameBuf;
  memcpy(buf, bgBuf, 240 * 240 * 2);
  drawStars(buf, now);

  float t = now / 1000.f, ring = 0.35f;
  const GloImg *img = &IMG_CALM;
  int cy = 122; float scale = 1.f;
  inMood = now - moodSince;
  switch (mood) {
    case CALM:
      cy += (int)(4 * sinf(t * 2.4f));
      ring = 0.35f + 0.12f * sinf(t * 1.6f);
      break;
    case POKED: {
      img = &IMG_POKE;
      float p = inMood / 1600.f;
      cy -= (int)(16 * sinf(fminf(p * 3.f, 1.f) * 3.1416f));  // quick hop
      ring = 0.9f - 0.5f * p;
      break; }
    case HYPE:
      img = &IMG_LAUGH;
      cy += (int)(7 * fabsf(sinf(t * 9.f))) - 4;
      ring = 0.8f + 0.2f * sinf(t * 14.f);
      break;
    case REST:
      img = &IMG_REST;
      cy += 4;
      scale = 1.f + 0.015f * sinf(t * 1.1f);  // slow breathing
      ring = 0.08f + 0.05f * sinf(t * 1.1f);
      break;
  }
  drawRing(buf, ring);
  drawGlo(buf, *img, 120, cy, scale);
  if (!imuOk)  // small red dot at the bottom = motion sensor not found
    for (int y = 222; y < 228; y++) for (int x = 117; x < 123; x++) buf[y * 240 + x] = sw(rgb(255, 40, 40));
  lcdPush(buf);
}
