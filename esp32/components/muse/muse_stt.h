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
 * External speech-to-text for voice turns (1123t). A voice turn normally
 * goes to Muse as a voice note and Muse transcribes it. When an
 * external transcription API is configured (MUSE_STT_API), the session
 * instead holds the recording, wraps it in a WAV with true sizes, posts
 * it to the configured OpenAI-compatible transcription endpoint and
 * sends the returned text as the turn's message. Any failure falls back
 * to the voice note, so a misconfigured endpoint can cost latency but
 * never the turn.
 *
 * The pure helpers (WAV header, multipart framing, response parsing,
 * outcome and mode decisions) are host-tested in tests/test_muse_stt.py;
 * only the HTTP transport and the Kconfig/console state are device glue.
 */

/* Why a transcription attempt ended the way it did. */
typedef enum {
    MUSE_STT_OK = 0,          /* text is in the caller's buffer */
    MUSE_STT_FAIL_TIMEOUT,    /* the request exceeded its time budget */
    MUSE_STT_FAIL_NET,        /* no HTTP exchange happened at all */
    MUSE_STT_FAIL_HTTP,       /* the endpoint answered non-200 */
    MUSE_STT_FAIL_BADRESP,    /* 200 but no usable "text" in the body */
    MUSE_STT_FAIL_EMPTY,      /* 200 with a blank "text" */
} muse_stt_outcome_t;

/* Runtime selection override (console >stt=): follows the build config
 * by default; a bench can force either side without rebuilding. */
enum {
    MUSE_STT_RUNTIME_AUTO = -1,
    MUSE_STT_RUNTIME_PLATFORM = 0,
    MUSE_STT_RUNTIME_API = 1,
};

#define MUSE_STT_WAV_HEADER 44

/* Writes the canonical 44-byte PCM WAVE header with the true sizes
 * (the voice note's header leaves both sizes at the "unknown" value;
 * a transcription endpoint wants a well-formed file). Mono 16-bit. */
void muse_stt_wav_header(uint8_t out[MUSE_STT_WAV_HEADER], uint32_t pcm_bytes, uint32_t rate);

/* multipart/form-data framing for the transcription request. The
 * boundary is fixed: nothing in the payload can contain it, and a
 * constant keeps the host tests byte-exact. */
extern const char muse_stt_boundary[];
int muse_stt_part_file_head(char *out, size_t cap);
int muse_stt_part_field(char *out, size_t cap, const char *name, const char *value);
int muse_stt_part_tail(char *out, size_t cap);

/* Pulls the "text" string out of a transcription response body,
 * decoding JSON string escapes (\" \\ \/ \b \f \n \r \t and \uXXXX,
 * including surrogate pairs). Writes at most cap-1 bytes plus the NUL;
 * returns false when there is no string "text" to take. *out_len, when
 * given, receives the full decoded length even when it was truncated. */
bool muse_stt_extract_text(const char *json, size_t len, char *out, size_t cap, size_t *out_len);

/* True when a transcript carries nothing a reply could answer. */
bool muse_stt_text_blank(const char *s);

/* The fallback decision, in one place so every failure mode is a test:
 * a timeout outranks a transport error, which outranks the HTTP
 * status, which outranks what the body held. */
muse_stt_outcome_t muse_stt_decide(bool timed_out, bool transport_ok, int http_status,
                                   bool extracted, bool blank);

/* Mode decision for one turn: the API side is taken only when it is
 * selected (build config, or forced at runtime) and the turn is not a
 * wake judge probe — a probe's meaning rides in the voice note's
 * message field, so probes always stay on the platform path. */
bool muse_stt_api_for(bool cfg_enabled, int runtime, bool judge);

/* ---- Device glue ---- */

/* True when the build/runtime selection wants the API for some turn
 * (judge probes excluded by muse_stt_api_for_turn). A build without
 * the feature never selects it: it has no endpoint and no hold
 * buffer, so the runtime override only picks within an enabled
 * build. */
bool muse_stt_api_selected(void);
bool muse_stt_api_for_turn(bool judge);

/* The outcome's short name, for fallback log lines. */
const char *muse_stt_outcome_name(muse_stt_outcome_t outcome);

/*
 * Posts `wav` (header + PCM) to the configured endpoint and, on
 * MUSE_STT_OK, leaves the transcript in `out`. http_status and
 * elapsed_ms are filled in when given. Runs on the caller's task and
 * can block for the request's whole time budget (~15 s).
 */
muse_stt_outcome_t muse_stt_transcribe(const uint8_t *wav, size_t wav_len, char *out, size_t cap,
                                       int *http_status, int64_t *elapsed_ms);

/* Console state: the runtime override and its status line. */
void muse_stt_set_runtime(int runtime);
int muse_stt_runtime(void);
void muse_stt_print_status(void);

#ifdef __cplusplus
}
#endif
