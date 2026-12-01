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

#include "muse_stt.h"

#include <stdio.h>
#include <string.h>

/* STT_CORE_BEGIN: pure helpers, compiled on the host by
 * tests/test_muse_stt.py. No IDF, no globals, no I/O beyond the
 * caller's buffers. */

const char muse_stt_boundary[] = "----MuseSttBoundary9f2e7c";

static void put_u16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void muse_stt_wav_header(uint8_t out[MUSE_STT_WAV_HEADER], uint32_t pcm_bytes, uint32_t rate)
{
    memcpy(out + 0, "RIFF", 4);
    put_u32(out + 4, 36 + pcm_bytes);
    memcpy(out + 8, "WAVE", 4);
    memcpy(out + 12, "fmt ", 4);
    put_u32(out + 16, 16);          /* fmt chunk size */
    put_u16(out + 20, 1);           /* PCM */
    put_u16(out + 22, 1);           /* mono */
    put_u32(out + 24, rate);
    put_u32(out + 28, rate * 2);    /* byte rate: 16-bit mono */
    put_u16(out + 32, 2);           /* block align */
    put_u16(out + 34, 16);          /* bits per sample */
    memcpy(out + 36, "data", 4);
    put_u32(out + 40, pcm_bytes);
}

int muse_stt_part_file_head(char *out, size_t cap)
{
    int n = snprintf(out, cap,
                     "--%s\r\n"
                     "Content-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
                     "Content-Type: audio/wav\r\n"
                     "\r\n",
                     muse_stt_boundary);
    return n >= 0 && (size_t)n < cap ? n : -1;
}

int muse_stt_part_field(char *out, size_t cap, const char *name, const char *value)
{
    if (!value || !*value) {
        return 0;   /* an empty field is left out, not sent blank */
    }
    /* The leading CRLF is the delimiter's own: it terminates the
     * previous part's body (for the first field, the WAV itself). */
    int n = snprintf(out, cap,
                     "\r\n--%s\r\n"
                     "Content-Disposition: form-data; name=\"%s\"\r\n"
                     "\r\n"
                     "%s",
                     muse_stt_boundary, name, value);
    return n >= 0 && (size_t)n < cap ? n : -1;
}

int muse_stt_part_tail(char *out, size_t cap)
{
    int n = snprintf(out, cap, "\r\n--%s--\r\n", muse_stt_boundary);
    return n >= 0 && (size_t)n < cap ? n : -1;
}

/* One decoded character: emits its UTF-8 bytes, returns the count. */
static size_t utf8_emit(char *out, uint32_t cp)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* Reads four hex digits at p (bounded by end); -1 when they aren't. */
static int hex4(const char *p, const char *end)
{
    if (end - p < 4) {
        return -1;
    }
    int v = 0;
    for (int i = 0; i < 4; i++) {
        int d = hex_digit(p[i]);
        if (d < 0) {
            return -1;
        }
        v = v * 16 + d;
    }
    return v;
}

/*
 * Decodes the JSON string that starts at `p` (just past its opening
 * quote) into out/cap. Returns the decoded length, with the full
 * length in *full when it exceeded the buffer (out still holds a
 * NUL-terminated prefix, cut only between characters), or -1 when
 * the string is malformed or never terminates before `end`.
 */
static long json_string_decode(const char *p, const char *end, char *out, size_t cap, size_t *full)
{
    size_t total = 0;    /* the full decoded length */
    size_t written = 0;  /* what actually landed in out (a prefix of it) */
    bool cut = false;    /* a unit didn't fit: nothing later may land either */
    while (p < end && *p != '"') {
        char tmp[4];
        size_t tn;
        unsigned char c = (unsigned char)*p;
        if (c == '\\') {
            if (p + 1 >= end) {
                return -1;
            }
            char e = p[1];
            p += 2;
            switch (e) {
            case '"': tmp[0] = '"'; tn = 1; break;
            case '\\': tmp[0] = '\\'; tn = 1; break;
            case '/': tmp[0] = '/'; tn = 1; break;
            case 'b': tmp[0] = '\b'; tn = 1; break;
            case 'f': tmp[0] = '\f'; tn = 1; break;
            case 'n': tmp[0] = '\n'; tn = 1; break;
            case 'r': tmp[0] = '\r'; tn = 1; break;
            case 't': tmp[0] = '\t'; tn = 1; break;
            case 'u': {
                int cp = hex4(p, end);
                if (cp < 0) {
                    return -1;
                }
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    /* A high surrogate wants its low half; without one
                     * it decodes as the replacement character. */
                    int lo = -1;
                    if (end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        lo = hex4(p + 2, end);
                    }
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                if (cp == 0) {
                    cp = 0xFFFD;   /* a decoded NUL would cut every C-string consumer */
                }
                tn = utf8_emit(tmp, (uint32_t)cp);
                break;
            }
            default:
                return -1;
            }
        } else if (c < 0x20) {
            return -1;   /* a raw control character is not valid JSON */
        } else {
            tmp[0] = (char)c;
            tn = 1;
            p += 1;
        }
        if (cap && !cut && written + tn < cap) {
            memcpy(out + written, tmp, tn);
            written += tn;
        } else if (cap) {
            cut = true;   /* out holds a true prefix of the decoded text */
        }
        total += tn;
    }
    if (p >= end) {
        return -1;   /* ran out of body before the closing quote */
    }
    if (cap) {
        if (written < total) {
            /* The prefix was cut: never leave half a UTF-8 character
             * at the cut. Find the last character's lead byte; when
             * its sequence is incomplete — even when only the lead
             * itself made it in — drop it too. A complete one (and
             * plain ASCII) is kept whole. */
            size_t start = written;
            while (start > 0 && (out[start - 1] & 0xC0) == 0x80) {
                start--;
            }
            if (start > 0) {
                unsigned char lead = (unsigned char)out[start - 1];
                size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
                if (written - (start - 1) < need) {
                    written = start - 1;
                }
            }
        }
        out[written] = '\0';
    }
    if (full) {
        *full = total;
    }
    return (long)total;
}

