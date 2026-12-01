# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0

"""The follow-up window (1123v, Hugh, 2026-11-28).

After a press-started turn's reply has played, the gadget keeps
listening for a few seconds: speak again — no press — and the
sentence goes as the next turn, and so on while the conversation
keeps going. The window exists because a spoken conversation
that needs a fresh press and a fresh qualification hold for
every sentence is not a conversation, and because a take the
owner misspeaks needs a way to be thrown away.

* muse_follow_core.c holds the pure decisions over the wake
  VAD — exercised for real by the compiled harness: the
  precedence table (a press outranks everything, a finished
  sentence outranks the window's end, speech holds the window
  open past its length), the quiet room's CYCLE/EXPIRED rhythm,
  and the press discarding before, during and at the end of a
  sentence;
* muse_voice.c's record_followup() is record_wake()'s shape with
  the window's endings, and followup_chain() only follows turns
  the owner started with a press and only while replies keep
  being delivered;
* the window length defaults to the 10 s Hugh approved.

1123y (Hugh, 2026-11-30) made the window a runtime setting:
* the glue is always built in; whether the window opens is
  muse_settings_followup_on(), an NVS-backed switch the quick
  settings tile and the console's set.follow drive. (The switch
  began on the Sound page, spent a day topping the settings home
  page — still not where Hugh's finger looks — and moved to the
  quick tile 2026-12-01, fixup 2: the face's left-hand page, with
  the mode rows he named. No settings page carries a copy.)
  CONFIG_MUSE_FOLLOWUP_WINDOW
  only seeds its factory value — the gadget overlay does not
  set it (formal seeds off), the bench fragment does (on);
* a window take's words can end the conversation: the pure
  muse_follow_text_verdict() calls a transcript empty (blank or
  fillers only) or a whole-take closing, and the Hatch session —
  the one place holding the transcript, on the STT API path —
  ends such a take unsent (MUSE_HATCH_EV_CLOSED) instead of
  posting it or falling back to the voice note. The platform
  fallback is never suppressed: the device never sees its text.

Fixup 3 (Hugh, 2026-12-01) closes the blind spot from the
reply side: a take whose transcription FAILED (no words to
judge) still falls back to a voice note, and the VM answers
a note its own transcription found empty with exactly
「好的，收到，结束通话。」. muse_follow_reply_is_close_token()
recognizes that reply, whole and nothing else; the session
flags the turn as it chooses what to speak (reply_spoken),
and the voice task ends the chain after playing it. A
bench-only arm (CONFIG_LV_USE_SNAPSHOT) lets the bench feed
a synthetic reply text through the same judgment; formal
builds compile the arm and its console command away.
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
FOLLOW_C = (MUSE / "muse_follow_core.c").read_text()
FOLLOW_H = (MUSE / "muse_follow_core.h").read_text()
VOICE_C = (MUSE / "muse_voice.c").read_text()
LANG_ZH = (MUSE / "muse_lang_zh.c").read_text()
CMAKE = (MUSE / "CMakeLists.txt").read_text()
KCONFIG = (MUSE / "Kconfig").read_text()
OVERLAY = (ROOT / "devices" / "sdkconfig.muse-gadget-v1").read_text()
SETTINGS_C = (MUSE / "muse_settings.c").read_text()
SETTINGS_H = (MUSE / "muse_settings.h").read_text()
SETTINGS_UI = (MUSE / "muse_settings_ui.c").read_text()
UI_C = (MUSE / "muse_ui.c").read_text()
UI_H = (MUSE / "muse_ui.h").read_text()
INPUT_C = (MUSE / "muse_input.c").read_text()
CHAT_H = (MUSE / "muse_chat.h").read_text()
SESSION = (MUSE / "muse_chat_session.cpp").read_text()
LINK_C = (MUSE / "muse_chat_link.c").read_text()


def segment(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class FollowCoreHarnessTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.binary = Path(cls.temp.name) / "muse_follow"
        cc = shlex.split(os.environ.get("CC", "cc"))
        compiled = subprocess.run(
            [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(MUSE),
             str(ROOT / "tests" / "muse_follow_harness.c"),
             str(MUSE / "muse_follow_core.c"),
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
        self.assertEqual(ran.stdout.strip(), "muse_follow harness: all cases passed",
                         ran.stdout + ran.stderr)
        self.assertEqual(ran.stderr, "", ran.stderr)

    def test_core_is_compiled_into_the_firmware(self):
        self.assertIn('"muse_follow_core.c"', CMAKE)

    def test_core_has_no_platform_in_it(self):
        # The core is pure decisions: no IDF, no audio, no state.
        for banned in ("esp_", "muse_audio", "muse_state", "FreeRTOS", "malloc"):
            self.assertNotIn(banned, FOLLOW_C)
            self.assertNotIn(banned, FOLLOW_H)


class FollowConfigTest(unittest.TestCase):
    def test_window_seed_defaults_off(self):
        # Since 1123y the symbol only seeds the runtime setting's
        # factory value; it no longer gates the code.
        block = segment(KCONFIG, "config MUSE_FOLLOWUP_WINDOW\n", "\n    config MUSE_FOLLOWUP_WINDOW_S")
        self.assertIn("default n", block)
        self.assertIn("depends on MUSE_HATCH", block)

    def test_window_length_defaults_to_ten_seconds(self):
        block = segment(KCONFIG, "config MUSE_FOLLOWUP_WINDOW_S", "\nif MUSE_REALTIME_VOICE")
        self.assertIn("default 10", block)
        self.assertIn("range 3 30", block)

    def test_formal_overlay_does_not_seed_it_on(self):
        # The formal gadget build seeds the setting off: the
        # overlay never mentions the symbol, so only the bench
        # build's own fragment seeds it on.
        self.assertNotIn("MUSE_FOLLOWUP_WINDOW", OVERLAY)


class FollowGlueTest(unittest.TestCase):
    def test_glue_is_always_built_in(self):
        # 1123y: both builds carry the window; the runtime
        # setting, not the preprocessor, decides whether it opens.
        self.assertNotIn("#if CONFIG_MUSE_FOLLOWUP_WINDOW", VOICE_C)
        self.assertIn("record_followup(void)", VOICE_C)
        self.assertIn("followup_chain(void)", VOICE_C)

    def test_record_followup_uses_the_core_and_the_caption(self):
        body = segment(VOICE_C, "static follow_rec_result_t record_followup(void)",
                       "static bool followup_chain(void)")
        self.assertIn("muse_follow_feed(", body)
        self.assertIn("muse_wake_vad_feed(", body)
        self.assertIn('"STILL LISTENING..."', body)
        self.assertIn("CONFIG_MUSE_FOLLOWUP_WINDOW_S", body)
        # The reply's own tail is dropped before the VAD listens.
        self.assertIn("SETTLE_CHUNKS", body)
        # The take's ending is judged by a persistent spoke flag,
        # not by the VAD's momentary state (which its own CYCLE
        # resets in this loop would clear).
        self.assertIn("bool spoke = false;", body)
        self.assertIn("if (!spoke)", body)
        # A press discards in the capture-lag tail too: the press
        # is polled unconditionally, never masked by the tail.
        self.assertIn("bool pressed = got_event(MUSE_PTT_DOWN);", body)
        self.assertNotIn("!stop_tail && got_event", body)

    def test_chain_only_follows_delivered_replies(self):
        body = segment(VOICE_C, "static bool followup_chain(void)",
                       "Whether a press can record")
        self.assertIn("finish_note_ex(&delivered, &token)", body)
        # Undelivered ends the chain — and so does the closing
        # sentence itself (fixup 3): it was delivered and played,
        # and there is nothing to follow up.
        self.assertIn("if (!delivered || token)", body)
        self.assertIn("FOLLOW_REC_NOSPEECH", body)
        self.assertIn("FOLLOW_REC_CANCELLED", body)
        # The switch is re-read before every window, so turning
        # it off mid-conversation opens no new window (1123y).
        self.assertIn("if (!muse_settings_followup_on())", body)

    def test_voice_task_opens_the_window_only_after_a_press_turn(self):
        body = segment(VOICE_C, "pending_down = finish_note_ex(&delivered, &token);",
                       "muse_state_make_happy();")
        self.assertIn("if (!pending_down && delivered && !token && muse_settings_followup_on())", body)
        self.assertIn("pending_down = followup_chain();", body)

    def test_finish_note_keeps_its_old_signature(self):
        self.assertIn("static bool finish_note(void)\n{\n    return finish_note_ex(NULL, NULL);\n}",
                      VOICE_C)

    def test_window_caption_has_a_translation(self):
        self.assertIn('{ "STILL LISTENING...", "还在聆听..." }', LANG_ZH)


class FollowSwitchTest(unittest.TestCase):
    """1123y: the window is a runtime switch, seeded at the factory."""

    def test_setting_is_nvs_backed_and_seeded_by_the_symbol(self):
        self.assertIn("bool muse_settings_followup_on(void);", SETTINGS_H)
        self.assertIn("void muse_settings_set_followup_on(bool on);", SETTINGS_H)
        self.assertIn("MUSE_SETTING_FOLLOWUP,", SETTINGS_H)
        self.assertIn('nvs_get_u8(s_nvs, "follow_on", &b)', SETTINGS_C)
        self.assertIn('save_u8("follow_on", on);', SETTINGS_C)
        self.assertIn("notify(MUSE_SETTING_FOLLOWUP);", SETTINGS_C)
        # The seed: the struct's factory value follows the symbol.
        self.assertIn("#if CONFIG_MUSE_FOLLOWUP_WINDOW\n    .followup_on = true,", SETTINGS_C)

    def test_quick_tile_has_the_switch_settings_pages_do_not(self):
        # Since 2026-12-01 (fixup 2) the switch lives on the quick
        # settings tile — the face's left-hand page, with the mode
        # rows Hugh named (「语音对讲」). No settings page carries
        # it any more: the home page's day-long stay is over, and
        # the Sound page never got it back.
        self.assertNotIn("s_follow_sw", SETTINGS_UI)
        self.assertNotIn("on_follow_sw", SETTINGS_UI)
        self.assertNotIn("Follow-up listening", SETTINGS_UI)
        quick = segment(UI_C, "static void build_quick_tile(", "static void build_screen")
        self.assertIn("quick_follow_row(col, true);", quick)
        self.assertIn("quick_follow_row(col, false);", quick)
        row = segment(UI_C, "static void quick_follow_row(", "static void build_quick_tile")
        self.assertIn("lv_obj_add_event_cb(row, on_quickset_follow_row, LV_EVENT_CLICKED, NULL);", row)
        self.assertIn('"连续对话"', row)
        # No event bubbling anywhere in the row's build: a tap on
        # the switch must stay the switch's, or one tap would walk
        # both drive paths and flip the setting twice.
        self.assertNotIn("LV_OBJ_FLAG_EVENT_BUBBLE", row)
        # Fixup 4 (Hugh: one switch style across the device): the
        # row's control is the settings pages' own switch — a
        # standard lv_switch at switch_row's default size, with
        # its colours — not the hand-rolled state pill it began
        # with. The pill is gone from the whole UI file.
        self.assertIn("s_qset_follow_sw = lv_switch_create(row);", row)
        self.assertIn("lv_obj_set_size(s_qset_follow_sw, 60, 32);", row)
        self.assertIn("lv_obj_set_style_bg_color(s_qset_follow_sw, lv_color_hex(0x39393d), LV_PART_MAIN);", row)
        self.assertIn("lv_obj_set_style_bg_opa(s_qset_follow_sw, LV_OPA_COVER, LV_PART_MAIN);", row)
        self.assertIn("lv_obj_set_style_radius(s_qset_follow_sw, LV_RADIUS_CIRCLE, LV_PART_MAIN);", row)
        self.assertIn("lv_obj_set_style_bg_color(s_qset_follow_sw, lv_color_hex(0x0a84ff), LV_PART_INDICATOR | LV_STATE_CHECKED);", row)
        # Exactly three part colours on the switch: a fourth call
        # would be a later override quietly repainting a part.
        # Counted with spaces stripped, so a respaced call cannot
        # slip past the count (Codex, fixup 4 confirmation).
        self.assertEqual(row.replace(" ", "").count("lv_obj_set_style_bg_color(s_qset_follow_sw,"), 3)
        self.assertIn("lv_obj_set_style_radius(s_qset_follow_sw, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);", row)
        self.assertIn("lv_obj_set_style_bg_color(s_qset_follow_sw, lv_color_white(), LV_PART_KNOB);", row)
        self.assertIn("lv_obj_set_style_bg_opa(s_qset_follow_sw, LV_OPA_COVER, LV_PART_KNOB);", row)
        self.assertIn("lv_obj_set_style_radius(s_qset_follow_sw, LV_RADIUS_CIRCLE, LV_PART_KNOB);", row)
        self.assertIn("lv_obj_set_style_shadow_width(s_qset_follow_sw, 6, LV_PART_KNOB);", row)
        self.assertIn("lv_obj_set_style_shadow_opa(s_qset_follow_sw, LV_OPA_30, LV_PART_KNOB);", row)
        self.assertIn("lv_obj_set_style_shadow_ofs_y(s_qset_follow_sw, 1, LV_PART_KNOB);", row)
        self.assertIn("lv_obj_add_event_cb(s_qset_follow_sw, on_quickset_follow, LV_EVENT_VALUE_CHANGED, NULL);", row)
        self.assertNotIn("s_qset_follow_pill", UI_C)
        self.assertNotIn("s_qset_follow_txt", UI_C)
        # Both tap paths drive the one NVS setting, through its
        # setter, and each repaints after itself (checked per
        # handler, so dropping one path's repaint fails): the
        # switch takes the setting from its new state, a tap on
        # the rest of the row flips it.
        sw_tap = segment(UI_C, "static void on_quickset_follow(", "static void on_quickset_follow_row")
        self.assertIn("muse_settings_set_followup_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));", sw_tap)
        self.assertIn("quick_follow_paint();", sw_tap)
        row_tap = segment(UI_C, "static void on_quickset_follow_row(", "static void quickset_refresh")
        self.assertIn("muse_settings_set_followup_on(!muse_settings_followup_on());", row_tap)
        self.assertIn("quick_follow_paint();", row_tap)

    def test_quick_tile_is_the_faces_left_hand_tile(self):
        # The navigation fact the placement rests on, pinned from
        # build_screen: quick (0,0), face (1,0), settings (2,0) —
        # the quick tile is one swipe from the face, on its left,
        # and its mode names are the ones Hugh saw there.
        self.assertIn("s_quick_tile = lv_tileview_add_tile(s_tv, 0, 0, LV_DIR_RIGHT);", UI_C)
        self.assertIn("s_face = lv_tileview_add_tile(s_tv, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);", UI_C)
        self.assertIn("s_settings = lv_tileview_add_tile(s_tv, 2, 0, LV_DIR_LEFT);", UI_C)
        self.assertIn('"语音对讲", "文字回复",', UI_C)

    def test_quick_refresh_keeps_the_switch_honest(self):
        # quickset_refresh repaints the switch when the setting
        # moves elsewhere (the console's set.follow), like the
        # speaker pill beside it; the paint moves the switch's
        # CHECKED state the way the settings ticks move theirs.
        # No settings tick references the switch.
        refresh = segment(UI_C, "static void quickset_refresh(void)", "static void on_quickset_mode")
        self.assertIn("if (on != s_qset_shown_follow)", refresh)
        self.assertIn("quick_follow_paint();", refresh)
        paint = segment(UI_C, "static void quick_follow_paint(void)", "static void on_quickset_follow")
        self.assertIn("s_qset_shown_follow = on ? 1 : 0;", paint)
        self.assertIn("if (on != lv_obj_has_state(s_qset_follow_sw, LV_STATE_CHECKED)) {", paint)
        self.assertIn("lv_obj_set_state(s_qset_follow_sw, LV_STATE_CHECKED, on);", paint)
        home_tick = segment(SETTINGS_UI, "static void tick_home(void)", "/* ---------- public")
        self.assertNotIn("s_follow_sw", home_tick)
        sound_tick = segment(SETTINGS_UI, "static void tick_sound(void)", "/* ---------- Wake")
        self.assertNotIn("s_follow_sw", sound_tick)

    def test_bench_can_show_the_quick_tile_and_its_follow_state(self):
        # The bench chain for the placement: ui=quick puts the tile
        # up, and the page probe's line carries the switch's shown
        # state, so "face -> swipe -> tile -> row" is provable
        # hands-free (screenshots stay broken on the frame debt).
        body = segment(INPUT_C, 'if (!strcmp(line, "ui=quick"))',
                       'if (!strncmp(line, "ui.settings=", 12))')
        self.assertIn("muse_ui_bench_quick();", body)
        self.assertIn("void muse_ui_bench_quick(void);", UI_H)
        self.assertIn(", follow %d\\n", UI_C)
        # The mapping itself is pinned, not just the plumbing
        # (Codex, fixup 2 review): bench_quick must queue target 2,
        # frame_tick must land target 2 on the quick tile, and the
        # probe's follow field must be the switch's shown state —
        # a wrong tile or a constant there fails here.
        self.assertIn("s_bench_page = 2;", UI_C)
        self.assertIn("target == 2 ? s_quick_tile : s_face", UI_C)
        probe = segment(UI_C, "if (s_bench_page_probe)", "float mode_t;")
        self.assertIn("s_qset_shown_follow);", probe)

    def test_console_drives_the_same_setter(self):
        body = segment(INPUT_C, 'if (!strncmp(line, "set.follow=", 11))',
                       'if (!strncmp(line, "set.wakemode=", 13))')
        self.assertIn("muse_settings_set_followup_on(true);", body)
        self.assertIn("muse_settings_set_followup_on(false);", body)
        self.assertIn('"@set.follow %s\\n"', body)


class FollowTextCloseTest(unittest.TestCase):
    """1123y: a window take's words can end the conversation."""

    def test_verdict_lives_in_the_pure_core(self):
        self.assertIn("muse_follow_text_verdict(const char *text)", FOLLOW_H)
        self.assertIn("MUSE_FOLLOW_TEXT_CLOSE", FOLLOW_H)
        # The closings are one table in one place.
        self.assertIn("FOLLOW_CLOSERS[]", FOLLOW_C)
        for phrase in ("关闭", "关掉", "结束", "就这样", "不用了", "没事了", "再见", "拜拜"):
            self.assertIn(f'"{phrase}"', FOLLOW_C)

    def test_take_is_armed_at_its_go_live_points_only(self):
        body = segment(VOICE_C, "static follow_rec_result_t record_followup(void)",
                       "static bool followup_chain(void)")
        # Armed exactly where this take can begin (its two
        # go_live points), never at the take's head: a take that
        # stays offline is held unarmed, so no arm is left
        # behind for an unrelated press turn to consume (GLM
        # review round 2).
        self.assertEqual(body.count("muse_hatch_turn_arm_followup();"), 2)
        self.assertEqual(body.count("go_live();"), 2)
        first_live = body.index("go_live();")
        self.assertLess(body.index("muse_hatch_turn_arm_followup();"), first_live)

    def test_session_suppresses_only_api_window_takes(self):
        finish = segment(SESSION, "static bool finish_hold(void)\n{",
                         "/* A typed turn: the text goes straight to the chat. */")
        # The verdict gates the post; an empty API result on a
        # window take closes instead of falling back.
        self.assertIn("s_turn.followup", finish)
        self.assertIn("muse_follow_text_verdict(text)", finish)
        self.assertIn("close_followup_take(verdict);", finish)
        self.assertIn("outcome == MUSE_STT_FAIL_EMPTY && s_turn.followup", finish)
        self.assertIn("close_followup_take(MUSE_FOLLOW_TEXT_EMPTY);", finish)
        # The fallback itself is untouched (both entries marked,
        # both still send the held note — see also
        # test_muse_chat_session.py's own count of these).
        self.assertEqual(finish.count("done = send_held_note();"), 2)
        helper = segment(SESSION, "static void close_followup_take(",
                         "/*\n * The release of an API turn")
        self.assertIn('muse_hatch_console("followup_close", why, nullptr);', helper)
        self.assertIn("emit(MUSE_HATCH_EV_CLOSED, why);", helper)
        self.assertIn('"follow-up: take closed (%s), not sent"', helper)

    def test_arm_is_one_shot_and_cancel_clears_it(self):
        self.assertIn("void muse_hatch_turn_arm_followup(void);", CHAT_H)
        self.assertIn("MUSE_HATCH_EV_CLOSED,", CHAT_H)
        self.assertIn("s_arm_followup.exchange(false)", SESSION)
        self.assertIn("s_arm_followup.store(false);", SESSION)
        # The Link backend accepts and ignores the arm.
        self.assertIn("void muse_hatch_turn_arm_followup(void)\n{\n}", LINK_C)

    def test_a_closed_take_is_dropped_never_held(self):
        body = segment(VOICE_C, "static bool hatch_reply_impl(", "static bool hatch_reply(")
        self.assertIn("case MUSE_HATCH_EV_CLOSED:", body)
        self.assertIn("*closed = true;", body)
        finish = segment(VOICE_C, "static bool finish_note_ex(bool *delivered_out, bool *token_out)",
                         "static bool finish_note(void)")
        self.assertIn("if (delivered || interrupted || closed)", finish)
        self.assertIn("drop_rec();", finish)


