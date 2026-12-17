# Raw AV packet format

The media file has no header, indexes or compression. It is the concatenation of fixed-size packets. Every packet represents 1/30 second of nominal playback.

| Offset (bytes) | Length | Field |
|---:|---:|---|
| 0 | 2,560 | 160 × 128 one-bit image, row-major, most significant bit first |
| 2,560 | 5,880 | 1,470 stereo PCM frames (signed 16-bit little-endian L, R) |

Each image row is 20 bytes. Bit 1 is white, bit 0 is black; the renderer expands to RGB565 0xFFFF and 0x0000. Each PCM stereo frame is four bytes.

- 8,440 bytes per AV packet.
- 253,200 bytes/s (about 2.026 Mbit/s payload), excluding TCP/HTTP/Wi-Fi overhead.
- 7,596,000 bytes for a 30-second benchmark (900 packets).
- HTTP requires Content-Length, plain file body, status 200.
- R2 and R3 consume the same format.

The Python converter reads the decoded frames and audio sequentially, starting at their respective decoded stream origins. It does not reconstruct arbitrary input edit lists or timestamp gaps. It is intended for ordinary continuous, synchronized video+audio files. Verify sync on the device for unusual inputs.

The source file's 30 fps is a target, not a guaranteed display refresh rate. Audio playback is paced by I2S; obsolete display frames can be overwritten so audio remains prioritized.
