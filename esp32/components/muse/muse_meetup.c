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
 * Meeting upload (1123p): archive sealed meeting segments to the
 * owner's Muse VM over Link's daemon requests (POST /fs/write with
 * data_base64, one request per chunk, later chunks append:true) and
 * delete a local segment only after the VM copy is confirmed.
 *
 * The fs engine here is strictly single-flight: one request at a
 * time, driven from the module's own task (PSRAM stack). The reply
 * callback runs on Link's session task, so it only copies bytes and
 * gives a semaphore — every decision happens on the module task.
 *
 * This file currently carries the engine and the channel probe
 * (>meetup.probe); the meeting integration builds on the same
 * engine. Probe verdicts and timings land in the round's iteration
 * record (dev/迭代记录-会议分段上传轮.md).
 */

#include "muse_meetup.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "cJSON.h"
#include "mbedtls/base64.h"

#include "muse_link.h"

static const char *TAG = "muse_meetup";

/* ---- fs engine (single-flight) ---- */

#define FS_SEND_PIECE 8192 /* AGENTS.md: body pieces of at most 8 KB */
#define FS_SEND_WAIT_MS 5000
#define FS_BODY_CAP 4096 /* captured reply body (acks and <=1 KB reads) */

typedef struct {
    SemaphoreHandle_t sem;
    SemaphoreHandle_t lock;
    int status; /* last nonzero status; the HTTP status by the end */
    bool done;
    bool overflow;
    uint8_t *body; /* PSRAM, FS_BODY_CAP + 1 */
    size_t len;
} fseng_t;

static fseng_t s_fs;

static void fs_cb(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    fseng_t *e = (fseng_t *)ctx;
    if (status) {
        e->status = status;
    }
    if (data && len && e->body) {
        if (e->len + len <= FS_BODY_CAP) {
            memcpy(e->body + e->len, data, len);
            e->len += len;
        } else {
            e->overflow = true;
        }
    }
    if (end || status < 0) {
        e->done = true;
        xSemaphoreGive(e->sem);
    }
}

static bool fs_engine_init(void)
{
    if (s_fs.sem) {
        return true;
    }
    s_fs.sem = xSemaphoreCreateBinary();
    s_fs.lock = xSemaphoreCreateMutex();
    s_fs.body = heap_caps_malloc(FS_BODY_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fs.sem || !s_fs.lock || !s_fs.body) {
        ESP_LOGE(TAG, "fs engine init failed");
        return false;
    }
    return true;
}

static int64_t fs_open(const char *verb, const char *route, bool end_body)
{
    char req_id[40];
    snprintf(req_id, sizeof(req_id), "muse-%08" PRIx32 "-%08" PRIx32, esp_random(), esp_random());
    const char *headers[] = { "x-request-id", req_id, "x-app-id", "hatch-web",
                              "Content-Type", "application/json",
                              "Accept", "application/json", NULL };
    s_fs.status = 0;
    s_fs.done = false;
    s_fs.overflow = false;
    s_fs.len = 0;
    xSemaphoreTake(s_fs.sem, 0); /* drain a stale give */
    return muse_link_req_open(verb, route, headers, end_body, fs_cb, &s_fs);
}

