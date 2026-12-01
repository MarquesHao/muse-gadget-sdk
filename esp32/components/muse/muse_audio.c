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

#include "muse_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "muse_board.h"
#include "muse_mem.h"
#include "muse_settings.h"

static const char *TAG = "muse_audio";

#define CHANNELS 2
#define HPF_HZ 80.0f

static esp_codec_dev_handle_t s_spk;
static esp_codec_dev_handle_t s_mic;
static bool s_open;
/* Opening, closing and the volume and gain setters, which other tasks call:
 * with a board-switched codec supply, none may reach a codec mid-switch. */
static SemaphoreHandle_t s_lock;
/* The chunk staging lives in PSRAM, not internal RAM: the chat
 * session spawns an 8 KB-stack task to look the VM up, and with
 * every staging buffer internal the largest free heap block at
 * that moment lands within a few hundred bytes of the task's
 * stack — on the 1.75C it fell short and voice could not connect
 * (measured 2026-11-15; see muse_voice_call.cpp). These buffers
 * are filled and emptied by the CPU around codec reads/writes,
 * never DMA targets. */
EXT_RAM_BSS_ATTR static int16_t s_in_stereo[MUSE_AUDIO_CHUNK * CHANNELS];
EXT_RAM_BSS_ATTR static int16_t s_in_mono[MUSE_AUDIO_CHUNK];
EXT_RAM_BSS_ATTR static int16_t s_out_stereo[MUSE_AUDIO_CHUNK * CHANNELS];

/* One-pole high-pass on the mixed mic signal. */
static float s_hpf_a;
static float s_mic_scale = 1.0f;
static float s_hpf_x1, s_hpf_y1;



static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void codec_power(bool on)
{
    if (muse_board->codec_power) {
        muse_board->codec_power(on);
    }
}

/* A closed codec on a board-switched supply has no power. */
static bool codecs_reachable(void)
{
    return s_open || !muse_board->codec_power;
}

static void apply_volume(int volume)
{
    if (s_spk && codecs_reachable()) {
        esp_codec_dev_set_out_vol(s_spk, volume);
    }
}

static void apply_mic_gain(int db)
{
    if (muse_board->mic_init || (!s_mic && muse_board->mic_read)) {
        s_mic_scale = powf(10.0f, (float)db / 20.0f);   /* no codec gain: scale samples */
        return;
    }
    if (!s_mic || !codecs_reachable()) {
        return;
    }
    if (muse_board->set_mic_gain) {
        muse_board->set_mic_gain(s_mic, db);
    } else {
        esp_codec_dev_set_in_gain(s_mic, (float)db);
    }
}

static esp_err_t open_codecs(void)
{
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = MUSE_AUDIO_RATE,
        .channel = CHANNELS,
        .bits_per_sample = 16,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_spk, &fs) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "open speaker");
    if (s_mic) {
        if (esp_codec_dev_open(s_mic, &fs) != ESP_CODEC_DEV_OK) {
            esp_codec_dev_close(s_spk);
            ESP_LOGE(TAG, "open mic");
            return ESP_FAIL;
        }
    }
    s_open = true;
    return ESP_OK;
}

static esp_err_t read_input(size_t frames)
{
    if (s_mic) {
        return esp_codec_dev_read(s_mic, s_in_stereo, frames * CHANNELS * sizeof(int16_t)) == ESP_CODEC_DEV_OK
            ? ESP_OK : ESP_FAIL;
    }
    /* A mic without a codec beside a speaker codec, for the self-test and
     * loopback test (muse_audio_read reads it directly): mono, its DC
     * dropped before the gain so an offset doesn't saturate the samples. */
    if (!muse_board->mic_read || muse_board->mic_read(s_in_mono, frames) != ESP_OK) {
        return ESP_FAIL;
    }
    float dc = 0;
    for (size_t i = 0; i < frames; i++) {
        dc += s_in_mono[i];
    }
    dc /= (float)frames;
    for (size_t i = 0; i < frames; i++) {
        float x = ((float)s_in_mono[i] - dc) * s_mic_scale;
        int16_t v = (int16_t)(x > 32767 ? 32767 : (x < -32768 ? -32768 : x));
        s_in_stereo[2 * i] = v;
        s_in_stereo[2 * i + 1] = v;
    }
    return ESP_OK;
}

