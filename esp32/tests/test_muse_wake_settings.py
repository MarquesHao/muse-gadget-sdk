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

"""Seamless wake: the settings (Hugh, 2026-11-24; the feature
itself landed in 1123o, 2026-11-25 — see test_muse_wake.py).

* muse_settings stores the switch (default OFF), the wake mode
  (wake at once, or judge first) and the wake word, all in NVS
  like every other setting, loaded and clamped at init, and
  carried on the boot log line so their persistence is provable
  hands-free. The wake word is legacy since 1123o: the word is
  fixed ("Hi Muse", the one trained model), the stored value
  stays so old saves load unchanged, and nothing reads it;
* a Wake page off the settings home list, built from the same
  blocks as every other page (a switch row, one checkmark choice
  group, a note), whose note now describes the shipped feature
  and its plugged-in gate plainly;
* the serial bench flips the same persisted setters a finger
  drives (">set.wake=", ">set.wakemode=", ">set.wakeword=").
"""

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
SETTINGS_C = (MUSE / "muse_settings.c").read_text()
SETTINGS_H = (MUSE / "muse_settings.h").read_text()
SETTINGS_UI_C = (MUSE / "muse_settings_ui.c").read_text()
INPUT_C = (MUSE / "muse_input.c").read_text()
VOICE_C = (MUSE / "muse_voice.c").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class WakeSettingsStoreTest(unittest.TestCase):
    def test_defaults_are_off_fixed_word_hello_muse(self):
        self.assertIn(".wake_on = false,", SETTINGS_C)
        self.assertIn(".wake_mode = MUSE_WAKE_MODE_WORD,", SETTINGS_C)
        self.assertIn(".wake_word = MUSE_WAKE_WORD_HELLO,", SETTINGS_C)

    def test_the_enums_name_modes_and_words_in_order(self):
        # Mode order is the page's row order: the fixed wake word
        # first, the judged mention second.
        self.assertIn("enum { MUSE_WAKE_MODE_WORD, MUSE_WAKE_MODE_JUDGE, MUSE_WAKE_MODE_COUNT };",
                      SETTINGS_H)
        # Word order is Hugh's list: 你好 Muse, Muse 你好, 嗨 Muse.
        self.assertIn("enum { MUSE_WAKE_WORD_HELLO, MUSE_WAKE_WORD_MUSE_HELLO, MUSE_WAKE_WORD_HI, "
                      "MUSE_WAKE_WORD_COUNT };", SETTINGS_H)
        self.assertIn("MUSE_SETTING_WAKE,", SETTINGS_H)

    def test_persisted_in_nvs_loaded_and_clamped(self):
        self.assertIn('"wake_on"', SETTINGS_C)
        self.assertIn('"wake_mode"', SETTINGS_C)
        self.assertIn('"wake_word"', SETTINGS_C)
        self.assertIn("s.wake_mode = clampi(s.wake_mode, 0, MUSE_WAKE_MODE_COUNT - 1);", SETTINGS_C)
        self.assertIn("s.wake_word = clampi(s.wake_word, 0, MUSE_WAKE_WORD_COUNT - 1);", SETTINGS_C)

    def test_getters_and_setters_are_public(self):
        self.assertIn("bool muse_settings_wake_on(void);", SETTINGS_H)
        self.assertIn("int muse_settings_wake_mode(void);", SETTINGS_H)
        self.assertIn("int muse_settings_wake_word(void);", SETTINGS_H)
        self.assertIn("void muse_settings_set_wake_on(bool on);", SETTINGS_H)
        self.assertIn("void muse_settings_set_wake_mode(int mode);", SETTINGS_H)
        self.assertIn("void muse_settings_set_wake_word(int word);", SETTINGS_H)

    def test_setters_save_and_notify(self):
        on = segment(SETTINGS_C, "void muse_settings_set_wake_on(bool on)", "\n}\n")
        self.assertIn('save_u8("wake_on", on);', on)
        self.assertIn("notify(MUSE_SETTING_WAKE);", on)
        mode = segment(SETTINGS_C, "void muse_settings_set_wake_mode(int mode)", "\n}\n")
        self.assertIn("clampi(mode, 0, MUSE_WAKE_MODE_COUNT - 1)", mode)
        self.assertIn('save_u8("wake_mode", s.wake_mode);', mode)
        self.assertIn("notify(MUSE_SETTING_WAKE);", mode)
        word = segment(SETTINGS_C, "void muse_settings_set_wake_word(int word)", "\n}\n")
        self.assertIn("clampi(word, 0, MUSE_WAKE_WORD_COUNT - 1)", word)
        self.assertIn('save_u8("wake_word", s.wake_word);', word)
        self.assertIn("notify(MUSE_SETTING_WAKE);", word)

    def test_the_boot_line_carries_the_wake_state(self):
        # The bench reads persistence off the settings boot line,
        # like it does for volume, brightness and the idle timer.
        self.assertIn("wake %s mode %d word %d", SETTINGS_C)


