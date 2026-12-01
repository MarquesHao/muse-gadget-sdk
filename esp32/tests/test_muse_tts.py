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

"""External speech (muse_tts.c, 1123u).

The pure core between the TTS_CORE markers — the synthesis request
body with its JSON escaping, the audio-URL extractor for the
non-streaming response, the failure decision, the play-or-platform
action decision and the mode decision — is extracted verbatim,
compiled on the host and driven against expectations built in
Python. Source invariants pin the wiring: the Kconfig defaults (off,
empty URL/key, the CosyVoice flash model and its documentation
voice), the session's fetch/fallback path, the console override, the
CMake entry, and that the key is a header value only — never
printed, and never sent on the audio download.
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
TTS = MUSE / "muse_tts.c"
TTS_H = MUSE / "muse_tts.h"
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

#include "muse_tts.h"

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
    if (!strcmp(argv[1], "body") && argc == 6) {
        static char out[8192];
        size_t len = read_stdin();
        int n = muse_tts_build_body(out, (size_t)strtoul(argv[5], NULL, 10),
                                    argv[2], argv[3], inbuf, len, atoi(argv[4]));
        if (n < 0) {
            printf("FAIL\n");
            return 0;
        }
        printf("OK %d\n", n);
        fwrite(out, 1, (size_t)n, stdout);
        printf("\n");
        return 0;
    }
    if (!strcmp(argv[1], "extract")) {
        size_t cap = argc == 3 ? (size_t)strtoul(argv[2], NULL, 10) : 1024;
        static char out[8192];
        size_t len = read_stdin();
        if (!muse_tts_extract_url(inbuf, len, out, cap)) {
            printf("FAIL\n");
            return 0;
        }
        printf("OK\n");
        fwrite(out, 1, strlen(out), stdout);
        printf("\n===END===\n");
        return 0;
    }
    if (!strcmp(argv[1], "decide") && argc == 6) {
        muse_tts_outcome_t o = muse_tts_decide(atoi(argv[2]), atoi(argv[3]),
                                               atoi(argv[4]), atoi(argv[5]));
        printf("%d\n", (int)o);
        return 0;
    }
    if (!strcmp(argv[1], "action") && argc == 3) {
        printf("%d\n", (int)muse_tts_action((size_t)strtoul(argv[2], NULL, 10)));
        return 0;
    }
    if (!strcmp(argv[1], "mode") && argc == 4) {
        printf("%d\n", muse_tts_api_for(atoi(argv[2]), atoi(argv[3])) ? 1 : 0);
        return 0;
    }
    if (!strcmp(argv[1], "plausible") && argc == 2) {
        size_t len = read_stdin();
        printf("%d\n", muse_tts_audio_plausible((const uint8_t *)inbuf, len) ? 1 : 0);
        return 0;
    }
    return 2;
}
"""


def extract_block() -> str:
    text = TTS.read_text()
    begin = text.index("/* TTS_CORE_BEGIN")
    end = text.index("/* TTS_CORE_END */")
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


class TtsDriver(unittest.TestCase):
    exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        tmp = tempfile.mkdtemp(prefix="muse_tts_")
        cls.exe = Path(tmp) / "tts_driver"
        compile_driver(cls.exe)

    def run_driver(self, *args: str, data: bytes = b"") -> bytes:
        result = subprocess.run([str(self.exe), *args], input=data,
                                capture_output=True, env=ENV)
        if result.returncode:
            raise AssertionError(result.stderr.decode("utf-8", "replace"))
        return result.stdout


