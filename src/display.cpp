#include "display.h"
#include "pins.h"
#include <Arduino_GFX_Library.h>

namespace {

// Waveshare's demo treats ID 0x86 as SH8601 and anything else as CO5300.
const uint8_t kSh8601Id = 0x86;
// The CO5300's 466-wide panel sits 6 columns into its 480-column RAM.
const uint8_t kCo5300ColOffset = 6;

Arduino_DataBus *bus = nullptr;
Arduino_OLED *panel = nullptr;
uint8_t idUp = 0;
uint8_t idDown = 0;
bool sh8601 = false;

void sendByte(uint8_t value) {
  for (int i = 0; i < 8; i++) {
    digitalWrite(PIN_LCD_D0, (value & 0x80) ? HIGH : LOW);
    value <<= 1;
    digitalWrite(PIN_LCD_SCLK, LOW);
    delayMicroseconds(1);
    digitalWrite(PIN_LCD_SCLK, HIGH);
    delayMicroseconds(1);
  }
}

// Bit-banged single-wire register read, the same sequence as Waveshare's read_lcd_id():
// opcode 0x03, a 24-bit address with the register in the middle byte, then 8 bits back on D0.
uint8_t readRegister(uint8_t reg, uint8_t inputMode) {
  pinMode(PIN_LCD_D0, OUTPUT);
  digitalWrite(PIN_LCD_SCLK, HIGH);
  digitalWrite(PIN_LCD_CS, LOW);
  sendByte(0x03);
  sendByte(0x00);
  sendByte(reg);
  sendByte(0x00);
  pinMode(PIN_LCD_D0, inputMode);
  uint8_t value = 0;
  for (int i = 0; i < 8; i++) {
    digitalWrite(PIN_LCD_SCLK, LOW);
    delayMicroseconds(2);
    value = (value << 1) | (digitalRead(PIN_LCD_D0) ? 1 : 0);
    digitalWrite(PIN_LCD_SCLK, HIGH);
    delayMicroseconds(2);
  }
  digitalWrite(PIN_LCD_CS, HIGH);
  pinMode(PIN_LCD_D0, OUTPUT);
  return value;
}

void probe() {
  const uint8_t outputs[] = {PIN_LCD_CS, PIN_LCD_SCLK, PIN_LCD_D0, PIN_LCD_D1,
                             PIN_LCD_D2, PIN_LCD_D3, PIN_LCD_RST};
  for (uint8_t pin : outputs) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }
  digitalWrite(PIN_LCD_CS, HIGH);

  digitalWrite(PIN_LCD_RST, HIGH);
  delay(120);
  digitalWrite(PIN_LCD_RST, LOW);
  delay(120);
  digitalWrite(PIN_LCD_RST, HIGH);
  delay(120);

  idUp = readRegister(0xDA, INPUT_PULLUP);
  idDown = readRegister(0xDA, INPUT_PULLDOWN);
  sh8601 = (idUp == kSh8601Id && idDown == kSh8601Id);
}

} // namespace

namespace display {

bool begin() {
  pinMode(PIN_LCD_EN, OUTPUT);
  digitalWrite(PIN_LCD_EN, HIGH);
  delay(20);

  probe();

  bus = new Arduino_ESP32QSPI(PIN_LCD_CS, PIN_LCD_SCLK, PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2,
                              PIN_LCD_D3);
  if (sh8601) {
    panel = new Arduino_SH8601(bus, PIN_LCD_RST, 0, LCD_WIDTH, LCD_HEIGHT);
  } else {
    panel = new Arduino_CO5300(bus, PIN_LCD_RST, 0, LCD_WIDTH, LCD_HEIGHT, kCo5300ColOffset, 0,
                               0, 0);
  }
  if (!panel->begin()) {
    return false;
  }
  panel->fillScreen(0x0000);
  return true;
}

uint8_t idPullup() { return idUp; }
uint8_t idPulldown() { return idDown; }
bool isSh8601() { return sh8601; }
const char *driverName() { return sh8601 ? "SH8601" : "CO5300"; }

Arduino_GFX *gfx() { return panel; }

void setBrightness(uint8_t level) {
  if (panel) {
    panel->setBrightness(level);
  }
}

void pushFrame(uint16_t *be565) {
  panel->draw16bitBeRGBBitmap(0, 0, be565, LCD_WIDTH, LCD_HEIGHT);
}

} // namespace display
