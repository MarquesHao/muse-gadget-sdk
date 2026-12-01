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

"""Generic device.guide assembly behaviour (cmake/device_guide.cmake).

Restored in the 1123p audit-fix round: these cases lived in
test_muse_meeting.py's DeviceGuideAssemblyTest and were deleted with
that file, but they pin guide-assembly behaviour that has nothing to
do with meeting mode -- the default guide assembles, a leading HTML
comment is stripped, and missing / unterminated-comment / empty /
oversize guides are refused. The method bodies are verbatim from the
deleted file. (The project-guide-specific cases from that class --
overlay selection, pinned assembled bytes, guide wording -- are not
here: the wording/bytes pins named the removed Meeting mode, and
guide assembly for every configured guide is covered by
test_link_device_description.py.)
"""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def assemble(out: Path, guide: str | None) -> subprocess.CompletedProcess:
    defines = [f"-DCONFIG_MUSE_DEVICE_GUIDE={guide}"] if guide else []
    return subprocess.run(
        ["cmake", f"-DGUIDE_OUT={out}", *defines, "-P",
         str(ROOT / "cmake/device_guide.cmake")],
        capture_output=True, text=True)


def flat(text: str) -> str:
    """CMake wraps its error messages to the terminal width, and the wrap
    point moves with the length of the paths in the message (a long
    TMPDIR alone is enough). Match refusal phrases on whitespace-flattened
    stderr so the assertion does not depend on where the wrap landed."""
    return " ".join(text.split())


@unittest.skipUnless(shutil.which("cmake"), "cmake unavailable")
@unittest.skipUnless(shutil.which("cmake"), "cmake unavailable")
class DeviceGuideAssemblyTest(unittest.TestCase):
    def test_default_guide_still_assembles(self):
        with tempfile.TemporaryDirectory() as name:
            out = Path(name) / "guide.md"
            ran = assemble(out, None)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertTrue(out.read_text().startswith("# "))

    def test_leading_comment_is_stripped_from_a_synthetic_guide(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("<!-- license\nheader -->\n# Synthetic\n\nBody.\n")
            out = Path(name) / "out.md"
            ran = assemble(out, str(src))
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertEqual(out.read_text(), "# Synthetic\n\nBody.\n")

    def test_missing_guide_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            ran = assemble(Path(name) / "out.md", "no/such-guide.md")
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("not found", flat(ran.stderr))

    def test_unterminated_comment_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("<!-- never closed\n# Hi\n")
            ran = assemble(Path(name) / "out.md", str(src))
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("unterminated HTML comment", flat(ran.stderr))

    def test_empty_guide_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("<!-- only a comment -->\n")
            ran = assemble(Path(name) / "out.md", str(src))
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("must be 1 to 4096", flat(ran.stderr))

    def test_oversize_guide_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("# Big\n" + "x" * 5000 + "\n")
            ran = assemble(Path(name) / "out.md", str(src))
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("must be 1 to 4096", flat(ran.stderr))


if __name__ == "__main__":
    unittest.main()


if __name__ == "__main__":
    unittest.main()
