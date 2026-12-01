/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

/*
 * Wake-word spike 2 — bench only, compiled solely under
 * CONFIG_MUSE_WAKE_SPIKE2 (a bench overlay; the release overlays
 * never set it, so none of this exists in a formal build).
 *
 * The question (Hugh, 2026-11-25): the MultiNet spike proved the
 * vendor engine cannot fit next to the frame library (2.38 MB of
 * PSRAM, dead on arrival). The replacement is a self-trained
 * microWakeWord model — "hey muse", recipe r2a, a 62,304 B
 * streaming TFLite (internal state, int8) that passed all three
 * offline gates under eval_c. This spike measures what that route
 * costs on the device and whether the device pipeline reproduces
 * the offline verdicts:
 *
 * - Runtime: TFLite Micro (espressif/esp-tflite-micro, managed,
 *   rule-gated on this config in idf_component.yml) plus the TFLM
 *   microfrontend vendored under microfrontend/ — the exact
 *   sources and the exact FrontendConfig that pymicro-features
 *   2.0.2 used to generate the training/eval features
 *   (window 30 ms / step 10 ms, 40 channels 125–7500 Hz, noise
 *   reduction 10/0.025/0.06/0.05, PCAN 0.95/80.0/21, log shift 6;
 *   feature float = uint16 value * 0.0390625).
 * - Eval hygiene mirrors eval_c.py exactly, because the model is
 *   stateful and the frontend adaptive: every streamed clip starts
 *   from a fresh frontend (FreeStateContents + PopulateState) and
 *   a fresh interpreter on a zeroed arena. Audio is offered to the
 *   frontend in the same pattern as the Python loop (bites of up
 *   to 160 samples, advance by samples_read, and the tail rule:
 *   the final <=160 samples of a clip are never offered, because
 *   the Python while-condition stops there). Feature rows are
 *   grouped into non-overlapping triples — the model's input is
 *   [1,3,40] and the Python stride defaults to the input's time
 *   dimension — quantized the way quantize_input_data does
 *   (f / 0.10196078 - 128, truncation toward zero; clamped to the
 *   int8 range, a no-op on the eval corpus whose max feature is
 *   655 -> 122). Probability is raw_output / 255, matching
 *   dequantize_output_data's override, threshold 0.5. No silence
 *   flush at end of stream (eval_c appends none).
 * - The gate is Hugh's, unchanged from spike 1: USB power present,
 *   and the gadget in the charging standby or awake and idle. A
 *   dark screen is deaf. Detections only print "@wake2.det" lines
 *   and bump counters — no UI action is wired to them.
 * - Every init step snapshots the heap (internal + PSRAM, free and
 *   largest block) so the model's true cost is a subtraction, not a
 *   guess; the arena reports its used bytes from the interpreter.
 *   ">wake2.memprobe" repeats the exact allocation the voice
 *   path's can_record() makes (480 KB of PSRAM), the coexistence
 *   test MultiNet failed.
 * - The detector task's stack is in PSRAM: internal RAM is the
 *   scarcest thing on this board.
 */

#include "muse_wakespike2.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "tensorflow/lite/experimental/microfrontend/lib/frontend.h"
#include "tensorflow/lite/experimental/microfrontend/lib/frontend_util.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"  // esp-tflite-micro layout (upstream: lite/schema/)

#include "muse_frames.h"
extern "C" {
#include "muse_state.h"  // no extern "C" guards of its own (C-only consumers until now)
}
#include "wakeword_r2a_model.h"

static const char *TAG = "wakespike2";

/* PSRAM allocators for the vendored frontend's PopulateState
 * scratch: CMake compiles the five *_util.cc files with malloc /
 * calloc renamed to these (see CMakeLists), so the ~11.4 KB of
 * FFT/filterbank/window buffers live in PSRAM instead of starving
 * internal RAM. free() is deliberately not renamed — ESP-IDF's
 * free releases any heap pointer, PSRAM included. */
extern "C" void *muse_wake2_psram_malloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

