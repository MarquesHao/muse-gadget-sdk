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

#include "muse_follow_core.h"

/*
 * Scenario driver for the follow-up window's pure decisions
 * (muse_follow_core.c, 1123v), driven the way record_followup()
 * drives them: the wake VAD first, then the window core with the
 * VAD's fresh state, one 20 ms chunk at a time. The expectations
 * are the contract in muse_follow_core.h, worked by hand:
 *
 * * a press outranks everything, including a sentence that ended
 *   on the same chunk — the press is how the owner leaves;
 * * a finished sentence outranks the window running out;
 * * once speech has started the window no longer applies — a
 *   sentence that crosses the window's end is not cut;
 * * in a quiet room the VAD's 5 s patience cycles inside a
 *   longer window, and the window itself ends the wait.
 */

static int s_failures;

static void expect_follow(const char *case_name, muse_follow_result_t got, muse_follow_result_t want)
{
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %d, want %d\n", case_name, (int)got, (int)want);
        s_failures++;
    }
}

/* One combined tick, exactly as record_followup() makes it. */
static muse_follow_result_t tick(muse_follow_t *f, muse_wake_vad_t *v, float dbfs,
                                 bool pressed, uint32_t now_ms)
{
    muse_wake_vad_result_t vr = muse_wake_vad_feed(v, dbfs, now_ms);
    return muse_follow_feed(f, vr, v->speech, pressed, now_ms);
}

/* Feed quiet (or loud) chunks from from_ms to to_ms inclusive;
 * returns the last result. */
static muse_follow_result_t feed(muse_follow_t *f, muse_wake_vad_t *v, float dbfs,
                                 uint32_t from_ms, uint32_t to_ms)
{
    muse_follow_result_t r = MUSE_FOLLOW_MORE;
    for (uint32_t t = from_ms; t <= to_ms; t += 20) {
        r = tick(f, v, dbfs, false, t);
    }
    return r;
}

static void precedence_cases(void)
{
    muse_follow_t f;

    /* An unopened window decides nothing — not even a press. */
    muse_follow_t cold = { 0 };
    expect_follow("unopened press", muse_follow_feed(&cold, MUSE_WAKE_VAD_MORE, false, true, 0),
                  MUSE_FOLLOW_MORE);
    expect_follow("unopened speech done",
                  muse_follow_feed(&cold, MUSE_WAKE_VAD_DONE_SPEECH, true, false, 0),
                  MUSE_FOLLOW_MORE);

    muse_follow_reset(&f, 10000, 0);
    expect_follow("cycle before window",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_DONE_NOSPEECH, false, false, 4999),
                  MUSE_FOLLOW_CYCLE);
    expect_follow("expired beats cycle",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_DONE_NOSPEECH, false, false, 10000),
                  MUSE_FOLLOW_EXPIRED);
    expect_follow("send beats expiry",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_DONE_SPEECH, true, false, 10000),
                  MUSE_FOLLOW_SEND);
    expect_follow("press beats send",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_DONE_SPEECH, true, true, 10000),
                  MUSE_FOLLOW_DISCARDED);
    expect_follow("speech holds past window",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_MORE, true, false, 99999),
                  MUSE_FOLLOW_MORE);
    expect_follow("quiet inside window",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_MORE, false, false, 9999),
                  MUSE_FOLLOW_MORE);
    expect_follow("quiet at window end",
                  muse_follow_feed(&f, MUSE_WAKE_VAD_MORE, false, false, 10000),
                  MUSE_FOLLOW_EXPIRED);
}

static void quiet_room_cases(void)
{
    muse_follow_t f;
    muse_wake_vad_t v;

    /* A 10 s window over a quiet room: the VAD cycles at 5 s
     * (the caller resets it, as record_followup does), and the
     * window itself expires at 10 s. */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    expect_follow("quiet until 4.98s", feed(&f, &v, -90.0f, 0, 4980), MUSE_FOLLOW_MORE);
    expect_follow("cycle at 5s", tick(&f, &v, -90.0f, false, 5000), MUSE_FOLLOW_CYCLE);
    muse_wake_vad_reset(&v);
    expect_follow("quiet until 9.98s", feed(&f, &v, -90.0f, 5020, 9980), MUSE_FOLLOW_MORE);
    expect_follow("expired at 10s", tick(&f, &v, -90.0f, false, 10000), MUSE_FOLLOW_EXPIRED);

    /* A window shorter than the VAD's patience never cycles. */
    muse_follow_reset(&f, 3000, 0);
    muse_wake_vad_reset(&v);
    expect_follow("short window quiet", feed(&f, &v, -90.0f, 0, 2980), MUSE_FOLLOW_MORE);
    expect_follow("short window expired", tick(&f, &v, -90.0f, false, 3000), MUSE_FOLLOW_EXPIRED);
}

