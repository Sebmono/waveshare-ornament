#include "config.h"
#include "storage.h"
#include <unistd.h>

namespace config {

namespace {

const size_t kMaxConfigBytes = 16 * 1024;

void paths(char *path, char *tmp, size_t len) {
  snprintf(path, len, "%s/config.json", storage::kMount);
  snprintf(tmp, len, "%s/config.tmp", storage::kMount);
}

// Returns false when the file is missing; `doc` is then empty.
bool readDocument(JsonDocument &doc, String &error) {
  char path[64], tmp[64];
  paths(path, tmp, sizeof(path));
  FILE *file = fopen(path, "r");
  if (!file) {
    error = "no config.json, using defaults";
    return false;
  }
  char *text = (char *)malloc(kMaxConfigBytes);
  if (!text) {
    fclose(file);
    error = "config.json: out of memory";
    return false;
  }
  size_t len = fread(text, 1, kMaxConfigBytes - 1, file);
  fclose(file);
  DeserializationError parseError = deserializeJson(doc, text, len);
  free(text);
  if (parseError) {
    doc.clear();
    error = String("config.json: ") + parseError.c_str();
    return false;
  }
  return true;
}

} // namespace

bool load(Config &out, String &error) {
  JsonDocument doc;
  if (!readDocument(doc, error)) {
    return false;
  }
  out.brightness = constrain(doc["brightness"] | (int)out.brightness, 0, 255);
  out.defaultFps = constrain(doc["default_fps"] | (int)out.defaultFps, 1, 30);
  out.shuffle = doc["shuffle"] | out.shuffle;
  out.loopsPerClip = constrain(doc["loops_per_clip"] | (int)out.loopsPerClip, 1, 250);

  out.wifi.clear();
  for (JsonObject network : doc["wifi"].as<JsonArray>()) {
    const char *ssid = network["ssid"] | "";
    if (ssid[0]) {
      out.wifi.push_back({ssid, network["password"] | ""});
    }
  }
  JsonObject sync = doc["sync"];
  out.manifestUrl = sync["manifest_url"] | "";
  out.syncIntervalMinutes = constrain(sync["interval_minutes"] | (int)out.syncIntervalMinutes, 1, 1440);
  out.maxStorageGb = sync["max_storage_gb"] | out.maxStorageGb;
  return true;
}

bool update(const std::function<void(JsonDocument &)> &edit, String &error) {
  if (!storage::mounted()) {
    error = "no SD card";
    return false;
  }
  JsonDocument doc;
  String readError;
  readDocument(doc, readError); // a missing or broken file starts from empty
  edit(doc);

  char path[64], tmp[64];
  paths(path, tmp, sizeof(path));
  FILE *file = fopen(tmp, "w");
  if (!file) {
    error = "could not write config";
    return false;
  }
  String text;
  serializeJsonPretty(doc, text);
  bool ok = fwrite(text.c_str(), 1, text.length(), file) == text.length();
  ok = (fclose(file) == 0) && ok;
  if (!ok) {
    unlink(tmp);
    error = "could not write config";
    return false;
  }
  unlink(path); // FAT can't rename over an existing file
  if (rename(tmp, path) != 0) {
    error = "could not replace config.json";
    return false;
  }
  return true;
}

String describe() {
  JsonDocument doc;
  String error;
  if (!readDocument(doc, error)) {
    return error;
  }
  for (JsonObject network : doc["wifi"].as<JsonArray>()) {
    if (!network["password"].isNull()) {
      network["password"] = "********";
    }
  }
  String text;
  serializeJsonPretty(doc, text);
  return text;
}

} // namespace config
