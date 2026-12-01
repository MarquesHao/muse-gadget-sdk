# Copyright (c) Meta Platforms, Inc. and affiliates.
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

"""The 1.75C send-path voice processing (muse_voice.c, 1123r).

The block between the SEND_DSP_EXTRACT markers — the streaming
STFT/Wiener noise-suppression stage that runs only on what a note or
a wake turn sends to Muse — is extracted verbatim, compiled on the
host and driven with synthetic signals: stationary noise must come
out well down, a tone that arrives after the noise seed must pass
nearly intact, the stage must be length-preserving in odd chunk
sizes, and silence and full-scale input must stay finite and in
range. Source invariants pin the wiring: the stage, its reset points
and the take() hook all sit under the board's config gate, the wake
detector's feed in idle_capture() is untouched, the bench switch
exists on the console, and the gadget overlay carries the owner's
default volume of 50.
"""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VOICE = ROOT / "components" / "muse" / "muse_voice.c"
INPUT = ROOT / "components" / "muse" / "muse_input.c"
OVERLAY = ROOT / "devices" / "sdkconfig.muse-gadget-v1"
GATE = "#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C"

DRIVER = r"""
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ==== extracted block goes here ==== */
__BLOCK__
/* ==== end of extracted block ==== */

static send_dsp_t d;
static uint32_t lcg = 12345u;

static float frand(void)
{
    lcg = lcg * 1664525u + 1013904223u;
    return (float)((lcg >> 9) & 0xFFFF) / 32768.0f - 1.0f;
}

/* Push n samples through the stage in chunk-sized pieces; returns
 * the RMS of the last `tail` output samples and counts everything. */
static double run(const int16_t *in, long n, int chunk, long tail,
                  long *total_out, int *bad)
{
    static int16_t outbuf[4096];
    double acc = 0.0;
    long produced = 0;
    *bad = 0;
    for (long i = 0; i < n; i += chunk) {
        int c = (int)(n - i < chunk ? n - i : chunk);
        send_dsp_run(&d, in + i, outbuf, (size_t)c);
        for (int j = 0; j < c; j++) {
            produced++;
            if (produced > n - tail) {
                acc += (double)outbuf[j] * outbuf[j];
            }
        }
    }
    *total_out = produced;
    return sqrt(acc / (double)tail) / 32768.0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    static int16_t buf[16000 * 3];
    long total = 0;
    int bad = 0;
    if (!strcmp(argv[1], "noise")) {
        /* 2 s of stationary noise; the last 0.5 s must be well down. */
        for (int i = 0; i < 32000; i++) buf[i] = (int16_t)(frand() * 0.05f * 32767.0f);
        send_dsp_reset(&d);
        double in_rms = 0.0;
        for (int i = 24000; i < 32000; i++) in_rms += (double)buf[i] * buf[i];
        in_rms = sqrt(in_rms / 8000.0) / 32768.0;
        double out_rms = run(buf, 32000, 320, 8000, &total, &bad);
        printf("in=%.5f out=%.5f ratio_db=%.2f total=%ld bad=%d\n",
               in_rms, out_rms, 20.0 * log10(out_rms / in_rms), total, bad);
    } else if (!strcmp(argv[1], "tone")) {
        /* Noise alone seeds the stage (0.5 s), then a 1 kHz tone joins
         * it for 1.5 s: the tone must survive in the last 0.5 s. */
        for (int i = 0; i < 32000; i++) {
            float v = frand() * 0.02f;
            if (i >= 8000) v += 0.10f * sinf(2.0f * (float)M_PI * 1000.0f * (float)i / 16000.0f);
            buf[i] = (int16_t)(v * 32767.0f);
        }
        send_dsp_reset(&d);
        /* Reference: the same tail without the stage. */
        double ref = 0.0;
        for (int i = 24000; i < 32000; i++) ref += (double)buf[i] * buf[i];
        ref = sqrt(ref / 8000.0) / 32768.0;
        double out_rms = run(buf, 32000, 320, 8000, &total, &bad);
        printf("ref=%.5f out=%.5f ratio_db=%.2f total=%ld bad=%d\n",
               ref, out_rms, 20.0 * log10(out_rms / ref), total, bad);
    } else if (!strcmp(argv[1], "len")) {
        /* Odd chunk sizes: output count must equal input count. */
        for (int i = 0; i < 10007; i++) buf[i] = (int16_t)(frand() * 0.05f * 32767.0f);
        send_dsp_reset(&d);
        run(buf, 10007, 137, 1, &total, &bad);
        printf("total=%ld want=10007\n", total);
    } else if (!strcmp(argv[1], "silence")) {
        memset(buf, 0, sizeof(int16_t) * 16000);
        send_dsp_reset(&d);
        double out_rms = run(buf, 16000, 320, 16000, &total, &bad);
        printf("out=%.8f total=%ld bad=%d\n", out_rms, total, bad);
    } else if (!strcmp(argv[1], "impulse")) {
        /* An impulse at sample 0 must come out at full amplitude,
         * delayed by the pipeline's 511 samples (measured): the head
         * is delayed, not lost (WOLA normalization restores it). */
        memset(buf, 0, sizeof(int16_t) * 16000);
        buf[0] = 20000;
        send_dsp_reset(&d);
        static int16_t ob[4096];
        int at = -1;
        long val = 0;
        for (long i = 0; i < 16000 && at < 0; i += 320) {
            send_dsp_run(&d, buf + i, ob, 320);
            for (int j = 0; j < 320; j++) {
                if (ob[j] > 3000) { at = (int)(i + j); val = ob[j]; break; }
            }
        }
        printf("at=%d val=%ld\n", at, val);
    } else if (!strcmp(argv[1], "loud")) {
        for (int i = 0; i < 32000; i++)
            buf[i] = (int16_t)(0.99f * 32767.0f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / 16000.0f));
        send_dsp_reset(&d);
        static int16_t ob[4096];
        long mx = 0;
        for (long i = 0; i < 32000; i += 320) {
            send_dsp_run(&d, buf + i, ob, 320);
            for (int j = 0; j < 320; j++) {
                long a = ob[j] < 0 ? -(long)ob[j] : ob[j];
                if (a > mx) mx = a;
            }
        }
        printf("max=%ld\n", mx);
    } else {
        return 2;
    }
    return 0;
}
"""


