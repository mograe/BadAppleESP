# BadAppleESP

An audio-first network AV player and performance benchmark suite for the original ESP32, an ST7735 TFT, and a PCM510x I2S DAC. This project is a hardware playback milestone for a future voice assistant.

The player streams monochrome video and stereo PCM from an ordinary HTTP server on the local network. Audio is never intentionally skipped to keep up with video; the display receives the latest available frame. No SD card or PSRAM is required for the tested configuration.

## Stable profile

| Setting | Value |
|---|---:|
| Display | 160 × 128, monochrome source → RGB565 |
| Source frame rate | 30 fps |
| Audio | 44,100 Hz, 16-bit signed PCM, stereo |
| AV packet pool / prebuffer | 8 / 6 |
| DMA descriptors / frames per descriptor | 6 / 245 |
| Requested display SPI clock | 24 MHz |
| Startup silence / fade-in | 400 ms / 500 ms |

Two compile-time rendering modes share the same playback and network code.

| Mode | Render buffer | Measured fps | Audio queue waits | Minimum sampled free heap |
|---|---:|---:|---:|---:|
| **R2 Fast full** (default) | 40,960 B | 22.50 | 0 | 65,660 B |
| R3 Fast strips | 2,560 B | 22.27 | 0 | 108,404 B |

These are aggregate results from two 30-second trials of each renderer on the original device, not guaranteed performance. Subsequent listening favored R2. R3 saves 38,400 bytes of render memory for future features. See [benchmark results](docs/benchmarks.md) for all recorded phases and limitations.

## Hardware

- Original ESP32 development board (ESP32-WROOM-style, not ESP32-C3).
- 1.8-inch 128 × 160 ST7735 SPI TFT (landscape rotation).
- PCM510x I2S line-output DAC and powered speakers or an external headphone amplifier.
- USB power/programming, jumper wires, and a computer on the same local network.

Signal wiring (match the pin labels on your particular modules):

| TFT | ESP32 |
|---|---|
| CS | GPIO21 |
| A0 / DC | GPIO22 |
| RESET | GPIO16 |
| SCK | GPIO18 |
| SDA / MOSI | GPIO23 |
| GND | GND |

| DAC | ESP32 |
|---|---|
| BCK | GPIO26 |
| LCK / LRCK / RCK (word select) | GPIO25 |
| DIN | GPIO27 |
| GND | GND |

The firmware does not drive MCLK. Follow the specific DAC board's instructions for its SCK/MCLK strap and configuration pins. Power modules at their specified supply voltages; ESP32 GPIO signals are 3.3 V. Verify the expansion board's voltage selector before connecting power. Do not connect a bare speaker or low-impedance headphones directly to a line output. Disconnect power before changing wiring. The DAC and TFT must share ESP32 ground.

## Quick start

Requirements: Python 3.10+ and PlatformIO Core (or its VS Code extension). FFmpeg is needed only for conversion of an existing video. The included PlatformIO profile targets pioarduino 54.03.21-2 / Arduino-ESP32 3.2.1 / ESP-IDF 5.4.2, with Adafruit GFX and ST7735 libraries. The project uses the ESP-IDF 5.x channel-based I2S API, not the old legacy I2S header.

The exact development framework used in the original hardware tests was not captured; the pinned repository configuration is a proposed reproducible environment, pending an actual hardware build and test. If you already have a working ESP32 environment, keep its framework and library versions while comparing the two modes.

### 1. Configure Wi-Fi

```bash
cp include/secrets.example.h include/secrets.h
```

Edit your LAN Wi-Fi SSID, password and HTTP server URL in include/secrets.h. Do not add a trailing slash to the base URL. This file is ignored by Git. The example configuration is safe to compile without credentials.

### 2. Prepare and serve media

If you already have a compatible full AV file, put it at media/badapple.av.

Convert an authorized local video to the packet format:

```bash
python3 tools/avtool.py encode "/path/to/your-video.mp4" media/badapple.av
python3 tools/avtool.py inspect media/badapple.av
python3 tools/avtool.py slice media/badapple.av media/badapple-test.av
```

The slice contains the first 900 complete packets (30 seconds). If the source is shorter, generate a synthetic benchmark instead. The encoder converts to 160 × 128 with black borders as needed, thresholds grayscale to 1 bit, resamples audio to stereo PCM, then interleaves audio and video. Short audio is zero-padded and excess audio is discarded. Use --no-audio for video-only input.

For a self-contained smoke test without any external video:

```bash
python3 tools/avtool.py demo media/badapple-test.av --seconds 30
cp media/badapple-test.av media/badapple.av
```

This creates an original moving checkerboard and quiet 440/660 Hz stereo test signal. Do not overwrite a full file you want to keep. Synthetic performance results should be labeled separately from results using the music video.

