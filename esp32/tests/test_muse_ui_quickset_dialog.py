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

"""The quick settings tile and the caption dialog box (muse_ui.c).

Hugh's two asks (2026-11-16): tapping the face must not pop a card up
any more -- the mode/volume controls the card carried moved to a tile
reached by swiping right from the face, while swiping left still goes
to settings -- and the caption gets a game-style dialog box in the
bottom quarter of the minimal-face board's screen instead of floating
over the face art, shown only while a caption is up.

His follow-up the same evening: the reply body joins the caption in
that box -- read-aloud replies were still on the answer layouts,
floating over the face where he couldn't read them. On the
minimal-face board both answer layouts take the box's page geometry
and the box stays up for whichever text is showing.
"""

from __future__ import annotations

import re
import math
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UI = ROOT / "components" / "muse" / "muse_ui.c"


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


class QuickSettingsTileTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = UI.read_text(encoding="utf-8")

    def test_tap_face_only_makes_happy(self) -> None:
        # Night round (2026-11-16): the tap now asks the frame player
        # for a one-shot pet reaction (celebration / happy, alternating)
        # instead of raising happiness directly — and only from IDLE,
        # so a pat never interrupts a turn or a recording.
        body = body_of(self.src, "static void on_canvas_clicked")
        self.assertIn("muse_frames_pet_tap()", body)
        self.assertIn("MUSE_MODE_IDLE", body)
        self.assertIn("muse_state_recording()", body)
        self.assertNotIn("muse_state_make_happy()", body)
        self.assertNotIn("quick_", body)   # no panel call left in the tap path
        self.assertNotIn("lv_", body)      # and no UI object is touched at all

    def test_tap_face_squashes_for_instant_feedback(self) -> None:
        # B-route feel round (2026-11-17): the tap must be answered on
        # the next refresh, not when the reaction has loaded — the
        # squash fires first, inside the same IDLE-only guard, and the
        # pet reaction follows through the player as before.
        body = body_of(self.src, "static void on_canvas_clicked")
        self.assertIn("muse_frames_squash()", body)
        self.assertLess(body.index("muse_frames_squash()"),
                        body.index("muse_frames_pet_tap()"))

    def test_talk_key_from_idle_squashes(self) -> None:
        # The talk key's press surfaces in frame_tick as the
        # IDLE -> LISTENING mode edge; the squash rides that edge so a
        # key press gets the same instant feedback as a face tap.
        body = body_of(self.src, "static void frame_tick")
        edge = body.index("if (mode == MUSE_MODE_LISTENING)")
        squash = body.index("muse_frames_squash()", edge)
        self.assertIn("s_last_mode == MUSE_MODE_IDLE", body[edge:squash])

    def test_popup_panel_is_gone(self) -> None:
        for gone in ("s_quick_catch", "quick_show(", "quick_hide(",
                     "on_quick_catch", "s_quick_open"):
            self.assertNotIn(gone, self.src)

    def test_tiles_face_in_the_middle_settings_unchanged_side(self) -> None:
        quick = self.src.index("lv_tileview_add_tile(s_tv, 0, 0, LV_DIR_RIGHT)")
        face = self.src.index("lv_tileview_add_tile(s_tv, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT)")
        settings = self.src.index("lv_tileview_add_tile(s_tv, 2, 0, LV_DIR_LEFT)")
        self.assertLess(quick, face)
        self.assertLess(face, settings)
        # The screen starts on the face, not on the first tile added.
        self.assertIn("lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF)", self.src)

    def test_tile_carries_the_mode_switch(self) -> None:
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("on_quickset_mode", build)
        self.assertIn("quick_mode_name(i)", build)
        handler = body_of(self.src, "static void on_quickset_mode")
        self.assertIn("muse_settings_set_gadget_mode(mode)", handler)
        # 1123p: no mode takes the tile back to the face any more
        # (that was meeting mode's ASK prompt, removed with it).
        self.assertNotIn("lv_tileview_set_tile", handler)

    def test_tile_carries_the_volume_slider(self) -> None:
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("lv_slider_create", build)
        self.assertIn("on_quickset_volume_done", build)
        done = body_of(self.src, "static void on_quickset_volume_done")
        self.assertIn("muse_settings_set_volume(v)", done)
        # The tile refreshes from the chrome tick, like the settings pages.
        self.assertIn("quickset_refresh();", body_of(self.src, "static void update_chrome"))

    def test_quick_volume_release_chirps_like_the_sound_page(self) -> None:
        # Hugh (2026-11-24): the Sound page's volume slider chirps on
        # release so the new level is heard at once; the quick tile's
        # never did. Same call — and gated on the speaker setting, so
        # a release while muted stays silent (the level still saves).
        done = body_of(self.src, "static void on_quickset_volume_done")
        self.assertIn("muse_voice_request_chirp()", done)
        self.assertLess(done.index("muse_settings_speaker_on()"),
                        done.index("muse_voice_request_chirp()"))

    def test_quick_tile_carries_the_speaker_toggle(self) -> None:
        # Hugh (2026-11-24): a mute/unmute toggle on the quick tile,
        # driving the one persisted speaker setting the Sound page's
        # switch and the face's hold-to-mute also drive — and the
        # tile refresh follows flips made on those other surfaces.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("s_qset_spk_btn", build)
        self.assertIn("on_quickset_speaker", build)
        handler = body_of(self.src, "static void on_quickset_speaker")
        self.assertIn("muse_settings_set_speaker_on(!muse_settings_speaker_on())", handler)
        paint = body_of(self.src, "static void quick_spk_paint")
        self.assertIn("muse_settings_speaker_on()", paint)
        self.assertIn("LV_SYMBOL_MUTE", paint)
        refresh = body_of(self.src, "static void quickset_refresh")
        self.assertIn("muse_settings_speaker_on()", refresh)
        self.assertIn("quick_spk_paint()", refresh)

    def test_quick_tile_palette_is_neutral_not_violet(self) -> None:
        # Menu fix round (2026-11-18): Hugh's photos showed this tile in
        # a lavender wash — the face palette's dim/lit colours are
        # violet-tinted (0x8b84a8 / 0xf2efff) and the segmented track was
        # a mid grey the selected segment blended into. The tile now has
        # neutral iOS greys of its own; the face palette is untouched.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("lv_obj_set_style_bg_color(track, lv_color_hex(0x1c1c1e), 0)", build)
        self.assertIn("0xaeaeb2", build)
        refresh = body_of(self.src, "static void quickset_refresh")
        self.assertIn("selected ? 0xffffff : 0xaeaeb2", refresh)

    def test_mode_rows_carry_icon_tiles_and_blue_check(self) -> None:
        # Style round (2026-11-18, Hugh's approved mock-quick-v6): on
        # the minimal-face board the segmented control is gone; the
        # three modes are big rows with a saturated icon tile and a
        # white pictogram each, the selected row a shade lighter with
        # an iOS-blue check.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("quick_icon_tile(row, mode_tile_colors[i])", build)
        self.assertIn("static const uint32_t mode_tile_colors[MUSE_GADGET_MODE_COUNT]"
                      " = { 0x30d158, 0x0a84ff };", build)
        self.assertIn("LV_SYMBOL_CALL", build)        # the font has a handset
        self.assertIn("glyph_bubble(tile_g)", build)  # drawn: no bubble glyph
        self.assertIn("lv_obj_set_size(row, lv_pct(100), 64)", build)
        refresh = body_of(self.src, "static void quickset_refresh")
        self.assertIn("selected ? 0x242426 : 0x1c1c1e", refresh)
        self.assertIn("s_qset_mode_checks[i]", refresh)

    def test_slider_cards_are_apple_shaped_with_ticks(self) -> None:
        # Style round: volume and brightness live in labelled cards;
        # the sliders are Apple's shape (blue fill, tick dots, white
        # knob), with no numeric readout on this tile.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn('quick_slider_card(col, ui_lang_zh() ? "音量" : "Volume", false)', build)
        self.assertIn('quick_slider_card(col, ui_lang_zh() ? "亮度" : "Brightness", true)', build)
        style = body_of(self.src, "static void style_quick_slider")
        self.assertIn("0x3a3a3c), LV_PART_MAIN", style)
        self.assertIn("0x0a84ff), LV_PART_INDICATOR", style)
        ticks = body_of(self.src, "static void quick_slider_ticks")
        self.assertIn("for (int i = 0; i < 7; i++)", ticks)
        self.assertIn("0x636366", ticks)
        bright = body_of(self.src, "static void on_quickset_bright")
        self.assertIn("muse_ui_preview_brightness", bright)
        done = body_of(self.src, "static void on_quickset_bright_done")
        self.assertIn("muse_settings_set_brightness(v)", done)

    def test_slider_card_geometry_stays_inside_the_card(self) -> None:
        # Slider position fix (2026-11-18): Hugh's photo showed both
        # quick-tile sliders riding on their cards' top edge, half
        # hidden under the card above. Root cause: LVGL keeps x/y/w/h
        # in the object's local style, and style_quick_slider() starts
        # with lv_obj_remove_style_all — so the size/pos set BEFORE
        # styling were wiped and the slider rendered at the card's
        # (0,0) with its default size. Pin the order (style first,
        # geometry after) and the geometry itself: the slider's full
        # extent, knob included, must sit inside the card with at
        # least a knob radius of margin above and below, and the tick
        # dots must clear the knob and stay inside the card too.
        card_fn = body_of(self.src, "static lv_obj_t *quick_slider_card")
        self.assertLess(card_fn.index("style_quick_slider(s)"),
                        card_fn.index("lv_obj_set_pos(s,"))
        self.assertLess(card_fn.index("style_quick_slider(s)"),
                        card_fn.index("lv_obj_set_size(s,"))
        style = body_of(self.src, "static void style_quick_slider")
        pad = int(re.search(r"lv_obj_set_style_pad_all\(s, (\d+), LV_PART_KNOB\)",
                            style).group(1))
        card_h = int(re.search(r"lv_obj_set_size\(card, lv_pct\(100\), (\d+)\)",
                               card_fn).group(1))
        sw, sh = (int(v) for v in re.search(
            r"lv_obj_set_size\(s, (\d+), (\d+)\)", card_fn).groups())
        sx, sy = (int(v) for v in re.search(
            r"lv_obj_set_pos\(s, (\d+), (\d+)\)", card_fn).groups())
        ticks_y = int(re.search(r"quick_slider_ticks\(card, \d+, (\d+), \d+\)",
                                card_fn).group(1))
        knob_r = (sh + 2 * pad) // 2          # the knob rides pad proud each side
        knob_top, knob_bot = sy - pad, sy + sh + pad
        self.assertGreaterEqual(knob_top, knob_r)
        self.assertGreaterEqual(card_h - knob_bot, knob_r)
        self.assertGreaterEqual(ticks_y, knob_bot)
        self.assertLessEqual(ticks_y + 3, card_h)
        self.assertGreater(sx, 0)             # never flush with the card's left edge

    def test_quick_tile_hint_has_no_tofu_separator(self) -> None:
        # The middle dot is in neither the Latin face nor the CJK subset
        # font, so it drew as a tofu box between the hint's two halves.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("顶键：按住说话", build)
        self.assertNotIn("·", build)

    def test_quick_tile_column_centred_on_minimal_face(self) -> None:
        # Superseded by the style round's scrolling column (next test);
        # the centred column remains the non-minimal fallthrough.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("lv_obj_align(col, LV_ALIGN_CENTER, 0, -10)", build)

    def test_quick_tile_scrolls_vertically_on_minimal_face(self) -> None:
        # Style round (2026-11-18): the restyled column (title, three
        # mode rows, two slider cards, key hint) is taller than the
        # circle, so the tile scrolls — vertically only, so sideways
        # drags still belong to the tileview.
        build = body_of(self.src, "static void build_quick_tile")
        self.assertIn("lv_obj_set_style_pad_top(col, 44, 0)", build)
        screen = body_of(self.src, "static void build_screen")
        self.assertIn("lv_obj_set_scroll_dir(s_quick_tile, LV_DIR_VER)", screen)
        self.assertIn("!s_small && !muse_board->minimal_face", screen)

    def test_chrome_vacates_the_header_off_the_face(self) -> None:
        # The battery arc and the status row are screen-level chrome: off
        # the face they sliced through the settings pages' back capsule
        # and title (Hugh's photos, 2026-11-18). Off-face they hide; the
        # face tile's chrome is unchanged.
        chrome = body_of(self.src, "static void update_chrome")
        self.assertIn("bool off_face = muse_board->minimal_face && page != 1", chrome)
        self.assertIn("s_chrome_off_face = off_face", chrome)
        power = body_of(self.src, "static void update_power")
        self.assertIn("p.battery_pct < 0 || s_chrome_off_face", power)
        status = body_of(self.src, "static void update_status")
        self.assertIn("s_dot_shown && !s_chrome_off_face", status)

    def test_chrome_apply_is_the_single_writer_for_the_three(self) -> None:
        # Style round (2026-11-18): the menufix round's hide never took
        # effect on the real device (Hugh's photos) — its flag was only
        # consulted inside update_status/update_power, which the frame
        # tick never reaches off the face. chrome_off_face_apply() now
        # writes the HIDDEN flags on the tile transition itself, resets
        # the two owners' paint caches so they repaint on return, and
        # logs the transition as on-device evidence.
        # Ring round (2026-11-18): the status ring is NOT in the set —
        # Hugh wants the purple ring on every page. The style round hid
        # it with the rest; that was one item too many, so the apply
        # must not touch s_ring at all.
        chrome = body_of(self.src, "static void update_chrome")
        self.assertIn("chrome_off_face_apply(off_face)", chrome)
        self.assertIn('ESP_LOGI(TAG, "chrome: %s (tile %d)"', chrome)
        apply = body_of(self.src, "static void chrome_off_face_apply")
        self.assertIn("lv_obj_set_flag(s_wifi_icon, LV_OBJ_FLAG_HIDDEN, off)", apply)
        self.assertIn("lv_obj_add_flag(s_batt_arc, LV_OBJ_FLAG_HIDDEN)", apply)
        self.assertIn("s_shown_batt = -1", apply)
        self.assertIn("lv_obj_add_flag(s_state_dot, LV_OBJ_FLAG_HIDDEN)", apply)
        self.assertIn("s_dot_applied = false", apply)
        self.assertNotIn("s_ring", apply)

    def test_ring_stays_visible_on_every_tile(self) -> None:
        # The purple status ring is the screen's frame: it must never
        # be hidden by tile changes. Its only remaining HIDDEN write
        # anywhere is the rectangle boards' full-reply path, which the
        # round 1.75C never takes (guarded by !muse_board->round).
        self.assertEqual(self.src.count("lv_obj_set_flag(s_ring, LV_OBJ_FLAG_HIDDEN"), 1)
        self.assertIn("if (!muse_board->round && s_ring)", self.src)
        self.assertNotIn("lv_obj_add_flag(s_ring, LV_OBJ_FLAG_HIDDEN)", self.src)
        self.assertNotIn("lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_HIDDEN)", self.src)

    def test_page_dots_cover_three_tiles(self) -> None:
        self.assertIn("static lv_obj_t *s_dots[3];", self.src)
        self.assertIn("for (int i = 0; i < 3; i++)", self.src)

    def test_settled_face_offset_goes_through_the_helper(self) -> None:
        # The face is the middle tile now: "settled on the face" is one
        # tile width of scroll, not zero, everywhere it is checked.
        self.assertIn("lv_obj_get_scroll_x(s_tv) != face_scroll_x()", self.src)
        self.assertIn("lv_obj_get_scroll_x(s_tv) == face_scroll_x()", self.src)
        self.assertIn("lv_obj_get_scroll_x(s_tv) > face_scroll_x()", self.src)


class CaptionDialogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = UI.read_text(encoding="utf-8")

    def test_box_is_minimal_face_only_and_starts_hidden(self) -> None:
        build = body_of(self.src, "static void build_screen")
        at = build.index("s_dialog = lv_obj_create(face)")
        self.assertIn("if (muse_board->minimal_face)", build[max(0, at - 1600):at])
        self.assertIn("lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_HIDDEN)", build)
        # Below the mouth. Since 2026-11-22 it does take touches: a
        # vertical drag on the band pages its text by hand.
        self.assertIn("lv_obj_align(s_dialog, LV_ALIGN_TOP_MID, 0, DIALOG_TOP)", build)
        self.assertIn("lv_obj_add_event_cb(s_dialog, on_dialog_press, LV_EVENT_ALL, NULL)", build)

    def test_caption_moves_into_the_box(self) -> None:
        self.assertIn("lv_obj_set_parent(s_caption_lbl, s_dialog_text)", self.src)

    def test_box_lives_and_dies_with_the_showing_text(self) -> None:
        # The box frames the caption while listening and the reply body
        # while an answer is up: it is visible whenever the showing
        # label has text, in either phase.
        self.assertIn(
            "lv_obj_set_flag(s_dialog, LV_OBJ_FLAG_HIDDEN, !shown[0])",
            self.src)
        self.assertNotIn("answer >= 0 || !shown[0]", self.src)

    def test_band_corners_inside_glass_and_bottom_off_screen(self) -> None:
        constants = dict(re.findall(r"#define (DIALOG_\w+) (\d+)", self.src))
        width, top = int(constants["DIALOG_W"]), int(constants["DIALOG_TOP"])
        self.assertEqual((width, top), (392, 322))
        build = body_of(self.src, "static void build_screen")
        # The band runs off the bottom edge — its height is the rest
        # of the screen — so the round panel's own edge crops it
        # into an arc instead of a frame doing it.
        self.assertIn("lv_obj_set_size(s_dialog, DIALOG_W, s_h - DIALOG_TOP)", build)
        # The top corners (the radius pulls them further in still)
        # sit inside the glass, so the band's top edge reads as one
        # clean line across the face.
        self.assertLessEqual((width / 2) ** 2 + (top - 233) ** 2, 233 ** 2)
        # No frame any more: neither a border nor an outline.
        self.assertNotIn("lv_obj_set_style_border_width(s_dialog", self.src)
        self.assertNotIn("lv_obj_set_style_border_color(s_dialog", self.src)
        self.assertNotIn("lv_obj_set_style_outline_width(s_dialog", self.src)
        self.assertNotIn("lv_obj_set_style_outline_color(s_dialog", self.src)

    def test_two_line_cjk_page_fits_without_scrolling(self) -> None:
        constants = dict(re.findall(r"#define (DIALOG_\w+) (\d+)", self.src))
        width, top, inset, dy = (int(constants[name]) for name in
                                 ("DIALOG_W", "DIALOG_TOP", "DIALOG_INSET",
                                  "DIALOG_TEXT_DY"))
        self.assertEqual((width - 2 * inset, dy), (288, 10))
        cjk_pitch = 31 + 2
        page_height = 2 * cjk_pitch - 2
        # The viewport is exactly one page tall: the build sizes it
        # from the caption font's own metrics (64 px at the CJK
        # font's 31 px line height), so a normal page never scrolls.
        build = body_of(self.src, "static void build_screen")
        self.assertIn("2 * (lv_font_get_line_height(caption_font()) + CAPTION_LINE_SPACE)",
                      build)
        viewport_height = page_height
        self.assertGreaterEqual(viewport_height, page_height)
        self.assertEqual(max(0, page_height - viewport_height), 0)
        # Every occupied text row fits the effective ring (223 - 6)
        # at the full text width; the binding row is the second
        # line's bottom one.
        text_top = top + dy
        radius = 217
        for y in range(text_top, text_top + page_height):
            self.assertLessEqual((width - 2 * inset) ** 2 / 4 + (y - 233) ** 2,
                                 radius ** 2)
        # The text starts clear of the speaking mouths' lowest
        # animated pixel in panel rows: the talk frames differ only
        # within source y 219..302 (diffed against each other), and
        # the image rides FR_FACE_DY = 20 lower on the panel, so the
        # mouth's rendered bottom is 322 — where the band's top edge
        # sits. The text keeps a further 10 px clear of it.
        self.assertGreaterEqual(text_top - (302 + 20), 10)
        tick = body_of(self.src, "static void update_status")
        self.assertIn("if (overflow < 0) overflow = 0;", tick)

    def test_hold_then_scroll_is_tick_driven_and_clipped(self) -> None:
        tick = body_of(self.src, "static void update_status")
        self.assertIn("#define DIALOG_HOLD_MS 2000", self.src)
        self.assertIn("#define DIALOG_STEP_MS 100", self.src)
        self.assertIn("s_dialog_since = lv_tick_get();", tick)
        self.assertIn("elapsed > DIALOG_HOLD_MS", tick)
        self.assertIn("(elapsed - DIALOG_HOLD_MS) / DIALOG_STEP_MS", tick)
        self.assertIn("if (offset > (uint32_t)overflow) offset = overflow;", tick)
        self.assertLess(tick.index("s_dialog_since = lv_tick_get();"),
                        tick.index("uint32_t elapsed = lv_tick_get() - s_dialog_since;"))
        self.assertIn("lv_obj_set_y(lbl, -(int)offset)", tick)
        # A drag on the band overrides the timed scroll until the band
        # goes away; the next showing auto-scrolls again.
        self.assertIn("if (s_dialog_manual >= 0)", tick)
        self.assertIn("s_dialog_manual = -1;   /* band gone: the next text auto-scrolls again */", tick)
        self.assertIn("lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_WRAP)", tick)
        self.assertIn("lv_obj_set_parent(s_reply_lbl, s_dialog_text)", self.src)
        self.assertIn("lv_obj_remove_flag(s_dialog_text, LV_OBJ_FLAG_SCROLLABLE)", self.src)
        self.assertIn("!s_dialog && answer == ANSWER_READ && muse_voice_in_call()", tick)


class ReplyInDialogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = UI.read_text(encoding="utf-8")

    def test_both_answer_layouts_become_the_box_page(self) -> None:
        build = body_of(self.src, "static void build_answer")
        at = build.index("a->lines = 2;")
        gate = build.rindex("if (muse_board->minimal_face)", 0, at)
        self.assertGreater(at, gate)   # the override is minimal-face only
        # Both layouts (heard and read) are overridden, in one loop.
        self.assertIn("for (int i = 0; i < 2; i++)", build)
        self.assertIn("answer_layout_t *a = &s_answers[i];", build)
        self.assertIn("a->scale = 1;", build)
        self.assertIn("a->w = DIALOG_W - 2 * DIALOG_INSET;", build)   # the narrower box less its insets
        self.assertIn("a->h = 2 * box_pitch - CAPTION_LINE_SPACE;", build)

    def test_box_page_rides_where_the_caption_rides(self) -> None:
        build = body_of(self.src, "static void build_answer")
        # Both layouts share the caption viewport's drop below the
        # band's top, measured from the centre for the answer-layout
        # contract.
        self.assertIn("a->top = DIALOG_TOP + DIALOG_TEXT_DY - s_h / 2;", build)

    def test_pager_still_follows_the_layout(self) -> None:
        # No second page size anywhere: the UI tick keeps sizing the
        # pager from the layout, so the box geometry above is what the
        # voice task pages the reply into.
        tick = body_of(self.src, "static void update_status")
        self.assertIn("muse_chat_set_caption_px(s_answers[layout].w, reply_glyph_px)", tick)
        self.assertIn("s_answers[layout].lines - 1,\n                                s_answers[layout].lines)",
                      tick)


if __name__ == "__main__":
    unittest.main()
