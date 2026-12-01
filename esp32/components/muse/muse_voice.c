/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_voice.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "muse_adpcm.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_input.h"
#include "muse_lang.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#if CONFIG_MUSE_WAKE
#include "muse_wake.h"
#endif
#include "muse_wake_core.h"   /* the judge sentinel: hatch_reply_impl judges by it in every build */
#include "muse_follow_core.h"   /* the follow-up window's decisions (1123v) */
#include "muse_wifi.h"
#if CONFIG_MUSE_REALTIME_VOICE
#include "muse_voice_call.h"
#include "muse_voice_call_core.h"
#endif

static const char *TAG = "muse_voice";

#define MAX_SECS 15
#define TAIL_FRAMES (MUSE_AUDIO_RATE * 12 / 100)   /* capture lag + poll interval, stops before the release click */
#define MAX_FRAMES (MUSE_AUDIO_RATE * MAX_SECS)
#define NOTE_MIN_HOLD_US 600000
#define CALL_TAP_US 300000   /* tap-to-call keeps its tap length, as a waking PTT tap */
#define CHUNK_US (MUSE_AUDIO_CHUNK * 1000000 / MUSE_AUDIO_RATE)
#define NOTE_MIN_RECORD_FRAMES (MUSE_AUDIO_RATE / 2)   /* duration, not detected speech */
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
#define NOTE_TOGGLE 1   /* a press starts a note and the next press sends it */
#else
#define NOTE_TOGGLE 0
#endif
#if CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_ADV || CONFIG_MUSE_BOARD_AI_PASSPORT
#define PRE_CHUNKS 6                                   /* 120 ms; a 320 ms upload burst stalls on the ADV and C3 */
#else
#define PRE_CHUNKS 16                                  /* 320 ms of audio kept from before the press */
#endif
#define PRE_CAP_CHUNKS (PRE_CHUNKS + NOTE_MIN_HOLD_US / CHUNK_US)
#define SETTLE_CHUNKS 10   /* after Muse makes a sound, 200 ms of capture is its own tail */
#define REST_BACKSTOP_MS 60000

#if CONFIG_MUSE_HATCH
/* A note recorded while Hatch is out of reach is saved in PSRAM, and goes once it's back. */
#define HOLD_NOTES 1
#else
#define HOLD_NOTES 0   /* no PSRAM: a press needs Hatch */
#endif
#define HELD_MAX 4
#define HELD_TRIES 8                            /* then a saved note is dropped */
#define HELD_POLL_MS 5000                       /* resting with notes saved: check for Wi-Fi this often */
#define HELD_KEEP_US (30LL * 60 * 1000000)      /* muse_voice_notes_waiting() */
#define RETRY_MIN_US (15LL * 1000000)
#define RETRY_MAX_US (120LL * 1000000)
#define STALL_US (30LL * 1000000)               /* Hatch took none of a note this long: give up */
#define ACK_WAIT_US (30LL * 1000000)            /* asleep, waiting for the VM to have a note */
#define REPLY_COMPLETE_HOLD_MS 300
#define REPLY_COMPLETE_POLL_MS 10

static QueueHandle_t s_queue;
static uint32_t s_press_input_epoch;
static uint32_t s_press_mark;   /* the press's pending-call mark (muse_input_clear_call_pending) */
static int64_t s_press_us;
static volatile bool s_monitor;
static volatile float s_monitor_db = -100.0f;
static volatile bool s_chirp;
static volatile bool s_loopback;
static volatile int s_raw_capture;   /* seconds requested, 0 = none */
static volatile bool s_mp3test;
static atomic_int s_call_view;
static atomic_bool s_ptt_call;
static atomic_bool s_shutdown;

muse_voice_view_t muse_voice_call_view(void) { return atomic_load(&s_call_view); }
bool muse_voice_in_call(void) { return muse_voice_call_view() != MUSE_VOICE_VIEW_NONE; }
bool muse_voice_ptt_call(void) { return muse_voice_in_call() && atomic_load(&s_ptt_call); }
bool muse_voice_ptt_enabled(void)
{
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
    return !muse_settings_voice_notes();
#else
    return false;
#endif
}

void muse_voice_shutdown(int wait_ms)
{
    /* Input-task callers publish only this signal. The voice task owns the
     * core's capture state and calls end from call_input(), never here. */
    atomic_store(&s_shutdown, true);
    int64_t until = esp_timer_get_time() + (int64_t)wait_ms * 1000;
    while (muse_voice_in_call() && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void muse_voice_cancel_shutdown(void) { atomic_store(&s_shutdown, false); }

const char *muse_voice_call_label(void)
{
    if (!muse_voice_ptt_call()) return NULL;
    switch (muse_voice_call_view()) {
    case MUSE_VOICE_VIEW_CONNECTING: return "CONNECTING";
    case MUSE_VOICE_VIEW_READY: return "HOLD TO TALK";
    case MUSE_VOICE_VIEW_LISTENING: return "LISTENING";
    case MUSE_VOICE_VIEW_THINKING: return "THINKING";
    case MUSE_VOICE_VIEW_WORKING: return "WORKING";
    case MUSE_VOICE_VIEW_SPEAKING: return "SPEAKING";
    case MUSE_VOICE_VIEW_ENDING: return "ENDING CALL";
    default: return NULL;
    }
}

const char *muse_voice_call_hint(void)
{
    if (!muse_voice_ptt_call()) return NULL;
    switch (muse_voice_call_view()) {
    case MUSE_VOICE_VIEW_LISTENING: return "RELEASE";
    case MUSE_VOICE_VIEW_THINKING:
    case MUSE_VOICE_VIEW_SPEAKING: return "HOLD TO\nINTERRUPT";
    case MUSE_VOICE_VIEW_ENDING: return "";
    default: return "HOLD TO\nTALK";
    }
}

/*
 * Pre-roll: while idle the mic keeps running into this ring, so a recording
 * can start a little before the press. People start talking as they press,
 * and the power key reports the press late.
 */
typedef struct {
#if MUSE_LOW_MEM
    muse_adpcm_t start;   /* encoder state before this chunk, to decode it alone */
    uint8_t adpcm[MUSE_AUDIO_CHUNK / 2];
#else
    int16_t pcm[MUSE_AUDIO_CHUNK];
#endif
} pre_chunk_t;

static pre_chunk_t *s_pre;   /* PRE_CAP_CHUNKS: idle pre-roll plus the unsent hold */
static size_t s_pre_next, s_pre_fill;
#if MUSE_LOW_MEM
static muse_adpcm_t s_pre_enc;
#endif
/* PSRAM, not internal RAM: chunk staging the CPU fills and drains;
 * internal headroom is what the chat session's VM-lookup task is
 * created from (see muse_voice_call.cpp, measured 2026-11-15). */
EXT_RAM_BSS_ATTR static int16_t s_chunk[MUSE_AUDIO_CHUNK];
static int s_settle;

/* The gadget mode the voice loop saw last pass, for the mode-switch
 * hint dismissal in voice_task. (Its declaration used to sit inside
 * the meeting block removed in 1123p; the use in voice_task is not
 * meeting code and stays.) */
static int s_last_gmode = -1;

/*
 * The note being recorded (HOLD_NOTES), kept whole in case it can't go now.
 * Streaming, Hatch has had s_sent frames of it.
 */
static int16_t *s_rec;   /* MAX_FRAMES */
static size_t s_rec_n, s_sent;
static bool s_live = true;
static bool s_tried;     /* it went to Hatch */

typedef struct {
    int16_t *pcm;
    size_t frames;
    int64_t at_us;   /* when it was recorded */
    int tries;
} held_note_t;

static int s_held_count;
static volatile bool s_waiting;        /* muse_voice_notes_waiting() */
#if HOLD_NOTES
static held_note_t s_held[HELD_MAX];   /* oldest first */
static int64_t s_next_send_us;
static int64_t s_send_backoff_us = RETRY_MIN_US;
#endif

/* The i-th oldest pre-roll chunk, into out. */
static void pre_get(size_t i, int16_t *out)
{
    const pre_chunk_t *c = &s_pre[(s_pre_next + PRE_CAP_CHUNKS - s_pre_fill + i) % PRE_CAP_CHUNKS];
#if MUSE_LOW_MEM
    muse_adpcm_t dec = c->start;
    muse_adpcm_decode_block(&dec, c->adpcm, MUSE_AUDIO_CHUNK, out);
#else
    memcpy(out, c->pcm, sizeof(c->pcm));
#endif
}

/* Call after Muse plays anything: its own sound must not become pre-roll. */
static void pre_reset(void)
{
    s_pre_fill = 0;
    s_settle = SETTLE_CHUNKS;
}

/* Stores one successful read in the pre-roll (or the isolated waking hold). */
static void pre_put(void)
{
    pre_chunk_t *c = &s_pre[s_pre_next];
#if MUSE_LOW_MEM
    c->start = s_pre_enc;
    muse_adpcm_encode_block(&s_pre_enc, s_chunk, MUSE_AUDIO_CHUNK, c->adpcm);
#else
    memcpy(c->pcm, s_chunk, sizeof(c->pcm));
#endif
    s_pre_next = (s_pre_next + 1) % PRE_CAP_CHUNKS;
    s_pre_fill = s_pre_fill < PRE_CAP_CHUNKS ? s_pre_fill + 1 : PRE_CAP_CHUNKS;
}

/* Outside a note's hold, the ring keeps only PRE_CHUNKS of pre-roll. */
static void pre_put_preroll(void)
{
    pre_put();
    if (s_pre_fill > PRE_CHUNKS) s_pre_fill = PRE_CHUNKS;
}

/* One 20 ms idle read: feeds the pre-roll ring and the settings mic meter. */
static void idle_capture(void)
{
    if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(20));
        return;
    }
    if (s_monitor) {
        float db = muse_audio_dbfs(s_chunk, MUSE_AUDIO_CHUNK);
        s_monitor_db = db > s_monitor_db ? db : s_monitor_db * 0.9f + db * 0.1f;
    }
    if (s_settle > 0) {
        s_settle--;
        return;
    }
#if CONFIG_MUSE_WAKE
    /* The wake detector's tap: only chunks that pass the settle
     * gate are offered, so the tail of the gadget's own speech
     * never reaches it. The module itself decides whether the
     * listening gate is open; shut, this is one volatile read. */
    muse_wake_offer(s_chunk, MUSE_AUDIO_CHUNK);
#endif
    pre_put_preroll();
}

/* Consume through the requested edge, leaving later edges for the next
 * phase (notably a quick release after interrupting a saved note's reply). */
static bool got_event(muse_ptt_t type)
{
    muse_input_event_t ev;
    while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
        muse_state_poke();
        if (ev.epoch == muse_input_call_epoch() && ev.type == type) {
            if (type == MUSE_PTT_DOWN) {
                s_press_input_epoch = ev.epoch;
                s_press_mark = ev.mark;
                s_press_us = ev.at_us;
            }
            return true;
        }
        muse_input_clear_call_pending(ev.mark);   /* a press dropped here starts nothing */
    }
    return false;
}

/* Level stats of a recording, gathered chunk by chunk for the log. */
typedef struct {
    double acc;
    size_t frames;
    int peak, clipped;
    float floor_db;
    float tail_db[25];   /* the last 0.5 s, to see where speech ends and the release click lands */
    size_t chunks;
} rec_stats_t;

/* Adds one captured chunk (up to MUSE_AUDIO_CHUNK frames) to the stats. */
static void keep(rec_stats_t *st, const int16_t *pcm, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int v = abs(pcm[i]);
        st->peak = v > st->peak ? v : st->peak;
        st->clipped += v >= 32000;
        st->acc += (double)pcm[i] * pcm[i];
    }
    st->frames += n;
    if (n == MUSE_AUDIO_CHUNK) {
        float db = muse_audio_dbfs(pcm, n);
        st->floor_db = db < st->floor_db ? db : st->floor_db;
        st->tail_db[st->chunks++ % 25] = db;
    }
}

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
/*
 * Send-path voice processing (1123r), this board only. A second,
 * stronger noise-suppression stage that runs ONLY on what a note or a
 * wake turn sends to Muse — in take(), after the recording stats have
 * measured the chunk as captured. It is deliberately NOT in
 * muse_audio_read: that path also feeds the wake detector (through
 * idle_capture's offer) and the turn VAD, and what those eat must not
 * change. The read chain's own WebRTC NS (mild) stays as it is; this
 * stage is the extra pass the ASR arbitration asked for, and the bench
 * switch (>send.dsp=0/1) bypasses it whole for A/B.
 *
 * Algorithm (mirrors the offline arbitration prototype exactly):
 * STFT 512 / hop 256, periodic Hann, per-bin Wiener gain
 * max(1 - noise/psd, floor) with the floor at -15 dB, gains smoothed
 * 0.7/0.3 across frames, noise PSD seeded from the note's first
 * 12 frames (pass-through while seeding — the prototype peeked, a
 * stream cannot) and then tracked on frames that look noise-dominated
 * (psd < 2x noise, alpha 0.98). Synthesis is weighted overlap-add
 * (divide by the accumulated Hann^2 envelope), so the stage is
 * length-preserving: n samples in, n samples out, content delayed by
 * one frame. State resets at every note/turn start.
 */
