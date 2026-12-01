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

"""Manual paging of the dialog band, second attempt (2026-11-22).

The first attempt dragged the caption label by pixels and Hugh found
it did nothing on the real device. The audit: the voice task
pre-pages every reply into pages of exactly the band's two lines, so
the label's overflow was always <= 0 and the pixel handler bailed on
every drag; what flipped "too fast" was the speaker advancing pages.

The replacement works at page level:

* the tick remembers every distinct page the band shows (PSRAM
  history, fed from the fresh-caption path);
* a vertical drag on the band takes over — since the gesture round
  (2026-11-22, test_muse_gesture.py) only on the intent guesser's
  locked vertical, so sideways tile swipes are not stolen — and
  flips through the history a page per DIALOG_PAGE_STEP px,
  finger-up for the next page;
* taking over shows a page indicator (2/5): the visible proof;
* while a page is held, fresh pages only append; the hold and the
  history end when the band goes away;
* an unpaged caption taller than the viewport keeps the pixel drag;
* the level meter segments are not clickable, so a drag starting on
  them still reaches the band.

Touch cannot be driven from the bench console, so these are source
pins; the feel verdict is Hugh's.
"""

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UI_C = (ROOT / "components" / "muse" / "muse_ui.c").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


HANDLER = segment(UI_C, "static void on_dialog_press(", "\nstatic int s_big_y;")
NOTE = segment(UI_C, "static void dialog_pages_note(", "\n}\n")
TICK = segment(UI_C, "static void update_status(", "\nstatic void boot_hint_tick")


class PageHistoryTest(unittest.TestCase):
    def test_history_is_psram_and_capped(self) -> None:
        self.assertIn("heap_caps_malloc(DIALOG_PAGES * sizeof(*s_page_hist), MUSE_BIG_CAPS)",
                      UI_C)
        self.assertIn("if (s_page_count >= DIALOG_PAGES)", NOTE)

    def test_consecutive_duplicates_are_not_history(self) -> None:
        self.assertIn("!strcmp(s_page_hist[s_page_count - 1], text)", NOTE)

    def test_tick_feeds_history_and_holds_the_viewed_page(self) -> None:
        self.assertIn("dialog_pages_note(caption);", TICK)
        self.assertIn("shown = s_page_hist[s_page_view];", TICK)
        # The note is taken before the substitution, so history holds
        # the live pages, not the held one repeated.
        self.assertLess(TICK.index("dialog_pages_note(caption);"),
                        TICK.index("shown = s_page_hist[s_page_view];"))


class TakeoverTest(unittest.TestCase):
    def test_takeover_needs_a_clearly_vertical_drag(self) -> None:
        # The guesser's locked vertical (14 px, 3:2 lead) replaced
        # the 8 px / 1:1 rule in the gesture round; the guesser
        # itself is exercised in test_muse_gesture.py.
        self.assertIn("muse_gesture_move(&s_dialog_guess, p.x, p.y)", HANDLER)
        self.assertIn("if (axis != MUSE_AXIS_VER)", HANDLER)
        self.assertNotIn("ady < 8", HANDLER)

    def test_pixel_mode_only_when_the_label_overflows(self) -> None:
        self.assertIn("if (overflow > 0)", HANDLER)
        self.assertIn("s_dialog_drag_mode = 1;", HANDLER)
        self.assertIn("s_dialog_manual = s_dialog_drag_base;", HANDLER)

    def test_page_mode_needs_at_least_two_pages(self) -> None:
        self.assertIn("} else if (s_page_count >= 2) {", HANDLER)
        self.assertIn("s_dialog_drag_mode = 2;", HANDLER)
        # The hold starts from the live page.
        self.assertIn("s_page_view = s_page_count - 1;", HANDLER)

    def test_takeover_shows_the_indicator(self) -> None:
        self.assertIn("dialog_page_indicator();", HANDLER)
        indicator = segment(UI_C, "static void dialog_page_indicator(void)", "\n}\n")
        self.assertIn('"%d/%d", s_page_view + 1, s_page_count', indicator)
        self.assertIn("s_page_count < 2", indicator)

    def test_flips_follow_the_finger_a_step_at_a_time(self) -> None:
        self.assertIn("s_dialog_page_acc += (int)(s_dialog_last_y - p.y);", HANDLER)
        self.assertIn("while (s_dialog_page_acc >= DIALOG_PAGE_STEP)", HANDLER)
        self.assertIn("s_page_view++", HANDLER)
        self.assertIn("while (s_dialog_page_acc <= -DIALOG_PAGE_STEP)", HANDLER)
        self.assertIn("s_page_view--", HANDLER)
        self.assertIn("dialog_page_render();", HANDLER)


class HoldTest(unittest.TestCase):
    def test_a_held_page_does_not_scroll(self) -> None:
        self.assertIn("offset = 0;   /* a held page is exactly one page: no scroll */", TICK)

    def test_the_hold_ends_with_the_showing(self) -> None:
        gone = TICK[TICK.index("} else if (s_dialog) {"):]
        self.assertIn("s_page_view = -1;", gone)
        self.assertIn("s_page_count = 0;", gone)
        self.assertIn("s_dialog_manual = -1;", gone)


class TouchRoutingTest(unittest.TestCase):
    def test_meter_segments_do_not_eat_presses(self) -> None:
        build = segment(UI_C, "for (int i = 0; i < METER_SEGS; i++)",
                        "build_answer(face, ring_in);")
        self.assertIn("lv_obj_remove_flag(seg, LV_OBJ_FLAG_CLICKABLE);", build)

    def test_the_band_itself_takes_the_handler(self) -> None:
        self.assertIn("lv_obj_add_event_cb(s_dialog, on_dialog_press, LV_EVENT_ALL, NULL)",
                      UI_C)


if __name__ == "__main__":
    unittest.main()
