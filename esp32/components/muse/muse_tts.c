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

#include "muse_tts.h"

#include <stdio.h>
#include <string.h>

/* TTS_CORE_BEGIN: pure helpers, compiled on the host by
 * tests/test_muse_tts.py. No IDF, no globals, no I/O beyond the
 * caller's buffers. */

/* ---- Request body ---- */

typedef struct {
    char *out;
    size_t cap;
    size_t len;
    bool ok;
} bodyw_t;

static void bw_ch(bodyw_t *w, char c)
{
    if (w->len + 1 >= w->cap) {
        w->ok = false;   /* the last byte stays reserved for the NUL */
        return;
    }
    w->out[w->len++] = c;
}

static void bw_str(bodyw_t *w, const char *s)
{
    for (; *s; s++) {
        bw_ch(w, *s);
    }
}

/* Appends s as a JSON string's contents: quotes, backslashes and
 * control characters are escaped, everything else (UTF-8 included)
 * passes through as it is. */
static void bw_esc(bodyw_t *w, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': bw_str(w, "\\\""); break;
        case '\\': bw_str(w, "\\\\"); break;
        case '\n': bw_str(w, "\\n"); break;
        case '\r': bw_str(w, "\\r"); break;
        case '\t': bw_str(w, "\\t"); break;
        default:
            if (c < 0x20) {
                bw_str(w, "\\u00");
                bw_ch(w, hex[c >> 4]);
                bw_ch(w, hex[c & 15]);
            } else {
                bw_ch(w, (char)c);
            }
            break;
        }
    }
}

int muse_tts_build_body(char *out, size_t cap, const char *model, const char *voice,
                        const char *text, size_t text_len, int rate_x100)
{
    if (!out || !model || !voice || !text) {
        return -1;
    }
    if (rate_x100 <= 0) {
        rate_x100 = 100;   /* no rate configured: the natural pace */
    }
    char rate[16];
    int whole = rate_x100 / 100, frac = rate_x100 % 100;
    if (!frac) {
        snprintf(rate, sizeof(rate), "%d", whole);
    } else if (!(frac % 10)) {
        snprintf(rate, sizeof(rate), "%d.%d", whole, frac / 10);
    } else {
        snprintf(rate, sizeof(rate), "%d.%02d", whole, frac);
    }
    bodyw_t w = { .out = out, .cap = cap, .len = 0, .ok = true };
    bw_str(&w, "{\"model\":\"");
    bw_esc(&w, model, strlen(model));
    bw_str(&w, "\",\"input\":{\"text\":\"");
    bw_esc(&w, text, text_len);
    bw_str(&w, "\",\"voice\":\"");
    bw_esc(&w, voice, strlen(voice));
    bw_str(&w, "\",\"format\":\"mp3\",\"sample_rate\":24000,\"rate\":");
    bw_str(&w, rate);
    bw_str(&w, "}}");
    if (!w.ok) {
        return -1;
    }
    out[w.len] = '\0';
    return (int)w.len;
}

/* ---- Response parsing ---- */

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
        out[2] = (char)(0x80 | ((cp & 0x3F) & 0x3F));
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

static bool url_host_ok(const char *v, size_t n, size_t plen)
{
    if (n <= plen) {
        return false;
    }
    char ch = v[plen];
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
        return true;
    }
    if (ch == '[' && n > plen + 1) {
        char c2 = v[plen + 1];   /* an IPv6 literal's first character */
        return (c2 >= '0' && c2 <= '9') || (c2 >= 'a' && c2 <= 'f') ||
               (c2 >= 'A' && c2 <= 'F') || c2 == ':';
    }
    return false;
}

