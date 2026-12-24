#include "config.h"
#include "storage.h"
#include <ArduinoJson.h>

namespace config {

bool load(Config &out, String &error) {
  char path[64];
  snprintf(path, sizeof(path), "%s/config.json", storage::kMount);
  FILE *file = fopen(path, "r");
  if (!file) {
    error = "no config.json, using defaults";
    return false;
  }
  char text[4096];
  size_t len = fread(text, 1, sizeof(text) - 1, file);
  fclose(file);
  text[len] = '\0';

  JsonDocument doc;
  DeserializationError parseError = deserializeJson(doc, text, len);
  if (parseError) {
    error = String("config.json: ") + parseError.c_str();
    return false;
  }
  out.brightness = constrain(doc["brightness"] | (int)out.brightness, 0, 255);
  out.defaultFps = constrain(doc["default_fps"] | (int)out.defaultFps, 1, 30);
  out.shuffle = doc["shuffle"] | out.shuffle;
  return true;
}

} // namespace config