/* SEND_DSP_EXTRACT_BEGIN */
#include <math.h>
#include <string.h>

#define SDSP_N 512              /* STFT frame */
#define SDSP_HOP 256            /* 16 ms at 16 kHz */
#define SDSP_BINS (SDSP_N / 2 + 1)
#define SDSP_HEAD_FRAMES 12     /* ~200 ms of hops seed the noise PSD */
#define SDSP_FLOOR 0.0316228f   /* 10^(-15/10), on the magnitude gain */
#define SDSP_ALPHA 0.98f        /* noise tracking rate */
#define SDSP_ENV_MIN 1e-4f      /* WOLA envelope floor */

typedef struct {
    float win[SDSP_N];          /* periodic Hann */
    float frame[SDSP_N];        /* rolling analysis window (input) */
    float pend[SDSP_HOP];       /* input staging for the next hop */
    int pend_len;
    float ola[SDSP_N];          /* synthesis overlap-add, frame-aligned */
    float env[SDSP_N];          /* Hann^2 overlap-add, same alignment */
    float outq[SDSP_N * 2];     /* finished samples waiting to be taken */
    int out_head, out_len;
    float fre[SDSP_N], fim[SDSP_N];
    float noise[SDSP_BINS];
    float head_acc[SDSP_BINS];
    float gprev[SDSP_BINS];
    int frames;                 /* frames run since reset */
    bool seeded;
} send_dsp_t;

static void sdsp_fft(float *re, float *im, int n, bool invert)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t;
            t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        float ang = 2.0f * (float)M_PI / (float)len * (invert ? 1.0f : -1.0f);
        float wr = cosf(ang), wi = sinf(ang);
        for (int i = 0; i < n; i += len) {
            float cwr = 1.0f, cwi = 0.0f;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = i + k + len / 2;
                float vr = re[b] * cwr - im[b] * cwi;
                float vi = re[b] * cwi + im[b] * cwr;
                re[b] = re[a] - vr;
                im[b] = im[a] - vi;
                re[a] += vr;
                im[a] += vi;
                float nwr = cwr * wr - cwi * wi;
                cwi = cwr * wi + cwi * wr;
                cwr = nwr;
            }
        }
    }
    if (invert) {
        for (int i = 0; i < n; i++) {
            re[i] /= (float)n;
            im[i] /= (float)n;
        }
    }
}

static void send_dsp_reset(send_dsp_t *d)
{
    memset(d, 0, sizeof(*d));
    for (int i = 0; i < SDSP_N; i++) {
        d->win[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)SDSP_N));
    }
    for (int i = 0; i < SDSP_BINS; i++) {
        d->gprev[i] = 1.0f;
    }
}

/* One analysis frame: d->frame holds the newest SDSP_N input samples.
 * Runs the gain, overlap-adds the synthesis, and moves the finished
 * SDSP_HOP samples into the output queue. */
static void sdsp_frame(send_dsp_t *d)
{
    for (int i = 0; i < SDSP_N; i++) {
        d->fre[i] = d->frame[i] * d->win[i];
        d->fim[i] = 0.0f;
    }
    sdsp_fft(d->fre, d->fim, SDSP_N, false);
    float psd[SDSP_BINS];
    for (int k = 0; k < SDSP_BINS; k++) {
        psd[k] = d->fre[k] * d->fre[k] + d->fim[k] * d->fim[k];
    }
    float gain[SDSP_BINS];
    if (!d->seeded) {
        for (int k = 0; k < SDSP_BINS; k++) {
            d->head_acc[k] += psd[k];
            gain[k] = 1.0f;
        }
        if (++d->frames >= SDSP_HEAD_FRAMES) {
            for (int k = 0; k < SDSP_BINS; k++) {
                d->noise[k] = d->head_acc[k] / (float)SDSP_HEAD_FRAMES + 1e-12f;
            }
            d->seeded = true;
        }
    } else {
        for (int k = 0; k < SDSP_BINS; k++) {
            float g = 1.0f - d->noise[k] / (psd[k] + 1e-12f);
            if (g < SDSP_FLOOR) {
                g = SDSP_FLOOR;
            }
            g = 0.7f * g + 0.3f * d->gprev[k];
            d->gprev[k] = g;
            gain[k] = g;
        }
        for (int k = 0; k < SDSP_BINS; k++) {
            if (psd[k] < 2.0f * d->noise[k]) {
                d->noise[k] = SDSP_ALPHA * d->noise[k] + (1.0f - SDSP_ALPHA) * psd[k];
            }
        }
    }
    for (int k = 0; k < SDSP_BINS; k++) {
        d->fre[k] *= gain[k];
        d->fim[k] *= gain[k];
    }
    for (int k = SDSP_BINS; k < SDSP_N; k++) {
        float g = gain[SDSP_N - k];
        d->fre[k] *= g;
        d->fim[k] *= g;
    }
    sdsp_fft(d->fre, d->fim, SDSP_N, true);
    for (int i = 0; i < SDSP_N; i++) {
        d->ola[i] += d->fre[i] * d->win[i];
        d->env[i] += d->win[i] * d->win[i];
    }
    for (int i = 0; i < SDSP_HOP; i++) {
        float e = d->env[i];
        /* The queue cannot fill in the chunk cadence (production and
         * drain both advance one hop per hop of input); if it ever
         * did, drop the new sample rather than write out of bounds. */
        if (d->out_head + d->out_len < (int)(sizeof(d->outq) / sizeof(d->outq[0]))) {
            d->outq[d->out_head + d->out_len++] = e > SDSP_ENV_MIN ? d->ola[i] / e : 0.0f;
        }
    }
    memmove(d->ola, d->ola + SDSP_HOP, (SDSP_N - SDSP_HOP) * sizeof(float));
    memmove(d->env, d->env + SDSP_HOP, (SDSP_N - SDSP_HOP) * sizeof(float));
    memset(d->ola + SDSP_N - SDSP_HOP, 0, SDSP_HOP * sizeof(float));
    memset(d->env + SDSP_N - SDSP_HOP, 0, SDSP_HOP * sizeof(float));
}

/* n samples in, n samples out (zero-padded while the pipeline fills).
 * Samples are handled in 1/32768 units, like the offline prototype. */
static void send_dsp_run(send_dsp_t *d, const int16_t *in, int16_t *out, size_t n)
{
    if (d->out_head > 0) {
        memmove(d->outq, d->outq + d->out_head, (size_t)d->out_len * sizeof(float));
        d->out_head = 0;
    }
    for (size_t s = 0; s < n; s++) {
        d->pend[d->pend_len++] = (float)in[s] / 32768.0f;
        if (d->pend_len == SDSP_HOP) {
            memmove(d->frame, d->frame + SDSP_HOP, (SDSP_N - SDSP_HOP) * sizeof(float));
            memcpy(d->frame + SDSP_N - SDSP_HOP, d->pend, SDSP_HOP * sizeof(float));
            d->pend_len = 0;
            sdsp_frame(d);
        }
        float y = 0.0f;
        if (d->out_len > 0) {
            y = d->outq[d->out_head++];
            d->out_len--;
        }
        float v = y * 32768.0f;
        out[s] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)lrintf(v));
    }
}
/* SEND_DSP_EXTRACT_END */

EXT_RAM_BSS_ATTR static send_dsp_t s_send_dsp;
EXT_RAM_BSS_ATTR static int16_t s_send_buf[MUSE_AUDIO_CHUNK];
static volatile bool s_send_dsp_want = false;  /* console switch, >send.dsp=;
                                                * default OFF since 1123s (was
                                                * bench-default-on in 1123r,
                                                * which never shipped) */
static volatile bool s_send_dsp_active;   /* s_send_dsp_want, latched at each note's start */
static bool s_send_dsp_inited;
static uint32_t s_send_dsp_chunks;

static void send_dsp_note_begin(void)
{
    send_dsp_reset(&s_send_dsp);
    s_send_dsp_inited = true;
    /* The bench switch is latched per note: a toggle mid-note takes
     * effect from the next note, so one note is always all-raw or
     * all-processed and the stage never restarts mid-stream. */
    s_send_dsp_active = s_send_dsp_want;
}

/* The chunk as Muse should hear it: processed while the switch is
 * on, the captured chunk itself while it is off. The input is never
 * written — the stats, the level meter and the wake VAD keep seeing
 * the chunk exactly as recorded. */
static const int16_t *send_dsp_maybe(const int16_t *pcm)
{
    if (!s_send_dsp_active || !s_send_dsp_inited) {
        /* Latched off for this note, or no note/turn prologue reset
         * ran: pass the chunk through rather than seed the noise
         * estimate on speech. Invariant: take() is only ever called
         * from record()/record_wake() (directly, or via take_pre's
         * pre-roll replay), always after their prologue reset — so
         * the latched value and the DSP state here are always the
         * current note's, never a previous note's leftovers. */
        return pcm;
    }
    send_dsp_run(&s_send_dsp, pcm, s_send_buf, MUSE_AUDIO_CHUNK);
    s_send_dsp_chunks++;
    return s_send_buf;
}

void muse_voice_send_dsp_set(bool on)
{
    s_send_dsp_want = on;
    ESP_LOGI(TAG, "send DSP %s (latched at each note's start; applies from the next note)", on ? "on" : "off");
}

bool muse_voice_send_dsp_on(void)
{
    return s_send_dsp_want;
}

void muse_voice_send_dsp_print_status(void)
{
    printf("@senddsp {\"on\":%s,\"active\":%s,\"seeded\":%s,\"chunks\":%" PRIu32 ",\"state_kb\":%u,"
           "\"psram_free\":%u,\"int_free\":%u}\n",
           s_send_dsp_want ? "true" : "false",
           s_send_dsp_active ? "true" : "false",
           s_send_dsp.seeded ? "true" : "false", s_send_dsp_chunks,
           (unsigned)(sizeof(send_dsp_t) / 1024),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    fflush(stdout);
}
#endif   /* CONFIG_MUSE_BOARD_WAVESHARE_S3_175C */

/* Gives Hatch what it has room for of the note being recorded. */
static void feed_live(void)
{
#if HOLD_NOTES
    if (s_live && s_sent < s_rec_n) {
        s_sent += muse_hatch_turn_audio_wait(s_rec + s_sent, s_rec_n - s_sent, 0);
    }
#endif
}

/* Streams the note being recorded from its start, then the rest as it comes. */
static void go_live(void)
{
    muse_hatch_turn_begin();
    s_live = s_tried = true;
    s_sent = 0;
    feed_live();
}

/* One chunk of speech: into the stats, and on to Hatch, by way of the kept note if there is one. */
static void take(rec_stats_t *st, const int16_t *pcm)
{
    keep(st, pcm, MUSE_AUDIO_CHUNK);
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    /* What is sent is the processed chunk (1123r send DSP); the stats
     * above and everything upstream keep the chunk as captured. */
    pcm = send_dsp_maybe(pcm);
#endif
    if (!s_rec) {
        if (s_live) {
            muse_hatch_turn_audio(pcm, MUSE_AUDIO_CHUNK);
        }
        return;
    }
    memcpy(s_rec + s_rec_n, pcm, MUSE_AUDIO_CHUNK * sizeof(int16_t));
    s_rec_n += MUSE_AUDIO_CHUNK;
    feed_live();
}

/* Consume buffered audio in order, freeing ring space for new mic reads. */
static void take_pre(rec_stats_t *st, size_t chunks)
{
    while (chunks-- && s_pre_fill) {
        pre_get(0, s_chunk);
        s_pre_fill--;
        take(st, s_chunk);
    }
}

/* drop_rec() is defined with the held-note machinery below;
 * record()'s discard path (1123v) already needs it here. */
static void drop_rec(void);

enum record_scan_t {
    RECORD_SCAN_NONE,
    RECORD_SCAN_RELEASED,   /* the release edge: finish the note with its tail */
    RECORD_SCAN_DISCARD,    /* a fresh press: throw the take away (1123v) */
};

/*
 * One pass over the input queue for record() in hold mode, in
 * queue order: the first of {release, fresh press} decides, and
 * the loser stays queued for the phase that follows — a press
 * that lands during the release tail is the reply's barge-in,
 * not a discard. Other edges are consumed exactly as got_event()
 * consumes them, and a press that decides records its press
 * bookkeeping the same way. Toggle mode does not use this: there
 * the press is the send gesture itself.
 */
static int record_scan(void)
{
    muse_input_event_t ev;
    while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
        muse_state_poke();
        if (ev.epoch != muse_input_call_epoch()) {
            muse_input_clear_call_pending(ev.mark);   /* a press dropped here starts nothing */
            continue;
        }
        if (ev.type == MUSE_PTT_UP) {
            return RECORD_SCAN_RELEASED;
        }
        if (ev.type == MUSE_PTT_DOWN) {
            s_press_input_epoch = ev.epoch;
            s_press_mark = ev.mark;
            s_press_us = ev.at_us;
            return RECORD_SCAN_DISCARD;
        }
        muse_input_clear_call_pending(ev.mark);   /* a press dropped here starts nothing */
    }
    return RECORD_SCAN_NONE;
}

