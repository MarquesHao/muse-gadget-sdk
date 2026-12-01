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

/*
 * The Muse chat session: one HTTP-over-Noise connection to the VM (the transport
 * Home Link uses: TLS, WebSocket upgrade on /v1/noise, Noise handshake, then
 * multiplexed request streams), and the push-to-talk turns that run over it.
 *
 * A turn:
 *   1. POST /api/voice/dictation, request body left open; the mic is streamed
 *      up as 24 kHz PCM16 while the button is held, then half-closed. The VM
 *      answers with NDJSON transcripts (cumulative partials, then a final).
 *   2. POST /chat/stream with the transcript. The reply arrives as events on
 *      the connection's long-lived POST /chat/subscribe stream: one or more
 *      assistant messages, each delta.message_start / text_append / message_done.
 *   3. Each finished message is shown at reading pace (see start_tts to
 *      speak it with a TTS API of your own; Muse doesn't speak gadget replies).
 * A turn has no explicit end event; like Sidekick, it settles once every
 * message is done and nothing has arrived for a few seconds. Speech waits
 * for that settle and then speaks only the turn's last message: a sender
 * that posts working notes before its answer would otherwise have each
 * one read aloud. The earlier messages are shown, never spoken.
 *
 * Everything network-side runs on one task. The voice task talks to it through
 * a command queue, a stream buffer of mic audio, an event queue (captions) and
 * a stream buffer of reply audio. A generation number tags each turn so that
 * events and audio of a cancelled turn are dropped.
 *
 * A typed turn (muse_hatch_text_turn, from the serial console) skips steps 1
 * and 3: the text goes to /chat/stream and the reply streams back to the
 * console as "@chat" lines instead of to the voice task.
 *
 * A realtime voice call (CONFIG_MUSE_REALTIME_VOICE, muse_voice_call.cpp)
 * runs on the same connection and task, on streams of its own (K_CALL,
 * K_END_CALL); this file only hands it their frames and polls it.
 */

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <strings.h>

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

extern "C" {
#include "cJSON.h"
#include "minimp3.h"
#include "muse_account_api.h"
#include "muse_link.h"
#include "muse_stt.h"
#include "muse_tts.h"
#include "muse_settings.h"
#include "muse_wifi.h"
}

/* muse_frames.c quiets the frame player while resolve_vm() borrows
 * the heap (see muse_frames.h). Weak: builds without the frame face
 * (e-ink UI, Voice PE) don't link muse_frames.c — there the hold is
 * simply absent and the lookup runs as it always did. Declared here
 * rather than via muse_frames.h, which pulls in lvgl.h. */
extern "C" __attribute__((weak)) bool muse_frames_hold(bool on);
#include "muse_chat_priv.h"
#include "muse_follow_core.h"
#include "muse_wake_core.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_REALTIME_VOICE
#include "muse_voice_call_priv.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#endif

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/PsaCryptoBackend.h>
#include <xplat/noise/core/ServiceCodec.h>

using namespace musegadgets::noise::core;

static const char *TAG = "muse_chat_session";

#define NOISE_PATH "/v1/noise"
#define NOISE_PORT 443
#define IO_TIMEOUT_US (15 * 1000000LL)

#define MIC_RATE 16000
#define DICT_RATE 24000
#define DICT_CHUNK_BYTES 8192              /* ~170 ms at 24 kHz, as hatch-test sends */
#define SCRATCH (64 * 1024)                /* inbound frames reassemble up to this */
#define NDJSON_LINE_MAX (16 * 1024)               /* one NDJSON line / the chat ack */
#define SUB_LINE_MAX (256 * 1024)          /* an event line grows its buffer up to this */
#define CHAT_PART (16 * 1024)              /* one body chunk of a long typed message */
#if CONFIG_MUSE_HATCH_COMPACT_BUFFERS       /* 2 MB of PSRAM: see its Kconfig help */
#define MP3_BUF (128 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 2)        /* 2 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 1)       /* 1 s of decoded reply */
#else
#define MP3_BUF (512 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 8)        /* 8 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 2)       /* 2 s of decoded reply */
#endif
#define MP3_HOLD (1441 + 4)               /* the largest MP3 frame and the next header */
#define MP3_POLL_ROOM (SCRATCH + 8192)     /* stop reading the socket below this much MP3 room */
static_assert(MP3_BUF > MP3_POLL_ROOM + MP3_HOLD, "reads would stall with the MP3 buffer empty");
#define EV_TEXT 72
#define CAPTION_TEXT 1024                  /* a message's text, for captions timed to its speech */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#define TEXT_MAX (32 * 1024)               /* the whole reply, kept for wheel review, in PSRAM */
#else
#define TEXT_MAX CAPTION_TEXT
#endif
/* The part of a message's kept text the automatic captions pace and show. */
#define CAPTION_LEN(text) strnlen((text), CAPTION_TEXT - 1)
#define SPEECH_CHARS_PER_S 14              /* until the speech's length is known */
#define TEXT_CHARS_PER_S 16                /* speaker off: reading pace, a little over speech */
#define TEXT_HOLD_S 2                      /* speaker off: how long a message's last lines stay up */
#define TTS_FIRST_BYTE_US (3 * 1000000LL)  /* a speech fetch with nothing in 3 s is given up on */
#define TTS_STALL_US (5 * 1000000LL)       /* one gone quiet mid-stream for 5 s is given up on */

#define PING_US (20 * 1000000LL)
#define DEAD_US (60 * 1000000LL)           /* nothing from the server, pongs included */
#define IDLE_CLOSE_US (10 * 60 * 1000000LL)
#define AUTO_RETRY_MIN_US (5 * 1000000LL)  /* connecting without a turn, after a failure */
#define AUTO_RETRY_MAX_US (120 * 1000000LL)
#define FINAL_TIMEOUT_US (15 * 1000000LL)  /* release -> final transcript */
#define REPLY_TIMEOUT_US (60 * 1000000LL)  /* chat posted -> first assistant message */
#define TURN_CAP_US (180 * 1000000LL)
#define SETTLE_US (3 * 1000000LL)          /* quiet period that ends a turn */
#define HOLD_CAP_US (60 * 1000000LL)       /* a held reply is spoken anyway after this, settle or not */
#define BUSY_HOLD_US (20 * 1000000LL)      /* how long a busy agent keeps it open */
#define TEXT_REPLY_TIMEOUT_US (5 * 60 * 1000000LL)   /* typed turns: agents can work a while */
#define TEXT_TURN_CAP_US (15 * 60 * 1000000LL)
#define TEXT_BUSY_HOLD_US (5 * 60 * 1000000LL)
#define DETACH_US (20 * 1000000LL)         /* acked, Muse working, no reply yet: say so, and free the device */
#define PENDING_US (30 * 60 * 1000000LL)   /* how long a detached request's reply is waited for */
#define PENDING_IDLE_US (10 * 1000000LL)   /* ... once Muse no longer says it's working */
/*
 * The VM's streaming dictation has no ASR behind it right now, so each press
 * goes to the chat as a voice note, the way the phone app sends them, and the
 * server transcribes it. Set to 0 to stream to /api/voice/dictation instead.
 */
#define VOICE_NOTE 1
#define NOTE_MAX_BYTES (MIC_RATE * 2 * 20) /* 20 s of 16 kHz PCM; Muse stops at 15 */
#define NOTE_PART_BYTES (DICT_CHUNK_BYTES / 4 * 3)   /* staged PCM that base64s to one body chunk */

#define MAX_MSGS 8

/* ---- Voice task <-> session task ---- */

enum cmd_type_t : uint8_t { CMD_CONNECT, CMD_FORGET, CMD_BEGIN, CMD_END, CMD_CANCEL, CMD_TEXT, CMD_TEXT_CANCEL, CMD_WAKE, CMD_INCOMING };

struct cmd_t {
    cmd_type_t type;
    uint32_t gen;
    char *text;              /* CMD_TEXT: malloc'd, freed by the session task */
};

struct ev_t {
    muse_hatch_ev_t type;
    uint32_t gen;
    char text[EV_TEXT];
};

static QueueHandle_t s_cmds, s_events;
static StreamBufferHandle_t s_in, s_out;
static std::atomic<uint32_t> s_gen{0};

/* The judge-probe arm (muse_hatch_turn_arm_judge): written by the
 * voice task just before it posts CMD_BEGIN, consumed by the next
 * voice turn_start. The flag's atomic exchange orders the string
 * copy before the session task reads it. */
static std::atomic<bool> s_arm_judge{false};
static char s_arm_note_msg[512];
/* The follow-up arm (muse_hatch_turn_arm_followup, 1123y): the
 * same one-shot pattern as the judge arm — written by the voice
 * task just before the window take's begin, consumed by the
 * next voice turn_start, cleared by turn_cancel. */
static std::atomic<bool> s_arm_followup{false};
static std::atomic<bool> s_resting{false};

/* ---- Connection ---- */

struct conn_t {
    esp_tls_t *tls;
    PsaCryptoBackend *crypto;
    ClientSession *session;
    uint8_t *ws, *rx, *tf, *sr, *svc, *env;   /* PSRAM scratch */
    int64_t next_id;
    int64_t sub_id;
    int64_t last_rx_us, last_ping_us, last_use_us;
};

static conn_t s_conn;
static bool s_connected;
static muse_hatch_vm_t s_vm;       /* cached per-VM credentials */
static bool s_vm_direct;           /* s_vm.vm_token is the device token itself */
static char s_host[MUSE_HOST_MAX + 1];
/* When to connect without a turn asking: once Wi-Fi is up, again with backoff
 * if that fails or the connection drops, not after an idle close. */
static int64_t s_auto_next_us;
static int64_t s_auto_backoff_us = AUTO_RETRY_MIN_US;

/* ---- Streams on the connection ---- */

enum kind_t : uint8_t { K_NONE, K_SUB, K_DICT, K_CHAT, K_TTS, K_CALL, K_END_CALL, K_PROBE };

struct stream_t {
    int64_t id;
    kind_t kind;
    int status;
    int msg;                 /* K_TTS: index into the turn's messages */
    char *line;              /* NDJSON line / buffered body */
    size_t cap;              /* line's size: NDJSON_LINE_MAX, grown for long event lines */
    size_t len;
    bool overflow;
};

#define MAX_STREAMS 6
static stream_t s_streams[MAX_STREAMS];

/* ---- The current turn ---- */

enum phase_t : uint8_t { P_IDLE, P_LISTEN, P_WAIT_FINAL, P_WAIT_REPLY };

enum tts_t : uint8_t { TTS_NONE, TTS_HELD, TTS_QUEUED, TTS_ACTIVE, TTS_FINISHED };

struct msg_t {
    char id[80];
    size_t len;              /* reply text length so far */
    char tail[128];          /* its last characters, for the caption */
    bool done;
    tts_t tts;
    uint32_t pcm_start;      /* where its speech starts in the reply audio */
    uint32_t pcm_frames;     /* estimated duration, refined as MP3 completes */
    uint32_t pcm_end;        /* final queued cursor, including the caption hold */
};

struct resampler_t {
    uint32_t step;           /* Q16 input samples per output sample */
    uint32_t pos;
    int16_t prev;
};

struct turn_t {
    phase_t phase;
    uint32_t gen;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    uint32_t review;         /* this turn's identity for reply review (typed turns all have gen 0) */
#endif
    bool text;               /* typed at the console: the reply goes there, unspoken */
    bool judge;              /* a seamless-wake judge probe: the note carries note_msg,
                              * and a sentinel reply is discarded at the settle */
    bool followup;           /* a follow-up-window take (1123y): an empty or
                              * closing transcript ends it unsent (EV_CLOSED)
                              * instead of becoming a turn */
    char note_msg[512];      /* the explanation for the note's "message" field */
    bool note_msg_on;        /* send note_msg with the note: a judge probe's
                              * instruction, or an STT fallback's warning that
                              * the platform transcript is unreliable (1123v) */
    bool end_requested, end_sent, chat_posted, acked;
    int64_t dict_id, chat_id;
    int64_t start_us, end_sent_us, chat_us, last_event_us, last_content_us;
    uint64_t sent24;         /* 24 kHz frames sent to dictation */
    resampler_t up;
    uint8_t *chunk;          /* DICT_CHUNK_BYTES, plus the note's tail */
    size_t chunk_len;
    uint8_t *note;           /* NOTE_PART_BYTES of 16 kHz PCM waiting for base64 */
    size_t note_len;
    bool api_turn;           /* this turn transcribes via the external STT API */
    uint8_t *hold;           /* STT: the WAV (header room + hold_cap of PCM) */
    size_t hold_len;         /* PCM bytes staged in hold, header excluded */
    size_t hold_cap;         /* PCM bytes the allocated hold can take (<= NOTE_MAX_BYTES) */
    size_t pcm_bytes;        /* the note so far */
    size_t body_sent;
    char *texts;             /* MAX_MSGS * TEXT_MAX: each message's text */
    uint32_t pcm_out;        /* reply audio frames handed to the voice task */
    char committed[512];     /* finals that arrived before the half-close */
    char partial[512];
    char user_ids[2][80];
    muse_chat_rejected_t rejected;
    msg_t msgs[MAX_MSGS];
    int nmsgs;
    bool agent_busy;
    /* TTS */
    int tts_msg;             /* message being fetched (or shown, speaker off), or -1 */
    bool silent;             /* speaker off: tts_msg is paced by silence, not fetched */
    uint8_t *mp3;            /* MP3_BUF */
    size_t mp3_len;
    bool mp3_ended;
    mp3dec_t dec;
    resampler_t down;
    int kbps;
    int down_rate;
    int64_t tts_id;          /* the speech fetch stream's id, 0 when none is open */
    int64_t tts_open_us;     /* when the current fetch opened */
    int64_t tts_first_us;    /* when its first byte arrived, 0 until then */
    int64_t tts_last_us;     /* when its latest byte arrived (the stall watch) */
    size_t tts_bytes;        /* bytes the current fetch has brought */
    int tts_frames;          /* MP3 frames decoded for the message being fetched */
    int tts_try;             /* 0: the /api/voice path, 1: the older /voice path */
    int tts_status;          /* HTTP status of the current fetch, 0 until known */
    bool detached;           /* the reply is slow: a notice is said, the turn ends, the reply starts another */
    bool incoming;           /* plays a reply to a request that outlived its turn */
    int64_t held_since_us;   /* when the turn's first finished message was held for the settle, 0 while none is */
    bool reply_spoke;        /* a message has been chosen for speech this turn (fixup 3) */
    bool reply_close;        /* what the turn speaks is exactly the closing sentence, whole (fixup 3):
                              * the voice task reads it after the reply, through
                              * muse_hatch_turn_reply_close_token(). turn_finish leaves it
                              * standing for that read; turn_start's reset clears it. */
};

/*
 * A request Muse was still working on when its turn ended (turn_detach,
 * pending_arm). Live deltas name no request, so its reply is known by the
 * message row that names it (reply_to_message_id). That row is held until the
 * voice task is idle and asks for it (muse_hatch_incoming), then played as a
 * turn of its own (incoming_play). Forgotten once played, once Muse stops
 * saying it's working (unless a row is held), or PENDING_US after it was armed.
 */
struct pending_t {
    bool active;
    bool busy;                   /* Muse's last word: still working */
    int64_t armed_us, status_us; /* when it was armed, and Muse's last status */
    char ids[2][80];             /* the request, as the ack named it */
    char played[MAX_MSGS][80];   /* its messages already played */
    int nplayed;
    struct cJSON *replies;       /* its rows, held for the voice task (an array, at most MAX_MSGS) */
};

/* 10 KB, most of it the MP3 decoder: in PSRAM on boards that let static data go
 * there (the AIPI), so Wi-Fi setup and TLS have the internal RAM. */
EXT_RAM_BSS_ATTR static turn_t s_turn;
EXT_RAM_BSS_ATTR static pending_t s_pending;
static std::atomic<bool> s_incoming{false};   /* a reply is held: muse_hatch_incoming() */
static std::atomic<bool> s_incoming_used{false};   /* a voice task plays them (the Voice PE's doesn't) */

/* Turn milestones, logged together when the turn ends. */
enum mark_t : uint8_t { M_RELEASE, M_SENT, M_ACK, M_TEXT, M_DONE, M_TTS, M_MP3, M_AUDIO, M_COUNT };
static const char *const MARK_NAMES[M_COUNT] = { "release", "sent", "ack", "text", "done", "tts", "mp3", "audio" };
static int64_t s_marks[M_COUNT];
static char s_reply_shown[EV_TEXT];   /* the pre-speech caption last sent */

static void mark(mark_t m);
static bool open_note(void);
static void log_marks(void);
static int16_t *s_pcm;       /* MINIMP3_MAX_SAMPLES_PER_FRAME */
static int16_t *s_pcm16;     /* resampled output */
static int64_t s_last_seq;
static int64_t s_last_row_seq;   /* message rows are numbered in the chat's own order, apart from live events */

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void mark(mark_t m)
{
    if (!s_marks[m]) {
        s_marks[m] = now_us();
    }
}

