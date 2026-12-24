#pragma once
#include <Arduino.h>

namespace storage {

// Mount point for the card. All paths in the firmware are POSIX paths under it.
extern const char *const kMount;
extern const char *const kVideoDir;

// Mounts the microSD card (1-bit SDMMC). Never formats. Safe to call again after a failure.
bool mount();
void unmount();
bool mounted();
uint64_t cardBytes();
uint64_t usedBytes();

// The set of clips in /videos, held as one PSRAM blob so thousands of names cost no internal RAM.
class Playlist {
public:
  // Rescans /videos for *.mjpeg, skipping dot-files (macOS writes "._name" companions on FAT).
  // Returns the number of clips found.
  size_t scan();
  size_t size() const { return count_; }
  const char *name(size_t index) const;
  // Writes the full path of clip `index` into `out`.
  void path(size_t index, char *out, size_t outLen) const;
  void sortByName();
  void shuffle();

private:
  char *pool_ = nullptr;
  size_t poolLen_ = 0;
  size_t poolCap_ = 0;
  uint32_t *offsets_ = nullptr;
  size_t count_ = 0;
  size_t countCap_ = 0;

  bool add(const char *name);
};

} // namespace storage
