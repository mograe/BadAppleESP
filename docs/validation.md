# Packaging validation

Verified during repository preparation:

- Python unittest suite: 3 tests passed (packet geometry, MSB-first threshold packing, stereo PCM/demo generation, slicing and malformed-file validation).
- FFmpeg smoke test: encoded a one-second synthetic video with audio; 30 packets / 253,200 bytes. A ten-packet slice contained 84,400 bytes.
- Synthetic 30-second benchmark generation: 900 packets / 7,596,000 bytes.
- C++ host syntax check using mocked Arduino, ESP-IDF, FreeRTOS and display declarations: both player modes and all four benchmark sources passed. This checks syntax and selected types only, not the actual SDK, linker, device timing or concurrency.
- Confirmed that the Wi-Fi configuration and local media are ignored by Git.

Not yet verified: real PlatformIO compilation with the pinned framework, GitHub Actions execution, upload to the board, and full-playback audio quality after combining the two modes. The environment and example configuration can be replaced with the original working PIO setup if needed.

Framework version reference: https://github.com/sivar2311/platform-espressif32-versions
I2S API reference: https://docs.espressif.com/projects/esp-idf/en/v5.4.5/esp32/api-reference/peripherals/i2s.html

## v2.1 audio-only addition

- Verified the audio-extraction routine byte-for-byte against the PCM payloads in the synthetic AV unit test.
- One-second synthetic smoke test extracts exactly 176,400 PCM bytes from the 253,200-byte AV source.
- Both new modes passed a host C++ syntax check with mocked Arduino/ESP-IDF/FreeRTOS APIs.
- Real PlatformIO build, flash, actual heap savings and audio continuity remain untested on the device.