static void log_marks(void)
{
    char line[160];
    int n = 0;
    for (int i = M_SENT; i < M_COUNT && n < (int)sizeof(line); i++) {
        if (s_marks[M_RELEASE] && s_marks[i]) {
            n += snprintf(line + n, sizeof(line) - n, " %s +%d", MARK_NAMES[i],
                          (int)((s_marks[i] - s_marks[M_RELEASE]) / 1000));
        }
    }
    ESP_LOGI(TAG, "timing (ms after release):%s", n ? line : " none");
}

static void *psram_alloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

static void *json_alloc(size_t n)
{
    return psram_alloc(n);
}

/* ---- Events to the voice task ---- */

static void emit(muse_hatch_ev_t type, const char *text)
{
    if (s_turn.text) {
        return;   /* typed turns report to the console instead */
    }
    ev_t ev = {};
    ev.type = type;
    ev.gen = s_turn.gen;
    if (type == MUSE_HATCH_EV_HEARD) {
        muse_hatch_tail_words(text ? text : "", ev.text, sizeof(ev.text));
    } else if (text) {
        strlcpy(ev.text, text, sizeof(ev.text));
    }
    /* Captions are lossy; the end of a turn, and whether the note got there, must get through. */
    TickType_t wait = (type == MUSE_HATCH_EV_DONE || type == MUSE_HATCH_EV_ERROR || type == MUSE_HATCH_EV_SENT ||
                       type == MUSE_HATCH_EV_CLOSED)
                          ? pdMS_TO_TICKS(200)
                          : 0;
    xQueueSend(s_events, &ev, wait);
}

/* ---- TLS / WebSocket (from hatch-link's noise_control.cpp) ---- */

static bool write_all(esp_tls_t *tls, const void *buf, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_write(tls, p, len);
        if (n > 0) {
            p += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            ESP_LOGW(TAG, "tls write: %d (errno %d)", (int)n, errno);
            return false;
        }
    }
    return true;
}

/* Reads exactly len bytes, waiting up to the I/O timeout. */
static bool read_all(esp_tls_t *tls, uint8_t *buf, size_t len)
{
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_read(tls, buf, len);
        if (n > 0) {
            buf += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            return false;
        }
    }
    return true;
}

static bool ws_send_binary(esp_tls_t *tls, const uint8_t *payload, size_t len)
{
    uint8_t hdr[14];
    size_t hl;
    hdr[0] = 0x82;   /* FIN | binary */
    if (len < 126) {
        hdr[1] = 0x80 | len;
        hl = 2;
    } else if (len <= 65535) {
        hdr[1] = 0x80 | 126;
        hdr[2] = len >> 8;
        hdr[3] = len & 0xff;
        hl = 4;
    } else {
        hdr[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint64_t)len >> (56 - 8 * i);
        }
        hl = 10;
    }
    uint32_t key = esp_random();
    memcpy(hdr + hl, &key, 4);
    hl += 4;
    if (!write_all(tls, hdr, hl)) {
        return false;
    }
    const uint8_t *mk = reinterpret_cast<const uint8_t *>(&key);
    uint8_t chunk[512];
    for (size_t off = 0; off < len;) {
        size_t n = len - off < sizeof(chunk) ? len - off : sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = payload[off + i] ^ mk[(off + i) & 3];
        }
        if (!write_all(tls, chunk, n)) {
            return false;
        }
        off += n;
    }
    return true;
}

static bool ws_send_ping(esp_tls_t *tls)
{
    uint8_t frame[6] = { 0x89, 0x80 };
    uint32_t key = esp_random();
    memcpy(frame + 2, &key, 4);
    return write_all(tls, frame, sizeof(frame));
}

/*
 * Reads one WebSocket frame. With `wait` false, returns -2 at once if nothing
 * is pending. Returns the payload length, -3 for a ping/pong (answered here),
 * 0 when the peer closed, -1 on error.
 */
static ssize_t ws_recv(esp_tls_t *tls, uint8_t *buf, size_t cap, bool wait)
{
    uint8_t hdr[2];
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    for (;;) {
        ssize_t n = esp_tls_conn_read(tls, hdr, 1);
        if (n == 1) {
            break;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (!wait) {
                return -2;
            }
            if (now_us() >= deadline) {
                return -1;
            }
            vTaskDelay(1);
            continue;
        }
        return n == 0 ? 0 : -1;
    }
    if (!read_all(tls, hdr + 1, 1)) {
        return -1;
    }
    uint8_t opcode = hdr[0] & 0x0f;
    bool masked = hdr[1] & 0x80;
    uint64_t plen = hdr[1] & 0x7f;
    uint8_t ext[8];
    if (plen == 126) {
        if (!read_all(tls, ext, 2)) {
            return -1;
        }
        plen = (ext[0] << 8) | ext[1];
    } else if (plen == 127) {
        if (!read_all(tls, ext, 8)) {
            return -1;
        }
        plen = 0;
        for (int i = 0; i < 8; i++) {
            plen = (plen << 8) | ext[i];
        }
    }
    uint8_t mask[4] = { 0 };
    if (masked && !read_all(tls, mask, 4)) {
        return -1;
    }
    if (plen > cap) {
        ESP_LOGE(TAG, "WS frame too large: %llu", (unsigned long long)plen);
        return -1;
    }
    if (!read_all(tls, buf, plen)) {
        return -1;
    }
    if (masked) {
        for (size_t i = 0; i < plen; i++) {
            buf[i] ^= mask[i & 3];
        }
    }
    if (opcode == 0x8) {
        ESP_LOGW(TAG, "WS close frame");
        return -1;
    }
    if (opcode == 0x9) {
        uint8_t pong[6] = { 0x8A, (uint8_t)(0x80 | plen), 0, 0, 0, 0 };   /* mask key 0 */
        write_all(tls, pong, sizeof(pong));
        if (plen) {
            write_all(tls, buf, plen);
        }
        return -3;
    }
    if (opcode == 0xA) {
        return -3;
    }
    return (ssize_t)plen;
}

/* Query escaping as hatch-link's noise_upgrade.h: keeps RFC 3986 unreserved plus !~*'(). */
static void query_escape(const char *in, char *out, size_t cap)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = *in;
        if (isalnum(c) || strchr("-_.!~*'()", c)) {
            out[o++] = c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

/* Returns the HTTP status of the upgrade (101 on success), or 0. */
static int ws_upgrade(esp_tls_t *tls, const char *vm_id, const char *token)
{
    char id[3 * 128 + 1];
    query_escape(vm_id, id, sizeof(id));
    /* The VM takes the app identity of every request on this connection from
     * the upgrade's app_id (it drops a per-request x-app-id), and voice calls
     * need one. */
    char app[3 * 64 + 16] = "";
#if CONFIG_MUSE_REALTIME_VOICE
    if (CONFIG_MUSE_REALTIME_VOICE_APP_ID[0]) {
        strcpy(app, "&app_id=");
        query_escape(CONFIG_MUSE_REALTIME_VOICE_APP_ID, app + 8, sizeof(app) - 8);
    }
#endif
    size_t cap = 512 + strlen(id) + strlen(app) + strlen(token) + strlen(s_host);
    char *req = static_cast<char *>(malloc(cap));
    if (!req) {
        return 0;
    }
    int len = snprintf(req, cap,
                       "GET " NOISE_PATH "?vm_id=%s%s HTTP/1.1\r\n"
                       "Host: %s\r\n"
                       "Authorization: Bearer %s\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Version: 13\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                       "\r\n",
                       id, app, s_host, token);
    bool sent = write_all(tls, req, len);
    free(req);
    if (!sent) {
        return 0;
    }
    /* Edge error responses carry a ~1.4 KB Proxy-Status header. */
    const size_t kCap = 4096;
    char *hdr = static_cast<char *>(malloc(kCap));
    if (!hdr) {
        return 0;
    }
    size_t have = 0;
    int status = 0;
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (now_us() < deadline && have < kCap) {
        ssize_t n = esp_tls_conn_read(tls, hdr + have, kCap - have);
        if (n > 0) {
            size_t from = have >= 3 ? have - 3 : 0;
            have += n;
            bool end = false;
            for (size_t i = from; i + 3 < have; i++) {
                if (!memcmp(hdr + i, "\r\n\r\n", 4)) {
                    end = true;
                    break;
                }
            }
            if (end) {
                break;
            }
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            break;
        }
    }
    if (have >= 12 && !memcmp(hdr, "HTTP/", 5)) {
        status = atoi(hdr + 9);
    }
    free(hdr);
    return status;
}

static bool noise_handshake(conn_t *c)
{
    ByteSpan out(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize);
    auto m1 = c->session->WriteHandshakeMessage1(out);
    if (!m1.ok() || !ws_send_binary(c->tls, c->ws, m1.size())) {
        ESP_LOGE(TAG, "handshake msg1 failed");
        return false;
    }
    ssize_t n = ws_recv(c->tls, c->rx, SCRATCH, true);
    if (n <= 0) {
        ESP_LOGE(TAG, "handshake msg2 not received (%d)", (int)n);
        return false;
    }
    uint8_t extra[256];
    size_t extra_len = 0;
    Status st = c->session->ReadHandshakeMessage2(ConstByteSpan(c->rx, n), ByteSpan(extra, sizeof(extra)), extra_len);
    if (!st.ok()) {
        ESP_LOGE(TAG, "handshake msg2: %s", st.str());
        return false;
    }
    /* The owner's msg3 payload is an empty protobuf; the bearer header authenticated us. */
    auto m3 = c->session->WriteHandshakeMessage3(ConstByteSpan(), out);
    if (!m3.ok() || !ws_send_binary(c->tls, c->ws, m3.size())) {
        ESP_LOGE(TAG, "handshake msg3 failed");
        return false;
    }
    return c->session->isEstablished();
}

static bool flush_outbound(conn_t *c)
{
    while (c->session->HasOutboundWebSocketPayload()) {
        auto r = c->session->WriteNextOutboundWebSocketPayload(
            ByteSpan(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize));
        if (!r.ok() || !ws_send_binary(c->tls, c->ws, r.size())) {
            ESP_LOGE(TAG, "send failed");
            return false;
        }
    }
    c->last_use_us = now_us();
    return true;
}

/* ---- Streams ---- */

static stream_t *find_stream(int64_t id)
{
    for (auto &s : s_streams) {
        if (s.kind != K_NONE && s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

/* A handler may end a stream and a new one may take its slot. */
static bool alive(const stream_t *s, int64_t id)
{
    return s->kind != K_NONE && s->id == id;
}

static void close_stream(stream_t *s)
{
    if (s) {
        s->kind = K_NONE;
    }
}

static bool send_reset(int64_t id)
{
    if (!s_connected || id <= 0) {
        return true;
    }
    close_stream(find_stream(id));
    ResetView rv{ ResetCode::Cancelled, StringView("cancelled") };
    auto r = s_conn.session->StartOutboundReset(ServiceType::Daemon, id, rv, ByteSpan(s_conn.svc, SCRATCH),
                                                ByteSpan(s_conn.env, SCRATCH));
    return r.ok() && flush_outbound(&s_conn);
}

/* Opens a request stream. Returns its id, or 0 if the connection failed. */
static int64_t open_stream(kind_t kind, const char *verb, const char *path, const char *content_type,
                           const char *accept, const char *body, bool end_body)
{
    stream_t *slot = nullptr;
    for (auto &s : s_streams) {
        if (s.kind == K_NONE) {
            slot = &s;
            break;
        }
    }
    if (!slot) {
        ESP_LOGE(TAG, "no free stream slot");
        return 0;
    }
    char req_id[40];
    snprintf(req_id, sizeof(req_id), "muse-%08lx-%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    HeaderView hdrs[4];
    size_t nh = 0;
    hdrs[nh++] = { StringView("x-request-id"), StringView(req_id) };
    hdrs[nh++] = { StringView("x-app-id"), StringView("hatch-web") };
    if (content_type) {
        hdrs[nh++] = { StringView("Content-Type"), StringView(content_type) };
    }
    if (accept) {
        hdrs[nh++] = { StringView("accept"), StringView(accept) };
    }
    int64_t id = s_conn.next_id++;
    ApplicationRequestView req;
    req.verb = StringView(verb);
    req.path = StringView(path);
    req.headers = Span<const HeaderView>(hdrs, nh);
    req.body = body ? ConstByteSpan(reinterpret_cast<const uint8_t *>(body), strlen(body)) : ConstByteSpan();
    req.end_body = end_body;
    auto r = s_conn.session->StartOutboundApplicationRequest(ServiceType::Daemon, id, req,
                                                             ByteSpan(s_conn.svc, SCRATCH),
                                                             ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "%s %s: %s", verb, path, r.status().str());
        return 0;
    }
    if (!flush_outbound(&s_conn)) {
        return 0;
    }
    slot->id = id;
    slot->kind = kind;
    slot->status = 0;
    slot->msg = -1;
    slot->len = 0;
    slot->overflow = false;
    ESP_LOGI(TAG, "stream %lld: %s %s", (long long)id, verb, path);
    return id;
}

static bool send_body(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    BodyChunkView chunk{ ConstByteSpan(data, len), end_body };
    auto r = s_conn.session->StartOutboundBodyChunk(ServiceType::Daemon, id, chunk, ByteSpan(s_conn.svc, SCRATCH),
                                                    ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "body chunk: %s", r.status().str());
        return false;
    }
    return flush_outbound(&s_conn);
}

/* ---- Connect / disconnect ---- */

static void disconnect(const char *why)
{
    if (s_conn.tls) {
        ESP_LOGI(TAG, "disconnect: %s", why);
        esp_tls_conn_destroy(s_conn.tls);
    }
    if (s_conn.session) {
        s_conn.session->~ClientSession();
        heap_caps_free(s_conn.session);
    }
    if (s_conn.crypto) {
        s_conn.crypto->~PsaCryptoBackend();
        heap_caps_free(s_conn.crypto);
    }
    uint8_t *bufs[] = { s_conn.ws, s_conn.rx, s_conn.tf, s_conn.sr, s_conn.svc, s_conn.env };
    for (uint8_t *b : bufs) {
        heap_caps_free(b);
    }
    s_conn = conn_t{};
    for (auto &s : s_streams) {
        s.kind = K_NONE;
    }
    s_connected = false;
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_disconnected();
#endif
}

static void forget_vm(void)
{
    free(s_vm.vm_token);
    s_vm = muse_hatch_vm_t{};
    s_vm_direct = false;
}

static bool resolve_vm_lookup(char *err, size_t err_cap);

static bool resolve_vm(char *err, size_t err_cap)
{
    if (s_vm.vm_token) {
        return true;
    }
    /* The lookup runs HTTPS on the Link side's worker (a PSRAM
     * stack since the fix for the failures this replaces: per-lookup
     * tasks with an 8 KB internal-RAM stack could not even be
     * created awake, which surfaced as "Can't reach Muse's
     * server"). The handshake still allocates in internal RAM —
     * TLS control blocks and the crypto engine's DMA buffers — and
     * the frame player's decode churn is what squeezes that heap.
     * Quiet the player — it drops its JPEG decoder and stops
     * decoding — for the lookup's few seconds; it resumes whatever
     * the outcome. The heap lines bracket the lookup so a failure
     * shows the block sizes it faced. */
    ESP_LOGI(TAG, "resolve: free %u, largest %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    bool held = muse_frames_hold && muse_frames_hold(true);
    bool ok = resolve_vm_lookup(err, err_cap);
    if (muse_frames_hold) {
        muse_frames_hold(false);
    }
    ESP_LOGI(TAG, "resolve %s (frames held: %s): free %u, largest %u",
             ok ? "ok" : "failed", held ? "yes" : "no",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ok;
}

/* Fills s_vm from the account API (or the token itself). */
static bool resolve_vm_lookup(char *err, size_t err_cap)
{
    if (s_vm.vm_token) {
        return true;
    }
    char want[MUSE_VM_MAX + 1];
    muse_settings_hatch_vm(want);
    if (!muse_settings_hatch_token_len()) {
        /* No token of our own: use Link's Hatch account. */
        if (muse_link_hatch_vm(want, s_vm.vm_id, sizeof(s_vm.vm_id), s_vm.vm_name, sizeof(s_vm.vm_name),
                               &s_vm.vm_token)) {
            ESP_LOGI(TAG, "VM %s (%s) via Link", s_vm.vm_id, s_vm.vm_name);
            return true;
        }
        strlcpy(err, muse_link_hatch_linked() ? "Can't reach Muse's server" : "Not paired", err_cap);
        return false;
    }
    char *token = static_cast<char *>(malloc(MUSE_TOKEN_MAX + 1));
    if (!token) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    muse_settings_hatch_token(token);
    int rc = muse_hatch_api_find_vm(token, want, &s_vm);
    if (rc == 0) {
        ESP_LOGI(TAG, "VM %s (%s)", s_vm.vm_id, s_vm.vm_name);
        free(token);
        return true;
    }
    if (want[0]) {
        /* Not a device token (or the API is down): try it as the VM's own token. */
        ESP_LOGW(TAG, "account API %s; using the token for VM %s directly",
                 rc == MUSE_HATCH_API_AUTH ? "rejected the token" : "failed", want);
        strlcpy(s_vm.vm_id, want, sizeof(s_vm.vm_id));
        s_vm.vm_token = token;
        s_vm_direct = true;
        return true;
    }
    free(token);
    strlcpy(err, rc == MUSE_HATCH_API_AUTH ? "Token rejected" : "Can't reach Muse's server", err_cap);
    return false;
}

static bool open_subscription(void)
{
    s_last_seq = s_last_row_seq = 0;
    s_conn.sub_id = open_stream(K_SUB, "POST", "/chat/subscribe", "application/json", "application/x-ndjson", "{}",
                                true);
    return s_conn.sub_id != 0;
}

static bool connect_once(char *err, size_t err_cap, int *http_status)
{
    *http_status = 0;
    conn_t &c = s_conn;
    c.tls = esp_tls_init();
    if (!c.tls) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    esp_tls_cfg_t cfg = {};
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = 15000;
    int64_t t0 = now_us();
    if (esp_tls_conn_new_sync(s_host, strlen(s_host), NOISE_PORT, &cfg, c.tls) != 1) {
        /* strlcpy/strlcat, not snprintf("%s"): at -Os the compiler
         * proves the hostname can truncate into the smallest
         * caller's buffer and -Werror=format-truncation fires. The
         * bounded copies say the same thing and truncate just as
         * safely. */
        strlcpy(err, "Can't reach ", err_cap);
        strlcat(err, s_host, err_cap);
        return false;
    }
    int status = ws_upgrade(c.tls, s_vm.vm_id, s_vm.vm_token);
    *http_status = status;
    if (status != 101) {
        ESP_LOGW(TAG, "upgrade rejected: HTTP %d", status);
        if (status == 401 || status == 403) {
            strlcpy(err, "VM refused the token", err_cap);
        } else {
            snprintf(err, err_cap, "VM connect failed (HTTP %d)", status);
        }
        return false;
    }
    void *mem = psram_alloc(sizeof(PsaCryptoBackend));
    c.crypto = mem ? new (mem) PsaCryptoBackend() : nullptr;
    mem = c.crypto ? psram_alloc(sizeof(ClientSession)) : nullptr;
    c.session = mem ? new (mem) ClientSession(*c.crypto) : nullptr;
    c.ws = static_cast<uint8_t *>(psram_alloc(ClientSession::kMaxOutboundWebSocketPayloadSize));
    c.rx = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.tf = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.sr = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.svc = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.env = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    if (!c.session || !c.ws || !c.rx || !c.tf || !c.sr || !c.svc || !c.env) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    if (!noise_handshake(&c)) {
        strlcpy(err, "Noise handshake failed", err_cap);
        return false;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(c.tls, &fd) != ESP_OK || fd < 0) {
        strlcpy(err, "Socket error", err_cap);
        return false;
    }
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    c.next_id = 1;
    c.last_rx_us = c.last_ping_us = c.last_use_us = now_us();
    s_connected = true;
    if (!open_subscription()) {
        strlcpy(err, "Subscribe failed", err_cap);
        return false;
    }
    ESP_LOGI(TAG, "connected to VM %s in %d ms", s_vm.vm_id, (int)((now_us() - t0) / 1000));
    return true;
}

static bool ensure_connected(void)
{
    if (s_connected) {
        return true;
    }
    if (!muse_hatch_configured() || !muse_wifi_connected()) {
        return false;
    }
    muse_hatch_report(MUSE_HATCH_TESTING, "Connecting...");
    muse_settings_hatch_host(s_host);
    if (!s_host[0]) {
        strlcpy(s_host, "hatch.metaaivm.com", sizeof(s_host));
    }
    char err[48] = "";
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!resolve_vm(err, sizeof(err))) {
            break;
        }
        int status;
        if (connect_once(err, sizeof(err), &status)) {
            /* The settings page shows the VM in its VM ID row. */
            muse_hatch_report_vm(s_vm.vm_id);
            muse_hatch_report(MUSE_HATCH_REACHABLE, "");
            return true;
        }
        disconnect(err);
        /* A refused VM token may just be stale: fetch a fresh one once. */
        if ((status == 401 || status == 403) && !s_vm_direct) {
            forget_vm();
            continue;
        }
        break;
    }
    ESP_LOGW(TAG, "connect failed: %s", err);
    muse_hatch_report(MUSE_HATCH_UNREACHABLE, err);
    return false;
}

/* ---- Resampling ---- */

static void resampler_init(resampler_t *r, int in_rate, int out_rate)
{
    r->step = (uint32_t)(((uint64_t)in_rate << 16) / out_rate);
    r->pos = 0;
    r->prev = 0;
}

/* Linear interpolation; state carries across calls. out must hold n*out/in + 2. */
static size_t resample(resampler_t *r, const int16_t *in, size_t n, int16_t *out)
{
    size_t o = 0;
    if (!n) {
        return 0;
    }
    /* Position 0 is the previous call's last sample, k is in[k-1]. */
    while ((r->pos >> 16) < n) {
        size_t i = r->pos >> 16;
        int32_t a = i ? in[i - 1] : r->prev;
        int32_t b = in[i];
        /* (b - a) spans 17 bits and the fraction 16, so the product needs 64. */
        out[o++] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * (int64_t)(r->pos & 0xffff)) >> 16));
        r->pos += r->step;
    }
    r->pos -= n << 16;
    r->prev = in[n - 1];
    return o;
}

