// Video ornament: loops the MJPEG clips in /videos on the microSD card. Tap to skip a clip.
// With Wi-Fi configured, it also keeps /videos in step with a manifest on the network.
#include <Arduino.h>
#include <Arduino_GFX_Library.h>

#include "config.h"
#include "console.h"
#include "display.h"
#include "pins.h"
#include "player.h"
#include "storage.h"
#include "clipsync.h"
#include "touch.h"

namespace {

const uint32_t kStatsIntervalMs = 5000;
const uint32_t kRetryIntervalMs = 2000;
const uint32_t kBootScreenMs = 1500;
const uint32_t kTouchPollMs = 25;
// A card pushed in with the power on sometimes will not initialise until the chip restarts
// (seen once on the development unit). With no card there is nothing to play anyway, so the
// firmware restarts itself this often while it has none.
const uint32_t kNoCardRestartMs = 30000;
// Static text on an AMOLED should be dim.
const uint8_t kStatusBrightness = 90;
// This many clips failing in a row means the card is gone or unreadable, not one bad file.
const int kMaxConsecutiveFailures = 3;

enum class State {
  NoCard,  // waiting for a card that mounts
  NoClips, // card mounted, nothing in /videos yet (a sync may be filling it)
  Playing,
};

State state = State::NoCard;
Config settings;
storage::Playlist playlist;
size_t clipIndex = 0;
int consecutiveFailures = 0;
bool statsEnabled = true;
uint32_t lastStatsMs = 0;
uint32_t lastRetryMs = 0;
uint32_t noCardSinceMs = 0;
uint32_t lastTouchPollMs = 0;
State shownStatus = State::Playing; // which waiting screen is up, to avoid redrawing it

void printCentered(Arduino_GFX *gfx, const char *text, int16_t y, uint8_t size) {
  gfx->setTextSize(size);
  int16_t x1, y1;
  uint16_t w, h;
  gfx->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  gfx->setCursor((LCD_WIDTH - (int16_t)w) / 2, y);
  gfx->print(text);
}

// A text screen with a ring on the outermost pixels, so a wrong panel offset shows.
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

void loadConfig() {
  String error;
  settings = Config();
  if (!config::load(settings, error)) {
    Serial.println(error);
  }
  clipsync::configure(settings);
}

void startClip(size_t index) {
  char path[300];
  playlist.path(index, path, sizeof(path));
  uint8_t fps = player::fpsFromName(playlist.name(index));
  if (fps == 0) {
    fps = settings.defaultFps;
  }
  Serial.printf("play [%u/%u] %s @ %u fps, %u loops\n", (unsigned)(index + 1),
                (unsigned)playlist.size(), playlist.name(index), fps, settings.loopsPerClip);
  player::play(path, fps, settings.loopsPerClip);
}

void orderPlaylist() {
  if (settings.shuffle) {
    playlist.shuffle();
  } else {
    playlist.sortByName();
  }
}

// Rescans /videos and starts from the top. Returns false when there are no clips.
bool restartPlaylist(bool showBootScreen) {
  uint32_t scanStart = millis();
  size_t count = playlist.scan();
  Serial.printf("sd: %u clips, scan took %lu ms\n", (unsigned)count,
                (unsigned long)(millis() - scanStart));
  if (count == 0) {
    return false;
  }
  orderPlaylist();
  if (showBootScreen) {
    char detail[40];
    snprintf(detail, sizeof(detail), "%u clip%s", (unsigned)count, count == 1 ? "" : "s");
    showStatus("Ornament", detail);
    delay(kBootScreenMs);
  }
  display::setBrightness(settings.brightness);
  clipIndex = 0;
  consecutiveFailures = 0;
  startClip(clipIndex);
  return true;
}

void nextClip() {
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

void enter(State next) {
  if (next == State::NoCard && state != State::NoCard) {
    noCardSinceMs = millis();
  }
  state = next;
  lastRetryMs = millis();
  if (next == shownStatus) {
    return;
  }
  shownStatus = next;
  if (next == State::NoCard) {
    Serial.println("sd: no card, retrying every 2 s");
    showStatus("No SD card", "insert a card with /videos");
  } else if (next == State::NoClips) {
    Serial.println("sd: no clips in /videos yet");
    showStatus("No clips yet", "waiting for a sync");
  }
}

// Mounts the card and gets to whichever state fits what is on it.
void bringUp(bool showBootScreen) {
  if (!storage::mount()) {
    enter(State::NoCard);
    return;
  }
  Serial.printf("sd: %llu MB card\n", storage::cardBytes() / (1024ULL * 1024ULL));
  loadConfig();
  clipsync::recoverAfterBoot();
  if (restartPlaylist(showBootScreen)) {
    state = State::Playing;
    shownStatus = State::Playing;
  } else {
    enter(State::NoClips);
  }
}

void printStats() {
  player::Stats s = player::takeStats();
  Serial.printf(
      "fps %.1f of %.0f, dropped %u | read %.1f ms, decode %.1f ms, push %.1f ms | jpeg %u KB | heap %u, psram %u\n",
      s.fps, s.targetFps, (unsigned)s.dropped, s.readMs, s.decodeMs, s.pushMs,
      (unsigned)(s.frameBytes / 1024), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
}

} // namespace

namespace console {

void onConfigChanged() {
  loadConfig();
  if (state == State::Playing) {
    display::setBrightness(settings.brightness);
  }
}

void printAppStatus() {
  const char *names[] = {"no SD card", "no clips", "playing"};
  Serial.printf("state: %s, %u clips\n", names[(int)state], (unsigned)playlist.size());
  if (state == State::Playing) {
    Serial.printf("clip: %s\n", playlist.name(clipIndex));
  }
  Serial.printf("display: %s, touch: %s\n", display::driverName(),
                touch::ids().chipHigh == 0x64 ? "FT6146" : "FT3168");
}

void remountCard() {
  Serial.println("sd: remounting");
  player::stop();
  storage::unmount();
  enter(State::NoCard);
}

} // namespace console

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
    while (true) {
      delay(1000);
    }
  }
  clipsync::begin();
  bringUp(true);
  lastStatsMs = millis();
  Serial.println("type help for commands");
}