bool muse_stt_extract_text(const char *json, size_t len, char *out, size_t cap, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!json || (cap && !out)) {
        return false;
    }
    const char *end = json + len;
    /* The response is a JSON object; anything else is not a
     * transcription response at all. */
    const char *p = json;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        p++;
    }
    if (p >= end || *p != '{') {
        return false;
    }
    /* Scan the top level only: strings are skipped whole (so a "text"
     * mentioned inside one can't pose as the key), and a "text" key
     * counts only as a direct member of the outer object — a nested
     * object's "text" (a segment's, say) is not the transcript. */
    int depth = 0;
    bool in_str = false;
    for (; p < end; p++) {
        char c = *p;
        if (in_str) {
            if (c == '\\' && p + 1 < end) {
                p++;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            if (depth == 1 && p + 6 <= end && memcmp(p + 1, "text", 4) == 0 && p[5] == '"') {
                const char *q = p + 6;
                while (q < end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) {
                    q++;
                }
                if (q < end && *q == ':') {
                    q++;
                    while (q < end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) {
                        q++;
                    }
                    if (q < end && *q == '"') {
                        size_t full = 0;
                        long got = json_string_decode(q + 1, end, out, cap, &full);
                        if (got < 0) {
                            return false;
                        }
                        if (out_len) {
                            *out_len = full;
                        }
                        return true;
                    }
                }
            }
            in_str = true;
            continue;
        }
        if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            depth--;
            if (depth == 0) {
                break;   /* the outer object has ended; nothing after it is a member */
            }
        }
    }
    return false;
}

bool muse_stt_text_blank(const char *s)
{
    if (!s) {
        return true;
    }
    for (; *s; s++) {
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r' && *s != '\v' && *s != '\f') {
            return false;
        }
    }
    return true;
}

muse_stt_outcome_t muse_stt_decide(bool timed_out, bool transport_ok, int http_status,
                                   bool extracted, bool blank)
{
    if (timed_out) {
        return MUSE_STT_FAIL_TIMEOUT;
    }
    if (!transport_ok) {
        return MUSE_STT_FAIL_NET;
    }
    if (http_status != 200) {
        return MUSE_STT_FAIL_HTTP;
    }
    if (!extracted) {
        return MUSE_STT_FAIL_BADRESP;
    }
    if (blank) {
        return MUSE_STT_FAIL_EMPTY;
    }
    return MUSE_STT_OK;
}

bool muse_stt_api_for(bool cfg_enabled, int runtime, bool judge)
{
    if (judge) {
        return false;
    }
    if (runtime == MUSE_STT_RUNTIME_PLATFORM) {
        return false;
    }
    if (runtime == MUSE_STT_RUNTIME_API) {
        return true;
    }
    return cfg_enabled;
}

/* STT_CORE_END */

#ifndef MUSE_STT_HOST_TEST

#include <stdatomic.h>
#include <stdlib.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "muse_stt";

/* Build config snapshot. The string values exist only when the
 * feature is on; an off build still answers the console honestly. */
#ifdef CONFIG_MUSE_STT_API
#define STT_CFG_ENABLED 1
#define STT_CFG_URL CONFIG_MUSE_STT_API_URL
#define STT_CFG_KEY CONFIG_MUSE_STT_API_KEY
#define STT_CFG_MODEL CONFIG_MUSE_STT_API_MODEL
#define STT_CFG_LANGUAGE CONFIG_MUSE_STT_API_LANGUAGE
#else
#define STT_CFG_ENABLED 0
#define STT_CFG_URL ""
#define STT_CFG_KEY ""
#define STT_CFG_MODEL ""
#define STT_CFG_LANGUAGE ""
#endif

