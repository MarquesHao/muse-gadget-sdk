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

#include "muse_wake_core.h"   /* muse_wake_vad_result_t: the window endpoints on it */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The follow-up window (1123v, Hugh, 2026-11-28): the pure
 * decisions of the window that opens after a voice turn's reply
 * has played, with no IDF in them so the host harness can work
 * them for real (tests/muse_follow_harness.c). The voice task's
 * window turn is muse_voice.c; the endpointing VAD is the wake
 * turn's own (muse_wake_core), shared unchanged.
 *
 * The owner's ask, in his words' shape: a conversation should
 * keep going — after a reply, just speak again, no fresh press —
 * and a take that went wrong must be stoppable. So the window
 * waits hands-free for the next sentence, ends it on quiet like
 * a wake turn, and treats a press at any point as "throw this
 * away and close the window" (the session-side cancel chain is
 * what stops a reply already playing; that part is not here).
 *
 * The window's length bounds only the wait for speech to begin:
 * the wake VAD gives up on a silent room after
 * MUSE_WAKE_VAD_NOSPEECH_MS (5 s), which a longer window must
 * outlast — the core answers CYCLE there, the caller resets the
 * VAD and the wait continues. Once speech has begun, the window
 * no longer applies: the sentence ends on the VAD's silence (or
 * the voice path's own cap, which stays with the voice path).
 */

typedef enum {
    MUSE_FOLLOW_MORE = 0,   /* keep capturing */
    MUSE_FOLLOW_CYCLE,      /* silence outlasted the VAD, not the window: reset the VAD, keep waiting */
    MUSE_FOLLOW_SEND,       /* speech heard, then quiet: send the take */
    MUSE_FOLLOW_EXPIRED,    /* the window ran out with nobody speaking: send nothing */
    MUSE_FOLLOW_DISCARDED,  /* a press: throw the take away, close the window */
} muse_follow_result_t;

typedef struct {
    uint32_t window_ms;   /* how long the window waits for speech to begin */
    uint32_t start_ms;    /* when the window opened */
    bool started;         /* reset has run */
} muse_follow_t;

/* Opens a window of `window_ms` at `now_ms`. The struct must be
 * zero-initialized before its first reset, like the wake core's. */
void muse_follow_reset(muse_follow_t *f, uint32_t window_ms, uint32_t now_ms);

/* Feed one captured chunk's facts: the wake VAD's verdict for
 * the chunk (the caller feeds the VAD first), whether the VAD
 * has heard speech in this take so far, and whether a press
 * landed on this chunk. A press outranks everything — even a
 * sentence that ended on this very chunk is discarded, because
 * the press is the owner's verdict on the take. A finished
 * sentence (vr == MUSE_WAKE_VAD_DONE_SPEECH) outranks the
 * window's expiry: the window bounds the wait for speech, not
 * speech itself. */
muse_follow_result_t muse_follow_feed(muse_follow_t *f, muse_wake_vad_result_t vr,
                                      bool vad_speech, bool pressed, uint32_t now_ms);

/*
 * What a follow-up take's transcript means for the window
 * (1123y, Hugh, 2026-11-30). The window's VAD decides a take
 * was spoken; only its words can say the conversation is over,
 * and the owner named the two endings: a take with nothing in
 * it (silence the VAD mistook, or a bare "嗯") must not go out
 * as a turn, and a take that is itself a closing — "就这样",
 * "关闭", "不用了" — must close the window instead of being
 * sent (sent, it would draw a "好的" reply, and the reply
 * would open the window again). The verdict is whole-take
 * only: a closing phrase matches when, past any leading
 * fillers, it is the whole take plus at most trailing filler
 * particles — "不要关闭", "关闭那个文件" and "结束了吗"
 * are ordinary turns and SEND. A question mark anywhere in
 * the take vetoes the closing ("结束了？" asks, it does not
 * close), though a take of only fillers and a question mark
 * is still empty. Whitespace and punctuation (either
 * script's) never count as content. The phrase list is
 * deliberately small and Chinese-only: this gadget's
 * transcription is Chinese, and a missed closer costs one
 * extra window, while a false one eats a real sentence.
 */
typedef enum {
    MUSE_FOLLOW_TEXT_SEND = 0,   /* ordinary content: send the take as the next turn */
    MUSE_FOLLOW_TEXT_EMPTY,      /* nothing a reply could answer: blank, or fillers only */
    MUSE_FOLLOW_TEXT_CLOSE,      /* the whole take is a closing: end the conversation */
} muse_follow_text_t;

muse_follow_text_t muse_follow_text_verdict(const char *text);

/* "send" / "empty" / "closing phrase", for log and console lines. */
const char *muse_follow_text_name(muse_follow_text_t v);

/*
 * The reply-side ending (1123y fixup 3, Hugh, 2026-12-01).
 * The verdict above judges what the owner SAID; this judges
 * what Muse ANSWERED. When a follow-up take's transcription
 * fails outright (the STT endpoint times out, say), the
 * device has no words to judge: the take falls back to a
 * voice note, as it must — a real sentence must not be lost
 * to an endpoint's hiccup — and any reply at all would open
 * the window again. So the VM side judges instead: a note
 * its own transcription finds empty or pure noise is
 * answered with exactly one sentence — 「好的，收到，结束
 * 通话。」 — and a reply that is that sentence, whole and
 * nothing else, ends the conversation: it plays as any
 * reply plays (it is spoken TO the gadget, the sign-off),
 * and then no window opens. The match is the verdict's
 * normalization — whitespace and punctuation of either
 * script are not content — over the whole reply: the
 * sentence inside a longer reply, half of it, or a word
 * more or less is an ordinary reply and the window opens
 * as usual. Fillers are NOT stripped here: they are
 * breath around the owner's own closings, but this is a
 * fixed protocol sentence, and 「…通话了」 is not it.
 */
bool muse_follow_reply_is_close_token(const char *text);

#ifdef __cplusplus
}
#endif
