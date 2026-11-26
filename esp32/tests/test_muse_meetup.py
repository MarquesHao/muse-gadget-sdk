"""Meeting upload (1123p): source pins for the VM archive channel.

The channel itself (Link daemon requests, POST /fs/write with
data_base64 + append) is bench-proven by >meetup.probe; these pins
keep the wiring and the load-bearing details from drifting: the
console dispatch, the Kconfig/overlay switch, the chunk size being
a multiple of 3 (base64 quanta must never straddle two requests),
and the rule that a bare HTTP 200 is not success — the daemon's
{ok,...} envelope decides.
"""

import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
MEETUP = (ROOT / "components/muse/muse_meetup.c").read_text(encoding="utf-8")
INPUT = (ROOT / "components/muse/muse_input.c").read_text(encoding="utf-8")
KCONFIG = (ROOT / "components/muse/Kconfig").read_text(encoding="utf-8")
CMAKE = (ROOT / "components/muse/CMakeLists.txt").read_text(encoding="utf-8")
OVERLAY = (ROOT / "devices/sdkconfig.muse-gadget-v1").read_text(encoding="utf-8")


class TestMeetupWiring(unittest.TestCase):
    def test_console_dispatch(self):
        self.assertIn('strncmp(line, "meetup.", 7)', INPUT)
        self.assertIn("muse_meetup_command(line + 7)", INPUT)
        self.assertIn('#include "muse_meetup.h"', INPUT)

    def test_kconfig_and_overlay(self):
        self.assertIn("config MUSE_MEETUP", KCONFIG)
        self.assertIn("CONFIG_MUSE_MEETUP=y", OVERLAY)
        self.assertIn('if(CONFIG_MUSE_MEETUP)', CMAKE)
        self.assertIn('"muse_meetup.c"', CMAKE)

    def test_fs_routes(self):
        self.assertIn('"/fs/write"', MEETUP)
        self.assertIn('"/fs/read"', MEETUP)
        self.assertIn("data_base64", MEETUP)

    def test_chunk_raw_is_base64_aligned(self):
        m = re.search(r"#define FS_CHUNK_RAW (\d+)", MEETUP)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group(1)) % 3, 0)

    def test_send_piece_within_session_bound(self):
        m = re.search(r"#define FS_SEND_PIECE (\d+)", MEETUP)
        self.assertIsNotNone(m)
        self.assertLessEqual(int(m.group(1)), 8192)

    def test_ack_envelope_decides_not_status_alone(self):
        # A 200 whose {ok} is false is a refusal (fs routes not
        # enabled for the token); both write paths must check it.
        self.assertIn("fs_ack_ok", MEETUP)
        self.assertGreaterEqual(MEETUP.count("!fs_ack_ok()"), 2)

    def test_probe_paths(self):
        self.assertIn("gadget-meetings/.probe/small.txt", MEETUP)
        self.assertIn("gadget-meetings/.probe/big.bin", MEETUP)
        # One 5-minute segment at the meeting format's byte rate.
        self.assertIn("2416500", MEETUP)


if __name__ == "__main__":
    unittest.main()
