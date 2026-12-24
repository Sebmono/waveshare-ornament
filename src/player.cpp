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

namespace {

// Largest single JPEG frame accepted, plus one read chunk of look-ahead.
const size_t kInputCapacity = 512 * 1024;
// The SDMMC driver only does multi-sector DMA reads into internal RAM. Reads go into this
// internal chunk and are then copied to the PSRAM input buffer.
const size_t kReadChunk = 32 * 1024;
const int kFrameBuffers = 2;

struct Frame {
  uint16_t *pixels; // big-endian RGB565, width * height; null for an end marker
  uint16_t width;
  uint16_t height;
  uint32_t generation;
  bool endOfClip;
  bool failed;
};

struct Command {
  char path[300];
  uint8_t fps;
  uint32_t generation;
};

struct DrawTarget {
  uint16_t *pixels;
  int width;
  int height;
};

// Shared between the two tasks.
QueueHandle_t frameQueue = nullptr; // decoder -> display
QueueHandle_t freeQueue = nullptr;  // display -> decoder, idle frame buffers
SemaphoreHandle_t commandMutex = nullptr;
TaskHandle_t decoderHandle = nullptr;
Command command = {};
std::atomic<uint32_t> latestGeneration{0};

portMUX_TYPE statsLock = portMUX_INITIALIZER_UNLOCKED;
uint64_t statReadUs = 0;
uint64_t statDecodeUs = 0;
uint64_t statBytes = 0;
uint32_t statDecoded = 0;
uint64_t statPushUs = 0;
uint32_t statShown = 0;
uint32_t statWindowStartMs = 0;

// Decoder task state.
JPEGDEC jpeg;
uint8_t *readChunk = nullptr;
uint8_t *input = nullptr;
size_t inputLen = 0;
size_t scanPos = 0; // where the search for the end-of-image marker resumes; 0 = headers unparsed
bool inputEof = false;

// Display task state.
Frame pending = {};
bool havePending = false;
uint32_t nextDueUs = 0;
uint32_t periodUs = 66667;
float currentFps = 15;
uint16_t lastWidth = 0;
uint16_t lastHeight = 0;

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

// Finds the end of the JPEG at the start of `input`.
// Returns its length, 0 when more data is needed, or -1 when the data is not a JPEG.
int findFrameEnd() {
  if (inputLen < 4) {
    return 0;
  }
  if (input[0] != 0xFF || input[1] != 0xD8) {
    return -1;
  }
  if (scanPos == 0) {
    // Walk the header segments by length up to start-of-scan. Table segments can contain any
    // byte pair, so the end marker is only searched for inside the entropy-coded data.
    size_t pos = 2;
    for (;;) {
      if (pos + 4 > inputLen) {
        return 0;
      }
      if (input[pos] != 0xFF) {
        return -1;
      }
      uint8_t marker = input[pos + 1];
      if (marker == 0xFF) {
        pos++;
        continue;
      }
      size_t segment = ((size_t)input[pos + 2] << 8) | input[pos + 3];
      if (segment < 2) {
        return -1;
      }
      if (marker == 0xDA) {
        if (pos + 2 + segment > inputLen) {
          return 0;
        }
        scanPos = pos + 2 + segment;
        break;
      }
      pos += 2 + segment;
    }
  }
  const uint8_t *end = input + inputLen;
  const uint8_t *p = input + scanPos;
  while (p < end) {
    p = (const uint8_t *)memchr(p, 0xFF, end - p);
    if (!p) {
      break;
    }
    if (p + 1 >= end) {
      scanPos = p - input;
      return 0;
    }
    if (p[1] == 0xD9) {
      return (int)(p - input) + 2;
    }
    // 0xFF00 is a stuffed data byte and 0xFFD0-D7 are restart markers; keep going.
    p += (p[1] == 0xFF) ? 1 : 2;
  }
  scanPos = inputLen;
  return 0;
}

// Appends one chunk from the file. Returns false when the input buffer is full.
bool fillInput(int fd) {
  if (inputLen + kReadChunk > kInputCapacity) {
    return false;
  }
  uint32_t start = micros();
  ssize_t got = read(fd, readChunk, kReadChunk);
  if (got <= 0) {
    inputEof = true;
  } else {
    memcpy(input + inputLen, readChunk, got);
    inputLen += got;
  }
  uint32_t took = micros() - start;
  portENTER_CRITICAL(&statsLock);
  statReadUs += took;
  portEXIT_CRITICAL(&statsLock);
  return true;
}

bool decodeFrame(size_t length, uint16_t *pixels, uint16_t *width, uint16_t *height) {
  uint32_t start = micros();
  if (!jpeg.openRAM(input, (int)length, drawCallback)) {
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
  uint32_t took = micros() - start;
  portENTER_CRITICAL(&statsLock);
  statDecodeUs += took;
  statBytes += length;
  statDecoded++;
  portEXIT_CRITICAL(&statsLock);
  *width = w;
  *height = h;
  return ok;
}

// Queues a frame for the display. Gives up when a newer clip has been requested.
bool sendFrame(const Frame &frame) {
  while (xQueueSend(frameQueue, &frame, pdMS_TO_TICKS(20)) != pdTRUE) {
    if (latestGeneration.load() != frame.generation) {
      return false;
    }
  }
  return true;
}

void decoderTask(void *) {
  uint32_t generation = 0;
  int fd = -1;
  bool active = false;
  uint32_t framesInClip = 0;
  int readyLength = 0;

  auto endClip = [&](bool failed) {
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
    active = false;
    Frame marker = {nullptr, 0, 0, generation, true, failed};
    sendFrame(marker);
  };

  for (;;) {
    if (!active) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
    if (latestGeneration.load() != generation) {
      Command next;
      xSemaphoreTake(commandMutex, portMAX_DELAY);
      next = command;
      xSemaphoreGive(commandMutex);
      if (fd >= 0) {
        close(fd);
      }
      generation = next.generation;
      inputLen = 0;
      scanPos = 0;
      inputEof = false;
      readyLength = 0;
      framesInClip = 0;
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

    if (readyLength == 0) {
      int found = findFrameEnd();
      if (found < 0) {
        endClip(true);
        continue;
      }
      if (found == 0) {
        if (inputEof) {
          // Trailing bytes without an end marker are a truncated last frame; drop them.
          endClip(framesInClip == 0);
        } else if (!fillInput(fd)) {
          endClip(true);
        }
        continue;
      }
      readyLength = found;
    }

    uint16_t *pixels = nullptr;
    if (xQueueReceive(freeQueue, &pixels, pdMS_TO_TICKS(20)) != pdTRUE) {
      continue; // no idle buffer yet; loop to notice a new command
    }
    Frame frame = {pixels, 0, 0, generation, false, false};
    bool ok = decodeFrame(readyLength, pixels, &frame.width, &frame.height);
    memmove(input, input + readyLength, inputLen - readyLength);
    inputLen -= readyLength;
    scanPos = 0;
    readyLength = 0;
    if (!ok) {
      xQueueSend(freeQueue, &pixels, 0);
      endClip(true);
      continue;
    }
    framesInClip++;
    if (!sendFrame(frame)) {
      xQueueSend(freeQueue, &pixels, 0);
    }
  }
}

void releasePending() {
  if (pending.pixels) {
    xQueueSend(freeQueue, &pending.pixels, 0);
  }
  havePending = false;
}

} // namespace

namespace player {

bool begin() {
  frameQueue = xQueueCreate(kFrameBuffers + 2, sizeof(Frame));
  freeQueue = xQueueCreate(kFrameBuffers, sizeof(uint16_t *));
  commandMutex = xSemaphoreCreateMutex();
  readChunk = (uint8_t *)heap_caps_malloc(kReadChunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  input = (uint8_t *)ps_malloc(kInputCapacity);
  if (!frameQueue || !freeQueue || !commandMutex || !readChunk || !input) {
    return false;
  }
  for (int i = 0; i < kFrameBuffers; i++) {
    uint16_t *pixels = (uint16_t *)heap_caps_aligned_alloc(
        16, (size_t)LCD_WIDTH * LCD_HEIGHT * 2, MALLOC_CAP_SPIRAM);
    if (!pixels) {
      return false;
    }
    xQueueSend(freeQueue, &pixels, 0);
  }
  statWindowStartMs = millis();
  // Core 0, leaving core 1 (the Arduino loop) for the panel push.
  return xTaskCreatePinnedToCore(decoderTask, "decoder", 8192, nullptr, 2, &decoderHandle, 0) ==
         pdPASS;
}

void play(const char *path, uint8_t fps) {
  if (fps < 1) {
    fps = 1;
  }
  xSemaphoreTake(commandMutex, portMAX_DELAY);
  strlcpy(command.path, path, sizeof(command.path));
  command.fps = fps;
  command.generation = latestGeneration.load() + 1;
  latestGeneration.store(command.generation);
  xSemaphoreGive(commandMutex);
  periodUs = 1000000UL / fps;
  currentFps = fps;
  nextDueUs = micros();
  xTaskNotifyGive(decoderHandle);
}

Result service() {
  if (!havePending) {
    if (xQueueReceive(frameQueue, &pending, 0) != pdTRUE) {
      return Result::Idle;
    }
    havePending = true;
  }
  if (pending.generation != latestGeneration.load()) {
    releasePending(); // left over from a clip that was skipped
    return Result::Idle;
  }
  if (pending.endOfClip) {
    havePending = false;
    return pending.failed ? Result::Failed : Result::Finished;
  }
  if ((int32_t)(micros() - nextDueUs) < 0) {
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
  uint32_t now = micros();

  portENTER_CRITICAL(&statsLock);
  statPushUs += now - start;
  statShown++;
  portEXIT_CRITICAL(&statsLock);

  nextDueUs += periodUs;
  if ((int32_t)(now - nextDueUs) > (int32_t)periodUs) {
    nextDueUs = now; // running behind: play slower rather than skip frames
  }
  releasePending();
  return Result::Shown;
}

Stats takeStats() {
  portENTER_CRITICAL(&statsLock);
  uint64_t readUs = statReadUs, decodeUs = statDecodeUs, bytes = statBytes, pushUs = statPushUs;
  uint32_t decoded = statDecoded, shown = statShown;
  statReadUs = statDecodeUs = statBytes = statPushUs = 0;
  statDecoded = statShown = 0;
  portEXIT_CRITICAL(&statsLock);

  uint32_t nowMs = millis();
  float seconds = (nowMs - statWindowStartMs) / 1000.0f;
  statWindowStartMs = nowMs;

  Stats out = {};
  out.frames = shown;
  out.fps = seconds > 0 ? shown / seconds : 0;
  out.targetFps = currentFps;
  out.readMs = decoded ? readUs / 1000.0f / decoded : 0;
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
