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

"""Re-transcribe a gadget voice note on the VM (the "local" tier).

When the gadget sends a voice turn, the platform delivers a WAV file of
the recording to the Muse VM along with its own transcript. That
built-in transcript is unreliable for far-field, short, non-English
speech (it can come back in the wrong language entirely). This tool is
the local tier's second opinion: it re-transcribes the delivered WAV
with faster-whisper running on the VM, and the session treats this
output — not the platform transcript — as what the user said. See
README.md in this directory and docs/voice-transcription.md for how
the four transcription tiers fit together.

One wrinkle: the delivered WAV carries an *unfinalized* streaming
header (the data chunk declares 0xFFFFFFFF bytes, the frame count is a
0x7FFFFFFF placeholder), which crashes strict WAV readers. load_pcm16
therefore locates the data chunk manually and trusts the bytes that
are actually there. Well-formed WAV files work too.

The audio is expected to be 16 kHz mono PCM16, which is what the
gadget records. Output is two lines: the detected language and its
probability, then the transcript.

Usage:
    transcribe_gadget_voice.py NOTE.wav [--model small]
                               [--fallback-model large-v3-turbo]
                               [--language zh] [--threshold 0.5]

Defaults can also come from the environment: MUSE_ASR_MODEL and
MUSE_ASR_FALLBACK_MODEL. The fallback model re-runs only when the
primary model's language confidence is below --threshold, and its
result wins only if its confidence is higher.
"""

import argparse
import os
import struct
import sys

import numpy as np

UNFINALIZED = 0xFFFFFFFF


def load_pcm16(path):
    """Reads a PCM16 WAV as float32 samples in [-1, 1).

    Tolerates the platform's unfinalized streaming header: when the
    data chunk declares 0xFFFFFFFF bytes, everything up to EOF is
    audio. A smaller declared size is honoured, and a trailing odd
    byte (half a sample) is dropped.
    """
    with open(path, "rb") as f:
        raw = f.read()
    i = raw.find(b"data")
    if i < 0:
        raise ValueError("no data chunk")
    declared = struct.unpack("<I", raw[i + 4 : i + 8])[0]
    body = raw[i + 8 :]
    if declared != UNFINALIZED and declared < len(body):
        body = body[:declared]
    body = body[: len(body) // 2 * 2]
    return np.frombuffer(body, dtype=np.int16).astype(np.float32) / 32768.0


def transcribe(model, audio, language):
    segments, info = model.transcribe(audio, language=language, beam_size=1)
    text = "".join(s.text for s in segments)
    return text, info.language, info.language_probability


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("wav", help="voice-note WAV delivered by the platform")
    ap.add_argument("--model", default=os.environ.get("MUSE_ASR_MODEL", "small"),
                    help="primary faster-whisper model (default: small; "
                         "env MUSE_ASR_MODEL)")
    ap.add_argument("--fallback-model",
                    default=os.environ.get("MUSE_ASR_FALLBACK_MODEL",
                                           "large-v3-turbo"),
                    help="model to retry with on low confidence "
                         "(default: large-v3-turbo; env MUSE_ASR_FALLBACK_MODEL; "
                         "empty string disables)")
    ap.add_argument("--language", default=None,
                    help="ISO language code to force (default: auto-detect)")
    ap.add_argument("--threshold", type=float, default=0.5,
                    help="language probability below which the fallback "
                         "model runs (default: 0.5)")
    args = ap.parse_args(argv)

    try:
        audio = load_pcm16(args.wav)
    except (OSError, ValueError) as e:
        print(f"transcribe_gadget_voice: cannot read {args.wav}: {e}",
              file=sys.stderr)
        return 2

    from faster_whisper import WhisperModel

    model = WhisperModel(args.model, device="cpu", compute_type="int8")
    text, lang, prob = transcribe(model, audio, args.language)

    if args.fallback_model and args.fallback_model != args.model \
            and prob < args.threshold:
        fb = WhisperModel(args.fallback_model, device="cpu",
                          compute_type="int8")
        fb_text, fb_lang, fb_prob = transcribe(fb, audio, args.language)
        if fb_prob > prob:
            text, lang, prob = fb_text, fb_lang, fb_prob

    print(f"lang={lang} p={prob:.2f}")
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
