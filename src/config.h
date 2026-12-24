#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <functional>
#include <vector>

struct WifiNetwork {
  String ssid;
  String password;
};

// Settings read from /config.json on the SD card. Every field has a default, so the file is
// optional. Secrets (Wi-Fi passwords) live only there, never in the firmware or the repo.
struct Config {
  uint8_t brightness = 200; // 0-255
  uint8_t defaultFps = 15;  // for clips whose file name carries no ".NNfps." tag
  bool shuffle = true;      // false plays in file-name order
  uint8_t loopsPerClip = 10; // times each clip repeats before the next one

  std::vector<WifiNetwork> wifi; // tried in order; 2.4 GHz only
  String manifestUrl;            // empty disables Wi-Fi sync
  uint16_t syncIntervalMinutes = 60;
  float maxStorageGb = 24; // clips past this total are left off the card
};

namespace config {

// Loads /config.json. Returns false (and leaves defaults) when the file is missing or invalid;
// `error` then says why.
bool load(Config &out, String &error);

// Reads /config.json (or starts empty), lets `edit` change it, and writes it back through a
// temp file so a power cut can't leave half a config.
bool update(const std::function<void(JsonDocument &)> &edit, String &error);

// The config as JSON text with passwords masked, for printing.
String describe();

} // namespace config
