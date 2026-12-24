#pragma once
#include <Arduino.h>

// MJPEG playback. A decoder task on core 0 reads and decodes frames into PSRAM; the caller's
// task (the Arduino loop, core 1) pushes them to the panel. The two stages overlap, so the
// frame rate is set by the slower stage rather than their sum.
namespace player {

struct Stats {
  uint32_t frames;   // frames shown in the window
  float fps;         // measured over the window
  float targetFps;   // of the current clip
  float readMs;      // average SD read per frame
  float decodeMs;    // average JPEG decode per frame
  float pushMs;      // average panel push per frame
  uint32_t frameBytes; // average JPEG size
};

// Allocates buffers and starts the decoder task. Call once, after the display is up.
bool begin();

// Starts playing `path` at `fps`. Any clip in progress is abandoned.
void play(const char *path, uint8_t fps);

enum class Result {
  Idle,     // nothing was due yet
  Shown,    // a frame was pushed
  Finished, // the clip reached its end
  Failed,   // the clip could not be opened or decoded
};

// Shows the next frame if one is ready and due. Call it from loop() as often as possible.
Result service();

// Returns stats for the time since the last call and resets the window.
Stats takeStats();

// Parses the ".NNfps." tag the converter puts in file names. Returns 0 when there is none.
uint8_t fpsFromName(const char *name);

} // namespace player
