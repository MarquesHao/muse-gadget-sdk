/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include "muse_follow_core.h"

#include <stddef.h>

void muse_follow_reset(muse_follow_t *f, uint32_t window_ms, uint32_t now_ms)
{
    f->window_ms = window_ms;
    f->start_ms = now_ms;
    f->started = true;
}

muse_follow_result_t muse_follow_feed(muse_follow_t *f, muse_wake_vad_result_t vr,
                                      bool vad_speech, bool pressed, uint32_t now_ms)
{
    if (!f->started) {
        return MUSE_FOLLOW_MORE;   /* an unopened window decides nothing */
    }
    if (pressed) {
        return MUSE_FOLLOW_DISCARDED;
    }
    if (vr == MUSE_WAKE_VAD_DONE_SPEECH) {
        return MUSE_FOLLOW_SEND;
    }
    if (vad_speech) {
        return MUSE_FOLLOW_MORE;   /* mid-sentence: the window no longer applies */
    }
    if (now_ms - f->start_ms >= f->window_ms) {
        return MUSE_FOLLOW_EXPIRED;
    }
    if (vr == MUSE_WAKE_VAD_DONE_NOSPEECH) {
        /* The VAD's silence patience (5 s) ran out before the
         * window did: cycle it and keep waiting. */
        return MUSE_FOLLOW_CYCLE;
    }
    return MUSE_FOLLOW_MORE;
}

/* ---- A take's words (1123y) ---- */

/* An invalid byte's stand-in: above every real codepoint,
 * so it can never alias a gap (a raw 0xa0 byte is not the
 * U+00A0 space) or a filler — it reads as plain content. */
#define FOLLOW_INVALID_CP(b) (0x110000u + (uint32_t)(b))

/* One UTF-8 codepoint from `s`: its value in *cp, its byte
 * length returned. Invalid bytes (bad lead, bad continuation,
 * overlong forms) degrade to FOLLOW_INVALID_CP, length 1,
 * so hostile text degrades to ordinary content, never to a
 * closing and never to a gap. */
static size_t follow_utf8_next(const char *s, uint32_t *cp)
{
    const uint8_t *u = (const uint8_t *)s;
    if (u[0] < 0x80) {
        *cp = u[0];
        return 1;
    }
    int extra;
    uint32_t v;
    if ((u[0] & 0xe0) == 0xc0) {
        extra = 1;
        v = u[0] & 0x1f;
    } else if ((u[0] & 0xf0) == 0xe0) {
        extra = 2;
        v = u[0] & 0x0f;
    } else if ((u[0] & 0xf8) == 0xf0) {
        extra = 3;
        v = u[0] & 0x07;
    } else {
        *cp = FOLLOW_INVALID_CP(u[0]);
        return 1;
    }
    for (int i = 1; i <= extra; i++) {
        if ((u[i] & 0xc0) != 0x80) {
            *cp = FOLLOW_INVALID_CP(u[0]);
            return 1;
        }
        v = (v << 6) | (u[i] & 0x3f);
    }
    /* Overlong forms (a space written in two bytes, an "嗯"
     * in four) are not valid UTF-8 either. */
    if ((extra == 1 && v < 0x80) || (extra == 2 && v < 0x800) ||
        (extra == 3 && v < 0x10000) || v > 0x10ffff) {
        *cp = FOLLOW_INVALID_CP(u[0]);
        return 1;
    }
    *cp = v;
    return (size_t)extra + 1;
}

/* Gaps carry no content: whitespace and punctuation of either
 * script (a transcription of silence is often just "。"). */
static bool follow_is_gap(uint32_t cp)
{
    if (cp <= 0x20 || cp == 0xa0 || cp == 0x3000) {
        return true;   /* ASCII controls and space, NBSP, ideographic space */
    }
    if (cp < 0x80) {
        /* The remaining ASCII printables that are punctuation
         * (the full set: !-/ :-@ [-` {-~). */
        return (cp >= 0x21 && cp <= 0x2f) || (cp >= 0x3a && cp <= 0x40) ||
               (cp >= 0x5b && cp <= 0x60) || (cp >= 0x7b && cp <= 0x7e);
    }
    switch (cp) {
    case 0x00b7:   /* · */
    case 0x2013:   /* – */
    case 0x2014:   /* — */
    case 0x2018:   /* ' */
    case 0x2019:   /* ' */
    case 0x201c:   /* " */
    case 0x201d:   /* " */
    case 0x2026:   /* … */
    case 0x3001:   /* 、 */
    case 0x3002:   /* 。 */
    case 0x3008:   /* 〈 */
    case 0x3009:   /* 〉 */
    case 0x300a:   /* 《 */
    case 0x300b:   /* 》 */
    case 0x300c:   /* 「 */
    case 0x300d:   /* 」 */
    case 0x300e:   /* 『 */
    case 0x300f:   /* 』 */
    case 0x3010:   /* 【 */
    case 0x3011:   /* 】 */
    case 0x3014:   /* 〔 */
    case 0x3015:   /* 〕 */
    case 0xff01:   /* ！ */
    case 0xff08:   /* （ */
    case 0xff09:   /* ） */
    case 0xff0c:   /* ， */
    case 0xff0e:   /* ． */
    case 0xff1a:   /* ： */
    case 0xff1b:   /* ； */
    case 0xff1f:   /* ？ */
    case 0xff3b:   /* ［ */
    case 0xff3d:   /* ］ */
    case 0xff5b:   /* ｛ */
    case 0xff5d:   /* ｝ */
    case 0xff5e:   /* ～ */
        return true;
    default:
        return false;
    }
}

