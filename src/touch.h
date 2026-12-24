#pragma once
#include <Arduino.h>

namespace touch {

// Starts the shared I2C bus and puts the FocalTech controller in normal mode.
bool begin();

// True while a finger is down; fills x/y in panel pixels.
bool read(uint16_t *x, uint16_t *y);

// True once per tap (finger-down edge), debounced.
bool tapped();

// FocalTech ID registers, for telling FT3168 from FT6146 in the boot log.
struct Ids {
  uint8_t chipHigh; // 0xA3
  uint8_t chipLow;  // 0x9F
  uint8_t firmware; // 0xA6
  uint8_t vendor;   // 0xA8
};
Ids ids();

} // namespace touch