/* ---- Turn: dictation ---- */

static void turn_reset_streams(void)
{
    send_reset(s_turn.dict_id);
    send_reset(s_turn.chat_id);
    for (auto &s : s_streams) {
        if (s.kind == K_TTS) {
            send_reset(s.id);
        }
    }
}

/* The STT hold's single release point: finish_hold calls it the
 * moment the recording has no reader left, turn_finish as the
 * backstop for turns that never get that far. */
static void hold_release(void)
{
    if (s_turn.hold) {
        heap_caps_free(s_turn.hold);
        s_turn.hold = nullptr;
        s_turn.hold_cap = 0;
    }
}

static void turn_finish(void)
{
    hold_release();
    turn_reset_streams();
    s_turn.phase = P_IDLE;
    s_turn.dict_id = s_turn.chat_id = 0;
    s_turn.tts_msg = -1;
    s_turn.silent = false;
    s_turn.mp3_len = 0;
}

static void turn_fail(const char *why)
{
    ESP_LOGW(TAG, "turn failed: %s", why);
    if (s_turn.text) {
        muse_hatch_console("error", why, nullptr);
    }
    emit(MUSE_HATCH_EV_ERROR, why);
    turn_finish();
}

/* Ends the turn once its reply is in; `complete` is false when it was cut off. */
static void turn_done(bool complete)
{
    if (s_turn.text) {
        muse_hatch_console("done", nullptr, "\"messages\":%d,\"complete\":%s", s_turn.nmsgs,
                           complete ? "true" : "false");
    }
    emit(MUSE_HATCH_EV_DONE, complete ? nullptr : "REPLY INCOMPLETE");
    turn_finish();
}

#if CONFIG_LV_USE_SNAPSHOT
/* Bench only (1123y fixup 3; armed by the console's
 * bench.reply=): a synthetic reply text the next turn's first
 * spoken message is judged by, in place of its own. The arm
 * is consumed by the begin it precedes, like the judge and
 * follow-up arms in turn_start below: armed -> live for that
 * one turn — text snapshotted with the flag, so a re-arm
 * during the turn cannot change what the turn is judged
 * by — and a turn that never speaks takes it with it; it
 * can never leak into a later turn's judgment. Formal
 * builds compile all of this away. */
static char s_bench_reply_text[160];
static char s_bench_reply_live_text[160];
static bool s_bench_reply_armed;
static bool s_bench_reply_live;
#endif

/* Ends any turn in progress and starts a fresh one. False if Hatch can't be reached. */
static bool turn_start(uint32_t gen, bool text)
{
    if (s_turn.phase != P_IDLE) {
        if (s_turn.text) {
            turn_fail("INTERRUPTED");
        } else {
            turn_finish();
        }
    }
    uint8_t *chunk = s_turn.chunk, *mp3 = s_turn.mp3, *note = s_turn.note, *hold = s_turn.hold;
    char *texts = s_turn.texts;
    s_turn = turn_t{};
    s_turn.chunk = chunk;
    s_turn.mp3 = mp3;
    s_turn.note = note;
    s_turn.hold = hold;
    s_turn.texts = texts;
    s_turn.gen = gen;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    s_turn.review = muse_review_turn();
#endif
    s_turn.text = text;
    if (!text && s_arm_judge.exchange(false)) {
        /* The voice task arms immediately before the begin it
         * posts itself (go_live is record_wake's first step), and
         * every begin/incoming post originates from that same
         * task, so no other turn can start in between and take
         * the arm. The one real rival — a held note waiting to
         * replay — is excluded by the voice task degrading judge
         * to direct while any held note exists. Were a future
         * second poster added, this pairing would need a token. */
        s_turn.judge = true;
        strlcpy(s_turn.note_msg, s_arm_note_msg, sizeof(s_turn.note_msg));
        s_turn.note_msg_on = true;
    }
    if (!text && s_arm_followup.exchange(false)) {
        /* Armed by the voice task immediately before the window
         * take's begin, on the same one-task argument as the
         * judge arm above: no other turn can start in between
         * and take it. A take that never went live leaves the
         * arm for turn_cancel to clear, as the judge arm does. */
        s_turn.followup = true;
    }
#if CONFIG_LV_USE_SNAPSHOT
    /* The bench reply arm, consumed by this begin like the
     * arms above (see the statics by turn_done): the text is
     * snapshotted with the flag, so a re-arm during this
     * turn arms the NEXT turn and cannot change this one's
     * judgment (Codex confirmation round). */
    s_bench_reply_live = s_bench_reply_armed;
    if (s_bench_reply_live) {
        strlcpy(s_bench_reply_live_text, s_bench_reply_text, sizeof(s_bench_reply_live_text));
    }
    s_bench_reply_armed = false;
#endif
    s_turn.tts_msg = -1;
    memset(s_marks, 0, sizeof(s_marks));
    s_reply_shown[0] = '\0';
    s_turn.start_us = now_us();
    resampler_init(&s_turn.up, MIC_RATE, DICT_RATE);
    if (!ensure_connected()) {
        turn_fail(muse_hatch_configured() ? "CAN'T REACH MUSE" : "MUSE NOT SET UP");
        return false;
    }
    return true;
}

static void turn_begin(uint32_t gen)
{
    if (!turn_start(gen, false)) {
        return;
    }
    if (VOICE_NOTE) {
        if (muse_stt_api_selected() && s_turn.judge) {
            /* A probe's meaning rides in the note's message field, so
             * it stays on the platform path even when the API is on. */
            ESP_LOGI(TAG, "stt api: judge probe stays on the platform voice note");
        }
        if (muse_stt_api_for_turn(s_turn.judge)) {
            /* The held recording's buffer is allocated per turn, not
             * at init: 640 KB of PSRAM held for the whole uptime
             * starved the session's own connect handshake (1123t's
             * first bench: connect died OOM from boot, while 1123s
             * on the same bench connected at once). The session is
             * already connected here; turn_finish frees the buffer. */
            if (!s_turn.hold) {
                /* Take the largest hold the running system can spare,
                 * stepping down from the full note length: alongside
                 * the frame library the steady-state PSRAM remainder
                 * is a few hundred KB, so the full 640 KB only exists
                 * at boot (where holding it resident starved the
                 * connect handshake — see above). A shorter hold just
                 * ends the API turn earlier, like NOTE_MAX does. */
                static const size_t caps[] = { NOTE_MAX_BYTES, 480000, 320000, 160000 };
                for (size_t cap : caps) {
                    s_turn.hold = static_cast<uint8_t *>(psram_alloc(MUSE_STT_WAV_HEADER + cap));
                    if (s_turn.hold) {
                        s_turn.hold_cap = cap;
                        ESP_LOGI(TAG, "stt api: hold buffer %u KB (up to %.0fs per turn)",
                                 (unsigned)(cap / 1000), (double)cap / (MIC_RATE * 2));
                        break;
                    }
                }
            }
            if (s_turn.hold) {
                /* Nothing is opened yet: the recording is held whole
                 * and transcribed at the release (record_hold). */
                s_turn.api_turn = true;
                s_turn.phase = P_LISTEN;
                return;
            }
            ESP_LOGW(TAG, "stt api: no memory to hold the recording; using the voice note");
        }
        if (!open_note()) {
            disconnect("chat open failed");
            turn_fail("CAN'T REACH MUSE");
            return;
        }
        s_turn.phase = P_LISTEN;
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/api/voice/dictation?sample_rate_hz=%d", DICT_RATE);
    s_turn.dict_id = open_stream(K_DICT, "POST", path, nullptr, "application/x-ndjson", nullptr, false);
    if (!s_turn.dict_id) {
        disconnect("dictation open failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.phase = P_LISTEN;
}

/* Moves mic audio to the dictation stream, paced like a live mic. */
static bool pump_mic(void)
{
    static int16_t in[MIC_RATE / 50];
    static int16_t up[MIC_RATE / 50 * DICT_RATE / MIC_RATE + 4];
    bool did = false;
    for (;;) {
        /* Never run more than a second ahead of real time: the ASR upstream drops floods. */
        double elapsed = (now_us() - s_turn.start_us) / 1e6;
        if ((s_turn.sent24 + DICT_CHUNK_BYTES / 2) / (double)DICT_RATE > 1.0 + 1.5 * elapsed) {
            return did;
        }
        size_t got = xStreamBufferReceive(s_in, in, sizeof(in), 0) / sizeof(int16_t);
        if (!got) {
            break;
        }
        did = true;
        size_t n = resample(&s_turn.up, in, got, up);
        const uint8_t *p = reinterpret_cast<const uint8_t *>(up);
        size_t bytes = n * sizeof(int16_t);
        while (bytes) {
            size_t take = DICT_CHUNK_BYTES - s_turn.chunk_len < bytes ? DICT_CHUNK_BYTES - s_turn.chunk_len : bytes;
            memcpy(s_turn.chunk + s_turn.chunk_len, p, take);
            s_turn.chunk_len += take;
            p += take;
            bytes -= take;
            if (s_turn.chunk_len == DICT_CHUNK_BYTES) {
                if (!send_body(s_turn.dict_id, s_turn.chunk, DICT_CHUNK_BYTES, false)) {
                    return false;
                }
                s_turn.sent24 += DICT_CHUNK_BYTES / 2;
                s_turn.chunk_len = 0;
            }
        }
    }
    if (s_turn.end_requested && !s_turn.end_sent) {
        if (s_turn.chunk_len && !send_body(s_turn.dict_id, s_turn.chunk, s_turn.chunk_len, false)) {
            return false;
        }
        s_turn.sent24 += s_turn.chunk_len / 2;
        s_turn.chunk_len = 0;
        if (!send_body(s_turn.dict_id, nullptr, 0, true)) {
            return false;
        }
        s_turn.end_sent = true;
        s_turn.end_sent_us = now_us();
        s_turn.phase = P_WAIT_FINAL;
        ESP_LOGI(TAG, "sent %.2fs of speech", (double)s_turn.sent24 / DICT_RATE);
    }
    return true;
}

/* ---- Turn: voice note ---- */

/* Base64-encodes the staged PCM into one body chunk; `last` pads and closes the request. */
static bool send_note_part(bool last)
{
    char *o = reinterpret_cast<char *>(s_turn.chunk);
    o += muse_hatch_base64(s_turn.note, s_turn.note_len, o);
    if (last) {
        memcpy(o, MUSE_HATCH_NOTE_TAIL, sizeof(MUSE_HATCH_NOTE_TAIL) - 1);
        o += sizeof(MUSE_HATCH_NOTE_TAIL) - 1;
    }
    size_t n = o - reinterpret_cast<char *>(s_turn.chunk);
    s_turn.body_sent += n;
    s_turn.note_len = 0;
    return send_body(s_turn.chat_id, s_turn.chunk, n, last);
}

/* JSON string escaping for the one field a judge probe fills:
 * quotes, backslashes and control characters. Everything else —
 * the probe text's UTF-8 included — passes through byte for byte.
 * Writes at most cap-1 characters plus the NUL; returns the length
 * written, or 0 when it didn't fit (the caller fails the open). */
static size_t json_escape(char *out, size_t cap, const char *in)
{
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        char tmp[8];
        const char *rep = tmp;
        size_t rl;
        unsigned char c = static_cast<unsigned char>(*p);
        switch (c) {
        case '"': rep = "\\\""; rl = 2; break;
        case '\\': rep = "\\\\"; rl = 2; break;
        case '\n': rep = "\\n"; rl = 2; break;
        case '\r': rep = "\\r"; rl = 2; break;
        case '\t': rep = "\\t"; rl = 2; break;
        default:
            if (c < 0x20) {
                snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                rl = 6;
            } else {
                tmp[0] = static_cast<char>(c);
                tmp[1] = '\0';
                rl = 1;
            }
            break;
        }
        if (o + rl >= cap) {
            return 0;
        }
        memcpy(out + o, rep, rl);
        o += rl;
    }
    if (cap) {
        out[o] = '\0';
    }
    return o;
}

/*
 * Opens the chat request at the press and streams the note while it's
 * recorded, so only the last chunk goes out after the release. The length
 * isn't known until the end, so the WAV header gives the streaming "unknown"
 * size and the server reads to the end of the data.
 */
static bool open_note(void)
{
    s_turn.chat_id = open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr, nullptr, false);
    if (!s_turn.chat_id) {
        return false;
    }
    if (s_turn.note_msg_on && s_turn.note_msg[0]) {
        /* The explained head: MUSE_HATCH_NOTE_HEAD with the message
         * filled in, byte-identical apart from that. A judge probe's
         * instruction rides here, and so does an STT fallback's
         * warning (1123v): both are the note explaining itself to
         * the owner's Muse, in place of a plain transcript. */
        static char head[2 * sizeof(s_turn.note_msg) + 256];
        int n = snprintf(head, sizeof(head), "{\"message\":\"");
        size_t esc = n > 0 ? json_escape(head + n, sizeof(head) - (size_t)n, s_turn.note_msg) : 0;
        if (!esc) {
            return false;
        }
        n += (int)esc;
        n += snprintf(head + n, sizeof(head) - (size_t)n,
                      "\",\"output_modality\":\"voice\",\"device\":\"" MUSE_CHAT_SPOKEN_DEVICE
                      "\",\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\","
                      "\"filename\":\"voice_note.wav\",\"data_base64\":\"");
        if (n >= (int)sizeof(head)) {
            return false;
        }
        s_turn.body_sent = (size_t)n;
        if (!send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(head), (size_t)n, false)) {
            return false;
        }
    } else {
        s_turn.body_sent = sizeof(MUSE_HATCH_NOTE_HEAD) - 1;
        if (!send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(MUSE_HATCH_NOTE_HEAD), sizeof(MUSE_HATCH_NOTE_HEAD) - 1, false)) {
            return false;
        }
    }
    muse_hatch_wav_header(s_turn.note, MIC_RATE);
    s_turn.note_len = MUSE_HATCH_WAV_HEADER;
    return true;
}

