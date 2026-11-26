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
 * Wake-word spike — bench only, compiled solely under
 * CONFIG_MUSE_WAKE_SPIKE (a bench overlay; the release overlays never
 * set it, so none of this exists in a formal build).
 *
 * The question (Hugh, 2026-11-24): can ESP-SR MultiNet English hear
 * "muse" / "hey muse" inside this firmware's memory budget, how
 * accurately, and how often does it fire on speech that is not a
 * command? The 2026-11-19 probe priced the *Chinese* models plus
 * the AFE front end and found them several times too big; this spike
 * measures the English model with raw PCM fed straight into
 * detect(), which the Codex review of that probe noted is legal.
 *
 * Shape of the experiment:
 * - The detector is created by muse_wakespike_autostart() at
 *   input start (">wake.init" remains as a manual retry) and only
 *   ever *runs* (consumes audio) while Hugh's gate is open: USB power
 *   present, and the gadget in the charging standby or awake and
 *   idle. Asleep (dark screen), recording, or in a voice session
 *   the gate is shut. The gate is polled and its transitions logged.
 * - Audio arrives as digital PCM the bench streams over the console
 *   (">wake.begin=<bytes>", then exactly that many raw bytes): no
 *   microphone, no room acoustics, no cloud. Files carry their own
 *   head/tail silence; at end of stream the detector gets one more
 *   second of zeros, is cleaned, and the stream's detections are
 *   summarised on an "@wake.fed" line.
 * - Every init step snapshots the heap (internal + PSRAM, free and
 *   largest block) so the model's true cost is a subtraction, not a
 *   guess. ">wake.memprobe" repeats the exact allocation the voice
 *   path's can_record() makes (MAX_FRAMES samples of PSRAM).
 * - The detector task's stack is in PSRAM: internal RAM is the
 *   scarcest thing on this board and an internal stack would falsify
 *   the experiment (and likely fail to start at all).
 */

#include "muse_wakespike.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "model_path.h"

#include "muse_frames.h"
#include "muse_state.h"

static const char *TAG = "wakespike";

/* The voice path's note buffer: muse_voice.c's can_record() asks for
 * MAX_FRAMES (= MUSE_AUDIO_RATE * 15) int16 samples in PSRAM. The
 * memprobe repeats that allocation verbatim. */
#define NOTE_SAMPLES (16000 * 15)

#define RING_SAMPLES 65536 /* 128 KB of PSRAM: 4 s of 16 kHz audio */
#define DETECT_SILENCE_SAMPLES 16000 /* 1 s flush at end of stream */

typedef struct {
    uint32_t int_free, int_largest, psram_free, psram_largest;
} heap_snap_t;

static void snap(heap_snap_t *s)
{
    s->int_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s->int_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    s->psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    s->psram_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
}

static void snap_print(const char *step, const heap_snap_t *s)
{
    printf("@wake.mem step=%s int_free=%u int_largest=%u psram_free=%u psram_largest=%u\n",
           step, (unsigned)s->int_free, (unsigned)s->int_largest,
           (unsigned)s->psram_free, (unsigned)s->psram_largest);
    fflush(stdout);
}

/* ---- detector state ---- */
static srmodel_list_t *s_models;
static const esp_mn_iface_t *s_mn;
static model_iface_data_t *s_model_data;
static int s_chunk; /* samples per detect() call */
static int16_t *s_chunk_buf;
static volatile int s_init_state; /* 0 untried, 1 ready, -1 failed */
static char s_init_fail[24];
static char s_model_name[MODEL_NAME_MAX_LENGTH];
static heap_snap_t s_snap_pre, s_snap_srmodel, s_snap_create, s_snap_commands;

/* ---- stream ring (single producer: the console intake; single
 * consumer: the detector task) ---- */
static int16_t *s_ring;
static volatile uint32_t s_ring_head; /* samples written */
static volatile uint32_t s_ring_tail; /* samples consumed */
static volatile bool s_stream_active;
static volatile uint32_t s_stream_total; /* samples expected */
static volatile uint32_t s_stream_received; /* samples taken in */
static uint32_t s_stream_consumed; /* detector task only */
static uint32_t s_stream_dets; /* detector task only */
static uint32_t s_total_dets;

