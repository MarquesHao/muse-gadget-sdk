/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Seamless wake (Hugh, 2026-11-25): the pure decisions of the wake
 * feature, with no IDF in them so the host harness can work them
 * for real (tests/muse_wake_harness.c). The detector itself is
 * muse_wake.cpp; the voice task's wake turn is muse_voice.c; the
 * judge verdict's session half is muse_chat_session.cpp. All three
 * share the constants here so the contract can't drift apart.
 */

/* The reply a judge probe asks for when the speech that triggered
 * it was not addressed to the gadget. The comparison below is
 * exact (after trimming): a reply that merely starts with the
 * sentinel, or explains itself, counts as conversation and is
 * spoken — the failure this feature must never have is reading a
 * judgement aloud, and a strict equality is what guarantees it. */
#define MUSE_WAKE_SENTINEL "<<NO_WAKE>>"

/* Carried in a judge probe note's "message" field, so every probe
 * explains itself to the owner's Muse and no VM-side setup or
 * memory is needed. Names the sentinel verbatim. */
extern const char MUSE_WAKE_JUDGE_MESSAGE[];

/* True when `text` is exactly the sentinel, ignoring leading and
 * trailing ASCII whitespace. NULL and empty are false. */
bool muse_wake_text_is_sentinel(const char *text);

/* ---- The listening gate (Hugh's scope, 2026-11-24) ----
 * The detector may only run while the wake switch is on, the
 * gadget is on external power, and it is either in the charging
 * standby or awake and idle in talk mode. A dark screen is deaf;
 * unplugging stops the listening at once. */
typedef struct {
    bool wake_on;      /* the Settings switch */
    bool on_battery;   /* no external power */
    bool standby;      /* charging standby (screensaver) showing */
    bool asleep;       /* screen asleep */
    bool voice_idle;   /* voice pipeline in MUSE_MODE_IDLE */
    bool recording;    /* a meeting recording owns the mic */
    bool in_call;      /* a live voice call owns the mic */
    bool talk_mode;    /* gadget mode is CALL (voice notes + spoken replies) */
} muse_wake_gate_in_t;

/* `why` (when given) names the deciding input, for the log: the
 * caller prints gate transitions with it. */
bool muse_wake_gate_open(const muse_wake_gate_in_t *in, const char **why);

/* ---- The trigger decision, per listening session ----
 * A freshly reset pipeline cannot be trusted for its first
 * moments: the offline eval already knew a stream's first ~1 s
 * can carry an isolated high score that no continuous listener
 * would ever see (the frontend's noise estimates start cold),
 * and on the device every gate reopen — including the reopen
 * right after a wake turn ends — replayed that artifact into
 * another detection, a self-sustaining loop of silent 15 s
 * recordings (1123o fix round, measured on the bench). So a
 * session starts disarmed twice over: no trigger during the
 * warm-up, and none until the model has first been seen under
 * the cutoff in this session (a genuine not-the-wake-word
 * reading). A real wake word arrives long after both, in a
 * session that has been listening to the room for minutes. */
#define MUSE_WAKE_WARMUP_MS 2000
#define MUSE_WAKE_REFRACTORY_MS 1500

typedef struct {
    bool in_event;      /* prob is over the cutoff, or was at reset */
    bool saw_below;     /* prob has been under the cutoff this session */
    bool raised_once;   /* the refractory applies only after a raise */
    uint32_t last_raise_ms;
} muse_wake_det_t;

/* Session reset: warm-up and arming start over, but the
 * refractory belongs to the detector, not the session — a gate
 * cycle must not hand a just-fired trigger a fresh 1.5 s (the
 * pre-core firmware kept it across sessions too). The struct
 * must be zero-initialized before its first reset. */
void muse_wake_det_reset(muse_wake_det_t *d);

/* Feed one invoke's probability. Returns true exactly when a
 * trigger should be raised: a fresh under-to-over edge, past
 * the warm-up, armed by an earlier under-cutoff reading, and
 * outside the refractory after the previous raise. */
bool muse_wake_det_observe(muse_wake_det_t *d, float prob, float cutoff,
                           uint32_t session_age_ms, uint32_t now_ms);

/* ---- Endpointing for a wake-triggered recording ----
 * A normal note ends on the next press; a wake turn has no press.
 * It ends once speech has been heard and the room has been quiet
 * for MUSE_WAKE_VAD_SILENCE_MS, and it gives up — silently,
 * sending nothing — when nobody says anything within
 * MUSE_WAKE_VAD_NOSPEECH_MS. Fed one 20 ms chunk at a time with
 * that chunk's level. The recording's overall cap stays with the
 * voice path (MAX_FRAMES), not here.
 *
 * "Speech" is judged against the room, not an absolute level:
 * the first 1123o bench ran every wake turn to the 15 s cap
 * because an office's steady noise sits above the old fixed
 * -47 dBFS line, so the tail silence never came. The VAD now
 * tracks the turn's own noise floor (instant down, slow leak
 * up) and calls a chunk speech at floor + 13 dB, clamped to
 * [-50, -30] dBFS so a dead-quiet room stays sensitive and a
 * loud one cannot deafen it. Speech must also sustain for two
 * chunks (40 ms): a single pop — the codec's own start click
 * is one — is not a sentence beginning. Two guards keep the
 * floor honest (1123o fix review): it never leaks up while
 * speech is in progress (a soft continuous sentence would
 * otherwise raise its own bar and be cut in the middle), and
 * the first MUSE_WAKE_VAD_SEED_MS are a min-tracking window
 * (a turn that starts mid-sentence still gets the dips
 * between the wake word and the sentence as its floor). */
#define MUSE_WAKE_VAD_SPEECH_DBFS (-47.0f)   /* the pre-adaptive fixed line, kept for reference */
#define MUSE_WAKE_VAD_FLOOR_SPEECH_DB 13.0f
#define MUSE_WAKE_VAD_SPEECH_MIN_DBFS (-50.0f)
#define MUSE_WAKE_VAD_SPEECH_MAX_DBFS (-30.0f)
#define MUSE_WAKE_VAD_SEED_MS 250
#define MUSE_WAKE_VAD_SILENCE_MS 1200
#define MUSE_WAKE_VAD_NOSPEECH_MS 5000

typedef enum {
    MUSE_WAKE_VAD_MORE = 0,   /* keep recording */
    MUSE_WAKE_VAD_DONE_SPEECH,   /* speech heard, then quiet: send it */
    MUSE_WAKE_VAD_DONE_NOSPEECH, /* nobody spoke: discard locally */
} muse_wake_vad_result_t;

typedef struct {
    bool started;
    bool speech;
    uint32_t start_ms;
    uint32_t last_speech_ms;
    float floor_dbfs;    /* the turn's tracked noise floor */
    bool floor_valid;
    bool loud_run;       /* a would-be speech start is counting its chunks */
    uint32_t loud_count;
} muse_wake_vad_t;

void muse_wake_vad_reset(muse_wake_vad_t *v);
muse_wake_vad_result_t muse_wake_vad_feed(muse_wake_vad_t *v, float dbfs, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
