#include "clipsync.h"
#include "storage.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <algorithm>
#include <atomic>
#include <dirent.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

const char *const kSyncDir = "/sdcard/sync";
const char *const kPartSuffix = ".part";
const uint32_t kFirstSyncDelayMs = 15000;
const uint32_t kRetryMs = 5 * 60 * 1000;
const uint32_t kWifiConnectTimeoutMs = 15000;
const uint32_t kHttpIdleTimeoutMs = 20000;
const size_t kMaxManifestBytes = 4 * 1024 * 1024;
const size_t kDownloadChunk = 16 * 1024;
const int kSupportedManifestVersion = 1;

// ArduinoJson allocator that keeps a large manifest out of internal RAM.
struct SpiRamAllocator : ArduinoJson::Allocator {
  void *allocate(size_t size) override { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM); }
  void deallocate(void *pointer) override { heap_caps_free(pointer); }
  void *reallocate(void *pointer, size_t size) override {
    return heap_caps_realloc(pointer, size, MALLOC_CAP_SPIRAM);
  }
};

SemaphoreHandle_t lock = nullptr;
TaskHandle_t taskHandle = nullptr;

// Guarded by `lock`.
std::vector<WifiNetwork> networks;
String manifestUrl;
uint32_t intervalMs = 60 * 60 * 1000;
uint64_t maxBytes = 24ULL * 1000 * 1000 * 1000;
std::vector<String> deleteQueue;
clipsync::Status state = {};

std::atomic<bool> pending{false};
std::atomic<bool> settingsChanged{false};

struct Guard {
  Guard() { xSemaphoreTake(lock, portMAX_DELAY); }
  ~Guard() { xSemaphoreGive(lock); }
};

void setResult(const String &text) {
  Serial.printf("sync: %s\n", text.c_str());
  Guard guard;
  state.lastResult = text;
}

bool endsWith(const char *text, const char *suffix) {
  size_t n = strlen(text);
  size_t m = strlen(suffix);
  return n >= m && strcasecmp(text + n - m, suffix) == 0;
}

// Clip names come from the network, so they are checked before being used in a path.
bool validName(const char *name) {
  size_t len = strlen(name);
  if (len < 7 || len > 200 || name[0] == '.' || !endsWith(name, ".mjpeg")) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    unsigned char c = name[i];
    if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
        c == '<' || c == '>' || c == '|') {
      return false;
    }
  }
  return true;
}

uint32_t hashName(const char *name) {
  uint32_t hash = 2166136261u; // FNV-1a, case-insensitive like FAT
  for (; *name; name++) {
    hash = (hash ^ (uint8_t)tolower((unsigned char)*name)) * 16777619u;
  }
  return hash;
}

long fileSize(const char *path) {
  struct stat info;
  return stat(path, &info) == 0 ? (long)info.st_size : -1;
}

String urlEncode(const char *text) {
  String out;
  for (; *text; text++) {
    unsigned char c = *text;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", c);
      out += buf;
    }
  }
  return out;
}

bool connectWifi(const std::vector<WifiNetwork> &known) {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  for (const WifiNetwork &network : known) {
    Serial.printf("sync: joining %s\n", network.ssid.c_str());
    WiFi.disconnect();
    WiFi.begin(network.ssid.c_str(), network.password.c_str());
    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < kWifiConnectTimeoutMs) {
      vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (WiFi.status() == WL_CONNECTED) {
      configTime(0, 0, "pool.ntp.org", "time.google.com");
      Guard guard;
      state.wifiConnected = true;
      state.ssid = network.ssid;
      state.ip = WiFi.localIP().toString();
      return true;
    }
  }
  Guard guard;
  state.wifiConnected = false;
  return false;
}

