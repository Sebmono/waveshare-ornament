#pragma once
#include <Arduino.h>

class Arduino_GFX;

namespace display {

// Powers the panel, reads its ID to tell SH8601 from CO5300, and starts the matching driver.
bool begin();

// Raw answers to the 0xDA "read ID1" command, sampled with the data line pulled up and pulled
// down. A chip that answers gives the same byte both times; a floating line gives 0xFF / 0x00.
uint8_t idPullup();
uint8_t idPulldown();
bool isSh8601();
const char *driverName();

Arduino_GFX *gfx();
void setBrightness(uint8_t level);

// Pushes one full 466x466 frame of big-endian RGB565 pixels.
void pushFrame(uint16_t *be565);

} // namespace display
