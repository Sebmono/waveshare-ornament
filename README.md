# waveshare-ornament

Firmware and a converter script that turn a Waveshare ESP32-S3-Touch-AMOLED-1.43-B into a
Christmas tree ornament. It loops short video clips from its microSD card on the round AMOLED
screen. Tap the screen to skip to the next clip.

**Status:** Phase 1 (offline playback) works on the board. Phase 2 (refreshing the clips over
Wi-Fi) is not started.

## Hardware

| Part | Detail |
| --- | --- |
| Board | Waveshare ESP32-S3-Touch-AMOLED-1.43-B (ESP32-S3R8, 16 MB flash, 8 MB PSRAM) |
| Display | 466x466 round AMOLED over QSPI. Driver IC is SH8601 or CO5300 depending on the production run. |
| Touch | FT3168 or FT6146 at I2C address `0x38`. Both speak the same FocalTech protocol. |
| Storage | microSD, wired for 1-bit SDMMC |
| Power | USB-C |

The firmware works out which display IC it has at boot. It reads the panel's ID register
(`0xDA`) the way Waveshare's demo does: `0x86` means SH8601, anything else means CO5300. The
two need different init sequences, and the CO5300 needs a 6-column offset. The boot log prints
what it found:

```
display: CO5300, id 0xFF (pull-up) 0x00 (pull-down)
touch: ok=1 chip=0x6456
```

The unit this was developed on is CO5300 + FT6146 (chip ID `0x6456`). Its panel does not answer
the ID read at all: the line floats, which is why the two readings differ. That still selects
CO5300 under Waveshare's rule.

### Pins

Taken from Waveshare's demo code
([waveshareteam/ESP32-S3-Touch-AMOLED-1.43](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.43)).
They live in [src/pins.h](src/pins.h).

| Function | GPIO |
| --- | --- |
| LCD CS / SCLK | 9 / 10 |
| LCD D0-D3 | 11, 12, 13, 14 |
| LCD reset | 21 |
| LCD power enable | 42 |
| I2C SDA / SCL (touch, IMU, RTC) | 47 / 48 |
| SD CLK / CMD / D0 | 41 / 39 / 40 |
| SD DAT3 (held high) | 38 |

## Setup

You need PlatformIO for the firmware, and Python 3 with ffmpeg for the converter. On macOS:

```bash
brew install platformio ffmpeg
```

The first build downloads the ESP32 toolchain and libraries, which takes a few minutes.

