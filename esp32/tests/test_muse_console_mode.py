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

"""The serial console's gadget-mode bench command (">mode=...").

The command exists so the mode switch can be driven end to end over
the USB console without fingers. It must stay a pure test channel:

* it switches through the same persisted setter the settings UI uses
  (muse_settings_set_gadget_mode), never a private side path, so the
  voice loop sees exactly the change a finger would make;
* the two names map one-to-one onto the gadget modes, in enum order;
* the voice mode's name is "talk", not "call": only the realtime
  dial is sealed off (Hugh, 2026-11-22), so "call" is refused with
  a note pointing at "talk" — the mode itself stays selectable;
* an unknown name changes nothing and reports the valid names;
* the command is claimed by the console (returns true) before the
  chat fallthrough can see it.

Meeting mode was removed in 1123p (Hugh, 2026-11-26: the gadget is a
conversation device — text plus voice talk only). The second class
below pins that removal at the console surface: ">mode=meeting" is
just an unknown name (refused, mode unchanged), the meet.* command
family and the meetup probe are gone, and no meeting code is left
in the firmware tree to reach them through.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"
INPUT_C = (MUSE / "muse_input.c").read_text()
SETTINGS_H = (MUSE / "muse_settings.h").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    j = text.index(end, i)
    return text[i:j]


SET_MODE = segment(INPUT_C, "static void set_gadget_mode(", "\n/*\n * Console-only commands")
DISPATCH = segment(INPUT_C, 'if (!strncmp(line, "mode=", 5))', "return true;\n    }")


class ModeCommandTest(unittest.TestCase):
    def test_names_cover_every_gadget_mode_in_order(self) -> None:
        enum = re.search(r"enum \{ (MUSE_GADGET_MODE_[A-Z]+(?:, MUSE_GADGET_MODE_[A-Z]+)*), MUSE_GADGET_MODE_COUNT \};",
                         SETTINGS_H)
        self.assertIsNotNone(enum)
        modes = [m.strip() for m in enum.group(1).split(",")]
        self.assertEqual(modes, ["MUSE_GADGET_MODE_CALL", "MUSE_GADGET_MODE_TEXT"])
        for mode, name in zip(modes, ["talk", "text"]):
            self.assertIn(f'[{mode}] = "{name}"', SET_MODE)

    def test_switch_goes_through_the_settings_setter(self) -> None:
        self.assertIn("muse_settings_set_gadget_mode(m);", SET_MODE)
        # The echo reports the mode the setter actually landed on.
        self.assertIn('printf("@mode %s\\n", names[muse_settings_gadget_mode()]);', SET_MODE)

    def test_call_is_refused_and_changes_nothing(self) -> None:
        # The refusal sits before the switch loop and returns: the
        # setter is never reached for "call". Only the dial is
        # sealed; the note points at the mode's real name, "talk".
        sealed = SET_MODE.index('\\"call\\" (tap-to-call) is sealed')
        setter = SET_MODE.index("muse_settings_set_gadget_mode(m);")
        self.assertLess(sealed, setter)
        refusal = SET_MODE[:setter]
        self.assertIn('!strcmp(name, "call")', refusal)
        self.assertIn('the voice mode is \\"talk\\"', refusal)
        self.assertIn("return;", refusal[refusal.index("is sealed"):])

    def test_unknown_mode_changes_nothing_and_lists_names(self) -> None:
        err = SET_MODE.index("unknown mode")
        setter = SET_MODE.index("muse_settings_set_gadget_mode(m);")
        self.assertGreater(err, setter)  # only reached after no name matched
        self.assertIn('unknown mode \\"%s\\": talk text', SET_MODE)

    def test_poke_precedes_the_switch(self) -> None:
        self.assertLess(SET_MODE.index("muse_state_poke();"),
                        SET_MODE.index("muse_settings_set_gadget_mode(m);"))

    def test_console_claims_the_command(self) -> None:
        self.assertIn("set_gadget_mode(line + 5);", DISPATCH)
        console = segment(INPUT_C, "static bool console_command(", "\n/*\n * Bench testing over the USB cable")
        self.assertLess(console.index('strncmp(line, "mode=", 5)'),
                        console.index('strncmp(line, "chat", 4)'))


class MeetingUnreachableTest(unittest.TestCase):
    """1123p: the meeting entry points must not exist, not just idle."""

    def test_mode_meeting_is_refused_as_an_unknown_mode(self) -> None:
        # "meeting" is not a name in the switch table, so it reaches
        # only the unknown-mode error — which lists talk/text — and
        # the setter is never called for it.
        self.assertNotIn('"meeting"', SET_MODE)
        self.assertNotIn("MUSE_GADGET_MODE_MEETING", SETTINGS_H)
        self.assertNotIn("MUSE_GADGET_MODE_MEETING", SET_MODE)
        err = SET_MODE.index("unknown mode")
        self.assertIn('talk text\\n", name', SET_MODE[err:])

    def test_meet_command_family_is_gone_from_the_console(self) -> None:
        for cmd in ("meet.list", "meet.start", "meet.end", "meet.dump=",
                    "meet.del=", "meet.clear", "meetup."):
            self.assertNotIn(f'"{cmd}"', INPUT_C)
            self.assertNotIn(f'"{cmd}', INPUT_C)
        self.assertNotIn("muse_meeting_", INPUT_C)
        self.assertNotIn("muse_meetup_", INPUT_C)

    def test_meeting_modules_are_gone(self) -> None:
        for name in ("muse_meeting.c", "muse_meeting.h",
                     "muse_meetup.c", "muse_meetup.h"):
            self.assertFalse((MUSE / name).exists(), name)

    def test_no_meeting_symbols_left_in_the_firmware(self) -> None:
        # The storage mount that the frame library shares with the
        # old meeting module survives as muse_storage (its header
        # names the history); everything else must be clean.
        for path in sorted(MUSE.glob("muse_*.c")) + sorted(MUSE.glob("muse_*.h")):
            if path.name.startswith("muse_storage"):
                continue
            text = path.read_text()
            self.assertNotIn("muse_meeting", text, path.name)
            self.assertNotIn("MUSE_MEET", text, path.name)
            self.assertNotIn("muse_state_meeting", text, path.name)
            self.assertNotIn("GADGET_MODE_MEETING", text, path.name)

    def test_storage_mount_survives_for_the_frame_library(self) -> None:
        # Shared path, not meeting code: the frame player's library
        # lives on the same partition, mounted through muse_storage.
        self.assertTrue((MUSE / "muse_storage.c").exists())
        self.assertTrue((MUSE / "muse_storage.h").exists())
        frames = (MUSE / "muse_frames.c").read_text()
        self.assertIn("muse_storage_read_mount()", frames)
        app = (MUSE / "muse_app.c").read_text()
        self.assertIn("muse_storage_mount()", app)


if __name__ == "__main__":
    unittest.main()