class ReplyCloseTokenTest(unittest.TestCase):
    """1123y fixup 3: a reply that is exactly the closing
    sentence ends the conversation from the far side."""

    def test_token_lives_in_the_pure_core(self):
        self.assertIn("muse_follow_reply_is_close_token(const char *text)", FOLLOW_H)
        self.assertIn("FOLLOW_REPLY_CLOSE[]", FOLLOW_C)
        self.assertIn('"好的收到结束通话"', FOLLOW_C)
        # The match shares the verdict's machinery — the same
        # decoder and the same gap table, not a second
        # normalization that could drift from it — and it does
        # not strip fillers: they are words in a fixed sentence.
        body = FOLLOW_C[FOLLOW_C.index("bool muse_follow_reply_is_close_token(const char *text)"):]
        self.assertIn("follow_utf8_next", body)
        self.assertIn("follow_is_gap", body)
        self.assertNotIn("follow_is_filler", body)

    def test_session_judges_the_spoken_message(self):
        helper = segment(SESSION, "static void reply_spoken(", "static void message_done(")
        self.assertIn("muse_follow_reply_is_close_token(full)", helper)
        # Only an untruncated text is compared (the sentinel's
        # exactness): m.len counts every byte received.
        self.assertIn("len == strlen(full)", helper)
        # A second spoken message clears the flag: the reply
        # is no longer that sentence alone.
        self.assertIn("s_turn.reply_close = false;", helper)
        # Both choices of speech are noted: the settle's
        # release, and the at-once queue (speaker off, shown).
        release = segment(SESSION, "static void release_held(void)",
                          "/* A piece of message i's text")
        self.assertIn("reply_spoken(", release)
        done = segment(SESSION, "static void message_done(int i", "static void release_held(void)")
        self.assertIn("reply_spoken(", done)
        # The voice task's read of the flag, and Link's never.
        self.assertIn("bool muse_hatch_turn_reply_close_token(void);", CHAT_H)
        self.assertIn("return s_turn.reply_close;", SESSION)
        self.assertIn("bool muse_hatch_turn_reply_close_token(void)\n{\n    return false;\n}", LINK_C)

    def test_voice_ends_the_chain_on_the_token(self):
        finish = segment(VOICE_C, "static bool finish_note_ex(bool *delivered_out, bool *token_out)",
                         "static bool finish_note(void)")
        # Both send paths ask, and both log: the kept-note
        # (HOLD) branch and the direct one. A count, not a
        # presence, so dropping either branch's check fails.
        self.assertEqual(finish.count("muse_hatch_turn_reply_close_token()"), 2)
        self.assertEqual(finish.count('"follow-up: closed by reply token"'), 2)
        chain = segment(VOICE_C, "static bool followup_chain(void)", "static bool can_record(void)")
        self.assertIn("finish_note_ex(&delivered, &token)", chain)
        self.assertIn("if (!delivered || token)", chain)
        loop = segment(VOICE_C, "pending_down = finish_note_ex(&delivered, &token);",
                       "if (!pending_down && muse_state_mode(NULL) != MUSE_MODE_IDLE)")
        self.assertIn("!token && muse_settings_followup_on()", loop)

    def test_bench_arm_is_bench_gated_everywhere(self):
        # The console command sits inside the snapshot gate,
        # beside ui=quick, and nowhere else in the file.
        gate = segment(INPUT_C, "#if LV_USE_SNAPSHOT", 'if (!strncmp(line, "face=", 5))')
        self.assertIn('"bench.reply="', gate)
        # The echo reports the arm's own verdict: a refused
        # (over-long) arm never echoes as armed.
        self.assertIn("muse_hatch_bench_reply(line + 12) ?", gate)
        self.assertIn('"@bench.reply refused\\n"', gate)
        self.assertNotIn("bench.reply", INPUT_C.replace(gate, ""))
        # The session's arm storage, its use in the judgment
        # and its definition are all behind the same switch in
        # Kconfig form: formal builds compile them away.
        statics = segment(SESSION, "#if CONFIG_LV_USE_SNAPSHOT", "static void reply_spoken(")
        self.assertIn("s_bench_reply_armed;", statics)
        self.assertIn("s_bench_reply_live;", statics)
        # The arm is consumed by the begin it precedes, like
        # the judge and follow-up arms: live for one turn only,
        # never left behind for a later turn's judgment.
        start = segment(SESSION, "static bool turn_start(", "static void turn_begin(")
        self.assertIn("s_bench_reply_live = s_bench_reply_armed;", start)
        # ... and the arm is cleared there: without the clear,
        # one arming would re-live at every later begin.
        self.assertIn("s_bench_reply_armed = false;", start)
        # The text is snapshotted with the flag, so a re-arm
        # during the turn cannot change its judgment.
        self.assertIn("strlcpy(s_bench_reply_live_text, s_bench_reply_text", start)
        helper = segment(SESSION, "static void reply_spoken(", "static void message_done(")
        self.assertIn("#if CONFIG_LV_USE_SNAPSHOT", helper)
        self.assertIn("s_bench_reply_live = false;", helper)
        self.assertIn("full = s_bench_reply_live_text;", helper)
        self.assertIn("#if CONFIG_LV_USE_SNAPSHOT\n/* The console's bench arm (1123y fixup 3): see reply_spoken.",
                      SESSION)
        self.assertIn("extern \"C\" bool muse_hatch_bench_reply(const char *text)", SESSION)
        # An over-long arm is refused, never truncated into a
        # match: the judgment's exactness must not be made
        # true by the cut.
        self.assertIn("strlen(text) >= sizeof(s_bench_reply_text)", SESSION)