The project uses the [pioarduino](https://github.com/pioarduino/platform-espressif32) platform,
pinned to Arduino core 3.3.13, because the official PlatformIO ESP32 platform stops at Arduino
core 2.x. Libraries: [Arduino_GFX](https://github.com/moononournation/Arduino_GFX) for the
display, [JPEGDEC](https://github.com/bitbank2/JPEGDEC) for decoding, and ArduinoJson for the
config file.

## Flash

Plug the board in over USB-C. It shows up as a serial port (`/dev/cu.usbmodem*` on macOS).

```bash
pio run -t upload
```

To watch the log:

```bash
pio device monitor
```

`tools/serial_tail.py [port] [seconds]` prints the log for a few seconds and exits, which is
handy in scripts.

If an upload fails to connect, hold BOOT, tap RST, release BOOT, and upload again.

## Convert and load clips

The ESP32-S3 can't decode phone video (H.264/HEVC) at this size, so clips are converted to
MJPEG first: a plain sequence of JPEG frames.

```bash
tools/convert.py ~/Movies/ornament-clips -o out/videos
```

Inputs can be files or folders. For each video the script:

1. center-crops to a square,
2. scales to 464x464,
3. resamples to 15 fps,
4. trims to the first 15 seconds,
5. blacks out the corners the round screen can't show, which makes frames smaller and faster to
   decode,
6. writes `<name>.15fps.mjpeg`.

Useful flags:

| Flag | Default | Meaning |
| --- | --- | --- |
| `--max-seconds N` | 15 | Clip length. `0` keeps the whole video. |
| `--start N` | 0 | Skip this many seconds of the source first. |
| `--fps N` | 15 | Frame rate. It is written into the file name. |
| `--quality N` | 5 | JPEG quantizer, 2 (best, largest) to 31 (smallest). |
| `--size N` | 464 | Frame width and height, up to 466. |
| `--no-mask` | off | Keep the corners. |
| `--force` | off | Re-convert clips that already exist. |

Frames are 464 px, not 466, because JPEG works in 16 px blocks and 464 is 29 of them. The
decoder can then write straight into the frame buffer. The one-pixel rim around the picture
stays black.

Then copy the output to the card's `videos` folder:

```bash
cp out/videos/*.mjpeg /Volumes/<CARD>/videos/
dot_clean -m /Volumes/<CARD>
```

`dot_clean` removes the `._name` companion files macOS writes on FAT volumes. The firmware
ignores them anyway.

HDR phone video (HLG or Dolby Vision) is converted without tone mapping unless your ffmpeg has
the `zscale` filter. Homebrew's ffmpeg does not, so HDR clips may look a little flat.

## SD card layout

FAT32, any size.

```
/config.json                 optional settings
/videos/beach.15fps.mjpeg    clips, any number
/videos/tree.15fps.mjpeg
```

The firmware never formats the card. If it can't mount the card or finds no clips, it shows a
message and retries every two seconds, so you can insert the card with the power on.

The frame rate comes from the `.NNfps.` tag in the file name. A clip without one plays at
`default_fps`.

## Config file

`/config.json` on the card. Every field is optional. See
[config.example.json](config.example.json).

| Field | Default | Meaning |
| --- | --- | --- |
| `brightness` | 200 | Panel brightness, 0 to 255. |
| `default_fps` | 15 | Frame rate for clips with no `.NNfps.` tag. |
| `shuffle` | true | Random order, reshuffled every pass. `false` plays in file-name order. |

Wi-Fi credentials will go in this file in Phase 2. Nothing secret belongs in the repo:
`config.json` and `.env` are in `.gitignore`.

## How playback works

Three tasks share the work across the two CPU cores:

- **Reader (core 1)** reads the clip from the card and splits it into JPEG frames, a few frames
  ahead of the decoder.
- **Decoder (core 0)** decodes each JPEG into a frame buffer in PSRAM.
- **Display (core 1)** pushes finished frames to the panel over QSPI, paced to the clip's frame
  rate.

Because the stages overlap, the frame rate is set by the slowest stage, not their sum. A clip
always plays at real-time speed: when decoding can't keep up, the decoder drops frames, never
more than three in a row.

The serial log prints a timing line every five seconds:

```
fps 15.0 of 15, dropped 0 | read 6.6 ms, decode 49.3 ms, push 44.4 ms | jpeg 26 KB | heap ..., psram ...
```

### Measured performance

On the development unit, with 464x464 clips converted at the default settings (15 fps,
`--quality 5`). The test clips are synthetic (ffmpeg test sources), not camera footage.

| JPEG size per frame | Decode | Shown |
| --- | --- | --- |
| 18 KB | 37 ms | 15.0 fps, no drops |
| 25 KB | 50 ms | 15.0 fps, no drops |
| 104 KB (full-frame noise, a worst case) | 118 ms | 8.5 fps, real-time |

Decode time is roughly 26 ms plus 0.9 ms per KB, so a clip holds 15 fps up to about 35 KB per
frame. Heavier clips drop frames; a higher `--quality` number shrinks them.

Other numbers:

- A full-frame panel push takes 34 ms on its own and 41 to 45 ms while the decoder is running,
  because both cores share the PSRAM bus.
- The card reads at about 4 MB/s over 1-bit SDMMC.
- A 466x466 clip decodes about 15% slower than a 464x464 one.

## Repository layout

```
platformio.ini        build configuration
src/pins.h            pin map
src/display.*         panel ID probe and driver setup
src/touch.*           FocalTech touch
src/storage.*         SD mount and the clip list
src/config.*          /config.json
src/player.*          MJPEG reader, decoder task, frame pacing
src/main.cpp          startup and the play loop
tools/convert.py      video to MJPEG converter
tools/serial_tail.py  print the serial log for a few seconds
```