/*
 * Records an admitted note until release (the next press in toggle mode) or
 * MAX_SECS, starting with the buffered pre-roll and hold. It streams to Muse
 * as it goes if it can.
 * If not, the note is kept in s_rec to send later, and streams from partway
 * if Hatch comes within reach. Returns false if Hatch failed the turn with no
 * kept note to fall back on (why says what failed), or if the owner threw
 * the take away with a second press in hold mode (1123v: why says so, and
 * the take is already gone). There is no start chirp: anything played now
 * would land on top of the first words.
 */
static bool record(char *why, size_t cap)
{
    muse_state_set_mode(MUSE_MODE_LISTENING);
    muse_state_set_progress(0);
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    send_dsp_note_begin();   /* fresh noise estimate for this note (1123r) */
#endif
    s_rec_n = s_sent = 0;
    s_live = s_tried = false;
    if (!s_rec || (muse_hatch_ready() && !s_held_count)) {
        go_live();
    }
    muse_state_set_caption(s_live ? "LISTENING..." : "RECORDING...");
    bool heard = false, ok = true;
    bool gave_up = false;   /* Hatch failed this note: it's kept, and goes later */
    char text[96];
    rec_stats_t st = { 0 };

    size_t n = s_pre_fill * MUSE_AUDIO_CHUNK;
    /* Link-only boards upload synchronously. Replay the longer buffered hold
     * in short bursts between mic reads, rather than stalling capture while
     * sending the whole prefix. The voice-session backend has a larger FIFO. */
    take_pre(&st, MUSE_LOW_MEM ? PRE_CHUNKS : s_pre_fill);
    bool released = false;
    size_t stop_at = MAX_FRAMES;
    while (n + MUSE_AUDIO_CHUNK <= stop_at) {
        if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
            break;
        }
        muse_state_set_level(muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK));
#if MUSE_LOW_MEM
        if (s_pre_fill) {
            /* Keep new input behind the opening backlog until it drains. */
            pre_put();
            take_pre(&st, PRE_CHUNKS);
        } else
#endif
        {
            take(&st, s_chunk);   /* fresh PCM needs no lossy buffer round-trip */
        }
        /* Live transcript as the caption. A failure stops the streaming; the
         * kept note goes later, or without one the failure is the caption. */
        muse_hatch_ev_t ev;
        while (s_live && (ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_HEARD && text[0]) {
                heard = true;
                muse_state_set_caption("%s", text);
            } else if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                muse_hatch_turn_cancel();
                s_live = false;
                gave_up = true;
                if (!s_rec) {
                    ok = false;
                    strlcpy(why, text, cap);
                    muse_state_set_caption("%s", text);
                }
            }
        }
        n += MUSE_AUDIO_CHUNK;
        bool tick = n % (MUSE_AUDIO_CHUNK * 5) == 0;
        if (tick && s_rec && !s_live && !gave_up && !s_held_count && muse_hatch_ready()) {
            ESP_LOGI(TAG, "Muse in reach: streaming the note so far");
            go_live();
        }
        muse_state_set_progress((float)n / MAX_FRAMES);
        if (!heard && ok && tick) {
            muse_state_set_caption(s_live ? "LISTENING %.1fs" : "RECORDING %.1fs", (double)n / MUSE_AUDIO_RATE);
        }
        /*
         * Capture runs 60-80 ms behind real time and people let go on their
         * last syllable, so keep going briefly after release.
         * In hold mode a fresh press means the opposite (1123v): letting go
         * is the send gesture, so the press is the only gesture left for
         * "I missaid that — throw it away". The take stops here, unsent:
         * the live turn is cancelled and the kept note dropped, and the
         * caption says what happened. In toggle mode the press is the
         * send gesture itself and keeps that meaning.
         */
        if (!released) {
#if NOTE_TOGGLE
            if (got_event(MUSE_PTT_DOWN)) {
                released = true;
                stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
            }
#else
            int scan = record_scan();
            if (scan == RECORD_SCAN_DISCARD) {
                if (s_live) {
                    muse_hatch_turn_cancel();
                    s_live = false;
                }
                drop_rec();
                ESP_LOGI(TAG, "note discarded by a second press (%.2fs in)", (double)n / MUSE_AUDIO_RATE);
                strlcpy(why, "NOTE DISCARDED", cap);
                muse_state_set_level(0);
                return false;
            }
            if (scan == RECORD_SCAN_RELEASED) {
                released = true;
                stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
            }
#endif
        }
    }
    take_pre(&st, s_pre_fill);
    muse_state_set_level(0);

    char tail[160];
    int tl = 0;
    size_t shown = st.chunks < 25 ? st.chunks : 25;
    for (size_t i = st.chunks - shown; i < st.chunks; i++) {
        tl += snprintf(tail + tl, sizeof(tail) - tl, " %.0f", st.tail_db[i % 25]);
    }
    ESP_LOGI(TAG, "end levels:%s", tail);
    float rms_db = st.frames ? 10.0f * log10f((float)(st.acc / st.frames / (32768.0 * 32768.0)) + 1e-10f) : -100.0f;
    ESP_LOGI(TAG, "recorded %.2fs%s: rms %.1f dBFS, peak %.1f dBFS, floor %.1f dBFS, %d clipped, gain %d dB",
             (double)n / MUSE_AUDIO_RATE, released ? "" : " (max)", rms_db < -100.0f ? -100.0f : rms_db,
             20.0 * log10((st.peak + 1) / 32768.0), st.floor_db, st.clipped, muse_settings_mic_gain());
    return ok;
}

static void go_idle(const char *caption);

/*
 * Plays Hatch's reply as it arrives, with its text as the caption. Returns
 * true if interrupted by a new press. *delivered: the VM has the note.
 * incoming: a reply to an earlier request, which nobody pressed for.
 *
 * judge (a seamless-wake probe turn, CONFIG_MUSE_WAKE builds): the
 * turn may not make a sound — and may not show the reply or the
 * transcript — until the reply itself clears it. The session
 * discards a sentinel reply before any speech is queued and says
 * so (MUSE_HATCH_EV_DISCARDED); the first reply audio to arrive
 * is the other verdict, and from there the turn is an ordinary
 * conversation. A probe whose turn ends with no audio and no
 * discard is judged by its reply text after all (the paths where
 * nothing is ever queued: speaker off, say). *discarded reports
 * the silent outcomes so the caller can put the gadget back
 * exactly as it was.
 *
 * *closed (1123y) is the follow-up window's silent outcome: the
 * take's transcript was empty or itself a closing, the session
 * ended the turn unsent (MUSE_HATCH_EV_CLOSED), and there is
 * nothing to wait for. Like a discard it leaves no trace on the
 * face; unlike one, the caller must drop the take rather than
 * hold it for later — the owner said the conversation is over.
 */