// GETs `url` and hands the body to `sink` in chunks. Returns false on any HTTP or network error.
template <typename Sink> bool httpGet(const String &url, size_t maxBytes, Sink sink) {
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(kHttpIdleTimeoutMs);
  if (!http.begin(url)) {
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("sync: HTTP %d for %s\n", code, url.c_str());
    http.end();
    return false;
  }
  int length = http.getSize(); // -1 when the server sends no Content-Length
  if (length > 0 && (size_t)length > maxBytes) {
    http.end();
    return false;
  }
  NetworkClient *stream = http.getStreamPtr();
  uint8_t *chunk = (uint8_t *)heap_caps_malloc(kDownloadChunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!chunk) {
    http.end();
    return false;
  }
  size_t total = 0;
  bool ok = true;
  uint32_t lastData = millis();
  while (length < 0 || total < (size_t)length) {
    int available = stream->available();
    if (available > 0) {
      int got = stream->read(chunk, min((size_t)available, kDownloadChunk));
      if (got <= 0) {
        ok = false;
        break;
      }
      total += got;
      if (total > maxBytes || !sink(chunk, (size_t)got)) {
        ok = false;
        break;
      }
      lastData = millis();
    } else if (!stream->connected()) {
      ok = (length < 0); // without a length, the close is the end of the body
      break;
    } else if (millis() - lastData > kHttpIdleTimeoutMs) {
      ok = false;
      break;
    } else {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
  free(chunk);
  http.end();
  return ok && (length < 0 || total == (size_t)length);
}

// Downloads one clip to /sync/<name>.part, verifies it, and renames it to /sync/<name>.
bool downloadClip(const String &baseUrl, const char *name, uint32_t size, const char *sha256Hex) {
  char partPath[320], donePath[320];
  snprintf(donePath, sizeof(donePath), "%s/%s", kSyncDir, name);
  snprintf(partPath, sizeof(partPath), "%s/%s%s", kSyncDir, name, kPartSuffix);

  int fd = open(partPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    return false;
  }
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
  size_t written = 0;
  bool ok = httpGet(baseUrl + "videos/" + urlEncode(name), (size_t)size,
                    [&](const uint8_t *data, size_t len) {
                      if (write(fd, data, len) != (ssize_t)len) {
                        return false; // card full or write error
                      }
                      mbedtls_sha256_update(&sha, data, len);
                      written += len;
                      return true;
                    });
  uint8_t digest[32];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
  ok = (close(fd) == 0) && ok && written == size;

  if (ok) {
    char hex[65];
    for (int i = 0; i < 32; i++) {
      snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    ok = strcasecmp(hex, sha256Hex) == 0;
    if (!ok) {
      Serial.printf("sync: hash mismatch for %s\n", name);
    }
  }
  if (!ok) {
    unlink(partPath);
    return false;
  }
  unlink(donePath);
  return rename(partPath, donePath) == 0;
}

// One full sync pass. Returns true when the card matches the manifest (or will after commit).
bool runSync() {
  std::vector<WifiNetwork> known;
  String url;
  uint64_t cap;
  {
    Guard guard;
    known = networks;
    url = manifestUrl;
    cap = maxBytes;
    state.configured = !known.empty() && url.length() > 0;
  }
  if (known.empty()) {
    setResult("no Wi-Fi network configured");
    return false;
  }
  if (url.length() == 0) {
    setResult("no manifest URL configured");
    return false;
  }
  if (!storage::mounted()) {
    setResult("no SD card");
    return false;
  }
  if (!connectWifi(known)) {
    setResult("could not join Wi-Fi");
    return false;
  }

  // Fetch and parse the manifest.
  uint8_t *body = (uint8_t *)heap_caps_malloc(kMaxManifestBytes, MALLOC_CAP_SPIRAM);
  if (!body) {
    setResult("out of memory");
    return false;
  }
  size_t bodyLen = 0;
  bool fetched = httpGet(url, kMaxManifestBytes, [&](const uint8_t *data, size_t len) {
    memcpy(body + bodyLen, data, len);
    bodyLen += len;
    return true;
  });
  if (!fetched) {
    free(body);
    setResult("could not fetch the manifest");
    return false;
  }
  SpiRamAllocator allocator;
  JsonDocument doc(&allocator);
  DeserializationError parseError = deserializeJson(doc, (const char *)body, bodyLen);
  free(body);
  if (parseError) {
    setResult(String("bad manifest: ") + parseError.c_str());
    return false;
  }
  JsonArray clips = doc["clips"].as<JsonArray>();
  if ((doc["version"] | 0) != kSupportedManifestVersion || clips.isNull()) {
    setResult("bad manifest: unsupported format");
    return false;
  }
  // An empty manifest would wipe the card, so it is treated as a mistake.
  if (clips.size() == 0) {
    setResult("manifest lists no clips; leaving the card alone");
    return false;
  }

  String baseUrl = url.substring(0, url.lastIndexOf('/') + 1);
  mkdir(kSyncDir, 0755);

  // Download what is missing, in manifest order, up to the storage cap.
  std::vector<uint32_t> wanted;
  wanted.reserve(clips.size());
  uint64_t total = 0;
  uint32_t fetchedCount = 0;
  uint32_t failedCount = 0;
  uint32_t skippedForSpace = 0;
  for (JsonObject clip : clips) {
    if (settingsChanged.load()) {
      break; // start over with the new settings
    }
    const char *name = clip["name"] | "";
    uint32_t size = clip["size"] | 0u;
    const char *sha = clip["sha256"] | "";
    if (!validName(name) || size == 0 || strlen(sha) != 64) {
      failedCount++;
      continue;
    }
    if (total + size > cap) {
      skippedForSpace++;
      continue;
    }
    total += size;
    wanted.push_back(hashName(name));

    char path[320];
    snprintf(path, sizeof(path), "%s/%s", storage::kVideoDir, name);
    if (fileSize(path) == (long)size) {
      continue; // already on the card
    }
    snprintf(path, sizeof(path), "%s/%s", kSyncDir, name);
    if (fileSize(path) == (long)size) {
      continue; // downloaded, waiting for the play loop to commit it
    }
    Serial.printf("sync: downloading %s (%u KB)\n", name, (unsigned)(size / 1024));
    uint32_t start = millis();
    if (downloadClip(baseUrl, name, size, sha)) {
      fetchedCount++;
      pending.store(true);
      Serial.printf("sync: got %s in %.1f s\n", name, (millis() - start) / 1000.0f);
      Guard guard;
      state.downloaded++;
    } else {
      failedCount++;
      Serial.printf("sync: failed %s\n", name);
    }
  }
  if (settingsChanged.load()) {
    return false;
  }

  // Queue deletions for clips the manifest no longer lists. If any download failed, the
  // manifest could not be fully applied, so nothing is removed this round.
  uint32_t removals = 0;
  if (failedCount == 0) {
    std::sort(wanted.begin(), wanted.end());
    std::vector<String> removeNow;
    if (DIR *dir = opendir(storage::kVideoDir)) {
      while (struct dirent *entry = readdir(dir)) {
        if (entry->d_type == DT_DIR || entry->d_name[0] == '.' ||
            !endsWith(entry->d_name, ".mjpeg")) {
          continue;
        }
        if (!std::binary_search(wanted.begin(), wanted.end(), hashName(entry->d_name))) {
          removeNow.push_back(entry->d_name);
        }
      }
      closedir(dir);
    }
    removals = removeNow.size();
    Guard guard;
    deleteQueue = removeNow;
    if (removals > 0) {
      pending.store(true);
    }
  }

  char summary[160];
  snprintf(summary, sizeof(summary),
           "%u in manifest, %u downloaded, %u to delete, %u failed, %u over the storage cap",
           (unsigned)clips.size(), (unsigned)fetchedCount, (unsigned)removals,
           (unsigned)failedCount, (unsigned)skippedForSpace);
  setResult(summary);
  if (failedCount == 0) {
    Guard guard;
    state.lastOkMs = millis();
  }
  return failedCount == 0;
}

void syncTask(void *) {
  uint32_t nextRunMs = millis() + kFirstSyncDelayMs;
  for (;;) {
    bool asked = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) > 0;
    if (!asked && (int32_t)(millis() - nextRunMs) < 0) {
      continue;
    }
    settingsChanged.store(false);
    bool ok = runSync();
    uint32_t interval;
    {
      Guard guard;
      interval = intervalMs;
      state.wifiConnected = WiFi.status() == WL_CONNECTED;
    }
    nextRunMs = millis() + (ok ? interval : min(interval, kRetryMs));
  }
}

} // namespace

namespace clipsync {

void begin() {
  lock = xSemaphoreCreateMutex();
  // Core 1 at the play loop's priority: the task mostly waits on the network and the card.
  xTaskCreatePinnedToCore(syncTask, "sync", 12288, nullptr, 1, &taskHandle, 1);
}

void configure(const Config &settings) {
  Guard guard;
  networks = settings.wifi;
  manifestUrl = settings.manifestUrl;
  intervalMs = (uint32_t)settings.syncIntervalMinutes * 60UL * 1000UL;
  maxBytes = (uint64_t)(settings.maxStorageGb * 1000.0 * 1000.0 * 1000.0);
  state.configured = !networks.empty() && manifestUrl.length() > 0;
  settingsChanged.store(true);
}

void recoverAfterBoot() {
  if (DIR *dir = opendir(kSyncDir)) {
    while (struct dirent *entry = readdir(dir)) {
      if (endsWith(entry->d_name, kPartSuffix)) {
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", kSyncDir, entry->d_name);
        unlink(path);
      } else if (validName(entry->d_name)) {
        pending.store(true);
      }
    }
    closedir(dir);
  }
  commitPending();
}

void requestNow() {
  if (taskHandle) {
    xTaskNotifyGive(taskHandle);
  }
}

bool commitPending() {
  if (!pending.exchange(false)) {
    return false;
  }
  bool changed = false;

  // Finished downloads: /sync/<name> -> /videos/<name>.
  mkdir(storage::kVideoDir, 0755);
  std::vector<String> staged;
  if (DIR *dir = opendir(kSyncDir)) {
    while (struct dirent *entry = readdir(dir)) {
      if (validName(entry->d_name)) {
        staged.push_back(entry->d_name);
      }
    }
    closedir(dir);
  }
  for (const String &name : staged) {
    char from[320], to[320];
    snprintf(from, sizeof(from), "%s/%s", kSyncDir, name.c_str());
    snprintf(to, sizeof(to), "%s/%s", storage::kVideoDir, name.c_str());
    unlink(to); // FAT can't rename over an existing file
    if (rename(from, to) == 0) {
      changed = true;
    }
  }

  std::vector<String> removals;
  {
    Guard guard;
    removals.swap(deleteQueue);
  }
  for (const String &name : removals) {
    char path[320];
    snprintf(path, sizeof(path), "%s/%s", storage::kVideoDir, name.c_str());
    if (unlink(path) == 0) {
      changed = true;
      Serial.printf("sync: removed %s\n", name.c_str());
      Guard guard;
      state.deleted++;
    }
  }
  return changed;
}

Status status() {
  Guard guard;
  return state;
}

} // namespace clipsync
