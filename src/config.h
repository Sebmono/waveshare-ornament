#pragma once
#include <Arduino.h>

// Settings read from /config.json on the SD card. Every field has a default, so the file is
// optional. Secrets (Wi-Fi password) live only there, never in the firmware or the repo.
struct Config {
  uint8_t brightness = 200; // 0-255
  uint8_t defaultFps = 15;  // for clips whose file name carries no ".NNfps." tag
  bool shuffle = true;      // false plays in file-name order
};

namespace config {

// Loads /config.json. Returns false (and leaves defaults) when the file is missing or invalid;
// `error` then says why.
bool load(Config &out, String &error);

} // namespace config