/* Sounds and particles that say nothing on their own: a take
 * made only of these is empty, and after a closing phrase they
 * are a tail, not content ("就这样吧", "没事了啊"). */
static bool follow_is_filler(uint32_t cp)
{
    switch (cp) {
    case 0x55ef:   /* 嗯 */
    case 0x554a:   /* 啊 */
    case 0x54e6:   /* 哦 */
    case 0x5443:   /* 呃 */
    case 0x5514:   /* 唔 */
    case 0x54c8:   /* 哈 */
    case 0x5475:   /* 呵 */
    case 0x8bf6:   /* 诶 */
    case 0x54ce:   /* 哎 */
    case 0x5440:   /* 呀 */
    case 0x5509:   /* 唉 */
    case 0x563f:   /* 嘿 */
    case 0x6b38:   /* 欸 */
    case 0x5582:   /* 喂 */
    case 0x5427:   /* 吧 */
    case 0x4e86:   /* 了 */
    case 0x5566:   /* 啦 */
    case 0x5462:   /* 呢 */
    case 0x561b:   /* 嘛 */
        return true;
    default:
        return false;
    }
}

/* The closings, whole-take only (see the header). One line per
 * phrase: adding a word the owner teaches is adding a line. */
static const char *const FOLLOW_CLOSERS[] = {
    "关闭",
    "关掉",
    "关上",
    "结束",
    "就这样",
    "不用了",
    "没事了",
    "没事",
    "再见",
    "拜拜",
};

/* A closing phrase longer than this cannot be a whole take's
 * core; a longer take is content by construction. */
#define FOLLOW_TEXT_MAX 24

muse_follow_text_t muse_follow_text_verdict(const char *text)
{
    if (!text) {
        return MUSE_FOLLOW_TEXT_EMPTY;
    }
    uint32_t cps[FOLLOW_TEXT_MAX];
    size_t n = 0;
    bool any = false, all_filler = true, overflow = false;
    bool question = false;   /* the take was heard as a question ("结束了？") */
    for (const char *p = text; *p;) {
        uint32_t cp;
        p += follow_utf8_next(p, &cp);
        if (cp == '?' || cp == 0xff1f) {
            question = true;
        }
        if (follow_is_gap(cp)) {
            continue;
        }
        any = true;
        if (!follow_is_filler(cp)) {
            all_filler = false;
        }
        if (n < FOLLOW_TEXT_MAX) {
            cps[n++] = cp;
        } else {
            overflow = true;
        }
    }
    if (!any || all_filler) {
        /* Any length: a take of nothing but fillers is empty,
         * however long the noise ran. */
        return MUSE_FOLLOW_TEXT_EMPTY;
    }
    if (overflow) {
        /* The cap bounds the closing match only: a take with
         * more real content than a closing can hold is a turn. */
        return MUSE_FOLLOW_TEXT_SEND;
    }
    /* Leading fillers are a breath before the words, not part
     * of them ("嗯，就这样"). all_filler is already handled, so
     * something non-filler remains. */
    size_t i = 0;
    while (i < n && follow_is_filler(cps[i])) {
        i++;
    }
    for (size_t k = 0; k < sizeof(FOLLOW_CLOSERS) / sizeof(FOLLOW_CLOSERS[0]); k++) {
        uint32_t want[FOLLOW_TEXT_MAX];
        size_t wn = 0;
        for (const char *p = FOLLOW_CLOSERS[k]; *p;) {
            uint32_t cp;
            p += follow_utf8_next(p, &cp);
            want[wn++] = cp;
        }
        if (i + wn > n) {
            continue;
        }
        size_t j = 0;
        while (j < wn && cps[i + j] == want[j]) {
            j++;
        }
        if (j < wn) {
            continue;
        }
        /* The phrase matched: what follows may only be filler
         * ("就这样吧"); anything else makes it an ordinary
         * sentence about closing, not a closing. A question
         * mark anywhere vetoes the closing outright: "结束了？"
         * asks whether it is over — the same reason "吗" is
         * not a filler — while a question that is only fillers
         * ("啊？") was already called empty above. */
        bool tail = true;
        for (size_t t = i + wn; t < n; t++) {
            if (!follow_is_filler(cps[t])) {
                tail = false;
                break;
            }
        }
        if (tail && !question) {
            return MUSE_FOLLOW_TEXT_CLOSE;
        }
    }
    return MUSE_FOLLOW_TEXT_SEND;
}

const char *muse_follow_text_name(muse_follow_text_t v)
{
    switch (v) {
    case MUSE_FOLLOW_TEXT_EMPTY:
        return "empty";
    case MUSE_FOLLOW_TEXT_CLOSE:
        return "closing phrase";
    default:
        return "send";
    }
}

/* ---- The reply's words (1123y fixup 3) ---- */

/* The main chat's whole answer to a note that carried
 * nothing (see the header): the conversation is over. */
static const char FOLLOW_REPLY_CLOSE[] = "好的收到结束通话";

bool muse_follow_reply_is_close_token(const char *text)
{
    if (!text) {
        return false;
    }
    uint32_t want[16];
    size_t wn = 0;
    for (const char *p = FOLLOW_REPLY_CLOSE; *p;) {
        uint32_t cp;
        p += follow_utf8_next(p, &cp);
        want[wn++] = cp;
    }
    size_t n = 0;
    for (const char *p = text; *p;) {
        uint32_t cp;
        p += follow_utf8_next(p, &cp);
        if (follow_is_gap(cp)) {
            continue;
        }
        if (n >= wn || cp != want[n]) {
            /* A word more, or a different word: an
             * ordinary reply, however close it reads. */
            return false;
        }
        n++;
    }
    return n == wn;
}