void loop() {
  console::poll();

  if (state == State::NoCard) {
    if (millis() - noCardSinceMs > kNoCardRestartMs) {
      Serial.println("sd: still no card, restarting");
      Serial.flush();
      ESP.restart();
    }
    if (millis() - lastRetryMs > kRetryIntervalMs) {
      bringUp(true);
    }
    delay(20);
    return;
  }
  if (state == State::NoClips) {
    // A sync may be downloading the first clips; pick them up as they land.
    if (millis() - lastRetryMs > kRetryIntervalMs) {
      lastRetryMs = millis();
      clipsync::commitPending();
      if (restartPlaylist(false)) {
        state = State::Playing;
        shownStatus = State::Playing;
      }
    }
    delay(20);
    return;
  }

  switch (player::service()) {
  case player::Result::Shown:
    consecutiveFailures = 0;
    break;
  case player::Result::Finished:
    // Between clips no clip file is open, so this is where synced changes are applied.
    if (clipsync::commitPending()) {
      if (!restartPlaylist(false)) {
        enter(State::NoClips);
      }
    } else {
      nextClip();
    }
    break;
  case player::Result::Failed:
    Serial.printf("clip failed: %s\n", playlist.name(clipIndex));
    if (++consecutiveFailures >= kMaxConsecutiveFailures) {
      Serial.println("sd: too many failures, remounting");
      storage::unmount();
      enter(State::NoCard);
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

  if (statsEnabled && millis() - lastStatsMs > kStatsIntervalMs) {
    lastStatsMs = millis();
    printStats();
  }
}