class WakePageTest(unittest.TestCase):
    def test_the_page_is_registered_and_reachable_from_home(self):
        self.assertIn("static const page_t WAKE = { &s_wake, build_wake_page };", SETTINGS_UI_C)
        self.assertIn('row(g, LV_SYMBOL_BELL, TR("Wake-up", "无感唤醒"), &s_home_wake, on_nav, (void *)&WAKE);',
                      SETTINGS_UI_C)
        home_tick = segment(SETTINGS_UI_C, "static void tick_home(void)", "\n}\n")
        self.assertIn('set_text(s_home_wake, muse_settings_wake_on() ? TR("On", "开") : TR("Off", "关"));',
                      home_tick)
        drop = segment(SETTINGS_UI_C, "static void drop(lv_obj_t *p)", "\n}\n")
        self.assertIn("&s_wake", drop)
        # The bench opens it by name, appended after the existing
        # pages so their indices stand.
        self.assertIn(', "wake"', SETTINGS_UI_C)
        self.assertIn(", &WAKE", SETTINGS_UI_C)

    def test_the_page_carries_switch_modes_and_the_note(self):
        build = segment(SETTINGS_UI_C, "static void build_wake_page(lv_obj_t *tile)", "\n}\n")
        self.assertIn('page(tile, TR("WAKE-UP", "无感唤醒"), true, &list)', build)
        self.assertIn('switch_row(sw_group, TR("Seamless wake", "无感唤醒"), muse_settings_wake_on(), on_wake_sw)',
                      build)
        self.assertIn('section(list, TR("Wake when:", "唤醒方式："))', build)
        self.assertIn("wake_mode_display_name(i), &s_wake_mode_checks[i], on_wake_mode_choice", build)
        # No wake-word choice since 1123o: the word is fixed.
        self.assertNotIn("唤醒词：", build)
        self.assertNotIn("wake_word_display_name", build)
        # The note, verbatim: what wakes it, and the plugged-in
        # gate. The in-development wording is gone for good.
        self.assertIn("语音对讲模式下，喊「嗨 Muse」即可唤醒。仅在插着电源时监听：屏保中或亮屏空闲时有效，熄屏不唤醒。", build)
        self.assertIn('In Talk mode, say \\"Hi Muse\\" to wake it. It only listens while plugged in', build)
        self.assertNotIn("开发中", build)
        self.assertNotIn("in development", SETTINGS_UI_C)

    def test_the_page_reuses_the_shared_blocks_only(self):
        # Style parity is a requirement (Hugh): the page is switch
        # rows, choice rows, groups, sections and a note — no raw
        # widgets, no private colours or surfaces of its own.
        build = segment(SETTINGS_UI_C, "static void build_wake_page(lv_obj_t *tile)", "\n}\n")
        self.assertIn("switch_row(", build)
        self.assertIn("group(list)", build)
        self.assertIn("note(list,", build)
        self.assertNotIn("lv_switch_create", build)
        self.assertNotIn("lv_slider_create", build)
        self.assertNotIn("lv_obj_set_style_bg_color", build)
        self.assertNotIn("lv_obj_set_style_text_font", build)

    def test_the_names_match_the_settings_enums(self):
        self.assertIn('_Static_assert(WAKE_MODE_COUNT == MUSE_WAKE_MODE_COUNT,', SETTINGS_UI_C)
        self.assertIn('{ "直接唤醒", "先判断" }', SETTINGS_UI_C)
        self.assertIn('{ "Wake at once", "Judge first" }', SETTINGS_UI_C)
        # The word choice is gone from the page entirely (the
        # settings store keeps the key; the UI drops the rows).
        self.assertNotIn("WAKE_WORD_NAMES", SETTINGS_UI_C)
        self.assertNotIn("on_wake_word_choice", SETTINGS_UI_C)
        self.assertNotIn("s_wake_word_checks", SETTINGS_UI_C)

    def test_note_says_a_mid_run_enable_can_need_a_restart(self):
        # 1123o boot-reserve round: the note must carry the whole
        # truth of enabling mid-run — immediate when memory
        # allows, after a restart when it does not — appended to
        # the round-one wording, whose prefix stays pinned above.
        self.assertIn("Switching it on starts listening at once when there is memory to spare, or after a restart.",
                      SETTINGS_UI_C)
        self.assertIn("开启时内存够就立即开始监听，不够时重启后开始监听。",
                      SETTINGS_UI_C)

    def test_hint_line_reports_the_blocked_enable(self):
        # Reserve state 3 (wanted but not built) gets its own
        # line on the page, driven by the same tick that follows
        # the switch, and flipping the switch repaints at once.
        self.assertIn("s_wake_hint = note(list, \"\");", SETTINGS_UI_C)
        tick = segment(SETTINGS_UI_C, "static void tick_wake(void)\n{", "\n}\n")
        self.assertIn("muse_wake_reserve_state() == 3", tick)
        self.assertIn("Not listening yet: not enough free memory. Restart the gadget to start listening.",
                      tick)
        self.assertIn("set_text(s_wake_hint, hint);", tick)
        sw = segment(SETTINGS_UI_C, "static void on_wake_sw(lv_event_t *e)", "\n}\n")
        self.assertIn("tick_wake();", sw)

    def test_handlers_and_tick_drive_the_real_settings(self):
        sw = segment(SETTINGS_UI_C, "static void on_wake_sw(lv_event_t *e)", "\n}\n")
        self.assertIn("muse_settings_set_wake_on(", sw)
        mode = segment(SETTINGS_UI_C, "static void on_wake_mode_choice(lv_event_t *e)", "\n}\n")
        self.assertIn("muse_settings_set_wake_mode(", mode)
        tick = segment(SETTINGS_UI_C, "static void tick_wake(void)\n{", "\n}\n")
        # The tick follows the settings (the bench can move them):
        # the switch state and the mode checkmarks.
        self.assertIn("lv_obj_set_state(s_wake_sw, LV_STATE_CHECKED, on);", tick)
        self.assertIn("i == mode ? LV_SYMBOL_OK : \"\"", tick)
        self.assertNotIn("wake_word", tick)