class BuildBodyTest(TtsDriver):
    def body(self, model: str, voice: str, text: bytes, cap: int = 4096,
             rate: int = 120) -> tuple[bool, str]:
        raw = self.run_driver("body", model, voice, str(rate), str(cap), data=text).decode()
        if raw.startswith("FAIL"):
            return False, ""
        first, rest = raw.split("\n", 1)
        self.assertTrue(first.startswith("OK "))
        got = rest.rstrip("\n")
        self.assertEqual(int(first.split()[1]), len(got.encode()))
        return True, got

    def test_shape_is_the_documented_one(self) -> None:
        ok, got = self.body("cosyvoice-v3-flash", "longanyang", "你好".encode())
        self.assertTrue(ok)
        self.assertEqual(got, '{"model":"cosyvoice-v3-flash","input":{"text":"你好",'
                              '"voice":"longanyang","format":"mp3","sample_rate":24000,'
                              '"rate":1.2}}')

    def test_rate_formats_as_a_plain_number(self) -> None:
        for rate_x100, want in [(120, "1.2"), (100, "1"), (200, "2"), (50, "0.5"),
                                (125, "1.25"), (105, "1.05"), (110, "1.1"), (99, "0.99"),
                                (0, "1"), (-50, "1")]:
            ok, got = self.body("m", "v", b"x", rate=rate_x100)
            self.assertTrue(ok)
            self.assertIn(f'"rate":{want}}}', got, f"rate_x100={rate_x100}")

    def test_empty_text_is_an_empty_field(self) -> None:
        ok, got = self.body("m", "v", b"")
        self.assertTrue(ok)
        self.assertIn('"text":""', got)

    def test_escaping(self) -> None:
        ok, got = self.body("m", "v", '说"好"\\路\n行\t\x01完'.encode())
        self.assertTrue(ok)
        self.assertIn('"text":"说\\"好\\"\\\\路\\n行\\t\\u0001完"', got)

    def test_nul_in_text_escapes(self) -> None:
        ok, got = self.body("m", "v", b"a\x00b")
        self.assertTrue(ok)
        self.assertIn('"text":"a\\u0000b"', got)

    def test_model_and_voice_escape_too(self) -> None:
        ok, got = self.body('mo"del', "vo\\ice", b"x")
        self.assertTrue(ok)
        self.assertTrue(got.startswith('{"model":"mo\\"del"'))
        self.assertIn('"voice":"vo\\\\ice"', got)

    def test_exact_fit_boundary(self) -> None:
        ok, got = self.body("cosyvoice-v3-flash", "longanyang", "你好".encode())
        self.assertTrue(ok)
        need = len(got.encode()) + 1   # the body plus its NUL
        ok2, got2 = self.body("cosyvoice-v3-flash", "longanyang", "你好".encode(), cap=need)
        self.assertTrue(ok2)
        self.assertEqual(got2, got)
        ok3, _ = self.body("cosyvoice-v3-flash", "longanyang", "你好".encode(), cap=need - 1)
        self.assertFalse(ok3)


