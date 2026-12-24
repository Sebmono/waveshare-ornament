// Video ornament: loops the MJPEG clips in /videos on the microSD card. Tap to skip a clip.
#include <Arduino.h>
#include <Arduino_GFX_Library.h>

#include "config.h"
#include "display.h"
#include "pins.h"
#include "player.h"
#include "storage.h"
#include "touch.h"

namespace {

const uint32_t kStatsIntervalMs = 5000;
const uint32_t kRemountIntervalMs = 2000;
const uint32_t kBootScreenMs = 1500;
const uint32_t kTouchPollMs = 25;
// Static text on an AMOLED should be dim.
const uint8_t kStatusBrightness = 90;
// This many clips failing in a row means the card is gone or unreadable, not one bad file.
const int kMaxConsecutiveFailures = 3;

Config settings;
storage::Playlist playlist;
size_t clipIndex = 0;
int consecutiveFailures = 0;
bool playing = false;
uint32_t lastStatsMs = 0;
uint32_t lastMountAttemptMs = 0;
uint32_t lastTouchPollMs = 0;
bool cardMissingShown = false;

void printCentered(Arduino_GFX *gfx, const char *text, int16_t y, uint8_t size) {
  gfx->setTextSize(size);
  int16_t x1, y1;
  uint16_t w, h;
  gfx->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  gfx->setCursor((LCD_WIDTH - (int16_t)w) / 2, y);
  gfx->print(text);
}

// A text screen with the ring from the bring-up test pattern, so a wrong panel offset shows.
void showStatus(const char *headline, const char *detail) {
  Arduino_GFX *gfx = display::gfx();
  display::setBrightness(kStatusBrightness);
  gfx->fillScreen(0x0000);
  for (int r = 230; r <= 232; r++) {
    gfx->drawCircle(LCD_WIDTH / 2, LCD_HEIGHT / 2, r, 0x8410);
  }
  gfx->setTextColor(0xFFFF);
  printCentered(gfx, headline, 190, 3);
  gfx->setTextColor(0xBDF7);
  printCentered(gfx, detail, 250, 2);
  char chips[48];
  snprintf(chips, sizeof(chips), "%s / touch %s", display::driverName(),
           touch::ids().chipHigh == 0x64 ? "FT6146" : "FT3168");
  gfx->setTextColor(0x7BEF);
  printCentered(gfx, chips, 320, 2);
}

void startClip(size_t index) {
  char path[300];
  playlist.path(index, path, sizeof(path));
  uint8_t fps = player::fpsFromName(playlist.name(index));
  if (fps == 0) {
    fps = settings.defaultFps;
  }
  Serial.printf("play [%u/%u] %s @ %u fps\n", (unsigned)(index + 1), (unsigned)playlist.size(),
                playlist.name(index), fps);
  player::play(path, fps);
}

void nextClip() {
  if (playlist.size() == 0) {
    return;
  }
  clipIndex++;
  if (clipIndex >= playlist.size()) {
    clipIndex = 0;
    if (settings.shuffle && playlist.size() > 1) {
      // Reshuffle each pass, without repeating the clip that just played.
      char last[256];
      strlcpy(last, playlist.name(playlist.size() - 1), sizeof(last));
      do {
        playlist.shuffle();
      } while (strcmp(playlist.name(0), last) == 0);
    }
  }
  startClip(clipIndex);
}

// Mounts the card, loads the config, and starts the first clip. Returns false when there is
// nothing to play yet.
bool startPlayback() {
  if (!storage::mount()) {
    if (!cardMissingShown) {
      cardMissingShown = true;
      Serial.println("sd: no card, retrying every 2 s");
      showStatus("No SD card", "insert a card with /videos");
    }
    return false;
  }
  cardMissingShown = false;
  String configError;
  settings = Config();
  if (!config::load(settings, configError)) {
    Serial.println(configError);
  }

  uint32_t scanStart = millis();
  size_t count = playlist.scan();
  uint32_t scanMs = millis() - scanStart;
  // Free space is not reported here: FAT32 has to walk its whole allocation table to count it,
  // which takes several seconds on a 32 GB card.
  Serial.printf("sd: %llu MB card, %u clips, scan took %lu ms\n",
                storage::cardBytes() / (1024ULL * 1024ULL), (unsigned)count,
                (unsigned long)scanMs);
  if (count == 0) {
    showStatus("No clips", "put .mjpeg files in /videos");
    storage::unmount();
    return false;
  }
  if (settings.shuffle) {
    playlist.shuffle();
  } else {
    playlist.sortByName();
  }

  char detail[40];
  snprintf(detail, sizeof(detail), "%u clip%s", (unsigned)count, count == 1 ? "" : "s");
  showStatus("Ornament", detail);
  delay(kBootScreenMs);

  display::setBrightness(settings.brightness);
  clipIndex = 0;
  consecutiveFailures = 0;
  startClip(clipIndex);
  return true;
}

void printStats() {
  player::Stats s = player::takeStats();
  Serial.printf(
      "fps %.1f of %.0f, dropped %u | read %.1f ms, decode %.1f ms, push %.1f ms | jpeg %u KB | heap %u, psram %u\n",
      s.fps, s.targetFps, (unsigned)s.dropped, s.readMs, s.decodeMs, s.pushMs,
      (unsigned)(s.frameBytes / 1024),
      (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
}

} // namespace

void setup() {
  Serial.begin(115200);

  if (!display::begin()) {
    Serial.println("display: init failed");
  }
  bool touchOk = touch::begin();
  touch::Ids t = touch::ids();
  Serial.printf("display: %s, id 0x%02X (pull-up) 0x%02X (pull-down)\n", display::driverName(),
                display::idPullup(), display::idPulldown());
  Serial.printf("touch: ok=%d chip=0x%02X%02X\n", touchOk, t.chipHigh, t.chipLow);
  Serial.printf("cpu: %u MHz, psram %u KB\n", (unsigned)getCpuFrequencyMhz(),
                (unsigned)(ESP.getPsramSize() / 1024));

  if (!player::begin()) {
    Serial.println("player: out of memory");
    showStatus("Out of memory", "player buffers");
    return;
  }
  playing = startPlayback();
  lastMountAttemptMs = millis();
  lastStatsMs = millis();
}

void loop() {
  if (!playing) {
    if (millis() - lastMountAttemptMs > kRemountIntervalMs) {
      lastMountAttemptMs = millis();
      playing = startPlayback();
    }
    delay(20);
    return;
  }

  switch (player::service()) {
  case player::Result::Shown:
    consecutiveFailures = 0;
    break;
  case player::Result::Finished:
    nextClip();
    break;
  case player::Result::Failed:
    Serial.printf("clip failed: %s\n", playlist.name(clipIndex));
    if (++consecutiveFailures >= kMaxConsecutiveFailures) {
      Serial.println("sd: too many failures, remounting");
      storage::unmount();
      playing = false;
      lastMountAttemptMs = millis();
      showStatus("SD card error", "retrying");
      return;
    }
    nextClip();
    break;
  case player::Result::Idle:
    delay(1);
    break;
  }

  if (millis() - lastTouchPollMs >= kTouchPollMs) {
    lastTouchPollMs = millis();
    if (touch::tapped()) {
      Serial.println("tap: skip");
      nextClip();
    }
  }

  if (millis() - lastStatsMs > kStatsIntervalMs) {
    lastStatsMs = millis();
    printStats();
  }
}