def extract_block() -> str:
    text = VOICE.read_text()
    begin = text.index("/* SEND_DSP_EXTRACT_BEGIN */")
    end = text.index("/* SEND_DSP_EXTRACT_END */")
    return text[begin:end]


class SendDspNative(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="senddsp-")
        src = Path(cls.tmp) / "driver.c"
        src.write_text(DRIVER.replace("__BLOCK__", extract_block()))
        cls.exe = str(Path(cls.tmp) / "driver")
        cc = os.environ.get("CC", "cc")
        cmd = f"{cc} -O2 -std=c11 -Wall -Wextra -o {shlex.quote(cls.exe)} {shlex.quote(str(src))} -lm"
        subprocess.run(cmd, shell=True, check=True, capture_output=True, text=True)

    def run_driver(self, mode: str) -> dict:
        out = subprocess.run([self.exe, mode], check=True, capture_output=True, text=True).stdout
        fields = {}
        for tok in out.split():
            if "=" in tok:
                k, v = tok.split("=", 1)
                fields[k] = v
        return fields

    def test_stationary_noise_is_suppressed(self):
        f = self.run_driver("noise")
        # Measured -6.09 dB on the pinned LCG noise; -5 leaves margin
        # for float differences across host compilers.
        self.assertLess(float(f["ratio_db"]), -5.0)
        self.assertEqual(int(f["total"]), 32000)

    def test_tone_after_seed_survives(self):
        f = self.run_driver("tone")
        self.assertGreater(float(f["ratio_db"]), -4.0)
        self.assertEqual(int(f["total"]), 32000)

    def test_length_preserving_odd_chunks(self):
        f = self.run_driver("len")
        self.assertEqual(int(f["total"]), 10007)

    def test_silence_stays_silent(self):
        f = self.run_driver("silence")
        self.assertEqual(float(f["out"]), 0.0)

    def test_full_scale_stays_in_range(self):
        f = self.run_driver("loud")
        self.assertLessEqual(int(f["max"]), 32767)

    def test_head_is_delayed_not_lost(self):
        f = self.run_driver("impulse")
        self.assertEqual(int(f["val"]), 20000)
        self.assertGreaterEqual(int(f["at"]), 507)
        self.assertLessEqual(int(f["at"]), 515)


class SendDspWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.voice = VOICE.read_text()
        cls.input = INPUT.read_text()

    def test_block_and_hooks_under_board_gate(self):
        gate_at = self.voice.index(GATE)
        block_at = self.voice.index("SEND_DSP_EXTRACT_BEGIN")
        self.assertLess(gate_at, block_at)
        self.assertIn("pcm = send_dsp_maybe(pcm);", self.voice)
        # Every recording entry takes a fresh noise estimate:
        # record(), record_wake() and (1123v) record_followup().
        self.assertEqual(self.voice.count("/* fresh noise estimate"), 3)

    def test_wake_feed_untouched(self):
        idle = self.voice[self.voice.index("static void idle_capture(void)"):]
        idle = idle[: idle.index("\n}\n")]
        self.assertIn("muse_wake_offer(s_chunk", idle)
        self.assertNotIn("send_dsp", idle)

    def test_console_switch(self):
        self.assertIn('"send.dsp="', self.input)
        self.assertIn("muse_voice_send_dsp_set", self.input)
        self.assertIn("muse_voice_send_dsp_print_status", self.input)

    def test_default_volume_50_in_overlay(self):
        self.assertIn("CONFIG_MUSE_DEFAULT_VOLUME=50", OVERLAY.read_text())


if __name__ == "__main__":
    unittest.main()