static bool fs_send(int64_t id, const void *data, size_t len, bool end)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len) {
        size_t n = len > FS_SEND_PIECE ? FS_SEND_PIECE : len;
        if (!muse_link_req_send(id, p, n, end && n == len, FS_SEND_WAIT_MS)) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

/* Waits for the reply; returns the HTTP status, a negative transport
 * status, or -100 on a local timeout. Waits must be generous: the
 * session's request pump defers sends while DMA-capable RAM is under
 * its 16 KB reserve (this device idles at ~7 KB), so a request can
 * legitimately sit queued for a long time before it even leaves. */
static int fs_wait(int64_t id, uint32_t timeout_ms)
{
    if (xSemaphoreTake(s_fs.sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        /* Distinguish "no frame ever arrived" from "frames but no
         * end": the engine state survives the cancel. */
        printf("@meetup.fs timeout state status=%d len=%u done=%d overflow=%d\n",
               s_fs.status, (unsigned)s_fs.len, s_fs.done ? 1 : 0, s_fs.overflow ? 1 : 0);
        fflush(stdout);
        muse_link_req_cancel(id);
        vTaskDelay(pdMS_TO_TICKS(200)); /* let the cancel settle */
        return -100;
    }
    return s_fs.status;
}

/* The daemon wraps replies in {ok, result}: a 200 with ok:false is
 * still a refusal (e.g. the fs routes are not enabled for this
 * token), so the ack body decides, not the status alone. */
static bool fs_ack_ok(void)
{
    if (s_fs.overflow || !s_fs.len) {
        return false;
    }
    s_fs.body[s_fs.len] = '\0';
    cJSON *root = cJSON_Parse((const char *)s_fs.body);
    if (!root) {
        return false;
    }
    cJSON *ok = cJSON_GetObjectItem(root, "ok");
    bool good = cJSON_IsTrue(ok);
    cJSON_Delete(root);
    return good;
}

/* One whole small request (body fits one buffer) -> status.
 * A NULL body means a bodyless request (GET): end at open. */
#define FS_WAIT_SMALL_MS 120000 /* gated sends can sit for minutes */
#define FS_WAIT_CHUNK_MS 180000

static int fs_simple(const char *verb, const char *route, const char *body)
{
    int64_t id = fs_open(verb, route, body == NULL);
    if (!id) {
        return -1;
    }
    if (body && !fs_send(id, body, strlen(body), true)) {
        muse_link_req_cancel(id);
        return -103;
    }
    return fs_wait(id, FS_WAIT_SMALL_MS);
}

/* The captured reply body as text (error replies say why). */
static const char *fs_body_text(void)
{
    if (!s_fs.body) {
        return "";
    }
    s_fs.body[s_fs.len] = '\0';
    return (const char *)s_fs.body;
}

static int fs_write_text(const char *path, const char *json_escaped_text)
{
    char body[512];
    int n = snprintf(body, sizeof(body),
                     "{\"path\":\"%s\",\"text\":\"%s\",\"overwrite\":true,"
                     "\"append\":false,\"create_parent\":true}",
                     path, json_escaped_text);
    if (n <= 0 || n >= (int)sizeof(body)) {
        return -102;
    }
    int st = fs_simple("POST", "/fs/write", body);
    if (st == 200 && !fs_ack_ok()) {
        return -104;
    }
    return st;
}

/* Reads up to cap bytes at offset; returns the HTTP status and, on
 * 200, the decoded byte count in *out_len and the file's eof flag. */
static int fs_read(const char *path, uint32_t offset, uint32_t want,
                   uint8_t *out, size_t cap, size_t *out_len, bool *eof)
{
    char body[256];
    int n = snprintf(body, sizeof(body), "{\"path\":\"%s\",\"offset\":%" PRIu32 ",\"len\":%" PRIu32 "}",
                     path, offset, want);
    if (n <= 0 || n >= (int)sizeof(body)) {
        return -102;
    }
    int st = fs_simple("POST", "/fs/read", body);
    if (st != 200 || s_fs.overflow) {
        return st != 200 ? st : -105;
    }
    s_fs.body[s_fs.len] = '\0';
    cJSON *root = cJSON_Parse((const char *)s_fs.body);
    if (!root) {
        return -106;
    }
    int rc = -107;
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *b64 = cJSON_IsObject(result) ? cJSON_GetObjectItem(result, "data_base64") : NULL;
    const char *s = cJSON_GetStringValue(b64);
    if (s) {
        size_t decoded = 0;
        if (mbedtls_base64_decode(out, cap, &decoded, (const unsigned char *)s, strlen(s)) == 0) {
            *out_len = decoded;
            cJSON *e = cJSON_GetObjectItem(result, "eof");
            *eof = cJSON_IsTrue(e);
            rc = 200;
        }
    }
    cJSON_Delete(root);
    return rc;
}

/* ---- chunked data_base64 write ---- */

#define FS_CHUNK_RAW 49152 /* one append request's raw payload; a multiple of 3,
                              so base64 quanta never straddle two requests */
#define FS_B64_CAP (FS_CHUNK_RAW / 3 * 4 + 16)

typedef bool (*meetup_fill_fn)(void *ctx, uint32_t abs_off, uint8_t *buf, size_t want);

/* Writes raw_len bytes from fill() as one /fs/write request. first
 * truncates/creates; later chunks append. Returns the HTTP status
 * or a negative local error. */
static int fs_write_chunk(const char *path, bool first, meetup_fill_fn fill, void *fctx,
                          uint32_t abs_off, size_t raw_len, uint8_t *raw, char *b64)
{
    if (!fill(fctx, abs_off, raw, raw_len)) {
        return -101;
    }
    size_t b64_len = 0;
    if (mbedtls_base64_encode((unsigned char *)b64, FS_B64_CAP, &b64_len, raw, raw_len) != 0) {
        return -102;
    }
    int64_t id = fs_open("POST", "/fs/write", false);
    if (!id) {
        return -1;
    }
    char head[224];
    int hn = snprintf(head, sizeof(head), "{\"path\":\"%s\",\"data_base64\":\"", path);
    char tail[128];
    int tn = snprintf(tail, sizeof(tail),
                      "\",\"overwrite\":%s,\"append\":%s,\"create_parent\":true}",
                      first ? "true" : "false", first ? "false" : "true");
    if (hn <= 0 || tn <= 0 ||
        !fs_send(id, head, (size_t)hn, false) ||
        !fs_send(id, b64, b64_len, false) ||
        !fs_send(id, tail, (size_t)tn, true)) {
        muse_link_req_cancel(id);
        return -103;
    }
    int st = fs_wait(id, FS_WAIT_CHUNK_MS);
    if (st == 200 && !fs_ack_ok()) {
        return -104;
    }
    return st;
}

/* ---- the channel probe (>meetup.probe) ---- */

#define PROBE_SMALL_PATH "gadget-meetings/.probe/small.txt"
#define PROBE_BIG_PATH "gadget-meetings/.probe/big.bin"
#define PROBE_TEXT "muse-meetup-probe 2026-11-26\n" /* the file content */
#define PROBE_TEXT_JSON "muse-meetup-probe 2026-11-26\\n" /* its JSON-escaped form */
#define PROBE_BIG_TOTAL 2416500u /* one 5-minute segment: 8055 B/s x 300 s */

static TaskHandle_t s_probe_task;

static bool probe_fill(void *ctx, uint32_t abs_off, uint8_t *buf, size_t want)
{
    (void)ctx;
    for (size_t i = 0; i < want; i++) {
        buf[i] = (uint8_t)((abs_off + i) % 251);
    }
    return true;
}

static bool pattern_match(const uint8_t *buf, uint32_t abs_off, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != (uint8_t)((abs_off + i) % 251)) {
            return false;
        }
    }
    return true;
}