static bool hatch_reply_impl(bool *delivered, bool incoming, bool judge, bool *discarded, bool *closed)
{
    if (discarded) {
        *discarded = false;
    }
    if (closed) {
        *closed = false;
    }
    bool verdict_speak = !judge;
    muse_state_set_progress(0); /* Recording progress must not carry into the reply. */
    muse_state_set_mode(MUSE_MODE_THINKING);
    /* Until there's a transcript or reply; a late reply has no note to send.
     * A probe shows nothing while it is being judged. */
    muse_state_set_caption(judge ? "" : incoming ? "MUSE HAS AN ANSWER" : "SENDING VOICE NOTE");
    EXT_RAM_BSS_ATTR static int16_t buf[MUSE_AUDIO_CHUNK];   /* PSRAM: see s_chunk */
    static const int16_t silence[MUSE_AUDIO_CHUNK];
    char text[96];
    static char page[MUSE_CAPTION_MAX];
    char incomplete[sizeof(text)] = "";
    bool done = false, speaking = false, replied = false;
    size_t played = 0;
    int progress_message = -1;
    int progress_logged = -1;
    float progress = 0;
    int64_t t0 = esp_timer_get_time();
    *delivered = false;
    for (;;) {
        muse_state_poke();   /* an active turn is activity: don't auto-sleep mid-reply */
        muse_hatch_ev_t ev;
        while ((ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            switch (ev) {
            case MUSE_HATCH_EV_HEARD:
                if (!speaking && !replied && verdict_speak) {
                    muse_state_set_caption("\"%s\"", text);
                }
                break;
            case MUSE_HATCH_EV_SENT:
                *delivered = true;
                if (!speaking && !replied && verdict_speak) {
                    muse_state_set_caption("NOTE SENT - WAITING FOR MUSE");
                }
                break;
            case MUSE_HATCH_EV_REPLY:
                replied = *delivered = true;
                /* Once speech starts, the caption follows it. The event only
                 * has room for the page's start; the page itself comes below. */
                if (!speaking && verdict_speak && !muse_hatch_turn_caption(played, page, sizeof(page))) {
                    muse_state_set_caption("%s", text);
                }
                break;
            case MUSE_HATCH_EV_DISCARDED:
                /* The probe was not for the gadget: the session
                 * never queued its reply. End the turn without a
                 * sound, a caption or a trace on the face. */
                if (discarded) {
                    *discarded = true;
                }
                muse_hatch_turn_cancel();
                muse_state_set_level(0);
                muse_state_set_progress(0);
                return false;
            case MUSE_HATCH_EV_CLOSED:
                /* A follow-up take that closed the conversation
                 * (1123y): nothing was sent, so there is no reply
                 * to wait for. End as silently as a discard; the
                 * session's log line is the only trace. */
                if (closed) {
                    *closed = true;
                }
                muse_hatch_turn_cancel();
                muse_state_set_level(0);
                muse_state_set_progress(0);
                return false;
            case MUSE_HATCH_EV_DONE:
                done = *delivered = true;
                strlcpy(incomplete, text, sizeof(incomplete));
                break;
            case MUSE_HATCH_EV_ERROR:
                ESP_LOGW(TAG, "muse: %s", text);
                muse_state_set_level(0);
                if (judge) {
                    /* A failed probe leaves no trace on the face
                     * either: the log has the error, the room hears
                     * and sees nothing. */
                    if (discarded) {
                        *discarded = true;
                    }
                    muse_state_set_progress(0);
                    return false;
                }
                go_idle(text);
                return false;
            default:
                break;
            }
        }
        if (got_event(MUSE_PTT_DOWN)) {
            ESP_LOGI(TAG, "reply interrupted");
            muse_hatch_turn_cancel();
            muse_state_set_progress(0);
            muse_state_set_level(0);
            return true;
        }
        size_t n = muse_hatch_turn_read(buf, MUSE_AUDIO_CHUNK, speaking || done ? 0 : 20);
        if (n) {
            verdict_speak = true;   /* reply audio exists: a probe was conversation after all */
            if (!speaking) {
                speaking = true;
                muse_state_set_mode(MUSE_MODE_SPEAKING);
                ESP_LOGI(TAG, "reply audio after %.2fs", (esp_timer_get_time() - t0) / 1e6);
            }
            muse_state_set_level(muse_audio_level(buf, n));
            muse_audio_write(buf, n);
            played += n;
        } else if (done) {
            if (judge && !verdict_speak &&
                muse_hatch_turn_caption(0, page, sizeof(page)) &&
                muse_wake_text_is_sentinel(page)) {
                /* Nothing was ever queued to play (speaker off, say)
                 * and no DISCARDED came: judge the reply by its text.
                 * It is the sentinel — the probe ends as silently as
                 * the session's own discard would have ended it. */
                if (discarded) {
                    *discarded = true;
                }
                muse_state_set_level(0);
                muse_state_set_progress(0);
                return false;
            }
            muse_state_set_progress(!incomplete[0] && played ? 1 : 0);
            ESP_LOGI(TAG, "reply progress: %s", incomplete[0] ? "incomplete" : "complete");
            break;
        } else if (speaking) {
            /* Between messages: keep the speaker fed so it doesn't replay stale DMA. */
            muse_state_set_level(0);
            muse_audio_write(silence, MUSE_AUDIO_CHUNK);
        }
        if (speaking) {
            int message;
            float next = muse_turn_progress(played, &message);
            if (message != progress_message) {
                progress_message = message;
                progress_logged = -1;
            }
            /* Keep the ring forward-only across messages. Their count is unknown,
             * so hold at 99% until the entire turn has completed successfully. */
            if (next > 0.99f) next = 0.99f;
            if (next > progress) progress = next;
            muse_state_set_progress(incomplete[0] ? 0 : progress);
            int percent = (int)(progress * 100);
            int bucket = percent == 99 ? 99 : percent / 10 * 10;
            if (!incomplete[0] && message >= 0 && bucket != progress_logged) {
                progress_logged = bucket;
                ESP_LOGI(TAG, "reply progress: message %d, %d%% (PCM cursor %.2fs)",
                         message, percent, (double)played / MUSE_AUDIO_RATE);
            }
        }
        /* The page being said, or before the speech the reply's opening page.
         * A probe being judged shows nothing until the verdict is speak. */
        if ((speaking || (replied && verdict_speak)) && muse_hatch_turn_caption(played, page, sizeof(page))) {
            muse_state_set_caption("%s", page);
        }
    }
    muse_state_set_level(0);
    ESP_LOGI(TAG, "muse reply: %.2fs of audio, %.2fs total", (double)played / MUSE_AUDIO_RATE,
             (esp_timer_get_time() - t0) / 1e6);
    if (incomplete[0]) {
        ESP_LOGW(TAG, "muse: %s", incomplete);
        if (judge && !verdict_speak) {
            /* The probe's turn ended without a verdict (a slow
             * reply the session ended silently, say): stay silent. */
            if (discarded) {
                *discarded = true;
            }
            muse_state_set_level(0);
            return false;
        }
        go_idle(incomplete);
        return false;
    }
    if (!played) {
        /* No speech (TTS unavailable): leave the reply text up for a moment. */
        vTaskDelay(pdMS_TO_TICKS(2500));
    } else {
        /* Keep the final caption and full ring visible long enough to register.
         * A new press still interrupts immediately and starts the next note. */
        for (int elapsed = 0; elapsed < REPLY_COMPLETE_HOLD_MS;
             elapsed += REPLY_COMPLETE_POLL_MS) {
            if (got_event(MUSE_PTT_DOWN)) {
                ESP_LOGI(TAG, "reply interrupted after completion");
                muse_hatch_turn_cancel();
                muse_state_set_progress(0);
                muse_state_set_level(0);
                return true;
            }
            vTaskDelay(pdMS_TO_TICKS(REPLY_COMPLETE_POLL_MS));
        }
    }
    return false;
}

static bool hatch_reply(bool *delivered, bool incoming)
{
    return hatch_reply_impl(delivered, incoming, false, NULL, NULL);
}

static void go_idle(const char *caption)
{
    muse_state_poke();   /* the reading clock starts when the turn ends, not at the press */
    muse_state_set_progress(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
    muse_state_set_caption("%s", caption);
}

/* Errors and status stay up; a press too short to count only needs a hint. */
static void too_short(void)
{
    muse_state_set_progress(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
#if NOTE_TOGGLE
    muse_state_set_hint("RECORD A LONGER NOTE");
#else
    muse_state_set_hint("HOLD LONGER TO TALK");
#endif
}

/* Why a press can't go to Hatch; voice notes only go there. */
static const char *not_ready_reason(void)
{
    muse_hatch_status_t st;
    muse_hatch_status(&st);
    switch (st.state) {
    case MUSE_HATCH_NOT_SET: return "SET UP MUSE FIRST";
    case MUSE_HATCH_OFFLINE: return "NO WI-FI";
    default: return "CAN'T REACH MUSE";
    }
}

static volatile bool s_resting;

/*
 * Asleep on battery with nothing to do: power the codecs down (the loop rests
 * Wi-Fi alongside). They come back within one wait on waking, and a talk press
 * that woke Muse is kept for the loop (a note may follow). On USB power
 * nothing changes asleep.
 */
static void set_resting(bool rest)
{
    if (rest == s_resting) {
        return;
    }
    s_resting = rest;
    muse_audio_power(!rest);
    muse_hatch_set_resting(rest);
    if (rest) {
        /* Presses from before sleeping are stale, but not one that just woke Muse. */
        muse_input_event_t ev;
        while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
            if (ev.wake) {
                xQueueSendToFront(s_queue, &ev, 0);
                break;
            }
            muse_input_clear_call_pending(ev.mark);   /* this press won't start a call */
        }
    } else {
        pre_reset();
    }
    ESP_LOGI(TAG, "%s", rest ? "resting: codecs off, Wi-Fi modem sleep" : "awake: codecs on");
}

/* The Watcher's input layer already distinguishes wheel clicks from holds.
 * Preserve its existing note gesture rather than adding a second hold gate. */
static bool note_requires_hold(void)
{
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER && !CONFIG_MUSE_REALTIME_VOICE
    return false;
#else
    return true;
#endif
}

typedef enum {
    NOTE_ACCEPTED,
    NOTE_TAP,          /* released within CALL_TAP_US: may start a call */
    NOTE_SHORT_HOLD,   /* released after a tap but before NOTE_MIN_HOLD_US */
    NOTE_INSUFFICIENT_CAPTURE,
    NOTE_CAPTURE_ERROR,
    NOTE_CANCELLED,
} note_result_t;

/*
 * Buffer locally until this press has lasted 600 ms AND supplied 500 ms of
 * successful capture while held (toggle mode: 500 ms of capture before the
 * press that stops it; letting go of the first press doesn't count). Idle
 * pre-roll, playback settling and release tail never count. No turn is
 * opened until NOTE_ACCEPTED; the ring keeps the first words on boards both
 * with and without a whole-note buffer.
 * A waking press changes nothing on screen until it qualifies: a tap only wakes.
 */
static note_result_t note_held(bool wake, bool barge_in)
{
    if (wake || barge_in) s_pre_fill = 0;
    int settle = barge_in ? SETTLE_CHUNKS : 0;
    size_t captured = 0;
    if (!wake) {
        muse_state_set_mode(MUSE_MODE_LISTENING);
        muse_state_set_caption("RECORDING...");
    }
    for (;;) {
        if (atomic_load(&s_shutdown) || s_press_input_epoch != muse_input_call_epoch()) return NOTE_CANCELLED;
        muse_input_event_t ev;
        bool edge = xQueuePeek(s_queue, &ev, 0) == pdTRUE;
        int64_t until = edge ? ev.at_us : esp_timer_get_time();
        bool eligible = !settle && (NOTE_TOGGLE ? captured >= NOTE_MIN_RECORD_FRAMES :
            !note_requires_hold() ||
            (until - s_press_us >= NOTE_MIN_HOLD_US && captured >= NOTE_MIN_RECORD_FRAMES));
        if (edge && NOTE_TOGGLE && ev.type != MUSE_PTT_END_CALL) {
            if (ev.type == MUSE_PTT_UP) {
                xQueueReceive(s_queue, &ev, 0);   /* letting go doesn't stop a toggled note */
                continue;
            }
            /* The press that stops it: record() takes it, or it was too soon. */
            if (eligible) return NOTE_ACCEPTED;
            xQueueReceive(s_queue, &ev, 0);
            return NOTE_INSUFFICIENT_CAPTURE;
        }
        if (edge) {
            /* Leave an admitted release for record()'s capture-lag tail, and
             * a later DOWN for the next gesture. Never borrow its hold time. */
            if (ev.epoch == s_press_input_epoch && ev.type == MUSE_PTT_UP) {
                if (eligible) return NOTE_ACCEPTED;
                xQueueReceive(s_queue, &ev, 0);
                int64_t held_us = until - s_press_us;
                return held_us < CALL_TAP_US ? NOTE_TAP :
                    held_us < NOTE_MIN_HOLD_US ? NOTE_SHORT_HOLD : NOTE_INSUFFICIENT_CAPTURE;
            }
            if (ev.type == MUSE_PTT_DOWN) return NOTE_CANCELLED;
            xQueueReceive(s_queue, &ev, 0);
            muse_input_clear_call_pending(ev.mark);
            if (ev.type == MUSE_PTT_END_CALL) return NOTE_CANCELLED;
            continue;
        }
        if (eligible) return NOTE_ACCEPTED;
        if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
            return atomic_load(&s_shutdown) || s_press_input_epoch != muse_input_call_epoch() ?
                NOTE_CANCELLED : NOTE_CAPTURE_ERROR;
        }
        if (settle) {
            settle--;
            continue;
        }
        pre_put();
        if (!wake) muse_state_set_level(muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK));
        /* Conservatively exclude a block whose read overlapped release. */
        if (xQueuePeek(s_queue, &ev, 0) != pdTRUE) captured += MUSE_AUDIO_CHUNK;
    }
}

/* A waking PTT tap only wakes. Start a new, held-only ring at DOWN: none of
 * the idle pre-roll belongs to this press. UP leaves a later DOWN queued. */
static bool ptt_held_on_waking(void)
{
    s_pre_fill = 0;
    s_settle = 0;
    int64_t until = esp_timer_get_time() + 300000;
    for (;;) {
        muse_input_event_t ev;
        if (s_press_input_epoch != muse_input_call_epoch()) {
            s_pre_fill = 0;
            return false;
        }
        if (xQueuePeek(s_queue, &ev, 0) == pdTRUE) {
            s_pre_fill = 0;
            if (ev.type != MUSE_PTT_DOWN) xQueueReceive(s_queue, &ev, 0);
            return false;
        }
        if (esp_timer_get_time() >= until) return true;
        if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
        } else if (xQueuePeek(s_queue, &ev, 0) != pdTRUE) {
            pre_put_preroll();   /* still held after the blocking read */
        }
    }
}

static void drop_rec(void)
{
    free(s_rec);
    s_rec = NULL;
}

#if HOLD_NOTES
/* True if a press is queued, left there for the loop; releases ahead of it are dropped. */
static bool press_waiting(void)
{
    muse_input_event_t ev;
    while (xQueuePeek(s_queue, &ev, 0) == pdTRUE) {
        if (ev.type == MUSE_PTT_DOWN) {
            return true;
        }
        xQueueReceive(s_queue, &ev, 0);
    }
    return false;
}

static void back_off(void)
{
    s_next_send_us = esp_timer_get_time() + s_send_backoff_us;
    s_send_backoff_us = s_send_backoff_us * 2 > RETRY_MAX_US ? RETRY_MAX_US : s_send_backoff_us * 2;
}

