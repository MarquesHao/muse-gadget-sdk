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
 * QMI8658 posture for the 1.75C, through Waveshare's own qmi8658
 * component, set up the way their 04_Immersive_block example sets it
 * up (address high, +/-8 g, 500 Hz, m/s^2 out). The axis convention
 * comes from that example too: its shapes fall with accelY toward
 * the face's right and accelX toward its bottom, so a gadget standing
 * upright reads accelX at +1 g with the other axes near zero — which
 * is what "upright" tests here.
 */

#include "muse_imu.h"

#include <math.h>
#include <stdlib.h>

#include "driver/i2c_master.h"

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "muse_imu";

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C

#undef M_PI   /* qmi8658.h defines its own, unconditionally */
#include "qmi8658.h"

#define SAMPLE_MS 200
/* Cosines of the latch angles: enter at 32 degrees, leave at 40.
 * The entry cone was 25 degrees until 1123m, and that was the
 * "sometimes it engages, sometimes not" bug (Hugh, 2026-11-24):
 * the gadget's natural resting tilt on a desk measures 24 degrees
 * (ten bench samples, 23.9-24.5), so the old cone left under a
 * degree of margin — set the gadget down a couple of degrees
 * steeper and the latch never set, the candidate never formed
 * and the plain sleep took the screen instead. The bench tilt
 * sweep put the old boundary exactly at the cone (25 in, 27 and
 * 30 out, latch unset in the sdiag line). 32 restores a real
 * margin over the measured posture and keeps an 8 degree
 * hysteresis band up to the exit angle. */
#define UPRIGHT_COS 0.8480f   /* cos(32 deg) */
#define TILTED_COS 0.7660f    /* cos(40 deg) */
/* standing still reads 1 g; being carried does not */
#define STILL_MIN_G 0.70f
#define STILL_MAX_G 1.35f
/* A bad sample (a knock's magnitude spike, a moment past the exit
 * angle) never clears the latch on its own: the bad condition has
 * to persist this long — a real tip-over — before the latch drops
 * (Hugh, 2026-11-23: a light desk knock must not end standby). */
#define LATCH_HOLD_MS 2000

static qmi8658_dev_t *s_dev;
static int64_t s_last_sample_us;
static bool s_upright;
static float s_g[3];
static bool s_have_sample;
static int64_t s_bad_since_us;   /* first sample of the current bad streak */
static float s_bench_tilt = -1.0f;   /* >= 0: synthetic still sample at this tilt (deg) */

esp_err_t muse_imu_init(i2c_master_bus_handle_t bus)
{
    s_dev = calloc(1, sizeof(qmi8658_dev_t));
    if (!s_dev) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = qmi8658_init(s_dev, bus, QMI8658_ADDRESS_HIGH);
    if (err == ESP_OK) {
        err = qmi8658_set_accel_range(s_dev, QMI8658_ACCEL_RANGE_8G);
    }
    if (err == ESP_OK) {
        err = qmi8658_set_accel_odr(s_dev, QMI8658_ACCEL_ODR_500HZ);
    }
    if (err == ESP_OK) {
        qmi8658_set_accel_unit_mps2(s_dev, true);   /* void in this component */
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 not usable (%s): no posture", esp_err_to_name(err));
        free(s_dev);
        s_dev = NULL;
        return err;
    }
    ESP_LOGI(TAG, "QMI8658 ready (posture for the upright standby)");
    return ESP_OK;
}

/* Take a fresh sample if the last one is old; updates the latch. */
static void sample(void)
{
    int64_t now = esp_timer_get_time();
    if (s_last_sample_us && now - s_last_sample_us < SAMPLE_MS * 1000LL) {
        return;
    }
    s_last_sample_us = now;

    if (s_bench_tilt >= 0.0f) {
        /* The bench's synthetic sample: perfectly still, tilted
         * this far from straight down the face. The latch below
         * cannot tell it from the sensor's. */
        float rad = s_bench_tilt * 0.0174532925f;   /* deg -> rad */
        s_g[0] = cosf(rad);
        s_g[1] = 0.0f;
        s_g[2] = sinf(rad);
        s_have_sample = true;
    } else {
        bool ready = false;
        qmi8658_data_t data;
        if (qmi8658_is_data_ready(s_dev, &ready) != ESP_OK || !ready
            || qmi8658_read_sensor_data(s_dev, &data) != ESP_OK) {
            return;   /* keep the previous sample and latch */
        }
        s_g[0] = data.accelX / 9.807f;
        s_g[1] = data.accelY / 9.807f;
        s_g[2] = data.accelZ / 9.807f;
        s_have_sample = true;
    }

    float mag = sqrtf(s_g[0] * s_g[0] + s_g[1] * s_g[1] + s_g[2] * s_g[2]);
    float cos_down = s_g[0] / mag;
    bool bad = mag < STILL_MIN_G || mag > STILL_MAX_G || cos_down <= TILTED_COS;
    if (bad) {
        /* Desensitised exit: a transient knock or wobble starts the
         * clock but cannot clear the latch; only a bad condition
         * that persists LATCH_HOLD_MS (a real tip-over, a pickup
         * that keeps moving) drops it. A bad sample never sets the
         * latch either. */
        if (!s_bad_since_us) {
            s_bad_since_us = now;
        }
        if (s_upright && now - s_bad_since_us >= LATCH_HOLD_MS * 1000LL) {
            s_upright = false;
        }
        return;
    }
    s_bad_since_us = 0;
    if (cos_down >= UPRIGHT_COS) {
        s_upright = true;
    }
    /* between the angles the latch keeps its state (hysteresis) */
}

bool muse_imu_upright(void)
{
    if (!s_dev) {
        return false;
    }
    sample();
    return s_upright;
}

bool muse_imu_accel(float *x, float *y, float *z)
{
    if (!s_dev) {
        return false;
    }
    sample();
    if (!s_have_sample) {
        return false;
    }
    *x = s_g[0];
    *y = s_g[1];
    *z = s_g[2];
    return true;
}

bool muse_imu_tilt_deg(float *deg)
{
    if (!s_dev) {
        return false;
    }
    sample();
    if (!s_have_sample) {
        return false;
    }
    float mag = sqrtf(s_g[0] * s_g[0] + s_g[1] * s_g[1] + s_g[2] * s_g[2]);
    if (mag < 0.01f) {
        return false;
    }
    float cos_down = s_g[0] / mag;
    if (cos_down > 1.0f) {
        cos_down = 1.0f;
    } else if (cos_down < -1.0f) {
        cos_down = -1.0f;
    }
    *deg = acosf(cos_down) * 57.2957795f;   /* rad -> deg */
    return true;
}

void muse_imu_bench_tilt(float deg)
{
    s_bench_tilt = deg;
    s_last_sample_us = 0;   /* the next query samples the new source */
}

#else   /* no IMU on this board */

esp_err_t muse_imu_init(i2c_master_bus_handle_t bus)
{
    (void)bus;
    return ESP_ERR_NOT_SUPPORTED;
}

bool muse_imu_upright(void)
{
    return false;
}

bool muse_imu_accel(float *x, float *y, float *z)
{
    (void)x;
    (void)y;
    (void)z;
    return false;
}

bool muse_imu_tilt_deg(float *deg)
{
    (void)deg;
    return false;
}

void muse_imu_bench_tilt(float deg)
{
    (void)deg;
}

#endif
