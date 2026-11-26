/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include <stdio.h>
#include <string.h>

#include "muse_wake_core.h"

/*
 * Scenario driver for the seamless-wake pure decisions
 * (muse_wake_core.c). The expectations are the contract in
 * muse_wake_core.h, worked by hand:
 *
 * * the sentinel matches only the exact reply text (after
 *   trimming) — anything that merely contains it, or carries a
 *   word of explanation, is conversation and gets spoken, because
 *   the failure this feature must never have is reading a
 *   judgement aloud;
 * * the listening gate opens only for (switch on, external power,
 *   talk mode) plus (standby, or awake and idle), and every
 *   blocker names itself in the caller's precedence order;
 * * the trigger decision refuses a fresh session's warm-up and
 *   any rise the session never armed with a below-cutoff
 *   reading — the stream-start artifact that made a bench build
 *   re-detect itself after every gate reopen;
 * * the wake-turn VAD judges speech against the turn's own
 *   tracked floor (+13 dB, clamped to [-50, -30] dBFS), needs
 *   two loud chunks to call it a beginning, ends a recording
 *   1,200 ms after the last speech-level chunk, and gives up
 *   at 5,000 ms of no speech.
 */

static int s_failures;

static void expect_bool(const char *case_name, bool got, bool want)
{
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %d, want %d\n", case_name, (int)got, (int)want);
        s_failures++;
    }
}

static void expect_gate(const char *case_name, muse_wake_gate_in_t in, bool want_open, const char *want_why)
{
    const char *why = NULL;
    bool open = muse_wake_gate_open(&in, &why);
    if (open != want_open || !why || strcmp(why, want_why)) {
        fprintf(stderr, "FAIL gate %s: open %d why %s, want open %d why %s\n",
                case_name, (int)open, why ? why : "(null)", (int)want_open, want_why);
        s_failures++;
    }
}

/* The open case: plugged in, talk mode, awake and idle. */
static muse_wake_gate_in_t open_in(void)
{
    muse_wake_gate_in_t in = { 0 };
    in.wake_on = true;
    in.on_battery = false;
    in.talk_mode = true;
    in.voice_idle = true;
    return in;
}

static void sentinel_cases(void)
{
    expect_bool("sentinel exact", muse_wake_text_is_sentinel("<<NO_WAKE>>"), true);
    expect_bool("sentinel padded", muse_wake_text_is_sentinel("  <<NO_WAKE>>\n"), true);
    expect_bool("sentinel tab crlf", muse_wake_text_is_sentinel("\t<<NO_WAKE>>\r\n"), true);
    expect_bool("sentinel null", muse_wake_text_is_sentinel(NULL), false);
    expect_bool("sentinel empty", muse_wake_text_is_sentinel(""), false);
    expect_bool("sentinel blank", muse_wake_text_is_sentinel("  \n"), false);
    expect_bool("sentinel prefix only", muse_wake_text_is_sentinel("<<NO_WAKE>"), false);
    expect_bool("sentinel with tail", muse_wake_text_is_sentinel("<<NO_WAKE>>."), false);
    expect_bool("sentinel explained", muse_wake_text_is_sentinel("<<NO_WAKE>> 他在跟别人说话"), false);
    expect_bool("sentinel led", muse_wake_text_is_sentinel("好的 <<NO_WAKE>>"), false);
    expect_bool("sentinel lowercase", muse_wake_text_is_sentinel("<<no_wake>>"), false);
    expect_bool("sentinel doubled", muse_wake_text_is_sentinel("<<NO_WAKE>><<NO_WAKE>>"), false);
    /* The probe text must name the sentinel verbatim, or the
     * owner's Muse cannot be told what to answer. */
    expect_bool("judge message names sentinel",
                strstr(MUSE_WAKE_JUDGE_MESSAGE, MUSE_WAKE_SENTINEL) != NULL, true);
}

