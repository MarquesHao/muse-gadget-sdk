#!/usr/bin/env python3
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

"""Minimal self-hosted transcription server (the "own server" tier).

Reference implementation for the gadget firmware's external
transcription endpoint: it speaks the same OpenAI-compatible shape the
hosted APIs use, so the firmware cannot tell them apart.

    POST /v1/audio/transcriptions   (multipart/form-data)
      file     - the WAV file
      model    - accepted and ignored (the loaded model answers)
      language - optional ISO code; omitted means auto-detect
    -> 200 {"text": "..."}

Run it on any machine the gadget can reach, then point the firmware at
it (CONFIG_MUSE_STT_API_URL=http://<host>:<port>/v1/audio/transcriptions):

    python3 stt_server.py --host 192.168.1.10 --port 8771 --model small

About 150 lines, stdlib HTTP server, faster-whisper on the host, no
account and no API key. The model loads once at startup and stays
resident, so per-request latency is inference only. This is a starting
point for a home server, not a production service: there is no auth,
no TLS and no queueing, so keep it on a network you trust. See
docs/voice-transcription.md for the four tiers and how to choose.
"""

import argparse
import io
import json
import sys
import time
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import numpy as np


def wav_to_array(data: bytes) -> np.ndarray:
    """Decodes a PCM WAV with the stdlib only (faster-whisper's own
    PyAV path is version-sensitive; the array path is not)."""
    with wave.open(io.BytesIO(data)) as w:
        frames = w.readframes(w.getnframes())
        channels = w.getnchannels()
        width = w.getsampwidth()
    if width == 2:
        audio = np.frombuffer(frames, dtype=np.int16).astype(np.float32) / 32768.0
    elif width == 4:
        audio = np.frombuffer(frames, dtype=np.int32).astype(np.float32) / 2147483648.0
    elif width == 1:
        audio = (np.frombuffer(frames, dtype=np.uint8).astype(np.float32) - 128.0) / 128.0
    else:
        raise ValueError(f"unsupported sample width {width}")
    if channels > 1:
        audio = audio.reshape(-1, channels).mean(axis=1)
    return audio


def parse_multipart(body: bytes, boundary: bytes):
    """Splits a multipart/form-data body into {name: (filename, bytes)}.

    Deliberately small: the gadget's framing is fixed (file, model,
    language), and this only has to serve that.
    """
    parts = {}
    delim = b"--" + boundary
    for chunk in body.split(delim):
        if not chunk or chunk in (b"--\r\n", b"--"):
            continue
        if chunk.startswith(b"\r\n"):
            chunk = chunk[2:]
        if chunk.endswith(b"\r\n"):
            chunk = chunk[:-2]
        head, sep, data = chunk.partition(b"\r\n\r\n")
        if not sep:
            continue
        name = None
        filename = None
        for line in head.decode("utf-8", "replace").split("\r\n"):
            if line.lower().startswith("content-disposition:"):
                for item in line.split(";"):
                    item = item.strip()
                    if item.startswith('name="'):
                        name = item[6:-1]
                    elif item.startswith('filename="'):
                        filename = item[10:-1]
        if name:
            parts[name] = (filename, data)
    return parts


class Handler(BaseHTTPRequestHandler):
    model = None  # set in main

    def log_message(self, fmt, *args):  # keep the log readable
        sys.stderr.write("stt_server: %s\n" % (fmt % args))

    def do_POST(self):
        if self.path.split("?")[0] not in ("/v1/audio/transcriptions", "/audio/transcriptions"):
            return self._json(404, {"error": "no such route"})
        ctype = self.headers.get("Content-Type", "")
        if "multipart/form-data" not in ctype or "boundary=" not in ctype:
            return self._json(400, {"error": "multipart/form-data expected"})
        boundary = ctype.split("boundary=", 1)[1].strip().encode()
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length)
        parts = parse_multipart(body, boundary)
        if "file" not in parts:
            return self._json(400, {"error": "no file field"})
        wav = parts["file"][1]
        language = None
        if "language" in parts:
            language = parts["language"][1].decode("utf-8", "replace").strip() or None
        t0 = time.time()
        try:
            segments, info = self.model.transcribe(
                wav_to_array(wav), language=language, beam_size=1)
            text = "".join(s.text for s in segments).strip()
        except Exception as e:  # a bad WAV must be a 400, not a hang
            return self._json(400, {"error": f"transcription failed: {e}"})
        print(f"stt_server: {len(wav)} B wav, lang={info.language} "
              f"({info.language_probability:.2f}), {time.time() - t0:.2f}s -> {text!r}",
              flush=True)
        return self._json(200, {"text": text})

    def _json(self, status, obj):
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default="127.0.0.1",
                    help="interface to bind; use the LAN address the "
                         "gadget can reach (default: 127.0.0.1)")
    ap.add_argument("--port", type=int, default=8771)
    ap.add_argument("--model", default="small",
                    help="faster-whisper model to load (default: small)")
    args = ap.parse_args()

    from faster_whisper import WhisperModel
    print(f"stt_server: loading faster-whisper '{args.model}'...", flush=True)
    Handler.model = WhisperModel(args.model, device="cpu", compute_type="int8")
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"stt_server: listening on http://{args.host}:{args.port}/v1/audio/transcriptions",
          flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
