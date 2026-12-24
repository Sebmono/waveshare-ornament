#include "storage.h"
#include "pins.h"
#include <SD_MMC.h>
#include <dirent.h>
#include <esp_random.h>

namespace storage {

const char *const kMount = "/sdcard";
const char *const kVideoDir = "/sdcard/videos";

namespace {
bool isMounted = false;

bool endsWithIgnoreCase(const char *s, const char *suffix) {
  size_t n = strlen(s);
  size_t m = strlen(suffix);
  return n >= m && strcasecmp(s + n - m, suffix) == 0;
}
} // namespace

bool mount() {
  if (isMounted) {
    return true;
  }
  pinMode(PIN_SD_D3, INPUT_PULLUP);
  SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
  // Arguments: mount point, 1-bit bus, format_if_mount_failed = false, 40 MHz, max open files.
  isMounted = SD_MMC.begin(kMount, true, false, SDMMC_FREQ_HIGHSPEED, 8);
  if (!isMounted) {
    SD_MMC.end();
  }
  return isMounted;
}

void unmount() {
  if (isMounted) {
    SD_MMC.end();
    isMounted = false;
  }
}

bool mounted() { return isMounted; }
uint64_t cardBytes() { return isMounted ? SD_MMC.totalBytes() : 0; }
uint64_t usedBytes() { return isMounted ? SD_MMC.usedBytes() : 0; }

bool Playlist::add(const char *name) {
  size_t len = strlen(name) + 1;
  if (poolLen_ + len > poolCap_) {
    size_t cap = poolCap_ ? poolCap_ * 2 : 16 * 1024;
    while (cap < poolLen_ + len) {
      cap *= 2;
    }
    char *grown = (char *)ps_realloc(pool_, cap);
    if (!grown) {
      return false;
    }
    pool_ = grown;
    poolCap_ = cap;
  }
  if (count_ == countCap_) {
    size_t cap = countCap_ ? countCap_ * 2 : 256;
    uint32_t *grown = (uint32_t *)ps_realloc(offsets_, cap * sizeof(uint32_t));
    if (!grown) {
      return false;
    }
    offsets_ = grown;
    countCap_ = cap;
  }
  memcpy(pool_ + poolLen_, name, len);
  offsets_[count_++] = poolLen_;
  poolLen_ += len;
  return true;
}

size_t Playlist::scan() {
  count_ = 0;
  poolLen_ = 0;
  DIR *dir = opendir(kVideoDir);
  if (!dir) {
    return 0;
  }
  while (struct dirent *entry = readdir(dir)) {
    if (entry->d_type == DT_DIR || entry->d_name[0] == '.') {
      continue;
    }
    if (!endsWithIgnoreCase(entry->d_name, ".mjpeg")) {
      continue;
    }
    if (!add(entry->d_name)) {
      break;
    }
  }
  closedir(dir);
  return count_;
}

const char *Playlist::name(size_t index) const {
  return index < count_ ? pool_ + offsets_[index] : "";
}

void Playlist::path(size_t index, char *out, size_t outLen) const {
  snprintf(out, outLen, "%s/%s", kVideoDir, name(index));
}

void Playlist::sortByName() {
  if (count_ < 2) {
    return;
  }
  // The comparator needs the pool, and qsort has no context argument, so use a simple
  // shell sort. It runs once per scan.
  for (size_t gap = count_ / 2; gap > 0; gap /= 2) {
    for (size_t i = gap; i < count_; i++) {
      uint32_t held = offsets_[i];
      size_t j = i;
      while (j >= gap && strcasecmp(pool_ + offsets_[j - gap], pool_ + held) > 0) {
        offsets_[j] = offsets_[j - gap];
        j -= gap;
      }
      offsets_[j] = held;
    }
  }
}

void Playlist::shuffle() {
  for (size_t i = count_; i > 1; i--) {
    size_t j = esp_random() % i;
    uint32_t tmp = offsets_[i - 1];
    offsets_[i - 1] = offsets_[j];
    offsets_[j] = tmp;
  }
}

} // namespace storage