esp_err_t muse_audio_init(int volume, int mic_gain_db)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "audio lock");
    esp_err_t err;
    if (muse_board->mic_init) {
        err = muse_board->mic_init();
        if (err == ESP_OK) err = muse_board->mic_power(true);
        if (err != ESP_OK) return err;
        s_open = true;
    } else {
        /* A board-switched supply goes off again on any failure: nothing will
         * open the codecs, and the setters skip them while closed. */
        codec_power(true);
        /* The board's codec bring-up allocates the I2S DMA in internal
         * RAM, the scarcest thing at boot (see wait_link_settled in
         * muse_app.c). If it fails with nothing created — both handles
         * still NULL, so the BSP left no codec objects behind and a
         * fresh attempt is clean — the usual cause is a transient
         * allocation peak elsewhere, so try again shortly. A half-up
         * bring-up (one handle set) is not retried: re-running it would
         * stack a second codec object on the one that exists. */
        for (int attempt = 1;; attempt++) {
            ESP_LOGI(TAG, "codec init attempt %d: free internal %u, largest %u",
                     attempt,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            err = muse_board->audio_init(&s_spk, &s_mic);
            /* Retryable only when the bring-up itself failed and left
             * nothing behind. A success return with handles missing is
             * a broken board contract, not a memory transient: it keeps
             * the old fail-at-once behaviour below. */
            bool retryable = err != ESP_OK && !s_spk && !s_mic;
            if (err == ESP_OK && !(s_spk && (s_mic || muse_board->mic_read))) {
                err = ESP_FAIL;
            }
            if (err == ESP_OK || !retryable || attempt >= 3) break;
            ESP_LOGW(TAG, "codec init failed (attempt %d); retrying", attempt);
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "codec init failed");
        } else {
            err = open_codecs();   /* logs its own failure */
        }
        if (err != ESP_OK) {
            codec_power(false);
            return err;
        }
    }
    muse_audio_set_volume(volume);
    muse_audio_set_mic_gain(mic_gain_db);

    float rc = 1.0f / (2.0f * (float)M_PI * HPF_HZ);
    float dt = 1.0f / MUSE_AUDIO_RATE;
    s_hpf_a = rc / (rc + dt);


    ESP_LOGI(TAG, "audio ready: %d Hz, %d ch, vol %d, mic gain %d dB", MUSE_AUDIO_RATE, CHANNELS, volume, mic_gain_db);
    return ESP_OK;
}

void muse_audio_power(bool on)
{
    lock();
    if (muse_board->mic_init) {
        if (on != s_open && muse_board->mic_power(on) == ESP_OK) s_open = on;
        unlock();
        return;
    }
    if (!s_spk || on == s_open) {
        unlock();
        return;
    }
    /* The shared I2S bus gets disabled twice (once per codec), which logs a
     * harmless error. */
    esp_log_level_t lvl = esp_log_level_get("i2s_common");
    esp_log_level_set("i2s_common", ESP_LOG_NONE);
    /* The codecs' supply comes up before they open and goes once both have
     * closed. The amp goes on once they're open and set, and off before they
     * close, so it never passes on their power-up or power-down. */
    if (on) {
        codec_power(true);
        if (open_codecs() == ESP_OK) {
            apply_volume(muse_settings_volume());
            apply_mic_gain(muse_settings_mic_gain());
            if (muse_board->audio_power) {
                muse_board->audio_power(true);
            }
        } else {
            /* Still closed (open_codecs closes the speaker if the mic fails)
             * and the amp still off: take the supply down again too. The
             * next wake tries again. */
            codec_power(false);
        }
    } else {
        if (muse_board->audio_power) {
            muse_board->audio_power(false);
        }
        esp_codec_dev_close(s_spk);
        if (s_mic) {
            esp_codec_dev_close(s_mic);
        }
        s_open = false;
        codec_power(false);
    }
    esp_log_level_set("i2s_common", lvl);
    unlock();
}

void muse_audio_set_volume(int volume)
{
    lock();
    apply_volume(volume);
    unlock();
}

void muse_audio_set_mic_gain(int db)
{
    lock();
    apply_mic_gain(db);
    unlock();
}

static float to_db(double mean_sq)
{
    return 10.0f * log10f((float)(mean_sq / (32768.0 * 32768.0)) + 1e-10f);
}

