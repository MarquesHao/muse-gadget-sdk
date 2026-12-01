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
 * Seamless wake — the detector (CONFIG_MUSE_WAKE).
 *
 * The pipeline is the on-device spike's, unchanged where it was
 * measured (see 迭代记录-唤醒上机小样轮.md): TFLite Micro
 * (espressif/esp-tflite-micro, rule-gated) runs the r2a streaming
 * model (62,304 B, internal state, int8); the TFLM microfrontend
 * vendored under microfrontend/ — the exact sources and the exact
 * FrontendConfig that generated the training/eval features —
 * turns microphone PCM into its [1,3,40] inputs; the interpreter
 * gets its resource variables explicitly (VAR_HANDLE). The
 * differences from the spike are the product ones:
 *
 * - Continuous listening instead of bench-fed clips. The model is
 *   a streaming model and the frontend adaptive; both are built
 *   for an unbroken flow. The eval harness reset them per clip
 *   because its clips were independent recordings; here the reset
 *   happens per listening session — every time the gate reopens —
 *   which is the same hygiene at the granularity this product has.
 *   The eval tail rule (a clip's last <=160 samples unoffered) is
 *   a clip artifact and does not apply to a live stream.
 * - The microphone is the real one: the voice task offers each
 *   idle-captured 20 ms chunk (it is the mic's only reader, and
 *   the gate is only open while it is idle, so the two never
 *   contend). Samples cross into the detector task through a
 *   small PSRAM ring; an overrun drops the oldest samples, counts
 *   them and dirties the pipeline, which is then reset at the
 *   next consume pass rather than reasoned over a gap.
 * - Sizes are the formal ones the spike's measurements bought:
 *   arena 40 KB (the spike used 26,460 B of its 256 KB; the
 *   first formal build's 64 KB wasted the difference), detector
 *   stack 8 KB (peak measured ~2.9 KB), ring 4,096 samples.
 * - The detector exists only while the owner's switch is on:
 *   autostart creates just the task, and switching off releases
 *   everything (arena, frontend, ring, interpreter) — the first
 *   formal build held ~92 KB of PSRAM from boot even with the
 *   switch off, which the bench caught squeezing the frame
 *   library's caches out of existence (1123o fix round). The
 *   interpreter and its op resolver live in PSRAM heap blocks
 *   for the same reason: as statics they sat in internal BSS
 *   (~3 KB the LVGL mask allocator turned out to need).
 * - Where the pipeline is built depends on when the switch is
 *   on (1123o boot-reserve round). The fix round's lazy build
 *   turned out to have nowhere to land at runtime: the app's
 *   static XIP copy leaves the steady state ~25 KB of PSRAM in
 *   fragments under 17 KB, and the arena wants 40 KB whole.
 *   So a gadget that boots with the switch on builds the
 *   pipeline in the boot window (muse_wake_boot_reserve, from
 *   muse_app_run before the UI starts, while PSRAM is still
 *   whole) and holds it; gate cycles then only reset the
 *   session inside the held arena. A switch flipped on mid-run
 *   still tries the lazy build, and if the memory is not there
 *   the failure is a state, not a pretence: the gate stays
 *   shut, the stats say resv=3, and Settings says a restart
 *   applies the switch — which it does, through the boot
 *   window.
 * - A detection is decided by muse_wake_core: a fresh edge over
 *   the cutoff (0.75 by default since the 1123q tuning round —
 *   the 1123o field round's weak false-trigger blips peaked at
 *   0.60 offline while every measured true positive sits at
 *   0.996+; ">wake.cutoff=" retunes it live),
 *   but only in a session older than the warm-up that has first
 *   been seen under the cutoff — a stream-start artifact score
 *   otherwise re-triggered the detector after every gate reopen,
 *   in a loop. It raises a flag and logs "@wake.det"; the voice
 *   task owns everything that happens next.
 */

#include "muse_wake.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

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

#include "muse_wake_core.h"
#include "wakeword_r2a_model.h"

extern "C" {
#include "muse_settings.h"  // no extern "C" guards of its own (C-only consumers until now)
#include "muse_state.h"
#include "muse_voice.h"
}

static const char *TAG = "wake";

/* PSRAM allocators for the vendored frontend's PopulateState
 * scratch: CMake compiles the five *_util.cc files with malloc /
 * calloc renamed to these (see CMakeLists), so the ~11.4 KB of
 * FFT/filterbank/window buffers live in PSRAM instead of starving
 * internal RAM. free() is deliberately not renamed — ESP-IDF's
 * free releases any heap pointer, PSRAM included. */
extern "C" void *muse_wake_psram_malloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

extern "C" void *muse_wake_psram_calloc(size_t count, size_t n)
{
    return heap_caps_calloc(count, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

namespace {

/* ---- pipeline constants: the eval's, where they are the eval's ---- */
constexpr int kSampleRate = 16000;
constexpr int kOfferSamples = 160; /* pymicro-features chunk: 10 ms */
constexpr int kFeatureSize = 40;
constexpr int kSlicesPerInvoke = 3; /* model input time dimension */
constexpr float kFeatureScale = 0.0390625f; /* FLOAT32_SCALE */
constexpr float kInputScale = 0.10196078568696976f;
constexpr int kInputZeroPoint = -128;
constexpr size_t kArenaSize = 40 * 1024; /* PSRAM; spike measured 26,460 B used */
constexpr uint32_t kRingSamples = 4096;  /* 8 KB of PSRAM: 256 ms of slack */
constexpr uint32_t kNoteSamples = 16000 * 15; /* can_record()'s ask */
constexpr uint32_t kStackBytes = 8192; /* spike peak ~2.9 KB */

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
    printf("@wake.mem step=%s int_free=%u int_largest=%u psram_free=%u psram_largest=%u\n",
           step, (unsigned)s->int_free, (unsigned)s->int_largest,
           (unsigned)s->psram_free, (unsigned)s->psram_largest);
    fflush(stdout);
}

/* ---- frontend: config copied value-for-value from pymicro-features
 * 2.0.2's init_cfg, the code that generated the training features ---- */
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
 * (or its reset) gives the next stream. */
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

/* ---- interpreter: fresh per listening session, on a zeroed arena ----
 * The interpreter and its resolver are PSRAM heap objects, built
 * and destroyed with the pipeline (see do_deinit): as statics
 * they cost ~3 KB of internal BSS around the clock, and the
 * first formal build's bench showed LVGL's mask allocator
 * aborting for want of exactly that class of room. */
uint8_t *s_arena;
tflite::MicroMutableOpResolver<20> *s_resolver;
bool s_resolver_ready;
uint8_t *s_interp_storage;
tflite::MicroInterpreter *s_interp;
TfLiteTensor *s_in;
TfLiteTensor *s_out;
char s_init_fail[32];
volatile int s_init_state; /* 0 untried, 1 ready, -1 failed */
volatile bool s_boot_reserved; /* the live pipeline was built in the boot window */

bool resolver_build(void)
{
    if (s_resolver_ready) {
        return true;
    }
    if (!s_resolver) {
        void *mem = heap_caps_malloc(sizeof(tflite::MicroMutableOpResolver<20>),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mem) {
            snprintf(s_init_fail, sizeof(s_init_fail), "resolver_alloc");
            return false;
        }
        s_resolver = new (mem) tflite::MicroMutableOpResolver<20>();
    }
    /* The model's op census, as the spike recorded it. */
    TfLiteStatus st = kTfLiteOk;
    st = st == kTfLiteOk ? s_resolver->AddConv2D() : st;
    st = st == kTfLiteOk ? s_resolver->AddDepthwiseConv2D() : st;
    st = st == kTfLiteOk ? s_resolver->AddFullyConnected() : st;
    st = st == kTfLiteOk ? s_resolver->AddLogistic() : st;
    st = st == kTfLiteOk ? s_resolver->AddConcatenation() : st;
    st = st == kTfLiteOk ? s_resolver->AddStridedSlice() : st;
    st = st == kTfLiteOk ? s_resolver->AddSplitV() : st;
    st = st == kTfLiteOk ? s_resolver->AddReshape() : st;
    st = st == kTfLiteOk ? s_resolver->AddQuantize() : st;
    st = st == kTfLiteOk ? s_resolver->AddDequantize() : st;
    st = st == kTfLiteOk ? s_resolver->AddCallOnce() : st;
    st = st == kTfLiteOk ? s_resolver->AddVarHandle() : st;
    st = st == kTfLiteOk ? s_resolver->AddReadVariable() : st;
    st = st == kTfLiteOk ? s_resolver->AddAssignVariable() : st;
    if (st != kTfLiteOk) {
        snprintf(s_init_fail, sizeof(s_init_fail), "resolver");
        return false;
    }
    s_resolver_ready = true;
    return true;
}

/* Fresh interpreter with zeroed variable (state) tensors: the
 * arena is memset and the interpreter rebuilt, the device twin of
 * a new eval Interpreter. The streaming model keeps its state in
 * resource variables (6 VAR_HANDLEs); VAR_HANDLE's prepare refuses
 * to run without the registry, so it is created fresh too. */
bool model_reset(void)
{
    if (s_interp) {
        s_interp->~MicroInterpreter();
        s_interp = nullptr;
    }
    memset(s_arena, 0, kArenaSize);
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
    if (!s_interp_storage) {
        s_interp_storage = (uint8_t *)heap_caps_aligned_alloc(
            alignof(tflite::MicroInterpreter), sizeof(tflite::MicroInterpreter),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_interp_storage) {
            snprintf(s_init_fail, sizeof(s_init_fail), "interp_alloc");
            return false;
        }
    }
    s_interp = new (s_interp_storage) tflite::MicroInterpreter(
        tflite::GetModel(kWakeWordModelR2a), *s_resolver, alloc, resvars);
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

/* ---- sample ring: single producer (the voice task, through
 * muse_wake_offer), single consumer (the detector task) ---- */
int16_t *s_ring;
volatile uint32_t s_ring_head; /* samples written */
volatile uint32_t s_ring_tail; /* samples consumed by the frontend */
volatile bool s_accepting;     /* gate open: offer() may write */
volatile uint32_t s_offering;  /* offers between the gate check and the write */
portMUX_TYPE s_offer_lock = portMUX_INITIALIZER_UNLOCKED;
volatile bool s_dirty;         /* an overrun gapped the stream */
volatile bool s_trigger;       /* a detection waits for the voice task */
volatile uint32_t s_trigger_ms; /* when it was raised (staleness check) */
uint16_t s_rows[kSlicesPerInvoke][kFeatureSize];
int s_rows_have;
uint32_t s_drops;              /* samples dropped to overruns */
uint32_t s_total_events;
float s_cutoff = 0.75f;
float s_last_prob;
float s_session_maxprob;
muse_wake_det_t s_det;
uint32_t s_session_start_ms;
uint32_t s_stalls;
uint64_t s_invoke_us_sum;
uint32_t s_invoke_us_max;
uint32_t s_invoke_count;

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

uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* The one place a detection is raised — a real inference edge and
 * the bench's simulation both come through here, so what the bench
 * proves about the trigger's consumers is true of the real path. */
void raise_trigger(float prob, bool sim)
{
    s_trigger = true;
    s_trigger_ms = now_ms();
    s_total_events++;
    printf("@wake.det prob=%.3f%s\n", (double)prob, sim ? " sim=1" : "");
    fflush(stdout);
}

bool invoke_rows(uint16_t rows[kSlicesPerInvoke][kFeatureSize])
{
    int8_t *dst = s_in->data.int8;
    for (int r = 0; r < kSlicesPerInvoke; r++) {
        for (int c = 0; c < kFeatureSize; c++) {
            float f = (float)rows[r][c] * kFeatureScale;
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
        printf("@wake.error invoke failed\n");
        fflush(stdout);
        return false;
    }
    s_invoke_count++;
    s_invoke_us_sum += (uint64_t)dt;
    if ((uint32_t)dt > s_invoke_us_max) {
        s_invoke_us_max = (uint32_t)dt;
    }
    float prob = (float)s_out->data.uint8[0] / 255.0f;
    s_last_prob = prob;
    if (prob > s_session_maxprob) {
        s_session_maxprob = prob;
    }
    uint32_t t = now_ms();
    if (muse_wake_det_observe(&s_det, prob, s_cutoff, t - s_session_start_ms, t)) {
        raise_trigger(prob, false);
    }
    return true;
}

/* A listening session always starts from a fresh frontend and
 * interpreter (the eval's per-stream hygiene, at session scope), and
 * with no half-grouped feature rows carried over. */
bool session_reset(void)
{
    s_rows_have = 0;
    if (!frontend_reset() || !model_reset()) {
        printf("@wake.error session reset failed step=%s\n", s_init_fail);
        fflush(stdout);
        return false;
    }
    /* A new stream is a new trigger session too: it starts in
     * its warm-up, disarmed until it has heard the room be
     * not-the-wake-word (muse_wake_core). */
    muse_wake_det_reset(&s_det);
    s_session_start_ms = now_ms();
    return true;
}

/* Consume what the ring holds, a bounded number of bites per pass
 * so a gate change is never queued behind a flood. False on a hard
 * inference failure (the session is reset before the next pass). */
bool consume_available(void)
{
    static int16_t bite[kOfferSamples];
    if (s_dirty) {
        /* The stream gapped: drop everything pending and reason
         * only over unbroken audio from here on. The tail is the
         * consumer's alone (the producer never advances it), so
         * this resync is what an overrun's dropped samples mean. */
        s_dirty = false;
        s_ring_tail = s_ring_head;
        if (!session_reset()) {
            return false;
        }
    }
    for (int pass = 0; pass < 32; pass++) {
        uint32_t avail = ring_avail();
        if (!avail) {
            return true;
        }
        uint32_t n = avail < (uint32_t)kOfferSamples ? avail : (uint32_t)kOfferSamples;
        ring_peek(bite, n);
        size_t read = 0;
        FrontendOutput fo = FrontendProcessSamples(s_frontend, bite, n, &read);
        if (read == 0 && fo.size == 0) {
            s_stalls++;
            return true; /* the frontend wants more samples first */
        }
        s_ring_tail += (uint32_t)read;
        if (fo.size == (size_t)kFeatureSize) {
            memcpy(s_rows[s_rows_have], fo.values, kFeatureSize * sizeof(uint16_t));
            s_rows_have++;
            if (s_rows_have == kSlicesPerInvoke) {
                s_rows_have = 0;
                if (!invoke_rows(s_rows)) {
                    return false;
                }
            }
        } else if (fo.size != 0) {
            printf("@wake.error feature size %u\n", (unsigned)fo.size);
            fflush(stdout);
            return false;
        }
    }
    return true;
}

bool gate_now(const char **why)
{
    muse_wake_gate_in_t in;
    in.wake_on = muse_settings_wake_on();
    in.on_battery = muse_state_on_battery();
    in.standby = muse_state_standby();
    in.asleep = muse_state_asleep();
    in.voice_idle = muse_state_mode(NULL) == MUSE_MODE_IDLE;
    in.recording = muse_state_recording();
    in.in_call = muse_voice_in_call();
    in.talk_mode = muse_settings_gadget_mode() == MUSE_GADGET_MODE_CALL;
    return muse_wake_gate_open(&in, why);
}

/* muse_wake_reserve_state's logic, shared with the stats line.
 * Both fields are snapshotted once: the wake task owns them,
 * and a reader straddling a build or release could otherwise
 * pair a fresh state with a stale origin. The one pairing a
 * single snapshot cannot rule out — state read live, origin
 * cleared a breath later — can only mislabel where a live
 * pipeline was built (1 vs 2) for one sample; the safety-facing
 * states (0, 3) each hinge on a single read. */
int reserve_state(void)
{
    if (!muse_settings_wake_on()) {
        return 0;
    }
    const int state = s_init_state;
    const bool reserved = s_boot_reserved;
    if (state == 1) {
        return reserved ? 1 : 2;
    }
    if (state == -1) {
        return 3;
    }
    return 2; /* wanted; the task builds it within a beat */
}

bool do_init(void)
{
    if (s_init_state == 1) {
        return true;
    }
    s_init_state = 0;
    s_init_fail[0] = '\0';
    heap_snap_t s;
    snap(&s);
    snap_print("pre", &s);

    if (!s_arena) {
        s_arena = (uint8_t *)heap_caps_aligned_alloc(16, kArenaSize,
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_arena) {
            snprintf(s_init_fail, sizeof(s_init_fail), "arena_alloc");
            goto fail;
        }
    }
    snap(&s);
    snap_print("arena", &s);

    frontend_config_init();
    if (!s_frontend) {
        /* PSRAM, not internal RAM: the state is ~11.5 KB and internal
         * RAM is the scarcest thing on this board (an internal alloc
         * here starved the audio DMA setup into a boot crash, in the
         * spike). The frontend touches it 100x/s, well within
         * PSRAM's comfort. */
        s_frontend = (FrontendState *)heap_caps_malloc(
            sizeof(FrontendState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_frontend) {
            snprintf(s_init_fail, sizeof(s_init_fail), "frontend_alloc");
            goto fail;
        }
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

    if (!s_ring) {
        s_ring = (int16_t *)heap_caps_malloc(kRingSamples * sizeof(int16_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ring) {
            snprintf(s_init_fail, sizeof(s_init_fail), "ring");
            goto fail;
        }
    }
    snap(&s);
    snap_print("ring", &s);

    s_init_state = 1;
    printf("@wake.init ok model_bytes=%u arena_size=%u arena_used=%u "
           "frontend_state=%u cutoff=%.2f\n",
           (unsigned)kWakeWordModelR2aLen, (unsigned)kArenaSize,
           (unsigned)s_interp->arena_used_bytes(),
           (unsigned)sizeof(FrontendState), (double)s_cutoff);
    fflush(stdout);
    return true;

fail:
    s_init_state = -1;
    snap(&s);
    snap_print("failed", &s);
    printf("@wake.init fail step=%s\n", s_init_fail);
    fflush(stdout);
    ESP_LOGE(TAG, "detector init failed at %s", s_init_fail);
    return false;
}

/* Release everything do_init built. The switch going off is the
 * normal case — the feature ships off and most gadgets stay off —
 * and a failed init's partial state lands here too. Accepting
 * stops first; an offer that passed the gate check a moment ago
 * holds s_offering (it increments under the same critical section
 * that clears s_accepting here), so the bounded wait below is a
 * handshake, not a hope: when it reads zero, no writer is left
 * in the ring. */
void do_deinit(void)
{
    portENTER_CRITICAL(&s_offer_lock);
    s_accepting = false;
    portEXIT_CRITICAL(&s_offer_lock);
    s_trigger = false;
    s_dirty = false;
    for (int i = 0; i < 500 && s_offering; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    if (s_interp) {
        s_interp->~MicroInterpreter();
        s_interp = nullptr;
    }
    s_in = nullptr;
    s_out = nullptr;
    if (s_interp_storage) {
        heap_caps_free(s_interp_storage);
        s_interp_storage = nullptr;
    }
    if (s_resolver) {
        s_resolver->~MicroMutableOpResolver();
        heap_caps_free(s_resolver);
        s_resolver = nullptr;
        s_resolver_ready = false;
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
        if (s_offering) {
            /* A writer outlasted the wait (an offer is a
             * sub-millisecond memcpy, so this means the voice
             * task is wedged): the ring stays allocated — the
             * next init reuses it — rather than being freed
             * under the write. Everything else is consumer-side
             * only and releases as usual. */
            printf("@wake.error deinit keeps the ring: an offer outlasted the wait\n");
            fflush(stdout);
        } else {
            heap_caps_free(s_ring);
            s_ring = nullptr;
        }
    }
    s_rows_have = 0;
    s_init_state = 0;
    s_boot_reserved = false;
    heap_snap_t s;
    snap(&s);
    snap_print("deinit", &s);
    printf("@wake.deinit ok\n");
    fflush(stdout);
}

TaskHandle_t s_task;

void wake_task(void *arg)
{
    (void)arg;
    bool gate = false;
    const char *why = "-";
    uint32_t last_init_try_ms = 0;
    for (;;) {
        if (!muse_settings_wake_on()) {
            /* The feature is off: hold nothing. Whatever a lazy
             * init built goes back, and the task idles cheaply
             * until the switch comes on. */
            if (s_init_state != 0) {
                do_deinit();
            }
            if (s_ring && !s_offering) {
                /* A ring a timed-out deinit kept is reclaimed
                 * once its writer has drained. */
                heap_caps_free(s_ring);
                s_ring = nullptr;
            }
            if (gate) {
                gate = false;
                why = "off";
                printf("@wake.gate shut why=off\n");
                fflush(stdout);
            }
            s_accepting = false;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (s_init_state != 1) {
            /* The 30 s backoff is for failures only: a first
             * enable (state 0) tries at once, whenever in the
             * boot it comes. */
            uint32_t t = now_ms();
            if (s_init_state != -1 || t - last_init_try_ms >= 30000) {
                last_init_try_ms = t;
                do_init();
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        const char *w = "-";
        bool g = gate_now(&w);
        if (g != gate || (g && strcmp(w, why) != 0)) {
            bool reopening = g && !gate;
            gate = g;
            why = w;
            if (reopening) {
                /* A new listening session starts from a fresh
                 * frontend and interpreter, as a new eval stream
                 * would; the ring is drained of whatever the shut
                 * gate let pile up (nothing should: offer() checks
                 * the gate too, but a transition can race a chunk).
                 * A why-change while the gate stays open (standby
                 * exited by a poke, say) is not a new session: the
                 * pipeline keeps its flow. */
                s_ring_tail = s_ring_head;
                s_session_maxprob = 0.0f;
                if (!session_reset()) {
                    gate = false;
                }
            }
            s_accepting = gate;
            printf("@wake.gate %s why=%s\n", gate ? "open" : "shut", why);
            fflush(stdout);
        }
        if (!gate) {
            /* Nothing raised while the gate is shut may fire
             * later: a detection belongs to the moment whose
             * conditions allowed listening at all. */
            s_trigger = false;
        }
        if (gate) {
            if (!consume_available()) {
                printf("@wake.error consume failed; session resets next pass\n");
                fflush(stdout);
                s_dirty = true;
                vTaskDelay(pdMS_TO_TICKS(50));
            } else if (!ring_avail()) {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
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
    if (xTaskCreateWithCaps(wake_task, "wake", kStackBytes, NULL, 4, &s_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        printf("@wake.error task stack (PSRAM) unavailable\n");
        fflush(stdout);
    }
}

void do_stats(void)
{
    heap_snap_t now;
    snap(&now);
    /* The why is the gate's own answer even when the pipeline
     * was never built: with the switch off the gate function
     * itself says "off", where this line used to print a dash
     * (1123o boot-reserve round — the bench's off checks read
     * the dash as a failure to say why). The gate bit itself
     * still requires a live pipeline. */
    const char *why = "-";
    bool open = gate_now(&why);
    /* One snapshot for the whole line: the wake task can build
     * or release the pipeline mid-print, and a line that reads
     * the state twice can call itself init=0 gate=1. */
    const int init_state = s_init_state;
    bool g = init_state == 1 && open;
    uint32_t hwm = s_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0;
    uint32_t avg = s_invoke_count ? (uint32_t)(s_invoke_us_sum / s_invoke_count) : 0;
    printf("@wake.stats init=%d gate=%d why=%s accepting=%d standby=%d asleep=%d "
           "int_free=%u int_largest=%u psram_free=%u psram_largest=%u "
           "arena_used=%u stack_hwm_words=%u dets=%u drops=%u stalls=%u "
           "cutoff=%.2f lastprob=%.3f maxprob=%.3f inv_avg_us=%u inv_max_us=%u resv=%d\n",
           init_state, g ? 1 : 0, why, s_accepting ? 1 : 0,
           muse_state_standby() ? 1 : 0, muse_state_asleep() ? 1 : 0,
           (unsigned)now.int_free, (unsigned)now.int_largest,
           (unsigned)now.psram_free, (unsigned)now.psram_largest,
           s_interp ? (unsigned)s_interp->arena_used_bytes() : 0,
           (unsigned)hwm, (unsigned)s_total_events, (unsigned)s_drops,
           (unsigned)s_stalls, (double)s_cutoff, (double)s_last_prob,
           (double)s_session_maxprob, (unsigned)avg, (unsigned)s_invoke_us_max,
           reserve_state());
    fflush(stdout);
}

void do_memprobe(void)
{
    heap_snap_t before;
    snap(&before);
    void *p = heap_caps_malloc(kNoteSamples * sizeof(int16_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    printf("@wake.memprobe note480k=%s psram_largest=%u psram_free=%u\n",
           p ? "ok" : "FAIL", (unsigned)before.psram_largest,
           (unsigned)before.psram_free);
    fflush(stdout);
    free(p);
}

} /* namespace */

extern "C" void muse_wake_offer(const int16_t *pcm, size_t frames)
{
    /* The gate check and the s_offering increment are one
     * critical section, paired with do_deinit's clear of
     * s_accepting: an offer is either fully counted before the
     * release begins (and waited out) or turned away here. */
    portENTER_CRITICAL(&s_offer_lock);
    if (!s_accepting || !s_ring) {
        portEXIT_CRITICAL(&s_offer_lock);
        return;
    }
    s_offering = s_offering + 1;
    portEXIT_CRITICAL(&s_offer_lock);
    uint32_t avail = s_ring_head - s_ring_tail;
    if (avail + frames > kRingSamples) {
        /* Overrun: count what the consumer will drop and flag the
         * stream gapped; the tail belongs to the consumer alone,
         * which resyncs past everything pending before it reasons
         * again (writing on here just overwrites the oldest). */
        uint32_t drop = (uint32_t)(avail + frames - kRingSamples);
        s_drops += drop;
        s_dirty = true;
    }
    ring_write(pcm, (uint32_t)frames);
    portENTER_CRITICAL(&s_offer_lock);
    s_offering = s_offering - 1;
    portEXIT_CRITICAL(&s_offer_lock);
}

extern "C" bool muse_wake_take_trigger(void)
{
    if (!s_trigger) {
        return false;
    }
    s_trigger = false;
    /* A detection is only good fresh: if the voice task was busy
     * for minutes (a call, a long turn), the moment it belonged
     * to is gone and the next sentence is not its to record. */
    return now_ms() - s_trigger_ms <= 3000;
}

bool muse_wake_command(const char *line)
{
    ensure_task();
    if (!strcmp(line, "stats")) {
        do_stats();
    } else if (!strcmp(line, "memprobe")) {
        do_memprobe();
    } else if (!strcmp(line, "simulate")) {
        raise_trigger(1.0f, true);
    } else if (!strncmp(line, "cutoff=", 7)) {
        float v = strtof(line + 7, NULL);
        if (v >= 0.05f && v <= 0.99f) {
            s_cutoff = v;
        }
        printf("@wake.cutoff %.3f\n", (double)s_cutoff);
        fflush(stdout);
    } else {
        printf("@wake.error want stats memprobe simulate cutoff=<0.05..0.99>\n");
        fflush(stdout);
    }
    return true;
}

int muse_wake_reserve_state(void)
{
    return reserve_state();
}

void muse_wake_boot_reserve(void)
{
    /* The boot window is the one moment the arena's 40 KB is
     * guaranteed to exist whole: the settings have loaded (the
     * switch can be read) and neither the UI nor the frame
     * library has started fragmenting PSRAM. A gadget that
     * boots with the switch on builds the pipeline here and
     * holds it for the whole run — gate cycles only reset the
     * session inside it. A gadget that boots with the switch
     * off holds nothing, exactly as the fix round left it.
     * A failed build here is not latched: the task retries on
     * its backoff, and the reserve state tells the truth about
     * where things stand in the meantime. */
    if (!muse_settings_wake_on()) {
        return;
    }
    if (do_init()) {
        s_boot_reserved = true;
        printf("@wake.reserve boot held\n");
        fflush(stdout);
    }
}

void muse_wake_autostart(void)
{
    /* Only the task: the pipeline is built by
     * muse_wake_boot_reserve when the switch was on at boot, or
     * lazily by the task when the switch comes on later, and
     * released when it goes off, so a gadget that never enables
     * the feature pays nothing for it (1123o fix round — the
     * first formal build inited unconditionally at input start
     * and held ~92 KB of PSRAM from boot, switch or no switch). */
    ensure_task();
}