static void gate_cases(void)
{
    muse_wake_gate_in_t in = open_in();
    expect_gate("open idle-awake", in, true, "idle-awake");

    in = open_in();
    in.standby = true;
    in.voice_idle = false;   /* standby holds its own face; voice is idle anyway */
    expect_gate("open standby", in, true, "standby");

    in = open_in();
    in.wake_on = false;
    expect_gate("shut off", in, false, "off");

    in = open_in();
    in.on_battery = true;
    expect_gate("shut battery", in, false, "battery");

    in = open_in();
    in.recording = true;
    expect_gate("shut recording", in, false, "recording");

    in = open_in();
    in.in_call = true;
    expect_gate("shut call", in, false, "call");

    in = open_in();
    in.talk_mode = false;
    expect_gate("shut gadget-mode", in, false, "gadget-mode");

    in = open_in();
    in.asleep = true;
    expect_gate("shut asleep", in, false, "asleep");

    in = open_in();
    in.voice_idle = false;
    expect_gate("shut voice-busy", in, false, "voice-busy");

    /* Precedence: the switch beats power, power beats the mic
     * owners, standby beats asleep (they never coincide, but the
     * order is the log's story). */
    in = open_in();
    in.wake_on = false;
    in.on_battery = true;
    in.recording = true;
    expect_gate("off beats battery", in, false, "off");

    in = open_in();
    in.on_battery = true;
    in.recording = true;
    expect_gate("battery beats recording", in, false, "battery");

    in = open_in();
    in.standby = true;
    in.asleep = true;
    expect_gate("standby beats asleep", in, true, "standby");
}

static void det_cases(void)
{
    muse_wake_det_t d = { 0 };
    const float cut = 0.5f;

    /* Stream-start artifact: high from the first invoke and
     * still high long after the warm-up — never raises, because
     * no below-cutoff reading ever armed the session. */
    muse_wake_det_reset(&d);
    expect_bool("det artifact early", muse_wake_det_observe(&d, 0.95f, cut, 100, 100), false);
    expect_bool("det artifact late", muse_wake_det_observe(&d, 0.95f, cut, 5000, 5000), false);

    /* A dip arms; the next rise raises. Staying high is not a
     * second trigger. */
    expect_bool("det dip", muse_wake_det_observe(&d, 0.10f, cut, 5100, 5100), false);
    expect_bool("det raise", muse_wake_det_observe(&d, 0.95f, cut, 5200, 5200), true);
    expect_bool("det held high", muse_wake_det_observe(&d, 0.95f, cut, 5300, 5300), false);

    /* The refractory eats a fresh edge 500 ms after the raise;
     * an edge 1.6 s after it raises. */
    expect_bool("det dip2", muse_wake_det_observe(&d, 0.10f, cut, 5400, 5400), false);
    expect_bool("det refractory", muse_wake_det_observe(&d, 0.95f, cut, 5700, 5700), false);
    expect_bool("det dip3", muse_wake_det_observe(&d, 0.10f, cut, 5800, 5800), false);
    expect_bool("det after refractory", muse_wake_det_observe(&d, 0.95f, cut, 6800, 6800), true);

    /* Warm-up: armed early is not enough — a rise inside the
     * first 2,000 ms is latched and lost; the next edge raises.
     * (The window is twice the artifact's measured ~1 s: a dip
     * at 1,100 ms must not arm a rise at 1,250 ms.) */
    d = (muse_wake_det_t){ 0 };
    muse_wake_det_reset(&d);
    expect_bool("det warm dip", muse_wake_det_observe(&d, 0.10f, cut, 100, 100), false);
    expect_bool("det warm rise blocked", muse_wake_det_observe(&d, 0.95f, cut, 600, 600), false);
    expect_bool("det warm dip late", muse_wake_det_observe(&d, 0.10f, cut, 1100, 1100), false);
    expect_bool("det warm rise at 1250", muse_wake_det_observe(&d, 0.95f, cut, 1250, 1250), false);
    expect_bool("det warm dip2", muse_wake_det_observe(&d, 0.10f, cut, 2100, 2100), false);
    expect_bool("det warm raise", muse_wake_det_observe(&d, 0.95f, cut, 2200, 2200), true);

    /* The refractory belongs to the detector, not the session
     * (reset preserves it). With a 2,000 ms warm-up over a
     * 1,500 ms refractory it can never be the binding gate
     * after a reset — what this pins is that a reset right
     * after a raise neither crashes the bookkeeping nor lets
     * an early rise through, and a proper later edge raises. */
    d = (muse_wake_det_t){ 0 };
    muse_wake_det_reset(&d);
    expect_bool("det ref dip", muse_wake_det_observe(&d, 0.10f, cut, 3000, 10000), false);
    expect_bool("det ref raise", muse_wake_det_observe(&d, 0.95f, cut, 3100, 10100), true);
    muse_wake_det_reset(&d);
    expect_bool("det ref dip2", muse_wake_det_observe(&d, 0.10f, cut, 100, 10300), false);
    expect_bool("det ref early rise blocked",
                muse_wake_det_observe(&d, 0.95f, cut, 1300, 11400), false);
    expect_bool("det ref dip3", muse_wake_det_observe(&d, 0.10f, cut, 1900, 12000), false);
    expect_bool("det ref raise after", muse_wake_det_observe(&d, 0.95f, cut, 2100, 12200), true);

    /* Exactly at the cutoff is "over": not a below reading, so
     * a session that has only ever sat at the cutoff never arms. */
    d = (muse_wake_det_t){ 0 };
    muse_wake_det_reset(&d);
    expect_bool("det at cutoff not below", muse_wake_det_observe(&d, cut, cut, 2000, 2000), false);
    expect_bool("det at cutoff held", muse_wake_det_observe(&d, 0.95f, cut, 3000, 3000), false);
}

