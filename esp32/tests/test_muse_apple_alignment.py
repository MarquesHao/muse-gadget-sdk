# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#     http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Apple alignment, after the fix round (2026-11-20 late).

The alignment round shipped three changes: the ring seam fix, a 200 ms
chrome fade, and a collapsing settings header with a translucent
("frosted") bar. Hugh's verdict the same evening: the frosted look goes,
the animations "have lots of problems", and pairing broke (traced to
the SDK's own first-boot unpair, not to these changes — see the fix
round's record). Codex's re-review then found real defects in the fade
(a stale battery-arc handoff) and the header (a scroll callback that
can outlive its registry slot, plus a transform redraw on every scroll
event of the first 64 px).

What survives, and what these tests pin:
- the ring geometry (panel-2 on the minimal-face board) — static, and
  the one piece nobody complained about;
- the ring dim while the tiles slide, reimplemented on ONE persistent
  timer armed at SCROLL_BEGIN (the shipped version created/deleted a
  timer per slide and could strand the ring dim when SCROLL_END was
  lost);
- everything else is rolled back to the pre-round behaviour: chrome
  snaps HIDDEN/shown immediately, settings titles are static, and the
  pointer scroll throw is LVGL's default again.
"""

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UI = ROOT / "components" / "muse" / "muse_ui.c"
SETTINGS = ROOT / "components" / "muse" / "muse_settings_ui.c"


def body_of(src: str, signature: str) -> str:
    """The brace-matched body of the function whose definition starts
    with `signature`."""
    start = src.index(signature)
    open_at = src.index("{", start)
    depth = 0
    for i in range(open_at, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[open_at:i + 1]
    raise AssertionError(f"unbalanced braces after {signature}")


class RingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = UI.read_text(encoding="utf-8")

    def test_ring_hugs_the_panel_edge_on_minimal_face(self) -> None:
        # lv_draw_arc puts the stroke's outer edge at radius size/2;
        # the 466 px panel's circle has radius 233. Size panel-2 puts
        # the outer edge at 232 (was 229 at panel-8, a visible seam);
        # other boards keep their inset ring.
        build = body_of(self.src, "static void build_screen")
        self.assertIn("(muse_board->minimal_face ? 2 : 8)", build)

    def test_ring_dim_arms_on_scroll_begin_only(self) -> None:
        # A child's own scrolling bubbles up through the tileview; only
        # the tileview's own scroll may dim the ring. The restore is
        # armed at BEGIN (not after END), so a lost END cannot strand
        # the dim.
        dim = body_of(self.src, "static void on_tv_scroll_ring")
        self.assertIn("lv_event_get_target(e) != s_tv", dim)
        self.assertIn("RING_DIM_OPA", dim)
        self.assertIn("lv_timer_resume(s_ring_dim_timer)", dim)
        build = body_of(self.src, "static void build_screen")
        self.assertIn(
            "lv_obj_add_event_cb(s_tv, on_tv_scroll_ring, LV_EVENT_SCROLL_BEGIN, NULL)",
            build)
        self.assertNotIn(
            "lv_obj_add_event_cb(s_tv, on_tv_scroll_ring, LV_EVENT_SCROLL_END, NULL)",
            build)

    def test_ring_dim_timer_is_single_persistent_and_self_pausing(self) -> None:
        # One timer, created once when the ring is built and started
        # paused; the callback restores full opacity once the tileview
        # truly stops and pauses itself. Nothing may delete it.
        self.assertEqual(self.src.count("lv_timer_create(ring_dim_cb, 60, NULL)"), 1)
        build = body_of(self.src, "static void build_screen")
        self.assertIn("lv_timer_pause(s_ring_dim_timer)", build)
        cb = body_of(self.src, "static void ring_dim_cb")
        self.assertIn("lv_obj_is_scrolling(s_tv)", cb)
        self.assertIn("ring_set_opa(LV_OPA_COVER)", cb)
        self.assertIn("lv_timer_pause(t)", cb)
        self.assertNotIn("lv_timer_delete", self.src)

    def test_ring_never_dims_without_its_restore_timer(self) -> None:
        # If the timer could not be created, dimming would have no
        # guaranteed way back; the handler must refuse to dim at all.
        dim = body_of(self.src, "static void on_tv_scroll_ring")
        self.assertIn("if (!s_ring_dim_timer)", dim)

    def test_ring_opa_has_one_writer(self) -> None:
        # ring_set_opa writes the two parts; nothing else may touch
        # the ring's opacity.
        self.assertEqual(self.src.count("lv_obj_set_style_arc_opa(s_ring"), 2)


class ChromeRollbackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = UI.read_text(encoding="utf-8")

    def test_no_fade_machinery_remains(self) -> None:
        for token in ("CHROME_FADE_MS", "chrome_fade", "s_chrome_fading",
                      "s_chrome_settle", "s_chrome_fade_off",
                      "s_chrome_fade_anchor", "s_arc_was_shown",
                      "chrome_set_opa", "chrome_fade_exec"):
            self.assertNotIn(token, self.src)

    def test_apply_writes_the_flags_immediately(self) -> None:
        # Pre-round behaviour: the apply call itself is the settled
        # state — the Wi-Fi flag follows `off`, the arc and dot hide
        # at once and their owners' caches reset.
        apply = body_of(self.src, "static void chrome_off_face_apply")
        self.assertIn("lv_obj_set_flag(s_wifi_icon, LV_OBJ_FLAG_HIDDEN, off)", apply)
        self.assertIn("lv_obj_add_flag(s_batt_arc, LV_OBJ_FLAG_HIDDEN)", apply)
        self.assertIn("s_shown_batt = -1", apply)
        self.assertIn("lv_obj_add_flag(s_state_dot, LV_OBJ_FLAG_HIDDEN)", apply)
        self.assertIn("s_dot_applied = false", apply)
        self.assertNotIn("lv_anim", apply)

    def test_status_owner_writes_the_dot_flag_directly(self) -> None:
        status = body_of(self.src, "static void update_status")
        self.assertIn("lv_obj_set_flag(s_state_dot, LV_OBJ_FLAG_HIDDEN, !applied)",
                      status)

    def test_scroll_throw_is_lvgls_default_again(self) -> None:
        # The round's throw 10 -> 16 is rolled back with the rest of
        # the feel changes; nothing may set it.
        self.assertNotIn("set_scroll_throw", self.src)


class PairingSleepTest(unittest.TestCase):
    """The pairing fix that came out of the same evening: an unpaired
    gadget that idle-slept kept advertising but stopped answering ATT,
    so the phone found it and could not pair (Hugh, 2026-11-20; bench
    reproduced asleep-vs-awake). check_sleep must treat every pairing
    state as keep-awake, not just the confirm prompt."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.src = (ROOT / "components" / "muse" / "muse_input.c").read_text(
            encoding="utf-8")

    def test_check_sleep_keeps_every_pairing_state_awake(self) -> None:
        body = body_of(self.src, "static void check_sleep")
        self.assertIn("link == MUSE_LINK_UNPAIRED", body)
        self.assertIn("link == MUSE_LINK_PAIRING", body)
        self.assertIn("link == MUSE_LINK_CONFIRM", body)
        self.assertIn('set_asleep(false, "pairing")', body)


class HeaderRollbackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = SETTINGS.read_text(encoding="utf-8")

    def test_no_header_machinery_remains(self) -> None:
        # The collapsing header (registry, scroll callback, second
        # title, translucent bar, hairline) is gone as one piece; the
        # shipped version also carried a callback-lifetime defect
        # (Codex, 2026-11-20), so a partial removal is not acceptable.
        for token in ("s_hdrs", "hdr_apply", "hdr_state_t", "hdr_clear",
                      "hdr_for", "HDR_COLLAPSE_PX", "HDR_ZOOM_BIG",
                      "on_list_scroll_hdr"):
            self.assertNotIn(token, self.src)

    def test_titles_are_static(self) -> None:
        # No transform machinery anywhere in the settings UI: titles
        # rest where page() aligns them, at natural size.
        self.assertNotIn("transform", self.src)


if __name__ == "__main__":
    unittest.main()