/* Moves the mic into the note request; on release, sends the rest and waits for the reply. */
static bool record_note(void)
{
    for (;;) {
        size_t room = NOTE_PART_BYTES - s_turn.note_len;
        size_t left = NOTE_MAX_BYTES - s_turn.pcm_bytes;
        room = (room < left ? room : left) & ~(size_t)1;
        size_t got = room ? xStreamBufferReceive(s_in, s_turn.note + s_turn.note_len, room, 0) : 0;
        if (!got) {
            break;
        }
        s_turn.note_len += got;
        s_turn.pcm_bytes += got;
        if (s_turn.note_len == NOTE_PART_BYTES && !send_note_part(false)) {
            return false;
        }
    }
    if (!s_turn.end_requested && s_turn.pcm_bytes < NOTE_MAX_BYTES) {
        return true;
    }
    mark(M_RELEASE);
    double secs = (double)s_turn.pcm_bytes / (MIC_RATE * 2);
    if (secs < 0.3) {
        turn_fail("DIDN'T CATCH THAT");   /* resets the half-sent request */
        return true;
    }
    if (!send_note_part(true)) {
        return false;
    }
    ESP_LOGI(TAG, "voice note: %.2fs, %u byte request", secs, (unsigned)s_turn.body_sent);
    mark(M_SENT);
    s_turn.chat_posted = true;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
    return true;
}

/* ---- Turn: voice note held for the external STT API ---- */

static bool finish_hold(void);

/*
 * Sends the held recording as an ordinary voice note, through the
 * same open/staging machinery record_note streams with. The fallback
 * for every STT failure: the turn must survive a bad endpoint.
 */
static bool send_held_note(void)
{
    if (!open_note()) {
        disconnect("chat open failed");
        turn_fail("CAN'T REACH MUSE");
        return true;   /* the turn is finished, like a failed open at the press */
    }
    size_t off = 0;
    while (off < s_turn.hold_len) {
        size_t room = NOTE_PART_BYTES - s_turn.note_len;
        size_t take = room < s_turn.hold_len - off ? room : s_turn.hold_len - off;
        memcpy(s_turn.note + s_turn.note_len, s_turn.hold + MUSE_STT_WAV_HEADER + off, take);
        s_turn.note_len += take;
        off += take;
        if (s_turn.note_len == NOTE_PART_BYTES && !send_note_part(false)) {
            return false;
        }
    }
    if (!send_note_part(true)) {
        return false;
    }
    ESP_LOGI(TAG, "voice note (stt fallback): %.2fs, %u byte request",
             (double)s_turn.hold_len / (MIC_RATE * 2), (unsigned)s_turn.body_sent);
    mark(M_SENT);
    s_turn.chat_posted = true;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
    return true;
}

/*
 * The API turn's record_note: the mic fills the hold buffer instead
 * of the note request, and only the release sends anything — the
 * whole WAV to the transcription endpoint (finish_hold), whose text
 * then goes up as the turn's message. Nothing is opened at the press,
 * so a turn that never reaches the endpoint can still fall back.
 */
static bool record_hold(void)
{
    for (;;) {
        size_t room = (s_turn.hold_cap - s_turn.hold_len) & ~(size_t)1;
        size_t got = room ? xStreamBufferReceive(s_in, s_turn.hold + MUSE_STT_WAV_HEADER + s_turn.hold_len,
                                                 room, 0)
                          : 0;
        if (!got) {
            break;
        }
        s_turn.hold_len += got;
        s_turn.pcm_bytes += got;
    }
    if (!s_turn.end_requested && s_turn.hold_len < s_turn.hold_cap) {
        return true;
    }
    mark(M_RELEASE);
    double secs = (double)s_turn.hold_len / (MIC_RATE * 2);
    if (secs < 0.3) {
        turn_fail("DIDN'T CATCH THAT");
        return true;
    }
    return finish_hold();
}

/*
 * Posts `text` to the chat and waits for the reply. A long message goes up in
 * parts, since each frame has to fit SCRATCH. A spoken turn names the device
 * (MUSE_CHAT_SPOKEN_DEVICE); a typed one doesn't.
 */
static void send_chat(const char *text, const char *modality, bool spoken)
{
    s_turn.chat_posted = true;
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "message", text);
    cJSON_AddStringToObject(body, "output_modality", modality);
    if (spoken) {
        cJSON_AddStringToObject(body, "device", MUSE_CHAT_SPOKEN_DEVICE);
    }
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    size_t len = json ? strlen(json) : 0;
    bool whole = len <= CHAT_PART;
    s_turn.chat_id = json ? open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr,
                                        whole ? json : nullptr, whole) : 0;
    bool ok = s_turn.chat_id != 0;
    for (size_t off = 0; ok && !whole && off < len; off += CHAT_PART) {
        size_t n = len - off < CHAT_PART ? len - off : CHAT_PART;
        ok = send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(json) + off, n, off + n == len);
    }
    cJSON_free(json);
    if (!ok) {
        disconnect("chat/stream failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.body_sent = len;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
}

static void post_chat(const char *text)
{
    if (s_turn.chat_posted) {
        return;
    }
    s_turn.chat_posted = true;
    send_reset(s_turn.dict_id);
    s_turn.dict_id = 0;
    while (*text == ' ') {
        text++;
    }
    if (!*text) {
        turn_fail("DIDN'T CATCH THAT");
        return;
    }
    ESP_LOGI(TAG, "heard: \"%s\"", text);
    emit(MUSE_HATCH_EV_HEARD, text);
    /* A spoken turn asks for a voice-modality reply, so the VM's TTS stream
     * will speak it (it refuses text-modality replies with an HTTP 400). */
    send_chat(text, "voice", true);
}

/*
 * Labels this turn's fallback note as platform-transcribed
 * (1123v). The fallback itself is unchanged — only the labelling
 * is new, in three places a reader can find: the log gets a
 * fixed line, the console a stt_fallback row, and the note
 * itself carries the warning in its "message" field — empty on
 * an ordinary note, a judge probe's self-explanation by design —
 * written for the owner's Muse in the probe message's own
 * style. The platform transcript has already produced a reply
 * in the wrong language once (it guesses the language, and a
 * timed-out second take is exactly the turn that falls back);
 * a transcript that arrives labelled unreliable can be read
 * with the care it needs.
 */
static void mark_stt_fallback(const char *why)
{
    /* A judge probe never reaches here: api_for_turn excludes it
     * (its meaning rides in this same field, so it stays on the
     * platform path), and finish_hold only runs for API turns —
     * the probe instruction in note_msg is never overwritten. */
    ESP_LOGW(TAG, "stt api: transcript unreliable (platform fallback: %s)", why);
    muse_hatch_console("stt_fallback", why, nullptr);
    snprintf(s_turn.note_msg, sizeof(s_turn.note_msg),
             "这条语音本应由设备自己的外部转写服务转写，但那次转写失败了"
             "（%s），改由平台转写。平台转写不可靠：措辞可能不准，"
             "语言是自动判断的、可能判错。请按这个前提理解这条语音"
             "的转写内容，不要把转写里的措辞当作说话人的原话。",
             why);
    s_turn.note_msg_on = true;
}

/*
 * Ends a follow-up-window take unsent (1123y): its transcript
 * was empty, or was itself the conversation's closing, so there
 * is nothing to post and nothing to fall back to — the voice
 * note must not carry it either, or the closing would still be
 * answered. The log line and the console row are the bench's
 * evidence; EV_CLOSED tells the voice task the turn ended
 * deliberately, with nothing delivered and nothing held.
 */
static void close_followup_take(muse_follow_text_t verdict)
{
    const char *why = muse_follow_text_name(verdict);
    ESP_LOGI(TAG, "follow-up: take closed (%s), not sent", why);
    muse_hatch_console("followup_close", why, nullptr);
    emit(MUSE_HATCH_EV_CLOSED, why);
    turn_finish();
}

/*
 * The release of an API turn: the held WAV goes to the transcription
 * endpoint, and its text becomes the turn through the same post_chat
 * a dictation final takes. Any failure logs its reason and falls
 * back to the voice note (send_held_note), so the worst an endpoint
 * can do to a turn is make it a platform turn after all.
 */
static bool finish_hold(void)
{
    if (s_turn.hold_len & 1) {
        s_turn.hold_len--;   /* whole samples only: an odd byte count is half a sample */
    }
    muse_stt_wav_header(s_turn.hold, (uint32_t)s_turn.hold_len, MIC_RATE);
    /* Per-call PSRAM, not a static: a build without the API selected
     * carries no transcript buffer at all. */
    char *text = static_cast<char *>(psram_alloc(2048));
    bool done;
    if (!text) {
        mark_stt_fallback("out of memory");
        done = send_held_note();
    } else {
        int status = 0;
        int64_t ms = 0;
        muse_stt_outcome_t outcome = muse_stt_transcribe(s_turn.hold, MUSE_STT_WAV_HEADER + s_turn.hold_len,
                                                         text, 2048, &status, &ms);
        muse_follow_text_t verdict = outcome == MUSE_STT_OK && s_turn.followup
                                         ? muse_follow_text_verdict(text)
                                         : MUSE_FOLLOW_TEXT_SEND;
        if (verdict != MUSE_FOLLOW_TEXT_SEND) {
            /* A window take with nothing in it, or one that is
             * itself the closing (1123y): end it unsent. Only
             * the API path can judge — it is the one holding
             * the transcript. */
            close_followup_take(verdict);
            done = true;
        } else if (outcome == MUSE_STT_OK) {
            ESP_LOGI(TAG, "stt api: %.2fs transcribed in %lld ms",
                     (double)s_turn.hold_len / (MIC_RATE * 2), (long long)ms);
            mark(M_SENT);
            post_chat(text);
            done = true;
        } else if (outcome == MUSE_STT_FAIL_EMPTY && s_turn.followup) {
            /* The endpoint heard nothing at all: for a window
             * take that is the empty ending, not a failure —
             * falling back would send the silence as a note. */
            close_followup_take(MUSE_FOLLOW_TEXT_EMPTY);
            done = true;
        } else {
            ESP_LOGW(TAG, "stt api: %s (http %d, %lld ms); falling back to the voice note",
                     muse_stt_outcome_name(outcome), status, (long long)ms);
            mark_stt_fallback(muse_stt_outcome_name(outcome));
            done = send_held_note();
        }
        free(text);
    }
    /* The recording has no reader left on any path — the transcript
     * is posted, or the note carrying its bytes is sent (or failed).
     * Freeing here, not at turn end, keeps the 640 KB out of the
     * reply wait and out of any reconnect that follows. */
    hold_release();
    return done;
}

/* A typed turn: the text goes straight to the chat. */
static void text_begin(const char *text)
{
    if (!turn_start(0, true)) {
        return;
    }
    ESP_LOGI(TAG, "typed turn: %u bytes", (unsigned)strlen(text));
    send_chat(text, "text", false);
    if (s_turn.phase == P_WAIT_REPLY) {
        mark(M_SENT);
        muse_hatch_console("sent", nullptr, "\"bytes\":%u", (unsigned)strlen(text));
    }
}

static void on_dictation_line(cJSON *line)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(line, "text"));
    if (!type) {
        return;
    }
    char heard[1024];
    if (!strcmp(type, "partial") && text) {
        strlcpy(s_turn.partial, text, sizeof(s_turn.partial));
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", text);
        emit(MUSE_HATCH_EV_HEARD, heard);
    } else if (!strcmp(type, "final")) {
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] && text ? " " : "",
                 text ? text : "");
        s_turn.partial[0] = '\0';
        if (s_turn.end_sent) {
            post_chat(heard);
        } else {
            /* A mid-utterance segment; the rest follows. */
            strlcpy(s_turn.committed, heard, sizeof(s_turn.committed));
            emit(MUSE_HATCH_EV_HEARD, heard);
        }
    } else if (!strcmp(type, "error")) {
        char *s = cJSON_PrintUnformatted(line);
        ESP_LOGW(TAG, "dictation: %s", s ? s : "error");
        cJSON_free(s);
    }
}

static void on_dictation_end(bool ok)
{
    s_turn.dict_id = 0;
    if (s_turn.chat_posted || s_turn.phase == P_IDLE) {
        return;
    }
    if (!s_turn.end_sent) {
        turn_fail(ok ? "MUSE STOPPED LISTENING" : "MUSE COULDN'T LISTEN");
        return;
    }
    char heard[1024];
    snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", s_turn.partial);
    post_chat(heard);
}

/* ---- Turn: reply ---- */

static int find_msg(const char *id)
{
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!strcmp(s_turn.msgs[i].id, id)) {
            return i;
        }
    }
    return -1;
}

static bool is_user_id(const char *id)
{
    return id && id[0] && (!strcmp(id, s_turn.user_ids[0]) || !strcmp(id, s_turn.user_ids[1]));
}

static bool pending_played(const char *id)
{
    for (int i = 0; i < s_pending.nplayed; i++) {
        if (!strcmp(id, s_pending.played[i])) {
            return true;
        }
    }
    return false;
}

static const char *parent_id(cJSON *payload)
{
    const char *parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
    return parent ? parent : cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));
}

/* The message `id` if it belongs to this turn, binding it on first sight; else -1. */
static int bind_msg(const char *id, cJSON *payload)
{
    if (muse_chat_is_rejected(&s_turn.rejected, id)) {
        return -1;
    }
    int i = find_msg(id);
    if (i >= 0 || s_turn.phase != P_WAIT_REPLY) {
        return i;
    }
    if (s_turn.incoming && pending_played(id)) {
        return -1;   /* its row, after its turn played it */
    }
    const char *parent = parent_id(payload);
    /* Once the ack names our message, replies to anything else are someone else's
     * (a late turn's request includes the messages its earlier turns played). */
    if (parent && parent[0] && s_turn.acked && !is_user_id(parent) && find_msg(parent) < 0 &&
        !(s_turn.incoming && pending_played(parent))) {
        muse_chat_reject(&s_turn.rejected, id);
        return -1;
    }
    if ((!parent || !parent[0]) && s_turn.rejected.overflow) {
        return -1;
    }
    if (s_turn.nmsgs == MAX_MSGS) {
        return -1;
    }
    msg_t &m = s_turn.msgs[s_turn.nmsgs];
    m = msg_t{};
    strlcpy(m.id, id, sizeof(m.id));
    return s_turn.nmsgs++;
}

/* The first n bytes of s without a UTF-8 character cut short at their end. */
static size_t whole_chars(const char *s, size_t n)
{
    size_t lead = n;
    while (lead && n - lead < 3 && ((unsigned char)s[lead - 1] & 0xc0) == 0x80) {
        lead--;
    }
    if (!lead) {
        return n;
    }
    unsigned char c = (unsigned char)s[lead - 1];
    size_t need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
    return c >= 0xc0 && n - (lead - 1) < need ? lead - 1 : n;
}

static void append_text(msg_t &m, const char *text)
{
    size_t add = strlen(text);
    if (s_turn.texts) {
        char *full = s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX;
        if (!m.len) {
            full[0] = '\0';
        }
        /* What fits, ending on a whole character (a cut one shows as a box).
         * Once some is left out nothing more is added, or the rest of the
         * reply would join on after the gap. */
        size_t used = strlen(full);
        if (used == m.len) {
            size_t take = add < TEXT_MAX - 1 - used ? add : TEXT_MAX - 1 - used;
            memcpy(full + used, text, take);
            full[take < add ? whole_chars(full, used + take) : used + take] = '\0';
        }
    }
    m.len += add;
    size_t have = strlen(m.tail);
    if (add >= sizeof(m.tail) - 1) {
        strlcpy(m.tail, text + add - (sizeof(m.tail) - 1), sizeof(m.tail));
        return;
    }
    if (have + add >= sizeof(m.tail)) {
        size_t drop = have + add - (sizeof(m.tail) - 1);
        memmove(m.tail, m.tail + drop, have - drop + 1);
    }
    strlcat(m.tail, text, sizeof(m.tail));
}