/* Saves the note just recorded to send later. `tried`: Hatch failed it, so it waits out the backoff. */
static void hold_rec(bool tried)
{
    if (s_held_count >= HELD_MAX) {   /* can_record() leaves room: not expected */
        drop_rec();
        go_idle("COULDN'T SAVE THE NOTE");
        return;
    }
    if (!s_rec_n) {   /* nothing captured: realloc to 0 would free s_rec and return NULL */
        drop_rec();
        too_short();
        return;
    }
    int16_t *pcm = heap_caps_realloc(s_rec, s_rec_n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_held[s_held_count++] = (held_note_t){
        .pcm = pcm ? pcm : s_rec,
        .frames = s_rec_n,
        .at_us = esp_timer_get_time(),
        .tries = tried,
    };
    s_rec = NULL;
    if (tried) {
        back_off();
    }
    ESP_LOGI(TAG, "saved a %.1fs note to send later (%d waiting)", (double)s_rec_n / MUSE_AUDIO_RATE, s_held_count);
    go_idle(tried ? "SAVED, WILL TRY AGAIN" : "SAVED, SENDS WHEN ONLINE");
}

static void drop_oldest(void)
{
    free(s_held[0].pcm);
    s_held_count--;
    memmove(s_held, s_held + 1, s_held_count * sizeof(s_held[0]));
    if (!s_held_count) {
        s_next_send_us = 0;
        s_send_backoff_us = RETRY_MIN_US;
    }
}

typedef enum {
    FED,
    FEED_FAILED,    /* the turn failed, or Hatch stopped taking audio */
    FEED_PRESSED,   /* a press is queued: it goes first */
} feed_t;

/*
 * Gives Hatch a note from *sent on, waiting for room as it goes, then ends
 * the turn. Stops for a press only if `yield`.
 */
static feed_t feed_rest(const int16_t *pcm, size_t frames, size_t *sent, bool yield)
{
    char text[96];
    int64_t moved = esp_timer_get_time();
    for (;;) {
        muse_hatch_ev_t ev;
        while ((ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                return FEED_FAILED;
            }
        }
        if (*sent == frames) {
            break;
        }
        if (yield && press_waiting()) {
            return FEED_PRESSED;
        }
        size_t n = muse_hatch_turn_audio_wait(pcm + *sent, frames - *sent, 100);
        *sent += n;
        int64_t now = esp_timer_get_time();
        if (n) {
            moved = now;
        } else if (now - moved > STALL_US) {
            ESP_LOGW(TAG, "Muse stopped taking the note");
            return FEED_FAILED;
        }
    }
    muse_hatch_turn_end();
    return FED;
}

/* Asleep: waits for the VM to have the note just sent. */
static bool wait_delivered(void)
{
    char text[96];
    int64_t give_up = esp_timer_get_time() + ACK_WAIT_US;
    while (esp_timer_get_time() < give_up) {
        muse_hatch_ev_t ev;
        while ((ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_SENT || ev == MUSE_HATCH_EV_REPLY || ev == MUSE_HATCH_EV_DONE) {
                return true;
            }
            if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                return false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "no word that the note arrived");
    return false;
}

/*
 * Sends the oldest saved note. Awake, it's a turn like any other, reply and
 * all; asleep (quiet), it's done once the VM has the note, and the reply
 * waits in the app. A press while it goes up comes first, and the note stays
 * saved. Returns true if a press interrupted the reply.
 */
static bool send_held(bool quiet)
{
    held_note_t *h = &s_held[0];
    ESP_LOGI(TAG, "sending a saved note%s: %.1fs, from %llds ago, try %d", quiet ? " (asleep)" : "",
             (double)h->frames / MUSE_AUDIO_RATE, (long long)((esp_timer_get_time() - h->at_us) / 1000000),
             h->tries + 1);
    if (!quiet) {
        muse_state_set_mode(MUSE_MODE_THINKING);
        muse_state_set_caption("SENDING SAVED NOTE");
    }
    muse_hatch_turn_begin();
    size_t sent = 0;
    feed_t fed = feed_rest(h->pcm, h->frames, &sent, true);
    bool delivered = false, interrupted = false;
    if (fed == FED && quiet) {
        delivered = wait_delivered();
    } else if (fed == FED) {
        interrupted = hatch_reply(&delivered, false);
    }
    if (fed != FED || quiet) {
        muse_hatch_turn_cancel();   /* asleep, the reply is left for the app */
    }
    if (fed == FEED_PRESSED) {
        if (!quiet) {
            go_idle("");
        }
        return false;
    }
    const char *caption;
    if (delivered || interrupted) {
        drop_oldest();
        s_next_send_us = 0;   /* the next one right away */
        s_send_backoff_us = RETRY_MIN_US;
        if (quiet) {
            muse_state_set_caption("SAVED NOTE SENT");
        }
        return interrupted;
    } else if (++h->tries >= HELD_TRIES) {
        ESP_LOGW(TAG, "giving up on a saved note after %d tries", h->tries);
        drop_oldest();
        caption = "COULDN'T SEND A SAVED NOTE";
    } else {
        back_off();
        caption = "SAVED NOTE: WILL TRY AGAIN";
    }
    if (quiet) {
        muse_state_set_caption("%s", caption);
    } else {
        go_idle(caption);
    }
    return false;
}

/*
 * Whether to send a saved note now: Hatch within reach and the backoff over.
 * Coming within reach starts the backoff over. Keeps s_waiting too.
 */
static bool held_due(void)
{
    static bool was_ready = true;
    if (!s_held_count) {
        was_ready = true;
        s_waiting = false;
        return false;
    }
    int64_t now = esp_timer_get_time();
    s_waiting = now - s_held[0].at_us < HELD_KEEP_US;
    bool ready = muse_hatch_ready();
    if (ready && !was_ready) {
        s_next_send_us = 0;
        s_send_backoff_us = RETRY_MIN_US;
    }
    was_ready = ready;
    return ready && now >= s_next_send_us;
}
#endif

/*
 * After the release: the rest of the note goes to Hatch and the reply plays,
 * or if it can't go now it's saved to send later. Returns true if a press
 * interrupted the reply. *delivered_out (when given) reports whether the
 * VM took the note and its reply phase ran — the follow-up window's
 * opening condition (1123v). *token_out (when given) reports whether
 * the reply was exactly the closing sentence (1123y fixup 3): it
 * played, and the conversation is over — no window opens on it.
 */
static bool finish_note_ex(bool *delivered_out, bool *token_out)
{
    bool delivered;
    if (token_out) {
        *token_out = false;
    }
#if HOLD_NOTES
    if (s_rec) {
        bool fed = false, interrupted = false;
        delivered = false;
        if (s_live && s_sent == s_rec_n) {
            muse_hatch_turn_end();   /* before the chirp, which takes ~90 ms */
            fed = true;
        }
        muse_audio_chirp(0);
        if (s_live && !fed) {
            /* Hatch is behind (still connecting, say): the rest from the kept note. */
            muse_state_set_mode(MUSE_MODE_THINKING);
            muse_state_set_caption("SENDING VOICE NOTE");
            fed = feed_rest(s_rec, s_rec_n, &s_sent, false) == FED;
            if (!fed) {
                muse_hatch_turn_cancel();
            }
        }
        bool closed = false;
        if (fed) {
            interrupted = hatch_reply_impl(&delivered, false, false, NULL, &closed);
        }
        if (delivered || interrupted || closed) {
            /* A closed follow-up take drops too (1123y): the
             * owner ended the conversation, so holding its words
             * to be answered later would be wrong. */
            drop_rec();
        } else {
            hold_rec(s_tried);
        }
        if (delivered_out) {
            *delivered_out = delivered;
        }
        bool token = fed && !interrupted && muse_hatch_turn_reply_close_token();
        if (token) {
            ESP_LOGI(TAG, "follow-up: closed by reply token");
        }
        if (token_out) {
            *token_out = token;
        }
        return interrupted;
    }
#endif
    muse_hatch_turn_end();   /* before the chirp, which takes ~90 ms */
    muse_audio_chirp(0);
    bool interrupted = hatch_reply(&delivered, false);
    bool token = !interrupted && muse_hatch_turn_reply_close_token();
    if (token) {
        ESP_LOGI(TAG, "follow-up: closed by reply token");
    }
    if (delivered_out) {
        *delivered_out = delivered;
    }
    if (token_out) {
        *token_out = token;
    }
    return interrupted;
}

static bool finish_note(void)
{
    return finish_note_ex(NULL, NULL);
}

static bool can_record(void);
static void note_toggled(bool on);

#if CONFIG_MUSE_WAKE
typedef enum {
    WAKE_REC_OK,        /* speech heard and ended (quiet, press, or the cap) */
    WAKE_REC_NOSPEECH,  /* nobody said anything: discard locally, send nothing */
    WAKE_REC_GAVEUP,    /* Hatch failed the live turn midway */
    WAKE_REC_ERROR,     /* capture failed, or Hatch failed with no kept note */
    WAKE_REC_CANCELLED, /* a press before any speech: the owner cancelled
                         * on purpose — discarded like NOSPEECH, but the
                         * wake_turn flashes a hint so the press is seen */
} wake_rec_result_t;

/*
 * record() with a wake turn's endings. No press starts it, so the
 * sentence after the wake word is ended by the room going quiet
 * (muse_wake_vad), by a press (the owner taking over: what was
 * heard goes out, like a release) or by the same MAX_FRAMES cap.
 * A press before anything was heard is a cancel, not a send:
 * WAKE_REC_CANCELLED, discarded like NOSPEECH but hinted.
 * The capture and streaming machinery is record()'s own, unchanged.
 * A judge probe's transcript is not captioned while it records:
 * the words are not known to be the owner's yet.
 */
static wake_rec_result_t record_wake(bool judge)
{
    muse_state_set_mode(MUSE_MODE_LISTENING);
    muse_state_set_progress(0);
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    send_dsp_note_begin();   /* fresh noise estimate for this turn (1123r) */
#endif
    s_rec_n = s_sent = 0;
    s_live = s_tried = false;
    if (!s_rec || (muse_hatch_ready() && !s_held_count)) {
        go_live();
    }
    muse_state_set_caption(s_live ? "LISTENING..." : "RECORDING...");
    bool heard = false, ok = true;
    bool gave_up = false;   /* Hatch failed this turn: a press would keep the note */
    char text[96];
    rec_stats_t st = { 0 };

    size_t n = s_pre_fill * MUSE_AUDIO_CHUNK;
    take_pre(&st, MUSE_LOW_MEM ? PRE_CHUNKS : s_pre_fill);
    muse_wake_vad_t vad;
    muse_wake_vad_reset(&vad);
    size_t stop_at = MAX_FRAMES;
    bool stop_tail = false;
    wake_rec_result_t result = WAKE_REC_OK;
    while (n + MUSE_AUDIO_CHUNK <= stop_at) {
        if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
            ok = false;
            break;
        }
        muse_state_set_level(muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK));
        take(&st, s_chunk);
        muse_hatch_ev_t ev;
        while (s_live && (ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_HEARD && text[0]) {
                heard = true;
                if (!judge) {
                    muse_state_set_caption("%s", text);
                }
            } else if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                muse_hatch_turn_cancel();
                s_live = false;
                gave_up = true;
                if (!s_rec) {
                    ok = false;
                    muse_state_set_caption("%s", text);
                }
            }
        }
        n += MUSE_AUDIO_CHUNK;
        bool tick = n % (MUSE_AUDIO_CHUNK * 5) == 0;
        if (tick && s_rec && !s_live && !gave_up && !s_held_count && muse_hatch_ready()) {
            ESP_LOGI(TAG, "Muse in reach: streaming the note so far");
            go_live();
        }
        muse_state_set_progress((float)n / MAX_FRAMES);
        if (!heard && ok && tick) {
            muse_state_set_caption(s_live ? "LISTENING %.1fs" : "RECORDING %.1fs", (double)n / MUSE_AUDIO_RATE);
        }
        /* The wake turn's own endings. */
        if (!stop_tail && got_event(MUSE_PTT_DOWN)) {
            if (!vad.speech) {
                result = WAKE_REC_CANCELLED;   /* pressed before saying anything */
                break;
            }
            stop_tail = true;   /* a press ends it like a release: keep the tail */
            stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
        }
        muse_wake_vad_result_t vr = muse_wake_vad_feed(
            &vad, muse_audio_dbfs(s_chunk, MUSE_AUDIO_CHUNK),
            (uint32_t)(esp_timer_get_time() / 1000));
        if (vr == MUSE_WAKE_VAD_DONE_NOSPEECH) {
            result = WAKE_REC_NOSPEECH;
            break;
        }
        if (vr == MUSE_WAKE_VAD_DONE_SPEECH && !stop_tail) {
            stop_tail = true;
            stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
        }
    }
    take_pre(&st, s_pre_fill);
    muse_state_set_level(0);
    ESP_LOGI(TAG, "wake: recorded %.2fs (%d)", (double)n / MUSE_AUDIO_RATE, (int)result);
    if (result == WAKE_REC_NOSPEECH || result == WAKE_REC_CANCELLED) {
        return result;   /* before the !vad.speech fallthrough below,
                          * which would rename a press-cancel NOSPEECH */
    }
    if (!ok) {
        return WAKE_REC_ERROR;
    }
    if (gave_up) {
        return WAKE_REC_GAVEUP;
    }
    if (!vad.speech) {
        return WAKE_REC_NOSPEECH;   /* the cap ran out on a quiet room */
    }
    return WAKE_REC_OK;
}

/*
 * finish_note() for a judge probe. The differences are all the
 * silence contract: no chirp before the verdict (the reply itself
 * is the first sound a real conversation makes), and the note is
 * never held — a probe Muse couldn't judge now must not be
 * answered later, when nobody remembers waking it. *silent: the
 * probe ended without a word (discarded, unsent or failed).
 * Returns the reply's interrupted, like finish_note().
 */
