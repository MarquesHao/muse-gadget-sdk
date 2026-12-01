/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include "muse_wake_core.h"

#include <string.h>

const char MUSE_WAKE_JUDGE_MESSAGE[] =
    "这段语音是唤醒词触发后自动录下的，未必是在对你说话。"
    "若它是在向本设备提问或下指令，请正常回答；若不是（在跟别人说话、"
    "环境声、自言自语或听不清），请只回复 <<NO_WAKE>> 这一个标记，"
    "不要有任何其他文字。"
    "还要特别注意：若录音里只有唤醒词本身（例如只说了「嗨，Muse」），"
    "后面没有任何问题或要办的事，那不算向本设备下指令，"
    "同样请只回复 <<NO_WAKE>>。";

bool muse_wake_text_is_sentinel(const char *text)
{
    if (!text) {
        return false;
    }
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    size_t n = strlen(text);
    while (n && (text[n - 1] == ' ' || text[n - 1] == '\t' ||
                 text[n - 1] == '\r' || text[n - 1] == '\n')) {
        n--;
    }
    return strlen(MUSE_WAKE_SENTINEL) == n &&
           strncmp(text, MUSE_WAKE_SENTINEL, n) == 0;
}

bool muse_wake_gate_open(const muse_wake_gate_in_t *in, const char **why)
{
    const char *w = "idle-awake";
    bool open = true;
    if (!in->wake_on) {
        w = "off";
        open = false;
    } else if (in->on_battery) {
        w = "battery";
        open = false;
    } else if (in->recording) {
        w = "recording";
        open = false;
    } else if (in->in_call) {
        w = "call";
        open = false;
    } else if (!in->talk_mode) {
        w = "gadget-mode";
        open = false;
    } else if (in->standby) {
        w = "standby";
        open = true;
    } else if (in->asleep) {
        w = "asleep";
        open = false;
    } else if (!in->voice_idle) {
        w = "voice-busy";
        open = false;
    }
    if (why) {
        *why = w;
    }
    return open;
}

void muse_wake_det_reset(muse_wake_det_t *d)
{
    bool raised_once = d->raised_once;
    uint32_t last_raise_ms = d->last_raise_ms;
    memset(d, 0, sizeof(*d));
    /* Latched "in an event": a stream-start artifact reads as a
     * high score that was never preceded by a dip, and it must
     * decay through a below-cutoff reading like any event. */
    d->in_event = true;
    /* The refractory survives the reset (see the header): it is
     * the detector's memory of its last trigger, not the
     * session's. */
    d->raised_once = raised_once;
    d->last_raise_ms = last_raise_ms;
}

bool muse_wake_det_observe(muse_wake_det_t *d, float prob, float cutoff,
                           uint32_t session_age_ms, uint32_t now_ms)
{
    if (prob < cutoff) {
        d->saw_below = true;
        d->in_event = false;
        return false;
    }
    if (d->in_event) {
        return false;
    }
    /* A fresh edge — but the latch is taken either way, so a
     * score that merely stays high can never raise late. */
    d->in_event = true;
    if (session_age_ms < MUSE_WAKE_WARMUP_MS || !d->saw_below) {
        return false;
    }
    if (d->raised_once && now_ms - d->last_raise_ms < MUSE_WAKE_REFRACTORY_MS) {
        return false;
    }
    d->raised_once = true;
    d->last_raise_ms = now_ms;
    return true;
}

void muse_wake_vad_reset(muse_wake_vad_t *v)
{
    memset(v, 0, sizeof(*v));
}

static float vad_speech_threshold(float floor_dbfs)
{
    float t = floor_dbfs + MUSE_WAKE_VAD_FLOOR_SPEECH_DB;
    if (t < MUSE_WAKE_VAD_SPEECH_MIN_DBFS) {
        t = MUSE_WAKE_VAD_SPEECH_MIN_DBFS;
    }
    if (t > MUSE_WAKE_VAD_SPEECH_MAX_DBFS) {
        t = MUSE_WAKE_VAD_SPEECH_MAX_DBFS;
    }
    return t;
}

muse_wake_vad_result_t muse_wake_vad_feed(muse_wake_vad_t *v, float dbfs, uint32_t now_ms)
{
    if (!v->started) {
        v->started = true;
        v->start_ms = now_ms;
        v->last_speech_ms = now_ms;
    }
    /* The floor follows the room down instantly and leaks up
     * slowly (at most 0.01 dB per 20 ms chunk) — but only
     * outside speech and only after the seed window: while a
     * sentence is in progress the bar it is measured against
     * must not move, and a turn that starts mid-sentence gets
     * its first 250 ms as a pure min-tracking window. */
    if (!v->floor_valid) {
        v->floor_dbfs = dbfs;
        v->floor_valid = true;
    } else if (dbfs < v->floor_dbfs) {
        v->floor_dbfs = dbfs;
    } else if (dbfs > v->floor_dbfs && !v->speech &&
               now_ms - v->start_ms >= MUSE_WAKE_VAD_SEED_MS) {
        float step = (dbfs - v->floor_dbfs) * 0.004f;
        v->floor_dbfs += step > 0.01f ? 0.01f : step;
    }
    /* Strictly over the line: a level exactly at the threshold
     * is not speech (the fixed-line VAD's original contract —
     * it also keeps a room holding exactly the clamped -30
     * from reading as one endless sentence). */
    if (dbfs > vad_speech_threshold(v->floor_dbfs)) {
        if (!v->loud_run) {
            v->loud_run = true;
            v->loud_count = 1;
        } else if (v->loud_count < 2) {
            v->loud_count++;
        }
        if (v->speech) {
            v->last_speech_ms = now_ms;
        } else if (v->loud_count >= 2) {
            /* Two chunks in: a beginning, not a pop. Counted,
             * not timed — chunk arrivals jitter under 20 ms,
             * and a timed debounce eats real two-chunk sounds
             * that land 19 ms apart. */
            v->speech = true;
            v->last_speech_ms = now_ms;
        }
    } else {
        v->loud_run = false;
        v->loud_count = 0;
    }
    if (v->speech) {
        if (now_ms - v->last_speech_ms >= MUSE_WAKE_VAD_SILENCE_MS) {
            return MUSE_WAKE_VAD_DONE_SPEECH;
        }
    } else if (now_ms - v->start_ms >= MUSE_WAKE_VAD_NOSPEECH_MS) {
        return MUSE_WAKE_VAD_DONE_NOSPEECH;
    }
    return MUSE_WAKE_VAD_MORE;
}