static void probe_task(void *arg)
{
    (void)arg;
    printf("@meetup.probe begin\n");
    fflush(stdout);
    if (!muse_link_req_ready()) {
        printf("@meetup.probe abort link-not-ready\n");
        fflush(stdout);
        goto out;
    }
    /* Controls are informational and never abort the run: the DMA
     * gate can stall any single request for minutes, and a refused
     * read says nothing about writes. The write tests below are the
     * verdict that matters; error bodies are printed verbatim
     * (truncated) because the daemon says why it refused. */
    {
        int64_t t0 = esp_timer_get_time();
        int st = fs_simple("GET", "/chat/history?limit=1", NULL);
        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        printf("@meetup.probe control_chat status=%d ms=%lld len=%u\n",
               st, (long long)ms, (unsigned)s_fs.len);
        fflush(stdout);
    }
    {
        uint8_t sbuf[128];
        size_t got = 0;
        bool eof = false;
        int64_t t0 = esp_timer_get_time();
        int st = fs_read("MEMORY.md", 0, 64, sbuf, sizeof(sbuf), &got, &eof);
        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        printf("@meetup.probe control_fsread status=%d ms=%lld got=%u body=%.100s\n",
               st, (long long)ms, (unsigned)got, fs_body_text());
        fflush(stdout);
    }
    int small_write_status = 0;
    {
        int64_t t0 = esp_timer_get_time();
        int st = fs_write_text(PROBE_SMALL_PATH, PROBE_TEXT_JSON);
        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        small_write_status = st;
        printf("@meetup.probe small_write status=%d ms=%lld body=%.100s\n",
               st, (long long)ms, st == 200 ? "" : fs_body_text());
        fflush(stdout);
        if (st > 0 && st != 200) {
            /* A real HTTP refusal is definitive for writes too. */
            printf("@meetup.probe verdict fs-write-refused status=%d\n", st);
            fflush(stdout);
            goto out;
        }
    }
    if (small_write_status == 200) {
        uint8_t buf[1200];
        size_t got = 0;
        bool eof = false;
        int st = fs_read(PROBE_SMALL_PATH, 0, 1024, buf, sizeof(buf), &got, &eof);
        bool match = st == 200 && got == strlen(PROBE_TEXT) &&
                     memcmp(buf, PROBE_TEXT, got) == 0;
        printf("@meetup.probe small_read status=%d match=%d eof=%d len=%u\n",
               st, match ? 1 : 0, eof ? 1 : 0, (unsigned)got);
        fflush(stdout);
    }
    {
        uint8_t *raw = heap_caps_malloc(FS_CHUNK_RAW, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        char *b64 = heap_caps_malloc(FS_B64_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!raw || !b64) {
            printf("@meetup.probe abort no-psram\n");
            fflush(stdout);
            free(raw);
            free(b64);
            goto out;
        }
        const int chunks = (PROBE_BIG_TOTAL + FS_CHUNK_RAW - 1) / FS_CHUNK_RAW;
        int total_ok_attempt = 0;
        int big_fail_status = 0;
        bool big_ok = false;
        int64_t total_ms = 0;
        for (int attempt = 1; attempt <= 2; attempt++) {
            int ok = 0, fail_at = -1, fail_status = 0;
            int64_t attempt_ms = 0;
            for (int c = 0; c < chunks; c++) {
                uint32_t off = (uint32_t)c * FS_CHUNK_RAW;
                size_t want = PROBE_BIG_TOTAL - off > FS_CHUNK_RAW ? FS_CHUNK_RAW
                                                                   : PROBE_BIG_TOTAL - off;
                int64_t t0 = esp_timer_get_time();
                int st = fs_write_chunk(PROBE_BIG_PATH, c == 0, probe_fill, NULL,
                                        off, want, raw, b64);
                int64_t ms = (esp_timer_get_time() - t0) / 1000;
                attempt_ms += ms;
                if (st != 200) {
                    fail_at = c;
                    fail_status = st;
                    printf("@meetup.probe big attempt=%d chunk=%d FAIL status=%d ms=%lld\n",
                           attempt, c, st, (long long)ms);
                    fflush(stdout);
                    break;
                }
                ok++;
                if (c % 10 == 0 || c == chunks - 1) {
                    printf("@meetup.probe big attempt=%d chunk=%d ok ms=%lld\n",
                           attempt, c, (long long)ms);
                    fflush(stdout);
                }
            }
            printf("@meetup.probe big attempt=%d chunks_ok=%d/%d fail_at=%d fail_status=%d ms=%lld\n",
                   attempt, ok, chunks, fail_at, fail_status, (long long)attempt_ms);
            fflush(stdout);
            total_ok_attempt = attempt;
            total_ms = attempt_ms;
            big_ok = fail_at < 0;
            if (!big_ok) {
                big_fail_status = fail_status;
            }
            if (big_ok) {
                break;
            }
            if (attempt == 1) {
                /* The feature's retry strategy is a whole-file
                 * rewrite (appends are not atomic); measure it. */
                printf("@meetup.probe big retrying whole-file\n");
                fflush(stdout);
            }
        }
        if (big_ok) {
            /* slice verification through /fs/read */
            static const uint32_t offs[3] = { 0, PROBE_BIG_TOTAL / 2, PROBE_BIG_TOTAL - 512 };
            uint8_t sbuf[600];
            for (int i = 0; i < 3; i++) {
                size_t got = 0;
                bool eof = false;
                int st = fs_read(PROBE_BIG_PATH, offs[i], 512, sbuf, sizeof(sbuf), &got, &eof);
                bool match = st == 200 && got == 512 && pattern_match(sbuf, offs[i], got);
                printf("@meetup.probe slice off=%" PRIu32 " status=%d match=%d\n",
                       offs[i], st, match ? 1 : 0);
                fflush(stdout);
            }
            double kbs = total_ms > 0 ? (double)PROBE_BIG_TOTAL / (double)total_ms * 1000.0 / 1024.0 : 0;
            printf("@meetup.probe done bytes=%" PRIu32 " ms=%lld rate_kbs=%.1f attempt=%d\n",
                   (uint32_t)PROBE_BIG_TOTAL, (long long)total_ms, kbs, total_ok_attempt);
            fflush(stdout);
            printf("@meetup.probe verdict write-ok small=%d big=200\n", small_write_status);
            fflush(stdout);
        }
        if (!big_ok) {
            if (big_fail_status > 0) {
                printf("@meetup.probe verdict fs-write-refused status=%d body=%.100s\n",
                       big_fail_status, fs_body_text());
            } else {
                printf("@meetup.probe verdict gated-stall status=%d\n", big_fail_status);
            }
            fflush(stdout);
        }
        free(raw);
        free(b64);
    }
out:
    s_probe_task = NULL;
    vTaskDelete(NULL);
}

bool muse_meetup_command(const char *line)
{
    if (!fs_engine_init()) {
        printf("@meetup.error engine-init\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "probe")) {
        if (s_probe_task) {
            printf("@meetup.probe busy\n");
            fflush(stdout);
            return true;
        }
        printf("@meetup.mem spiram_largest=%u internal_largest=%u\n",
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        fflush(stdout);
        if (xTaskCreateWithCaps(probe_task, "meetup", 12288, NULL, 4, &s_probe_task,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            printf("@meetup.error task-stack\n");
            fflush(stdout);
            s_probe_task = NULL;
        }
        return true;
    }
    if (!strcmp(line, "stats")) {
        printf("@meetup.stats link_ready=%d probe_running=%d\n",
               muse_link_req_ready() ? 1 : 0, s_probe_task ? 1 : 0);
        fflush(stdout);
        return true;
    }
    printf("@meetup.error probe stats\n");
    fflush(stdout);
    return true;
}