static bool finish_note_judge(bool *silent)
{
    bool delivered = false, discarded = false;
    bool fed = false;
    if (s_live && s_sent == s_rec_n) {
        muse_hatch_turn_end();
        fed = true;
    }
    if (!fed) {
        muse_state_set_mode(MUSE_MODE_THINKING);
        fed = feed_rest(s_rec, s_rec_n, &s_sent, false) == FED;
        if (!fed) {
            muse_hatch_turn_cancel();
        }
    }
    bool interrupted = false;
    if (fed) {
        interrupted = hatch_reply_impl(&delivered, false, true, &discarded, NULL);
    }
    drop_rec();
    *silent = discarded || !fed;
    if (*silent) {
        printf("@wake.judge silent discarded=%d fed=%d\n", discarded ? 1 : 0, fed ? 1 : 0);
        fflush(stdout);
    }
    return interrupted;
}

/* Back to exactly how the gadget was, without a sound or a word:
 * no poke (the standby clock keeps the time it already had), no
 * caption, the listening face gone. */
static void silent_idle(void)
{
    muse_state_set_progress(0);
    muse_state_set_level(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
    muse_state_set_caption("%s", "");
}

/*
 * One wake-word detection, consumed here (the voice task is the
 * mic's owner). Direct mode is a press that never happened: the
 * sentence after the wake word goes out as a note and the reply
 * plays. Judge mode sends it as a probe instead: conversation if
 * it was for the gadget, silence if it wasn't. Returns the press
 * flow's pending_down: a press interrupted the reply and starts
 * a note of its own.
 */
/* A wake turn that ends silently hands the screen back the way
 * it found it: if the poke lifted the screen saver to listen,
 * ask for it back at once instead of leaving the screen awake
 * for a whole fresh idle timeout. (Asleep is never a pre-wake
 * state — the gate is shut while asleep — so there is no screen
 * state beyond the saver to restore.) */
static void silent_idle_back(bool was_standby)
{
    silent_idle();
    if (was_standby) {
        muse_state_request_standby_now();
    }
}

static bool wake_turn(void)
{
    bool judge = muse_settings_wake_mode() == MUSE_WAKE_MODE_JUDGE;
    printf("@wake.turn %s\n", judge ? "judge" : "direct");
    fflush(stdout);
    bool was_standby = muse_state_standby();
    muse_state_poke();   /* the poke is what lifts the standby: its "due" drops */
    muse_state_set_asleep(false);
    if (judge && (s_held_count || !muse_hatch_ready())) {
        /* A probe needs a clean run at Muse: saved notes still
         * waiting would take the arm for their own turn, and a
         * probe that can't be judged now must not become a note
         * that's answered later. Degrade to a direct turn — the
         * owner did say the wake word. */
        ESP_LOGI(TAG, "wake: judge degraded to direct (held=%d, ready=%d)",
                 s_held_count, muse_hatch_ready());
        judge = false;
    }
    if (!can_record()) {
        return false;   /* can_record already captioned why */
    }
    if (judge) {
        muse_hatch_turn_arm_judge(MUSE_WAKE_JUDGE_MESSAGE);
    }
    note_toggled(true);
    wake_rec_result_t r = record_wake(judge);
    note_toggled(false);
    if (r == WAKE_REC_NOSPEECH || r == WAKE_REC_CANCELLED) {
        muse_hatch_turn_cancel();   /* also clears a judge arm that never fired */
        drop_rec();
        silent_idle_back(was_standby);
        if (r == WAKE_REC_CANCELLED) {
            /* The discard itself stays silent — nothing is sent —
             * but a deliberate press must not feel ignored: flash
             * the hint (it renders as 已取消 in the Chinese UI). */
            muse_state_set_hint("CANCELLED");
        }
        return false;
    }
    if (r == WAKE_REC_ERROR) {
        muse_hatch_turn_cancel();   /* a live turn may be open; leave nothing behind */
        drop_rec();
        go_idle("MICROPHONE ERROR - TRY AGAIN");
        return false;
    }
    if (judge) {
        if (r == WAKE_REC_GAVEUP || !s_tried) {
            /* The live turn failed, or never started: nothing may
             * be held or sent later. End it silently. */
            muse_hatch_turn_cancel();
            drop_rec();
            silent_idle_back(was_standby);
            printf("@wake.judge silent gaveup=%d tried=%d\n",
                   r == WAKE_REC_GAVEUP ? 1 : 0, s_tried ? 1 : 0);
            fflush(stdout);
            return false;
        }
        bool silent = false;
        bool interrupted = finish_note_judge(&silent);
        if (silent) {
            silent_idle_back(was_standby);
            return false;
        }
        if (!interrupted && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
            muse_state_make_happy();
            go_idle("");
        }
        return interrupted;
    }
    bool interrupted = finish_note();
    if (!interrupted && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
        muse_state_make_happy();
        go_idle("");
    }
    return interrupted;
}
#endif /* CONFIG_MUSE_WAKE */

typedef enum {
    FOLLOW_REC_OK,        /* speech heard and ended (quiet, or the cap) */
    FOLLOW_REC_NOSPEECH,  /* the window ran out on a quiet room: send nothing */
    FOLLOW_REC_CANCELLED, /* a press: the take is discarded, the window closes */
    FOLLOW_REC_GAVEUP,    /* Hatch failed the live turn midway */
    FOLLOW_REC_ERROR,     /* capture failed, or Hatch failed with no kept note */
} follow_rec_result_t;

/*
 * record_wake() with the follow-up window's endings (1123v). The
 * capture and streaming machinery is record()'s own, unchanged;
 * what differs is how the take starts and ends:
 *  - it starts just after a reply played, so the first
 *    SETTLE_CHUNKS of capture are the reply's own tail in the
 *    room and are dropped — as a barge-in note drops them — and
 *    the VAD never sees them;
 *  - nobody presses to start it, so the window (muse_follow_core
 *    over the wake VAD) ends it: speech then quiet sends, the
 *    window running out on a quiet room sends nothing;
 *  - a press at any point discards the take and closes the
 *    window. A wake turn reads a press after speech as a release;
 *    the window is the owner's conversation to leave, and the
 *    press is how they leave it.
 * The take that sends goes through finish_note() like any note.
 */
static follow_rec_result_t record_followup(void)
{
    muse_state_set_mode(MUSE_MODE_LISTENING);
    muse_state_set_progress(0);
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    send_dsp_note_begin();   /* fresh noise estimate for this turn (1123r) */
#endif
    s_rec_n = s_sent = 0;
    s_live = s_tried = false;
    /* This take is a window take (1123y): arm it immediately
     * before each go_live, so the arm is always paired with
     * this take's own begin and no other. A take that never
     * goes live is never armed: if it ends up held for later,
     * its replay is an ordinary note turn, and no arm is left
     * behind for an unrelated press turn to consume. */
    if (!s_rec || (muse_hatch_ready() && !s_held_count)) {
        muse_hatch_turn_arm_followup();
        go_live();
    }
    muse_state_set_caption("STILL LISTENING...");
    bool heard = false, ok = true;
    bool spoke = false;     /* this take has had speech (the VAD's own
                             * flag would do today; a flag of our own
                             * keeps the ending independent of its
                             * internals, and of the CYCLE resets) */
    bool gave_up = false;   /* Hatch failed this turn: the note is kept */
    char text[96];
    rec_stats_t st = { 0 };

    size_t n = s_pre_fill * MUSE_AUDIO_CHUNK;
    take_pre(&st, MUSE_LOW_MEM ? PRE_CHUNKS : s_pre_fill);
    muse_wake_vad_t vad;
    muse_wake_vad_reset(&vad);
    muse_follow_t fol;
    muse_follow_reset(&fol, (uint32_t)CONFIG_MUSE_FOLLOWUP_WINDOW_S * 1000,
                      (uint32_t)(esp_timer_get_time() / 1000));
    int settle = SETTLE_CHUNKS;
    size_t stop_at = MAX_FRAMES;
    bool stop_tail = false;
    follow_rec_result_t result = FOLLOW_REC_OK;
    while (n + MUSE_AUDIO_CHUNK <= stop_at) {
        if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
            ok = false;
            break;
        }
        muse_state_set_level(muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK));
        if (settle) {
            settle--;
            /* The reply's tail is still in the room: this chunk is
             * dropped, not taken. A press is still a press, though. */
            if (got_event(MUSE_PTT_DOWN)) {
                result = FOLLOW_REC_CANCELLED;
                break;
            }
            continue;
        }
        take(&st, s_chunk);
        muse_hatch_ev_t ev;
        while (s_live && (ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_HEARD && text[0]) {
                heard = true;
                muse_state_set_caption("%s", text);
            } else if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                muse_hatch_turn_cancel();
                s_live = false;
                gave_up = true;
                if (!s_rec) {
                    ok = false;
                    muse_state_set_caption("%s", text);
                }
            }
        }
        n += MUSE_AUDIO_CHUNK;
        bool tick = n % (MUSE_AUDIO_CHUNK * 5) == 0;
        if (tick && s_rec && !s_live && !gave_up && !s_held_count && muse_hatch_ready()) {
            ESP_LOGI(TAG, "Muse in reach: streaming the note so far");
            muse_hatch_turn_arm_followup();   /* paired with this begin, as at the take's start */
            go_live();
        }
        if (vad.speech) {
            muse_state_set_progress((float)n / MAX_FRAMES);
        } else {
            uint32_t waited = (uint32_t)(esp_timer_get_time() / 1000) - fol.start_ms;
            muse_state_set_progress(fol.window_ms ? (float)waited / (float)fol.window_ms : 1);
        }
        if (!heard && ok && tick && !vad.speech) {
            muse_state_set_caption("STILL LISTENING...");
        }
        /* The window's own endings, decided by the pure core. A
         * press is a press in the tail too: the VAD ended the
         * sentence, not the owner, so a press while the tail
         * runs still means "throw it away" — the core gives the
         * discard precedence over the send the tail is finishing. */
        bool pressed = got_event(MUSE_PTT_DOWN);
        muse_wake_vad_result_t vr = muse_wake_vad_feed(
            &vad, muse_audio_dbfs(s_chunk, MUSE_AUDIO_CHUNK),
            (uint32_t)(esp_timer_get_time() / 1000));
        if (vad.speech) {
            spoke = true;
        }
        muse_follow_result_t fr = muse_follow_feed(
            &fol, vr, vad.speech, pressed,
            (uint32_t)(esp_timer_get_time() / 1000));
        if (fr == MUSE_FOLLOW_DISCARDED) {
            result = FOLLOW_REC_CANCELLED;
            break;
        }
        if (fr == MUSE_FOLLOW_EXPIRED) {
            result = FOLLOW_REC_NOSPEECH;
            break;
        }
        if (fr == MUSE_FOLLOW_CYCLE) {
            muse_wake_vad_reset(&vad);
        }
        if (fr == MUSE_FOLLOW_SEND && !stop_tail) {
            stop_tail = true;   /* keep the capture-lag tail, like a release */
            stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
        }
    }
    take_pre(&st, s_pre_fill);
    muse_state_set_level(0);
    ESP_LOGI(TAG, "follow-up: recorded %.2fs (result %d)", (double)n / MUSE_AUDIO_RATE, (int)result);
    if (result == FOLLOW_REC_NOSPEECH || result == FOLLOW_REC_CANCELLED) {
        return result;
    }
    if (!ok) {
        return FOLLOW_REC_ERROR;
    }
    if (gave_up) {
        return FOLLOW_REC_GAVEUP;
    }
    if (!spoke) {
        return FOLLOW_REC_NOSPEECH;   /* the recording cap ran out on a quiet room */
    }
    return FOLLOW_REC_OK;
}

/*
 * The conversation the follow-up window makes (1123v): after a
 * press-started turn's reply has played, open the window; while
 * the owner keeps answering inside it, the turns chain. The
 * chain ends when a window runs out quiet, a press throws a take
 * away (or stops a reply — that press starts its own note
 * through the returned pending_down, as any barge-in does), a
 * take fails, or a note ends up saved for later instead of
 * answered: no reply was heard, so there is nothing to follow
 * up. A reply that is the closing sentence itself (fixup 3)
 * ends it too — from the far side, by agreement. Returns
 * pending_down for the caller, like finish_note().
 */