class RecordDiscardTest(unittest.TestCase):
    """C2: a second press while recording throws the take away."""

    def test_scan_decides_in_queue_order(self):
        body = segment(VOICE_C, "static int record_scan(void)", "/*\n * Records an admitted note")
        self.assertIn("RECORD_SCAN_RELEASED", body)
        self.assertIn("RECORD_SCAN_DISCARD", body)
        # One pass, returning at the first relevant edge: the
        # loser of {release, press} is never consumed by the scan.
        self.assertEqual(body.count("while (xQueueReceive"), 1)
        self.assertIn("return RECORD_SCAN_NONE;", body)

    def test_record_discards_on_a_second_press(self):
        body = segment(VOICE_C, "static bool record(char *why, size_t cap)",
                       "static bool hatch_reply_impl(bool *delivered")
        self.assertIn("record_scan()", body)
        self.assertIn('"NOTE DISCARDED"', body)
        self.assertIn("muse_hatch_turn_cancel();", body)
        self.assertIn("drop_rec();", body)

    def test_toggle_mode_keeps_the_press_as_send(self):
        body = segment(VOICE_C, "static bool record(char *why, size_t cap)",
                       "static bool hatch_reply_impl(bool *delivered")
        toggle = segment(body, "#if NOTE_TOGGLE", "#else")
        self.assertIn("got_event(MUSE_PTT_DOWN)", toggle)
        self.assertNotIn("record_scan", toggle)

    def test_discard_caption_has_a_translation(self):
        self.assertIn('{ "NOTE DISCARDED", "已丢弃，不发送" }', LANG_ZH)


if __name__ == "__main__":
    unittest.main()