/*
 * Shows a reply that hasn't started speaking: its opening lines, which the
 * speech starts with, so they can be read while the audio is on its way.
 * The spoken captions carry on from there.
 */
static void show_reply_start(const msg_t &m)
{
    char line[EV_TEXT];
    if (s_turn.texts) {
        if (!muse_hatch_caption_at(s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX, 0, line, sizeof(line))) {
            return;
        }
    } else {
        muse_hatch_tail_words(m.tail, line, sizeof(line));
    }
    if (strcmp(line, s_reply_shown) != 0) {
        strlcpy(s_reply_shown, line, sizeof(s_reply_shown));
        emit(MUSE_HATCH_EV_REPLY, line);
    }
}

/*
 * Notes a message chosen for speech (1123y fixup 3): the
 * first one's full text decides whether this turn's reply is
 * the closing sentence, whole — the VM's answer to a note
 * that carried nothing — and any second spoken message makes
 * the reply more than that sentence and clears it. The text
 * compared is the stored full text, and only when nothing was
 * cut from it (m.len counts every byte received; the slot
 * holds a prefix once a message outgrows TEXT_MAX): comparing
 * a truncated copy could trim a longer reply down to the
 * sentence — the same exactness the judge's sentinel check
 * keeps. On bench builds an armed synthetic text stands in
 * for the message's own, so the bench can prove the chain's
 * ending without a live reply saying the sentence.
 */
static void reply_spoken(const char *full, size_t len)
{
    if (s_turn.reply_spoke) {
        s_turn.reply_close = false;
        return;
    }
    s_turn.reply_spoke = true;
#if CONFIG_LV_USE_SNAPSHOT
    if (s_bench_reply_live) {
        s_bench_reply_live = false;
        full = s_bench_reply_live_text;
        len = strlen(full);
        ESP_LOGI(TAG, "bench: judging an armed reply text (%u bytes)", (unsigned)len);
    }
#endif
    s_turn.reply_close = full && len == strlen(full) && muse_follow_reply_is_close_token(full);
}

static void message_done(int i, const char *final_text)
{
    msg_t &m = s_turn.msgs[i];
    if (m.done) {
        return;
    }
    m.done = true;
    mark(M_DONE);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    /* Keep complete final text, rather than the 1 KB automatic-caption copy. */
    const char *review = final_text && final_text[0] ? final_text
        : m.len && s_turn.texts ? s_turn.texts + i * TEXT_MAX : nullptr;
    muse_review_store(s_turn.review, review);
#endif
    if (s_turn.text) {
        /* The whole text if the pieces didn't add up to it (a line skipped, say): the reader uses it instead. */
        size_t n = m.len;
        if (final_text && final_text[0] && strlen(final_text) != m.len) {
            n = strlen(final_text);
            muse_hatch_console("final", final_text, "\"msg\":%d", i);
        }
        muse_hatch_console("message_done", nullptr, "\"msg\":%d,\"bytes\":%u", i, (unsigned)n);
        ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)n);
        return;
    }
    if (!m.len && final_text && final_text[0]) {
        append_text(m, final_text);
    }
    if (m.len && m.tts == TTS_NONE) {
        /* A message this turn will speak is held until the reply settles
         * (release_held): only the turn's last message is ever fetched.
         * One that will only be shown (speaker off, text mode) is queued
         * at once, paced by silence as before. */
        if (muse_settings_speaker_on() && muse_settings_gadget_mode() != MUSE_GADGET_MODE_TEXT) {
            m.tts = TTS_HELD;
            if (!s_turn.held_since_us) {
                s_turn.held_since_us = now_us();
            }
        } else {
            m.tts = TTS_QUEUED;
            reply_spoken(s_turn.texts ? s_turn.texts + i * TEXT_MAX : nullptr, m.len);
        }
    }
    ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)m.len);
}

/*
 * Releases a spoken turn's held messages once the reply has settled: the
 * last one is queued for speech, the rest are done — shown as they arrived,
 * never spoken. The reply settles as check_turn tests a turn's end, on the
 * content clock (last_content_us, so status events alone don't restart the
 * wait): every message done, no new message for SETTLE_US, and an agent
 * that still says it's working given its BUSY_HOLD_US — a working note
 * followed a few quiet seconds later by the answer is not spoken first.
 * HOLD_CAP_US bounds the wait whatever the agent says (its messages keep
 * coming, say): the latest held message is spoken anyway rather than
 * never, and a later one is held and released as a wave of its own. A
 * cancelled turn never reaches this: its state is finished or wiped
 * before the loop runs again.
 */
static void release_held(void)
{
    if (s_turn.phase != P_WAIT_REPLY || !s_turn.held_since_us) {
        return;
    }
    int last = -1;
    for (int i = 0; i < s_turn.nmsgs; i++) {
        const msg_t &m = s_turn.msgs[i];
        if (!m.done) {
            return;   /* still arriving: which message is the last isn't known yet */
        }
        if (m.tts == TTS_HELD) {
            last = i;
        }
    }
    if (last < 0) {
        s_turn.held_since_us = 0;
        return;
    }
    int64_t t = now_us();
    bool settled = t - s_turn.last_content_us >= SETTLE_US &&
                   (s_turn.detached || !s_turn.agent_busy || t - s_turn.last_content_us >= BUSY_HOLD_US);
    if (!settled && (s_turn.judge || t - s_turn.held_since_us < HOLD_CAP_US)) {
        /* A judge probe never releases at the cap: its verdict must
         * be made on the reply's true last message, and a message
         * spoken early cannot be taken back if the sentinel is
         * what arrives last. An unsettled probe instead ends by
         * check_turn's silent judge timeout. */
        return;
    }
    if (s_turn.judge && s_turn.texts) {
        /* The judge verdict, decided here — the one point that
         * already chooses what a turn speaks — so a discarded
         * probe's speech is never even fetched and there is no
         * race with playback to win: the reply's last message is
         * the sentinel, exactly (muse_wake_text_is_sentinel), or
         * the probe was conversation and speaks as usual. */
        const msg_t &lm = s_turn.msgs[last];
        const char *full = s_turn.texts + last * TEXT_MAX;
        /* The full stored text, and only when nothing was cut from
         * it (lm.len counts every byte received; the slot holds a
         * prefix once a message outgrows TEXT_MAX). Comparing a
         * truncated copy could trim real content away and make
         * what remains look like the sentinel — the discard must be exact. */
        if ((size_t)lm.len == strlen(full) && muse_wake_text_is_sentinel(full)) {
            for (int i = 0; i < s_turn.nmsgs; i++) {
                if (s_turn.msgs[i].tts == TTS_HELD) {
                    s_turn.msgs[i].tts = TTS_FINISHED;
                }
            }
            s_turn.held_since_us = 0;
            ESP_LOGI(TAG, "judge probe: the reply is the sentinel; discarding it silently");
            emit(MUSE_HATCH_EV_DISCARDED, nullptr);
            return;
        }
    }
    for (int i = 0; i < last; i++) {
        msg_t &m = s_turn.msgs[i];
        if (m.tts == TTS_HELD) {
            m.tts = TTS_FINISHED;
            ESP_LOGI(TAG, "message %s: held back; only the turn's last message is spoken", m.id);
        }
    }
    s_turn.msgs[last].tts = TTS_QUEUED;
    reply_spoken(s_turn.texts ? s_turn.texts + last * TEXT_MAX : nullptr, s_turn.msgs[last].len);
    s_turn.held_since_us = 0;
    ESP_LOGI(TAG, "message %s: the reply has settled; speaking its last message", s_turn.msgs[last].id);
}

/* The voice task's read of the flag reply_spoken keeps
 * (1123y fixup 3): turn_finish left it standing, and no new
 * turn has begun — beginnings are the voice task's own, and
 * it asks before making one. */
extern "C" bool muse_hatch_turn_reply_close_token(void)
{
    return s_turn.reply_close;
}

#if CONFIG_LV_USE_SNAPSHOT
/* The console's bench arm (1123y fixup 3): see reply_spoken.
 * A text too long for the buffer is refused, never truncated:
 * the judgment's exactness (len == strlen) must not be made
 * true by the cut (Codex review). Reports whether it armed,
 * so the console's echo never claims a refused arm
 * (Codex confirmation round). */
extern "C" bool muse_hatch_bench_reply(const char *text)
{
    if (!text) {
        s_bench_reply_armed = false;
        return false;
    }
    if (strlen(text) >= sizeof(s_bench_reply_text)) {
        ESP_LOGW(TAG, "bench: reply text too long; not armed");
        s_bench_reply_armed = false;
        return false;
    }
    strlcpy(s_bench_reply_text, text, sizeof(s_bench_reply_text));
    s_bench_reply_armed = true;
    return true;
}
#endif

/* A piece of message i's text, shown. */
static void add_reply_text(int i, const char *text)
{
    msg_t &m = s_turn.msgs[i];
    mark(M_TEXT);
    append_text(m, text);
    show_reply_start(m);   /* ignored once the speech starts */
}

static const char *msg_id(cJSON *payload, cJSON *event)
{
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(event, "message_id"));
    }
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
    }
    return id && id[0] ? id : nullptr;
}

/* True for Muse's status events, updating *busy when they say. */
static bool agent_status(const char *event, cJSON *payload, bool *busy)
{
    if (strcmp(event, "agent.status") && strcmp(event, "task.status")) {
        return false;
    }
    const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_code"));
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "status"));
    if (code) {
        *busy = code[0] && strcmp(code, "online") && strcmp(code, "idle");
    } else if (status) {
        *busy = status[0] && strcmp(status, "completed") && strcmp(status, "failed");
    }
    return true;
}

static void pending_clear(void)
{
    s_pending.active = false;
    cJSON_Delete(s_pending.replies);
    s_pending.replies = nullptr;
    s_incoming = false;
}

/* A row of the request already held (sent again, updated). */
static bool pending_held(const char *id)
{
    cJSON *row;
    cJSON_ArrayForEach(row, s_pending.replies) {
        if (!strcmp(id, msg_id(row, nullptr) ?: "")) {
            return true;
        }
    }
    return false;
}

/* A finished message's text: its display text, else its content. */
static const char *reply_text(cJSON *payload)
{
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
    return text ? text : cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
}

/* With no turn running: Muse's status, and the reply of a request still waiting on it. */
static void pending_event(const char *event, cJSON *payload, cJSON *line)
{
    if (!s_pending.active) {
        return;
    }
    const char *parent = parent_id(payload);
    /* The request, or one of its messages (a reply to a reply). */
    bool ours = parent && parent[0] &&
                (!strcmp(parent, s_pending.ids[0]) || !strcmp(parent, s_pending.ids[1]) || pending_played(parent) ||
                 pending_held(parent));
    bool status = !strcmp(event, "agent.status") || !strcmp(event, "task.status");
    if (status && parent && parent[0] && !ours) {
        return;   /* another request's status */
    }
    if (agent_status(event, payload, &s_pending.busy)) {
        s_pending.status_us = now_us();
        return;
    }
    if (strcmp(event, "message.assistant")) {
        return;   /* only the finished row names the request */
    }
    const char *id = msg_id(payload, line);
    const char *text = reply_text(payload);
    /* An id too long for a turn's message couldn't be played as itself. */
    if (!ours || !id || strlen(id) >= sizeof(msg_t::id) || pending_played(id) || pending_held(id) ||
        cJSON_GetArraySize(s_pending.replies) >= MAX_MSGS ||
        cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready")) || !text || !text[0]) {
        return;
    }
    if (!s_pending.replies) {
        s_pending.replies = cJSON_CreateArray();
    }
    /* Only what playing it needs, and no more text than a turn keeps. */
    size_t n = whole_chars(text, strnlen(text, TEXT_MAX - 1));
    char *kept = static_cast<char *>(psram_alloc(n + 1));
    if (kept) {
        memcpy(kept, text, n);
        kept[n] = '\0';
    }
    cJSON *row = cJSON_CreateObject();
    if (!kept || !row || !cJSON_AddStringToObject(row, "message_id", id) ||
        !cJSON_AddStringToObject(row, "reply_to_message_id", parent) ||
        !cJSON_AddStringToObject(row, "display_text", kept)) {
        cJSON_Delete(row);
        row = nullptr;
    }
    free(kept);
    if (row && cJSON_AddItemToArray(s_pending.replies, row)) {
        ESP_LOGI(TAG, "the reply to a request that outlived its turn has come: holding it for the voice task");
        s_incoming = true;
    } else {
        cJSON_Delete(row);
    }
}

/*
 * Remembers the request that just ended its turn, and what it played, to
 * announce the rest. Again after one of its late turns: the same request,
 * still timed from the first, and what played before stays played (the
 * latest MAX_MSGS).
 */
static void pending_arm(void)
{
    bool same = s_turn.incoming && !memcmp(s_pending.ids, s_turn.user_ids, sizeof(s_pending.ids));
    if (!same) {
        memcpy(s_pending.ids, s_turn.user_ids, sizeof(s_pending.ids));
        s_pending.nplayed = 0;
        s_pending.armed_us = now_us();
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (pending_played(s_turn.msgs[i].id)) {
            continue;
        }
        if (s_pending.nplayed == MAX_MSGS) {
            memmove(s_pending.played[0], s_pending.played[1], sizeof(s_pending.played[0]) * (MAX_MSGS - 1));
            s_pending.nplayed--;
        }
        strlcpy(s_pending.played[s_pending.nplayed++], s_turn.msgs[i].id, sizeof(s_pending.played[0]));
    }
    s_pending.active = s_pending.ids[0][0] || s_pending.ids[1][0];
    s_pending.busy = s_turn.agent_busy;
    s_pending.status_us = now_us();
}

/*
 * Forgets the request once Muse has stopped working on it for a while, unless
 * a row is held that the voice task hasn't taken yet (resting), and in any
 * case PENDING_US after it was armed.
 */
static void pending_expire(int64_t t)
{
    bool idle = !s_pending.busy && !s_pending.replies && t - s_pending.status_us > PENDING_IDLE_US;
    if (s_pending.active && (idle || t - s_pending.armed_us > PENDING_US)) {
        ESP_LOGI(TAG, "no longer waiting for a late reply");
        pending_clear();
    }
}

/*
 * The reply is slow (a long answer, a document): rather than wait on it, say
 * so as a message of the turn, which ends once that's said, and remember the
 * request. If the reply comes first, it follows the notice as usual.
 */
static void turn_detach(void)
{
    if (s_turn.nmsgs == MAX_MSGS) {
        return;
    }
    ESP_LOGI(TAG, "no reply after %d s: telling the user, and waiting in the background", (int)(DETACH_US / 1000000));
    char notice[128];
    strlcpy(notice, "Muse is working on it. I'll tell you when it's done.", sizeof(notice));
    int i = s_turn.nmsgs++;
    s_turn.msgs[i] = msg_t{};
    strlcpy(s_turn.msgs[i].id, "local-notice", sizeof(s_turn.msgs[i].id));
    s_turn.detached = true;
    s_turn.last_event_us = s_turn.last_content_us = now_us();
    add_reply_text(i, notice);
    message_done(i, nullptr);
}

static void on_message(const char *event, cJSON *payload, cJSON *line);

/* The voice task is idle and ready for the held rows: a turn of their own, that nobody pressed for. */
static void incoming_play(uint32_t gen)
{
    pending_expire(now_us());   /* held through a disconnect or a long rest: maybe too late now */
    cJSON *replies = s_pending.replies;
    s_pending.replies = nullptr;
    s_incoming = false;   /* all of them play here */
    if (!turn_start(gen, false)) {
        cJSON_Delete(replies);   /* the reply stays in the app */
        return;
    }
    memcpy(s_turn.user_ids, s_pending.ids, sizeof(s_turn.user_ids));
    s_turn.phase = P_WAIT_REPLY;
    s_turn.chat_posted = s_turn.acked = s_turn.incoming = true;
    s_turn.agent_busy = s_pending.busy;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_pending.active = false;   /* delivered; the turn arms it again if Muse is still working */
    /* Each row was matched to its request when held, which may be an earlier one
     * than s_pending's now (a press came first): bind it under that request. */
    cJSON *row;
    cJSON_ArrayForEach(row, replies) {
        const char *parent = parent_id(row);
        strlcpy(s_turn.user_ids[1], parent ? parent : "", sizeof(s_turn.user_ids[1]));
        on_message("message.assistant", row, nullptr);
    }
    memcpy(s_turn.user_ids, s_pending.ids, sizeof(s_turn.user_ids));
    cJSON_Delete(replies);
    if (!s_turn.nmsgs) {
        turn_fail("");   /* forgotten meanwhile: end the voice task's wait quietly */
    }
}

/* ---- Speech fetch: a reply's voice, from the VM's own TTS stream ---- */

/* Gives up on the speech fetch for the message being shown: its text is
 * paced with silence instead, as before, and the turn ends as usual. */
