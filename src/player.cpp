#include "player.h"
#include "display.h"
#include "pins.h"

#include <Arduino_GFX_Library.h>
#include <JPEGDEC.h>
#include <atomic>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <unistd.h>

// Three stages, each on its own task, joined by queues:
//
//   reader (core 1)   reads the file and splits it into JPEG frames, a few frames ahead
//   decoder (core 0)  decodes each JPEG into an RGB565 frame buffer
//   display (core 1)  the caller of service(): pushes frames to the panel on schedule
//
// SD reads mostly wait on the card, so reading ahead overlaps them with decoding. Every item
// carries the generation of the clip it belongs to; play() bumps the generation, and each stage
// discards items from an older one.

namespace {

// Largest single JPEG frame accepted.
const size_t kSlotBytes = 256 * 1024;
// JPEG slots: one being filled by the reader, the rest queued for the decoder.
const int kSlots = 4;
// The SDMMC driver only does multi-sector DMA reads into internal RAM. Reads go into this
// internal chunk and are then copied to a PSRAM slot.
const size_t kReadChunk = 32 * 1024;
const int kFrameBuffers = 2;
// When decoding can't keep up, frames are dropped to hold real-time speed, but never more than
// this many in a row.
const int kMaxConsecutiveDrops = 3;

struct Packet {
  uint8_t *data; // one complete JPEG; null for an end marker
  uint32_t length;
  uint32_t generation;
  uint32_t index; // frame number within the clip
  uint8_t fps;
  bool endOfClip;
  bool failed;
};

struct Frame {
  uint16_t *pixels; // big-endian RGB565, width * height; null for an end marker
  uint16_t width;
  uint16_t height;
  uint32_t generation;
  uint32_t index;
  uint8_t fps;
  bool endOfClip;
  bool failed;
};

struct Command {
  char path[300];
  uint8_t fps;
  uint8_t loops;
  uint32_t generation;
};

struct DrawTarget {
  uint16_t *pixels;
  int width;
  int height;
};

QueueHandle_t slotFreeQueue = nullptr;  // idle JPEG slots
QueueHandle_t packetQueue = nullptr;    // reader -> decoder
QueueHandle_t frameFreeQueue = nullptr; // idle frame buffers
QueueHandle_t frameQueue = nullptr;     // decoder -> display
SemaphoreHandle_t commandMutex = nullptr;
TaskHandle_t readerHandle = nullptr;
Command command = {};
std::atomic<uint32_t> latestGeneration{0};

portMUX_TYPE statsLock = portMUX_INITIALIZER_UNLOCKED;
uint64_t statReadUs = 0;
uint64_t statDecodeUs = 0;
uint64_t statBytes = 0;
uint32_t statDecoded = 0;
uint32_t statDropped = 0;
uint64_t statPushUs = 0;
uint32_t statShown = 0;
uint32_t statWindowStartMs = 0;
float currentFps = 15;

JPEGDEC jpeg;
uint8_t *readChunk = nullptr;

// Display state.
Frame pending = {};
bool havePending = false;
uint32_t shownGeneration = 0;
uint32_t clipStartUs = 0;
uint16_t lastWidth = 0;
uint16_t lastHeight = 0;

bool current(uint32_t generation) { return latestGeneration.load() == generation; }

// Finds the end of the JPEG at the start of `data`. `scanPos` carries the search position
// between calls and must start at 0 for each new frame.
// Returns the JPEG's length, 0 when more data is needed, or -1 when the data is not a JPEG.
int findFrameEnd(const uint8_t *data, size_t length, size_t *scanPos) {
  if (length < 4) {
    return 0;
  }
  if (data[0] != 0xFF || data[1] != 0xD8) {
    return -1;
  }
  if (*scanPos == 0) {
    // Walk the header segments by length up to start-of-scan. Table segments can contain any
    // byte pair, so the end marker is only searched for inside the entropy-coded data.
    size_t pos = 2;
    for (;;) {
      if (pos + 4 > length) {
        return 0;
      }
      if (data[pos] != 0xFF) {
        return -1;
      }
      uint8_t marker = data[pos + 1];
      if (marker == 0xFF) {
        pos++;
        continue;
      }
      size_t segment = ((size_t)data[pos + 2] << 8) | data[pos + 3];
      if (segment < 2) {
        return -1;
      }
      if (marker == 0xDA) {
        if (pos + 2 + segment > length) {
          return 0;
        }
        *scanPos = pos + 2 + segment;
        break;
      }
      pos += 2 + segment;
    }
  }
  const uint8_t *end = data + length;
  const uint8_t *p = data + *scanPos;
  while (p < end) {
    p = (const uint8_t *)memchr(p, 0xFF, end - p);
    if (!p) {
      break;
    }
    if (p + 1 >= end) {
      *scanPos = p - data;
      return 0;
    }
    if (p[1] == 0xD9) {
      return (int)(p - data) + 2;
    }
    // 0xFF00 is a stuffed data byte and 0xFFD0-D7 are restart markers; keep going.
    p += (p[1] == 0xFF) ? 1 : 2;
  }
  *scanPos = length;
  return 0;
}

// Queue sends that give up when a newer clip has been requested.
bool sendPacket(const Packet &packet) {
  while (xQueueSend(packetQueue, &packet, pdMS_TO_TICKS(20)) != pdTRUE) {
    if (!current(packet.generation)) {
      return false;
    }
  }
  return true;
}

bool sendFrame(const Frame &frame) {
  while (xQueueSend(frameQueue, &frame, pdMS_TO_TICKS(20)) != pdTRUE) {
    if (!current(frame.generation)) {
      return false;
    }
  }
  return true;
}

void readerTask(void *) {
  uint32_t generation = 0;
  uint8_t fps = 15;
  uint8_t loopsLeft = 1;
  int fd = -1;
  bool active = false;
  bool eof = false;
  uint8_t *slot = nullptr;
  size_t slotLen = 0;
  size_t scanPos = 0;
  int foundLength = 0;
  uint32_t index = 0;

  auto endClip = [&](bool failed) {
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
    active = false;
    Packet marker = {nullptr, 0, generation, index, fps, true, failed};
    sendPacket(marker);
  };

  for (;;) {
    if (!active) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
    if (!current(generation)) {
      Command next;
      xSemaphoreTake(commandMutex, portMAX_DELAY);
      next = command;
      xSemaphoreGive(commandMutex);
      if (fd >= 0) {
        close(fd);
      }
      generation = next.generation;
      fps = next.fps;
      loopsLeft = next.loops;
      slotLen = 0;
      scanPos = 0;
      foundLength = 0;
      index = 0;
      eof = false;
      fd = open(next.path, O_RDONLY);
      active = true;
      if (fd < 0) {
        endClip(true);
        continue;
      }
    }
    if (!active) {
      continue;
    }
    if (!slot) {
      if (xQueueReceive(slotFreeQueue, &slot, pdMS_TO_TICKS(20)) != pdTRUE) {
        continue;
      }
      slotLen = 0;
      scanPos = 0;
    }

    if (foundLength == 0) {
      int found = findFrameEnd(slot, slotLen, &scanPos);
      if (found < 0) {
        endClip(true);
        continue;
      }
      if (found == 0) {
        if (eof) {
          // Trailing bytes without an end marker are a truncated last frame; drop them.
          if (index > 0 && loopsLeft > 1 && lseek(fd, 0, SEEK_SET) == 0) {
            // Loop: rewind and keep the frame numbering going, so the repeat follows the
            // last frame on schedule with no gap.
            loopsLeft--;
            eof = false;
            slotLen = 0;
            scanPos = 0;
            continue;
          }
          endClip(index == 0);
          continue;
        }
        if (slotLen + kReadChunk > kSlotBytes) {
          endClip(true); // a frame larger than a slot
          continue;
        }
        uint32_t start = micros();
        ssize_t got = read(fd, readChunk, kReadChunk);
        if (got <= 0) {
          eof = true;
        } else {
          memcpy(slot + slotLen, readChunk, got);
          slotLen += got;
        }
        uint32_t took = micros() - start;
        portENTER_CRITICAL(&statsLock);
        statReadUs += took;
        portEXIT_CRITICAL(&statsLock);
        continue;
      }
      foundLength = found;
    }

    // The bytes after this frame start the next one, so they move to a fresh slot before this
    // slot is handed to the decoder.
    uint8_t *nextSlot = nullptr;
    if (xQueueReceive(slotFreeQueue, &nextSlot, pdMS_TO_TICKS(20)) != pdTRUE) {
      continue;
    }
    size_t tail = slotLen - foundLength;
    memcpy(nextSlot, slot + foundLength, tail);
    Packet packet = {slot, (uint32_t)foundLength, generation, index++, fps, false, false};
    slot = nextSlot;
    slotLen = tail;
    scanPos = 0;
    foundLength = 0;
    if (!sendPacket(packet)) {
      xQueueSend(slotFreeQueue, &packet.data, 0);
    }
  }
}

int drawCallback(JPEGDRAW *draw) {
  DrawTarget *target = (DrawTarget *)draw->pUser;
  int width = min(draw->iWidthUsed, draw->iWidth);
  if (draw->x + width > target->width) {
    width = target->width - draw->x;
  }
  if (width <= 0) {
    return 1;
  }
  for (int row = 0; row < draw->iHeight; row++) {
    int y = draw->y + row;
    if (y >= target->height) {
      break;
    }
    memcpy(target->pixels + (size_t)y * target->width + draw->x,
           draw->pPixels + (size_t)row * draw->iWidth, (size_t)width * 2);
  }
  return 1;
}

bool decodeJpeg(uint8_t *data, size_t length, uint16_t *pixels, uint16_t *width,
                uint16_t *height) {
  if (!jpeg.openRAM(data, (int)length, drawCallback)) {
    return false;
  }
  int w = jpeg.getWidth();
  int h = jpeg.getHeight();
  if (w < 1 || h < 1 || w > LCD_WIDTH || h > LCD_HEIGHT) {
    jpeg.close();
    return false;
  }
  jpeg.setPixelType(RGB565_BIG_ENDIAN);
  DrawTarget target = {pixels, w, h};
  if (w % 16 == 0 && h % 16 == 0) {
    // Whole MCUs only: the decoder can write straight into the frame buffer.
    jpeg.setFramebuffer(pixels);
  } else {
    // A partial MCU at the right or bottom edge would overrun a frame-width buffer, so take
    // the decoder's strips and clip them.
    jpeg.setUserPointer(&target);
  }
  bool ok = jpeg.decode(0, 0, 0) == 1;
  jpeg.close();
  *width = w;
  *height = h;
  return ok;
}

void decoderTask(void *) {
  uint32_t clipGeneration = 0;
  uint32_t clipStart = 0;
  int consecutiveDrops = 0;

  for (;;) {
    Packet packet;
    if (xQueueReceive(packetQueue, &packet, portMAX_DELAY) != pdTRUE) {
      continue;
    }
    auto releaseSlot = [&]() {
      if (packet.data) {
        xQueueSend(slotFreeQueue, &packet.data, 0);
      }
    };
    if (!current(packet.generation)) {
      releaseSlot();
      continue;
    }
    if (packet.endOfClip) {
      Frame marker = {nullptr, 0, 0, packet.generation, packet.index, packet.fps, true,
                      packet.failed};
      sendFrame(marker);
      continue;
    }

    if (packet.generation != clipGeneration || packet.index == 0) {
      clipGeneration = packet.generation;
      clipStart = micros();
      consecutiveDrops = 0;
    } else {
      // Frame n is due n periods after the first. A decode that starts after frame n+1 is due
      // would only put a stale picture up late, so skip it and catch up instead.
      uint32_t period = 1000000UL / packet.fps;
      uint32_t elapsed = micros() - clipStart;
      if (elapsed > (uint64_t)(packet.index + 1) * period &&
          consecutiveDrops < kMaxConsecutiveDrops) {
        consecutiveDrops++;
        releaseSlot();
        portENTER_CRITICAL(&statsLock);
        statDropped++;
        portEXIT_CRITICAL(&statsLock);
        continue;
      }
    }
    consecutiveDrops = 0;

    uint16_t *pixels = nullptr;
    while (xQueueReceive(frameFreeQueue, &pixels, pdMS_TO_TICKS(20)) != pdTRUE) {
      if (!current(packet.generation)) {
        break;
      }
    }
    if (!pixels) {
      releaseSlot();
      continue;
    }

    Frame frame = {pixels, 0, 0, packet.generation, packet.index, packet.fps, false, false};
    uint32_t start = micros();
    bool ok = decodeJpeg(packet.data, packet.length, pixels, &frame.width, &frame.height);
    uint32_t took = micros() - start;
    releaseSlot();
    portENTER_CRITICAL(&statsLock);
    statDecodeUs += took;
    statBytes += packet.length;
    statDecoded++;
    portEXIT_CRITICAL(&statsLock);

    if (!ok) {
      // One bad frame ends the clip; the play loop moves on to the next one.
      xQueueSend(frameFreeQueue, &pixels, 0);
      Frame marker = {nullptr, 0, 0, packet.generation, packet.index, packet.fps, true, true};
      sendFrame(marker);
      continue;
    }
    if (!sendFrame(frame)) {
      xQueueSend(frameFreeQueue, &pixels, 0);
    }
    // When decoding is the bottleneck this task never blocks. Sleep one tick per frame so the
    // idle task on this core runs and the task watchdog stays fed.
    vTaskDelay(1);
  }
}

void releasePending() {
  if (pending.pixels) {
    xQueueSend(frameFreeQueue, &pending.pixels, 0);
  }
  havePending = false;
}

} // namespace

