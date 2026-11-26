# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Tap-to-call sealed; the voice mode itself stays (Hugh, 2026-11-22).

Hugh parked the realtime call after trying it on the real device —
but only the dial. His correction the same day: the voice mode
(hold to talk, send a voice note, spoken replies) must stay whole;
the first pass at sealing removed the whole mode and is reverted
here. What is sealed, exactly:

* the tap gesture in voice mode no longer starts a realtime call
  on the gadget: muse_voice.c's NOTE_TAP branch that runs
  run_call(false, 0) now compiles out the 1.75C board, so a gadget
  tap falls through to too_short() ("hold longer to talk"); other
  boards keep tap-to-call, and run_call itself stays in the tree;
* nothing else about the mode changed: all three modes are offered
  in the settings page and the quick tile, the settings getter
  returns the stored mode verbatim (no coercion), and the spoken
  reply path (muted only in text mode) is untouched;
* the mode is renamed so nothing promises a call: "Voice talk" /
  the Chinese name for voice talk in both name tables, the sound
  page help, and the key hints no longer mention tapping to call;
* the console token follows: >mode=talk selects the mode, while
  >mode=call is refused with a note (its own test file).

Unsealing the dial is restoring the NOTE_TAP branch in muse_voice.c.
"""

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
SETTINGS_C = (MUSE / "muse_settings.c").read_text()
SETTINGS_UI_C = (MUSE / "muse_settings_ui.c").read_text()
UI_C = (MUSE / "muse_ui.c").read_text()
VOICE_C = (MUSE / "muse_voice.c").read_text()
AUDIO_C = (MUSE / "muse_audio.c").read_text()
CHAT_CPP = (MUSE / "muse_chat_session.cpp").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class TapSealTest(unittest.TestCase):
    def test_tap_to_call_branch_excludes_the_gadget_board(self) -> None:
        # The branch survives for other boards; the 1.75C gadget is
        # compiled out of it, so a gadget tap can never dial.
        self.assertIn("!CONFIG_MUSE_BOARD_WAVESHARE_S3_175C", VOICE_C)
        branch = segment(VOICE_C, "#if CONFIG_MUSE_REALTIME_VOICE && !CONFIG_MUSE_BOARD_M5STACK_STOPWATCH",
                         "#endif")
        self.assertIn("!CONFIG_MUSE_BOARD_WAVESHARE_S3_175C", branch)
        self.assertIn("run_call(false, 0);", branch)

    def test_the_seal_is_documented_at_the_branch(self) -> None:
        self.assertIn("tap-to-call is sealed", VOICE_C)

    def test_run_call_stays_in_the_tree(self) -> None:
        self.assertIn("static void run_call(bool ptt, size_t waking_chunks)", VOICE_C)


class VoiceModeRestoredTest(unittest.TestCase):
    def test_getter_returns_the_stored_mode_verbatim(self) -> None:
        getter = segment(SETTINGS_C, "int muse_settings_gadget_mode(void)", "\n")
        self.assertIn("return s.gadget_mode;", getter)
        self.assertNotIn("MUSE_GADGET_MODE_CALL ? MUSE_GADGET_MODE_TEXT", SETTINGS_C)

    def test_settings_page_offers_all_three_modes(self) -> None:
        self.assertIn("kSelectableModes[] = { MUSE_GADGET_MODE_CALL, MUSE_GADGET_MODE_TEXT, "
                      "MUSE_GADGET_MODE_MEETING }", SETTINGS_UI_C)
        build = segment(SETTINGS_UI_C, "static void build_sound_page(", "\nstatic void tick_sound")
        self.assertIn("kSelectableModes[k]", build)

    def test_quick_tile_offers_all_three_modes(self) -> None:
        self.assertIn("SELECTABLE_MODES[] = { MUSE_GADGET_MODE_CALL, MUSE_GADGET_MODE_TEXT, "
                      "MUSE_GADGET_MODE_MEETING }", UI_C)
        # All three build styles (rows, segments, plain rows) iterate it.
        self.assertEqual(UI_C.count("int i = SELECTABLE_MODES[k];"), 3)

    def test_quick_refresh_still_covers_every_mode_slot(self) -> None:
        refresh = segment(UI_C, "static void quickset_refresh(void)", "\n}\n")
        self.assertIn("for (int i = 0; i < MUSE_GADGET_MODE_COUNT; i++)", refresh)

    def test_spoken_replies_still_keyed_on_not_text_mode(self) -> None:
        # Voice mode speaks its replies; only text mode mutes them.
        # This is the behaviour the first sealing pass broke by
        # coercing the stored voice selection to text.
        self.assertIn("muse_settings_gadget_mode() == MUSE_GADGET_MODE_TEXT", AUDIO_C)
        self.assertIn("muse_settings_gadget_mode() != MUSE_GADGET_MODE_TEXT", CHAT_CPP)


class RenamedNotCallTest(unittest.TestCase):
    def test_mode_names_say_talk_not_call(self) -> None:
        for text in (SETTINGS_UI_C, UI_C):
            self.assertIn('"Voice talk"', text)
            self.assertIn('"语音对讲"', text)
            self.assertNotIn('"Voice call"', text)
            self.assertNotIn('"语音通话"', text)

    def test_help_describes_voice_talk_and_the_parked_dial(self) -> None:
        desc = segment(SETTINGS_UI_C, "#define SOUND_MODE_DESC", "#define SOUND_SPEAKER")
        self.assertIn("Voice talk: hold the top key to talk; replies are spoken aloud", desc)
        self.assertIn("tap-to-call is parked", desc)
        self.assertIn("语音对讲：按住顶部键说话，回复出声", desc)
        self.assertIn("轻点不再拨号", desc)

    def test_key_hints_no_longer_mention_tap_to_call(self) -> None:
        self.assertNotIn("tap to call", UI_C)
        self.assertNotIn("轻点通话", UI_C)
        self.assertIn('"Top key: hold to talk"', UI_C)


if __name__ == "__main__":
    unittest.main()
