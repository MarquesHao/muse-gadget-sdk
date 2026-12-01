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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * External text-to-speech for reply messages (1123u). A reply is
 * normally spoken by the VM's own TTS stream, fetched by message id.
 * When an external synthesis API is configured (MUSE_TTS_API), the
 * session instead posts the reply's kept text to the configured
 * endpoint — Alibaba Cloud Model Studio's CosyVoice over its
 * DashScope HTTP API — downloads the MP3 the answer names and plays
 * it through the same decoder and caption pacing. Any failure with
 * nothing downloaded falls back to the VM's stream for that message,
 * so a misconfigured endpoint can cost latency but never the reply's
 * voice; a download that dies part-way plays what arrived, as the
 * VM's stream already does.
 *
 * The pure helpers (request body, audio-URL extraction, outcome and
 * action decisions) are host-tested in tests/test_muse_tts.py; only
 * the HTTP transport and the Kconfig/console state are device glue.
 */

/* Why a synthesis attempt ended the way it did. */
typedef enum {
    MUSE_TTS_OK = 0,          /* audio was downloaded and fed */
    MUSE_TTS_FAIL_TIMEOUT,    /* the attempt exceeded its time budget */
    MUSE_TTS_FAIL_NET,        /* no complete HTTP exchange happened */
    MUSE_TTS_FAIL_HTTP,       /* an endpoint answered non-200 */
    MUSE_TTS_FAIL_BADRESP,    /* 200 but no usable audio URL in the body */
    MUSE_TTS_FAIL_EMPTY,      /* the audio URL downloaded as zero bytes */
} muse_tts_outcome_t;

/* Runtime selection override (console >tts=): follows the build
 * config by default; a bench can force either side without
 * rebuilding. */
enum {
    MUSE_TTS_RUNTIME_AUTO = -1,
    MUSE_TTS_RUNTIME_PLATFORM = 0,
    MUSE_TTS_RUNTIME_API = 1,
};

/* What the session does with an attempt's ending: play what the
 * download brought (the whole MP3, or the part of it that arrived
 * before a failure), or — when nothing arrived at all — fetch the
 * message's speech from the VM's own stream instead. */
typedef enum {
    MUSE_TTS_PLAY = 0,
    MUSE_TTS_PLATFORM,
} muse_tts_action_t;

/* Builds the synthesis request body,
 *   {"model":..., "input":{"text":..., "voice":...,
 *                           "format":"mp3","sample_rate":24000,
 *                           "rate":<rate>}}
 * with JSON string escaping (quotes, backslashes, control
 * characters; UTF-8 passes through). text_len bounds the text, which
 * need not be NUL-terminated. rate_x100 is the speech rate in
 * percent (120 = 1.2x, the configured default; 100 and below zero
 * alike give the natural pace "1"). Returns the body length, or -1
 * when it does not fit in cap bytes. */
int muse_tts_build_body(char *out, size_t cap, const char *model, const char *voice,
                        const char *text, size_t text_len, int rate_x100);

/* Pulls the audio file URL out of a non-streaming synthesis
 * response: the string value of the first "url" key whose value
 * starts with "http" (the response's output.audio.url; an error
 * body has none). JSON string escapes are decoded. Writes at most
 * cap-1 bytes plus the NUL; returns false when there is no such
 * string to take. */
bool muse_tts_extract_url(const char *json, size_t len, char *out, size_t cap);

/* Whether a download's first bytes can be MP3 at all: an ID3 tag
 * or an MPEG frame sync somewhere in the window. A 200 answer
 * that is an error page in disguise fails this, so the caller
 * treats the response as unusable instead of feeding the decoder
 * bytes it can never play. */
bool muse_tts_audio_plausible(const uint8_t *buf, size_t len);

/* The synthesis POST's outcome, in one place so every failure mode
 * is a test: a timeout outranks a transport error, which outranks
 * the HTTP status, which outranks what the body held. */
muse_tts_outcome_t muse_tts_decide(bool timed_out, bool transport_ok, int http_status,
                                   bool extracted);

/* The play-or-platform decision: anything the download fed is
 * played (a failure that arrived part-way keeps its part, as on the
 * VM's stream); only an attempt that fed nothing goes to the VM. */
muse_tts_action_t muse_tts_action(size_t bytes_fed);

/* Mode decision for one message: the API side is taken only when it
 * is selected (build config, or forced at runtime). */
bool muse_tts_api_for(bool cfg_enabled, int runtime);

/* ---- Device glue ---- */

/* True when the build/runtime selection wants the API for replies.
 * A build without the feature never selects it: it has no endpoint
 * configured, so the runtime override only picks within an enabled
 * build. An enabled build with an empty URL is not configured at
 * all and behaves exactly like the default tier. */
bool muse_tts_api_selected(void);

/* The outcome's short name, for fallback log lines. */
const char *muse_tts_outcome_name(muse_tts_outcome_t outcome);

/* Hands one downloaded chunk to the session. Returning false aborts
 * the download (the turn the speech belongs to has moved on). */
typedef bool (*muse_tts_sink_t)(void *ctx, const uint8_t *data, size_t len);

typedef struct {
    int http_status;    /* the status of the exchange that decided the outcome:
                           the synthesis POST's, or the audio download's when
                           the download ran and answered */
    size_t bytes_fed;   /* audio bytes handed to the sink */
    int64_t elapsed_ms; /* POST start to the attempt's end */
    int64_t first_ms;   /* POST start to the first audio byte, -1 when none */
} muse_tts_stats_t;

/*
 * Synthesizes `text` at the configured endpoint and feeds the MP3
 * to `sink` as it downloads. Runs on the caller's task and can block
 * for the attempt's whole time budget (~15 s across both requests).
 * stats is filled in when given.
 */
/* The caller's own cancellation test, polled at the attempt's
 * phase boundaries beside the abort sequence: true when the
 * turn this attempt belongs to has been cancelled. The session
 * implements it against its atomic generation, which a cancel
 * bumps before anything else — so a cancel that lands between
 * the caller's two snapshots (its generation, then the abort
 * epoch below) is still seen at the first boundary, where the
 * epoch alone would have adopted it as baseline. */
typedef bool (*muse_tts_abort_check_t)(void *ctx);

/*
 * abort_epoch is the caller's snapshot of muse_tts_abort_epoch(),
 * taken where the caller snapshots its own turn generation: any
 * abort that lands after that snapshot — even one that lands
 * before the attempt has registered a client — stops the
 * attempt at its next phase boundary instead of being mistaken
 * for its baseline.
 */
muse_tts_outcome_t muse_tts_synthesize(const char *text, size_t text_len, muse_tts_sink_t sink,
                                       void *ctx, muse_tts_stats_t *stats, uint32_t abort_epoch,
                                       muse_tts_abort_check_t abort_check, void *abort_check_ctx);

/* The current abort sequence; see muse_tts_synthesize. */
uint32_t muse_tts_abort_epoch(void);

/*
 * Cuts an in-flight synthesis attempt short from another task
 * (the session's turn cancel, when the owner interrupts a reply
 * whose speech is still being fetched). The attempt's owner
 * keeps its client throughout: this only closes the socket out
 * from under the blocking call, which then fails as a transport
 * error and unwinds by the usual rules. A no-op when no attempt
 * is in flight.
 */
void muse_tts_abort_inflight(void);

/* Console state: the runtime override and its status line. */
void muse_tts_set_runtime(int runtime);
int muse_tts_runtime(void);
void muse_tts_print_status(void);

#ifdef __cplusplus
}
#endif