static void tts_fallback(const char *why)
{
    (void)why;   /* the reason only reaches the log, which a build may stub out */
    int i = s_turn.tts_msg;
    if (i < 0) {
        return;
    }
    msg_t &m = s_turn.msgs[i];
    ESP_LOGW(TAG, "tts: message %s: no speech (%s); showing it at reading pace", m.id, why);
    size_t shown = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
    m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
    s_turn.silent = true;
}

/* Percent-encodes a message id for a fetch path: letters, digits and
 * -_.!~*'() stay as they are, the rest becomes %XX (the VM's own client
 * encodes the same way). */
static void tts_encode_id(const char *id, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)id; *p && n + 4 < cap; p++) {
        uint8_t c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '!' || c == '~' || c == '*' || c == '\'' || c == '(' || c == ')') {
            out[n++] = (char)c;
        } else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = '\0';
}

/* Opens the speech fetch for message i, on the path for the current try. */
static bool tts_open(int i)
{
    char enc[240];
    tts_encode_id(s_turn.msgs[i].id, enc, sizeof(enc));
    char path[288];
    snprintf(path, sizeof(path), "%s?message_id=%s", s_turn.tts_try ? "/voice/tts-stream" : "/api/voice/tts-stream",
             enc);
    s_turn.tts_open_us = now_us();
    s_turn.tts_first_us = 0;
    s_turn.tts_last_us = s_turn.tts_open_us;
    s_turn.tts_bytes = 0;
    s_turn.tts_status = 0;
    int64_t id = open_stream(K_TTS, "GET", path, nullptr, "audio/mpeg", nullptr, true);
    if (!id) {
        return false;
    }
    s_turn.tts_id = id;
    ESP_LOGI(TAG, "tts: message %s: fetching its speech (%s path)", s_turn.msgs[i].id,
             s_turn.tts_try ? "older" : "api");
    return true;
}

static void tts_data(const uint8_t *data, size_t len);
static void decode(void);

/* ---- External speech (1123u): the configured TTS API, when one is ----
 * The sink that takes each downloaded chunk for muse_tts: the same
 * tts_data()/decode() the VM's stream feeds, so the API's MP3 plays
 * and paces captions exactly like the platform's. The message and
 * generation guard stops the feed the moment the turn it belongs to
 * is gone, so a late chunk can never land in another turn's speech. */
struct tts_api_ctx_t {
    int msg;
    uint32_t gen;
    /* The atomic s_gen at fetch start (1123v). A cancel bumps
     * s_gen on the voice task the moment it lands, while s_turn.gen
     * only moves when this task processes the queued CMD_CANCEL —
     * which it cannot do while it is blocked inside the synthesis.
     * Comparing the atomic is what lets the sink stop the attempt
     * at once instead of after the whole download. */
    uint32_t sgen;
};

static bool tts_api_sink(void *vctx, const uint8_t *data, size_t len)
{
    tts_api_ctx_t *ctx = static_cast<tts_api_ctx_t *>(vctx);
    if (s_turn.tts_msg != ctx->msg || s_turn.gen != ctx->gen || s_gen.load() != ctx->sgen) {
        return false;
    }
    tts_data(data, len);
    decode();
    return s_turn.tts_msg == ctx->msg && s_turn.gen == ctx->gen && s_gen.load() == ctx->sgen;
}

/* The synthesis attempt's cancellation test (1123v): the same
 * atomic comparison the sink makes, offered to muse_tts so its
 * phase boundaries see a cancel the abort sequence alone would
 * miss — one that lands between the generation snapshot above
 * and the abort-epoch snapshot taken with the invocation. */
static bool tts_abort_check(void *vctx)
{
    tts_api_ctx_t *ctx = static_cast<tts_api_ctx_t *>(vctx);
    return s_gen.load() != ctx->sgen;
}

/* Opens the speech fetch for message i: the configured external API
 * first when one is selected, the VM's own stream otherwise — and
 * again when the API attempt brought nothing at all, so a dead
 * endpoint costs latency, never the reply's voice. The text
 * synthesized is the caption-kept text, so the voice says exactly
 * what the screen shows. */
static bool tts_fetch(int i)
{
    if (muse_tts_api_selected() && s_turn.texts) {
        const char *text = s_turn.texts + i * TEXT_MAX;
        size_t tlen = CAPTION_LEN(text);
        if (tlen) {
            tts_api_ctx_t ctx = { i, s_turn.gen, s_gen.load() };
            if (ctx.sgen != s_turn.gen) {
                /* A cancel for this turn has already landed,
                 * whenever it landed: a begin is only accepted
                 * while s_gen equals the generation it carries,
                 * so the snapshot differing from the turn's own
                 * generation means the voice side has since
                 * bumped it, and the queued CMD_CANCEL retires
                 * the turn on the next drain. Checking the
                 * snapshot itself — not a value read earlier —
                 * leaves no seam: a cancel after the snapshot
                 * leaves ctx.sgen behind, and the sink, callback
                 * and epoch guards inside the fetch all compare
                 * against it. Not fetching also keeps this task
                 * free to reach that drain at once. */
                ESP_LOGI(TAG, "tts api: not fetching; this turn was cancelled");
                return false;
            }
            muse_tts_stats_t stats;
            /* The abort epoch is snapshotted here, beside the
             * generation snapshot in ctx: an abort landing after
             * this point is seen by the attempt's phase checks,
             * never adopted as its baseline (1123v). */
            muse_tts_outcome_t outcome = muse_tts_synthesize(text, tlen, tts_api_sink, &ctx, &stats,
                                                             muse_tts_abort_epoch(),
                                                             tts_abort_check, &ctx);
            if (s_turn.tts_msg != i || s_turn.gen != ctx.gen || s_gen.load() != ctx.sgen) {
                return true;   /* the turn moved on mid-fetch; its speech state is no longer ours */
            }
            if (muse_tts_action(stats.bytes_fed) == MUSE_TTS_PLAY) {
                s_turn.mp3_ended = true;
                if (outcome != MUSE_TTS_OK) {
                    ESP_LOGW(TAG, "tts api: message %s: the download ended early (%s, http %d); playing what arrived",
                             s_turn.msgs[i].id, muse_tts_outcome_name(outcome), stats.http_status);
                }
                ESP_LOGI(TAG, "tts api: message %s: %u bytes in %d ms (first +%d ms)", s_turn.msgs[i].id,
                         (unsigned)stats.bytes_fed, (int)stats.elapsed_ms, (int)stats.first_ms);
                return true;
            }
            ESP_LOGW(TAG, "tts api: message %s: %s (http %d, %d ms); using the VM's speech",
                     s_turn.msgs[i].id, muse_tts_outcome_name(outcome), stats.http_status,
                     (int)stats.elapsed_ms);
            (void)outcome;   /* its consumers are the log lines only */
            s_turn.mp3_len = 0;
            s_turn.tts_bytes = 0;
            s_turn.tts_first_us = 0;
        }
    }
    return tts_open(i);
}

/* ---- Boot probe: does the VM's TTS stream answer at all? ----
 * Once per boot, the first finished assistant row the subscription brings
 * while no turn is running (so never one of this device's own turns) lends
 * its id for a single fetch whose audio is counted and dropped, never
 * played. It only logs: the status, the byte count, the first byte's wait. */
enum probe_t : uint8_t { PROBE_IDLE, PROBE_FLYING, PROBE_DONE };
static probe_t s_probe_stage;
static bool s_probe_armed;   /* set once the session is up (hatch_task) */
static int s_probe_prefix;   /* 0: the /api path, 1: the older /voice path */
static char s_probe_id[80];
static int64_t s_probe_open_us, s_probe_first_us;
static size_t s_probe_bytes;

static bool probe_open(int prefix)
{
    char enc[240];
    tts_encode_id(s_probe_id, enc, sizeof(enc));
    char path[288];
    snprintf(path, sizeof(path), "%s?message_id=%s", prefix ? "/voice/tts-stream" : "/api/voice/tts-stream", enc);
    s_probe_open_us = now_us();
    s_probe_first_us = 0;
    s_probe_bytes = 0;
    s_probe_prefix = prefix;
    if (!open_stream(K_PROBE, "GET", path, nullptr, "audio/mpeg", nullptr, true)) {
        s_probe_stage = PROBE_DONE;
        ESP_LOGW(TAG, "tts probe: the fetch stream would not open");
        return false;
    }
    s_probe_stage = PROBE_FLYING;
    ESP_LOGI(TAG, "tts probe: asking for message %s (%s path)", s_probe_id, prefix ? "older" : "api");
    return true;
}

static void probe_note_id(const char *id)
{
    if (!s_probe_armed || s_probe_stage != PROBE_IDLE || s_turn.phase != P_IDLE || !id || !id[0]) {
        return;
    }
    strlcpy(s_probe_id, id, sizeof(s_probe_id));
    probe_open(0);
}

static void on_event(cJSON *line)
{
    if (strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(line, "type")) ?: "", "event") != 0) {
        return;   /* the subscription ack */
    }
    const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event")) ?: "";
    cJSON *seq = cJSON_GetObjectItem(line, "seq");
    if (cJSON_IsNumber(seq)) {
        int64_t &last = strcmp(event, "message.assistant") ? s_last_seq : s_last_row_seq;
        int64_t v = (int64_t)seq->valuedouble;
        if (v > 0 && v <= last) {
            return;
        }
        last = v > last ? v : last;
    }
    cJSON *payload = cJSON_GetObjectItem(line, "payload");
    if (!strcmp(event, "message.assistant")) {
        const char *pid = msg_id(payload, line);
        if (pid) {
            probe_note_id(pid);   /* the boot TTS probe; inert once it has run */
        }
    }
    if (s_turn.phase == P_IDLE) {
        pending_event(event, payload, line);
        return;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    bool was = s_turn.agent_busy;
    if (agent_status(event, payload, &s_turn.agent_busy)) {
        if (s_turn.text && s_turn.agent_busy != was) {
            muse_hatch_console("busy", nullptr, "\"on\":%s", s_turn.agent_busy ? "true" : "false");
        }
        if (!s_turn.detached) {   /* told and done: a stream of status mustn't keep it open */
            s_turn.last_event_us = now_us();
        }
        return;
    }
    on_message(event, payload, line);
}

/* A message event of the turn's reply, from the subscription or held (incoming_play). */
static void on_message(const char *event, cJSON *payload, cJSON *line)
{
    bool start = !strcmp(event, "delta.message_start");
    bool append = !strcmp(event, "delta.text_append");
    bool done = !strcmp(event, "delta.message_done");
    bool full = !strcmp(event, "message.assistant");
    if (!start && !append && !done && !full) {
        return;
    }
    const char *id = msg_id(payload, line);
    /* A late turn missed the start of anything that was already streaming: it takes that from its finished row. */
    if (s_turn.incoming && (append || done) && id && find_msg(id) < 0) {
        return;
    }
    int i = id ? bind_msg(id, payload) : -1;
    if (i < 0) {
        return;
    }
    s_turn.last_event_us = s_turn.last_content_us = now_us();
    msg_t &m = s_turn.msgs[i];
    if (append) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (text && text[0] && s_turn.text) {
            mark(M_TEXT);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
            append_text(m, text);
#else
            m.len += strlen(text);
#endif
            muse_hatch_console("text", text, "\"msg\":%d", i);
        } else if (text && text[0]) {
            add_reply_text(i, text);
        }
    } else if (done || full) {
        const char *text = reply_text(payload);
        cJSON *ready = cJSON_GetObjectItem(payload, "display_text_ready");
        if (done || !cJSON_IsFalse(ready)) {
            message_done(i, text);
        }
    }
}

static void on_chat_ack(stream_t *s)
{
    s->line[s->len] = '\0';
    cJSON *root = cJSON_Parse(s->line);
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *obj = cJSON_IsObject(result) ? result : root;
    const char *keys[] = { "message_id", "reply_to_message_id" };
    for (int k = 0; k < 2; k++) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, keys[k]));
        if (id) {
            strlcpy(s_turn.user_ids[k], id, sizeof(s_turn.user_ids[k]));
        }
    }
    s_turn.acked = true;
    mark(M_ACK);
    ESP_LOGI(TAG, "chat/stream ack: user message %s", s_turn.user_ids[0]);
    cJSON_Delete(root);
    emit(MUSE_HATCH_EV_SENT, nullptr);
}

/* ---- Turn: speech ---- */

static void start_tts(void)
{
    if (s_turn.tts_msg >= 0) {
        return;
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        msg_t &m = s_turn.msgs[i];
        if (m.tts != TTS_QUEUED) {
            continue;
        }
        m.pcm_start = s_turn.pcm_out;
        m.tts = TTS_ACTIVE;
        s_turn.tts_msg = i;
        if (!muse_settings_speaker_on() || muse_settings_gadget_mode() == MUSE_GADGET_MODE_TEXT) {
            /* Speaker off, or text mode: the reply is shown at reading pace,
             * silence in place of speech pacing the captions, and no fetch
             * is made. Paced to the text kept: a reply longer than
             * CAPTION_TEXT shows what was kept at reading pace, not stretched
             * over the whole reply's time (the Watcher keeps the rest for
             * review). */
            size_t shown = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
            m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
            s_turn.silent = true;
            ESP_LOGI(TAG, "showing message %s (%u chars)", m.id, (unsigned)m.len);
        } else {
            /* Fetch this message's MP3 (tts_fetch: the configured
             * external TTS API when one is selected, the VM's own stream
             * otherwise) and let tts_data()/decode() play it, captions
             * following. Anything that goes wrong on the way falls back
             * to the silent pacing above (tts_fallback), so a reply is
             * never held up by its voice. */
            m.pcm_frames = 0;
            s_turn.silent = false;
            s_turn.mp3_len = 0;
            s_turn.mp3_ended = false;
            s_turn.kbps = 0;
            s_turn.down_rate = 0;
            s_turn.tts_try = 0;
            s_turn.tts_frames = 0;
            mp3dec_init(&s_turn.dec);
            ESP_LOGI(TAG, "speaking message %s (%u chars)", m.id, (unsigned)m.len);
            if (!tts_fetch(i)) {
                tts_fallback("the fetch stream would not open");
            }
        }
        show_reply_start(m);
        return;
    }
}

static void tts_data(const uint8_t *data, size_t len)
{
    if (s_turn.tts_msg >= 0) {
        int64_t now = now_us();
        if (!s_turn.tts_first_us) {
            s_turn.tts_first_us = now;
            mark(M_TTS);
            ESP_LOGI(TAG, "tts: message %s: first byte +%d ms", s_turn.msgs[s_turn.tts_msg].id,
                     (int)((now - s_turn.tts_open_us) / 1000));
        }
        s_turn.tts_last_us = now;
    }
    if (s_turn.mp3_len + len > MP3_BUF) {
        ESP_LOGW(TAG, "MP3 buffer full, dropping %u bytes", (unsigned)len);
        len = MP3_BUF - s_turn.mp3_len;
    }
    mark(M_MP3);
    memcpy(s_turn.mp3 + s_turn.mp3_len, data, len);
    s_turn.mp3_len += len;
    s_turn.tts_bytes += len;   /* what was kept; the log's byte counts stay honest */
}

static void tts_end(stream_t *s, bool ok)
{
    int status = s->status;
    close_stream(s);
    if (s_turn.tts_msg < 0 || s->id != s_turn.tts_id) {
        return;
    }
    s_turn.tts_id = 0;
    s_turn.tts_status = status;
    int i = s_turn.tts_msg;
    msg_t &m = s_turn.msgs[i];
    if (ok) {
        s_turn.mp3_ended = true;   /* decode() drains the rest, then finishes */
        ESP_LOGI(TAG, "tts: message %s: stream ended, %u bytes", m.id, (unsigned)s_turn.tts_bytes);
        return;
    }
    if (!s_turn.tts_bytes && s_turn.pcm_out == m.pcm_start) {
        /* Nothing arrived at all. A 404 on the /api path earns the older
         * /voice path one try (the VM's own client does the same); anything
         * else, or a second failure, gives up on speech for this message. */
        if (status == 404 && !s_turn.tts_try) {
            s_turn.tts_try = 1;
            if (tts_open(i)) {
                return;
            }
        }
        if (status == 404) {
            tts_fallback("HTTP 404 on both paths");
        } else if (status > 0) {
            char why[32];
            snprintf(why, sizeof(why), "HTTP %d", status);
            tts_fallback(why);
        } else {
            tts_fallback("the stream was reset");
        }
        return;
    }
    /* Part of it arrived: play what there is rather than nothing. */
    ESP_LOGW(TAG, "tts: message %s: stream failed after %u bytes; playing what arrived", m.id,
             (unsigned)s_turn.tts_bytes);
    s_turn.mp3_ended = true;
}

