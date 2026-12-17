#!/usr/bin/env python3
"""Build and validate the raw AV packets used by the ESP32 player."""
import argparse
import math
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

WIDTH, HEIGHT, FPS, RATE = 160, 128, 30, 44100
VIDEO_BYTES = WIDTH * HEIGHT // 8
AUDIO_FRAMES = RATE // FPS
AUDIO_BYTES = AUDIO_FRAMES * 4
PACKET_BYTES = VIDEO_BYTES + AUDIO_BYTES
BENCH_PACKETS = 900


def pack_gray(gray: bytes, threshold: int = 128) -> bytes:
    """Row-major; MSB is the leftmost pixel, white = 1."""
    if len(gray) != WIDTH * HEIGHT:
        raise ValueError("invalid grayscale frame size")
    if not 0 <= threshold <= 255:
        raise ValueError("threshold must be 0..255")
    bits = gray.translate(bytes(int(v >= threshold) for v in range(256)))
    return bytes((a << 7) | (b << 6) | (c << 5) | (d << 4)
                 | (e << 3) | (f << 2) | (g << 1) | h
                 for a, b, c, d, e, f, g, h in zip(
                     bits[0::8], bits[1::8], bits[2::8], bits[3::8],
                     bits[4::8], bits[5::8], bits[6::8], bits[7::8]))


def packet_count(path: Path) -> int:
    size = path.stat().st_size
    if size <= 0 or size % PACKET_BYTES:
        raise ValueError(f"{path}: expected positive multiple of {PACKET_BYTES} bytes")
    return size // PACKET_BYTES


def slice_file(source: Path, dest: Path, count: int = BENCH_PACKETS, start: int = 0):
    total = packet_count(source)
    if start < 0 or count <= 0 or start + count > total:
        raise ValueError("requested slice falls outside the source file")
    if source.resolve() == dest.resolve():
        raise ValueError("output must be different from input")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with source.open("rb") as src, dest.open("wb") as out:
        src.seek(start * PACKET_BYTES)
        for _ in range(count):
            packet = src.read(PACKET_BYTES)
            if len(packet) != PACKET_BYTES:
                raise ValueError("unexpected short packet")
            out.write(packet)


def extract_audio(source: Path, dest: Path):
    """Strip the video bytes from each AV packet without resampling audio."""
    count = packet_count(source)
    if source.resolve() == dest.resolve():
        raise ValueError("output must be different from input")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with source.open("rb") as src, dest.open("wb") as out:
        for _ in range(count):
            packet = src.read(PACKET_BYTES)
            if len(packet) != PACKET_BYTES:
                raise ValueError("unexpected short packet")
            out.write(packet[VIDEO_BYTES:])
    return count * AUDIO_BYTES


def encode(source: Path, dest: Path, threshold=128, no_audio=False):
    """FFmpeg decodes gray and stereo s16le; Python interleaves packets."""
    if not shutil.which("ffmpeg"):
        raise ValueError("FFmpeg must be installed and on PATH")
    if source.resolve() == dest.resolve():
        raise ValueError("output must be different from input")
    if not 0 <= threshold <= 255:
        raise ValueError("threshold must be 0..255")
    with tempfile.TemporaryDirectory() as temp:
        base = Path(temp)
        video, audio = base / "video.raw", base / "audio.pcm"
        cmd = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
               "-i", str(source)]
        vf = ("fps=30,scale=160:128:force_original_aspect_ratio=decrease,"
              "pad=160:128:(ow-iw)/2:(oh-ih)/2:color=black,setsar=1,format=gray")
        subprocess.run(cmd + ["-map", "0:v:0", "-an", "-vf", vf,
                              "-pix_fmt", "gray", "-f", "rawvideo", str(video)], check=True)
        if no_audio:
            audio.touch()
        else:
            subprocess.run(cmd + ["-map", "0:a:0", "-vn", "-ac", "2", "-ar", str(RATE),
                                  "-c:a", "pcm_s16le", "-f", "s16le", str(audio)], check=True)
        if video.stat().st_size == 0:
            raise ValueError("input has no decoded frames")
        dest.parent.mkdir(parents=True, exist_ok=True)
        with video.open("rb") as v, audio.open("rb") as a, dest.open("wb") as out:
            while gray := v.read(WIDTH * HEIGHT):
                if len(gray) != WIDTH * HEIGHT:
                    raise ValueError("incomplete decoded video frame")
                pcm = a.read(AUDIO_BYTES).ljust(AUDIO_BYTES, b"\0")
                out.write(pack_gray(gray, threshold))
                out.write(pcm)
    return packet_count(dest)


def demo(dest: Path, seconds: int = 30):
    """Generate an original moving checkerboard with quiet stereo test tones."""
    if seconds <= 0:
        raise ValueError("seconds must be positive")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with dest.open("wb") as out:
        for i in range(seconds * FPS):
            # Byte-aligned moving 8x8 tiles: every visible frame changes.
            video = bytes(255 if ((x + (y // 8) + i) % 2) else 0
                          for y in range(HEIGHT) for x in range(WIDTH // 8))
            # Slightly different frequencies demonstrate independent channels.
            pcm = bytearray(AUDIO_BYTES)
            for j in range(AUDIO_FRAMES):
                n = i * AUDIO_FRAMES + j
                left = round(3000 * math.sin(2 * math.pi * 440 * n / RATE))
                right = round(3000 * math.sin(2 * math.pi * 660 * n / RATE))
                struct.pack_into("<hh", pcm, j * 4, left, right)
            out.write(video)
            out.write(pcm)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    p = sub.add_parser("encode")
    p.add_argument("source", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--threshold", type=int, default=128)
    p.add_argument("--no-audio", action="store_true", help="use silent PCM")
    p = sub.add_parser("slice")
    p.add_argument("source", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--start", type=int, default=0, help="first packet index")
    p.add_argument("--count", type=int, default=BENCH_PACKETS)
    p = sub.add_parser("extract-audio")
    p.add_argument("source", type=Path)
    p.add_argument("output", type=Path)
    p = sub.add_parser("demo")
    p.add_argument("output", type=Path)
    p.add_argument("--seconds", type=int, default=30)
    p = sub.add_parser("inspect")
    p.add_argument("source", type=Path)
    args = parser.parse_args()
    try:
        if args.action == "encode":
            encode(args.source, args.output, args.threshold, args.no_audio)
        elif args.action == "slice":
            slice_file(args.source, args.output, args.count, args.start)
        elif args.action == "extract-audio":
            size = extract_audio(args.source, args.output)
            print(f"{args.output}: {size} PCM bytes | {size / (4 * RATE):.2f} s")
            return
        elif args.action == "demo":
            demo(args.output, args.seconds)
        path = args.source if args.action == "inspect" else args.output
        count = packet_count(path)
        print(f"{path}: {count} packets | {count / FPS:.2f} s | {count * PACKET_BYTES} bytes")
    except (OSError, ValueError, subprocess.CalledProcessError) as err:
        parser.exit(1, f"error: {err}\n")


if __name__ == "__main__":
    main()