class WakeBenchTest(unittest.TestCase):
    def test_bench_drives_the_real_settings(self):
        self.assertIn('"set.wake="', INPUT_C)
        self.assertIn("muse_settings_set_wake_on(true);", INPUT_C)
        self.assertIn("muse_settings_set_wake_on(false);", INPUT_C)
        self.assertIn('"set.wakemode="', INPUT_C)
        self.assertIn("muse_settings_set_wake_mode(atoi(line + 13));", INPUT_C)
        self.assertIn('"set.wakeword="', INPUT_C)
        self.assertIn("muse_settings_set_wake_word(atoi(line + 13));", INPUT_C)


class WakeFeatureWiringTest(unittest.TestCase):
    """1123o wired the feature up: the voice path reads the mode
    for its wake turn. The sleep decider still doesn't: listening
    never changes when the screen sleeps — a dark screen is deaf
    because the gate says so, not because sleep was redefined."""

    def test_the_voice_path_reads_the_wake_mode(self):
        self.assertIn("muse_settings_wake_mode()", VOICE_C)

    def test_the_sleep_decider_never_reads_the_wake_settings(self):
        body = segment(INPUT_C, "static void check_sleep(void)", "\n}\n")
        self.assertNotIn("muse_settings_wake", body)


if __name__ == "__main__":
    unittest.main()
