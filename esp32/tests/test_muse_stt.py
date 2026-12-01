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

"""External transcription (muse_stt.c, 1123t).

The pure core between the STT_CORE markers — the WAV header with true
sizes, the multipart framing, the {"text"} extractor, the fallback
decision and the mode decision — is extracted verbatim, compiled on
the host and driven against expectations built with CPython's struct
and str. Source invariants pin the wiring: the Kconfig defaults (off,
language zh), the session's hold/record/fallback path, the console
override and the CMake entry.
"""

from __future__ import annotations

import os
import shlex
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
STT = MUSE / "muse_stt.c"
SESSION = MUSE / "muse_chat_session.cpp"
INPUT = MUSE / "muse_input.c"
KCONFIG = MUSE / "Kconfig"
CMAKE = MUSE / "CMakeLists.txt"
SANITIZE = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
ENV = {**os.environ,
       "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
       "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}

DRIVER = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "muse_stt.h"

/* ==== extracted block goes here ==== */
__BLOCK__
/* ==== end of extracted block ==== */

static char inbuf[65536];

static size_t read_stdin(void)
{
    size_t n = fread(inbuf, 1, sizeof(inbuf) - 1, stdin);
    inbuf[n] = '\0';
    return n;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        return 2;
    }
    if (!strcmp(argv[1], "boundary")) {
        printf("%s\n", muse_stt_boundary);
        return 0;
    }
    if (!strcmp(argv[1], "wav") && argc == 4) {
        uint8_t out[MUSE_STT_WAV_HEADER];
        muse_stt_wav_header(out, (uint32_t)strtoul(argv[2], NULL, 10),
                            (uint32_t)strtoul(argv[3], NULL, 10));
        fwrite(out, 1, sizeof(out), stdout);
        return 0;
    }
    if (!strcmp(argv[1], "parts") && argc == 4) {
        char buf[1024];
        int n = muse_stt_part_file_head(buf, sizeof(buf));
        printf("HEAD %d\n", n);
        if (n > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
        }
        n = muse_stt_part_field(buf, sizeof(buf), "model", argv[2]);
        printf("FIELD %d\n", n);
        if (n > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
        }
        n = muse_stt_part_field(buf, sizeof(buf), "language", argv[3]);
        printf("FIELD %d\n", n);
        if (n > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
        }
        n = muse_stt_part_tail(buf, sizeof(buf));
        printf("TAIL %d\n", n);
        if (n > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
        }
        return 0;
    }
    if (!strcmp(argv[1], "extract")) {
        size_t cap = argc == 3 ? (size_t)strtoul(argv[2], NULL, 10) : 4096;
        static char out[8192];
        size_t len = read_stdin(), full = 0;
        bool ok = muse_stt_extract_text(inbuf, len, out, cap, &full);
        if (!ok) {
            printf("FAIL\n");
            return 0;
        }
        printf("OK %zu\n", full);
        fwrite(out, 1, strlen(out), stdout);
        printf("\n===END===\n");
        return 0;
    }
    if (!strcmp(argv[1], "decide") && argc == 7) {
        muse_stt_outcome_t o = muse_stt_decide(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
                                               atoi(argv[5]), atoi(argv[6]));
        printf("%d\n", (int)o);
        return 0;
    }
    if (!strcmp(argv[1], "mode") && argc == 5) {
        printf("%d\n", muse_stt_api_for(atoi(argv[2]), atoi(argv[3]), atoi(argv[4])) ? 1 : 0);
        return 0;
    }
    if (!strcmp(argv[1], "blank") && argc == 3) {
        printf("%d\n", muse_stt_text_blank(argv[2]) ? 1 : 0);
        return 0;
    }
    return 2;
}
"""


def extract_block() -> str:
    text = STT.read_text()
    begin = text.index("/* STT_CORE_BEGIN")
    end = text.index("/* STT_CORE_END */")
    return text[begin:end]


def compile_driver(out: Path) -> None:
    src = out.with_suffix(".c")
    src.write_text(DRIVER.replace("__BLOCK__", extract_block()))
    cc = shlex.split(os.environ.get("CC", "cc"))
    result = subprocess.run(
        [*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", *SANITIZE,
         "-include", str(ROOT / "tests/host_compat.h"), "-I", str(MUSE),
         str(src), "-o", str(out)],
        capture_output=True, text=True)
    if result.returncode:
        raise AssertionError(result.stdout + result.stderr)


class SttDriver(unittest.TestCase):
    exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        tmp = tempfile.mkdtemp(prefix="muse_stt_")
        cls.exe = Path(tmp) / "stt_driver"
        compile_driver(cls.exe)

    def run_driver(self, *args: str, data: bytes = b"") -> bytes:
        result = subprocess.run([str(self.exe), *args], input=data,
                                capture_output=True, env=ENV)
        if result.returncode:
            raise AssertionError(result.stderr.decode("utf-8", "replace"))
        return result.stdout

    def boundary(self) -> str:
        return self.run_driver("boundary").decode().strip()


class WavHeaderTest(SttDriver):
    def expected(self, pcm: int, rate: int) -> bytes:
        return struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", 36 + pcm, b"WAVE", b"fmt ",
                           16, 1, 1, rate, rate * 2, 2, 16, b"data", pcm)

    def test_sizes_are_the_true_ones(self) -> None:
        for pcm, rate in [(0, 16000), (2, 16000), (32000, 16000), (640000, 16000), (12345, 8000)]:
            got = self.run_driver("wav", str(pcm), str(rate))
            self.assertEqual(got, self.expected(pcm, rate), f"pcm={pcm} rate={rate}")


class MultipartTest(SttDriver):
    def parts(self, model: str, lang: str) -> list[tuple[str, bytes]]:
        raw = self.run_driver("parts", model, lang)
        out: list[tuple[str, bytes]] = []
        pos = 0
        for tag in ("HEAD", "FIELD", "FIELD", "TAIL"):
            nl = raw.index(b"\n", pos)
            head = raw[pos:nl].decode()
            self.assertTrue(head.startswith(tag + " "), head)
            n = int(head.split()[1])
            pos = nl + 1
            out.append((tag, raw[pos:pos + max(n, 0)]))
            pos += max(n, 0)
        self.assertEqual(pos, len(raw))
        return out

    def test_framing(self) -> None:
        b = self.boundary()
        head, model, lang, tail = self.parts("whisper-1", "zh")
        self.assertEqual(head[1], (
            f"--{b}\r\n"
            'Content-Disposition: form-data; name="file"; filename="voice.wav"\r\n'
            "Content-Type: audio/wav\r\n"
            "\r\n").encode())
        # Each later part opens with the delimiter's CRLF, which is
        # what terminates the previous part's body (the WAV's, first).
        self.assertEqual(model[1], (
            f"\r\n--{b}\r\n"
            'Content-Disposition: form-data; name="model"\r\n'
            "\r\n"
            "whisper-1").encode())
        self.assertEqual(lang[1], (
            f"\r\n--{b}\r\n"
            'Content-Disposition: form-data; name="language"\r\n'
            "\r\n"
            "zh").encode())
        self.assertEqual(tail[1], f"\r\n--{b}--\r\n".encode())

    def test_empty_fields_are_omitted(self) -> None:
        _, model, lang, _ = self.parts("", "")
        self.assertEqual(model[1], b"")
        self.assertEqual(lang[1], b"")


class ExtractTextTest(SttDriver):
    def extract(self, body: str, cap: int | None = None) -> tuple[bool, int, str]:
        args = ["extract"] + ([str(cap)] if cap is not None else [])
        raw = self.run_driver(*args, data=body.encode()).decode()
        if raw.startswith("FAIL"):
            return False, 0, ""
        first, rest = raw.split("\n", 1)
        self.assertTrue(first.startswith("OK "))
        text, _ = rest.split("\n===END===", 1)
        return True, int(first.split()[1]), text

    def test_plain_and_unicode_content(self) -> None:
        self.assertEqual(self.extract('{"text":"你好世界"}'), (True, 12, "你好世界"))
        self.assertEqual(self.extract('{"id":1,"text":"second"}'), (True, 6, "second"))
        self.assertEqual(self.extract('{"text":"\\u4f60\\u597d"}'), (True, 6, "你好"))
        self.assertEqual(self.extract('{"text":"\\ud83d\\ude00"}'), (True, 4, "\U0001F600"))

    def test_escapes(self) -> None:
        ok, _, text = self.extract('{"text":"a\\"b\\\\c\\nd\\/e"}')
        self.assertTrue(ok)
        self.assertEqual(text, 'a"b\\c\nd/e')

    def test_a_text_mention_inside_a_string_is_not_the_key(self) -> None:
        self.assertEqual(self.extract('{"a":"text","text":"real"}'), (True, 4, "real"))
        self.assertEqual(self.extract('{"note":"see \\"text\\": 5","text":"hi"}'), (True, 2, "hi"))

    def test_unusable_bodies(self) -> None:
        for body in ('{"text":123}', '{"other":"x"}', '{"text":"unterminated',
                     '{"text":"bad\\q"}', '{"text":"raw\ttab"}', "not json", ""):
            self.assertFalse(self.extract(body)[0], body)

    def test_empty_and_blank_text_still_extract(self) -> None:
        self.assertEqual(self.extract('{"text":""}'), (True, 0, ""))
        self.assertEqual(self.extract('{"text":"  "}'), (True, 2, "  "))

    def test_truncation_reports_the_full_length(self) -> None:
        ok, full, text = self.extract('{"text":"abcdef"}', cap=4)
        self.assertTrue(ok)
        self.assertEqual(full, 6)
        self.assertEqual(text, "abc")

    def test_lone_surrogate_becomes_replacement(self) -> None:
        ok, _, text = self.extract('{"text":"\\ud83dx"}')
        self.assertTrue(ok)
        self.assertEqual(text, "�x")

    def test_nul_escape_becomes_replacement(self) -> None:
        # A decoded NUL would silently cut every C-string consumer.
        self.assertEqual(self.extract('{"text":"a\\u0000b"}'), (True, 5, "a�b"))

    def test_only_the_top_level_text_counts(self) -> None:
        self.assertEqual(self.extract('{"meta":{"text":"nested"},"text":"real"}'),
                         (True, 4, "real"))
        self.assertFalse(self.extract('{"text":123,"meta":{"text":"nested"}}')[0])
        self.assertEqual(self.extract('{"segments":[{"text":"seg"}],"text":"main"}'),
                         (True, 4, "main"))

    def test_a_non_object_body_is_not_a_response(self) -> None:
        self.assertFalse(self.extract('["text":"hi"]')[0])
        self.assertFalse(self.extract('"text"')[0])
        self.assertEqual(self.extract('  {"text":"x"}'), (True, 1, "x"))
        # Nothing after the outer object's close can be its member.
        self.assertFalse(self.extract('{}["text":"hi"]')[0])
        self.assertEqual(self.extract('{"a":{},"text":"x"}'), (True, 1, "x"))

    def test_unterminated_string_before_the_key(self) -> None:
        self.assertFalse(self.extract('{"a":"x\\')[0])

    def test_truncation_never_splits_a_character(self) -> None:
        # Escape-emitted character that doesn't fit whole is dropped.
        self.assertEqual(self.extract('{"text":"a\\u00e9"}', cap=3), (True, 3, "a"))
        # Raw UTF-8 cut mid-character backs off to the boundary.
        self.assertEqual(self.extract('{"text":"éé"}', cap=3), (True, 4, "é"))
        # A complete character at the edge is kept whole.
        self.assertEqual(self.extract('{"text":"éx"}', cap=3), (True, 3, "é"))
        # Only the lead byte made it in: it is dropped, not left dangling.
        self.assertEqual(self.extract('{"text":"é"}', cap=2), (True, 2, ""))
        self.assertEqual(self.extract('{"text":"你"}', cap=3), (True, 3, ""))
        # A character that doesn't fit ends the prefix: a later small
        # character may not jump the queue.
        self.assertEqual(self.extract('{"text":"\\u4f60a"}', cap=3), (True, 4, ""))


class DecideTest(SttDriver):
    # Outcome order in muse_stt.h: OK, TIMEOUT, NET, HTTP, BADRESP, EMPTY.
    def decide(self, *args: int) -> int:
        return int(self.run_driver("decide", *map(str, args)).decode().strip())

    def test_truth_table(self) -> None:
        self.assertEqual(self.decide(1, 1, 200, 1, 0), 1)   # timeout outranks all
        self.assertEqual(self.decide(1, 0, 0, 0, 0), 1)
        self.assertEqual(self.decide(0, 0, 0, 0, 0), 2)     # no exchange: network
        self.assertEqual(self.decide(0, 1, 404, 0, 0), 3)   # non-200
        self.assertEqual(self.decide(0, 1, 500, 1, 0), 3)
        self.assertEqual(self.decide(0, 1, 200, 0, 0), 4)   # 200 but no text
        self.assertEqual(self.decide(0, 1, 200, 1, 1), 5)   # 200, blank text
        self.assertEqual(self.decide(0, 1, 200, 1, 0), 0)   # the one good end


class ModeSelectTest(SttDriver):
    AUTO, PLATFORM, API = -1, 0, 1

    def mode(self, cfg: int, runtime: int, judge: int) -> int:
        return int(self.run_driver("mode", str(cfg), str(runtime), str(judge)).decode().strip())

    def test_mode_table(self) -> None:
        self.assertEqual(self.mode(1, self.AUTO, 0), 1)      # configured on
        self.assertEqual(self.mode(0, self.AUTO, 0), 0)      # configured off
        self.assertEqual(self.mode(1, self.PLATFORM, 0), 0)  # forced off
        self.assertEqual(self.mode(0, self.API, 0), 1)       # forced on (core contract)
        self.assertEqual(self.mode(1, self.AUTO, 1), 0)      # judge always platform
        self.assertEqual(self.mode(1, self.API, 1), 0)       # judge outranks the force
        self.assertEqual(self.mode(0, self.PLATFORM, 1), 0)


class BlankTest(SttDriver):
    def test_blank(self) -> None:
        for s, want in [("", 1), ("   ", 1), ("\t\n", 1), (" x ", 0), ("你好", 0)]:
            got = int(self.run_driver("blank", s).decode().strip())
            self.assertEqual(got, want, repr(s))


class SourceInvariantTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.stt = STT.read_text()
        cls.session = SESSION.read_text()
        cls.input = INPUT.read_text()
        cls.kconfig = KCONFIG.read_text()
        cls.cmake = CMAKE.read_text()

    def test_kconfig_defaults(self) -> None:
        at = self.kconfig.index("config MUSE_STT_API\n")
        block = self.kconfig[at:at + 400]
        self.assertIn('bool "Transcribe voice turns with an external API"', block)
        self.assertIn("depends on MUSE_HATCH", block)
        self.assertIn("default n", block)
        for name, default in [("MUSE_STT_API_URL", '""'), ("MUSE_STT_API_KEY", '""'),
                              ("MUSE_STT_API_MODEL", '"whisper-1"'), ("MUSE_STT_API_LANGUAGE", '"zh"')]:
            at = self.kconfig.index(f"config {name}")
            self.assertIn(f"default {default}", self.kconfig[at:at + 200], name)

    def test_session_wiring(self) -> None:
        self.assertIn("muse_stt_api_for_turn(s_turn.judge))", self.session)
        # The hold buffer is per-turn (allocated in turn_begin, freed
        # in turn_finish): an init-time allocation starved the
        # session's connect handshake on the bench.
        self.assertEqual(self.session.count("psram_alloc(MUSE_STT_WAV_HEADER + cap)"), 1)
        self.assertIn("heap_caps_free(s_turn.hold)", self.session)

    def test_hold_lifecycle_locations(self) -> None:
        def body(signature: str) -> str:
            text = self.session[self.session.index(signature):]
            return text[:text.index("\n}\n")]

        # The allocation lives in turn_begin, and NOT in the init
        # allocation block (that is the bench-proven failure mode).
        self.assertIn("psram_alloc(MUSE_STT_WAV_HEADER + cap)",
                      body("static void turn_begin(uint32_t gen)\n{"))
        # record_hold caps at the allocated size, not the full note max.
        self.assertIn("s_turn.hold_len < s_turn.hold_cap", self.session)
        init_block = self.session[self.session.index("s_in = xStreamBufferCreateWithCaps"):]
        init_block = init_block[:init_block.index("s_turn.texts")]
        self.assertNotIn("s_turn.hold =", init_block)
        # The release fires inside finish_hold (the moment the
        # recording has no reader left) and inside turn_finish (the
        # backstop for turns that never reach finish_hold).
        self.assertIn("hold_release();", body("static bool finish_hold(void)\n{"))
        self.assertIn("hold_release();", body("static void turn_finish(void)\n{"))
        self.assertIn("s_turn.api_turn ? record_hold() : record_note()", self.session)
        self.assertIn("static bool record_hold(void)", self.session)
        self.assertIn("static bool send_held_note(void)", self.session)
        self.assertIn("static bool finish_hold(void)", self.session)
        self.assertIn("falling back to the voice note", self.session)
        self.assertIn("judge probe stays on the platform voice note", self.session)
        # The platform path itself is untouched: the note still opens
        # at the press whenever the API is not selected.
        self.assertIn("if (!open_note())", self.session)

    def test_console_commands(self) -> None:
        for cmd in ('"stt=api"', '"stt=platform"', '"stt=auto"', '"stt.show"'):
            self.assertIn(cmd, self.input)

    def test_empty_url_means_unconfigured(self) -> None:
        for fn in ("muse_stt_api_selected", "muse_stt_api_for_turn"):
            body = self.stt[self.stt.index(f"bool {fn}"):]
            body = body[:body.index("\n}\n")]
            self.assertIn("STT_CFG_URL[0]", body, fn)

    def test_cmake_and_glue(self) -> None:
        self.assertIn('"muse_stt.c"', self.cmake)
        self.assertIn("esp_http_client_open", self.stt)
        self.assertIn("esp_crt_bundle_attach", self.stt)
        self.assertIn("#define STT_TIMEOUT_MS 15000", self.stt)
        # The key is sent as a header but never printed: inside the
        # status printer it may only be probed for emptiness ([0]),
        # which reports set/empty and nothing of the value.
        body = self.stt[self.stt.index("void muse_stt_print_status"):]
        body = body[:body.index("\n}\n")]
        self.assertEqual(body.count("STT_CFG_KEY"), 1)
        self.assertIn("STT_CFG_KEY[0]", body)
        self.assertIn("snprintf(auth, sizeof(auth), \"Bearer %s\", STT_CFG_KEY)", self.stt)


if __name__ == "__main__":
    unittest.main()