Start the server (substitute your actual computer's LAN IP):

```bash
python3 -m http.server 8000 --bind 192.168.1.100 --directory media
```

Keep it on the trusted local network. The firmware expects HTTP 200 with a positive Content-Length, divisible by the packet size. Benchmarks require exactly 7,596,000 bytes.

### 3. Build, flash and monitor

R2 (main profile):

```bash
pio run -e player_r2
pio run -e player_r2 -t upload
pio device monitor -e player_r2
```

R3 (low-memory profile):

```bash
pio run -e player_r3 -t upload
pio device monitor -e player_r3
```

Both play the full badapple.av on a loop by default. Change AV_REPEAT_PLAYBACK to false in your private configuration for one playthrough. No rewiring or file re-encoding is needed when changing modes.

### 4. Play audio without video (v2.1)

Both audio-only environments leave the display untouched: no SPI initialization, renderer or video task. They retain the 44,100 Hz stereo 16-bit I2S format, 8 audio blocks / 6 prebuffer blocks, DMA 6 × 245, 400 ms startup silence and 500 ms fade-in. The existing Wi-Fi configuration and server stay usable.

Option A — play the existing AV file without conversion:

```bash
pio run -e player_audio_av -t upload
pio device monitor -e player_audio_av
```

This still downloads video bytes but discards them, freeing the renderer and video packet memory.

Option B — stream raw PCM only (recommended for music or future assistant playback):

```bash
python3 tools/avtool.py extract-audio media/badapple.av media/audio.pcm
# Alternatively, convert an authorized source audio/video directly:
ffmpeg -i input.mp3 -vn -ac 2 -ar 44100 -f s16le media/audio.pcm
pio run -e player_audio -t upload
pio device monitor -e player_audio
```

Use either media preparation command, not both. The raw PCM file is headerless signed 16-bit little-endian stereo at 44,100 Hz. Do not send WAV headers, MP3 or other compressed audio directly. PCM-only needs 176,400 bytes/s (about 30.3% less payload than AV). AV-only audio mode still requires the original 8,440-byte packet alignment; raw PCM only requires complete four-byte stereo sample frames.

Both modes report audio queue waits, I2S errors and sampled free heap plus a playback summary. The old AV presets remain the same. Audio-only settings are a starting point for retesting, not new measured hardware results.

### 5. Run benchmarks

The benchmark file must contain 900 packets. Select a separate PlatformIO environment; flash it, then open the serial monitor at 115200 baud. Press EN/RESET to run it again.

| Environment | Purpose |
|---|---|
| bench_legacy_pool | Historical first-generation pool and prebuffer comparison |
| bench_network_dma | Stable two-phase network pool/prebuffer + I2S DMA comparison |
| bench_spi | Compare requested 24, 32 and 40 MHz SPI clocks |
| bench_render | Compare R1 original full, R2 fast full, R3 fast strips |

Example:

```bash
pio run -e bench_render -t upload
pio device monitor -e bench_render
```

Run the phases on the same board, source clip and Wi-Fi network. Video speed is secondary to near-real-time playback, low audio queue waiting, and no audible interruptions. A queue wait is a software metric, not a direct measurement of DAC underruns.

## Architecture

- Arduino loop (core 1): HTTP client and packet pool producer.
- Audio task (core 1, higher priority): consumes packets and writes PCM using I2S DMA; queues video one packet behind.
- Video task (core 0): latest-frame queue, fast monochrome unpacking, SPI output. It yields after a frame to keep the idle task responsive.
- Full player: reports FPS, queued packets, audio waits, total wait time, sampled minimum free heap and I2S errors; reports a final summary per playback.

See [packet format](docs/av-format.md) and [benchmark methodology](docs/benchmarks.md).

## Repository layout

```text
src/player.cpp               # Stable R2/R3 player, common implementation
src/audio_player.cpp         # Raw PCM / AV audio only
src/benchmarks/legacy_pool.cpp
src/benchmarks/network_dma.cpp
src/benchmarks/spi.cpp
src/benchmarks/render.cpp
include/project_config.h
include/secrets.example.h    # Copy to ignored secrets.h
tools/avtool.py              # Encode, slice, extract audio, inspect, generate demo
tests/test_avtool.py
docs/
media/                       # Local media only; excluded from Git
platformio.ini
.github/workflows/ci.yml
```

## Validation status

```bash
python3 -m unittest discover -s tests -v
```

Host-side packet and synthetic media tests are provided. See [validation status](docs/validation.md) for the checks completed during packaging. GitHub Actions is configured to compile all eight firmware environments and run the Python tests. The packaged build environments and refactored combined player still need to be compiled and tested on the actual device; historical hardware results are reported separately.

## Media and licensing

This repository contains playback code and benchmark tools only, not the Bad Apple music, animation, or converted media. Supply content you have permission to use. The project owner has not chosen a software license yet; no open-source license is implied by making the repository public.