bool muse_tts_extract_url(const char *json, size_t len, char *out, size_t cap)
{
    if (!json || !out || !cap) {
        return false;
    }
    const char *end = json + len;
    /* The response is a JSON object; anything else is not a
     * synthesis response at all. */
    const char *p = json;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        p++;
    }
    if (p >= end || *p != '{') {
        return false;
    }
    /* Scan every key at any depth: strings are skipped whole (so a
     * "url" mentioned inside one can't pose as the key), and the
     * first "url" whose value decodes whole and starts with "http"
     * is the audio file. An error body carries no such key. */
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
            if (end - p >= 5 && memcmp(p + 1, "url", 3) == 0 && p[4] == '"') {
                const char *q = p + 5;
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
                        if (got >= 0 && full < cap &&
                            ((full >= 8 && memcmp(out, "http://", 7) == 0 && url_host_ok(out, full, 7)) ||
                             (full >= 9 && memcmp(out, "https://", 8) == 0 && url_host_ok(out, full, 8)))) {
                            return true;
                        }
                        /* Not the audio URL — malformed, longer than
                         * the buffer holds, or not a web address —
                         * keep scanning for another "url" key. */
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

bool muse_tts_audio_plausible(const uint8_t *buf, size_t len)
{
    if (!buf) {
        return false;
    }
    if (len >= 3 && memcmp(buf, "ID3", 3) == 0) {
        return true;
    }
    for (size_t i = 0; i + 1 < len; i++) {
        /* A frame sync, not just the sync bits: the layer field
         * (bits 2..1 of the second byte) is never the reserved
         * 00 — a JPEG's FF D8 FF E0 header fails exactly there. */
        if (buf[i] == 0xFF && (buf[i + 1] & 0xE0) == 0xE0 && ((buf[i + 1] >> 1) & 0x3) != 0) {
            return true;   /* an MPEG audio frame sync */
        }
    }
    return false;
}

/* ---- Decisions ---- */

muse_tts_outcome_t muse_tts_decide(bool timed_out, bool transport_ok, int http_status,
                                   bool extracted)
{
    if (timed_out) {
        return MUSE_TTS_FAIL_TIMEOUT;
    }
    if (!transport_ok) {
        return MUSE_TTS_FAIL_NET;
    }
    if (http_status != 200) {
        return MUSE_TTS_FAIL_HTTP;
    }
    if (!extracted) {
        return MUSE_TTS_FAIL_BADRESP;
    }
    return MUSE_TTS_OK;
}

muse_tts_action_t muse_tts_action(size_t bytes_fed)
{
    return bytes_fed > 0 ? MUSE_TTS_PLAY : MUSE_TTS_PLATFORM;
}

bool muse_tts_api_for(bool cfg_enabled, int runtime)
{
    if (runtime == MUSE_TTS_RUNTIME_PLATFORM) {
        return false;
    }
    if (runtime == MUSE_TTS_RUNTIME_API) {
        return true;
    }
    return cfg_enabled;
}

/* TTS_CORE_END */

#ifndef MUSE_TTS_HOST_TEST

#include <stdatomic.h>
#include <stdlib.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "muse_tts";

/* Build config snapshot. The string values exist only when the
 * feature is on; an off build still answers the console honestly. */
#ifdef CONFIG_MUSE_TTS_API
#define TTS_CFG_ENABLED 1
#define TTS_CFG_URL CONFIG_MUSE_TTS_API_URL
#define TTS_CFG_KEY CONFIG_MUSE_TTS_API_KEY
#define TTS_CFG_MODEL CONFIG_MUSE_TTS_API_MODEL
#define TTS_CFG_VOICE CONFIG_MUSE_TTS_API_VOICE
#define TTS_CFG_RATE CONFIG_MUSE_TTS_API_RATE
#else
#define TTS_CFG_ENABLED 0
#define TTS_CFG_URL ""
#define TTS_CFG_KEY ""
#define TTS_CFG_MODEL ""
#define TTS_CFG_VOICE ""
#define TTS_CFG_RATE 120
#endif

#define TTS_TIMEOUT_MS 15000        /* the attempt's whole budget, both requests */
#define TTS_MAX_RESPONSE (16 * 1024)
#define TTS_BODY_CAP (4 * 1024)
#define TTS_URL_CAP 1024
#define TTS_CHUNK 4096
/* The session's MP3 buffer size (MP3_BUF in muse_chat_session.cpp):
 * a longer file's tail could not be kept there anyway, so the
 * download stops at a full buffer and plays what it holds. */
#define TTS_MAX_AUDIO (512 * 1024)

/* Written by the console task, read by the session task: atomic. */
static _Atomic int s_runtime = MUSE_TTS_RUNTIME_AUTO;

/* The client of the attempt in flight, if any (1123v), and the
 * handshake that lets another task cut it without ever touching
 * a freed client. s_inflight_state: 0 = none, 1 = active,
 * 2 = a cancel is working on it. The owner registers (pointer,
 * then state 1) after init; at teardown it CASes 1 -> 0 and
 * only then closes and cleans up — if the CAS finds 2, a cancel
 * is inside cancel_request on the still-live client, and the
 * owner waits for the cancel to hand the state back to 0
 * before touching the client. The cancel CASes 1 -> 2 before
 * loading the pointer, so the pointer it uses is one the owner
 * cannot free underneath it. Attempts run one at a time on the
 * session task, so the plain snapshot below is safe. */
static _Atomic(esp_http_client_handle_t) s_inflight;
static _Atomic int s_inflight_state;
/* Bumped by every abort, registered or not: an abort that lands
 * before an attempt registers (or while it is still connecting)
 * is seen at the attempt's phase boundaries and read loops. The
 * baseline is the caller's snapshot (muse_tts_abort_epoch,
 * taken beside its own generation snapshot), never a value read
 * inside the attempt — an abort landing between the caller's
 * snapshot and the call is then seen, not adopted as baseline. */
static _Atomic unsigned s_abort_seq;
static unsigned s_attempt_seq;
/* The caller's cancellation test for the attempt in flight
 * (session task only, like the attempt itself). */
static muse_tts_abort_check_t s_abort_check;
static void *s_abort_check_ctx;

static void inflight_register(esp_http_client_handle_t c)
{
    atomic_store(&s_inflight, c);
    atomic_store(&s_inflight_state, 1);
}

static void inflight_clear(void)
{
    int expected = 1;
    if (!atomic_compare_exchange_strong(&s_inflight_state, &expected, 0)) {
        while (atomic_load(&s_inflight_state) == 2) {
            vTaskDelay(1);   /* a cancel is finishing on the socket */
        }
        atomic_store(&s_inflight_state, 0);
    }
    atomic_store(&s_inflight, NULL);
}

static bool abort_seen(void)
{
    if (atomic_load(&s_abort_seq) != s_attempt_seq) {
        return true;
    }
    /* The caller's own test covers the one interleaving the
     * sequence cannot: a cancel that lands after the caller's
     * generation snapshot but before its epoch snapshot is the
     * epoch's baseline, yet the generation has already moved. */
    return s_abort_check && s_abort_check(s_abort_check_ctx);
}

typedef struct {
    char *buf;
    size_t len;
    bool overflow;
} tts_resp_t;

/* Milliseconds of the attempt's budget left at t0's clock; 0 when
 * it has run out. Every blocking step is armed with only this, so
 * the two requests share one budget instead of stacking timeouts. */
static int budget_left(int64_t t0)
{
    int64_t left = TTS_TIMEOUT_MS - (esp_timer_get_time() - t0) / 1000;
    return left > 0 ? (int)left : 0;
}

/* Writes all of p or fails; a short write on a stream this size is
 * an error worth falling back over, not a retry loop. A no-progress
 * write may only wait out the whole-attempt budget from t0. */
static bool write_all(esp_http_client_handle_t c, const char *p, size_t n, int64_t t0)
{
    while (n) {
        int left = budget_left(t0);
        if (left <= 0) {
            return false;
        }
        /* Every write is armed with only the budget that is left,
         * never the whole attempt's. */
        esp_http_client_set_timeout_ms(c, left);
        int w = esp_http_client_write(c, p, (int)n);
        if (w < 0) {
            return false;
        }
        if (w == 0) {
            if ((esp_timer_get_time() - t0) / 1000 >= TTS_TIMEOUT_MS) {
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

bool muse_tts_api_selected(void)
{
    /* The runtime override picks within a build that has the
     * feature: an off build has no endpoint configured, so it can
     * never select the API, whatever the console says. An enabled
     * build with an empty URL is not configured at all and behaves
     * exactly like the default tier. */
    return TTS_CFG_ENABLED && TTS_CFG_URL[0] ? muse_tts_api_for(true, atomic_load(&s_runtime)) : false;
}

const char *muse_tts_outcome_name(muse_tts_outcome_t outcome)
{
    switch (outcome) {
    case MUSE_TTS_OK: return "ok";
    case MUSE_TTS_FAIL_TIMEOUT: return "timeout";
    case MUSE_TTS_FAIL_NET: return "network error";
    case MUSE_TTS_FAIL_HTTP: return "http status";
    case MUSE_TTS_FAIL_BADRESP: return "unusable response";
    case MUSE_TTS_FAIL_EMPTY: return "empty audio";
    }
    return "?";
}

/* The synthesis POST: sends the body, collects the (small) JSON
 * answer in resp. Returns the decide() outcome; on MUSE_TTS_OK the
 * audio URL is in url. */
static muse_tts_outcome_t tts_post(const char *body, int body_len, tts_resp_t *resp, char *url,
                                   size_t url_cap, int64_t t0, int *http_status)
{
    esp_http_client_config_t cfg = {
        .url = TTS_CFG_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = budget_left(t0),
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return MUSE_TTS_FAIL_NET;
    }
    inflight_register(c);
    if (abort_seen()) {
        inflight_clear();
        esp_http_client_cleanup(c);
        return MUSE_TTS_FAIL_NET;   /* cut before any blocking I/O */
    }
    esp_http_client_set_header(c, "Content-Type", "application/json");
    if (TTS_CFG_KEY[0]) {
        char auth[512];
        int an = snprintf(auth, sizeof(auth), "Bearer %s", TTS_CFG_KEY);
        if (an < 0 || (size_t)an >= sizeof(auth)) {
            ESP_LOGW(TAG, "tts api: the configured api key does not fit the header buffer; sending it truncated");
        }
        esp_http_client_set_header(c, "Authorization", auth);
    }

    bool timed_out = false;
    bool transport_ok = false;
    int status = 0;
    /* Re-arm with what is left right before connecting: client init
     * and the header sets above ran on the value sampled at entry. */
    int open_budget = budget_left(t0);
    if (open_budget > 0) {
        esp_http_client_set_timeout_ms(c, open_budget);
    }
    esp_err_t err = open_budget > 0 ? esp_http_client_open(c, body_len) : ESP_ERR_TIMEOUT;
    if (err == ESP_OK && write_all(c, body, (size_t)body_len, t0)) {
        /* Each phase gets only the budget the earlier phases left. */
        int rem = budget_left(t0);
        if (rem <= 0) {
            timed_out = true;
        } else if (abort_seen()) {
            /* A cancel landed while the request was being sent:
             * the attempt is over before its answer could matter. */
        } else {
            esp_http_client_set_timeout_ms(c, rem);
            int headers = esp_http_client_fetch_headers(c);
            status = esp_http_client_get_status_code(c);
            if (headers >= 0) {
                transport_ok = true;
                int expected = esp_http_client_get_content_length(c);
                for (;;) {
                    if (abort_seen()) {
                        transport_ok = false;
                        break;
                    }
                    int left = budget_left(t0);
                    if (left <= 0) {
                        timed_out = true;   /* the budget is the whole attempt's */
                        transport_ok = false;
                        break;
                    }
                    /* Every blocking read is armed with only the
                     * budget that is left, never a fresh one. */
                    esp_http_client_set_timeout_ms(c, left);
                    size_t room = TTS_MAX_RESPONSE - resp->len;
                    if (!room) {
                        /* Exactly full is not overflow until one more
                         * byte proves there is more. A probe that only
                         * completes past the budget is a timeout, not
                         * a (16 KiB) answer. */
                        char probe;
                        int r = esp_http_client_read(c, &probe, 1);
                        if (r > 0) {
                            resp->overflow = true;
                        } else if (r < 0) {
                            transport_ok = false;
                        } else if (budget_left(t0) <= 0) {
                            timed_out = true;
                            transport_ok = false;
                        }
                        break;
                    }
                    int r = esp_http_client_read(c, resp->buf + resp->len, (int)room);
                    if (r < 0) {
                        transport_ok = false;
                        break;
                    }
                    if (r == 0) {
                        break;
                    }
                    resp->len += (size_t)r;
                    if (expected > 0 && resp->len == (size_t)expected) {
                        break;   /* length-proven complete, whatever the clock says now */
                    }
                }
                if (resp->overflow) {
                    ESP_LOGW(TAG, "tts api: response exceeded %d bytes", TTS_MAX_RESPONSE);
                    transport_ok = false;   /* a truncated body is not an answer */
                } else if (expected > 0 && resp->len != (size_t)expected) {
                    transport_ok = false;   /* the body did not arrive whole */
                }
            }
        }
    }
    inflight_clear();
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (!transport_ok && budget_left(t0) <= 0) {
        timed_out = true;   /* a stall the socket timeout cut short */
    }
    if (http_status) {
        *http_status = status;
    }

    resp->buf[resp->len] = '\0';
    bool extracted = false;
    if (transport_ok && status == 200) {
        extracted = muse_tts_extract_url(resp->buf, resp->len, url, url_cap);
    }
    if (!timed_out && budget_left(t0) <= 0 && !(transport_ok && status == 200 && extracted)) {
        timed_out = true;   /* failed with the budget spent: the timeout outranks the rest */
    }
    return muse_tts_decide(timed_out, transport_ok, status, extracted);
}

/* The audio download: streams the file at url into the sink. The
 * outcome keeps the failure's real name even when part of the file
 * already reached the sink — the caller's action decision goes by
 * the byte count, as on the VM's own stream. */
static muse_tts_outcome_t tts_get(const char *url, muse_tts_sink_t sink, void *ctx, char *chunk,
                                  int64_t t0, muse_tts_stats_t *st, int *get_status)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = budget_left(t0),
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return MUSE_TTS_FAIL_NET;
    }
    inflight_register(c);
    if (abort_seen()) {
        inflight_clear();
        esp_http_client_cleanup(c);
        return MUSE_TTS_FAIL_NET;   /* cut before any blocking I/O */
    }
    muse_tts_outcome_t outcome = MUSE_TTS_FAIL_NET;
    bool aborted = false;
    bool audio_judged = false;
    uint8_t head[16];
    size_t head_len = 0;
    /* Re-arm with what is left right before connecting: client init
     * above ran on the value sampled for the config. */
    int rem = budget_left(t0);
    if (rem > 0) {
        esp_http_client_set_timeout_ms(c, rem);
    }
    if (rem <= 0) {
        outcome = MUSE_TTS_FAIL_TIMEOUT;
    } else if (esp_http_client_open(c, 0) != ESP_OK) {
        outcome = budget_left(t0) <= 0 ? MUSE_TTS_FAIL_TIMEOUT : MUSE_TTS_FAIL_NET;
    } else if ((rem = budget_left(t0)) <= 0) {
        outcome = MUSE_TTS_FAIL_TIMEOUT;   /* the open spent the whole budget */
    } else if (abort_seen()) {
        outcome = MUSE_TTS_FAIL_NET;   /* cut before the answer could matter */
    } else {
        /* The header read is armed with what the open left of the
         * budget, not with what was left before it. */
        esp_http_client_set_timeout_ms(c, rem);
        int headers = esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        if (get_status) {
            *get_status = status;
        }
        if (headers < 0) {
            outcome = budget_left(t0) <= 0 ? MUSE_TTS_FAIL_TIMEOUT : MUSE_TTS_FAIL_NET;
        } else if (status != 200) {
            ESP_LOGW(TAG, "tts api: audio download answered HTTP %d", status);
            outcome = MUSE_TTS_FAIL_HTTP;
        } else {
            int expected = esp_http_client_get_content_length(c);
            bool failed = false;
            for (;;) {
                if (abort_seen()) {
                    aborted = true;   /* a cancel landed mid-download: same stop as the sink's */
                    break;
                }
                int left = budget_left(t0);
                if (left <= 0) {
                    outcome = MUSE_TTS_FAIL_TIMEOUT;
                    failed = true;
                    break;
                }
                esp_http_client_set_timeout_ms(c, left);
                /* Never read past the cap: what is fed is then
                 * exactly what the session can keep. */
                size_t room = TTS_MAX_AUDIO - st->bytes_fed - head_len;
                int want = room < (size_t)TTS_CHUNK ? (int)room : TTS_CHUNK;
                int r = esp_http_client_read(c, chunk, want);
                if (r < 0) {
                    outcome = MUSE_TTS_FAIL_NET;
                    failed = true;
                    break;
                }
                if (r == 0) {
                    break;   /* the file arrived whole, or the server closed early */
                }
                const uint8_t *feed = (const uint8_t *)chunk;
                size_t feed_len = (size_t)r;
                if (!audio_judged) {
                    /* The verdict needs the stream's first
                     * bytes, however they arrive: a read may hand
                     * over fewer, so a short head is held back
                     * until the verdict can be made — a healthy
                     * stream cut into slivers is not mistaken for
                     * an error page, and an error page cannot
                     * slip past behind a short first read either.
                     * The window matches the checker's contract:
                     * a frame sync anywhere inside it counts. */
                    size_t take = sizeof(head) - head_len;
                    if (take > feed_len) {
                        take = feed_len;
                    }
                    memcpy(head + head_len, feed, take);
                    head_len += take;
                    feed += take;
                    feed_len -= take;
                    if (head_len < sizeof(head)) {
                        continue;   /* nothing fed yet; read on */
                    }
                    audio_judged = true;
                    if (!muse_tts_audio_plausible(head, head_len)) {
                        outcome = MUSE_TTS_FAIL_BADRESP;   /* a 200 that is not audio: an error page */
                        failed = true;
                        break;
                    }
                    if (st->first_ms < 0) {
                        st->first_ms = (esp_timer_get_time() - t0) / 1000;
                    }
                    st->bytes_fed += head_len;
                    head_len = 0;   /* fed and counted now */
                    if (!sink(ctx, head, sizeof(head))) {
                        aborted = true;   /* the turn moved on: stop feeding it */
                        break;
                    }
                }
                if (feed_len > 0) {
                    if (st->first_ms < 0) {
                        st->first_ms = (esp_timer_get_time() - t0) / 1000;
                    }
                    st->bytes_fed += feed_len;
                    if (!sink(ctx, feed, feed_len)) {
                        aborted = true;   /* the turn moved on: stop feeding it */
                        break;
                    }
                }
                if (expected > 0 && st->bytes_fed == (size_t)expected) {
                    break;   /* length-proven complete, whatever the clock says now */
                }
                if (st->bytes_fed >= TTS_MAX_AUDIO) {
                    break;   /* the play buffer is full; the rest could not be kept anyway */
                }
            }
            if (aborted) {
                outcome = MUSE_TTS_FAIL_NET;
            } else if (!failed) {
                if (st->bytes_fed >= TTS_MAX_AUDIO) {
                    outcome = MUSE_TTS_OK;   /* a full buffer of speech, by design */
                } else if (expected > 0 && head_len > 0 &&
                           st->bytes_fed + head_len == (size_t)expected) {
                    outcome = MUSE_TTS_FAIL_BADRESP;   /* arrived whole, too short ever to be audio */
                } else if (expected > 0 && st->bytes_fed != (size_t)expected) {
                    outcome = MUSE_TTS_FAIL_NET;   /* the file did not arrive whole */
                } else if (!st->bytes_fed) {
                    outcome = MUSE_TTS_FAIL_EMPTY;
                } else {
                    outcome = MUSE_TTS_OK;
                }
            }
        }
    }
    inflight_clear();
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (!aborted && outcome != MUSE_TTS_OK && budget_left(t0) <= 0) {
        outcome = MUSE_TTS_FAIL_TIMEOUT;   /* failed with the budget spent; a timeout outranks the rest */
    }
    return outcome;
}

uint32_t muse_tts_abort_epoch(void)
{
    return atomic_load(&s_abort_seq);
}

muse_tts_outcome_t muse_tts_synthesize(const char *text, size_t text_len, muse_tts_sink_t sink,
                                       void *ctx, muse_tts_stats_t *stats, uint32_t abort_epoch,
                                       muse_tts_abort_check_t abort_check, void *abort_check_ctx)
{
    int64_t t0 = esp_timer_get_time();
    muse_tts_stats_t st = { .http_status = 0, .bytes_fed = 0, .elapsed_ms = 0, .first_ms = -1 };
    muse_tts_outcome_t outcome = MUSE_TTS_FAIL_NET;
    s_attempt_seq = abort_epoch;
    s_abort_check = abort_check;
    s_abort_check_ctx = abort_check_ctx;

    char *body = heap_caps_malloc(TTS_BODY_CAP, MALLOC_CAP_SPIRAM);
    char *resp_buf = heap_caps_malloc(TTS_MAX_RESPONSE + 1, MALLOC_CAP_SPIRAM);
    if (!body || !resp_buf) {
        ESP_LOGW(TAG, "tts api: no memory for the request");
        goto done;
    }
    int body_len = muse_tts_build_body(body, TTS_BODY_CAP, TTS_CFG_MODEL, TTS_CFG_VOICE, text, text_len,
                                       TTS_CFG_RATE);
    if (body_len < 0) {
        ESP_LOGW(TAG, "tts api: the request body does not fit; not sending it");
        goto done;
    }

    char url[TTS_URL_CAP];
    tts_resp_t resp = { .buf = resp_buf };
    outcome = tts_post(body, body_len, &resp, url, sizeof(url), t0, &st.http_status);
    if (outcome == MUSE_TTS_OK && abort_seen()) {
        outcome = MUSE_TTS_FAIL_NET;   /* cut between the two requests: no download starts */
    }
    if (outcome == MUSE_TTS_OK) {
        /* The response buffer's head doubles as the download chunk
         * buffer; the URL is already copied out of it. */
        int get_status = 0;
        outcome = tts_get(url, sink, ctx, resp_buf, t0, &st, &get_status);
        if (get_status > 0) {
            st.http_status = get_status;   /* the download decided this attempt's end */
        }
    }

done:
    st.elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    free(body);
    free(resp_buf);
    if (stats) {
        *stats = st;
    }
    return outcome;
}

void muse_tts_abort_inflight(void)
{
    /* Every abort counts, registered or not: one that lands
     * before an attempt registers is caught by its phase checks
     * (abort_seen), not by this cut. */
    atomic_fetch_add(&s_abort_seq, 1);
    int expected = 1;
    if (!atomic_compare_exchange_strong(&s_inflight_state, &expected, 2)) {
        return;   /* nothing in flight, or a cancel is already working on it */
    }
    /* The state is ours until it goes back to 0: the owner,
     * reaching its teardown, waits for that instead of freeing
     * the client under this call. The session task runs one
     * fetch at a time, so the registered client is the attempt
     * behind whatever is being presented — the thing every
     * turn-cancel caller is stopping. */
    esp_http_client_handle_t c = atomic_load(&s_inflight);
    if (c) {
        ESP_LOGI(TAG, "tts api: in-flight fetch cut by a turn cancel");
        /* Closes the socket under the owner's blocking call (and
         * reconnects, which the owner never uses: it unwinds on
         * the transport failure and cleans up). The result is of
         * no interest here — a state the call refuses (not yet
         * connected) just means the attempt's own phase checks
         * and the session's sink guard are the layers that stop
         * it. */
        (void)esp_http_client_cancel_request(c);
    }
    atomic_store(&s_inflight_state, 0);
}

void muse_tts_set_runtime(int runtime)
{
    atomic_store(&s_runtime, runtime);
}

int muse_tts_runtime(void)
{
    return atomic_load(&s_runtime);
}

void muse_tts_print_status(void)
{
    int runtime = atomic_load(&s_runtime);
    const char *sel = !TTS_CFG_ENABLED
                          ? "platform (feature off in this build)"
                          : !TTS_CFG_URL[0]
                                ? "platform (no endpoint configured)"
                                : runtime == MUSE_TTS_RUNTIME_API
                                      ? "api (forced)"
                                      : runtime == MUSE_TTS_RUNTIME_PLATFORM
                                            ? "platform (forced)"
                                            : "api (config)";
    printf("@tts {\"mode\":\"%s\",\"url\":\"%s\",\"model\":\"%s\",\"voice\":\"%s\",\"rate_x100\":%d,\"key\":%s}\n",
           sel, TTS_CFG_URL, TTS_CFG_MODEL, TTS_CFG_VOICE, TTS_CFG_RATE,
           TTS_CFG_KEY[0] ? "\"set\"" : "\"empty\"");
    fflush(stdout);
}

#endif /* MUSE_TTS_HOST_TEST */
