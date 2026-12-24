#include "touch.h"
#include "pins.h"
#include <Wire.h>

namespace {

bool present = false;
touch::Ids cachedIds = {};
bool wasDown = false;
uint32_t lastTapMs = 0;

bool readRegs(uint8_t reg, uint8_t *buf, size_t len) {
  Wire.beginTransmission(I2C_ADDR_TOUCH);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  if (Wire.requestFrom((uint8_t)I2C_ADDR_TOUCH, (uint8_t)len) != len) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    buf[i] = Wire.read();
  }
  return true;
}

uint8_t readReg(uint8_t reg) {
  uint8_t value = 0;
  readRegs(reg, &value, 1);
  return value;
}

} // namespace

namespace touch {

bool begin() {
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 300000);
  Wire.beginTransmission(I2C_ADDR_TOUCH);
  Wire.write(0x00); // device mode register
  Wire.write(0x00); // normal operating mode
  present = (Wire.endTransmission() == 0);
  if (present) {
    // Read once. The controller can ignore the bus while it dozes between touches.
    cachedIds.chipHigh = readReg(0xA3);
    cachedIds.chipLow = readReg(0x9F);
    cachedIds.firmware = readReg(0xA6);
    cachedIds.vendor = readReg(0xA8);
  }
  return present;
}

bool read(uint16_t *x, uint16_t *y) {
  if (!present) {
    return false;
  }
  uint8_t buf[5];
  if (!readRegs(0x02, buf, sizeof(buf))) {
    return false;
  }
  uint8_t points = buf[0] & 0x0F;
  if (points == 0 || points > 2) {
    return false;
  }
  if (x) {
    *x = ((uint16_t)(buf[1] & 0x0F) << 8) | buf[2];
  }
  if (y) {
    *y = ((uint16_t)(buf[3] & 0x0F) << 8) | buf[4];
  }
  return true;
}

bool tapped() {
  bool down = read(nullptr, nullptr);
  bool edge = down && !wasDown;
  wasDown = down;
  if (edge && millis() - lastTapMs > 250) {
    lastTapMs = millis();
    return true;
  }
  return false;
}

Ids ids() { return cachedIds; }

} // namespace touch
