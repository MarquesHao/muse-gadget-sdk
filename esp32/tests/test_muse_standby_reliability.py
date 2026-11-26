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

"""Standby reliability: the entry chain gets a paper trail, and
leaving standby returns to the page it took over from (Hugh,
2026-11-24).

Hugh: at the 10% screensaver brightness the screen sometimes
showed nothing at all — not dim, absent — and sometimes standby
engaged fine. "Sometimes" is not a diagnosis, so the entry chain
(plugged from the PMU, the posture latch, the idle due, the active
veto, the pairing prompt's reset) is made observable instead of
guessed at:

* check_sleep logs the decider's input mask, the live tilt and
  the arming/grace ages whenever the mask or the state changes
  (plus a heartbeat while arming) — the "sdiag" lines;
* when the plain auto-sleep fires with the switch on, a "miss"
  line records the veto bits and the tilt at that moment;
* the pairing-prompt branch — which holds the decider reset —
  logs its veto once per streak;
* the bench can sweep the entry cone hands-free: ">imu.tilt=<deg>"
  feeds the posture latch a synthetic still sample at that tilt
  (the latch and the decider still run for real on it), and
  muse_imu_tilt_deg reports the live angle for the log.

And leaving standby: entry snaps the tileview to the face, and
the exit used to strand the user there. Entry now remembers the
tile it took over from and the exit returns to it — for every
entry path, since they all publish through muse_state_standby —
unless something else deliberately moved the tileview meanwhile.
The bench reads the result with ">ui.page".

The decider's contract itself is pinned in test_muse_standby.py;
these are the wiring pins around it.
"""

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
INPUT_C = (MUSE / "muse_input.c").read_text()
UI_C = (MUSE / "muse_ui.c").read_text()
IMU_C = (MUSE / "muse_imu.c").read_text()
IMU_H = (MUSE / "muse_imu.h").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class DecisionLogTest(unittest.TestCase):
    def test_the_decider_inputs_are_logged_on_change(self):
        helper = segment(INPUT_C, "static void sdiag(", "\n}\n")
        self.assertIn("sdiag P%d U%d D%d A%d S%d W%d tilt %.1f", helper)
        self.assertIn("muse_imu_tilt_deg(&tilt)", helper)
        self.assertIn("s_standby.arm_valid", helper)
        self.assertIn("s_standby.grace_valid", helper)

    def test_the_log_rides_every_tick(self):
        self.assertIn("sdiag(&in, st,", INPUT_C)

    def test_a_missed_entry_names_its_veto(self):
        self.assertIn("sdiag miss: plain auto-sleep with standby on (P%d U%d tilt %.1f, meet %d)", INPUT_C)

    def test_the_pairing_prompt_veto_is_logged_once_per_streak(self):
        self.assertIn("sdiag veto=pairing-prompt", INPUT_C)
        self.assertIn("s_sdiag_prompt_logged", INPUT_C)


class TiltInjectionTest(unittest.TestCase):
    def test_the_tilt_readout_exists(self):
        self.assertIn("bool muse_imu_tilt_deg(float *deg);", IMU_H)
        fn = segment(IMU_C, "bool muse_imu_tilt_deg(float *deg)", "\n}\n")
        self.assertIn("acosf(cos_down)", fn)

    def test_the_bench_can_synthesize_a_still_tilt(self):
        self.assertIn("void muse_imu_bench_tilt(float deg);", IMU_H)
        sample = segment(IMU_C, "static void sample(void)", "\n    float mag")
        self.assertIn("s_bench_tilt >= 0.0f", sample)
        self.assertIn("s_g[0] = cosf(rad);", sample)

    def test_the_console_hook_drives_it(self):
        hook = segment(INPUT_C, 'if (!strncmp(line, "imu.tilt=", 9))', "\n    if (!strncmp(line, \"standby=\"")
        self.assertIn("muse_imu_bench_tilt(deg);", hook)
        self.assertIn("muse_imu_bench_tilt(-1.0f);", hook)


class PageRestoreTest(unittest.TestCase):
    def test_entry_remembers_the_tile_before_the_snap(self):
        tick = segment(UI_C, "static bool standby_face_tick(", "\n    if (!s_standby_shown)")
        entry = segment(tick, "if (on && !s_standby_shown)", "chrome_off_face_apply(true);")
        self.assertIn("s_standby_prev_tile = s_tv ? lv_tileview_get_tile_active(s_tv) : NULL;", entry)
        self.assertLess(entry.index("s_standby_prev_tile"), entry.index("muse_ui_show_face();"))

    def test_exit_returns_to_the_remembered_tile(self):
        tick = segment(UI_C, "static bool standby_face_tick(", "\n    return true;\n}")
        self.assertIn("lv_tileview_set_tile(s_tv, s_standby_prev_tile, LV_ANIM_OFF);", tick)
        self.assertIn("lv_tileview_get_tile_active(s_tv) == s_face", tick)
        self.assertIn("s_standby_prev_tile = NULL;", tick)

    def test_the_bench_can_read_the_active_tile(self):
        self.assertIn("muse_ui_bench_page_probe();", INPUT_C)
        self.assertIn('@page tile %s, sub %d', UI_C)


class EntryConeTest(unittest.TestCase):
    """The entry cone, widened on measured evidence (1123m): the
    gadget rests at 24 degrees on a desk, so the old 25 degree
    cone left under a degree of margin and placement decided
    whether standby ever engaged. The pins below keep a real
    margin over the measured posture and the hysteresis band
    up to the exit angle."""

    def _cone_deg(self, name):
        import math, re
        m = re.search(r"#define %s ([0-9.]+)f" % name, IMU_C)
        self.assertIsNotNone(m, name)
        return math.degrees(math.acos(float(m.group(1))))

    def test_the_entry_cone_clears_the_measured_resting_tilt(self):
        enter = self._cone_deg("UPRIGHT_COS")
        self.assertAlmostEqual(enter, 32.0, delta=0.3)
        # Worst measured resting sample was 24.5 degrees; the
        # cone must clear it by at least 5 degrees.
        self.assertGreaterEqual(enter - 24.5, 5.0)

    def test_the_exit_angle_and_hysteresis_band_hold(self):
        enter = self._cone_deg("UPRIGHT_COS")
        leave = self._cone_deg("TILTED_COS")
        self.assertAlmostEqual(leave, 40.0, delta=0.3)
        self.assertGreaterEqual(leave - enter, 6.0)


if __name__ == "__main__":
    unittest.main()
