#pragma once
#include "config.h"
#include <Arduino.h>

// Wi-Fi clip sync. A background task fetches manifest.json, downloads clips the card lacks, and
// queues deletions for clips the manifest no longer lists.
//
// Playback safety: the task never touches /videos. Downloads go to /sync/<name>.part, are
// checked against the manifest's SHA-256, and are then renamed to /sync/<name>. The play loop
// calls commitPending() between clips, when no clip file is open, to move finished downloads
// into /videos and apply deletions.
namespace clipsync {

struct Status {
  bool configured;
  bool wifiConnected;
  String ssid;
  String ip;
  String lastResult;   // outcome of the last sync attempt
  uint32_t lastOkMs;   // millis() of the last successful sync; 0 if none yet
  uint32_t downloaded; // clips downloaded since boot
  uint32_t deleted;    // clips deleted since boot
};

// Starts the task. Call once.
void begin();

// Hands the task the current settings. Call after every config load.
void configure(const Config &settings);

// Cleans up after a power cut: removes partial downloads and commits finished ones.
// Call after the card is mounted and before the first playlist scan.
void recoverAfterBoot();

// Asks for a sync as soon as possible.
void requestNow();

// Applies finished downloads and queued deletions. Call only when no clip file is open.
// Returns true when /videos changed.
bool commitPending();

Status status();

} // namespace clipsync