/* Speaker off: queues the shown message's silence while the reply buffer has room. */
static void pace_silently(void)
{
    static const int16_t zeros[256] = {};
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    uint32_t end = m.pcm_start + m.pcm_frames + TEXT_HOLD_S * MIC_RATE;
    /* The generation is part of the loop condition itself, the
     * same per-chunk discipline decode() applies to decoded
     * samples: a cancel landing mid-pacing stops the writes
     * within one chunk, instead of the rest of the message's
     * silence being queued for a turn that no longer exists —
     * where it could outlive the next turn's opening drain and
     * be read as that turn's leading silence. The cancelled
     * turn's message is retired unfinished by the queued
     * CMD_CANCEL's turn_finish, like any other cut-off state
     * (1123v). */
    while (s_turn.pcm_out < end && s_gen.load() == s_turn.gen &&
           xStreamBufferSpacesAvailable(s_out) >= sizeof(zeros)) {
        uint32_t n = end - s_turn.pcm_out < 256 ? end - s_turn.pcm_out : 256;
        xStreamBufferSend(s_out, zeros, n * sizeof(int16_t), 0);
        s_turn.pcm_out += n;
    }
    if (s_turn.pcm_out >= end && s_gen.load() == s_turn.gen) {
        m.pcm_end = s_turn.pcm_out;
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
        s_turn.silent = false;
    }
}

/* Decodes buffered MP3 while the reply buffer has room. */
static void decode(void)
{
    if (s_turn.tts_msg < 0) {
        return;
    }
    if (!s_turn.silent && !s_turn.mp3_ended && !s_turn.tts_first_us && s_turn.tts_open_us &&
        now_us() - s_turn.tts_open_us > TTS_FIRST_BYTE_US) {
        /* The fetch is open but nothing has come: stop waiting on it. */
        ESP_LOGW(TAG, "tts: message %s: no first byte in 3 s", s_turn.msgs[s_turn.tts_msg].id);
        if (s_turn.tts_id) {
            send_reset(s_turn.tts_id);
            s_turn.tts_id = 0;
        }
        tts_fallback("no first byte in 3 s");
        return;
    }
    if (!s_turn.mp3_ended && s_turn.tts_first_us && s_turn.tts_id &&
        MP3_BUF - s_turn.mp3_len >= MP3_POLL_ROOM && now_us() - s_turn.tts_last_us > TTS_STALL_US) {
        /* The fetch went quiet mid-stream while its socket is being read
         * (the poll-room test mirrors the reader's own hold-off, so a full
         * buffer draining at playing pace never trips this): it is not
         * coming back. Keep whatever already decoded. */
        msg_t &sm = s_turn.msgs[s_turn.tts_msg];
        ESP_LOGW(TAG, "tts: message %s: the stream stalled (%u bytes in)", sm.id, (unsigned)s_turn.tts_bytes);
        send_reset(s_turn.tts_id);
        s_turn.tts_id = 0;
        if (s_turn.pcm_out == sm.pcm_start) {
            tts_fallback("the stream stalled");
        } else {
            s_turn.mp3_ended = true;   /* drain and play what arrived */
        }
        return;
    }
    if (s_turn.silent) {
        pace_silently();
        return;
    }
    /*
     * minimp3 only takes a frame once it can see the next one's header. Given
     * less, it resets and says to skip all of it, which drops speech and clicks.
     * So until the stream ends, leave the last MP3_HOLD bytes for more to arrive.
     */
    size_t hold = s_turn.mp3_ended ? 0 : MP3_HOLD;
    size_t off = 0;
    while (s_turn.mp3_len - off > hold &&
           xStreamBufferSpacesAvailable(s_out) >= (MINIMP3_MAX_SAMPLES_PER_FRAME / 2 + 8) * sizeof(int16_t)) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&s_turn.dec, s_turn.mp3 + off, s_turn.mp3_len - off, s_pcm, &info);
        if (!info.frame_bytes) {
            if (s_turn.mp3_ended) {
                off = s_turn.mp3_len;   /* trailing junk */
            }
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        s_turn.tts_frames++;
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                s_pcm[k] = (s_pcm[2 * k] + s_pcm[2 * k + 1]) / 2;
            }
        }
        if (s_turn.down_rate != info.hz) {
            ESP_LOGI(TAG, "reply audio: %d Hz, %d ch, %d kbps", info.hz, info.channels, info.bitrate_kbps);
            s_turn.down_rate = info.hz;
            resampler_init(&s_turn.down, info.hz, MIC_RATE);
        }
        size_t n = resample(&s_turn.down, s_pcm, samples, s_pcm16);
        if (s_turn.gen == s_gen.load()) {
            mark(M_AUDIO);
            xStreamBufferSend(s_out, s_pcm16, n * sizeof(int16_t), 0);
        }
        s_turn.pcm_out += n;
        s_turn.kbps = info.bitrate_kbps;
    }
    if (off) {
        memmove(s_turn.mp3, s_turn.mp3 + off, s_turn.mp3_len - off);
        s_turn.mp3_len -= off;
    }
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    if (s_turn.mp3_ended && s_turn.kbps > 0) {
        /* All of it is here: what's decoded plus what the bitrate says the rest holds. */
        uint32_t rest = (uint32_t)((uint64_t)s_turn.mp3_len * 8 * MIC_RATE / (s_turn.kbps * 1000));
        m.pcm_frames = s_turn.pcm_out - m.pcm_start + rest;
    }
    if (s_turn.mp3_ended && !s_turn.mp3_len) {
        if (s_turn.pcm_out == m.pcm_start) {
            /* The stream brought nothing that decodes: show it instead. */
            tts_fallback("nothing decodable arrived");
            return;
        }
        ESP_LOGI(TAG, "tts: message %s: spoken: %u bytes, %d frames, HTTP %d", m.id, (unsigned)s_turn.tts_bytes,
                 s_turn.tts_frames, s_turn.tts_status);
        m.pcm_end = s_turn.pcm_out;
        m.pcm_frames = s_turn.pcm_out - m.pcm_start;
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
}

/* Ends the turn once the reply is complete and spoken, or on timeouts. */
static void check_turn(void)
{
    int64_t t = now_us();
    if (s_turn.phase == P_WAIT_FINAL && t - s_turn.end_sent_us > FINAL_TIMEOUT_US) {
        on_dictation_end(true);
        return;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    bool text = s_turn.text;
    bool complete = s_turn.nmsgs > 0;
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!s_turn.msgs[i].done || s_turn.msgs[i].tts == TTS_HELD || s_turn.msgs[i].tts == TTS_QUEUED ||
            s_turn.msgs[i].tts == TTS_ACTIVE) {
            complete = false;
            break;
        }
    }
    if (t - s_turn.start_us > (text ? TEXT_TURN_CAP_US : TURN_CAP_US)) {
        ESP_LOGW(TAG, "turn hit the time cap");
        /* A voice turn that waited out the cap on a busy agent got no reply at all. */
        if (!text && !s_turn.nmsgs) {
            turn_fail("NO REPLY FROM MUSE");
            return;
        }
        /* Finished only if every message is, and the agent isn't still working. */
        turn_done(complete && !s_turn.agent_busy);
        return;
    }
    if (!s_turn.nmsgs) {
        /* Muse says it's still on it: say so, and play its reply when it comes. */
        if (!text && s_turn.acked && s_turn.agent_busy && s_incoming_used && t - s_turn.chat_us > DETACH_US) {
            if (s_turn.judge) {
                /* A probe never announces itself and never waits
                 * for a late reply: it just ends, silently. */
                ESP_LOGI(TAG, "judge probe: no reply in time; ending it silently");
                turn_done(false);
                return;
            }
            turn_detach();
            return;
        }
        /* Wait as long as the agent says it's working; the turn cap still applies. */
        if (t - s_turn.chat_us > (text ? TEXT_REPLY_TIMEOUT_US : REPLY_TIMEOUT_US) && !s_turn.agent_busy) {
            turn_fail("NO REPLY FROM MUSE");
        }
        return;
    }
    if (!complete) {
        return;
    }
    if (t - s_turn.last_event_us < SETTLE_US) {
        return;
    }
    if (s_turn.agent_busy && !s_turn.detached && t - s_turn.last_content_us < (text ? TEXT_BUSY_HOLD_US : BUSY_HOLD_US)) {
        return;
    }
    ESP_LOGI(TAG, "turn done: %d message(s) in %.1fs", s_turn.nmsgs, (t - s_turn.start_us) / 1e6);
    log_marks();
    /* Still working (or told so): its next message comes in the background.
     * A judge probe is never armed: its late reply must not play either. */
    bool more = !text && s_incoming_used && !s_turn.judge && (s_turn.detached || s_turn.agent_busy);
    turn_done(true);
    if (more) {
        pending_arm();
    }
}

/* ---- Inbound dispatch ---- */

/* Splits NDJSON; calls fn for each complete line. */
static void feed_lines(stream_t *s, const uint8_t *data, size_t len, void (*fn)(cJSON *))
{
    int64_t id = s->id;
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch != '\n') {
            if (s->len == s->cap - 1 && !s->overflow && s->cap < SUB_LINE_MAX) {
                /* A long reply's done event carries its whole text. */
                char *grown = static_cast<char *>(heap_caps_realloc(s->line, s->cap * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (grown) {
                    s->line = grown;
                    s->cap *= 2;
                }
            }
            if (s->len < s->cap - 1) {
                s->line[s->len++] = ch;
            } else {
                s->overflow = true;
            }
            continue;
        }
        if (s->overflow) {
            ESP_LOGW(TAG, "stream %lld: skipped a line over %u bytes", (long long)s->id, (unsigned)s->cap);
        } else if (s->len) {
            cJSON *j = cJSON_ParseWithLength(s->line, s->len);
            if (j) {
                fn(j);
                cJSON_Delete(j);
            }
        }
        if (!alive(s, id)) {
            return;   /* fn ended the stream */
        }
        s->len = 0;
        s->overflow = false;
    }
}

static void stream_data(stream_t *s, ConstByteSpan data)
{
    if (data.empty()) {
        return;
    }
    switch (s->kind) {
    case K_SUB:
        feed_lines(s, data.data(), data.size(), on_event);
        break;
    case K_DICT:
        feed_lines(s, data.data(), data.size(), on_dictation_line);
        break;
    case K_CHAT: {
        size_t take = data.size() < s->cap - 1 - s->len ? data.size() : s->cap - 1 - s->len;
        memcpy(s->line + s->len, data.data(), take);
        s->len += take;
        break;
    }
    case K_TTS:
        if (s->id == s_turn.tts_id) {
            tts_data(data.data(), data.size());
        }
        break;
    case K_PROBE:
        if (!s_probe_first_us) {
            s_probe_first_us = now_us();
        }
        s_probe_bytes += data.size();
        break;
#if CONFIG_MUSE_REALTIME_VOICE
    case K_CALL:
    case K_END_CALL:
        muse_voice_call_data(s->id, data.data(), data.size());
        break;
#endif
    default:
        break;
    }
}

/* Returns false when the connection has to go. */
static bool stream_end(stream_t *s, bool ok)
{
    switch (s->kind) {
    case K_SUB:
        ESP_LOGW(TAG, "subscription ended");
        return false;
    case K_DICT:
        close_stream(s);
        on_dictation_end(ok);
        break;
    case K_CHAT:
        if (ok) {
            on_chat_ack(s);
        }
        close_stream(s);
        s_turn.chat_id = 0;
        if (!ok) {
            turn_fail("MUSE DIDN'T TAKE IT");
        }
        break;
    case K_TTS:
        tts_end(s, ok);
        break;
    case K_PROBE: {
        int status = s->status;
        int prefix = s_probe_prefix;
        close_stream(s);
        ESP_LOGI(TAG, "tts probe: %s path: HTTP %d, %u bytes, first byte +%d ms, ended %s",
                 prefix ? "older" : "api", status, (unsigned)s_probe_bytes,
                 s_probe_first_us ? (int)((s_probe_first_us - s_probe_open_us) / 1000) : -1,
                 ok ? "cleanly" : "early");
        if (!ok && status == 404 && !prefix) {
            probe_open(1);   /* the older path gets its try, as with a real fetch */
        } else {
            s_probe_stage = PROBE_DONE;
        }
        break;
    }
#if CONFIG_MUSE_REALTIME_VOICE
    case K_CALL:
    case K_END_CALL: {
        int64_t id = s->id;
        int status = s->status;
        close_stream(s);
        muse_voice_call_stream_end(id, ok, status);
        break;
    }
#endif
    default:
        break;
    }
    return true;
}

static bool on_http_error(stream_t *s, const ApplicationResponseView &resp)
{
    char body[160];
    size_t n = resp.body.size() < sizeof(body) - 1 ? resp.body.size() : sizeof(body) - 1;
    memcpy(body, resp.body.data(), n);
    body[n] = '\0';
    ESP_LOGW(TAG, "stream %lld: HTTP %d %s", (long long)s->id, (int)resp.status, body);
    return stream_end(s, false);
}