namespace player {

bool begin() {
  slotFreeQueue = xQueueCreate(kSlots, sizeof(uint8_t *));
  packetQueue = xQueueCreate(kSlots + 2, sizeof(Packet));
  frameFreeQueue = xQueueCreate(kFrameBuffers, sizeof(uint16_t *));
  frameQueue = xQueueCreate(kFrameBuffers + 2, sizeof(Frame));
  commandMutex = xSemaphoreCreateMutex();
  readChunk = (uint8_t *)heap_caps_malloc(kReadChunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!slotFreeQueue || !packetQueue || !frameFreeQueue || !frameQueue || !commandMutex ||
      !readChunk) {
    return false;
  }
  for (int i = 0; i < kSlots; i++) {
    uint8_t *slot = (uint8_t *)ps_malloc(kSlotBytes);
    if (!slot) {
      return false;
    }
    xQueueSend(slotFreeQueue, &slot, 0);
  }
  for (int i = 0; i < kFrameBuffers; i++) {
    uint16_t *pixels = (uint16_t *)heap_caps_aligned_alloc(
        16, (size_t)LCD_WIDTH * LCD_HEIGHT * 2, MALLOC_CAP_SPIRAM);
    if (!pixels) {
      return false;
    }
    xQueueSend(frameFreeQueue, &pixels, 0);
  }
  statWindowStartMs = millis();
  // The decoder gets core 0 to itself. The reader shares core 1 with the panel push; it needs
  // little CPU and runs at a higher priority so reads restart promptly.
  if (xTaskCreatePinnedToCore(decoderTask, "decoder", 8192, nullptr, 2, nullptr, 0) != pdPASS) {
    return false;
  }
  return xTaskCreatePinnedToCore(readerTask, "reader", 6144, nullptr, 3, &readerHandle, 1) ==
         pdPASS;
}

void play(const char *path, uint8_t fps, uint8_t loops) {
  fps = constrain(fps, 1, 60);
  xSemaphoreTake(commandMutex, portMAX_DELAY);
  strlcpy(command.path, path, sizeof(command.path));
  command.fps = fps;
  command.loops = loops < 1 ? 1 : loops;
  command.generation = latestGeneration.load() + 1;
  latestGeneration.store(command.generation);
  xSemaphoreGive(commandMutex);
  currentFps = fps;
  xTaskNotifyGive(readerHandle);
}

void stop() {
  // An empty path fails to open, which makes the reader close its file and go idle.
  play("", 1, 1);
  uint32_t start = millis();
  Frame frame;
  while (millis() - start < 500) {
    if (xQueueReceive(frameQueue, &frame, pdMS_TO_TICKS(20)) == pdTRUE) {
      bool done = frame.endOfClip && current(frame.generation);
      if (frame.pixels) {
        xQueueSend(frameFreeQueue, &frame.pixels, 0);
      }
      if (done) {
        break;
      }
    }
  }
  if (havePending) {
    releasePending();
  }
}

Result service() {
  if (!havePending) {
    if (xQueueReceive(frameQueue, &pending, 0) != pdTRUE) {
      return Result::Idle;
    }
    havePending = true;
  }
  if (!current(pending.generation)) {
    releasePending(); // left over from a clip that was skipped
    return Result::Idle;
  }
  if (pending.endOfClip) {
    havePending = false;
    return pending.failed ? Result::Failed : Result::Finished;
  }

  uint32_t period = 1000000UL / pending.fps;
  uint32_t now = micros();
  if (pending.generation != shownGeneration) {
    shownGeneration = pending.generation;
    clipStartUs = now - pending.index * period;
  }
  uint32_t due = clipStartUs + pending.index * period;
  if ((int32_t)(now - due) < 0) {
    return Result::Idle;
  }

  Arduino_GFX *gfx = display::gfx();
  if (pending.width != lastWidth || pending.height != lastHeight) {
    gfx->fillScreen(0x0000); // clear the border left by a clip of a different size
    lastWidth = pending.width;
    lastHeight = pending.height;
  }
  // The panel needs even window origins.
  int16_t x = ((LCD_WIDTH - pending.width) / 2) & ~1;
  int16_t y = ((LCD_HEIGHT - pending.height) / 2) & ~1;
  uint32_t start = micros();
  gfx->draw16bitBeRGBBitmap(x, y, pending.pixels, pending.width, pending.height);
  uint32_t took = micros() - start;

  portENTER_CRITICAL(&statsLock);
  statPushUs += took;
  statShown++;
  portEXIT_CRITICAL(&statsLock);

  releasePending();
  return Result::Shown;
}

Stats takeStats() {
  portENTER_CRITICAL(&statsLock);
  uint64_t readUs = statReadUs, decodeUs = statDecodeUs, bytes = statBytes, pushUs = statPushUs;
  uint32_t decoded = statDecoded, shown = statShown, dropped = statDropped;
  statReadUs = statDecodeUs = statBytes = statPushUs = 0;
  statDecoded = statShown = statDropped = 0;
  portEXIT_CRITICAL(&statsLock);

  uint32_t nowMs = millis();
  float seconds = (nowMs - statWindowStartMs) / 1000.0f;
  statWindowStartMs = nowMs;

  uint32_t framesRead = decoded + dropped;
  Stats out = {};
  out.frames = shown;
  out.dropped = dropped;
  out.fps = seconds > 0 ? shown / seconds : 0;
  out.targetFps = currentFps;
  out.readMs = framesRead ? readUs / 1000.0f / framesRead : 0;
  out.decodeMs = decoded ? decodeUs / 1000.0f / decoded : 0;
  out.pushMs = shown ? pushUs / 1000.0f / shown : 0;
  out.frameBytes = decoded ? (uint32_t)(bytes / decoded) : 0;
  return out;
}

uint8_t fpsFromName(const char *name) {
  for (const char *p = strchr(name, '.'); p; p = strchr(p + 1, '.')) {
    const char *digits = p + 1;
    int value = 0;
    int count = 0;
    while (isdigit((unsigned char)digits[count]) && count < 3) {
      value = value * 10 + (digits[count] - '0');
      count++;
    }
    if (count > 0 && strncasecmp(digits + count, "fps.", 4) == 0 && value >= 1 && value <= 60) {
      return (uint8_t)value;
    }
  }
  return 0;
}

} // namespace player
