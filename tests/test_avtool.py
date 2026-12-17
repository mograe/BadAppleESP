import struct
import tempfile
import unittest
from pathlib import Path

from tools import avtool as av


class PacketTests(unittest.TestCase):
    def test_geometry(self):
        self.assertEqual(av.VIDEO_BYTES, 2560)
        self.assertEqual(av.AUDIO_BYTES, 5880)
        self.assertEqual(av.PACKET_BYTES, 8440)
        self.assertEqual(av.BENCH_PACKETS * av.PACKET_BYTES, 7596000)

    def test_msb_and_threshold(self):
        pattern = bytes([0, 255, 127, 128, 255, 0, 255, 0])
        frame = pattern * (av.WIDTH * av.HEIGHT // 8)
        self.assertEqual(av.pack_gray(frame), bytes([0b01011010]) * av.VIDEO_BYTES)
        with self.assertRaises(ValueError):
            av.pack_gray(b"")

    def test_demo_slice_and_pcm(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "demo.av"
            target = Path(directory) / "slice.av"
            av.demo(source, seconds=1)
            self.assertEqual(av.packet_count(source), 30)
            av.slice_file(source, target, count=2, start=1)
            data = source.read_bytes()
            self.assertEqual(target.read_bytes(), data[av.PACKET_BYTES:3 * av.PACKET_BYTES])
            self.assertNotEqual(data[:av.VIDEO_BYTES],
                                data[av.PACKET_BYTES:av.PACKET_BYTES+av.VIDEO_BYTES])
            pcm = data[av.VIDEO_BYTES:av.PACKET_BYTES]
            self.assertEqual(struct.unpack_from("<hh", pcm), (0, 0))
            self.assertNotEqual(*struct.unpack_from("<hh", pcm, 4))
            with self.assertRaises(ValueError):
                av.slice_file(source, target, count=31)
            with self.assertRaises(ValueError):
                av.slice_file(source, source, count=1)
            pcm_dest = Path(directory) / "audio.pcm"
            size = av.extract_audio(source, pcm_dest)
            self.assertEqual(size, 30 * av.AUDIO_BYTES)
            self.assertEqual(pcm_dest.read_bytes(), b"".join(
                data[i * av.PACKET_BYTES + av.VIDEO_BYTES:(i + 1) * av.PACKET_BYTES]
                for i in range(30)
            ))
            with self.assertRaises(ValueError):
                av.extract_audio(source, source)
            target.write_bytes(b"bad")
            with self.assertRaises(ValueError):
                av.packet_count(target)


if __name__ == "__main__":
    unittest.main()