static void speech_cases(void)
{
    muse_follow_t f;
    muse_wake_vad_t v;

    /* Speech at 2 s for a second, then quiet: SEND 1.2 s after
     * the last loud chunk (fed at 2980, so at 4180). */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    feed(&f, &v, -90.0f, 0, 1980);
    expect_follow("speech more", feed(&f, &v, -25.0f, 2000, 2980), MUSE_FOLLOW_MORE);
    expect_follow("tail more", feed(&f, &v, -90.0f, 3000, 4160), MUSE_FOLLOW_MORE);
    expect_follow("send on quiet", tick(&f, &v, -90.0f, false, 4180), MUSE_FOLLOW_SEND);

    /* A sentence that starts before the window ends and crosses
     * it is never cut: MORE throughout, SEND on its own quiet. */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    feed(&f, &v, -90.0f, 0, 7980);
    expect_follow("crossing speech", feed(&f, &v, -25.0f, 8000, 10980), MUSE_FOLLOW_MORE);
    expect_follow("crossing tail", feed(&f, &v, -90.0f, 11000, 12160), MUSE_FOLLOW_MORE);
    expect_follow("crossing send", tick(&f, &v, -90.0f, false, 12180), MUSE_FOLLOW_SEND);

    /* A sentence ending exactly as the window runs out still
     * sends: the last loud chunk is at 8800, so DONE_SPEECH
     * lands at 10000, on the window's own end. */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    feed(&f, &v, -90.0f, 0, 7980);
    feed(&f, &v, -25.0f, 8000, 8800);
    expect_follow("boundary tail", feed(&f, &v, -90.0f, 8820, 9980), MUSE_FOLLOW_MORE);
    expect_follow("boundary send", tick(&f, &v, -90.0f, false, 10000), MUSE_FOLLOW_SEND);
}

static void press_cases(void)
{
    muse_follow_t f;
    muse_wake_vad_t v;

    /* A press while still waiting: the take is discarded. */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    feed(&f, &v, -90.0f, 0, 2980);
    expect_follow("press waiting", tick(&f, &v, -90.0f, true, 3000), MUSE_FOLLOW_DISCARDED);

    /* A press mid-sentence discards too — it never becomes a
     * release-to-send inside the window. */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    feed(&f, &v, -90.0f, 0, 1980);
    feed(&f, &v, -25.0f, 2000, 2480);
    expect_follow("press mid-speech", tick(&f, &v, -25.0f, true, 2500), MUSE_FOLLOW_DISCARDED);

    /* A press on the very chunk the sentence ends: discarded,
     * not sent. */
    muse_follow_reset(&f, 10000, 0);
    muse_wake_vad_reset(&v);
    feed(&f, &v, -90.0f, 0, 1980);
    feed(&f, &v, -25.0f, 2000, 2980);
    feed(&f, &v, -90.0f, 3000, 4160);
    expect_follow("press at sentence end", tick(&f, &v, -90.0f, true, 4180), MUSE_FOLLOW_DISCARDED);
}

static void expect_text(const char *text, muse_follow_text_t want)
{
    muse_follow_text_t got = muse_follow_text_verdict(text);
    if (got != want) {
        fprintf(stderr, "FAIL text \"%s\": got %d, want %d\n", text, (int)got, (int)want);
        s_failures++;
    }
}