static bool on_frame(const DecodedServiceFrame &f)
{
    stream_t *s = find_stream(f.stream_id);
    if (!s) {
        return true;
    }
    switch (f.kind) {
    case ServiceFrameKind::Response:
        s->status = f.response.status;
        if (f.response.status >= 400) {
            return on_http_error(s, f.response);
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (s->kind == K_CALL) {
            const char *date = nullptr;
            size_t date_len = 0;
            for (size_t i = 0; i < f.response.headers.size(); i++) {
                const HeaderView &h = f.response.headers[i];
                if (h.key.size() == 4 && !strncasecmp(h.key.data(), "date", 4)) {
                    date = h.value.data();
                    date_len = h.value.size();
                }
            }
            muse_voice_call_head(s->id, f.response.status, date, date_len);
        }
#endif
        stream_data(s, f.response.body);
        if (f.response.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::BodyChunk:
        stream_data(s, f.body_chunk.data);
        if (f.body_chunk.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::Reset:
        ESP_LOGW(TAG, "stream %lld reset: %.*s", (long long)f.stream_id, (int)f.reset.reason.size(),
                 f.reset.reason.data());
        return stream_end(s, false);
    default:
        break;
    }
    return true;
}

/* Handles whatever the server sent. Returns false if the connection failed. */
static bool poll_socket(void)
{
    static HeaderView hdrs[16];
    for (int budget = 0; budget < 8; budget++) {
        /* Hold off while the MP3 buffer is nearly full: TCP pushes back on the VM. */
        if (s_turn.tts_msg >= 0 && MP3_BUF - s_turn.mp3_len < MP3_POLL_ROOM) {
            return true;
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (muse_voice_call_rx_full()) {
            return true;   /* the voice task is behind on the call's audio */
        }
#endif
        ssize_t n = ws_recv(s_conn.tls, s_conn.rx, SCRATCH, false);
        if (n == -2) {
            return true;
        }
        if (n == 0 || n == -1) {
            ESP_LOGW(TAG, "%s", n ? "receive error" : "server closed the connection");
            return false;
        }
        s_conn.last_rx_us = now_us();
        if (n == -3) {
            continue;
        }
        auto in = s_conn.session->ProcessInboundWebSocketPayload(ConstByteSpan(s_conn.rx, n),
                                                                 ByteSpan(s_conn.tf, SCRATCH),
                                                                 ByteSpan(s_conn.sr, SCRATCH),
                                                                 Span<HeaderView>(hdrs, 16));
        if (!in.ok()) {
            ESP_LOGW(TAG, "inbound frame: %s", in.status.str());
            return false;
        }
        if (in.frame_status == InboundFrameStatus::Complete && !on_frame(in.frame)) {
            return false;
        }
        if (!s_connected) {
            return false;   /* a handler hit a send failure */
        }
    }
    return true;
}

/* ---- Task ---- */

static void drop_connection(const char *why)
{
    bool in_turn = s_turn.phase != P_IDLE;
    disconnect(why);
    s_auto_next_us = now_us() + s_auto_backoff_us;
    if (in_turn) {
        turn_fail("LOST CONNECTION TO MUSE");
    }
    muse_hatch_report(MUSE_HATCH_UNTESTED, "");
}

/* A realtime call is starting, running or ending. */
static bool call_busy(void)
{
#if CONFIG_MUSE_REALTIME_VOICE
    return muse_voice_call_busy();
#else
    return false;
#endif
}

static void handle(const cmd_t &cmd)
{
    switch (cmd.type) {
    case CMD_CONNECT:
        if (s_turn.phase == P_IDLE && !call_busy()) {
            disconnect("reconnect requested");
            ensure_connected();
        }
        break;
    case CMD_FORGET:
        if (s_turn.phase != P_IDLE) {
            turn_fail("SETTINGS CHANGED");
        }
        disconnect("settings changed");
        pending_clear();
        forget_vm();
        s_auto_next_us = 0;
        s_auto_backoff_us = AUTO_RETRY_MIN_US;
        break;
    case CMD_BEGIN:
        if (cmd.gen == s_gen.load()) {
            turn_begin(cmd.gen);
        }
        break;
    case CMD_END:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase == P_LISTEN) {
            s_turn.end_requested = true;
        }
        break;
    case CMD_CANCEL:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase != P_IDLE) {
            ESP_LOGI(TAG, "turn cancelled");
            turn_finish();
        }
        break;
    case CMD_TEXT:
        if (s_turn.phase != P_IDLE && !s_turn.text) {
            muse_hatch_console("error", "BUSY WITH A VOICE TURN", nullptr);
        } else {
            text_begin(cmd.text);
        }
        free(cmd.text);
        break;
    case CMD_TEXT_CANCEL:
        if (s_turn.text && s_turn.phase != P_IDLE) {
            turn_fail("CANCELLED");
        }
        break;
    case CMD_WAKE:   /* only ends hatch_task's resting wait */
        break;
    case CMD_INCOMING:
        if (cmd.gen != s_gen.load()) {
            break;   /* a press came first: the rows stay held, offered again once idle */
        }
        if (s_turn.phase != P_IDLE) {
            /* A typed turn has the session: end the voice task's wait, and offer them after it. */
            ev_t ev = {};
            ev.type = MUSE_HATCH_EV_ERROR;
            ev.gen = cmd.gen;
            xQueueSend(s_events, &ev, pdMS_TO_TICKS(200));
            break;
        }
        incoming_play(cmd.gen);
        break;
    }
}

static void hatch_task(void *arg)
{
    (void)arg;
    for (;;) {
        cmd_t cmd;
        /* Resting, the socket's keepalive (PING_US) needs no quicker polls.
         * Resting unconnected, Wi-Fi may nap (muse_wifi_nap): wait for a
         * turn or for waking (CMD_WAKE) instead of watching it. A call
         * wakes it too. */
        int wait_ms = call_busy() ? 2
                      : !s_connected ? (s_resting ? -1 : 200)
                      : s_turn.phase != P_IDLE ? 2
                      : s_resting ? 500 : 20;
        TickType_t wait = wait_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(wait_ms);
        if (xQueueReceive(s_cmds, &cmd, wait) == pdTRUE) {
            handle(cmd);
            while (xQueueReceive(s_cmds, &cmd, 0) == pdTRUE) {
                handle(cmd);
            }
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (!muse_voice_call_poll()) {
            drop_connection("call send failed");
            continue;
        }
#endif
        pending_expire(now_us());   /* connected or not */
        if (s_connected) {
            s_probe_armed = true;   /* the boot TTS probe may borrow a row's id once the session is up */
        }
        if (!s_connected) {
            if (!muse_wifi_connected()) {
                s_auto_next_us = 0;
                s_auto_backoff_us = AUTO_RETRY_MIN_US;
            } else if (muse_hatch_configured() && now_us() >= s_auto_next_us) {
                if (ensure_connected()) {
                    s_auto_next_us = INT64_MAX;   /* until it drops */
                    s_auto_backoff_us = AUTO_RETRY_MIN_US;
                } else {
                    s_auto_next_us = now_us() + s_auto_backoff_us;
                    s_auto_backoff_us = s_auto_backoff_us * 2 < AUTO_RETRY_MAX_US ? s_auto_backoff_us * 2
                                                                                   : AUTO_RETRY_MAX_US;
                }
            }
            continue;
        }

        /* Resting, Wi-Fi may nap; don't wait for the server to go quiet. */
        if (s_resting && !muse_wifi_connected()) {
            drop_connection("Wi-Fi down");
            continue;
        }
        if (!poll_socket()) {
            drop_connection("receive failed");
            continue;
        }
        bool sent = true;
        if (s_turn.phase == P_LISTEN) {
            sent = VOICE_NOTE ? (s_turn.api_turn ? record_hold() : record_note()) : pump_mic();
        }
        if (!sent) {
            drop_connection("send failed");
            continue;
        }
        if (s_turn.phase == P_WAIT_REPLY) {
            release_held();
            start_tts();
            decode();
        }
        if (!s_connected) {
            continue;
        }
        check_turn();
        if (s_turn.phase == P_IDLE && s_pending.replies) {
            s_incoming = true;   /* held rows not played yet (a press or a typed turn came first) */
        }

        int64_t t = now_us();
        if (t - s_conn.last_rx_us > DEAD_US) {
            drop_connection("server went quiet");
        } else if (s_turn.phase == P_IDLE && !call_busy() && !s_pending.active && t - s_conn.last_use_us > IDLE_CLOSE_US) {
            disconnect("idle");
            muse_hatch_report(MUSE_HATCH_UNTESTED, "");
            s_auto_next_us = INT64_MAX;   /* the next turn connects */
        } else if (t - s_conn.last_ping_us > PING_US) {
            s_conn.last_ping_us = t;
            if (!ws_send_ping(s_conn.tls)) {
                drop_connection("ping failed");
            }
        }
    }
}

/* ---- Public API ---- */

static void post(cmd_type_t type, uint32_t gen)
{
    if (s_cmds) {
        cmd_t cmd{ type, gen, nullptr };
        xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(100));
    }
}

static void drain_out(void)
{
    static int16_t junk[256];
    while (xStreamBufferReceive(s_out, junk, sizeof(junk), 0)) {
    }
}

extern "C" void muse_hatch_start(void)
{
    if (s_cmds) {
        return;
    }
    cJSON_Hooks hooks = { json_alloc, heap_caps_free };
    cJSON_InitHooks(&hooks);
    /* Keep the command/event queues out of internal DRAM, which Wi-Fi, BLE and
     * mbedTLS can exhaust: when the allocation failed here hatch_task never
     * started and every turn was silently dropped. Fall back to internal RAM
     * on parts without usable PSRAM. */
    s_cmds = xQueueCreateWithCaps(16, sizeof(cmd_t), MALLOC_CAP_SPIRAM);
    if (!s_cmds) {
        s_cmds = xQueueCreate(16, sizeof(cmd_t));
    }
    s_events = xQueueCreateWithCaps(16, sizeof(ev_t), MALLOC_CAP_SPIRAM);
    if (!s_events) {
        s_events = xQueueCreate(16, sizeof(ev_t));
    }
    /* A byte over: a stream buffer made with caps keeps one back (FreeRTOS's
     * static buffers do), and with an odd room left, a send that fills it stops
     * halfway through a sample. */
    s_in = xStreamBufferCreateWithCaps(IN_BYTES + 1, 1, MALLOC_CAP_SPIRAM);
    s_out = xStreamBufferCreateWithCaps(OUT_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_turn.chunk = static_cast<uint8_t *>(psram_alloc(DICT_CHUNK_BYTES + sizeof(MUSE_HATCH_NOTE_TAIL)));
    s_turn.mp3 = static_cast<uint8_t *>(psram_alloc(MP3_BUF));
    s_turn.note = VOICE_NOTE ? static_cast<uint8_t *>(psram_alloc(NOTE_PART_BYTES)) : nullptr;
    /* No s_turn.hold here: the STT hold buffer is allocated per turn
     * in turn_begin and freed in turn_finish (see there for why). */
    s_turn.texts = static_cast<char *>(psram_alloc(MAX_MSGS * TEXT_MAX));   /* captions just stay untimed without it */
    s_pcm = static_cast<int16_t *>(psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t)));
    s_pcm16 = static_cast<int16_t *>(psram_alloc((MINIMP3_MAX_SAMPLES_PER_FRAME + 8) * sizeof(int16_t)));
    for (auto &s : s_streams) {
        s.line = static_cast<char *>(psram_alloc(NDJSON_LINE_MAX));
        s.cap = NDJSON_LINE_MAX;
    }
    s_turn.tts_msg = -1;
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_init();   /* calls stay unavailable if it fails; notes still work */
#endif
    /* Stack in PSRAM: TLS, Noise and the MP3 decoder (~16 KB of scratch) all run here. */
    if (!s_cmds || !s_events || !s_in || !s_out || !s_turn.chunk || !s_turn.mp3 || (VOICE_NOTE && !s_turn.note) || !s_pcm || !s_pcm16 ||
        xTaskCreatePinnedToCoreWithCaps(hatch_task, "muse_chat", 48 * 1024, nullptr, 5, nullptr, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "start failed");
    }
}

extern "C" void muse_hatch_chat_connect(void)
{
    post(CMD_CONNECT, 0);
}

extern "C" void muse_hatch_chat_forget(void)
{
    post(CMD_FORGET, 0);
}

extern "C" bool muse_hatch_ready(void)
{
    return s_cmds && muse_hatch_configured() && muse_wifi_connected();
}

extern "C" void muse_hatch_turn_arm_judge(const char *note_message)
{
    strlcpy(s_arm_note_msg, note_message ? note_message : "", sizeof(s_arm_note_msg));
    s_arm_judge.store(true);
}

extern "C" void muse_hatch_turn_arm_followup(void)
{
    s_arm_followup.store(true);
}

extern "C" void muse_hatch_turn_begin(void)
{
    uint32_t gen = ++s_gen;
    xStreamBufferReset(s_in);
    drain_out();
    post(CMD_BEGIN, gen);
}

extern "C" void muse_hatch_turn_audio(const int16_t *pcm, size_t frames)
{
    size_t bytes = frames * sizeof(int16_t);
    if (xStreamBufferSend(s_in, pcm, bytes, 0) != bytes) {
        ESP_LOGW(TAG, "mic backlog full, dropped audio");
    }
}

/* Both ends move whole frames, and the buffer holds a whole number of them (see
 * its creation), so a send that fills it never splits one. */
extern "C" size_t muse_hatch_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferSend(s_in, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

extern "C" void muse_hatch_turn_end(void)
{
    post(CMD_END, s_gen.load());
}

extern "C" void muse_hatch_turn_cancel(void)
{
    s_arm_judge.store(false);   /* an abandoned turn leaves no arm behind */
    s_arm_followup.store(false);
    uint32_t gen = s_gen.load();
    ++s_gen;
    /* An external-TTS fetch for this turn can be blocking the
     * session task for seconds; cut its socket now so the queued
     * CMD_CANCEL (and the next turn's CMD_BEGIN) are handled as
     * soon as the fetch unwinds, not when it would have ended.
     * Every caller of this function is on the voice task (or the
     * link build's equivalent), never the session task itself,
     * and with no fetch in flight this is a no-op (1123v). */
    muse_tts_abort_inflight();
    post(CMD_CANCEL, gen);
    drain_out();
}

extern "C" void muse_hatch_set_resting(bool resting)
{
    if (s_resting.exchange(resting) && !resting) {
        post(CMD_WAKE, 0);
    }
}

#if CONFIG_MUSE_REALTIME_VOICE
/* ---- For the realtime call (muse_voice_call_priv.h), on this task ---- */

/* The call sizes its reply-buffer headroom by the largest frame body. */
static_assert(SCRATCH <= MUSE_SESSION_FRAME_MAX, "inbound frames outgrew the call's reply headroom");

extern "C" int64_t muse_session_call_open(bool media, const char *path, const char *content_type, const char *body,
                                          bool end_body)
{
    if (!s_connected) {
        return 0;
    }
    return open_stream(media ? K_CALL : K_END_CALL, "POST", path, content_type,
                       media ? "application/x-ndjson" : "application/json", body, end_body);
}

extern "C" bool muse_session_call_send(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    if (!s_connected) {
        return false;
    }
    if (!find_stream(id)) {
        return true;   /* the stream already ended: nothing to send it */
    }
    return send_body(id, data, len, end_body);
}

extern "C" void muse_session_call_reset(int64_t id)
{
    send_reset(id);
}

extern "C" bool muse_session_call_connect(void)
{
    return ensure_connected();
}

extern "C" void muse_session_call_wake(void)
{
    post(CMD_WAKE, 0);
}
#endif

extern "C" void muse_hatch_text_turn(char *text)
{
    cmd_t cmd{ CMD_TEXT, 0, text };
    if (!s_cmds || !muse_hatch_configured()) {
        muse_hatch_console("error", "MUSE NOT SET UP", nullptr);
        free(text);
    } else if (xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        muse_hatch_console("error", "BUSY", nullptr);
        free(text);
    }
}

extern "C" void muse_hatch_text_cancel(void)
{
    post(CMD_TEXT_CANCEL, 0);
}

extern "C" bool muse_hatch_incoming(void)
{
    s_incoming_used = true;
    if (!s_incoming.exchange(false)) {
        return false;
    }
    /* A turn of its own, numbered here like a press's, so a press that follows replaces it. */
    uint32_t gen = ++s_gen;
    drain_out();
    post(CMD_INCOMING, gen);
    return true;
}

extern "C" muse_hatch_ev_t muse_hatch_turn_event(char *text, size_t cap)
{
    ev_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.gen == s_gen.load()) {
            strlcpy(text, ev.text, cap);
            return ev.type;
        }
    }
    return MUSE_HATCH_EV_NONE;
}

/* Both caption paging and the rim follow the message at the playback cursor. */
static int reply_message_at(size_t played)
{
    int message = -1;
    for (int i = 0; i < s_turn.nmsgs; i++) {
        const msg_t &m = s_turn.msgs[i];
        /* A message held back from speech ends TTS_FINISHED without ever
         * playing (pcm_end 0): it must not take the cursor from one that did. */
        if (m.tts >= TTS_ACTIVE && m.len && m.pcm_start <= played && (m.tts == TTS_ACTIVE || m.pcm_end)) message = i;
    }
    return message;
}

static uint32_t reply_frames(const msg_t &m, size_t caption_len)
{
    return m.pcm_frames ? m.pcm_frames : (uint32_t)((uint64_t)caption_len * MIC_RATE / SPEECH_CHARS_PER_S);
}

extern "C" float muse_turn_progress(size_t played, int *message)
{
    int i = reply_message_at(played);
    if (message) *message = i;
    if (i < 0) return 0;
    const msg_t &m = s_turn.msgs[i];
    size_t len = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
    uint32_t frames = reply_frames(m, len);
    if (!frames) return 0;
    size_t elapsed = played - m.pcm_start;
    bool complete = m.tts == TTS_FINISHED && m.pcm_end && played >= m.pcm_end;
    if (complete) return 1;
    float fraction = (float)elapsed / frames;
    return fraction < 0.99f ? fraction : 0.99f;
}

extern "C" bool muse_hatch_turn_caption(size_t played, char *out, size_t cap)
{
    if (!s_turn.texts) return false;
    int i = reply_message_at(played);
    const msg_t *m = i >= 0 ? &s_turn.msgs[i] : nullptr;
    const char *text = i >= 0 ? s_turn.texts + i * TEXT_MAX : nullptr;
    if (!m) {
        /* Nothing said yet: the reply's opening page, to read while the speech is on its way. */
        for (int i = 0; i < s_turn.nmsgs && s_turn.texts; i++) {
            if (s_turn.msgs[i].len) {
                return muse_hatch_caption_at(s_turn.texts + i * TEXT_MAX, 0, out, cap);
            }
        }
        return false;
    }
    size_t len = CAPTION_LEN(text);
    uint32_t frames = reply_frames(*m, len);
    size_t at = frames ? (size_t)((uint64_t)(played - m->pcm_start) * len / frames) : 0;
    if (at >= len) {
        at = len ? len - 1 : 0;
    }

    return muse_hatch_caption_at(text, at, out, cap);
}

extern "C" size_t muse_hatch_turn_read(int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferReceive(s_out, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

/* Bench test: decodes the embedded test_reply.mp3 exactly as a reply is decoded. */
static size_t mp3_selftest(int16_t **pcm_out)
{
    extern const uint8_t mp3_start[] asm("_binary_test_reply_mp3_start");
    extern const uint8_t mp3_end[] asm("_binary_test_reply_mp3_end");
    size_t len = mp3_end - mp3_start;
    mp3dec_t *dec = (mp3dec_t *)psram_alloc(sizeof(mp3dec_t));
    int16_t *pcm = (int16_t *)psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    size_t cap = MIC_RATE * 10;
    int16_t *out = (int16_t *)psram_alloc(cap * sizeof(int16_t));
    if (!dec || !pcm || !out) {
        free(dec);
        free(pcm);
        free(out);
        return 0;
    }
    mp3dec_init(dec);
    resampler_t rs;
    int rate = 0, frames = 0;
    size_t off = 0, n = 0;
    int64_t t0 = now_us();
    while (off < len) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(dec, mp3_start + off, len - off, pcm, &info);
        if (!info.frame_bytes) {
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        frames++;
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                pcm[k] = (pcm[2 * k] + pcm[2 * k + 1]) / 2;
            }
        }
        if (rate != info.hz) {
            rate = info.hz;
            resampler_init(&rs, info.hz, MIC_RATE);
        }
        if (n + (size_t)samples * MIC_RATE / rate + 2 > cap) {
            break;
        }
        n += resample(&rs, pcm, samples, out + n);
    }
    ESP_LOGI(TAG, "mp3 selftest: %u bytes, %d frames at %d Hz -> %u samples (%.2f s) in %lld ms",
             (unsigned)len, frames, rate, (unsigned)n, n / (double)MIC_RATE, (now_us() - t0) / 1000);
    free(dec);
    free(pcm);
    *pcm_out = out;
    return n;
}

struct selftest_t {
    TaskHandle_t caller;
    int16_t *pcm;
    size_t n;
};

/* minimp3 wants ~16 KB of stack, more than the voice task has. */
extern "C" size_t muse_hatch_mp3_selftest(int16_t **pcm_out)
{
    selftest_t st = { xTaskGetCurrentTaskHandle(), nullptr, 0 };
    auto body = [](void *arg) {
        auto *st = (selftest_t *)arg;
        st->n = mp3_selftest(&st->pcm);
        xTaskNotifyGive(st->caller);
        vTaskSuspend(NULL);   /* the caller deletes it, which frees the PSRAM stack */
    };
    TaskHandle_t task;
    if (xTaskCreatePinnedToCoreWithCaps(body, "mp3_selftest", 32 * 1024, &st, 5, &task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return 0;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDeleteWithCaps(task);
    *pcm_out = st.pcm;
    return st.n;
}