void muse_audio_selftest(void)
{
    if (muse_board->mic_init) {
        int16_t mono[MUSE_AUDIO_CHUNK];
        if (muse_audio_read(mono, MUSE_AUDIO_CHUNK) == ESP_OK) {
            ESP_LOGI(TAG, "PDM mic capture: %.1f dBFS", muse_audio_dbfs(mono, MUSE_AUDIO_CHUNK));
        }
        return;
    }
    enum { FLUSH = MUSE_AUDIO_RATE / 4, MEASURE = MUSE_AUDIO_RATE / 2 };

    /* Capture: drop the DMA backlog, then time a known number of frames. */
    for (int n = 0; n < FLUSH; n += MUSE_AUDIO_CHUNK) {
        read_input(MUSE_AUDIO_CHUNK);
    }
    double sl = 0, sr = 0, slr = 0, ml = 0, mr = 0;
    int pl = 0, pr = 0;
    int64_t t0 = esp_timer_get_time();
    for (int n = 0; n < MEASURE; n += MUSE_AUDIO_CHUNK) {
        read_input(MUSE_AUDIO_CHUNK);
        for (int i = 0; i < MUSE_AUDIO_CHUNK; i++) {
            int l = s_in_stereo[2 * i], r = s_in_stereo[2 * i + 1];
            ml += l;
            mr += r;
            sl += (double)l * l;
            sr += (double)r * r;
            slr += (double)l * r;
            pl = abs(l) > pl ? abs(l) : pl;
            pr = abs(r) > pr ? abs(r) : pr;
        }
    }
    float cap_hz = MEASURE * 1e6f / (float)(esp_timer_get_time() - t0);
    ml /= MEASURE;
    mr /= MEASURE;
    double vl = sl / MEASURE - ml * ml, vr = sr / MEASURE - mr * mr;
    double corr = (slr / MEASURE - ml * mr) / (sqrt(vl * vr) + 1e-9);

    /* Playback: fill the DMA queue with silence, then time more silence. */
    memset(s_out_stereo, 0, sizeof(s_out_stereo));
    for (int n = 0; n < FLUSH; n += MUSE_AUDIO_CHUNK) {
        esp_codec_dev_write(s_spk, s_out_stereo, sizeof(s_out_stereo));
    }
    t0 = esp_timer_get_time();
    for (int n = 0; n < MEASURE; n += MUSE_AUDIO_CHUNK) {
        esp_codec_dev_write(s_spk, s_out_stereo, sizeof(s_out_stereo));
    }
    float play_hz = MEASURE * 1e6f / (float)(esp_timer_get_time() - t0);

    ESP_LOGI(TAG, "self-test @ %d dB: mic L %.1f dBFS (peak %d, dc %d), R %.1f dBFS (peak %d, dc %d), corr %.2f",
             muse_settings_mic_gain(), to_db(vl), pl, (int)ml, to_db(vr), pr, (int)mr, corr);
    ESP_LOGI(TAG, "self-test: capture %.0f Hz, playback %.0f Hz (expected %d)", cap_hz, play_hz, MUSE_AUDIO_RATE);
}

