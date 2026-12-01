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

"""Session application-stream watchdog (1123x).

Twice the gadget sat "connected" for tens of minutes with every daemon
request unanswered: the WebSocket and tunnel keepalives only prove the
transport is open, and no layer gave the application streams a deadline.
The harness runs the pure verdicts from noise_control.h; the contract
tests pin the session loop's wiring, which the harness cannot reach.

The contract tests read the source as the compiler's early phases
leave it: line splices resolved (including a backslash followed by
trailing blanks, which GCC accepts), comments stripped. Two views of
that logical text are used: the skeleton (string and char literal
contents also blanked — only real code remains) and the literal view
(literals intact). Statements are matched on the skeleton, so text
inside a comment or a literal counts for nothing; the literal view
is used only to verify a string's exact text at a coordinate the
skeleton located. Digit separators and raw strings are not used in
the target file and are not modelled.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
NOISE_C = ROOT / "main" / "noise_control.cpp"
DAEMON_MACRO = "CONFIG_HOMEHUB_DAEMON_REQUESTS"


def _splice(text: str) -> str:
    """Resolve line splices (C++ translation phase 2).

    A backslash immediately before a newline joins the two lines; GCC
    also accepts whitespace (space, tab, vertical tab, form feed,
    carriage return) between the backslash and the newline, so those
    are spliced too. Everything else passes through unchanged.
    """
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        if text[i] == "\\":
            j = i + 1
            while j < n and text[j] in " \t\v\f\r":
                j += 1
            if j < n and text[j] == "\n":
                i = j + 1
                continue
        out.append(text[i])
        i += 1
    return "".join(out)


def _strip_spliced(spliced: str, blank_literals: bool) -> str:
    """Blank // and /* */ comments in spliced text; maybe blank literals."""
    out: list[str] = []
    i, n = 0, len(spliced)
    state = "code"  # code | line | block | string | char
    while i < n:
        c = spliced[i]
        nxt = spliced[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line"
                out.append("  ")
                i += 2
            elif c == "/" and nxt == "*":
                state = "block"
                out.append("  ")
                i += 2
            elif c == '"':
                state = "string"
                out.append(" " if blank_literals else c)
                i += 1
            elif c == "'":
                state = "char"
                out.append(" " if blank_literals else c)
                i += 1
            else:
                out.append(c)
                i += 1
        elif state == "line":
            if c == "\n":
                state = "code"
                out.append(c)
            else:
                out.append(" ")
            i += 1
        elif state == "block":
            if c == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
        else:  # string or char literal: honour escapes, maybe blank
            if c == "\\" and nxt:
                out.append("  " if blank_literals else c + nxt)
                i += 2
            elif (state == "string" and c == '"') or (state == "char" and c == "'"):
                state = "code"
                out.append(" " if blank_literals else c)
                i += 1
            else:
                out.append(" " if blank_literals else c)
                i += 1
    return "".join(out)


def _view(blank_literals: bool) -> str:
    """The file as logical text: splices resolved, comments stripped.

    Indices are logical (post-splice) coordinates; both views are built
    from the same spliced text, so an index means the same place in
    either view.
    """
    return _strip_spliced(_splice(NOISE_C.read_text()), blank_literals)


def _source() -> str:
    """Skeleton view: only real code.

    Contract: comments are stripped and literal contents are blanked,
    so searches over this view can only ever match code. Candidate
    enumeration in the tests relies on comments being absent here —
    do not change this view's construction without revisiting them.
    """
    return _view(blank_literals=True)


# Identifier-continue characters of the target compiler (GCC 14.2,
# -std=c++17), measured exhaustively rather than derived from
# Unicode categories: every codepoint was probed in identifier
# position in bulk (two chunk sizes, identical results), then every
# bulk-rejected codepoint outside the private-use planes was
# re-probed individually, as was every category-surprising verdict
# in the BMP (two passes, 562 corrections each — diagnostic cascades
# in bulk files only ever caused false rejections). GCC's acceptance
# matches neither strict XID_Continue nor category classes: it
# admits most unassigned codepoints, symbols such as U+2118, the
# bidi controls U+202A/U+2066 (with warnings), even U+1F600, and
# rejects a few letters such as U+2E2F, private-use characters and
# noncharacters. The line terminators U+0085, U+2028 and U+2029 were
# excluded from probing and are treated as non-identifier, as are
# the surrogates. Ranges are (first, last) inclusive, sorted.
_GCC_IDENT_CONTINUE = (
    (0x00A8, 0x00A8), (0x00AA, 0x00AA), (0x00AD, 0x00AD), (0x00AF, 0x00AF),
    (0x00B2, 0x00B5), (0x00B7, 0x00BA), (0x00BC, 0x00BE), (0x00C0, 0x00D6),
    (0x00D8, 0x00F6), (0x00F8, 0x167F), (0x1681, 0x180D), (0x180F, 0x1FFF),
    (0x200B, 0x200D), (0x202A, 0x202E), (0x203F, 0x2040), (0x2054, 0x2054),
    (0x2060, 0x218F), (0x2460, 0x24FF), (0x2776, 0x2793), (0x2C00, 0x2DFF),
    (0x2E80, 0x2FFF), (0x3004, 0x3007), (0x3021, 0x302F), (0x3031, 0xD7FF),
    (0xF900, 0xFDCF), (0xFDF0, 0xFE44), (0xFE47, 0xFFFD), (0x10000, 0x1FFFD),
    (0x20000, 0x2FFFD), (0x30000, 0x3FFFD), (0x40000, 0x4FFFD), (0x50000, 0x5FFFD),
    (0x60000, 0x6FFFD), (0x70000, 0x7FFFD), (0x80000, 0x8FFFD), (0x90000, 0x9FFFD),
    (0xA0000, 0xAFFFD), (0xB0000, 0xBFFFD), (0xC0000, 0xCFFFD), (0xD0000, 0xDFFFD),
    (0xE0000, 0xEFFFD),
)


def _is_ident_char(ch: str) -> bool:
    """True if the target compiler reads ch as continuing an
    identifier: ASCII letters, digits and underscore, GCC's $
    extension, or membership in the measured table above."""
    if (
        ch == "$"
        or ch == "_"
        or "A" <= ch <= "Z"
        or "a" <= ch <= "z"
        or "0" <= ch <= "9"
    ):
        return True
    cp = ord(ch)
    if cp < 0x80:
        return False
    lo, hi = 0, len(_GCC_IDENT_CONTINUE) - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        first, last = _GCC_IDENT_CONTINUE[mid]
        if cp < first:
            hi = mid - 1
        elif cp > last:
            lo = mid + 1
        else:
            return True
    return False


def _code_index(source: str, text: str, start: int = 0) -> int:
    """Index of a statement in a view, or -1.

    A match embedded in a longer identifier does not count: if the
    text starts (or ends) with an identifier character and the
    neighbouring character in the source is one too, the two are a
    single token to the compiler, whatever script they are written in.
    """
    index = source.find(text, start)
    while index >= 0:
        left_ok = not (
            _is_ident_char(text[0])
            and index > 0
            and _is_ident_char(source[index - 1])
        )
        end = index + len(text)
        right_ok = not (
            _is_ident_char(text[-1])
            and end < len(source)
            and _is_ident_char(source[end])
        )
        if left_ok and right_ok:
            return index
        index = source.find(text, index + 1)
    return -1


def _literal_source() -> str:
    """Literal view: comments stripped, string contents intact."""
    return _view(blank_literals=False)


def _enclosing_brace_span(text: str, pos: int) -> tuple[int, int]:
    """(open, close) indices of the innermost { } pair enclosing pos."""
    depth = 0
    start = -1
    for j in range(pos - 1, -1, -1):
        if text[j] == "}":
            depth += 1
        elif text[j] == "{":
            if depth == 0:
                start = j
                break
            depth -= 1
    if start < 0:
        raise AssertionError("no enclosing brace")
    depth = 0
    for j in range(start, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return start, j
    raise AssertionError("unbalanced braces")


def _is_daemon_guard(directive: str) -> bool:
    """True only for a positive-polarity daemon-requests conditional."""
    if directive.startswith("#ifdef"):
        return directive[len("#ifdef"):].strip() == DAEMON_MACRO
    if directive.startswith("#ifndef"):
        return False
    if directive.startswith("#if"):
        condition = directive[len("#if"):].strip()
        return condition in (DAEMON_MACRO, f"defined({DAEMON_MACRO})")
    return False


class LinkNoiseWatchdogTest(unittest.TestCase):
    def test_ident_table_keeps_its_measured_edges(self) -> None:
        # The measured table's load-bearing edges, pinned so a future
        # hand edit cannot silently reopen a settled dispute: line
        # terminators, surrogates and noncharacters are not identifier
        # characters; every codepoint a reviewer once disputed is in.
        for cp in (
            0x85, 0x2028, 0x2029, 0xD800, 0xDFFF, 0xFDD0, 0xFFFE, 0xFFFF,
            0x1FFFE, 0x2E2F, 0xF0000,
        ):
            self.assertFalse(_is_ident_char(chr(cp)), f"U+{cp:04X}")
        for cp in (
            0xB7, 0x387, 0x5F3, 0x301, 0x1372, 0x19DA, 0x200C, 0x202A,
            0x2054, 0x2066, 0x2118, 0x212E, 0x30FB, 0xFF65, 0x1D15E,
            0x1D1BB, 0x1F600, 0x2F800,
        ):
            self.assertTrue(_is_ident_char(chr(cp)), f"U+{cp:04X}")
        # Every range well-formed, the sequence sorted and
        # non-overlapping (the binary search needs both).
        for lo, hi in _GCC_IDENT_CONTINUE:
            self.assertLessEqual(lo, hi)
        pairs = zip(_GCC_IDENT_CONTINUE, _GCC_IDENT_CONTINUE[1:])
        for (_a_lo, a_hi), (b_lo, _b_hi) in pairs:
            self.assertLess(a_hi, b_lo)

    def assertCodeIn(self, text: str, source: str) -> None:
        self.assertGreaterEqual(
            _code_index(source, text), 0, f"{text!r} not found as code"
        )

    def codeIndex(self, source: str, text: str, start: int = 0) -> int:
        index = _code_index(source, text, start)
        self.assertGreaterEqual(index, 0, f"{text!r} not found as code")
        return index

    def compile_and_run_harness(
        self, compiler_env: str, default_compiler: str, standard: str, source: Path
    ) -> None:
        compiler = shlex.split(os.environ.get(compiler_env, default_compiler))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest(f"{default_compiler} compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / source.stem
            compiled = subprocess.run(
                [
                    *compiler,
                    f"-std={standard}",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    str(ROOT / "main"),
                    str(source),
                    "-o",
                    str(binary),
                ],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compiled.returncode, 0, msg=compiled.stdout + compiled.stderr
            )
            ran = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(ran.returncode, 0, msg=ran.stdout + ran.stderr)

    def test_watchdog_verdicts(self) -> None:
        """Runs tests/link_noise_watchdog_harness.c.

        Covers the request-stream deadline (silence dies at 90 s, any reply
        disarms it), the two register deadlines (30 s to send the frame,
        then 30 s from the send for its ack), and the strike tally: one
        strike never rebuilds, a success clears the strike count so only
        consecutive unanswered deaths count, and two in a row rebuild —
        but not in a session too young to judge.
        """
        self.compile_and_run_harness(
            "CC",
            "cc",
            "c11",
            ROOT / "tests" / "link_noise_watchdog_harness.c",
        )

    def test_streams_track_open_time_and_replies(self) -> None:
        source = _source()
        self.assertCodeIn("uint64_t opened_us;", source)
        self.assertCodeIn("bool any_reply;", source)
        self.assertCodeIn("s->any_reply = true;", source)
        self.assertCodeIn("noise_ctrl_req_watch_stream_succeeded(&s_req_watch)", source)
        # req_open stamps the open time as the stream takes its slot: the
        # deadline is meaningless if the stamp is missing or stale.
        self.assertCodeIn(
            "static_cast<uint64_t>(esp_timer_get_time()), false};", source
        )

    def test_watch_resets_as_each_session_is_set_up(self) -> None:
        # Bounded to the setup segment: after the previous session's
        # streams are ended, before link.register is built and queued —
        # moving the reset past the event loop fails this test.
        source = _source()
        setup = self.codeIndex(source, "req_end_all();", source.index("run_session"))
        landmark = self.codeIndex(source, "build_register_json()", setup)
        reset = self.codeIndex(source, "s_req_watch = {};", setup)
        self.assertLess(reset, landmark)

    def test_register_acked_resets_as_each_session_is_set_up(self) -> None:
        source = _source()
        setup = self.codeIndex(source, "req_end_all();", source.index("run_session"))
        landmark = self.codeIndex(source, "build_register_json()", setup)
        reset = self.codeIndex(source, "s_register_acked = false;", setup)
        self.assertLess(reset, landmark)

    def test_req_fail_clears_slot_before_running_callback(self) -> None:
        # The watchdog fails streams through req_fail and counts one strike
        # per stream; that only holds if req_fail frees the slot before the
        # callback runs, so the stream can never be failed (or counted)
        # twice.
        source = _source()
        body = self.codeIndex(source, "static void req_fail(req_stream *s")
        clear = self.codeIndex(source, "*s = {};", body)
        callback = self.codeIndex(source, "gone.cb(", body)
        self.assertLess(clear, callback)

    def test_watch_tally_lives_inside_daemon_requests_ifdef(self) -> None:
        # Declaration and every use of the tally sit in the guarded (not
        # #else, not negated) branch of a CONFIG_HOMEHUB_DAEMON_REQUESTS
        # conditional, so a build without daemon requests sees neither an
        # unused variable nor a stray reference. Walk the preprocessor
        # structure rather than matching one pair of markers; comments are
        # already stripped, so a commented mention counts for nothing.
        stack: list[list[bool]] = []  # per open conditional: [is_guard, in_else]
        mentions = 0
        for lineno, line in enumerate(_source().splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("#if"):
                stack.append([_is_daemon_guard(stripped), False])
            elif stripped.startswith("#else") or stripped.startswith("#elif"):
                if stack:
                    stack[-1][1] = True
            elif stripped.startswith("#endif"):
                if stack:
                    stack.pop()
            found = 0
            pos = _code_index(line, "s_req_watch")
            while pos >= 0:
                found += 1
                pos = _code_index(line, "s_req_watch", pos + 1)
            mentions += found
            if found:
                guarded = any(is_guard and not in_else for is_guard, in_else in stack)
                self.assertTrue(
                    guarded, f"line {lineno}: s_req_watch outside the guarded branch"
                )
        # Declaration, two success tallies in req_on_frame, the per-session
        # reset, the strike and the session verdict. Pinned exactly: a new
        # mention is a deliberate act that must extend this test.
        self.assertEqual(mentions, 6)

    def test_session_loop_tears_down_on_register_timeout(self) -> None:
        source = _source()
        self.assertCodeIn(
            "noise_ctrl_register_ack_timed_out(s_register_acked", source
        )
        # The two-leg verdict is meaningless without the send stamp, so
        # pin the whole chain: the verdict call receives the stamp, and
        # the stamp is taken inside send_json_body_chunk at the two
        # points where a body has been fully handed to the transport
        # (the already-sent early return and the final chunk), each
        # gated on the body being the registration. It cannot live in
        # the session loop's TX block: the tunnel tests compile that
        # segment standalone, without the session's locals in scope.
        call = self.codeIndex(
            source, "noise_ctrl_register_ack_timed_out(s_register_acked"
        )
        self.assertCodeIn("s_register_sent_us)", source[call:call + 200])
        fn = self.codeIndex(
            source, "static json_send_status send_json_body_chunk("
        )
        fn_end = source.index("struct tunnel_emit_ctx {", fn)
        fn_body = source[fn:fn_end]
        # The stamp's declaration sits between flush_outbound and the
        # sender, inside the span the tunnel tests extract, so their
        # standalone TU sees it too.
        decl = self.codeIndex(source, "static uint64_t s_register_sent_us = 0;")
        sender_span = self.codeIndex(source, "static bool flush_outbound(")
        self.assertLess(sender_span, decl)
        self.assertLess(decl, fn)
        self.assertCodeIn("if (body.is_registration) {", fn_body)
        self.assertCodeIn("if (last && body.is_registration) {", fn_body)
        self.assertEqual(
            fn_body.count("s_register_sent_us = esp_timer_get_time();"), 2
        )
        self.assertIn(
            'end_reason = "register ack timeout";', _literal_source()
        )

    def test_session_loop_fails_unanswered_streams_and_rebuilds(self) -> None:
        skel = _source()
        lit = _literal_source()
        # The watchdog block in the session loop, cut from its first call
        # to the TX section that follows it. Both views share indices.
        block_start = self.codeIndex(
            skel, "noise_ctrl_register_ack_timed_out(s_register_acked"
        )
        block_end = skel.index("if (control_tx.json", block_start)
        block = skel[block_start:block_end]
        lit_block = lit[block_start:block_end]
        # Dead streams are collected by id (in the streams' own int64_t),
        # failed, and counted — inside this block, not merely somewhere in
        # the file (req_fail has other call sites). All matched on the
        # skeleton at identifier boundaries, so the same text inside a
        # string, or as the suffix of a longer name, counts for nothing.
        self.assertCodeIn("int64_t dead_ids[", block)
        self.assertCodeIn("dead_ids[dead_count++] = s.id;", block)
        self.assertCodeIn("req_fail(s);", block)
        self.assertCodeIn("noise_ctrl_req_watch_stream_failed(&s_req_watch)", block)
        self.assertCodeIn("noise_ctrl_req_stream_verdict(", block)
        self.assertCodeIn("noise_ctrl_session_watchdog_verdict(&s_req_watch", block)
        # Each teardown branch sets its reason, marks the silence and
        # leaves the loop through the error path, in that order, inside
        # the branch's own braces — moving a statement out of the branch
        # (or deleting it, or moving the reason after the break) fails
        # this test. The reason assignment is located on the skeleton
        # with identifier boundaries (so a longer name ending in
        # end_reason does not count, and text inside a comment or a
        # literal is never a candidate), the literal view must show the
        # expected reason string at that same coordinate, and that
        # coordinate is what gets ordered — neither a decoy assignment
        # with a different string nor an identical string sitting in a
        # literal can stand in for it or hijack the lookup.
        for reason in (
            'end_reason = "register ack timeout";',
            'end_reason = "daemon requests unanswered";',
        ):
            quoted = reason[reason.index('"'):reason.rindex('"') + 1]
            literal_at = re.compile(r"end_reason\s*=\s*" + re.escape(quoted) + r";")
            at = None
            candidate = _code_index(block, "end_reason")
            while candidate >= 0:
                if re.compile(r"\s*=").match(
                    block, candidate + len("end_reason")
                ) and literal_at.match(lit_block, candidate):
                    at = candidate
                    break
                candidate = _code_index(block, "end_reason", candidate + 1)
            self.assertIsNotNone(at, f"no code assignment of {reason} in the block")
            lo, hi = _enclosing_brace_span(block, at)
            segment = block[lo:hi]
            positions = [at - lo] + [
                self.codeIndex(segment, statement)
                for statement in (
                    "went_silent = true;",
                    "error = true;",
                    "break;",
                )
            ]
            self.assertEqual(positions, sorted(positions))


if __name__ == "__main__":
    unittest.main()