extern "C" void *muse_wake2_psram_calloc(size_t count, size_t n)
{
    return heap_caps_calloc(count, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

namespace {

/* ---- eval-fidelity constants (see header comment) ---- */
constexpr int kSampleRate = 16000;
constexpr int kOfferSamples = 160; /* pymicro-features chunk: 10 ms */
constexpr int kFeatureSize = 40;
constexpr int kSlicesPerInvoke = 3; /* model input time dimension */
constexpr float kFeatureScale = 0.0390625f; /* FLOAT32_SCALE */
constexpr float kInputScale = 0.10196078568696976f;
constexpr int kInputZeroPoint = -128;
constexpr float kProbThreshold = 0.5f;
constexpr size_t kArenaSize = 256 * 1024; /* PSRAM; used bytes reported */
constexpr uint32_t kRingSamples = 65536;  /* 128 KB of PSRAM, as spike 1 */
constexpr uint32_t kNoteSamples = 16000 * 15; /* can_record()'s ask */

typedef struct {
    uint32_t int_free, int_largest, psram_free, psram_largest;
} heap_snap_t;

void snap(heap_snap_t *s)
{
    s->int_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s->int_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    s->psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    s->psram_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
}

void snap_print(const char *step, const heap_snap_t *s)
{
    printf("@wake2.mem step=%s int_free=%u int_largest=%u psram_free=%u psram_largest=%u\n",
           step, (unsigned)s->int_free, (unsigned)s->int_largest,
           (unsigned)s->psram_free, (unsigned)s->psram_largest);
    fflush(stdout);
}

/* ---- the gate Hugh specified: powered, and either in the charging
 * standby or awake and idle; a dark screen is deaf ---- */
bool gate_open(const char **why)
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

/* ---- frontend: config copied value-for-value from pymicro-features
 * 2.0.2's init_cfg (src/micro_features.cpp), the code that generated
 * the training and eval features ---- */
FrontendConfig s_fe_cfg;
FrontendState *s_frontend;
bool s_frontend_live;

void frontend_config_init(void)
{
    s_fe_cfg.window.size_ms = 30;
    s_fe_cfg.window.step_size_ms = 10;
    s_fe_cfg.filterbank.num_channels = kFeatureSize;
    s_fe_cfg.filterbank.lower_band_limit = 125.0f;
    s_fe_cfg.filterbank.upper_band_limit = 7500.0f;
    s_fe_cfg.noise_reduction.smoothing_bits = 10;
    s_fe_cfg.noise_reduction.even_smoothing = 0.025f;
    s_fe_cfg.noise_reduction.odd_smoothing = 0.06f;
    s_fe_cfg.noise_reduction.min_signal_remaining = 0.05f;
    s_fe_cfg.pcan_gain_control.enable_pcan = 1;
    s_fe_cfg.pcan_gain_control.strength = 0.95f;
    s_fe_cfg.pcan_gain_control.offset = 80.0f;
    s_fe_cfg.pcan_gain_control.gain_bits = 21;
    s_fe_cfg.log_scale.enable_log = 1;
    s_fe_cfg.log_scale.scale_shift = 6;
}

/* Fresh frontend, exactly what a new pymicro_features.MicroFrontend
 * (or its reset) gives the next clip in eval_c. */
bool frontend_reset(void)
{
    if (s_frontend_live) {
        FrontendFreeStateContents(s_frontend);
        s_frontend_live = false;
    }
    if (FrontendPopulateState(&s_fe_cfg, s_frontend, kSampleRate) != 1) {
        return false;
    }
    s_frontend_live = true;
    return true;
}

/* ---- interpreter: one instance per stream, on a zeroed arena ---- */
uint8_t *s_arena;
tflite::MicroMutableOpResolver<20> s_resolver;
bool s_resolver_ready;
alignas(alignof(tflite::MicroInterpreter)) uint8_t s_interp_storage[sizeof(tflite::MicroInterpreter)];
tflite::MicroInterpreter *s_interp;
TfLiteTensor *s_in;
TfLiteTensor *s_out;
char s_init_fail[32];
volatile int s_init_state; /* 0 untried, 1 ready, -1 failed */

bool resolver_build(void)
{
    if (s_resolver_ready) {
        return true;
    }
    /* The model's op census (TF interpreter _get_ops_details):
     * CONV_2D x5, DEPTHWISE_CONV_2D x6, FULLY_CONNECTED, LOGISTIC,
     * CONCATENATION x8, STRIDED_SLICE x10, SPLIT_V x2, RESHAPE x2,
     * QUANTIZE, plus the variable trio + CALL_ONCE that carry the
     * streaming state. DEQUANTIZE registered defensively. */
    TfLiteStatus st = kTfLiteOk;
    st = st == kTfLiteOk ? s_resolver.AddConv2D() : st;
    st = st == kTfLiteOk ? s_resolver.AddDepthwiseConv2D() : st;
    st = st == kTfLiteOk ? s_resolver.AddFullyConnected() : st;
    st = st == kTfLiteOk ? s_resolver.AddLogistic() : st;
    st = st == kTfLiteOk ? s_resolver.AddConcatenation() : st;
    st = st == kTfLiteOk ? s_resolver.AddStridedSlice() : st;
    st = st == kTfLiteOk ? s_resolver.AddSplitV() : st;
    st = st == kTfLiteOk ? s_resolver.AddReshape() : st;
    st = st == kTfLiteOk ? s_resolver.AddQuantize() : st;
    st = st == kTfLiteOk ? s_resolver.AddDequantize() : st;
    st = st == kTfLiteOk ? s_resolver.AddCallOnce() : st;
    st = st == kTfLiteOk ? s_resolver.AddVarHandle() : st;
    st = st == kTfLiteOk ? s_resolver.AddReadVariable() : st;
    st = st == kTfLiteOk ? s_resolver.AddAssignVariable() : st;
    if (st != kTfLiteOk) {
        snprintf(s_init_fail, sizeof(s_init_fail), "resolver");
        return false;
    }
    s_resolver_ready = true;
    return true;
}

/* Fresh interpreter with zeroed variable (state) tensors: the
 * arena is memset and the interpreter rebuilt, which is what a new
 * ai_edge_litert Interpreter gives eval_c's next clip. */
bool model_reset(void)
{
    if (s_interp) {
        s_interp->~MicroInterpreter();
        s_interp = nullptr;
    }
    memset(s_arena, 0, kArenaSize);
    /* The streaming model keeps its state in resource variables
     * (6 VAR_HANDLEs); VAR_HANDLE's prepare refuses to run without
     * them, so the allocator and the variable registry are created
     * fresh from the zeroed arena alongside the interpreter —
     * together they are the device twin of eval_c's per-stream
     * `Interpreter(model_path=...)`. */
    tflite::MicroAllocator *alloc =
        tflite::MicroAllocator::Create(s_arena, kArenaSize);
    if (!alloc) {
        snprintf(s_init_fail, sizeof(s_init_fail), "allocator");
        return false;
    }
    tflite::MicroResourceVariables *resvars =
        tflite::MicroResourceVariables::Create(alloc, 16);
    if (!resvars) {
        snprintf(s_init_fail, sizeof(s_init_fail), "resvars");
        return false;
    }
    s_interp = new (s_interp_storage) tflite::MicroInterpreter(
        tflite::GetModel(kWakeWordModelR2a), s_resolver, alloc, resvars);
    if (s_interp->AllocateTensors() != kTfLiteOk) {
        snprintf(s_init_fail, sizeof(s_init_fail), "alloc_tensors");
        return false;
    }
    s_in = s_interp->input(0);
    s_out = s_interp->output(0);
    if (!s_in || !s_out || s_in->dims->size != 3 ||
        s_in->dims->data[0] != 1 || s_in->dims->data[1] != kSlicesPerInvoke ||
        s_in->dims->data[2] != kFeatureSize || s_in->type != kTfLiteInt8 ||
        s_out->dims->size != 2 || s_out->dims->data[1] != 1 ||
        s_out->type != kTfLiteUInt8) {
        snprintf(s_init_fail, sizeof(s_init_fail), "io_shape");
        return false;
    }
    return true;
}

/* ---- stream ring (single producer: the console intake; single
 * consumer: the detector task) — mechanics as spike 1 ---- */
int16_t *s_ring;
volatile uint32_t s_ring_head; /* samples written */
volatile uint32_t s_ring_tail; /* samples consumed by the frontend */
volatile bool s_stream_active;
volatile uint32_t s_stream_total;    /* samples expected */
volatile uint32_t s_stream_received; /* samples taken in */
uint32_t s_stream_fed;               /* samples the frontend consumed */
uint32_t s_rows_total;
uint16_t s_rows[kSlicesPerInvoke][kFeatureSize];
int s_rows_have;
uint32_t s_chunk_idx;
uint32_t s_stream_events;
uint32_t s_stream_steady;
float s_stream_maxprob;
bool s_in_event;
uint32_t s_stalls;
uint32_t s_total_events;
uint64_t s_invoke_us_sum;
uint32_t s_invoke_us_max;
uint32_t s_invoke_count;

bool ring_alloc(void)
{
    if (s_ring) {
        return true;
    }
    s_ring = (int16_t *)heap_caps_malloc(kRingSamples * sizeof(int16_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return s_ring != NULL;
}

uint32_t ring_avail(void)
{
    return s_ring_head - s_ring_tail;
}

void ring_write(const int16_t *src, uint32_t n)
{
    uint32_t pos = s_ring_head % kRingSamples;
    uint32_t first = kRingSamples - pos;
    if (first > n) {
        first = n;
    }
    memcpy(s_ring + pos, src, first * sizeof(int16_t));
    if (n > first) {
        memcpy(s_ring, src + first, (n - first) * sizeof(int16_t));
    }
    s_ring_head += n;
}

void ring_peek(int16_t *dst, uint32_t n)
{
    uint32_t pos = s_ring_tail % kRingSamples;
    uint32_t first = kRingSamples - pos;
    if (first > n) {
        first = n;
    }
    memcpy(dst, s_ring + pos, first * sizeof(int16_t));
    if (n > first) {
        memcpy(dst + first, s_ring, (n - first) * sizeof(int16_t));
    }
}

bool invoke_rows(void)
{
    int8_t *dst = s_in->data.int8;
    for (int r = 0; r < kSlicesPerInvoke; r++) {
        for (int c = 0; c < kFeatureSize; c++) {
            float f = (float)s_rows[r][c] * kFeatureScale;
            float q = f / kInputScale + (float)kInputZeroPoint;
            int v = (int)q; /* truncation toward zero, as numpy astype */
            if (v > 127) {
                v = 127;
            } else if (v < -128) {
                v = -128;
            }
            dst[r * kFeatureSize + c] = (int8_t)v;
        }
    }
    int64_t t0 = esp_timer_get_time();
    TfLiteStatus st = s_interp->Invoke();
    int64_t dt = esp_timer_get_time() - t0;
    if (st != kTfLiteOk) {
        printf("@wake2.error invoke failed chunk=%u\n", (unsigned)s_chunk_idx);
        fflush(stdout);
        return false;
    }
    s_invoke_count++;
    s_invoke_us_sum += (uint64_t)dt;
    if ((uint32_t)dt > s_invoke_us_max) {
        s_invoke_us_max = (uint32_t)dt;
    }
    float prob = (float)s_out->data.uint8[0] / 255.0f;
    if (prob > s_stream_maxprob) {
        s_stream_maxprob = prob;
    }
    float at = (float)s_chunk_idx * 0.03f; /* chunk k covers [30k, 30k+30) ms */
    if (prob >= kProbThreshold && !s_in_event) {
        s_in_event = true;
        s_stream_events++;
        s_total_events++;
        if (at >= 2.0f) {
            s_stream_steady++;
        }
        printf("@wake2.det prob=%.3f chunk=%u at=%.2f\n",
               (double)prob, (unsigned)s_chunk_idx, (double)at);
        fflush(stdout);
    } else if (prob < kProbThreshold) {
        s_in_event = false;
    }
    s_chunk_idx++;
    if (s_chunk_idx % 1000 == 0) {
        printf("@wake2.prog chunks=%u events=%u maxprob=%.3f\n",
               (unsigned)s_chunk_idx, (unsigned)s_stream_events,
               (double)s_stream_maxprob);
        fflush(stdout);
    }
    return true;
}

/* Consume everything the eval-faithful offer rule allows. Returns
 * false on a hard inference failure (stream aborted). */
bool consume_available(void)
{
    static int16_t bite[kOfferSamples];
    while (s_stream_active) {
        /* Tail rule: Python stops offering when <=160 samples of
         * the clip remain unoffered. */
        if (s_stream_total - s_stream_fed <= (uint32_t)kOfferSamples) {
            break;
        }
        uint32_t avail = ring_avail();
        if (avail == 0) {
            break;
        }
        uint32_t n = avail < (uint32_t)kOfferSamples ? avail : (uint32_t)kOfferSamples;
        ring_peek(bite, n);
        size_t read = 0;
        FrontendOutput fo = FrontendProcessSamples(s_frontend, bite, n, &read);
        if (read == 0 && fo.size == 0) {
            /* Should not happen (the frontend always makes
             * progress); count it and stop rather than spin. */
            s_stalls++;
            break;
        }
        s_ring_tail += (uint32_t)read;
        s_stream_fed += (uint32_t)read;
        if (fo.size == (size_t)kFeatureSize) {
            memcpy(s_rows[s_rows_have], fo.values, kFeatureSize * sizeof(uint16_t));
            s_rows_have++;
            s_rows_total++;
            if (s_rows_have == kSlicesPerInvoke) {
                s_rows_have = 0;
                if (!invoke_rows()) {
                    return false;
                }
            }
        } else if (fo.size != 0) {
            printf("@wake2.error feature size %u\n", (unsigned)fo.size);
            fflush(stdout);
            return false;
        }
    }
    return true;
}

void stream_finalize(void)
{
    uint32_t avg = s_invoke_count ? (uint32_t)(s_invoke_us_sum / s_invoke_count) : 0;
    printf("@wake2.fed samples=%u rows=%u chunks=%u events=%u steady=%u "
           "maxprob=%.3f inv_avg_us=%u inv_max_us=%u stalls=%u\n",
           (unsigned)s_stream_fed, (unsigned)s_rows_total, (unsigned)s_chunk_idx,
           (unsigned)s_stream_events, (unsigned)s_stream_steady,
           (double)s_stream_maxprob, (unsigned)avg, (unsigned)s_invoke_us_max,
           (unsigned)s_stalls);
    fflush(stdout);
    s_stream_active = false;
}

TaskHandle_t s_task;

void spike_task(void *arg)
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
            printf("@wake2.gate %s why=%s\n", gate ? "open" : "shut", why);
            fflush(stdout);
        }
        if (gate && s_stream_active) {
            if (!consume_available()) {
                printf("@wake2.error stream aborted in consume\n");
                fflush(stdout);
                s_stream_active = false;
            } else if (s_stream_received >= s_stream_total &&
                       s_stream_total - s_stream_fed <= (uint32_t)kOfferSamples &&
                       ring_avail() == s_stream_total - s_stream_fed) {
                /* Everything taken in, everything offerable
                 * offered: the unoffered tail (<=160 samples) is
                 * still in the ring and is discarded, exactly as
                 * the Python loop leaves it unread. */
                stream_finalize();
            }
            taskYIELD();
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

void ensure_task(void)
{
    if (s_task) {
        return;
    }
    if (xTaskCreateWithCaps(spike_task, "wakespike2", 20480, NULL, 5, &s_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        printf("@wake2.error task stack (PSRAM) unavailable\n");
        fflush(stdout);
    }
}

bool do_init(void)
{
    if (s_init_state == 1) {
        printf("@wake2.init already\n");
        fflush(stdout);
        return true;
    }
    s_init_state = 0;
    s_init_fail[0] = '\0';
    heap_snap_t s;
    snap(&s);
    snap_print("pre", &s);

    s_arena = (uint8_t *)heap_caps_aligned_alloc(16, kArenaSize,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_arena) {
        snprintf(s_init_fail, sizeof(s_init_fail), "arena_alloc");
        goto fail;
    }
    snap(&s);
    snap_print("arena", &s);

    frontend_config_init();
    /* PSRAM, not internal RAM: the state is ~11.5 KB and internal
     * RAM is the scarcest thing on this board (an internal alloc
     * here starved the audio DMA setup into a boot crash). The
     * frontend touches it 100x/s, well within PSRAM's comfort. */
    s_frontend = (FrontendState *)heap_caps_malloc(
        sizeof(FrontendState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_frontend) {
        snprintf(s_init_fail, sizeof(s_init_fail), "frontend_alloc");
        goto fail;
    }
    if (!frontend_reset()) {
        snprintf(s_init_fail, sizeof(s_init_fail), "frontend_populate");
        goto fail;
    }
    snap(&s);
    snap_print("frontend", &s);

    if (!resolver_build()) {
        goto fail;
    }
    if (!model_reset()) {
        goto fail;
    }
    snap(&s);
    snap_print("model", &s);

    if (!ring_alloc()) {
        snprintf(s_init_fail, sizeof(s_init_fail), "ring");
        goto fail;
    }
    snap(&s);
    snap_print("ring", &s);

    s_init_state = 1;
    printf("@wake2.init ok model_bytes=%u arena_size=%u arena_used=%u "
           "frontend_state=%u\n",
           (unsigned)kWakeWordModelR2aLen, (unsigned)kArenaSize,
           (unsigned)s_interp->arena_used_bytes(),
           (unsigned)sizeof(FrontendState));
    fflush(stdout);
    return true;

fail:
    /* Give everything back so a later >wake2.init retries clean
     * instead of leaking an arena per attempt. */
    if (s_interp) {
        s_interp->~MicroInterpreter();
        s_interp = nullptr;
    }
    if (s_frontend) {
        if (s_frontend_live) {
            FrontendFreeStateContents(s_frontend);
            s_frontend_live = false;
        }
        heap_caps_free(s_frontend);
        s_frontend = nullptr;
    }
    if (s_arena) {
        heap_caps_free(s_arena);
        s_arena = nullptr;
    }
    if (s_ring) {
        heap_caps_free(s_ring);
        s_ring = nullptr;
    }
    s_init_state = -1;
    snap(&s);
    snap_print("failed", &s);
    printf("@wake2.init fail step=%s\n", s_init_fail);
    fflush(stdout);
    ESP_LOGE(TAG, "detector init failed at %s", s_init_fail);
    return false;
}

/* Blocking raw intake, run in the serial task (the console's only
 * reader, so nothing else can steal bytes). Mechanics as spike 1;
 * each stream starts from a fresh frontend + interpreter (eval_c
 * hygiene), reset before the begin ack so a failed reset never
 * eats stream bytes. */
void do_begin(uint32_t total_bytes)
{
    if (total_bytes == 0 || (total_bytes & 1)) {
        printf("@wake2.error begin wants a nonzero even byte count\n");
        fflush(stdout);
        return;
    }
    if (s_init_state != 1) {
        printf("@wake2.error begin before a successful init\n");
        fflush(stdout);
        return;
    }
    if (!frontend_reset() || !model_reset()) {
        printf("@wake2.error stream reset failed step=%s\n", s_init_fail);
        fflush(stdout);
        return;
    }
    s_ring_head = 0;
    s_ring_tail = 0;
    s_stream_total = total_bytes / 2;
    s_stream_received = 0;
    s_stream_fed = 0;
    s_rows_total = 0;
    s_rows_have = 0;
    s_chunk_idx = 0;
    s_stream_events = 0;
    s_stream_steady = 0;
    s_stream_maxprob = 0.0f;
    s_in_event = false;
    s_stalls = 0;
    s_invoke_us_sum = 0;
    s_invoke_us_max = 0;
    s_invoke_count = 0;
    s_stream_active = true;
    printf("@wake2.begin %u\n", (unsigned)total_bytes);
    fflush(stdout);

    static uint8_t bounce[2049];
    uint32_t uart_got = 0; /* every byte taken off the wire */
    uint32_t got = 0;      /* whole samples' worth of bytes, in the ring */
    int carry = 0;         /* one odd byte held in bounce[0] between reads */
    int64_t last_rx_us = esp_timer_get_time();
    while (uart_got < total_bytes) {
        uint32_t used = s_ring_head - s_ring_tail;
        uint32_t room = (kRingSamples - used) * 2;
        uint32_t want = total_bytes - uart_got;
        if (want > sizeof(bounce) - (uint32_t)carry) {
            want = sizeof(bounce) - (uint32_t)carry;
        }
        uint32_t room_usable = room > 2 ? room - 2 : 0;
        if (want > room_usable) {
            want = room_usable;
        }
        if (want == 0) {
            if (esp_timer_get_time() - last_rx_us > 15000000) {
                printf("@wake2.abort ring full, gate shut? rx=%u\n", (unsigned)got);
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
                printf("@wake2.rx %u\n", (unsigned)got);
                fflush(stdout);
            }
        } else if (esp_timer_get_time() - last_rx_us > 15000000) {
            printf("@wake2.abort rx=%u of %u\n", (unsigned)got, (unsigned)total_bytes);
            fflush(stdout);
            s_stream_active = false;
            return;
        }
    }
    printf("@wake2.rxdone %u\n", (unsigned)got);
    fflush(stdout);
}

void do_stats(void)
{
    heap_snap_t now;
    snap(&now);
    const char *why = "-";
    bool g = gate_open(&why);
    uint32_t swaps = 0, skipped = 0;
    muse_frames_spike_standby_stats(&swaps, &skipped);
    uint32_t hwm = s_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0;
    printf("@wake2.stats init=%d gate=%d why=%s standby=%d asleep=%d mode=%d "
           "int_free=%u int_largest=%u psram_free=%u psram_largest=%u "
           "arena_used=%u stack_hwm_words=%u sb_swaps=%u sb_skip=%u dets=%u\n",
           s_init_state, g ? 1 : 0, why, muse_state_standby() ? 1 : 0,
           muse_state_asleep() ? 1 : 0, (int)muse_state_mode(NULL),
           (unsigned)now.int_free, (unsigned)now.int_largest,
           (unsigned)now.psram_free, (unsigned)now.psram_largest,
           s_interp ? (unsigned)s_interp->arena_used_bytes() : 0,
           (unsigned)hwm, (unsigned)swaps, (unsigned)skipped,
           (unsigned)s_total_events);
    fflush(stdout);
}

void do_memprobe(void)
{
    heap_snap_t before;
    snap(&before);
    void *p = heap_caps_malloc(kNoteSamples * sizeof(int16_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    printf("@wake2.memprobe note480k=%s psram_largest=%u psram_free=%u\n",
           p ? "ok" : "FAIL", (unsigned)before.psram_largest,
           (unsigned)before.psram_free);
    fflush(stdout);
    free(p);
}

} /* namespace */

bool muse_wakespike2_command(const char *line)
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
    } else {
        printf("@wake2.error want init stats memprobe begin=<bytes>\n");
        fflush(stdout);
    }
    return true;
}

void muse_wakespike2_autostart(void)
{
    ensure_task();
    /* No cache-freeze hazard here (the model is flash rodata read
     * through the normal data path, nothing is mmap-frozen like
     * ESP-SR's model load), and the footprint is a few hundred KB
     * of PSRAM, so init can run inline at input start — the same
     * deterministic early window spike 1 used, before the frame
     * library's caches fill. */
    do_init();
}