#define STT_TIMEOUT_MS 15000        /* the spec's ~15 s whole-request budget */
#define STT_MAX_RESPONSE (16 * 1024)

/* Written by the console task, read by the session task: atomic. */
static _Atomic int s_runtime = MUSE_STT_RUNTIME_AUTO;

typedef struct {
    char *buf;
    size_t len;
    bool overflow;
} stt_resp_t;

/* Writes all of p or fails; a short write on a stream this size is an
 * error worth falling back over, not a retry loop. A no-progress
 * write may only wait out the whole-request budget from t0. */
static bool write_all(esp_http_client_handle_t c, const char *p, size_t n, int64_t t0)
{
    while (n) {
        int w = esp_http_client_write(c, p, (int)n);
        if (w < 0) {
            return false;
        }
        if (w == 0) {
            if ((esp_timer_get_time() - t0) / 1000 >= STT_TIMEOUT_MS) {
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

bool muse_stt_api_selected(void)
{
    /* The runtime override picks within a build that has the feature:
     * an off build has no endpoint configured and no hold buffer, so
     * it can never select the API, whatever the console says. An
     * enabled build with an empty URL is not configured at all and
     * behaves exactly like the default tier. */
    return STT_CFG_ENABLED && STT_CFG_URL[0] ? muse_stt_api_for(true, atomic_load(&s_runtime), false) : false;
}

bool muse_stt_api_for_turn(bool judge)
{
    return STT_CFG_ENABLED && STT_CFG_URL[0] ? muse_stt_api_for(true, atomic_load(&s_runtime), judge) : false;
}

const char *muse_stt_outcome_name(muse_stt_outcome_t outcome)
{
    switch (outcome) {
    case MUSE_STT_OK: return "ok";
    case MUSE_STT_FAIL_TIMEOUT: return "timeout";
    case MUSE_STT_FAIL_NET: return "network error";
    case MUSE_STT_FAIL_HTTP: return "http status";
    case MUSE_STT_FAIL_BADRESP: return "unusable response";
    case MUSE_STT_FAIL_EMPTY: return "empty transcript";
    }
    return "?";
}

muse_stt_outcome_t muse_stt_transcribe(const uint8_t *wav, size_t wav_len, char *out, size_t cap,
                                       int *http_status, int64_t *elapsed_ms)
{
    int64_t t0 = esp_timer_get_time();
    if (http_status) {
        *http_status = 0;
    }
    if (elapsed_ms) {
        *elapsed_ms = 0;
    }
    out[0] = '\0';

    /* The request body: file head, the WAV, the fields, the tail. The
     * pieces are built once here so the length is known up front. */
    char head[256], fields[512], tail[64];
    int head_len = muse_stt_part_file_head(head, sizeof(head));
    int model_len = muse_stt_part_field(fields, sizeof(fields), "model", STT_CFG_MODEL);
    int lang_len = model_len >= 0
                       ? muse_stt_part_field(fields + model_len, sizeof(fields) - (size_t)model_len,
                                             "language", STT_CFG_LANGUAGE)
                       : -1;
    int tail_len = muse_stt_part_tail(tail, sizeof(tail));
    if (head_len < 0 || model_len < 0 || lang_len < 0 || tail_len < 0) {
        ESP_LOGW(TAG, "stt: request framing failed");
        return MUSE_STT_FAIL_NET;
    }
    size_t fields_len = (size_t)(model_len + lang_len);
    int total = head_len + (int)wav_len + (int)fields_len + tail_len;

    stt_resp_t resp = { .buf = heap_caps_malloc(STT_MAX_RESPONSE + 1, MALLOC_CAP_SPIRAM) };
    if (!resp.buf) {
        ESP_LOGW(TAG, "stt: no memory for the response");
        return MUSE_STT_FAIL_NET;
    }

    esp_http_client_config_t cfg = {
        .url = STT_CFG_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = STT_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        free(resp.buf);
        return MUSE_STT_FAIL_NET;
    }
    char ctype[96];
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", muse_stt_boundary);
    esp_http_client_set_header(c, "Content-Type", ctype);
    if (STT_CFG_KEY[0]) {
        char auth[512];
        int an = snprintf(auth, sizeof(auth), "Bearer %s", STT_CFG_KEY);
        if (an < 0 || (size_t)an >= sizeof(auth)) {
            ESP_LOGW(TAG, "stt: the configured api key does not fit the header buffer; sending it truncated");
        }
        esp_http_client_set_header(c, "Authorization", auth);
    }

    bool timed_out = false;
    bool transport_ok = false;
    int status = 0;
    esp_err_t err = esp_http_client_open(c, total);
    if (err == ESP_OK &&
        write_all(c, head, (size_t)head_len, t0) &&
        write_all(c, (const char *)wav, wav_len, t0) &&
        write_all(c, fields, fields_len, t0) &&
        write_all(c, tail, (size_t)tail_len, t0)) {
        /* Each phase gets only the budget the earlier phases left:
         * the client's per-operation timeout is re-armed to the
         * remainder, so the whole request stays near the budget
         * instead of stacking a fresh timeout per phase. */
        int rem = STT_TIMEOUT_MS - (int)((esp_timer_get_time() - t0) / 1000);
        if (rem <= 0) {
            timed_out = true;
        } else {
            esp_http_client_set_timeout_ms(c, rem);
            int headers = esp_http_client_fetch_headers(c);
            status = esp_http_client_get_status_code(c);
            if (headers >= 0) {
                transport_ok = true;
                int expected = esp_http_client_get_content_length(c);
                for (;;) {
                    int64_t elapsed = (esp_timer_get_time() - t0) / 1000;
                    if (elapsed >= STT_TIMEOUT_MS) {
                        timed_out = true;   /* the budget is the whole request's */
                        transport_ok = false;
                        break;
                    }
                    /* Every blocking read is armed with only the
                     * budget that is left, never a fresh one. */
                    esp_http_client_set_timeout_ms(c, (int)(STT_TIMEOUT_MS - elapsed));
                    size_t room = STT_MAX_RESPONSE - resp.len;
                    if (!room) {
                        /* Exactly full is not overflow until one more
                         * byte proves there is more. A probe that only
                         * completes past the budget is a timeout, not
                         * a (16 KiB) transcript. */
                        char probe;
                        int r = esp_http_client_read(c, &probe, 1);
                        if (r > 0) {
                            resp.overflow = true;
                        } else if (r < 0) {
                            transport_ok = false;
                        } else if ((esp_timer_get_time() - t0) / 1000 >= STT_TIMEOUT_MS) {
                            timed_out = true;
                            transport_ok = false;
                        }
                        break;
                    }
                    int r = esp_http_client_read(c, resp.buf + resp.len, (int)room);
                    if (r < 0) {
                        transport_ok = false;
                        break;
                    }
                    if (r == 0) {
                        break;
                    }
                    resp.len += (size_t)r;
                }
                if (resp.overflow) {
                    ESP_LOGW(TAG, "stt: response exceeded %d bytes", STT_MAX_RESPONSE);
                    transport_ok = false;   /* a truncated body is not a transcript */
                } else if (expected > 0 && resp.len != (size_t)expected) {
                    transport_ok = false;   /* the body did not arrive whole */
                }
            }
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    int64_t took_ms = (esp_timer_get_time() - t0) / 1000;
    if (!transport_ok && took_ms >= STT_TIMEOUT_MS) {
        timed_out = true;   /* a stall the socket timeout cut short */
    }
    if (http_status) {
        *http_status = status;
    }
    if (elapsed_ms) {
        *elapsed_ms = took_ms;
    }

    resp.buf[resp.len] = '\0';
    bool extracted = false;
    bool blank = true;
    if (transport_ok && status == 200) {
        size_t full = 0;
        extracted = muse_stt_extract_text(resp.buf, resp.len, out, cap, &full);
        blank = extracted && muse_stt_text_blank(out);
        if (extracted && full >= cap) {
            ESP_LOGW(TAG, "stt: transcript truncated (%u of %u bytes kept)",
                     (unsigned)strlen(out), (unsigned)full);
        }
    }
    muse_stt_outcome_t outcome = muse_stt_decide(timed_out, transport_ok, status, extracted, blank);
    free(resp.buf);
    return outcome;
}

void muse_stt_set_runtime(int runtime)
{
    atomic_store(&s_runtime, runtime);
}

int muse_stt_runtime(void)
{
    return atomic_load(&s_runtime);
}

void muse_stt_print_status(void)
{
    int runtime = atomic_load(&s_runtime);
    const char *sel = !STT_CFG_ENABLED
                          ? "platform (feature off in this build)"
                          : runtime == MUSE_STT_RUNTIME_API
                                ? "api (forced)"
                                : runtime == MUSE_STT_RUNTIME_PLATFORM
                                      ? "platform (forced)"
                                      : "api (config)";
    printf("@stt {\"mode\":\"%s\",\"url\":\"%s\",\"model\":\"%s\",\"language\":\"%s\",\"key\":%s}\n",
           sel, STT_CFG_URL, STT_CFG_MODEL, STT_CFG_LANGUAGE, STT_CFG_KEY[0] ? "\"set\"" : "\"empty\"");
    fflush(stdout);
}

#endif /* MUSE_STT_HOST_TEST */
