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

"""Charging-and-upright standby (Hugh, 2026-11-22; face and audit
follow-ups 2026-11-23).

At the idle timeout, a gadget that is plugged in and standing
upright must not go dark: it shows the Zzz sequence Hugh approved
(the lying-down sleeping picture, only the Z's moving) at the
standby brightness (a Sleep-page setting, 50% by default) until
it is unplugged, picked up, touched or pressed, or something
active (a call, a recording, a turn) needs the screen. The pins
here:

* muse_standby_core.c decides, with no IDF in it — exercised for
  real by the compiled harness (3 s arming hold, immediate exits,
  1.5 s of grace for a lost upright, and the 6 s due grace: due and
  plugged but not yet upright holds the sleep while the posture
  latch settles, instead of sleeping on the first due tick);
* check_sleep feeds it (plugged from the PMU's USB state, upright
  from muse_imu, due from the same idle test auto-sleep uses, a
  meeting recording or its end-confirm as active — the meeting
  ask state is NOT active) and defers the normal sleep while the
  decider holds or is on;
* an auto-slept gadget that is plugged in and stood up in the dark
  wakes into standby (the decider is fed a wake candidate); a
  manual sleep is fed as asleep and stays dark;
* the frame resolver shows V_STANDBY (frames/standby) while
  muse_state_standby() — a recording keeps V_REST (poses/rest.jpg) —
  and update_sleep holds the brightness at the standby setting's
  percentage of the user's brightness — the picture itself does
  not move at all (only the Z's move);
* the Sleep page carries the feature's own controls: a switch
  (off = the decider is never fed and the sleep is a plain
  auto-sleep) and the brightness slider (10–100%), both persisted
  in NVS like every other setting and read live;
* the same page also carries the screen's own brightness slider
  (restored 2026-11-23, Hugh): it had only ever lived on the
  Sound page, so once this page was renamed to Screen it read as
  deleted; the restored slider drives the one shared brightness
  setting — the quick tile follows it, and it follows the quick
  tile — in its own group above the screensaver group;
* the same page's "Standby now" button files a one-shot request
  through muse_state; check_sleep forces the decider on with it —
  the plug and posture gates skipped, the poke count at entry as
  the interaction test — and refuses it while the switch is off,
  where the button also sits greyed;
* the posture latch is desensitised: a bad sample (a knock's
  magnitude spike, a moment past the exit angle) only starts a
  clock — the latch drops solely when the bad condition persists
  LATCH_HOLD_MS, so light knocks never end standby;
* there is no pixel renderer anymore: muse_ui.c and the component
  build must not mention muse_pixel at all;
* posture comes from the 1.75C's QMI8658 through Waveshare's own
  component, wired in that board's init only.

Posture feel and the still's look are Hugh's to judge on the real
gadget; the bench can only force the decider (">standby=on") and
read the sensor (">imu").
"""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
CORE_H = (MUSE / "muse_standby_core.h").read_text()
INPUT_C = (MUSE / "muse_input.c").read_text()
UI_C = (MUSE / "muse_ui.c").read_text()
IMU_C = (MUSE / "muse_imu.c").read_text()
BOARD_C = (MUSE / "boards" / "board_waveshare_s3_175c.c").read_text()
CMAKE = (MUSE / "CMakeLists.txt").read_text()
MANIFEST = (MUSE / "idf_component.yml").read_text()
FRAMES_C = (MUSE / "muse_frames.c").read_text()
SETTINGS_C = (MUSE / "muse_settings.c").read_text()
SETTINGS_H = (MUSE / "muse_settings.h").read_text()
SETTINGS_UI_C = (MUSE / "muse_settings_ui.c").read_text()
CORE_C = (MUSE / "muse_standby_core.c").read_text()
STATE_C = (MUSE / "muse_state.c").read_text()
STATE_H = (MUSE / "muse_state.h").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class DeciderHarnessTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.binary = Path(cls.temp.name) / "muse_standby"
        cc = shlex.split(os.environ.get("CC", "cc"))
        compiled = subprocess.run(
            [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(MUSE),
             str(ROOT / "tests" / "muse_standby_harness.c"),
             str(MUSE / "muse_standby_core.c"),
             "-o", str(cls.binary)],
            capture_output=True, text=True,
        )
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def test_decider_contract(self):
        env = {**os.environ,
               "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
               "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
        ran = subprocess.run([str(self.binary)], capture_output=True, text=True, env=env)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(ran.stdout.strip(), "PASS muse_standby", ran.stdout + ran.stderr)
        self.assertEqual(ran.stderr, "", ran.stderr)

    def test_decider_and_imu_are_compiled_into_the_firmware(self):
        self.assertIn('"muse_standby_core.c"', CMAKE)
        self.assertIn('"muse_imu.c"', CMAKE)


class FeedingTest(unittest.TestCase):
    def test_check_sleep_feeds_the_decider_and_defers_sleep(self):
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        self.assertIn("muse_standby_tick(&s_standby, &in,", body)
        self.assertIn(".plugged = muse_state_power().usb", body)
        self.assertIn(".upright = muse_imu_upright()", body)
        self.assertIn("muse_state_recording()", body)
        # HOLD and ON both skip the auto-sleep below them.
        self.assertIn("if (st != MUSE_STANDBY_OFF)", body)

    def test_leaving_standby_restarts_the_idle_countdown(self):
        body = segment(INPUT_C, "static void standby_publish(bool on, bool poke)", "\n}\n")
        self.assertIn("muse_state_poke();", body)

    def test_no_sleep_on_the_tick_standby_exits(self):
        # `due` is computed before the decider runs, so it predates
        # the exit poke: without the was_on guard, the tick that
        # leaves standby (a knock flat, an unplug) would fall through
        # and sleep on the spot — the bench caught exactly that
        # (standby off, then "sleeping (auto-sleep)" 1 ms later).
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        self.assertIn("bool was_on = muse_state_standby();", body)
        self.assertIn("if (was_on) {", body)

    def test_an_auto_sleep_may_wake_into_standby_a_manual_one_may_not(self):
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        # Only an auto-sleep offers the wake: the flag is set at the
        # auto-sleep site and cleared whenever the gadget is awake.
        self.assertIn("s_slept_auto = true;", body)
        self.assertIn("s_slept_auto = false;", body)
        self.assertIn("bool wake_candidate = asleep && s_slept_auto;", body)
        self.assertIn(".due = due || wake_candidate,", body)
        self.assertIn(".asleep = asleep && !wake_candidate,", body)
        # And an engagement reached in the dark wakes the gadget.
        self.assertIn('set_asleep(false, "standby wake")', body)

    def test_the_meeting_ask_state_is_not_active(self):
        # The ask prompt ("start the meeting?") must not block
        # standby: only a recording and its end-confirm are active.
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        self.assertIn("meet == MUSE_MEET_UI_RECORDING || meet == MUSE_MEET_UI_CONFIRM", body)
        self.assertNotIn("MUSE_MEET_UI_ASK", body)

    def test_bench_overrides_exist(self):
        self.assertIn('"standby="', INPUT_C)
        self.assertIn('"imu"', INPUT_C)


class PresentationTest(unittest.TestCase):
    def test_brightness_is_the_standby_setting_of_the_users_brightness(self):
        body = segment(UI_C, "static bool update_sleep(void)", "\n}\n")
        self.assertIn("muse_state_standby()", body)
        # The standby brightness is a setting (Sleep page, 50% by
        # default), read live at every entry — no hardcoded constant,
        # no breathing, no drift. Hugh settled the default on the
        # real gadget: 50% read normal, 20% read as all black
        # (2026-11-23).
        self.assertIn("target = target * muse_settings_standby_brightness() / 100;", body)
        self.assertNotIn("target * 50 / 100", body)
        self.assertNotIn("target /= 2;", body)
        self.assertNotIn("sinf", body)

    def test_latch_needs_a_persistent_bad_streak_to_clear(self):
        # A transient knock must not clear the upright latch: the
        # bad condition has to persist LATCH_HOLD_MS first.
        self.assertIn("#define LATCH_HOLD_MS 2000", IMU_C)
        self.assertIn("s_bad_since_us", IMU_C)
        self.assertIn("now - s_bad_since_us >= LATCH_HOLD_MS * 1000LL", IMU_C)
        body = segment(IMU_C, "static void sample(void)", "\n}\n")
        # The immediate clear from the jittery firmware is gone:
        # no bare assignment of the latch outside the hold check
        # and the upright set.
        self.assertNotIn("s_upright = false;   /* in a hand", body)

    def test_standby_shows_the_zzz_sequence(self):
        body = segment(FRAMES_C, "static visual_t resolve_target(void)", "\n}\n")
        self.assertIn("muse_state_standby()", body)
        standby = segment(body, "if (muse_state_standby())", "\n    }\n")
        # Hugh approved the Zzz sequence for standby (2026-11-23):
        # the sleeping picture with only the Z's moving.
        self.assertIn("return V_STANDBY;", standby)
        # The recording keeps its own claim on the plain rest still.
        self.assertIn("if (muse_state_recording())", body)
        recording = segment(body, "if (muse_state_recording())", "\n    }\n")
        self.assertIn("return V_REST;", recording)

    def test_the_standby_tick_owns_the_frame(self):
        body = segment(UI_C, "static bool standby_face_tick(", "\n}\n")
        self.assertIn("chrome_off_face_apply(true);", body)
        # The ring is the frame: standby never hides it (the quickset
        # suite pins the same rule for tiles).
        self.assertNotIn("s_ring", body)
        tick = segment(UI_C, "static void frame_tick(", "#if CONFIG_MUSE_VIDEO")
        self.assertIn("standby_face_tick(mode, mode_t, now)", tick)

    def test_no_pixel_renderer_anywhere(self):
        # Hugh, 2026-11-23: the pixel style goes entirely. The UI,
        # the build and the tree carry no trace of the renderer.
        self.assertNotIn("muse_pixel", UI_C)
        self.assertNotIn("muse_pixel", CMAKE)
        self.assertFalse((MUSE / "muse_pixel.h").exists())
        self.assertFalse((ROOT / "avatar" / "muse_pixel.c").exists())


class StandbySettingsTest(unittest.TestCase):
    """The Sleep page's standby controls (Hugh, 2026-11-23): a switch
    that disables the feature outright and a brightness slider whose
    value replaces the hardcoded percentage, both persisted like
    every other setting."""

    def test_settings_store_the_switch_and_brightness(self):
        # Defaults: standby on, screensaver brightness 20%
        # (Hugh, 2026-11-24: 10%, where his own slider sat, is
        # too dark — the default is 20 now).
        self.assertIn(".standby_on = true,", SETTINGS_C)
        self.assertIn(".standby_bright = 20,", SETTINGS_C)
        # Persisted in NVS under their own keys, loaded at init and
        # clamped to the slider's range.
        self.assertIn('"stby_on"', SETTINGS_C)
        self.assertIn('"stby_br"', SETTINGS_C)
        self.assertIn("s.standby_bright = clampi(s.standby_bright, 10, 100);", SETTINGS_C)
        # The getters and setters are public, like the other settings.
        self.assertIn("bool muse_settings_standby_on(void);", SETTINGS_H)
        self.assertIn("int muse_settings_standby_brightness(void);", SETTINGS_H)
        self.assertIn("void muse_settings_set_standby_on(bool on);", SETTINGS_H)
        self.assertIn("void muse_settings_set_standby_brightness(int pct);", SETTINGS_H)
        setter = segment(SETTINGS_C, "void muse_settings_set_standby_brightness(int pct)", "\n}\n")
        self.assertIn("clampi(pct, 10, 100)", setter)
        self.assertIn('save_u8("stby_br", s.standby_bright);', setter)

    def test_switch_off_gates_the_decider_and_sleeps_plainly(self):
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        gate = segment(body, "if (!muse_settings_standby_on()", "\n    }\n")
        # Off means off: the decider is reset, any standby showing
        # is unpublished, and the due moment is a plain auto-sleep —
        # no wake into standby is offered from it.
        self.assertIn("muse_standby_reset(&s_standby);", gate)
        self.assertIn("standby_publish(false, false);", gate)
        self.assertIn('set_asleep(true, "auto-sleep");', gate)
        # The gate stands before the decider is fed.
        self.assertLess(body.index("muse_settings_standby_on()"),
                        body.index("muse_standby_tick(&s_standby, &in,"))

    def test_sleep_page_carries_the_controls(self):
        build = segment(SETTINGS_UI_C, "static void build_sleep_page(lv_obj_t *tile)", "\n}\n")
        self.assertIn('switch_row(stby_group, TR("Screensaver", "待机屏保"), muse_settings_standby_on(), on_standby_sw)', build)
        self.assertIn('slider(stby_group, TR("Screensaver brightness", "屏保亮度"), 10, 100,', build)
        self.assertIn('TR(LV_SYMBOL_EYE_CLOSE "  Screensaver Now", LV_SYMBOL_EYE_CLOSE "  立即屏保")', build)
        # The idle timer stands as its own item above the group: one
        # timer, two outcomes (Screensaver when plugged and upright,
        # screen off otherwise). Renamed twice 2026-11-23 (Hugh):
        # the superseded user-facing words (常亮, 休眠) are gone from
        # the settings UI entirely.
        self.assertIn('TR("After this long with no activity:", "无操作多久后：")', build)
        self.assertNotIn('"待机"', SETTINGS_UI_C)
        self.assertNotIn("常亮", SETTINGS_UI_C)
        self.assertNotIn("休眠", SETTINGS_UI_C)
        self.assertNotIn("Always On", SETTINGS_UI_C)
        self.assertNotIn('TR("Standby",', SETTINGS_UI_C)
        self.assertNotIn('"  Sleep now"', SETTINGS_UI_C)
        self.assertIn("muse_settings_standby_brightness(), &s_standby_br_val, on_standby_br)", build)
        sw = segment(SETTINGS_UI_C, "static void on_standby_sw(lv_event_t *e)", "\n}\n")
        self.assertIn("muse_settings_set_standby_on(", sw)
        br = segment(SETTINGS_UI_C, "static void on_standby_br(lv_event_t *e)", "\n}\n")
        self.assertIn("muse_settings_set_standby_brightness(v);", br)

    def test_screen_page_carries_both_brightness_sliders(self):
        # Restored 2026-11-23 (Hugh): the page is called Screen, so
        # the screen's own brightness slider belongs on it next to
        # the screensaver's — two sliders, two jobs. The screen one
        # drives the single shared setting (the quick tile reads
        # the same value), in its own group above
        # the screensaver group, and the page tick keeps it showing
        # the current value when the setting moves elsewhere.
        build = segment(SETTINGS_UI_C, "static void build_sleep_page(lv_obj_t *tile)", "\n}\n")
        self.assertIn('slider(disp_group, TR("Screen brightness", "屏幕亮度"), 10, 100,', build)
        self.assertIn("muse_settings_brightness(), &s_scr_br_val, on_screen_bright)", build)
        self.assertIn('slider(stby_group, TR("Screensaver brightness", "屏保亮度"), 10, 100,', build)
        self.assertLess(build.index("s_scr_br_sl = slider(disp_group,"),
                        build.index("stby_group = group(list)"))
        scr = segment(SETTINGS_UI_C, "static void on_screen_bright(lv_event_t *e)", "\n}\n")
        self.assertIn("muse_settings_set_brightness(v);", scr)
        self.assertIn("muse_ui_preview_brightness(v);", scr)
        # The quick tile's brightness slider is the same setting
        # from the other side: built from the getter, saved through
        # the setter — one source, every view follows.
        self.assertIn("lv_slider_set_value(s_qset_bri_sl, muse_settings_brightness(), LV_ANIM_OFF);", UI_C)
        qdone = segment(UI_C, "static void on_quickset_bright_done(lv_event_t *e)", "\n}\n")
        self.assertIn("muse_settings_set_brightness(v);", qdone)
        tick = segment(SETTINGS_UI_C, "static void tick_sleep(void)\n{", "\n}\n")
        self.assertIn("lv_slider_set_value(s_scr_br_sl, b, LV_ANIM_OFF);", tick)

    def test_sound_page_has_no_brightness_slider(self):
        # Removed 2026-11-24 (Hugh): the Sound page carried a
        # brightness slider since the upstream import — it works,
        # but brightness is not a sound setting; the Screen page
        # (and the quick tile) own it. Only the UI copy goes: the
        # shared setting and its setter stay.
        build = segment(SETTINGS_UI_C, "static void build_sound_page(lv_obj_t *tile)", "\nstatic void tick_sound")
        # Exactly one brightness slider survives in this function:
        # the screen_only() fallback's, for boards with neither
        # speaker nor mic, where this page IS the screen page.
        self.assertEqual(build.count('slider(list, TR("Brightness", "亮度")'), 1)
        fallback = segment(build, "if (screen_only()) {", "\n    }\n")
        self.assertIn('slider(list, TR("Brightness", "亮度")', fallback)
        # The Sound page's tick no longer mirrors the setting into
        # a slider that is not there.
        tick = segment(SETTINGS_UI_C, "static void tick_sound(void)", "\n}\n")
        self.assertNotIn("s_bright_sl", tick)
        self.assertNotIn("s_bright_val", tick)
        # The setting itself is untouched: the Screen page slider
        # and the quick tile still drive the one setter.
        self.assertIn("void muse_settings_set_brightness(int pct);", SETTINGS_H)

    def test_bench_drives_the_real_settings(self):
        # The serial bench flips the same persisted setters a finger
        # drives, so the gate and the percentage are provable hands-free.
        self.assertIn('"set.standby="', INPUT_C)
        self.assertIn("muse_settings_set_standby_on(false);", INPUT_C)
        self.assertIn('"set.standbybr="', INPUT_C)
        self.assertIn("muse_settings_set_standby_brightness(atoi(line + 14));", INPUT_C)
        self.assertIn('"set.sleep="', INPUT_C)
        self.assertIn("muse_settings_set_sleep_s(atoi(line + 10));", INPUT_C)
        self.assertIn('"set.bright="', INPUT_C)
        self.assertIn("muse_settings_set_brightness(atoi(line + 11));", INPUT_C)


class StandbyNowTest(unittest.TestCase):
    """The Sleep page's "Standby now" button (Hugh, 2026-11-23): a
    forced standby preview for a gadget whose desk tilt never lines
    the natural candidate up. It engages at once, skipping the plug
    and posture gates; only an interaction, an active state or a
    sleep ends it; and while the standby switch is off it cannot
    engage at all."""

    def test_the_core_force_ignores_the_plug_and_posture_gates(self):
        self.assertIn("void muse_standby_force(muse_standby_t *s);", CORE_H)
        body = segment(CORE_C, "muse_standby_state_t muse_standby_tick(", "\n}\n")
        # Unplug and tilt end a standby only when it is not forced.
        self.assertIn("(!s->forced && !in->plugged)", body)
        self.assertIn("if (!s->forced && !in->upright) {", body)
        # A natural entry is never forced, and a reset clears it.
        self.assertIn("s->forced = false;   /* a natural entry is never forced */", CORE_C)
        reset = segment(CORE_C, "void muse_standby_reset(muse_standby_t *s)", "\n}\n")
        self.assertIn("s->forced = false;", reset)

    def test_the_request_is_a_one_shot_through_muse_state(self):
        self.assertIn("void muse_state_request_standby_now(void);", STATE_H)
        self.assertIn("bool muse_state_take_standby_now(void);", STATE_H)
        take = segment(STATE_C, "bool muse_state_take_standby_now(void)", "\n}\n")
        self.assertIn("s_standby_now_req = false;", take)   # taken once, then gone
        # The exit test needs an interaction epoch: pokes are counted.
        self.assertIn("uint32_t muse_state_poke_count(void);", STATE_H)
        poke = segment(STATE_C, "void muse_state_poke(void)", "\n}\n")
        self.assertIn("s_poke_count++;", poke)

    def test_check_sleep_forces_only_with_the_switch_on(self):
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        self.assertIn("bool standby_now = muse_state_take_standby_now();", body)
        force = segment(body, "if (standby_now &&", "\n    }\n")
        # The settings gate, the active veto and sleep all refuse it.
        self.assertIn("muse_settings_standby_on()", force)
        self.assertIn("!in.active && !asleep", force)
        self.assertIn("muse_standby_force(&s_standby);", force)
        self.assertIn("s_preview_pokes = muse_state_poke_count();", force)

    def test_the_preview_feeds_the_gates_as_met_until_a_poke(self):
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        feed = segment(body, "if (s_standby_preview) {", "\n    }\n")
        self.assertIn("in.plugged = true;", feed)
        self.assertIn("in.upright = true;", feed)
        # `due` is "no interaction yet": the entry poke count, and
        # still in IDLE — the tap that pressed the button is already
        # counted, the next one ends the preview.
        self.assertIn("in.due = muse_state_poke_count() == s_preview_pokes", feed)
        self.assertIn("muse_state_mode(NULL) == MUSE_MODE_IDLE;", feed)
        # When the decider ends it, the preview bookkeeping goes too.
        self.assertIn("if (s_standby_preview && st != MUSE_STANDBY_ON) {", body)

    def test_the_bench_now_command_is_the_button_verbatim(self):
        bench = segment(INPUT_C, 'if (!strncmp(line, "standby=", 8)) {', "\n    }\n")
        self.assertIn('!strcmp(v, "now")', bench)
        self.assertIn("muse_state_request_standby_now();", bench)

    def test_the_sleep_page_carries_the_button_greyed_while_off(self):
        build = segment(SETTINGS_UI_C, "static void build_sleep_page(lv_obj_t *tile)", "\n}\n")
        self.assertIn("s_standby_now_btn = button(stby_group,", build)
        self.assertIn("on_standby_now, NULL);", build)
        self.assertIn("lv_obj_set_state(s_standby_now_btn, LV_STATE_DISABLED, !muse_settings_standby_on());", build)
        handler = segment(SETTINGS_UI_C, "static void on_standby_now(lv_event_t *e)", "\n}\n")
        # The handler itself refuses while off — greyed is not the
        # only lock — and otherwise only files the request.
        self.assertIn("if (!muse_settings_standby_on()) {", handler)
        self.assertIn("muse_state_request_standby_now();", handler)
        tick = segment(SETTINGS_UI_C, "static void tick_sleep(void)\n{", "\n}\n")
        self.assertIn("lv_obj_set_state(s_standby_now_btn, LV_STATE_DISABLED, !on);", tick)


class ImuTest(unittest.TestCase):
    def test_the_board_wires_the_imu_in_init(self):
        self.assertIn("muse_imu_init(bsp_i2c_get_handle())", BOARD_C)

    def test_the_component_is_the_vendors_and_only_for_this_board(self):
        self.assertIn("waveshare/qmi8658:", MANIFEST)
        rule = segment(MANIFEST, "waveshare/qmi8658:", "esp-sr")
        self.assertIn('MUSE_BOARD_ID} == \\"waveshare_s3_175c\\"', rule)

    def test_upright_is_gravity_down_the_face(self):
        # From Waveshare's 04_Immersive_block example: shapes fall
        # with accelX toward the face's bottom, so upright is the
        # x axis carrying gravity.
        self.assertIn("float cos_down = s_g[0] / mag;", IMU_C)
        self.assertIn("QMI8658_ADDRESS_HIGH", IMU_C)


if __name__ == "__main__":
    unittest.main()