static bool followup_chain(void)
{
    for (;;) {
        if (!muse_settings_followup_on()) {
            return false;   /* switched off mid-conversation (1123y): no new window opens */
        }
        if (!can_record()) {
            return false;   /* can_record captioned why; the window simply doesn't open */
        }
        note_toggled(true);
        follow_rec_result_t r = record_followup();
        note_toggled(false);
        if (r == FOLLOW_REC_NOSPEECH) {
            muse_hatch_turn_cancel();
            drop_rec();
            go_idle("");
            return false;
        }
        if (r == FOLLOW_REC_CANCELLED) {
            muse_hatch_turn_cancel();
            drop_rec();
            go_idle("");
            muse_state_set_hint("CANCELLED");
            return false;
        }
        if (r == FOLLOW_REC_ERROR) {
            muse_hatch_turn_cancel();   /* a live turn may be open; leave nothing behind */
            drop_rec();
            go_idle("MICROPHONE ERROR - TRY AGAIN");
            return false;
        }
        bool delivered = false;
        bool token = false;
        bool interrupted = finish_note_ex(&delivered, &token);
        pre_reset();
        if (interrupted) {
            return true;
        }
        if (!delivered || token) {
            /* No reply, or the reply was the closing sentence
             * itself (fixup 3): the chain ends either way. */
            return false;
        }
    }
}

/*
 * Whether a press can record: Hatch within reach, or (HOLD_NOTES) set up
 * with room to save the note. If not, the caption says why.
 */
static bool can_record(void)
{
    if (!muse_wifi_connected()) {
        muse_wifi_apply();   /* retry now, not after the backoff */
    }
    bool ready = muse_hatch_ready();
#if HOLD_NOTES
    muse_hatch_status_t st;
    muse_hatch_status(&st);
    if (st.state == MUSE_HATCH_NOT_SET) {
        go_idle("SET UP MUSE FIRST");
        return false;
    }
    if ((!ready || s_held_count) && s_held_count >= HELD_MAX) {
        go_idle("NOTES STILL WAITING TO SEND");
        return false;
    }
    if (ready && s_held_count) {
        s_next_send_us = 0;   /* the saved ones go first, right after */
    }
    s_rec = heap_caps_malloc(MAX_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_rec) {
        ESP_LOGE(TAG, "no memory to keep a note");
    }
#endif
    if (!ready && !s_rec) {
        go_idle(not_ready_reason());
        return false;
    }
    return true;
}

#if CONFIG_MUSE_REALTIME_VOICE
/* Calls: how far the speaker runs behind a write, and how long the mic stays
 * shut after Muse's voice stops (these boards have no echo cancellation). */
#define CALL_SPEAKER_LAG_US 120000
#define CALL_TAIL_US 300000
#define CALL_END_WAIT_US (20LL * 1000000)   /* hung up: wait this long for the call to wind down */
#define CALL_RELEASE_US 120000            /* bounded capture lag, as for voice notes */

typedef struct {
    bool ptt, held, live, hung_up, server_hold, awaiting;
    unsigned press;
    uint32_t input_epoch;
    int64_t give_up, release_until;
    size_t release_frames;
    muse_vc_gate_t gate;
} call_ui_t;

static void call_view(muse_voice_view_t view);

static void finish_release(call_ui_t *c)
{
    if (!c->release_until) return;
    c->release_until = 0;
    c->release_frames = 0;
    muse_voice_call_set_talking(false);
}

/* Every edge matters: UP begins a bounded capture tail, whereas DOWN starts
 * a new press epoch. A read crossing DOWN must never enter that new press. */
static void call_input(call_ui_t *c)
{
    muse_input_event_t ev;
    if (c->input_epoch != muse_input_call_epoch()) c->hung_up = true;
    while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
        muse_state_poke();
        muse_input_clear_call_pending(ev.mark);   /* in the call now, or dropped */
        if (ev.epoch != c->input_epoch) continue;
        if (c->hung_up) continue;
        if (ev.type == MUSE_PTT_END_CALL || (!c->ptt && ev.type == MUSE_PTT_DOWN)) {
            c->hung_up = true;
        } else if (c->ptt && ev.type == MUSE_PTT_DOWN) {
            finish_release(c);   /* old press closes before the new one opens */
            ++c->press;
            c->held = true;
            muse_voice_call_set_talking(true);
            muse_vc_gate_init(&c->gate, false, 0);
            c->awaiting = false;
        } else if (c->ptt && ev.type == MUSE_PTT_UP && c->held) {
            c->held = false;
            muse_state_set_level(0);
            call_view(c->live ? MUSE_VOICE_VIEW_THINKING : MUSE_VOICE_VIEW_CONNECTING);
            if (c->server_hold) {
                muse_voice_call_set_talking(false);
            } else {
                c->release_until = esp_timer_get_time() + CALL_RELEASE_US;
                c->release_frames = TAIL_FRAMES;
            }
        }
    }
    if (atomic_load(&s_shutdown) || c->input_epoch != muse_input_call_epoch()) c->hung_up = true;
    if (c->release_until && (c->hung_up || c->server_hold ||
        esp_timer_get_time() >= c->release_until)) finish_release(c);
    if (c->hung_up && !c->give_up) {
        c->held = false;
        c->give_up = esp_timer_get_time() + CALL_END_WAIT_US;
        muse_voice_call_end();
        muse_state_set_level(0);
        call_view(MUSE_VOICE_VIEW_ENDING);
        muse_state_set_caption("HANGING UP...");
    }
}

static void call_view(muse_voice_view_t view)
{
    atomic_store(&s_call_view, view);
    muse_mode_t mode = MUSE_MODE_THINKING;
    if (view == MUSE_VOICE_VIEW_LISTENING) mode = MUSE_MODE_LISTENING;
    else if (view == MUSE_VOICE_VIEW_SPEAKING) mode = MUSE_MODE_SPEAKING;
    else if (view == MUSE_VOICE_VIEW_READY) mode = MUSE_MODE_IDLE;
    muse_state_set_mode(mode);
}

/* One read/write per pass paces the shared duplex bus. PTT admits the held
 * interval plus a bounded capture-lag tail; never idle pre-roll or a block
 * crossing into a different press. */
static void run_call(bool ptt, size_t waking_chunks)
{
    EXT_RAM_BSS_ATTR static int16_t out[MUSE_AUDIO_CHUNK];   /* PSRAM: see s_chunk */
    static const int16_t silence[MUSE_AUDIO_CHUNK];
    char text[96] = "";
    call_ui_t c = { .ptt = ptt, .held = ptt, .input_epoch = s_press_input_epoch };
    muse_vc_gate_init(&c.gate, false, ptt ? 0 : CALL_TAIL_US);
    bool ended = false;
    atomic_store(&s_ptt_call, ptt);
    call_view(MUSE_VOICE_VIEW_CONNECTING);
    muse_input_clear_call_pending(s_press_mark);
    if (atomic_load(&s_shutdown) || c.input_epoch != muse_input_call_epoch()) {
        atomic_store(&s_call_view, MUSE_VOICE_VIEW_NONE);
        atomic_store(&s_ptt_call, false);
        if (!atomic_load(&s_shutdown)) go_idle("INPUT LOST - PRESS AGAIN");
        return;
    }
    muse_state_set_level(0);
    muse_state_set_progress(0);
    muse_state_set_caption("CONNECTING TO MUSE...");
    if (ptt) {
        muse_voice_call_start_ptt();
        /* These were captured while this waking press was held. Enqueue
         * them before UP, so release drains them like other captured input. */
        for (size_t i = 0; i < waking_chunks && !atomic_load(&s_shutdown) &&
             c.input_epoch == muse_input_call_epoch(); i++) {
            pre_get(i, s_chunk);
            c.awaiting |= muse_voice_call_audio(s_chunk, MUSE_AUDIO_CHUNK);
        }
    } else muse_voice_call_start();
    while (!ended) {
        call_input(&c);
        unsigned press = c.press;
        bool capture_window = c.held || c.release_until;
        bool captured = muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) == ESP_OK;
        call_input(&c);   /* UP permits the last syllable; DOWN invalidates this read */
        int64_t now = esp_timer_get_time();
        muse_voice_call_ev_t ev;
        while ((ev = muse_voice_call_event(text, sizeof(text))) != MUSE_VOICE_CALL_EV_NONE) {
            switch (ev) {
            case MUSE_VOICE_CALL_EV_READY:
                c.live = true;
                muse_state_set_caption(ptt ? "HOLD YELLOW TO TALK" : "IN A CALL - PRESS TO HANG UP");
                break;
            case MUSE_VOICE_CALL_EV_HEARD:
                muse_state_set_caption("\"%s\"", text);
                break;
            case MUSE_VOICE_CALL_EV_REPLY:
                muse_state_set_caption("%s", text);
                break;
            case MUSE_VOICE_CALL_EV_HOLD:
                c.server_hold = true;
                finish_release(&c);
                muse_state_set_caption("ONE MOMENT...");
                break;
            case MUSE_VOICE_CALL_EV_RESUME:
                c.server_hold = false;
                break;
            case MUSE_VOICE_CALL_EV_ENDED:
                ended = true;
                break;
            default:
                break;
            }
            if (ended) break;
        }
        if (ended) break;
        muse_voice_call_ptt_status_t status = {0};
        if (ptt) {
            muse_voice_call_ptt_status(&status);
            c.live = status.live;
            c.server_hold = status.hold;
            if (c.server_hold || (c.release_until && esp_timer_get_time() >= c.release_until)) finish_release(&c);
        }
        bool mic = captured && !c.hung_up && !c.server_hold && c.input_epoch == muse_input_call_epoch();
        if (ptt) mic = mic && capture_window && (c.held || c.release_until) && press == c.press && status.capture;
        else mic = mic && c.live && muse_vc_gate_mic_open(&c.gate, now);
        if (mic) mic = muse_voice_call_audio(s_chunk, MUSE_AUDIO_CHUNK);
        if (ptt && mic) {
            c.awaiting = true;
            if (c.release_until) {
                c.release_frames = c.release_frames > MUSE_AUDIO_CHUNK ? c.release_frames - MUSE_AUDIO_CHUNK : 0;
                if (!c.release_frames) finish_release(&c);
            }
        }
        bool show_mic = mic && c.live && (!ptt || c.held);
        float mic_level = show_mic ? muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK) : 0;
        if (s_monitor) s_monitor_db = show_mic ? muse_audio_dbfs(s_chunk, MUSE_AUDIO_CHUNK) : -100.0f;
        bool flushed = false;
        size_t n = c.hung_up || (ptt && (c.held || c.release_until)) ? 0 :
            muse_voice_call_read(out, MUSE_AUDIO_CHUNK, &flushed);
        if (flushed) muse_vc_gate_flush(&c.gate, now);
        if (n) {
            muse_vc_gate_playout(&c.gate, out, n, now, CALL_SPEAKER_LAG_US);
            muse_audio_write(out, n);
        } else {
            muse_audio_write(silence, MUSE_AUDIO_CHUNK);
        }
        bool speaking = !muse_vc_gate_mic_open(&c.gate, now) && !(ptt && (c.held || c.release_until));
        if (ptt && !c.held && !status.sending &&
            ((!status.heard && !status.reply_open) || (status.reply_done && !speaking))) c.awaiting = false;
        if (ptt && (status.heard || status.reply_open) && !status.reply_done) c.awaiting = true;
        muse_voice_view_t view = c.hung_up ? MUSE_VOICE_VIEW_ENDING :
            !c.live ? MUSE_VOICE_VIEW_CONNECTING :
            c.server_hold ? MUSE_VOICE_VIEW_THINKING :
            ptt && c.held ? (mic ? MUSE_VOICE_VIEW_LISTENING : MUSE_VOICE_VIEW_THINKING) :
            speaking ? MUSE_VOICE_VIEW_SPEAKING :
            !ptt ? (muse_voice_call_working() ? MUSE_VOICE_VIEW_WORKING : MUSE_VOICE_VIEW_LISTENING) :
            c.release_until || c.awaiting || status.sending ? MUSE_VOICE_VIEW_THINKING :
            status.working ? MUSE_VOICE_VIEW_WORKING : MUSE_VOICE_VIEW_READY;
        if (ptt && view == MUSE_VOICE_VIEW_READY && muse_voice_call_view() != view) {
            muse_state_set_caption("HOLD YELLOW TO TALK");
        }
        /* level also animates the mouth; only LISTENING displays the meter.
         * Clear before changing modes so speaker level cannot cross into it. */
        if (muse_voice_call_view() != view) muse_state_set_level(0);
        call_view(view);
        muse_state_set_level(view == MUSE_VOICE_VIEW_SPEAKING ? (n ? muse_audio_level(out, n) : 0) :
                             view == MUSE_VOICE_VIEW_LISTENING ? mic_level : 0);
        if (ptt && status.overflow) muse_state_set_caption("MIC BUFFER FULL - RELEASE AND RETRY");
        else if (ptt && status.reply_lost) muse_state_set_caption("REPLY MISSED - HOLD TO TRY AGAIN");
        if (c.hung_up && now > c.give_up) break;
    }
    finish_release(&c);
    /* ENDED closes the network, not the speaker queue. Drain its bounded
     * tail without reopening the mic; a new press only interrupts this tail. */
    if (ended && !c.hung_up && !(ptt && c.held)) {
        int64_t until = esp_timer_get_time() + 2000000;
        while (esp_timer_get_time() < until) {
            muse_input_event_t input;
            bool stop = false;
            while (xQueueReceive(s_queue, &input, 0) == pdTRUE) {
                muse_state_poke();
                muse_input_clear_call_pending(input.mark);   /* dropped: it only interrupts the tail */
                stop |= input.type == MUSE_PTT_DOWN || input.type == MUSE_PTT_END_CALL;
            }
            if (stop || atomic_load(&s_shutdown)) break;
            bool flushed;
            size_t n = muse_voice_call_read(out, MUSE_AUDIO_CHUNK, &flushed);
            if (!n) break;
            muse_state_set_level(0);
            call_view(MUSE_VOICE_VIEW_SPEAKING);
            muse_state_set_level(muse_audio_level(out, n));
            muse_audio_write(out, n);
        }
    }
    muse_audio_write(silence, MUSE_AUDIO_CHUNK);
    muse_state_set_level(0);
    s_monitor_db = -100.0f;
    if (!atomic_load(&s_shutdown)) go_idle(ended && text[0] ? text : "CALL ENDED");
    atomic_store(&s_call_view, MUSE_VOICE_VIEW_NONE);
    atomic_store(&s_ptt_call, false);
}
#endif