/* Goertzel power of `f` in an interleaved stereo buffer, as dBFS of a sine. */
static float tone_db(const int16_t *st, int ch, size_t frames, float f)
{
    float k = 2.0f * cosf(2.0f * (float)M_PI * f / MUSE_AUDIO_RATE);
    float s1 = 0, s2 = 0;
    for (size_t i = 0; i < frames; i++) {
        float s0 = st[2 * i + ch] + k * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    float p = s1 * s1 + s2 * s2 - k * s1 * s2;
    float amp = 2.0f * sqrtf(p > 0 ? p : 0) / frames;   /* sine amplitude */
    return 20.0f * log10f(amp / 32768.0f + 1e-7f);
}

/*
 * Full-duplex loopback: plays tones on the speaker while recording both mics,
 * at each PGA step. Writes and reads alternate chunk by chunk; the DMA queues
 * absorb the phase offset.
 */
void muse_audio_loopback_test(int volume)
{
    if (muse_board->mic_init) {
        ESP_LOGW(TAG, "no speaker for loopback test");
        return;
    }
    enum { TONE = MUSE_AUDIO_RATE * 3 / 10, SKIP = MUSE_AUDIO_RATE / 10, MEAS = TONE - SKIP };
    static const float freqs[] = { 200, 400, 700, 1000, 2000, 3000, 4000, 6000 };
    static const int gains[] = { 0, 6, 12, 18, 24, 30, 33, 36 };
    const float amp = 0.25f * 32767.0f;   /* -12 dBFS tone */
    int16_t *cap = heap_caps_malloc(MEAS * CHANNELS * sizeof(int16_t), MUSE_BIG_CAPS);
    if (!cap) {
        return;
    }
    muse_audio_set_volume(volume);
    ESP_LOGI(TAG, "loopback: speaker vol %d, tone -12 dBFS; values = mic L/R tone level dBFS", volume);

    for (size_t g = 0; g < sizeof(gains) / sizeof(gains[0]); g++) {
        muse_audio_set_mic_gain(gains[g]);
        char line[256];
        int len = snprintf(line, sizeof(line), "gain %2d:", gains[g]);
        int peak = 0;
        /* Silence first for the noise floor, then each tone. */
        for (int t = -1; t < (int)(sizeof(freqs) / sizeof(freqs[0])); t++) {
            float f = t < 0 ? 0 : freqs[t];
            float phase = 0;
            size_t got = 0;
            for (int n = 0; n < TONE + SKIP; n += MUSE_AUDIO_CHUNK) {
                for (int i = 0; i < MUSE_AUDIO_CHUNK; i++) {
                    int16_t v = f ? (int16_t)(amp * sinf(phase)) : 0;
                    phase += 2.0f * (float)M_PI * f / MUSE_AUDIO_RATE;
                    s_out_stereo[2 * i] = s_out_stereo[2 * i + 1] = v;
                }
                esp_codec_dev_write(s_spk, s_out_stereo, sizeof(s_out_stereo));
                read_input(MUSE_AUDIO_CHUNK);
                /* Skip the first SKIP*2 frames: DMA latency plus the previous tone's tail. */
                if (n >= 2 * SKIP && got + MUSE_AUDIO_CHUNK <= MEAS) {
                    memcpy(cap + got * CHANNELS, s_in_stereo, sizeof(s_in_stereo));
                    got += MUSE_AUDIO_CHUNK;
                }
            }
            for (size_t i = 0; i < got * CHANNELS; i++) {
                peak = abs(cap[i]) > peak ? abs(cap[i]) : peak;
            }
            if (t < 0) {
                double sl = 0, sr = 0;
                for (size_t i = 0; i < got; i++) {
                    sl += (double)cap[2 * i] * cap[2 * i];
                    sr += (double)cap[2 * i + 1] * cap[2 * i + 1];
                }
                len += snprintf(line + len, sizeof(line) - len, " floor %.0f/%.0f |", to_db(sl / got), to_db(sr / got));
                peak = 0;
            } else {
                len += snprintf(line + len, sizeof(line) - len, " %.0f:%.0f/%.0f", f,
                                tone_db(cap, 0, got, f), tone_db(cap, 1, got, f));
            }
        }
        ESP_LOGI(TAG, "%s | peak %.1f dBFS", line, 20.0 * log10((peak + 1) / 32768.0));
    }
    free(cap);
    muse_audio_set_mic_gain(muse_settings_mic_gain());
    muse_audio_set_volume(muse_settings_volume());
}

/* 1123s (2026-11-27): the capture chain is restored to its
 * original form — channel mix and the shared 80 Hz high-pass,
 * nothing else. The voice DSP added 2026-11-16/17 (shelf, AGC,
 * limiter, expander) and the WebRTC NS added 2026-11-20 were
 * removed at the owner's call so he can A/B recognition
 * against the unprocessed baseline. */
esp_err_t muse_audio_read(int16_t *mono, size_t frames)
{
    while (frames) {
        size_t n = frames > MUSE_AUDIO_CHUNK ? MUSE_AUDIO_CHUNK : frames;
        /* A mic without a codec: its gain applies in float, ahead of the
         * high-pass, so a DC offset can't saturate the samples first. */
        bool direct = muse_board->mic_init || (!s_mic && muse_board->mic_read);
        if (direct) {
            if (muse_board->mic_read(mono, n) != ESP_OK) return ESP_FAIL;
        } else if (read_input(n) != ESP_OK) {
            return ESP_FAIL;
        }
        for (size_t i = 0; i < n; i++) {
            float x = direct ? (float)mono[i] * s_mic_scale
                     : muse_board->mic_slot < 0 ? 0.5f * ((float)s_in_stereo[2 * i] + (float)s_in_stereo[2 * i + 1])
                                                : (float)s_in_stereo[2 * i + muse_board->mic_slot];
            float y = s_hpf_a * (s_hpf_y1 + x - s_hpf_x1);
            s_hpf_x1 = x;
            s_hpf_y1 = y;
            mono[i] = (int16_t)(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
        }
        mono += n;
        frames -= n;
    }
    return ESP_OK;
}

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
/*
 * Raw dual-channel capture for the mic bench (enhancement round
 * 2026-11-20): reads the codec straight through read_input — no
 * channel selection, no high-pass, no DSP, no NS — into a PSRAM
 * buffer, then dumps the interleaved stereo as base64 between
 * @micraw markers. This is the evidence source for dual-mic work:
 * what the two capsules actually hear, before any processing
 * decision. The mic has exactly one reader — the voice task, whose
 * idle loop reads continuously — so this runs only from that task,
 * via muse_voice_request_raw_capture, never from the console task
 * (review point, 2026-11-20).
 */
#include "mbedtls/base64.h"

void muse_audio_raw_capture(int seconds)
{
    if (seconds < 1) seconds = 1;
    if (seconds > 10) seconds = 10;
    if (!s_open) {
        printf("@micraw.error codecs closed\n");
        fflush(stdout);
        return;
    }
    /* One second at a time: record a second into PSRAM, dump it,
     * then record the next. A whole-take buffer does not fit — in
     * the voice task's working state only ~150 KB of PSRAM is free —
     * and the dump is far slower than real time anyway, so the take
     * has dump-length gaps at the second boundaries. The offline
     * analysis is per-second Welch statistics (band coherence and
     * level differences), which gaps between seconds do not bias;
     * nothing here claims a continuous timeline. */
    int16_t *buf = heap_caps_malloc(MUSE_AUDIO_RATE * CHANNELS * sizeof(int16_t), MUSE_BIG_CAPS);
    if (!buf) {
        printf("@micraw.error no memory\n");
        fflush(stdout);
        return;
    }
    printf("@micraw.begin {\"seconds\":%d,\"rate\":%d,\"ch\":2,\"order\":\"LR\"}\n",
           seconds, MUSE_AUDIO_RATE);
    fflush(stdout);
    for (int sec = 0; sec < seconds; sec++) {
        size_t got = 0;
        while (got < MUSE_AUDIO_RATE) {
            size_t n = MUSE_AUDIO_RATE - got > MUSE_AUDIO_CHUNK ? MUSE_AUDIO_CHUNK : MUSE_AUDIO_RATE - got;
            if (read_input(n) != ESP_OK) {
                printf("@micraw.error read failed\n");
                fflush(stdout);
                free(buf);
                return;
            }
            memcpy(buf + got * CHANNELS, s_in_stereo, n * CHANNELS * sizeof(int16_t));
            got += n;
        }
        const uint8_t *raw = (const uint8_t *)buf;
        size_t bytes = (size_t)MUSE_AUDIO_RATE * CHANNELS * sizeof(int16_t);
        for (size_t off = 0; off < bytes; off += 384) {
            size_t n = bytes - off > 384 ? 384 : bytes - off;
            char b64[516];
            size_t olen = 0;
            if (mbedtls_base64_encode((unsigned char *)b64, sizeof(b64), &olen, raw + off, n) != 0) {
                printf("@micraw.error encode\n");
                fflush(stdout);
                free(buf);
                return;
            }
            b64[olen] = '\0';
            printf("@micraw.data %s\n", b64);
            fflush(stdout);
        }
    }
    printf("@micraw.end\n");
    fflush(stdout);
    free(buf);
}
#endif   /* CONFIG_MUSE_BOARD_WAVESHARE_S3_175C */

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
/* Playback makeup chain, this board only: a fixed digital gain
 * through its own tanh soft limiter. The constants live here, NOT
 * in the mic DSP block: the mic chain keeps its own knee
 * (MIC_LIMIT_KNEE), and the two retunes must never move each other.
 *
 * The gain is +12 dB in two steps: +6 dB from the night round
 * (2026-11-16, loopback-measured +5 dB) and another +6 dB now, at
 * Hugh's word ("raise it twofold and try"). The codec volume curve
 * already runs the ES8311 DAC at its top, so all of this is
 * digital: what it buys is speech RMS, and what it costs is peak
 * bend in the limiter. On the shipped TTS sample (offline replica,
 * dev/pb-sim.py): RMS -13.7 -> -8.7 dBFS (+5.0 of the +6 dB asked;
 * the limiter eats the rest off the peaks), crest 13.7 -> 8.7 dB,
 * limiter engagement 0.8% -> 5.2% of samples. The knee moved
 * 0.79 -> 0.89 with the gain: at x4 the old knee engaged 7.4% of
 * samples, the higher one engages fewer and leaves short
 * transients alone, bending only the sustained loud parts.
 * Sustained loud tones distort audibly either way — that is the
 * bounded cost of the ask. The settings slider stays the master
 * gate: this multiplies whatever it lets through, never bypasses
 * it. Device before/after: the round record's loopback table. */
#define PB_GAIN 4.0f
#define PB_LIMIT_KNEE 0.89f

static float pb_limit(float y)
{
    const float knee = PB_LIMIT_KNEE * 32768.0f;
    float a = fabsf(y);
    if (a <= knee) {
        return y;
    }
    float mag = knee + (32768.0f - knee) * tanhf((a - knee) / (32768.0f - knee));
    return y < 0.0f ? -mag : mag;
}
#endif   /* CONFIG_MUSE_BOARD_WAVESHARE_S3_175C */

esp_err_t muse_audio_write(const int16_t *mono, size_t frames)
{
    if (muse_board->mic_init) {
        (void)mono;
        vTaskDelay(pdMS_TO_TICKS((frames * 1000 + MUSE_AUDIO_RATE - 1) / MUSE_AUDIO_RATE));
        return ESP_OK;
    }
    /* Speaker off still plays silence at the same pace, so captions timed to
     * the audio scroll as if it were heard. Text mode is silent the same way:
     * replies are shown, never played. */
    bool mute = !muse_settings_speaker_on() || muse_settings_gadget_mode() == MUSE_GADGET_MODE_TEXT;
    while (frames) {
        size_t n = frames > MUSE_AUDIO_CHUNK ? MUSE_AUDIO_CHUNK : frames;
        for (size_t i = 0; i < n; i++) {
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
            /* Playback makeup gain, this board only (see the PB
             * block above muse_audio_write for the numbers). */
            int16_t v = mute ? 0 : (int16_t)pb_limit((float)mono[i] * PB_GAIN);
            s_out_stereo[2 * i] = v;
            s_out_stereo[2 * i + 1] = v;
#else
            s_out_stereo[2 * i] = mute ? 0 : mono[i];
            s_out_stereo[2 * i + 1] = mute ? 0 : mono[i];
#endif
        }
        if (esp_codec_dev_write(s_spk, s_out_stereo, n * CHANNELS * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            return ESP_FAIL;
        }
        mono += n;
        frames -= n;
    }
    return ESP_OK;
}

float muse_audio_dbfs(const int16_t *mono, size_t frames)
{
    if (!frames) {
        return -100.0f;
    }
    double acc = 0;
    for (size_t i = 0; i < frames; i++) {
        acc += (double)mono[i] * mono[i];
    }
    float db = to_db(acc / frames);
    return db < -100.0f ? -100.0f : db;
}

float muse_audio_level(const int16_t *mono, size_t frames)
{
    /* Map roughly -54..-12 dBFS onto 0..1. */
    float l = (muse_audio_dbfs(mono, frames) + 54.0f) / 42.0f;
    return l < 0 ? 0 : (l > 1 ? 1 : l);
}

void muse_audio_chirp(int rising)
{
    enum { MS = 90, N = MUSE_AUDIO_RATE * MS / 1000 };
    EXT_RAM_BSS_ATTR static int16_t buf[N];   /* PSRAM: see s_in_stereo above */
    float f0 = rising ? 620.0f : 980.0f;
    float f1 = rising ? 1180.0f : 560.0f;
    float phase = 0;
    for (int i = 0; i < N; i++) {
        float x = (float)i / N;
        float f = f0 + (f1 - f0) * x;
        phase += 2.0f * (float)M_PI * f / MUSE_AUDIO_RATE;
        float env = (x < 0.1f ? x / 0.1f : 1.0f) * (1.0f - x) * (1.0f - x);
        /* A touch of the 3rd harmonic for a soft 8-bit flavour. */
        float s = sinf(phase) + 0.3f * sinf(3.0f * phase);
        buf[i] = (int16_t)(s * env * 7000.0f);
    }
    muse_audio_write(buf, N);
}
