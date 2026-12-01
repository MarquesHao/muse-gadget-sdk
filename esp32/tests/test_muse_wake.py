# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0

"""Seamless wake, the shipped feature (1123o, Hugh, 2026-11-25).

The detector from the bench spike (test_muse_wakespike.py) on the
live microphone, behind Hugh's gate, with two ways to wake:

* muse_wake_core.c holds the pure decisions — exercised for real
  by the compiled harness: the listening gate's truth table, the
  judge sentinel's exact match (a reply that merely contains it,
  or explains itself, is conversation and is spoken: the failure
  this feature must never have is reading a judgement aloud), and
  the wake-turn VAD's three endings;
* muse_wake.cpp is the spike's pipeline at production sizes
  (40 KB arena, 8 KB detector stack, both in PSRAM), fed by the
  voice task's idle capture and gated per muse_wake_core; the
  pipeline exists only while the owner's switch is on — built
  lazily, released whole when the switch goes off (the fix
  round: the first formal build held it from boot and starved
  the frame library), its interpreter and resolver are PSRAM
  heap objects rather than internal-RAM statics, and its
  trigger edges come from the core's session state machine,
  which a stream-start artifact cannot fire;
* the voice task consumes a detection as a turn of its own
  (wake_turn): direct mode sends the next sentence as a note;
  judge mode arms the session's one-shot probe, whose reply is
  discarded by the session itself when it is exactly the
  sentinel — before any speech is queued — and the reply path
  stays dark and silent until the verdict;
* the build wires it only into the gadget-v1 profile, through
  the same rule-gated TFLite dependency the spike used.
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
CORE_C = (MUSE / "muse_wake_core.c").read_text()
WAKE_CPP = (MUSE / "muse_wake.cpp").read_text()
WAKE_H = (MUSE / "muse_wake.h").read_text()
VOICE_C = (MUSE / "muse_voice.c").read_text()
SESSION_CPP = (MUSE / "muse_chat_session.cpp").read_text()
CHAT_H = (MUSE / "muse_chat.h").read_text()
INPUT_C = (MUSE / "muse_input.c").read_text()
CMAKE = (MUSE / "CMakeLists.txt").read_text()
KCONFIG = (MUSE / "Kconfig").read_text()
OVERLAY = (ROOT / "devices" / "sdkconfig.muse-gadget-v1").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class WakeCoreHarnessTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.binary = Path(cls.temp.name) / "muse_wake"
        cc = shlex.split(os.environ.get("CC", "cc"))
        compiled = subprocess.run(
            [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(MUSE),
             str(ROOT / "tests" / "muse_wake_harness.c"),
             str(MUSE / "muse_wake_core.c"),
             "-o", str(cls.binary)],
            capture_output=True, text=True,
        )
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def test_core_contract(self):
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=1"
        ran = subprocess.run([str(self.binary)], capture_output=True, text=True, env=env)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(ran.stdout.strip(), "PASS muse_wake", ran.stdout + ran.stderr)
        self.assertEqual(ran.stderr, "", ran.stderr)

    def test_core_is_compiled_into_the_firmware(self):
        # Both branches: the full UI (voice + session) and the
        # Voice PE (session only) judge replies by the sentinel.
        self.assertEqual(CMAKE.count('"muse_wake_core.c"'), 2)


class DetectorShapeTest(unittest.TestCase):
    def test_production_sizes(self):
        # The memory gate Hugh set: the spike's 256 KB arena and
        # its generous stack are cut to what the spike measured
        # (26,460 B used; ~2.9 KB stack peak). The first formal
        # build's 64 KB arena wasted 39 KB of it; 40 KB keeps a
        # 1.5x margin over the measured use.
        self.assertIn("kArenaSize = 40 * 1024", WAKE_CPP)
        self.assertIn("kStackBytes = 8192", WAKE_CPP)
        self.assertIn("kRingSamples = 4096", WAKE_CPP)

    def test_the_detector_lives_only_while_the_switch_is_on(self):
        # 1123o fix round: autostart used to init unconditionally
        # and the ~92 KB footprint sat in PSRAM from boot, switch
        # or no switch, squeezing out the frame library's caches.
        # Now the task builds the pipeline lazily and releases it
        # whole when the switch goes off.
        start = segment(WAKE_CPP, "void muse_wake_autostart(void)", "\n}\n")
        self.assertNotIn("do_init();", start)
        self.assertIn("ensure_task();", start)
        task = segment(WAKE_CPP, "void wake_task(void *arg)", "\n}\n")
        self.assertIn("if (!muse_settings_wake_on()) {", task)
        self.assertIn("do_deinit();", task)
        # A ring a timed-out deinit kept is reclaimed once its
        # writer drains, and the 30 s init backoff applies to
        # failures only — a first enable tries at once (Codex).
        self.assertIn("s_ring && !s_offering", task)
        self.assertIn("s_init_state != -1 ||", task)
        deinit = segment(WAKE_CPP, "void do_deinit(void)", "\n}\n")
        self.assertIn("FrontendFreeStateContents(s_frontend);", deinit)
        self.assertIn("heap_caps_free(s_arena);", deinit)
        self.assertIn("heap_caps_free(s_ring);", deinit)
        self.assertIn("s_init_state = 0;", deinit)

    def test_boot_reserve_builds_in_the_boot_window_only_when_on(self):
        # 1123o boot-reserve round: the fix round's lazy build had
        # nowhere to land at runtime — the static XIP copy leaves
        # the steady state ~25 KB of PSRAM in fragments under
        # 17 KB and the arena wants 40 KB whole. The build moves
        # to the boot window: its own entry point, guarded by the
        # switch (off at boot = nothing held, the fix round's
        # behaviour unchanged), called from muse_app_run after
        # the settings load and before the UI starts.
        reserve = segment(WAKE_CPP, "void muse_wake_boot_reserve(void)", "\n}\n")
        self.assertIn("if (!muse_settings_wake_on()) {", reserve)
        self.assertIn("if (do_init()) {", reserve)
        self.assertIn("s_boot_reserved = true;", reserve)
        app = (MUSE / "muse_app.c").read_text()
        self.assertIn("muse_wake_boot_reserve();", app)
        self.assertLess(app.index("muse_settings_init()"),
                        app.index("muse_wake_boot_reserve();"))
        self.assertLess(app.index("muse_wake_boot_reserve();"),
                        app.index("muse_ui_start()"))
        # The reserve runs before the task exists (autostart is
        # called from muse_input_start): do_init has exactly one
        # caller at a time, by construction (GLM, reserve round).
        self.assertLess(app.index("muse_wake_boot_reserve();"),
                        app.index("muse_input_start("))
        # Gate cycles never release the pipeline: the task's one
        # do_deinit call site is the switch-off branch — a gate
        # closing only resets the session inside the held arena.
        # Switching off DOES release, boot-held or not (the fix
        # round's zero-footprint promise); a mid-run re-enable is
        # the documented blocked case, not a silent exception.
        task = segment(WAKE_CPP, "void wake_task(void *arg)", "\n}\n")
        self.assertEqual(task.count("do_deinit();"), 1)
        # Releasing the pipeline forgets where it was built.
        deinit = segment(WAKE_CPP, "void do_deinit(void)", "\n}\n")
        self.assertIn("s_boot_reserved = false;", deinit)

    def test_reserve_state_and_stats_tell_the_truth(self):
        # A mid-run enable the fragmented steady state cannot fit
        # is a state (3), not a pretence: the gate stays shut and
        # Settings says a restart applies the switch. The stats
        # line carries the state, and its why is the gate's own
        # answer even when nothing was ever built — with the
        # switch off the gate itself says "off", where the line
        # used to print a dash the bench read as unexplained.
        state = segment(WAKE_CPP, "int reserve_state(void)", "\n}\n")
        self.assertIn("const int state = s_init_state;", state)
        self.assertIn("return reserved ? 1 : 2;", state)
        self.assertIn("if (state == -1) {", state)
        self.assertIn("return 3;", state)
        stats = segment(WAKE_CPP, "void do_stats(void)", "\n}\n")
        self.assertIn("bool open = gate_now(&why);", stats)
        self.assertIn("const int init_state = s_init_state;", stats)
        self.assertIn("resv=%d", stats)

    def test_the_interpreter_is_not_an_internal_static(self):
        # 1123o fix round: the interpreter's storage and the op
        # resolver were internal-RAM statics (~3 KB around the
        # clock); the bench's LVGL mask aborts traced to exactly
        # that class of room. Both are PSRAM heap objects now.
        self.assertIn("tflite::MicroMutableOpResolver<20> *s_resolver;", WAKE_CPP)
        self.assertIn("uint8_t *s_interp_storage;", WAKE_CPP)
        self.assertNotIn("s_interp_storage[sizeof(tflite::MicroInterpreter)]", WAKE_CPP)

    def test_triggers_come_from_the_core_state_machine(self):
        # 1123o fix round: the inline edge latch fired on the
        # stream-start artifact after every gate reopen — a
        # self-sustaining loop of silent 15 s recordings. The
        # decision (warm-up + must-see-below arming + refractory)
        # is muse_wake_core's now, harness-proven.
        invoke = segment(WAKE_CPP, "bool invoke_rows(uint16_t rows", "\n}\n")
        self.assertIn("muse_wake_det_observe(&s_det, prob, s_cutoff", invoke)
        reset = segment(WAKE_CPP, "bool session_reset(void)", "\n}\n")
        self.assertIn("muse_wake_det_reset(&s_det);", reset)
        self.assertNotIn("s_in_event", WAKE_CPP)

    def test_cutoff_default_and_bench_knob(self):
        # 1123q tuning round: the shipped default rose from 0.5
        # to 0.75 on the field round's offline sweep (weak false
        # blips peak at 0.60, true positives at 0.996+). The live
        # bench knob stays, so a real-device miss can be retuned
        # without a rebuild.
        self.assertIn("float s_cutoff = 0.75f;", WAKE_CPP)
        self.assertIn('!strncmp(line, "cutoff=", 7)', WAKE_CPP)

    def test_the_gate_is_the_core_truth(self):
        gate = segment(WAKE_CPP, "bool gate_now(const char **why)", "\n}\n")
        self.assertIn("muse_wake_gate_open(&in, why)", gate)
        self.assertIn("muse_settings_wake_on()", gate)
        self.assertIn("muse_state_on_battery()", gate)
        self.assertIn("muse_voice_in_call()", gate)

    def test_memprobe_recreates_the_note_ask(self):
        # The hard gate, on the console: can_record's 480 KB as one
        # PSRAM block, asked while the detector holds its own.
        probe = segment(WAKE_CPP, "void do_memprobe(void)", "\n}\n")
        self.assertIn("kNoteSamples * sizeof(int16_t)", probe)
        self.assertIn("MALLOC_CAP_SPIRAM", probe)
        self.assertIn("kNoteSamples = 16000 * 15", WAKE_CPP)

    def test_console_and_autostart_wiring(self):
        self.assertIn('#ifdef CONFIG_MUSE_WAKE\n'
                      '    if (!strncmp(line, "wake.", 5))', INPUT_C)
        self.assertIn("muse_wake_command(line + 5)", INPUT_C)
        self.assertIn('#ifdef CONFIG_MUSE_WAKE\n'
                      '    muse_wake_autostart();', INPUT_C)
        self.assertIn("void muse_wake_autostart(void);", WAKE_H)
        self.assertIn("bool muse_wake_take_trigger(void);", WAKE_H)

    def test_a_detection_cannot_fire_stale(self):
        # 1123o review (GLM + Codex): a raised trigger carried no
        # gate validity — close the gate or keep the voice task
        # busy for minutes and the old detection still fired a
        # wake turn. The gate shutting clears it, and taking it
        # expires it.
        task = segment(WAKE_CPP, "void wake_task(void *arg)", "\n}\n")
        self.assertIn("if (!gate) {", task)
        self.assertIn("s_trigger = false;", task)
        take = segment(WAKE_CPP, "bool muse_wake_take_trigger(void)", "\n}\n")
        self.assertIn("now_ms() - s_trigger_ms <= 3000", take)

    def test_deinit_waits_out_in_flight_offers(self):
        # 1123o fix review (GLM): the release used to sleep 30 ms
        # and hope an in-flight offer had finished — a delay is
        # not a synchronization primitive, and the ring could be
        # freed under the voice task's memcpy. The offer now
        # counts itself in under the same critical section that
        # clears accepting, and deinit waits the count out.
        offer = segment(WAKE_CPP, "void muse_wake_offer(const int16_t *pcm, size_t frames)", "\n}\n")
        self.assertIn("s_offering = s_offering + 1;", offer)
        self.assertIn("s_offering = s_offering - 1;", offer)
        self.assertIn("portENTER_CRITICAL(&s_offer_lock);", offer)
        deinit = segment(WAKE_CPP, "void do_deinit(void)", "\n}\n")
        self.assertIn("i < 500 && s_offering", deinit)
        self.assertNotIn("pdMS_TO_TICKS(30)", deinit)
        # And if a writer somehow outlasts the wait, the ring
        # is kept, not freed under its memcpy (GLM re-review).
        self.assertIn("deinit keeps the ring: an offer outlasted the wait", deinit)

    def test_the_ring_tail_is_the_consumers_alone(self):
        # 1123o review (GLM + Codex): the producer advancing the
        # tail on overrun raced the consumer's own advance. The
        # producer only counts and flags; the consumer resyncs
        # past everything pending when it sees the gap.
        offer = segment(WAKE_CPP, "void muse_wake_offer(const int16_t *pcm, size_t frames)", "\n}\n")
        self.assertNotIn("s_ring_tail +=", offer)
        consume = segment(WAKE_CPP, "bool consume_available(void)", "\n}\n")
        self.assertIn("s_ring_tail = s_ring_head;", consume)


class VoiceTurnTest(unittest.TestCase):
    def test_idle_capture_offers_only_settled_chunks(self):
        body = segment(VOICE_C, "static void idle_capture(void)", "\n}\n")
        # The settle gate returns first: the tail of the gadget's
        # own speech never reaches the detector.
        self.assertLess(body.index("s_settle--"), body.index("muse_wake_offer"))
        self.assertIn("muse_wake_offer(s_chunk, MUSE_AUDIO_CHUNK)", body)

    def test_a_press_wins_over_a_detection(self):
        loop = segment(VOICE_C, "idle_capture();", "muse_state_poke();")
        self.assertIn("xQueuePeek(s_queue, &ev, 0)", loop)
        self.assertIn("muse_wake_take_trigger()", loop)
        self.assertIn("pending_down = wake_turn();", loop)

    def test_wake_turn_judge_arms_before_recording(self):
        body = segment(VOICE_C, "static bool wake_turn(void)", "\n}\n")
        self.assertIn("muse_hatch_turn_arm_judge(MUSE_WAKE_JUDGE_MESSAGE)", body)
        self.assertLess(body.index("muse_hatch_turn_arm_judge"), body.index("record_wake(judge)"))
        # A probe that can't be judged cleanly degrades to direct,
        # and one that fails live is cancelled, never held.
        self.assertIn("judge degraded to direct", body)
        self.assertIn("muse_hatch_turn_cancel();", body)
        self.assertIn("silent_idle_back(was_standby);", body)

    def test_wake_recording_ends_on_the_vad(self):
        body = segment(VOICE_C, "static wake_rec_result_t record_wake(bool judge)", "\n}\n")
        self.assertIn("muse_wake_vad_feed(", body)
        self.assertIn("WAKE_REC_NOSPEECH", body)
        # A judge probe's transcript is not captioned while it
        # records: the words are not known to be the owner's yet.
        self.assertIn("if (!judge) {", body)

    def test_a_press_before_speech_cancels_with_a_hint(self):
        # Hugh 2026-11-26: the press-stop semantics stay (speech is
        # sent, silence is discarded), but a press that cancels a
        # wake recording before any speech must flash a hint so it
        # doesn't feel ignored — the discard itself stays silent.
        rec = segment(VOICE_C, "static wake_rec_result_t record_wake(bool judge)", "\n}\n")
        self.assertIn("result = WAKE_REC_CANCELLED;", rec)
        # The tail must return the cancel as itself, not rename it
        # NOSPEECH via the quiet-room fallthrough: pin the exact
        # early-return statement, not just the condition's presence
        # (Codex's catch on the first version of this test).
        self.assertIn("if (result == WAKE_REC_NOSPEECH || result == WAKE_REC_CANCELLED) {\n"
                      "        return result;", rec)
        turn = segment(VOICE_C, "static bool wake_turn(void)", "\n}\n")
        self.assertIn('muse_state_set_hint("CANCELLED")', turn)
        # The hint must sit inside the CANCELLED-only guard, so a
        # plain NOSPEECH ending (quiet room, nobody pressed) stays
        # fully silent: pin guard and hint in the same block.
        self.assertRegex(turn, r"if \(r == WAKE_REC_CANCELLED\) \{[^}]*"
                               r"muse_state_set_hint\(\"CANCELLED\"\)")
        self.assertIn("if (r == WAKE_REC_NOSPEECH || r == WAKE_REC_CANCELLED) {", turn)

    def test_judge_finish_never_chirps_and_never_holds(self):
        body = segment(VOICE_C, "static bool finish_note_judge(bool *silent)", "\n}\n")
        self.assertNotIn("chirp", body)
        self.assertNotIn("hold_rec", body)
        self.assertIn("drop_rec();", body)
        self.assertIn("hatch_reply_impl(&delivered, false, true, &discarded, NULL)", body)

    def test_the_reply_path_stays_dark_until_the_verdict(self):
        body = segment(VOICE_C, "static bool hatch_reply_impl(bool *delivered, bool incoming, "
                                 "bool judge, bool *discarded, bool *closed)", "\n}\n")
        self.assertIn("bool verdict_speak = !judge;", body)
        self.assertIn("case MUSE_HATCH_EV_DISCARDED:", body)
        # Speaker-off fallback: judge the reply by its text.
        self.assertIn("muse_wake_text_is_sentinel(page)", body)
        # First reply audio is the other verdict.
        self.assertIn("verdict_speak = true;", body)
        # And a failed probe leaves no trace on the face either.
        self.assertIn("A failed probe leaves no trace on the face", body)


class SessionJudgeTest(unittest.TestCase):
    def test_the_arm_is_one_shot_and_cleared_on_cancel(self):
        self.assertIn("void muse_hatch_turn_arm_judge(const char *note_message);", CHAT_H)
        self.assertIn("MUSE_HATCH_EV_DISCARDED", CHAT_H)
        body = segment(SESSION_CPP, "void muse_hatch_turn_cancel(void)", "\n}\n")
        self.assertIn("s_arm_judge.store(false)", body)

    def test_the_sentinel_is_judged_before_any_speech_is_queued(self):
        body = segment(SESSION_CPP, "static void release_held(void)", "\n}\n")
        # The verdict compares the last message's full stored text,
        # guarded against truncation (1123o review, Codex): a cut
        # copy could trim real content into a false sentinel.
        self.assertIn("(size_t)lm.len == strlen(full) && muse_wake_text_is_sentinel(full)", body)
        self.assertIn("emit(MUSE_HATCH_EV_DISCARDED, nullptr);", body)
        # A judge probe never releases unsettled at the hold cap:
        # the verdict must be made on the true last message.
        self.assertIn("!settled && (s_turn.judge ||", body)
        # The discard marks the held speech finished instead of
        # queueing any of it.
        self.assertIn("s_turn.msgs[i].tts = TTS_FINISHED;", body)

    def test_judge_message_rejects_a_bare_wake_word(self):
        # 1123q tuning round, field sample 116: the recording
        # held a clear wake word and nothing after it, and the
        # old probe text let it through — a wake word on its own
        # is not an instruction. The probe must say so, and must
        # still demand the sentinel alone (the exact-match
        # discard depends on the reply carrying nothing else;
        # the harness pins the sentinel's presence from C side).
        self.assertIn("只有唤醒词本身", CORE_C)
        self.assertIn("没有任何问题或要办的事", CORE_C)
        self.assertIn("只回复 <<NO_WAKE>> 这一个标记", CORE_C)
        # The bare-wake branch's own closing directive, not just
        # the general one above (1123q review, Codex: replacing
        # this sentence alone must turn the test red).
        self.assertIn("同样请只回复 <<NO_WAKE>>", CORE_C)

    def test_a_judge_turn_never_detaches_into_a_spoken_notice(self):
        body = segment(SESSION_CPP, "static void check_turn(void)", "\n}\n")
        self.assertIn("if (s_turn.judge) {", body)
        self.assertIn("turn_done(false);", body)
        # A late reply to a probe is never picked up either.
        self.assertIn("!s_turn.judge && (s_turn.detached || s_turn.agent_busy)", SESSION_CPP)


class BuildGateTest(unittest.TestCase):
    def test_kconfig_and_overlay(self):
        m = KCONFIG[KCONFIG.index("config MUSE_WAKE\n"):]
        m = m[:m.index("\n    config ", 10)]
        self.assertIn("default n", m)
        self.assertIn("depends on MUSE_BOARD_WAVESHARE_S3_175C", m)
        self.assertIn("CONFIG_MUSE_WAKE=y", OVERLAY)
        # The first spike claims the same "wake." console prefix:
        # it must never be configured together with the feature
        # (1123o review, GLM + Codex).
        s = KCONFIG[KCONFIG.index("config MUSE_WAKE_SPIKE\n"):]
        s = s[:s.index("\n    config ", 10)]
        self.assertIn("depends on !MUSE_WAKE", s)

    def test_shadow_symbol_covers_both_consumers(self):
        self.assertIn('default "y" if MUSE_WAKE_SPIKE2 || MUSE_WAKE', KCONFIG)

    def test_cmake_shares_the_frontend(self):
        self.assertIn("set(muse_microfrontend_srcs", CMAKE)
        self.assertIn('list(APPEND srcs "muse_wake.cpp" ${muse_microfrontend_srcs})', CMAKE)
        self.assertIn("if(CONFIG_MUSE_WAKE_SPIKE2 OR CONFIG_MUSE_WAKE)", CMAKE)
        self.assertIn("set(muse_wake_malloc_fn muse_wake_psram_malloc)", CMAKE)


if __name__ == "__main__":
    unittest.main()