static muse_wake_vad_result_t feed(muse_wake_vad_t *v, float dbfs, uint32_t from_ms, uint32_t to_ms)
{
    muse_wake_vad_result_t r = MUSE_WAKE_VAD_MORE;
    for (uint32_t t = from_ms; t <= to_ms; t += 20) {
        r = muse_wake_vad_feed(v, dbfs, t);
        if (r != MUSE_WAKE_VAD_MORE) {
            return r;
        }
    }
    return r;
}

static void vad_cases(void)
{
    muse_wake_vad_t v;

    /* Nobody speaks: MORE until the 5 s mark, then NOSPEECH. */
    muse_wake_vad_reset(&v);
    expect_bool("vad quiet 4.98s", feed(&v, -90.0f, 0, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad quiet 5s", muse_wake_vad_feed(&v, -90.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* Speech for a second, then quiet: DONE_SPEECH 1.2 s after
     * the last loud chunk (fed at 980 ms, so at 2180 ms). The
     * speech level is -25: at exactly the clamped line (-30)
     * a level is not speech, by the original contract. */
    muse_wake_vad_reset(&v);
    expect_bool("vad speech", feed(&v, -25.0f, 0, 980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad tail 1s", feed(&v, -90.0f, 1000, 2160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad tail done", muse_wake_vad_feed(&v, -90.0f, 2180) == MUSE_WAKE_VAD_DONE_SPEECH, true);

    /* A second burst restarts the quiet clock. */
    muse_wake_vad_reset(&v);
    feed(&v, -25.0f, 0, 980);
    feed(&v, -90.0f, 1000, 1980);
    expect_bool("vad reburst", feed(&v, -25.0f, 2000, 2980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad reburst tail", feed(&v, -90.0f, 3000, 4160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad reburst done", muse_wake_vad_feed(&v, -90.0f, 4180) == MUSE_WAKE_VAD_DONE_SPEECH, true);

    /* The old fixed line, in a room that quiet: the adapted
     * threshold sits at floor + 13 (here -34), so it is not
     * speech. */
    muse_wake_vad_reset(&v);
    expect_bool("vad threshold quiet", feed(&v, MUSE_WAKE_VAD_SPEECH_DBFS, 0, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad threshold nospeech",
                muse_wake_vad_feed(&v, MUSE_WAKE_VAD_SPEECH_DBFS, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* Speech arriving late still counts: no NOSPEECH once heard. */
    muse_wake_vad_reset(&v);
    feed(&v, -90.0f, 0, 3980);
    expect_bool("vad late speech", feed(&v, -30.0f, 4000, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad late speech no giveup", feed(&v, -90.0f, 5000, 6160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad late speech done", muse_wake_vad_feed(&v, -90.0f, 6180) == MUSE_WAKE_VAD_DONE_SPEECH, true);
}

static void vad_adaptive_cases(void)
{
    muse_wake_vad_t v;

    /* A steady office (fan and murmur holding -40): the old
     * fixed -47 line called this speech forever and every turn
     * ran to the cap. The adapted threshold is -27 clamped to
     * -30, so the room is never speech. */
    muse_wake_vad_reset(&v);
    expect_bool("vad office more", feed(&v, -40.0f, 0, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad office nospeech",
                muse_wake_vad_feed(&v, -40.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* Speech over that floor still ends on its tail. */
    muse_wake_vad_reset(&v);
    feed(&v, -40.0f, 0, 980);
    expect_bool("vad office speech", feed(&v, -18.0f, 1000, 1980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad office tail", feed(&v, -40.0f, 2000, 3160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad office done", muse_wake_vad_feed(&v, -40.0f, 3180) == MUSE_WAKE_VAD_DONE_SPEECH, true);

    /* A loud room holding -32 (threshold clamped to -30) keeps
     * its silence too. */
    muse_wake_vad_reset(&v);
    expect_bool("vad loud room more", feed(&v, -32.0f, 0, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad loud room nospeech",
                muse_wake_vad_feed(&v, -32.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* One loud chunk — a pop, a click — is not a beginning:
     * speech needs two. */
    muse_wake_vad_reset(&v);
    feed(&v, -40.0f, 0, 1980);
    muse_wake_vad_feed(&v, -10.0f, 2000);
    expect_bool("vad pop more", feed(&v, -40.0f, 2020, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad pop nospeech",
                muse_wake_vad_feed(&v, -40.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* Soft continuous speech (fix review): at floor + 15 the
     * old up-leak raised the floor 0.5 dB/s until the speech
     * line crossed the voice (~4 s in) and the turn ended
     * mid-sentence. The floor is frozen while speech runs, so
     * six seconds of it stay MORE and the tail still ends it. */
    muse_wake_vad_reset(&v);
    feed(&v, -45.0f, 0, 980);
    expect_bool("vad soft speech holds", feed(&v, -30.0f, 1000, 6980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad soft speech tail", feed(&v, -45.0f, 7000, 8160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad soft speech done",
                muse_wake_vad_feed(&v, -45.0f, 8180) == MUSE_WAKE_VAD_DONE_SPEECH, true);

    /* A turn that starts mid-sentence (fix review): the first
     * chunk is already speech. Loud speech is caught by the
     * clamped line; soft speech is caught once any dip in the
     * seed window hands the floor to the room. */
    muse_wake_vad_reset(&v);
    expect_bool("vad first chunk speech", feed(&v, -20.0f, 0, 980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad first chunk tail", feed(&v, -90.0f, 1000, 2160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad first chunk done",
                muse_wake_vad_feed(&v, -90.0f, 2180) == MUSE_WAKE_VAD_DONE_SPEECH, true);

    muse_wake_vad_reset(&v);
    feed(&v, -35.0f, 0, 80);
    muse_wake_vad_feed(&v, -52.0f, 100);
    expect_bool("vad soft start dip speech", feed(&v, -35.0f, 120, 980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad soft start dip tail", feed(&v, -90.0f, 1000, 2160) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad soft start dip done",
                muse_wake_vad_feed(&v, -90.0f, 2180) == MUSE_WAKE_VAD_DONE_SPEECH, true);

    /* The accepted edge, pinned on purpose: a voice at -35,
     * perfectly steady, from the very first chunk, with no dip
     * ever, is under the adapted line and the turn gives up.
     * (The wake word that opened the turn cannot have been
     * that soft; real speech dips.) */
    muse_wake_vad_reset(&v);
    expect_bool("vad soft steady more", feed(&v, -35.0f, 0, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad soft steady nospeech",
                muse_wake_vad_feed(&v, -35.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* The same edge, Codex's shape: a soft 200 ms sentence
     * from the first chunk, then the room drops away. The seed
     * was the sentence, the adapted line sat over it, and the
     * sentence is gone before the floor can learn the room.
     * Pinned as the same accepted limitation. */
    muse_wake_vad_reset(&v);
    feed(&v, -35.0f, 0, 180);
    expect_bool("vad soft short more", feed(&v, -52.0f, 200, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad soft short nospeech",
                muse_wake_vad_feed(&v, -52.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* A room holding exactly the clamped line (-30) is not an
     * endless sentence: exactly at the threshold is not
     * speech. */
    muse_wake_vad_reset(&v);
    expect_bool("vad at line more", feed(&v, -30.0f, 0, 4980) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad at line nospeech",
                muse_wake_vad_feed(&v, -30.0f, 5000) == MUSE_WAKE_VAD_DONE_NOSPEECH, true);

    /* The two-chunk debounce counts chunks, not milliseconds:
     * two loud chunks landing 19 ms apart (arrival jitter)
     * still confirm a beginning. */
    muse_wake_vad_reset(&v);
    feed(&v, -40.0f, 0, 980);
    muse_wake_vad_feed(&v, -18.0f, 1000);
    muse_wake_vad_feed(&v, -18.0f, 1019);
    expect_bool("vad jitter tail", feed(&v, -40.0f, 1040, 2200) == MUSE_WAKE_VAD_MORE, true);
    expect_bool("vad jitter done",
                muse_wake_vad_feed(&v, -40.0f, 2220) == MUSE_WAKE_VAD_DONE_SPEECH, true);
}

int main(void)
{
    sentinel_cases();
    gate_cases();
    det_cases();
    vad_cases();
    vad_adaptive_cases();
    if (s_failures) {
        fprintf(stderr, "FAIL muse_wake: %d case(s)\n", s_failures);
        return 1;
    }
    printf("PASS muse_wake\n");
    return 0;
}