static void text_cases(void)
{
    /* Nothing in the take: blank, punctuation only, fillers
     * only — none of it may go out as a turn. */
    expect_text("", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("   ", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("。", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("……", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("嗯", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("嗯嗯", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("嗯，啊。", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("啊？", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("嗯？", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("哦哦哦", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("哈", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("___", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("`~", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("【】", MUSE_FOLLOW_TEXT_EMPTY);
    expect_text("《》「」", MUSE_FOLLOW_TEXT_EMPTY);
    /* A take of nothing but fillers is empty at any length:
     * the length cap bounds the closing match, not emptiness. */
    expect_text("嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯嗯",
                MUSE_FOLLOW_TEXT_EMPTY);

    /* The owner's closings, whole-take, with the tails and
     * breaths real speech adds. */
    expect_text("关闭", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("关掉", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("关掉。", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("关上", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("结束", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("结束了", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("就这样", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("就这样吧", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("就这样吧。", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("嗯，就这样", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("不用了", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("不用了，谢谢", MUSE_FOLLOW_TEXT_SEND);   /* 谢谢 is content */
    expect_text("没事了", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("没事", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("没事了啊", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("再见", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("再见！", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("拜拜", MUSE_FOLLOW_TEXT_CLOSE);
    expect_text("拜拜了", MUSE_FOLLOW_TEXT_CLOSE);

    /* Sentences about closing are not closings: they send. */
    expect_text("结束了？", MUSE_FOLLOW_TEXT_SEND);   /* a question, not a closing */
    expect_text("就这样？", MUSE_FOLLOW_TEXT_SEND);
    expect_text("关闭？", MUSE_FOLLOW_TEXT_SEND);
    expect_text("不要关闭", MUSE_FOLLOW_TEXT_SEND);
    expect_text("先别关闭", MUSE_FOLLOW_TEXT_SEND);
    expect_text("关闭那个文件", MUSE_FOLLOW_TEXT_SEND);
    expect_text("关闭了灯", MUSE_FOLLOW_TEXT_SEND);
    expect_text("结束了吗", MUSE_FOLLOW_TEXT_SEND);
    expect_text("结束会议", MUSE_FOLLOW_TEXT_SEND);
    expect_text("就这样走了", MUSE_FOLLOW_TEXT_SEND);
    expect_text("没事了就好", MUSE_FOLLOW_TEXT_SEND);
    expect_text("再见，明天见", MUSE_FOLLOW_TEXT_SEND);
    expect_text("拜拜，路上小心", MUSE_FOLLOW_TEXT_SEND);

    /* Ordinary turns send, including near-misses. */
    expect_text("关灯", MUSE_FOLLOW_TEXT_SEND);
    expect_text("关", MUSE_FOLLOW_TEXT_SEND);
    expect_text("这样", MUSE_FOLLOW_TEXT_SEND);
    expect_text("不用谢", MUSE_FOLLOW_TEXT_SEND);
    expect_text("没事吧", MUSE_FOLLOW_TEXT_CLOSE);   /* 吧 is the closer's own tail:
                                                      * as a whole window take this is
                                                      * "it's fine, we're done", and
                                                      * sending it would draw a reply
                                                      * that reopens the window */
    expect_text("今天天气怎么样", MUSE_FOLLOW_TEXT_SEND);
    expect_text("嗯，今天天气怎么样", MUSE_FOLLOW_TEXT_SEND);
    /* Longer than the closing cap, with a closer inside: a turn. */
    expect_text("请把关闭文件这件事先放一放我们明天开会的时候再仔细讨论一下",
                MUSE_FOLLOW_TEXT_SEND);
    /* Overlong UTF-8 is bytes, not the character it apes:
     * C0 A0 would decode to a space, F0 85 97 AF to an
     * overlong 嗯 — both must read as content, never as gap
     * or filler. A raw 0xa0 byte is not the U+00A0 space
     * either; only the encoded form (C2 A0) is a gap. */
    expect_text("\xc0\xa0", MUSE_FOLLOW_TEXT_SEND);
    expect_text("\xf0\x85\x97\xaf", MUSE_FOLLOW_TEXT_SEND);
    expect_text("\xa0", MUSE_FOLLOW_TEXT_SEND);
    expect_text("关闭\xa0", MUSE_FOLLOW_TEXT_SEND);
    expect_text("关闭\xc2\xa0", MUSE_FOLLOW_TEXT_CLOSE);
}

static void expect_token(const char *text, bool want)
{
    bool got = muse_follow_reply_is_close_token(text);
    if (got != want) {
        fprintf(stderr, "FAIL token \"%s\": got %d, want %d\n",
                text ? text : "(null)", (int)got, (int)want);
        s_failures++;
    }
}

static void token_cases(void)
{
    /* The sentence itself, as the main chat sends it, and in
     * the shapes spacing and punctuation give it: whitespace
     * and punctuation of either script are not content. */
    expect_token("好的，收到，结束通话。", true);
    expect_token("好的收到结束通话", true);
    expect_token("好的，收到，结束通话", true);
    expect_token("好的, 收到, 结束通话.", true);
    expect_token(" 好的 ， 收到 ， 结束通话 。 ", true);
    expect_token("好的，收到，结束通话！", true);
    expect_token("好的、收到、结束通话。", true);
    expect_token("好的，收到，结束通话？", true);

    /* Anything more, less, or around it is an ordinary reply
     * and opens the window as usual. Fillers count as words
     * here: this is a fixed protocol sentence, not a closing
     * the owner speaks. */
    expect_token("好的，收到，结束通话。辛苦了", false);
    expect_token("他说：好的，收到，结束通话。", false);
    expect_token("好的，收到，结束通话了", false);
    expect_token("好的，收到，结束通话吧", false);
    expect_token("好的，收到", false);
    expect_token("结束通话", false);
    expect_token("好的，收到，结束通", false);
    expect_token("好的，收到，结束通话话", false);
    expect_token("收到，结束通话", false);
    expect_token("好的，结束通话", false);
    expect_token("", false);
    expect_token("。", false);
    expect_token("嗯", false);
    expect_token("好的", false);
    expect_token(NULL, false);
    /* A raw 0xa0 byte is not the U+00A0 space: it is content,
     * and content breaks the match. */
    expect_token("好的收到结束通话\xa0", false);
    expect_token("好的\xa0收到结束通话", false);
}

int main(void)
{
    precedence_cases();
    quiet_room_cases();
    speech_cases();
    press_cases();
    text_cases();
    token_cases();
    if (s_failures) {
        fprintf(stderr, "muse_follow harness: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("muse_follow harness: all cases passed\n");
    return 0;
}
