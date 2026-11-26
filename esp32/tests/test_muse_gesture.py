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

"""Touch intent guessing and slider ownership (Hugh, 2026-11-22).

Hugh shrank the volume on the quick tile and kept landing back on
the face: the drag flipped the tileview's page instead. The audit
(against the vendored LVGL 9.5 sources):

* LVGL's slider drops LV_OBJ_FLAG_SCROLL_CHAIN_HOR on itself, so a
  drag starting exactly on the slider cannot flip a page — but the
  track is 8 px tall and its forgiving area was 19 px, so a wide
  fingertip's reported point usually landed on the surrounding
  card, a plain object with the horizontal chain intact: card ->
  column -> tile (vertical only, skipped) -> tileview -> flip.
* LVGL commits its scroll routing at 10 px of accumulated bare
  majority — no angle margin, no lock window — so sloppy diagonal
  drags meant as vertical scrolls could lock horizontal just as
  early.
* The dialog band's paging drag took over at 8 px and a 1:1 angle.

The fix pinned here:

* muse_gesture.c guesses the intent (lock at 14 px, a 3:2 lead,
  stubborn diagonals decided at 26 px, the lock final until the
  release) — exercised for real by the compiled harness;
* the tileview is not scrollable while a press is undecided or
  locked vertical (the gate rides update_tileview_swipe, the one
  choke point), fed by the indev PRESSED/RELEASED callbacks and a
  per-frame poll in frame_tick (indev callbacks never see
  PRESSING in LVGL 9.5);
* slider zones own their drags: the quick tile's slider cards and
  the settings pages' slider rows drop the horizontal scroll
  chain, and the sliders' hit areas grow (30 px on the quick
  cards, 26 px on the settings rows);
* the dialog band's paging drag takes over only on the guesser's
  locked vertical, and yields for good on a locked horizontal;
* the meeting button moved up into the band (band-relative 76,
  rows 398..438), clear of the text viewport above and the page
  dots below, so the dot-hiding workaround is gone.

The settings pages' back swipe (Hugh, 2026-11-24) gets the same
treatment. It used to be LVGL's gesture event alone: nothing moved
while the finger dragged, then the page swapped instantly — "no
animation, not in hand". Now a tracker in muse_settings_ui rides
the same per-frame indev feed as the tileview's guesser, locks
its axis with the same guesser, and:

* carries the sub-page with the finger (home uncovered beneath
  it), clamped to [0, width], rightward only;
* settles on release with one 180 ms ease-out — home past a
  third of the width, spring back short of it — and re-covers
  home when the trip is cancelled;
* never starts on a slider, yields a vertical lock to the page
  list's own scroll, and leaves home (the tileview's swipes) and
  the text page (close_text's back) alone;
* stands the old gesture path and the back arrow's click aside
  when it owns the release, and any page change (show) resets
  the drag and the page's x, so an offset can never survive
  into a later showing.

Touch cannot be driven from the bench console, so beyond the
compiled guesser these are source pins; the feel verdict is
Hugh's.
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
UI_C = (MUSE / "muse_ui.c").read_text()
SETTINGS_C = (MUSE / "muse_settings_ui.c").read_text()
CMAKE = (MUSE / "CMakeLists.txt").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class GuesserHarnessTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.binary = Path(cls.temp.name) / "muse_gesture"
        cc = shlex.split(os.environ.get("CC", "cc"))
        compiled = subprocess.run(
            [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(MUSE),
             str(ROOT / "tests" / "muse_gesture_harness.c"),
             str(MUSE / "muse_gesture.c"),
             "-o", str(cls.binary)],
            capture_output=True, text=True,
        )
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def test_guesser_contract(self):
        env = {**os.environ,
               "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
               "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
        ran = subprocess.run([str(self.binary)], capture_output=True, text=True, env=env)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(ran.stdout.strip(), "PASS muse_gesture", ran.stdout + ran.stderr)
        self.assertEqual(ran.stderr, "", ran.stderr)

    def test_guesser_is_compiled_into_the_firmware(self):
        self.assertIn('"muse_gesture.c"', CMAKE)


class SwipeGateTest(unittest.TestCase):
    def test_the_gate_rides_the_one_swipe_choke_point(self):
        gate = segment(UI_C, "static void update_tileview_swipe(void)", "\n}\n")
        self.assertIn("!s_swipe_guess.down || s_swipe_guess.axis == MUSE_AXIS_HOR", gate)

    def test_indev_callbacks_feed_the_guesser(self):
        self.assertIn("lv_indev_add_event_cb(s_indev, on_swipe_guess_press, LV_EVENT_PRESSED, NULL)", UI_C)
        self.assertIn("lv_indev_add_event_cb(s_indev, on_swipe_guess_release, LV_EVENT_RELEASED, NULL)", UI_C)
        press = segment(UI_C, "static void on_swipe_guess_press(", "\n}\n")
        self.assertIn("muse_gesture_press(&s_swipe_guess, p.x, p.y);", press)

    def test_frame_tick_polls_and_recovers_a_lost_release(self):
        tick = segment(UI_C, "static void frame_tick(", "\n    float mode_t;")
        self.assertIn("muse_gesture_move(&s_swipe_guess, p.x, p.y)", tick)
        self.assertIn("muse_gesture_release(&s_swipe_guess);", tick)


class SliderOwnershipTest(unittest.TestCase):
    def test_quick_slider_card_drops_the_horizontal_chain(self):
        card = segment(UI_C, "static lv_obj_t *quick_slider_card(", "\n    lv_obj_t *lab")
        self.assertIn("lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);", card)

    def test_quick_slider_hit_area_spans_the_card(self):
        style = segment(UI_C, "static void style_quick_slider(", "\n}\n")
        self.assertIn("lv_obj_set_ext_click_area(s, 30);", style)

    def test_settings_slider_row_drops_the_horizontal_chain(self):
        slider = segment(SETTINGS_C, "static lv_obj_t *slider(", "\n    const lv_font_t *font")
        self.assertIn("lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);", slider)

    def test_settings_slider_hit_area_grows(self):
        self.assertIn("lv_obj_set_ext_click_area(s, 26);", SETTINGS_C)


class DialogGuessTest(unittest.TestCase):
    def test_takeover_waits_for_the_guessers_vertical(self):
        handler = segment(UI_C, "static void on_dialog_press(", "\nstatic int s_big_y;")
        self.assertIn("muse_gesture_move(&s_dialog_guess, p.x, p.y)", handler)
        self.assertIn("if (axis != MUSE_AXIS_VER)", handler)

    def test_a_horizontal_lock_yields_the_drag_for_good(self):
        handler = segment(UI_C, "static void on_dialog_press(", "\nstatic int s_big_y;")
        self.assertIn("s_dialog_drag_yielded = true;", handler)
        self.assertIn("!s_dialog_dragging || s_dialog_drag_yielded", handler)


class SettingsBackDragTest(unittest.TestCase):
    def test_the_tracker_rides_the_frame_tick_feed(self):
        tick = segment(UI_C, "static void frame_tick(", "\n    float mode_t;")
        self.assertIn("muse_settings_ui_back_drag_tick();", tick)

    def test_the_tracker_locks_with_the_shared_guesser(self):
        drag = segment(SETTINGS_C, "void muse_settings_ui_back_drag_tick(void)", "\n}\n")
        self.assertIn("muse_gesture_press(&s_back_drag.guess, p.x, p.y);", drag)
        self.assertIn("muse_gesture_move(&s_back_drag.guess, p.x, p.y)", drag)
        self.assertIn("if (axis == MUSE_AXIS_VER)", drag)

    def test_a_slider_press_is_never_a_back_drag(self):
        drag = segment(SETTINGS_C, "void muse_settings_ui_back_drag_tick(void)", "\n}\n")
        self.assertIn("lv_obj_check_type(pressed, &lv_slider_class)", drag)

    def test_the_page_follows_and_home_waits_underneath(self):
        drag = segment(SETTINGS_C, "void muse_settings_ui_back_drag_tick(void)", "\n}\n")
        self.assertIn("lv_obj_remove_flag(s_home, LV_OBJ_FLAG_HIDDEN);", drag)
        self.assertIn("lv_obj_set_x(page, dx);", drag)

    def test_only_sub_pages_drag(self):
        drag = segment(SETTINGS_C, "void muse_settings_ui_back_drag_tick(void)", "\n}\n")
        self.assertIn("page != s_home && page != s_text", drag)

    def test_the_release_settles_past_a_third_of_the_width(self):
        drag = segment(SETTINGS_C, "void muse_settings_ui_back_drag_tick(void)", "\n}\n")
        self.assertIn("s_back_drag.dx > muse_board->width / BACK_DRAG_EXIT_FRAC", drag)
        settle = segment(SETTINGS_C, "static void back_drag_settle(bool exit)", "\n}\n")
        self.assertIn("lv_anim_set_path_cb(&a, lv_anim_path_ease_out);", settle)
        self.assertIn("BACK_DRAG_SETTLE_MS", settle)
        self.assertIn("#define BACK_DRAG_EXIT_FRAC 3", SETTINGS_C)

    def test_a_cancelled_trip_recovers_home(self):
        finish = segment(SETTINGS_C, "static void back_drag_finish(bool exit, lv_obj_t *page)", "\n}\n")
        self.assertIn("lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);", finish)

    def test_the_gesture_path_stands_aside_when_the_drag_owns_the_release(self):
        gesture = segment(SETTINGS_C, "static void on_gesture(lv_event_t *e)", "\n}\n")
        self.assertIn("if (s_back_drag.page && s_back_drag.engaged)", gesture)
        back = segment(SETTINGS_C, "static void on_back(lv_event_t *e)", "\n}\n")
        self.assertIn("s_back_drag.dx > 8", back)

    def test_a_page_change_resets_the_drag_and_the_offset(self):
        show = segment(SETTINGS_C, "static void show(lv_obj_t *p)", "\n    if (prev == s_sound)")
        self.assertIn("s_back_drag.page = NULL;", show)
        self.assertIn("lv_obj_set_x(prev, 0);", show)
        drop = segment(SETTINGS_C, "static void drop(lv_obj_t *p)", "\n}\n")
        self.assertIn("lv_anim_delete(p, back_drag_set_x);", drop)


class MeetingButtonTest(unittest.TestCase):
    def test_button_sits_up_in_the_band_clear_of_the_dots(self):
        self.assertIn("lv_obj_align(s_meet_btn, LV_ALIGN_TOP_MID, 0, 76);", UI_C)
        self.assertNotIn("lv_obj_align(s_meet_btn, LV_ALIGN_BOTTOM_MID, 0, -6);", UI_C)

    def test_the_dot_hiding_workaround_is_gone(self):
        update = segment(UI_C, "static void meeting_band_update(", "\n}\n")
        self.assertNotIn("lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN)", update)


if __name__ == "__main__":
    unittest.main()
