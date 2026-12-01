# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Host-side transcription helpers (the local tier and the example server).

The platform delivers voice-note WAVs with an unfinalized streaming
header (data size 0xFFFFFFFF), which crashes strict readers; the local
tier's load_pcm16 parses the data chunk manually instead. These tests
pin that behaviour — well-formed files, the unfinalized header, a
declared size smaller than the body, an odd trailing byte — plus the
example STT server's WAV decode and multipart split, all against
fixtures built with the stdlib. No model is loaded: faster-whisper is
imported lazily by both tools, so this runs anywhere numpy exists.
"""

from __future__ import annotations

import importlib.util
import io
import struct
import sys
import tempfile
import unittest
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

try:
    import numpy as np
except ImportError:  # pragma: no cover - CI installs the tools' deps
    np = None


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def wav_bytes(samples, channels=1, rate=16000):
    """A well-formed PCM16 WAV via the stdlib, from int16 samples
    (interleaved when channels > 1)."""
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(struct.pack(f"<{len(samples)}h", *samples))
    return buf.getvalue()


def unfinalized_wav_bytes(samples):
    """The platform's shape: RIFF and data sizes left as placeholders
    (0xFFFFFFFF), audio bytes running to EOF."""
    pcm = struct.pack(f"<{len(samples)}h", *samples)
    fmt = struct.pack("<HHIIHH", 1, 1, 16000, 16000 * 2, 2, 16)
    return (
        b"RIFF" + struct.pack("<I", 0xFFFFFFFF) + b"WAVE"
        + b"fmt " + struct.pack("<I", len(fmt)) + fmt
        + b"data" + struct.pack("<I", 0xFFFFFFFF) + pcm
    )


@unittest.skipIf(np is None, "numpy not installed")
class LoadPcm16Test(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = load_module(
            "transcribe_gadget_voice",
            ROOT / "tools" / "local_asr" / "transcribe_gadget_voice.py")

    def load(self, data):
        with tempfile.NamedTemporaryFile(suffix=".wav") as f:
            f.write(data)
            f.flush()
            return self.tool.load_pcm16(f.name)

    def test_well_formed_wav_round_trips(self):
        samples = [0, 16384, -16384, 32767, -32768]
        got = self.load(wav_bytes(samples))
        self.assertEqual(len(got), len(samples))
        for want, have in zip(samples, got):
            self.assertAlmostEqual(have, want / 32768.0, places=6)

    def test_unfinalized_header_reads_to_eof(self):
        samples = [1000, -2000, 3000, -4000, 5000]
        got = self.load(unfinalized_wav_bytes(samples))
        self.assertEqual(len(got), len(samples))
        for want, have in zip(samples, got):
            self.assertAlmostEqual(have, want / 32768.0, places=6)

    def test_declared_size_smaller_than_body_truncates(self):
        samples = [111, 222, 333, 444]
        data = bytearray(wav_bytes(samples))
        i = data.find(b"data")
        struct.pack_into("<I", data, i + 4, 4)  # declare only 2 samples
        got = self.load(bytes(data))
        self.assertEqual(len(got), 2)
        self.assertAlmostEqual(got[0], 111 / 32768.0, places=6)
        self.assertAlmostEqual(got[1], 222 / 32768.0, places=6)

    def test_odd_trailing_byte_is_dropped(self):
        data = unfinalized_wav_bytes([700, -700]) + b"\x01"
        got = self.load(data)
        self.assertEqual(len(got), 2)

    def test_missing_data_chunk_raises(self):
        with self.assertRaises(ValueError):
            self.load(b"RIFF\x04\x00\x00\x00WAVE")


@unittest.skipIf(np is None, "numpy not installed")
class SttServerHelpersTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = load_module(
            "stt_server_example",
            ROOT / "examples" / "stt_server" / "stt_server.py")

    def test_wav_to_array_mono(self):
        audio = self.server.wav_to_array(wav_bytes([0, 16384, -32768]))
        self.assertEqual(len(audio), 3)
        self.assertAlmostEqual(float(audio[1]), 0.5, places=6)
        self.assertAlmostEqual(float(audio[2]), -1.0, places=6)

    def test_wav_to_array_downmixes_stereo(self):
        interleaved = [1000, 3000, -2000, 2000]  # frames (1000,3000), (-2000,2000)
        audio = self.server.wav_to_array(wav_bytes(interleaved, channels=2))
        self.assertEqual(len(audio), 2)
        self.assertAlmostEqual(float(audio[0]), 2000 / 32768.0, places=6)
        self.assertAlmostEqual(float(audio[1]), 0.0, places=6)

    def test_parse_multipart_extracts_fields(self):
        boundary = b"----muse-stt-test"
        wav = wav_bytes([1, 2, 3])
        body = (
            b"--" + boundary + b"\r\n"
            b'Content-Disposition: form-data; name="file"; filename="voice.wav"\r\n'
            b"Content-Type: audio/wav\r\n\r\n" + wav + b"\r\n"
            b"--" + boundary + b"\r\n"
            b'Content-Disposition: form-data; name="model"\r\n\r\n'
            b"whisper-1\r\n"
            b"--" + boundary + b"\r\n"
            b'Content-Disposition: form-data; name="language"\r\n\r\n'
            b"zh\r\n"
            b"--" + boundary + b"--\r\n"
        )
        parts = self.server.parse_multipart(body, boundary)
        self.assertEqual(parts["file"][0], "voice.wav")
        self.assertEqual(parts["file"][1], wav)
        self.assertEqual(parts["model"][1], b"whisper-1")
        self.assertEqual(parts["language"][1], b"zh")


if __name__ == "__main__":
    unittest.main()