static bool ring_alloc(void)
{
    if (s_ring) {
        return true;
    }
    s_ring = heap_caps_malloc(RING_SAMPLES * sizeof(int16_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return s_ring != NULL;
}

static uint32_t ring_avail(void)
{
    return s_ring_head - s_ring_tail;
}

static void ring_write(const int16_t *src, uint32_t n)
{
    uint32_t pos = s_ring_head % RING_SAMPLES;
    uint32_t first = RING_SAMPLES - pos;
    if (first > n) {
        first = n;
    }
    memcpy(s_ring + pos, src, first * sizeof(int16_t));
    if (n > first) {
        memcpy(s_ring, src + first, (n - first) * sizeof(int16_t));
    }
    s_ring_head += n;
}

static void ring_read(int16_t *dst, uint32_t n)
{
    uint32_t pos = s_ring_tail % RING_SAMPLES;
    uint32_t first = RING_SAMPLES - pos;
    if (first > n) {
        first = n;
    }
    memcpy(dst, s_ring + pos, first * sizeof(int16_t));
    if (n > first) {
        memcpy(dst + first, s_ring, (n - first) * sizeof(int16_t));
    }
    s_ring_tail += n;
}

/* ---- the gate Hugh specified: powered, and either in the charging
 * standby or awake and idle; a dark screen is deaf ---- */
static bool gate_open(const char **why)
{
    if (muse_state_on_battery()) {
        *why = "battery";
        return false;
    }
    if (muse_state_standby()) {
        *why = "standby";
        return true;
    }
    if (muse_state_asleep()) {
        *why = "asleep";
        return false;
    }
    if (muse_state_recording()) {
        *why = "recording";
        return false;
    }
    if (muse_state_mode(NULL) != MUSE_MODE_IDLE) {
        *why = "voice-busy";
        return false;
    }
    *why = "idle-awake";
    return true;
}

static void detect_chunk(void)
{
    esp_mn_state_t st = s_mn->detect(s_model_data, s_chunk_buf);
    s_stream_consumed += (uint32_t)s_chunk;
    if (st == ESP_MN_STATE_DETECTED) {
        /* Breadcrumbs: bench5 died inside the first get_results
         * (multinet5_quantized8, NULL+8 deref). Prove which call
         * crashes before trusting any theory about it. */
        printf("@wake.dbg pre-results consumed=%u\n",
               (unsigned)s_stream_consumed);
        fflush(stdout);
        esp_mn_results_t *res = s_mn->get_results(s_model_data);
        printf("@wake.dbg post-results res=%p\n", (void *)res);
        fflush(stdout);
        if (res) {
            for (int i = 0; i < res->num; i++) {
                printf("@wake.det id=%d prob=%.3f at=%u\n",
                       res->command_id[i], (double)res->prob[i],
                       (unsigned)s_stream_consumed);
                fflush(stdout);
                s_stream_dets++;
                s_total_dets++;
            }
        }
        /* Canonical flow (esp-skainet): reset the state machine
         * after a handled detection. */
        s_mn->clean(s_model_data);
    } else if (st == ESP_MN_STATE_TIMEOUT) {
        s_mn->clean(s_model_data);
    }
}

static bool do_init(void);
static void ensure_task(void);

static void spike_task(void *arg)
{
    (void)arg;
    bool gate = false;
    const char *why = "-";
    for (;;) {
        const char *w = "-";
        bool g = (s_init_state == 1) && gate_open(&w);
        if (g != gate || (g && strcmp(w, why) != 0)) {
            gate = g;
            why = w;
            printf("@wake.gate %s why=%s\n", gate ? "open" : "shut", why);
            fflush(stdout);
        }
        if (gate && s_stream_active) {
            while (ring_avail() >= (uint32_t)s_chunk) {
                ring_read(s_chunk_buf, (uint32_t)s_chunk);
                detect_chunk();
            }
            if (s_stream_received >= s_stream_total && ring_avail() < (uint32_t)s_chunk) {
                /* End of stream: flush with a second of zeros (a
                 * phrase ending at the file's edge still gets its
                 * window), then reset for the next stream. */
                uint32_t file_samples = s_stream_consumed;
                memset(s_chunk_buf, 0, (size_t)s_chunk * sizeof(int16_t));
                for (int fed = 0; fed < DETECT_SILENCE_SAMPLES; fed += s_chunk) {
                    detect_chunk();
                }
                s_mn->clean(s_model_data);
                printf("@wake.fed samples=%u dets=%u\n",
                       (unsigned)file_samples, (unsigned)s_stream_dets);
                fflush(stdout);
                s_stream_active = false;
            }
            taskYIELD();
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

static void init_task(void *arg)
{
    (void)arg;
    /* No ballast: bench8's ballast build reboot-looped. The
     * decisive log showed the ~4.4 s audio bring-up failing its
     * DMA allocation with the detector not yet created — the
     * panic is a pre-existing race between the Link session
     * setup and the audio bring-up, not something create()
     * causes; extra held memory only stacks the odds against
     * the audio side. Boots where audio wins the race are fully
     * stable with the detector resident (bench6/7), so: create
     * immediately and let the bench ride out unlucky boots. */
    do_init();
    vTaskDelete(NULL);
}

void muse_wakespike_autostart(void)
{
    ensure_task();
    /* Bench6's lesson: do_init cannot run on the spike task.
     * esp_srmodel_init freezes the caches while it mmaps the
     * model, and the cache-freeze assert requires the CALLER's
     * stack to be internal RAM — the spike task's stack is PSRAM
     * on purpose, so the first autostart build reboot-looped on
     * that assert. (The console path never hit it: the serial
     * task's stack is internal.) Init therefore runs on this
     * one-shot internal-stack task; the spike task only detects.
     * Timing still matters (bench5's race): input start is ~2 s,
     * PSRAM ~3.0 MB, before the frame library's caches fill. */
    /* 8 KB stack, forced internal (the default heap may serve a
     * block this size from PSRAM, which would hand the cache-
     * freeze assert a PSRAM caller stack again), and priority 9:
     * bench7 saw a boot where the init task was scheduled late
     * (~4.6 s, internal already at 5 KB); the detector then landed
     * on top of a fully-started system and LVGL aborted on a draw
     * allocation. Landing at input start (~2-3 s) is the whole
     * point of autostart, so do not leave it to scheduler luck. */
    if (xTaskCreateWithCaps(init_task, "wakeinit", 8192, NULL, 9, NULL,
                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        printf("@wake.error init task (internal stack) unavailable\n");
        fflush(stdout);
    }
}

static TaskHandle_t s_task;
static void ensure_task(void)
{
    if (s_task) {
        return;
    }
    if (xTaskCreateWithCaps(spike_task, "wakespike", 20480, NULL, 5, &s_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        printf("@wake.error task stack (PSRAM) unavailable\n");
        fflush(stdout);
    }
}

static bool do_init(void)
{
    if (s_init_state == 1) {
        printf("@wake.init already\n");
        fflush(stdout);
        return true;
    }
    s_init_state = 0;
    s_init_fail[0] = '\0';
    snap(&s_snap_pre);
    snap_print("pre", &s_snap_pre);

    s_models = esp_srmodel_init("model");
    if (!s_models) {
        snprintf(s_init_fail, sizeof(s_init_fail), "srmodel_init");
        goto fail;
    }
    snap(&s_snap_srmodel);
    snap_print("srmodel", &s_snap_srmodel);

    char *name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    if (!name) {
        snprintf(s_init_fail, sizeof(s_init_fail), "filter");
        goto fail;
    }
    snprintf(s_model_name, sizeof(s_model_name), "%s", name);
    s_mn = esp_mn_handle_from_name(name);
    if (!s_mn) {
        snprintf(s_init_fail, sizeof(s_init_fail), "handle");
        goto fail;
    }
    s_model_data = s_mn->create(name, 6000);
    if (!s_model_data) {
        snprintf(s_init_fail, sizeof(s_init_fail), "create");
        goto fail;
    }
    snap(&s_snap_create);
    snap_print("create", &s_snap_create);

    if (esp_mn_commands_alloc(s_mn, s_model_data) != ESP_OK) {
        snprintf(s_init_fail, sizeof(s_init_fail), "commands_alloc");
        goto fail;
    }
    /* MN5Q8 English is a phoneme-unit model: commands must be
     * added with esp_mn_commands_phoneme_add() and a phoneme
     * string from esp-sr's multinet_g2p.py (CMUdict + its class
     * alphabet). Bench6's silent detector explained: the plain
     * esp_mn_commands_add() fed the LETTERS of "muse" to the FST
     * as if they were phonemes (and rejected "hey muse" as
     * invalid), so the detector listened for a word nobody said.
     * muse /mju:z/ -> M Y UW1 Z -> "MYoZ"; hey /heI/ -> "hd". */
    if (esp_mn_commands_phoneme_add(1, "muse", "MYoZ") != ESP_OK ||
        esp_mn_commands_phoneme_add(2, "hey muse", "hd MYoZ") != ESP_OK) {
        snprintf(s_init_fail, sizeof(s_init_fail), "commands_add");
        goto fail;
    }
    esp_mn_error_t *err = esp_mn_commands_update();
    if (err) {
        snprintf(s_init_fail, sizeof(s_init_fail), "commands_update");
        goto fail;
    }
    snap(&s_snap_commands);
    snap_print("commands", &s_snap_commands);

    s_chunk = s_mn->get_samp_chunksize(s_model_data);
    s_chunk_buf = heap_caps_malloc((size_t)s_chunk * sizeof(int16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_chunk_buf) {
        snprintf(s_init_fail, sizeof(s_init_fail), "chunk_buf");
        goto fail;
    }
    /* The stream ring is allocated here, not at begin time: by the
     * time the bench starts feeding, the frame library has warmed
     * and a fresh 128 KB block no longer exists. A formal wake
     * service would pin its audio buffer at init for the same
     * reason. */
    if (!ring_alloc()) {
        snprintf(s_init_fail, sizeof(s_init_fail), "ring");
        goto fail;
    }
    s_init_state = 1;
    printf("@wake.init ok model=%s chunk=%d\n", s_model_name, s_chunk);
    fflush(stdout);
    return true;

fail:
    s_init_state = -1;
    heap_snap_t now;
    snap(&now);
    snap_print("failed", &now);
    printf("@wake.init fail step=%s\n", s_init_fail);
    fflush(stdout);
    ESP_LOGE(TAG, "detector init failed at %s", s_init_fail);
    return false;
}

/* Blocking raw intake, run in the serial task (the console's only
 * reader, so nothing else can steal bytes). The input task — buttons,
 * the standby decider — is a different task and keeps running. */
static void do_begin(uint32_t total_bytes)
{
    if (total_bytes == 0 || (total_bytes & 1)) {
        printf("@wake.error begin wants a nonzero even byte count\n");
        fflush(stdout);
        return;
    }
    if (s_init_state != 1) {
        printf("@wake.error begin before a successful init\n");
        fflush(stdout);
        return;
    }
    if (!ring_alloc()) {
        printf("@wake.error ring allocation failed (128 KB PSRAM)\n");
        fflush(stdout);
        return;
    }
    s_ring_head = 0;
    s_ring_tail = 0;
    s_stream_total = total_bytes / 2;
    s_stream_received = 0;
    s_stream_consumed = 0;
    s_stream_dets = 0;
    s_stream_active = true;
    printf("@wake.begin %u\n", (unsigned)total_bytes);
    fflush(stdout);

    static uint8_t bounce[2049];
    uint32_t uart_got = 0; /* every byte taken off the wire */
    uint32_t got = 0; /* whole samples' worth of bytes, in the ring */
    int carry = 0; /* one odd byte held in bounce[0] between reads */
    int64_t last_rx_us = esp_timer_get_time();
    while (uart_got < total_bytes) {
        uint32_t used = s_ring_head - s_ring_tail;
        uint32_t room = (RING_SAMPLES - used) * 2;
        uint32_t want = total_bytes - uart_got;
        if (want > sizeof(bounce) - (uint32_t)carry) {
            want = sizeof(bounce) - (uint32_t)carry;
        }
        /* Two bytes of slack: a carried odd byte joins this read's
         * data in the ring, and the pair must not overrun the room. */
        uint32_t room_usable = room > 2 ? room - 2 : 0;
        if (want > room_usable) {
            want = room_usable;
        }
        if (want == 0) {
            if (esp_timer_get_time() - last_rx_us > 15000000) {
                printf("@wake.abort ring full, gate shut? rx=%u\n", (unsigned)got);
                fflush(stdout);
                s_stream_active = false;
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int n = usb_serial_jtag_read_bytes(bounce + carry, want, pdMS_TO_TICKS(200));
        if (n > 0) {
            uart_got += (uint32_t)n;
            int avail = carry + n;
            int even = avail & ~1;
            if (even > 0) {
                ring_write((const int16_t *)bounce, (uint32_t)even / 2);
                got += (uint32_t)even;
                s_stream_received = got / 2;
            }
            carry = avail - even;
            if (carry) {
                bounce[0] = bounce[even];
            }
            last_rx_us = esp_timer_get_time();
            if ((got & 0x3FFF) < (uint32_t)even) {
                printf("@wake.rx %u\n", (unsigned)got);
                fflush(stdout);
            }
        } else if (esp_timer_get_time() - last_rx_us > 15000000) {
            printf("@wake.abort rx=%u of %u\n", (unsigned)got, (unsigned)total_bytes);
            fflush(stdout);
            s_stream_active = false;
            return;
        }
    }
    printf("@wake.rxdone %u\n", (unsigned)got);
    fflush(stdout);
}

static void do_stats(void)
{
    heap_snap_t now;
    snap(&now);
    const char *why = "-";
    bool g = gate_open(&why);
    uint32_t swaps = 0, skipped = 0;
    muse_frames_spike_standby_stats(&swaps, &skipped);
    printf("@wake.stats init=%d gate=%d why=%s standby=%d asleep=%d mode=%d "
           "int_free=%u int_largest=%u psram_free=%u psram_largest=%u "
           "sb_swaps=%u sb_skip=%u dets=%u\n",
           s_init_state, g ? 1 : 0, why, muse_state_standby() ? 1 : 0,
           muse_state_asleep() ? 1 : 0, (int)muse_state_mode(NULL),
           (unsigned)now.int_free, (unsigned)now.int_largest,
           (unsigned)now.psram_free, (unsigned)now.psram_largest,
           (unsigned)swaps, (unsigned)skipped, (unsigned)s_total_dets);
    fflush(stdout);
}

static void do_memprobe(void)
{
    heap_snap_t before;
    snap(&before);
    void *p = heap_caps_malloc(NOTE_SAMPLES * sizeof(int16_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    printf("@wake.memprobe note480k=%s psram_largest=%u psram_free=%u\n",
           p ? "ok" : "FAIL", (unsigned)before.psram_largest,
           (unsigned)before.psram_free);
    fflush(stdout);
    free(p);
}

bool muse_wakespike_command(const char *line)
{
    ensure_task();
    if (!strcmp(line, "init")) {
        do_init();
    } else if (!strcmp(line, "stats")) {
        do_stats();
    } else if (!strcmp(line, "memprobe")) {
        do_memprobe();
    } else if (!strncmp(line, "begin=", 6)) {
        do_begin((uint32_t)strtoul(line + 6, NULL, 10));
    } else if (!strcmp(line, "clean")) {
        if (s_model_data) {
            s_mn->clean(s_model_data);
        }
        printf("@wake.clean ok\n");
        fflush(stdout);
    } else {
        printf("@wake.error want init stats memprobe clean begin=<bytes>\n");
        fflush(stdout);
    }
    return true;
}