class ExtractUrlTest(TtsDriver):
    def extract(self, body: str, cap: int | None = None) -> tuple[bool, str]:
        args = ["extract"] + ([str(cap)] if cap is not None else [])
        raw = self.run_driver(*args, data=body.encode()).decode()
        if raw.startswith("FAIL"):
            return False, ""
        self.assertTrue(raw.startswith("OK\n"))
        url, _ = raw[3:].split("\n===END===", 1)
        return True, url

    def test_the_documented_response(self) -> None:
        body = ('{"output":{"audio":{"data":"","expires_at":1763441296,'
                '"id":"audio-0123456789","url":"https://dashscope-result-bj.oss-cn-beijing.'
                'aliyuncs.com/prod/cosyvoice/demo.mp3?Expires=1763441296&Signature=abc%2Fdef"},'
                '"finish_reason":"stop"},"usage":{"characters":4},"request_id":"req-1"}')
        ok, url = self.extract(body)
        self.assertTrue(ok)
        self.assertEqual(url, "https://dashscope-result-bj.oss-cn-beijing.aliyuncs.com/prod/"
                              "cosyvoice/demo.mp3?Expires=1763441296&Signature=abc%2Fdef")

    def test_error_body_has_no_url(self) -> None:
        self.assertEqual(self.extract('{"code":"InvalidApiKey","message":"bad key",'
                                      '"request_id":"r"}'), (False, ""))

    def test_no_url_key(self) -> None:
        self.assertEqual(self.extract('{"output":{"audio":{"data":""}},"usage":{}}'), (False, ""))

    def test_url_inside_a_string_is_not_a_key(self) -> None:
        body = r'{"output":{"note":"see \"url\": \"http://fake.example/x.mp3\""}}'
        self.assertEqual(self.extract(body), (False, ""))

    def test_a_value_named_url_is_not_a_key(self) -> None:
        body = '{"output":{"kind":"url","audio":{"url":"https://real.example/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://real.example/a.mp3"))

    def test_non_http_value_is_skipped_for_a_later_one(self) -> None:
        body = '{"a":{"url":""},"b":{"url":"https://real.example/a.mp3"}}'
        self.assertEqual(self.extract(body), (True, "https://real.example/a.mp3"))

    def test_malformed_value_is_skipped_for_a_later_one(self) -> None:
        body = r'{"a":{"url":"bad\qescape"},"b":{"url":"https://real.example/a.mp3"}}'
        self.assertEqual(self.extract(body), (True, "https://real.example/a.mp3"))

    def test_almost_http_scheme_is_skipped_for_a_later_one(self) -> None:
        body = r'{"meta":{"url":"httpx://example.com/a"},"output":{"audio":{"url":"https://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))
        body = r'{"output":{"audio":{"url":"http://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "http://example.com/a.mp3"))

    def test_hostless_value_is_skipped_for_a_later_one(self) -> None:
        body = r'{"meta":{"url":"https://"},"output":{"audio":{"url":"https://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))
        body = r'{"meta":{"url":"http:///a.mp3"},"output":{"audio":{"url":"https://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))
        body = r'{"meta":{"url":"https://?x=1"},"output":{"audio":{"url":"https://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))
        body = r'{"meta":{"url":"https://["},"output":{"audio":{"url":"https://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))
        body = r'{"output":{"audio":{"url":"https://[::1]/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://[::1]/a.mp3"))

    def test_escapes_decode(self) -> None:
        body = r'{"output":{"audio":{"url":"https:\/\/example.com\/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))
        body = r'{"output":{"audio":{"url":"https://example.com/a.mp3"}}}'
        self.assertEqual(self.extract(body), (True, "https://example.com/a.mp3"))

    def test_truncated_url_is_no_url(self) -> None:
        body = '{"output":{"audio":{"url":"https://example.com/a-rather-long-name.mp3"}}}'
        ok, _ = self.extract(body, cap=16)
        self.assertFalse(ok)

    def test_not_an_object(self) -> None:
        self.assertEqual(self.extract('[1,2]'), (False, ""))
        self.assertEqual(self.extract('hello'), (False, ""))
        self.assertEqual(self.extract(''), (False, ""))


class PlausibleTest(TtsDriver):
    def plausible(self, data: bytes) -> int:
        return int(self.run_driver("plausible", data=data).decode().strip())

    def test_table(self) -> None:
        self.assertEqual(self.plausible(b"ID3\x04\x00\x00\x00\x00\x00\x00"), 1)
        self.assertEqual(self.plausible(b"\xff\xfb\x90\x00" + b"\x00" * 32), 1)
        self.assertEqual(self.plausible(b"\x00\x00\xff\xf3\x00\x00"), 1)
        self.assertEqual(self.plausible(b"\xff\xd8\xff\xe0\x00\x10JFIF\x00"), 0)
        self.assertEqual(self.plausible(b"<!DOCTYPE html><html></html>"), 0)
        self.assertEqual(self.plausible(b""), 0)
        self.assertEqual(self.plausible(b"\xff"), 0)
        self.assertEqual(self.plausible(b"\xff\x1f\x00\x00"), 0)


