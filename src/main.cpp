// Bring-up build: identify the display and touch ICs, draw a test pattern, and time a
// full-frame push. The MJPEG player replaces the loop once this is confirmed on the panel.
#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <SD_MMC.h>
#include <Wire.h>

#include "display.h"
#include "pins.h"
#include "touch.h"

namespace {

bool displayOk = false;
bool touchOk = false;
bool sdOk = false;
float pushMs = 0;
String i2cFound;

uint16_t be(uint16_t c) { return (c << 8) | (c >> 8); }

void drawTestPattern() {
  Arduino_GFX *g = display::gfx();
  const int cx = LCD_WIDTH / 2;
  const int cy = LCD_HEIGHT / 2;

  g->fillScreen(0x0000);
  // Three-pixel ring on the outermost pixels. A wrong column offset clips it on one side.
  for (int r = 230; r <= 232; r++) {
    g->drawCircle(cx, cy, r, 0xFFFF);
  }
  // Colour bars: red, green, blue, white, left to right.
  const uint16_t bars[] = {0xF800, 0x07E0, 0x001F, 0xFFFF};
  for (int i = 0; i < 4; i++) {
    g->fillRect(113 + i * 60, 150, 60, 70, bars[i]);
  }
  g->setTextColor(0xFFFF);
  g->setTextSize(3);
  g->setCursor(125, 250);
  g->printf("%s  0x%02X", display::driverName(), display::idPullup());
  g->setTextSize(2);
  g->setCursor(150, 300);
  g->print("R  G  B  W  bars");
  g->setCursor(180, 340);
  g->print("tap = dot");
}

float timeFullFramePush() {
  size_t bytes = (size_t)LCD_WIDTH * LCD_HEIGHT * 2;
  uint16_t *frame = (uint16_t *)ps_malloc(bytes);
  if (!frame) {
    return -1;
  }
  for (int y = 0; y < LCD_HEIGHT; y++) {
    for (int x = 0; x < LCD_WIDTH; x++) {
      uint16_t c = ((x * 31 / LCD_WIDTH) << 11) | ((y * 63 / LCD_HEIGHT) << 5) | 0x0008;
      frame[y * LCD_WIDTH + x] = be(c);
    }
  }
  const int runs = 10;
  uint32_t start = micros();
  for (int i = 0; i < runs; i++) {
    display::pushFrame(frame);
  }
  float ms = (micros() - start) / 1000.0f / runs;
  free(frame);
  return ms;
}

void scanI2c() {
  i2cFound = "";
  for (uint8_t addr = 0x08; addr < 0x78; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      char buf[8];
      snprintf(buf, sizeof(buf), "0x%02X ", addr);
      i2cFound += buf;
    }
  }
}

void report() {
  touch::Ids t = touch::ids();
  Serial.println("---- ornament bring-up ----");
  Serial.printf("display: ok=%d driver=%s id(pullup)=0x%02X id(pulldown)=0x%02X\n", displayOk,
                display::driverName(), display::idPullup(), display::idPulldown());
  Serial.printf("touch: ok=%d chip=0x%02X%02X fw=0x%02X vendor=0x%02X\n", touchOk, t.chipHigh,
                t.chipLow, t.firmware, t.vendor);
  Serial.printf("i2c: %s\n", i2cFound.c_str());
  Serial.printf("psram: %u bytes free of %u\n", (unsigned)ESP.getFreePsram(),
                (unsigned)ESP.getPsramSize());
  Serial.printf("full-frame push: %.1f ms (%.1f fps ceiling)\n", pushMs,
                pushMs > 0 ? 1000.0f / pushMs : 0.0f);
  if (sdOk) {
    Serial.printf("sd: mounted, %llu MB card\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
  } else {
    Serial.println("sd: not mounted");
  }
}

} // namespace

void setup() {
  Serial.begin(115200);

  displayOk = display::begin();
  touchOk = touch::begin();
  scanI2c();

  pinMode(PIN_SD_D3, INPUT_PULLUP);
  SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
  // 1-bit bus, and never format on a failed mount.
  sdOk = SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_HIGHSPEED);

  if (displayOk) {
    pushMs = timeFullFramePush();
    drawTestPattern();
  }
}

void loop() {
  static uint32_t lastReport = 0;
  if (millis() - lastReport > 3000) {
    lastReport = millis();
    report();
  }
  uint16_t x, y;
  if (displayOk && touch::read(&x, &y)) {
    display::gfx()->fillCircle(x, y, 6, 0xFFE0);
    Serial.printf("touch %u,%u\n", x, y);
  }
  delay(15);
}
