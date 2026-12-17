# Benchmarks

Recorded on the original ESP32/ST7735/PCM510x prototype on December 17, 2026. Values below were transcribed from the user's serial-monitor screenshots. These are historical observations, not new runs of this repository. Where the raw report is missing, the value is left unreported.

## Method

The programs generally run each of three presets twice in forward/reverse order (A, B, C, C, B, A) using the same 900-packet, 30-second file. A successful trial reads the full test file and completes audio processing without a reported I2S write error. Network conditions, CPU contention and heap fragmentation vary between runs.

The later stable benchmarks prioritize approximately real-time audio, then queue waits, their total and maximum duration, and video throughput. The firmware's automatically selected winner is not necessarily the best choice when listening quality or spare memory is the deciding factor.

Audio waits count blocking reads from an empty ready-packet queue, not actual DAC underruns. The older legacy_pool benchmark used a different buffering/silence policy, so its counts are not directly comparable. Frames rendered during final draining can contribute to the FPS estimate; it is an approximate throughput measurement, not a frame-accurate presentation timestamp metric. Heap values are sampled minima rather than exact total-RAM requirements.

## 1. Historical pool test (legacy player)

| Preset | Pool | Prebuffer | Pass | FPS | Waits | Gap ms | Min heap (B) | Avg prebuffer (ms) |
|---|---:|---:|---|---:|---:|---:|---:|---:|
| A | 10 | 6 | 2/2 | 28.74 | 207 | 2623.9 | 92488 | 266 |
| B | 14 | 12 | 2/2 | 26.86 | 335 | 7024.0 | 59368 | 410 |
| C | 16 | 14 | 0/2 | — | — | — | — | — |

Reported winner: A. This is included for historical reproducibility, not used as the current player baseline.

## 2. Stable network and DMA test

Network candidates: N1 (6/4), N2 (8/6), N3 (10/8), with 12 DMA descriptors. The observed final winner used 8 pool slots and 6 prebuffer packets. Detailed network-phase measurements were not retained.

DMA phase (pool = 8, prebuffer = 6, 245 frames/descriptor):

| Preset | DMA descriptors | Pass | FPS | Waits | Wait ms | Max wait ms | Extra ms |
|---|---:|---|---:|---:|---:|---:|---:|
| D1 | 6 | 2/2 | 23.20 | 0 | 0.0 | 0.0 | 1.2 |
| D2 | 12 | 2/2 | 22.55 | 26 | 986.8 | 250.5 | 407.1 |
| D3 | 18 | 2/2 | 22.03 | 102 | 3507.6 | 254.3 | 929.3 |

Selected: pool 8, prebuffer 6, DMA 6 × 245.

## 3. SPI test

| Preset | Requested SPI MHz | Pass | FPS | Dropped | Waits | Wait ms | Max wait ms |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| S1 | 24 | 2/2 | 18.27 | 704 | 0 | 0.0 | 0.0 |
| S2 | 32 | 2/2 | 22.12 | 473 | 6 | 114.2 | 32.8 |
| S3 | 40 | 2/2 | 27.28 | 159 | 4 | 239.4 | 185.8 |

Automated winner: 32 MHz. Selected for the audio-first profile: 24 MHz, because S1 had no recorded queue waits. The requested clock value is not a measured physical SPI frequency.

## 4. Renderer test (24 MHz)

| Preset | Render bytes | Pass | FPS | Dropped | Waits | Total wait ms | Min heap (B) |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| R1 Original full | 40960 | 2/2 | 19.17 | 650 | 0 | 0.0 | 68708 |
| R2 Fast full | 40960 | 2/2 | 22.50 | 450 | 0 | 0.0 | 65660 |
| R3 Fast strips | 2560 | 2/2 | 22.27 | 464 | 0 | 0.0 | 108404 |

Automated winner: R2. R2 remains the default because subsequent listening favored its audio stability. R3 is retained for additional memory headroom; the render buffer is 38,400 bytes smaller, while sampled heap changes may also reflect other allocations.

## Packaging changes and retest checklist

The stable playback code is combined into one source file with compile-time renderer selection. Network and audio settings are unchanged. Wi-Fi credentials and endpoints were moved to a local ignored header. The old stable network/DMA and SPI benchmark video workers now explicitly yield one scheduler tick after each rendered frame to address the previously observed idle-task watchdog issue; the renderer benchmark already had this fix. The historical measurements therefore should not be attributed to an identical binary.

- Build and flash each environment.
- Confirm the display orientation, correct black/white mapping and no corruption.
- Check normal sound at start, during playback, and at the loop boundary.
- Run a whole clip at least twice per player mode under comparable network conditions.
- Record RSSI, framework/library versions, audio waits, wait duration, I2S errors, elapsed playback, minimum free heap and FPS.
- Run benchmarks with identical 900-packet inputs and preserve the raw serial logs.