class DecideTest(TtsDriver):
    OK, TIMEOUT, NET, HTTP, BADRESP = 0, 1, 2, 3, 4

    def decide(self, timed_out: int, transport_ok: int, status: int, extracted: int) -> int:
        return int(self.run_driver("decide", str(timed_out), str(transport_ok),
                                   str(status), str(extracted)).decode().strip())

    def test_table(self) -> None:
        self.assertEqual(self.decide(1, 0, 0, 0), self.TIMEOUT)    # timeout outranks all
        self.assertEqual(self.decide(1, 1, 200, 1), self.TIMEOUT)
        self.assertEqual(self.decide(0, 0, 200, 1), self.NET)      # no complete exchange
        self.assertEqual(self.decide(0, 0, 0, 0), self.NET)
        self.assertEqual(self.decide(0, 1, 404, 0), self.HTTP)     # non-200
        self.assertEqual(self.decide(0, 1, 500, 1), self.HTTP)
        self.assertEqual(self.decide(0, 1, 200, 0), self.BADRESP)  # 200 but no usable URL
        self.assertEqual(self.decide(0, 1, 200, 1), self.OK)       # the one good end


class ActionTest(TtsDriver):
    PLAY, PLATFORM = 0, 1

    def action(self, fed: int) -> int:
        return int(self.run_driver("action", str(fed)).decode().strip())

    def test_table(self) -> None:
        self.assertEqual(self.action(0), self.PLATFORM)  # nothing arrived: the VM speaks
        self.assertEqual(self.action(1), self.PLAY)      # anything arrived: it plays
        self.assertEqual(self.action(123456), self.PLAY)


class ModeSelectTest(TtsDriver):
    AUTO, PLATFORM, API = -1, 0, 1

    def mode(self, cfg: int, runtime: int) -> int:
        return int(self.run_driver("mode", str(cfg), str(runtime)).decode().strip())

    def test_mode_table(self) -> None:
        self.assertEqual(self.mode(1, self.AUTO), 1)      # configured on
        self.assertEqual(self.mode(0, self.AUTO), 0)      # configured off
        self.assertEqual(self.mode(1, self.PLATFORM), 0)  # forced off
        self.assertEqual(self.mode(0, self.API), 1)       # forced on (core contract)
        self.assertEqual(self.mode(1, self.API), 1)
        self.assertEqual(self.mode(0, self.PLATFORM), 0)


class SourceInvariantTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tts = TTS.read_text()
        cls.tts_h = TTS_H.read_text()
        cls.session = SESSION.read_text()
        cls.input = INPUT.read_text()
        cls.kconfig = KCONFIG.read_text()
        cls.cmake = CMAKE.read_text()

    def test_outcome_names_used_are_defined(self) -> None:
        # Every outcome constant the glue names must exist in the
        # header's enum: the host core build cannot see a typo'd or
        # imagined enumerator in the IDF-only half of the file, and
        # the firmware build is the wrong place to learn about one.
        import re

        enum_body = re.search(
            r"typedef enum \{(.*?)\} muse_tts_outcome_t;", self.tts_h, re.S
        ).group(1)
        defined = set(re.findall(r"MUSE_TTS_[A-Z_]+", enum_body))
        used = set(re.findall(r"MUSE_TTS_(?:OK|FAIL_[A-Z_]+)", self.tts))
        self.assertLessEqual(used, defined)

    def test_kconfig_structure_balanced(self) -> None:
        # Every if/menu in the file is closed exactly once, in order:
        # an insertion that breaks the pairing fails here even though
        # the default-value greps above would still pass.
        depth = 0
        for line in self.kconfig.splitlines():
            s = line.strip()
            if s.startswith("if ") or s.startswith("menu"):
                depth += 1
            elif s in ("endif", "endmenu"):
                depth -= 1
                self.assertGreaterEqual(depth, 0)
        self.assertEqual(depth, 0)
        # The TTS block is a sibling after the STT block, not nested
        # inside it, and closes before the realtime block opens.
        stt_if = self.kconfig.index("if MUSE_STT_API")
        stt_end = self.kconfig.index("\nendif", stt_if)
        tts_if = self.kconfig.index("if MUSE_TTS_API")
        tts_end = self.kconfig.index("\nendif", tts_if)
        rt_if = self.kconfig.index("if MUSE_REALTIME_VOICE")
        self.assertLess(stt_end, tts_if)
        self.assertLess(tts_end, rt_if)

    def test_kconfig_defaults(self) -> None:
        at = self.kconfig.index("config MUSE_TTS_API\n")
        block = self.kconfig[at:at + 400]
        self.assertIn('bool "Speak replies with an external TTS API"', block)
        self.assertIn("depends on MUSE_HATCH", block)
        self.assertIn("default n", block)
        for name, default in [("MUSE_TTS_API_URL", '""'), ("MUSE_TTS_API_KEY", '""'),
                              ("MUSE_TTS_API_MODEL", '"cosyvoice-v3-flash"'),
                              ("MUSE_TTS_API_VOICE", '"longanyang"'),
                              ("MUSE_TTS_API_RATE", "120")]:
            at = self.kconfig.index(f"config {name}")
            self.assertIn(f"default {default}", self.kconfig[at:at + 200], name)

    def test_session_wiring(self) -> None:
        self.assertIn("static bool tts_fetch(int i)", self.session)
        self.assertIn("if (!tts_fetch(i))", self.session)
        self.assertIn('tts_fallback("the fetch stream would not open")', self.session)
        self.assertIn("muse_tts_synthesize(text, tlen, tts_api_sink, &ctx, &stats,\n"
                      "                                                             muse_tts_abort_epoch(),\n"
                      "                                                             tts_abort_check, &ctx)",
                      self.session)
        # The attempt polls the caller's own generation test at
        # its phase boundaries, beside the sequence.
        self.assertIn("s_abort_check && s_abort_check(s_abort_check_ctx)", self.tts)
        check = self.session[self.session.index("static bool tts_abort_check(void *vctx)"):]
        check = check[:check.index("\n}\n")]
        self.assertIn("return s_gen.load() != ctx->sgen;", check)
        # A cancel that completes before the snapshot is caught
        # at the fetch's door, anchored to the turn itself: a
        # begin is only accepted while s_gen equals the
        # generation it carries, so the ctx snapshot is compared
        # against the turn's own generation — checking the
        # snapshot itself leaves no seam for a cancel to slip
        # between a check and the value it checked.
        fetch = self.session[self.session.index("static bool tts_fetch(int i)"):]
        fetch = fetch[:fetch.index("ESP_LOGI(TAG, \"tts api: not fetching")]
        self.assertIn("tts_api_ctx_t ctx = { i, s_turn.gen, s_gen.load() };", fetch)
        self.assertIn("if (ctx.sgen != s_turn.gen)", fetch)
        # And a cancelled turn's silent pacing stops within a
        # chunk: the generation anchor is part of pace_silently's
        # write-loop condition itself, the same per-chunk
        # discipline decode() applies to decoded samples.
        pace = self.session[self.session.index("static void pace_silently(void)"):]
        pace = pace[:pace.index("xStreamBufferSend(s_out, zeros")]
        self.assertIn("s_gen.load() == s_turn.gen", pace)
        # Nor may the message be marked finished on stale pacing
        # state: the completion marking re-checks the anchor, so
        # a turn cancelled during its last chunk retires
        # unfinished via the queued CMD_CANCEL, not turn_done.
        self.assertIn("if (s_turn.pcm_out >= end && s_gen.load() == s_turn.gen)",
                      self.session)
        self.assertIn("muse_tts_action(stats.bytes_fed) == MUSE_TTS_PLAY", self.session)
        self.assertIn("s_turn.mp3_ended = true", self.session)
        self.assertIn("using the VM's speech", self.session)
        # The sink guards on the turn's generation, so a torn-down
        # turn stops the feed instead of leaking into the next one.
        self.assertIn("s_turn.gen != ctx->gen", self.session)
        # The platform path itself is untouched underneath.
        self.assertIn("static bool tts_open(int i)", self.session)

    def test_caption_pacing_untouched(self) -> None:
        # Captions follow the playback cursor whatever the voice's
        # source; the silent pacing constants stay as they were.
        self.assertIn("muse_hatch_turn_caption", self.session)
        self.assertIn("SPEECH_CHARS_PER_S", self.session)
        self.assertIn("TEXT_CHARS_PER_S", self.session)

    def test_console_commands(self) -> None:
        for cmd in ('"tts=api"', '"tts=platform"', '"tts=auto"', '"tts.show"'):
            self.assertIn(cmd, self.input)

    def test_empty_url_means_unconfigured(self) -> None:
        body = self.tts[self.tts.index("bool muse_tts_api_selected"):]
        body = body[:body.index("\n}\n")]
        self.assertIn("TTS_CFG_URL[0]", body)

    def test_cmake_and_glue(self) -> None:
        self.assertIn('"muse_tts.c"', self.cmake)
        self.assertIn("esp_http_client_open", self.tts)
        self.assertIn("esp_crt_bundle_attach", self.tts)
        self.assertIn("#define TTS_TIMEOUT_MS 15000", self.tts)
        # Both clients open with only the budget that is left, and
        # every write re-arms the same way: no blocking step ever
        # holds a fresh whole-attempt timeout.
        self.assertEqual(self.tts.count(".timeout_ms = budget_left(t0)"), 2)
        write_all = self.tts[self.tts.index("static bool write_all"):]
        write_all = write_all[:write_all.index("\n}\n")]
        self.assertIn("budget_left(t0)", write_all)
        self.assertIn("esp_http_client_set_timeout_ms(c, left)", write_all)
        # The download stops at the play buffer's size.
        self.assertIn("#define TTS_MAX_AUDIO (512 * 1024)", self.tts)
        # The key match forms no pointer past the buffer's end.
        self.assertIn("end - p >= 5", self.tts)
        self.assertNotIn("p + 5 <= end", self.tts)
        # The download re-checks the budget after the open (the
        # parenthesised re-assignment exists only there; the plain
        # substring would also match the pre-open declaration), a
        # failed open is classified by the same clock, and no read
        # goes past the audio cap.
        get = self.tts[self.tts.index("static muse_tts_outcome_t tts_get"):]
        get = get[:get.index("\nmuse_tts_outcome_t muse_tts_synthesize")]
        self.assertIn("(rem = budget_left(t0)) <= 0", get)
        self.assertIn("esp_http_client_open(c, 0) != ESP_OK", get)
        self.assertIn("TTS_MAX_AUDIO - st->bytes_fed", get)
        # A failure that spent the whole budget on the way out is a
        # timeout whatever its last step saw (an abort is not), and
        # the download's HTTP status — not the POST's — is what the
        # caller reports. The POST re-arms right before connecting
        # and applies the same timeout-priority rule before deciding.
        self.assertIn("!aborted && outcome != MUSE_TTS_OK && budget_left(t0) <= 0", get)
        self.assertIn("int *get_status", get)
        self.assertIn("muse_tts_audio_plausible", get)
        self.assertIn("MUSE_TTS_FAIL_BADRESP", get)
        self.assertIn("audio_judged", get)
        self.assertIn("st->bytes_fed == (size_t)expected", get)
        self.assertEqual(get.count("esp_http_client_set_timeout_ms(c, rem)"), 2)
        self.assertIn("st.http_status = get_status", self.tts)
        self.assertIn("esp_http_client_set_timeout_ms(c, open_budget)", self.tts)
        self.assertIn("!(transport_ok && status == 200 && extracted)", self.tts)
        self.assertIn("if (expected > 0 && resp->len == (size_t)expected)", self.tts)
        # An enabled build with no endpoint reports the platform on
        # the status line too, like the selection itself.
        self.assertIn("no endpoint configured", self.tts)
        # The key rides the synthesis POST only: exactly one
        # Authorization header in the file, and the audio download
        # (tts_get) sets none — its URL is pre-signed.
        self.assertEqual(self.tts.count('esp_http_client_set_header(c, "Authorization"'), 1)
        get = self.tts[self.tts.index("static muse_tts_outcome_t tts_get"):]
        get = get[:get.index("\nmuse_tts_outcome_t muse_tts_synthesize")]
        self.assertNotIn("Authorization", get)
        self.assertNotIn("TTS_CFG_KEY", get)
        # The key is never printed: inside the status printer it may
        # only be probed for emptiness ([0]), which reports set/empty
        # and nothing of the value.
        body = self.tts[self.tts.index("void muse_tts_print_status"):]
        body = body[:body.index("\n}\n")]
        self.assertEqual(body.count("TTS_CFG_KEY"), 1)
        self.assertIn("TTS_CFG_KEY[0]", body)
        self.assertIn("snprintf(auth, sizeof(auth), \"Bearer %s\", TTS_CFG_KEY)", self.tts)

    def test_cancel_cuts_an_inflight_fetch(self) -> None:
        # 1123v (C1): a reply's fetch can block the session task
        # for seconds, and a cancel used to wait for all of it —
        # the queued CMD_CANCEL (and the next turn's CMD_BEGIN)
        # sat behind the download. Now the fetch carries a
        # snapshot of the atomic generation, the sink compares
        # the atomic (which the voice task's cancel bumps at
        # once, not when the session task gets round to it), and
        # the cancel cuts the registered client's socket.
        self.assertIn("uint32_t sgen;", self.session)
        self.assertIn("tts_api_ctx_t ctx = { i, s_turn.gen, s_gen.load() };", self.session)
        self.assertIn("s_gen.load() != ctx->sgen", self.session)
        self.assertIn("s_gen.load() == ctx->sgen", self.session)
        self.assertIn("s_gen.load() != ctx.sgen", self.session)
        cancel = self.session[self.session.index('extern "C" void muse_hatch_turn_cancel(void)'):]
        cancel = cancel[:cancel.index("\n}\n")]
        self.assertIn("muse_tts_abort_inflight();", cancel)
        # The registration pairs up: both attempts register after
        # init and clear before close, under the CAS handshake
        # that keeps a cancel from ever touching a freed client
        # (the owner waits out state 2 at teardown; the cancel
        # only proceeds on 1 -> 2). The cancel primitive exists
        # exactly once, in the glue that owns the clients, and
        # every abort bumps the sequence the phase checks read.
        self.assertEqual(self.tts.count("inflight_register(c);"), 2)
        # Two teardowns plus the two pre-open cuts: every path out
        # of a registered attempt clears the registration.
        self.assertEqual(self.tts.count("inflight_clear();"), 4)
        self.assertEqual(self.tts.count("atomic_compare_exchange_strong(&s_inflight_state"), 2)
        self.assertEqual(self.tts.count("esp_http_client_cancel_request"), 1)
        self.assertNotIn("esp_http_client_cancel_request", self.session)
        self.assertIn("atomic_fetch_add(&s_abort_seq, 1);", self.tts)
        self.assertIn("abort_seen()", self.tts)
        # Both attempts check the sequence right after registering,
        # before any blocking I/O, and the baseline is the caller's
        # snapshot — synthesize takes it as a parameter, it never
        # reads the live sequence as its own baseline.
        self.assertEqual(self.tts.count("cut before any blocking I/O"), 2)
        self.assertIn("s_attempt_seq = abort_epoch;", self.tts)
        self.assertNotIn("s_attempt_seq = atomic_load(&s_abort_seq);", self.tts)
        self.assertIn("void muse_tts_abort_inflight(void)", self.tts_h)


if __name__ == "__main__":
    unittest.main()
