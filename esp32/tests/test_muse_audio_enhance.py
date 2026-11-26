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

"""Mic enhancement round (2026-11-20): the downward expander inside the
1.75C DSP block, and the wiring of the WebRTC NS around it.

The expander is compiled out of the same MIC_DSP_EXTRACT block as the
rest of the voice DSP and driven with scripted chunk sequences:
speech establishes the AGC's gain, deep quiet must duck toward the
floor once the hold expires, a loud onset after full ducking must
come back within the chunk (the intra-chunk snap), a short gap must
be bridged by the hold untouched, and steady soft speech above the
threshold must not be ducked at all. With the expander off the block
must be bit-identical to itself — the toggle is a pure no-op.

The NS itself is esp-sr's WebRTC code and is not host-compiled here;
what is pinned is the wiring: the dependency is gated to this board,
ns_pro is created and fed ahead of the DSP block in the read path,
the console commands exist under the same gate, and the expander's
constants live inside the extracted block like every other tuning
constant.
"""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AUDIO = ROOT / "components" / "muse" / "muse_audio.c"
AUDIO_H = ROOT / "components" / "muse" / "muse_audio.h"
INPUT = ROOT / "components" / "muse" / "muse_input.c"
YML = ROOT / "components" / "muse" / "idf_component.yml"
GATE = "#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C"

DRIVER = r"""
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ==== extracted block goes here ==== */
__BLOCK__
/* ==== end of extracted block ==== */

static mic_dsp_t d;
static double phase;

/* One chunk of sine at the given RMS (dBFS); returns its output RMS. */
static double chunk(double rms_db, double freq)
{
    double amp = 32768.0 * pow(10.0, rms_db / 20.0) * sqrt(2.0);
    double acc = 0.0;
    for (int i = 0; i < 320; i++) {
        float x = (float)(amp * sin(phase));
        phase += 2.0 * M_PI * freq / 16000.0;
        float y = mic_dsp_post(&d, x, i, 320);
        acc += (double)y * y;
    }
    mic_dsp_chunk_end(&d);
    return 20.0 * log10(sqrt(acc / 320.0) / 32768.0);
}

static void setup(int exp_on)
{
    mic_dsp_reset(&d, 16000.0f);
    mic_dsp_exp_set(&d, exp_on != 0);
    phase = 0.0;
}

/* duck <on>: speech, then deep quiet; print the last quiet chunk. */
static void duck(int on)
{
    setup(on);
    for (int c = 0; c < 30; c++) chunk(-22.0, 440.0);
    double last = 0.0;
    for (int c = 0; c < 80; c++) last = chunk(-70.0, 330.0);
    printf("%.3f\n", last);
}

/* onset <on>: speech, deep quiet (full duck), one loud chunk back. */
static void onset(int on)
{
    setup(on);
    for (int c = 0; c < 30; c++) chunk(-22.0, 440.0);
    for (int c = 0; c < 80; c++) chunk(-70.0, 330.0);
    printf("%.3f\n", chunk(-16.0, 440.0));
}

/* hold <on>: speech, a 200 ms gap (inside the 400 ms hold), speech. */
static void hold(int on)
{
    setup(on);
    for (int c = 0; c < 30; c++) chunk(-22.0, 440.0);
    for (int c = 0; c < 10; c++) chunk(-70.0, 330.0);
    printf("%.3f\n", chunk(-22.0, 440.0));
}

/* soft <on>: steady soft speech above the expander threshold. */
static void soft(int on)
{
    setup(on);
    double last = 0.0;
    for (int c = 0; c < 200; c++) last = chunk(-40.0, 440.0);
    printf("%.3f\n", last);
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "duck") == 0) {
        duck(atoi(argv[2]));
    } else if (argc >= 3 && strcmp(argv[1], "onset") == 0) {
        onset(atoi(argv[2]));
    } else if (argc >= 3 && strcmp(argv[1], "hold") == 0) {
        hold(atoi(argv[2]));
    } else if (argc >= 3 && strcmp(argv[1], "soft") == 0) {
        soft(atoi(argv[2]));
    } else {
        return 2;
    }
    return 0;
}
"""


def extract_block(source: str) -> str:
    begin = source.index("/* MIC_DSP_EXTRACT_BEGIN */")
    end = source.index("/* MIC_DSP_EXTRACT_END */")
    return source[begin:end]


class ExpanderTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = AUDIO.read_text(encoding="utf-8")
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        src = Path(cls.temp.name) / "mic_enh.c"
        src.write_text(DRIVER.replace("__BLOCK__", extract_block(cls.source)),
                       encoding="utf-8")
        cls.binary = Path(cls.temp.name) / "mic_enh"
        result = subprocess.run(
            [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra",
             "-Werror", str(src), "-o", str(cls.binary), "-lm"],
            capture_output=True, text=True, timeout=60,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_driver(self, mode: str, on: int) -> float:
        result = subprocess.run([str(self.binary), mode, str(on)],
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return float(result.stdout.strip())

    def test_duck_reaches_toward_the_floor(self) -> None:
        off = self.run_driver("duck", 0)
        on = self.run_driver("duck", 1)
        # Deep quiet, hold long expired: the expander must be most of
        # the way to its -9 dB floor.
        self.assertLess(on, off - 6.0)
        self.assertGreater(on, off - 11.0)

    def test_onset_snaps_back_within_the_chunk(self) -> None:
        off = self.run_driver("onset", 0)
        on = self.run_driver("onset", 1)
        # A loud onset after full ducking loses at most ~1.5 dB: the
        # snap retargets the ramp after ~40 samples, it does not wait
        # for the chunk end like the AGC's own one-chunk lag.
        self.assertGreater(on, off - 1.5)

    def test_hold_bridges_a_short_gap(self) -> None:
        off = self.run_driver("hold", 0)
        on = self.run_driver("hold", 1)
        self.assertAlmostEqual(on, off, delta=0.5)

    def test_soft_speech_is_not_ducked(self) -> None:
        off = self.run_driver("soft", 0)
        on = self.run_driver("soft", 1)
        self.assertAlmostEqual(on, off, delta=1.0)


class WiringTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.audio = AUDIO.read_text(encoding="utf-8")
        cls.audio_h = AUDIO_H.read_text(encoding="utf-8")
        cls.input = INPUT.read_text(encoding="utf-8")
        cls.yml = YML.read_text(encoding="utf-8")

    def test_ns_dependency_is_gated_to_this_board(self) -> None:
        self.assertIn("espressif/esp-sr:", self.yml)
        i = self.yml.index("espressif/esp-sr:")
        self.assertIn('waveshare_s3_175c', self.yml[i:i + 300])

    def test_ns_is_created_and_fed_ahead_of_the_dsp_block(self) -> None:
        read = self.audio[self.audio.index("esp_err_t muse_audio_read"):]
        self.assertIn("ns_pro_create(10, s_ns_mode, MUSE_AUDIO_RATE)", self.audio)
        self.assertIn("ns_process(s_ns_handle, s_ns_stage, s_ns_done)", self.audio)
        # In the read path the NS feed precedes the DSP block's call on
        # the enhanced path: cleaned samples in, DSP over them.
        self.assertLess(read.index("mic_ns_feed(q)"),
                        read.index("mic_dsp_post(&s_mic_dsp, (float)s_in_mono[i]"))
        # And the whole enhanced path sits under the board gate.
        self.assertLess(read.index(GATE), read.index("mic_ns_feed(q)"))

    def test_expander_constants_live_in_the_block(self) -> None:
        block = extract_block(self.audio)
        for name in ("MIC_EXP_THRESHOLD_DBFS", "MIC_EXP_FLOOR_DB",
                     "MIC_EXP_HOLD_CHUNKS", "MIC_EXP_DUCK", "MIC_EXP_SNAP_MIN",
                     "MIC_EXP_SNAP_RESTORE"):
            self.assertEqual(self.audio.count("#define " + name), 1, name)
            self.assertIn("#define " + name, block, name)
        self.assertIn("mic_dsp_exp_set", block)

    def test_raw_capture_is_voice_serviced(self) -> None:
        # The voice task owns the mic: the console only queues a
        # request, the voice loop runs the capture when idle, one
        # second of PSRAM at a time (a whole-take buffer does not fit
        # the voice task's working state).
        voice = (ROOT / "components" / "muse" / "muse_voice.c").read_text(encoding="utf-8")
        self.assertIn("muse_voice_request_raw_capture", self.input)
        self.assertNotIn("muse_audio_raw_capture(atoi", self.input)
        self.assertIn("muse_audio_raw_capture(seconds)", voice)
        cap = self.audio[self.audio.index("void muse_audio_raw_capture"):]
        self.assertIn("heap_caps_malloc(MUSE_AUDIO_RATE * CHANNELS * sizeof(int16_t), MUSE_BIG_CAPS)", cap)

    def test_setters_only_record_intent(self) -> None:
        # No console setter may touch the DSP state or a handle: the
        # reader applies everything at a chunk edge.
        exp_set = self.audio[self.audio.index("void muse_audio_mic_exp_set"):]
        exp_set = exp_set[:exp_set.index("}")]
        self.assertIn("s_exp_want_on = on", exp_set)
        self.assertNotIn("mic_dsp_exp_set", exp_set)
        self.assertIn("s_ns_recreate_mode = mode", self.audio)

    def test_console_commands_exist_under_the_gate(self) -> None:
        gate_at = self.input.index(GATE, self.input.index("meet.clear"))
        for cmd in ("mic.ns=", "mic.nsmode=", "mic.exp=", "mic.dsp", "mic.raw="):
            self.assertIn(cmd, self.input)
            self.assertLess(gate_at, self.input.index(cmd))

    def test_header_declares_the_controls(self) -> None:
        for fn in ("muse_audio_mic_ns_set", "muse_audio_mic_ns_mode_set",
                   "muse_audio_mic_exp_set", "muse_audio_mic_print_status",
                   "muse_audio_raw_capture"):
            self.assertIn(fn, self.audio_h)
            self.assertIn(fn, self.audio)


if __name__ == "__main__":
    unittest.main()