/* While a toggled note records, the buttons treat talk as held: no menu or sleep. */
static void note_toggled(bool on)
{
#if NOTE_TOGGLE
    muse_input_note_toggled(on);
#else
    (void)on;
#endif
}

static void voice_task(void *arg)
{
    bool pending_down = false;
    muse_audio_selftest();
    for (;;) {
        bool wake = false;
        if (!pending_down) {
            muse_input_event_t ev;
            bool asleep = muse_state_asleep();
            bool battery = muse_state_on_battery();
            bool rest = asleep && battery && !s_chirp && !s_mp3test && !s_loopback && !s_raw_capture;
#if HOLD_NOTES
            /* A press goes first: send_held() leaves it queued and returns
             * without backing off, so retrying before it's read would spin. */
            if (held_due() && !press_waiting()) {
                set_resting(false);   /* full power while it goes, even asleep */
                muse_wifi_power(MUSE_WIFI_FULL);
                pending_down = send_held(asleep);
                pre_reset();
                if (!pending_down && !asleep && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
                    muse_state_make_happy();
                    go_idle("");
                }
                continue;
            }
#endif
            set_resting(rest);
            /* On battery Wi-Fi rests with the codecs, and between turns dozes
             * between beacons as xiaozhi's idle does; a press wakes it fully. */
            muse_wifi_power(rest ? MUSE_WIFI_REST : battery ? MUSE_WIFI_DOZE : MUSE_WIFI_FULL);
            if (rest) {
                /* Wait for waking, USB power or a bench request without
                 * polling (the timeout is only a backstop, or a look for
                 * Wi-Fi to send saved notes), so the CPU can stay asleep. */
                muse_state_wait_awake(s_waiting ? HELD_POLL_MS : REST_BACKSTOP_MS);
                continue;
            }
            if (s_chirp) {
                s_chirp = false;
                muse_audio_chirp(1);
                pre_reset();
            }
            if (s_mp3test) {
                s_mp3test = false;
                int16_t *pcm = NULL;
                size_t n = muse_hatch_mp3_selftest(&pcm);
                for (size_t i = 0; i < n; i += MUSE_AUDIO_CHUNK) {
                    muse_audio_write(pcm + i, n - i < MUSE_AUDIO_CHUNK ? n - i : MUSE_AUDIO_CHUNK);
                }
                free(pcm);
                pre_reset();
            }
            if (s_loopback) {
                s_loopback = false;
                muse_audio_loopback_test(muse_settings_volume());
                pre_reset();
            }
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
            if (s_raw_capture) {
                int seconds = s_raw_capture;
                s_raw_capture = 0;
                muse_audio_raw_capture(seconds);
                pre_reset();
            }
#endif
            /* A press goes first (a waking one too: it may only wake Muse). */
            muse_input_event_t next;
            if (xQueuePeek(s_queue, &next, 0) != pdTRUE && muse_hatch_incoming()) {
                /* Muse took long and has the answer now: light the screen, say it. */
                bool delivered;
                muse_state_set_asleep(false);
                muse_wifi_power(MUSE_WIFI_FULL);
                pending_down = hatch_reply(&delivered, true);
                pre_reset();
                if (!pending_down && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
                    muse_state_make_happy();
                    go_idle("");
                }
                continue;
            }
            /* A gadget-mode switch dismisses a hint left over from the
             * mode just left. Only hints go: replies are plain
             * captions and stay. */
            int gmode = muse_settings_gadget_mode();
            if (s_last_gmode >= 0 && gmode != s_last_gmode) {
                muse_state_expire_hint();
            }
            s_last_gmode = gmode;
            /* The 20 ms read paces this loop. */
            idle_capture();
#if CONFIG_MUSE_WAKE
            /* A wake-word detection starts a turn of its own —
             * unless a press is already queued (a real press wins).
             * Take, don't peek-and-leak: a detection the room has
             * moved past is simply spent. */
            if (xQueuePeek(s_queue, &ev, 0) != pdTRUE && muse_wake_take_trigger()) {
                pending_down = wake_turn();
                pre_reset();
                continue;
            }
#endif
            if (xQueueReceive(s_queue, &ev, 0) != pdTRUE) {
                continue;
            }
            muse_state_poke();
            if (ev.type != MUSE_PTT_DOWN || ev.epoch != muse_input_call_epoch()) {
                muse_input_clear_call_pending(ev.mark);
                continue;
            }
            s_press_input_epoch = ev.epoch;
            s_press_mark = ev.mark;
            s_press_us = ev.at_us;
            wake = ev.wake;
        }
        bool ptt = muse_voice_ptt_enabled();
        if (wake && ptt && !ptt_held_on_waking()) {
            /* A tap: it only woke Muse. A press posted since keeps its own mark. */
            muse_input_clear_call_pending(s_press_mark);
            continue;
        }
        if (wake && NOTE_TOGGLE) {
            continue;   /* a waking press only wakes: the next press starts the note */
        }
        note_result_t result = NOTE_CANCELLED;
        if (wake && !ptt) {
            /* A waking press only wakes until it qualifies as a note: no
             * readiness check, call, mode or caption change before that. */
            muse_input_clear_call_pending(s_press_mark);
            result = note_held(true, false);
            if (result != NOTE_ACCEPTED) {
                pre_reset();
                muse_state_set_level(0);
                if (result == NOTE_CAPTURE_ERROR && !atomic_load(&s_shutdown)
                    && muse_state_mode(NULL) != MUSE_MODE_OFF) {
                    go_idle("MICROPHONE ERROR - TRY AGAIN");
                }
                continue;
            }
        }
        if (atomic_load(&s_shutdown)) {
            pending_down = false;
            muse_input_clear_call_pending(s_press_mark);
            continue;
        }
        muse_wifi_power(MUSE_WIFI_FULL);
#if CONFIG_MUSE_REALTIME_VOICE
        if (ptt) {
            pending_down = false;
            if (muse_voice_call_ready()) run_call(true, wake ? s_pre_fill : 0);
            else {
                muse_input_clear_call_pending(s_press_mark);
                if (!muse_wifi_connected()) muse_wifi_apply();
                go_idle(not_ready_reason());
            }
            pre_reset();
            continue;
        }
#endif
        muse_input_clear_call_pending(s_press_mark);
        if (!can_record()) {
            pending_down = false;
            pre_reset();
            continue;
        }
        note_toggled(true);
        if (!wake) result = note_held(false, pending_down);
        pending_down = false;
        if (result != NOTE_ACCEPTED) {
            note_toggled(false);
            drop_rec();
            pre_reset();
            muse_state_set_level(0);
            if (atomic_load(&s_shutdown) || muse_state_mode(NULL) == MUSE_MODE_OFF) continue;
#if CONFIG_MUSE_REALTIME_VOICE && !CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && !CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
            /* Other boards retain tap-to-call beside holding for a note.
             * The 1.75C gadget is the exception: tap-to-call is sealed
             * off there (Hugh, 2026-11-22: the realtime call is too
             * rough to use, parked for later; corrected the same day —
             * only the dial goes, the voice mode itself with
             * hold-to-talk and spoken replies stays). On the gadget a
             * tap falls through to too_short(), which tells the user to
             * hold to talk. Unsealing is dropping the board from this
             * condition. In text mode a tap must not start a call
             * either: same fall-through. */
            if (result == NOTE_TAP && muse_settings_gadget_mode() == MUSE_GADGET_MODE_CALL
                && s_press_input_epoch == muse_input_call_epoch()
                && muse_voice_call_ready()) {
                run_call(false, 0);
                pre_reset();
                continue;
            }
#endif
            if (result == NOTE_CAPTURE_ERROR) go_idle("MICROPHONE ERROR - TRY AGAIN");
            else if (result == NOTE_CANCELLED) go_idle("");
            else too_short();
            continue;
        }
        char why[96];
        bool ok = record(why, sizeof(why));
        note_toggled(false);
        if (!ok) {
            pre_reset();
            go_idle(why);   /* Hatch failed it while recording */
            continue;
        }
        bool delivered = false;
        bool token = false;
        pending_down = finish_note_ex(&delivered, &token);
        pre_reset();
        if (!pending_down && delivered && !token && muse_settings_followup_on()) {
            /* The reply played and nobody pressed: keep listening
             * for the next sentence (1123v), while the owner's
             * continuous-conversation setting allows it (1123y —
             * off is one press, one sentence) and the reply was
             * not the closing sentence itself (fixup 3 — it ends
             * the conversation it signs off). Outside the window
             * nothing changes — this is the only way in. */
            pending_down = followup_chain();
            pre_reset();
        }
        if (!pending_down && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
            muse_state_make_happy();
            go_idle("");
        }
    }
}

esp_err_t muse_voice_start(QueueHandle_t queue)
{
    s_queue = queue;
    s_pre = heap_caps_malloc(PRE_CAP_CHUNKS * sizeof(pre_chunk_t), MUSE_BIG_CAPS);
    if (!s_pre || muse_audio_init(muse_settings_volume(), muse_settings_mic_gain()) != ESP_OK) {
        muse_state_set_mode(MUSE_MODE_ERROR);
        muse_state_set_caption("AUDIO INIT FAILED");
        return ESP_FAIL;
    }
    /* Stack in PSRAM if there is any (this task never writes flash) to spare internal RAM for Wi-Fi/BLE. */
    if (xTaskCreatePinnedToCoreWithCaps(voice_task, "muse_voice", 6144, NULL, 6, NULL, MUSE_AUDIO_CORE,
                                        MUSE_BIG_CAPS) != pdPASS) {
        /* Without the task nothing would ever rest the codecs, which
         * muse_audio_init() left open: on the Watcher that's ~33 mA. */
        muse_audio_power(false);
        muse_state_set_mode(MUSE_MODE_ERROR);
        muse_state_set_caption("AUDIO INIT FAILED");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void muse_voice_set_monitor(bool on)
{
    s_monitor_db = -100.0f;
    s_monitor = on;
}

float muse_voice_monitor_db(void)
{
    return s_monitor_db;
}

void muse_voice_request_chirp(void)
{
    s_chirp = true;
    muse_state_nudge();
}

void muse_voice_request_loopback(void)
{
    s_loopback = true;
    muse_state_nudge();
}

void muse_voice_request_raw_capture(int seconds)
{
    if (seconds < 1) seconds = 1;
    if (seconds > 10) seconds = 10;
    s_raw_capture = seconds;
    muse_state_nudge();
}

void muse_voice_request_mp3test(void)
{
    s_mp3test = true;
    muse_state_nudge();
}

bool muse_voice_resting(void)
{
    return s_resting;
}

bool muse_voice_notes_waiting(void)
{
    return s_waiting;
}
