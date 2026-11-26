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

#include "esp_err.h"

/* The bus handle's typedef, spelled out instead of including
 * driver/i2c_master.h: host harnesses stage this header without the
 * IDF driver headers. It is the same type the IDF header defines,
 * so the two spellings coexist where both are included. */
typedef struct i2c_master_bus_t *i2c_master_bus_handle_t;

/*
 * Posture from the board's IMU, for the charging-and-upright standby
 * (muse_standby_core). Only the Waveshare 1.75C has the chip — a
 * QMI8658, per Waveshare's schematic and their 04_Immersive_block
 * example — and its board file calls muse_imu_init() with the shared
 * I2C bus. Everywhere else (and if the chip doesn't answer) the
 * queries below answer "no IMU": upright is false, so standby simply
 * never engages and the gadget sleeps as it always did.
 */

/* Boards with an IMU call this once from their init. */
esp_err_t muse_imu_init(i2c_master_bus_handle_t bus);

/* Whether the gadget is standing upright on its base, latched with
 * angle hysteresis: gravity within 25 degrees of straight down the
 * face latches it on, past 40 degrees latches it off, and in between
 * the previous answer stands. A gadget being moved (the acceleration
 * is not ~1 g) is never upright. Samples the sensor at most every
 * 200 ms; call from one task. */
bool muse_imu_upright(void);

/* The latest acceleration sample in g (x toward the bottom of the
 * face, y toward its right, z into the face), for the bench
 * (">imu"). False when there is no IMU or no sample yet. */
bool muse_imu_accel(float *x, float *y, float *z);

/* The current tilt in degrees: the angle between gravity and
 * straight down the face (0 = perfectly upright, 90 = lying flat
 * face-up), from the latest sample. For the standby decision log
 * (Hugh, 2026-11-24: the entry chain gets numbers, not guesses).
 * False when there is no IMU or no sample yet. */
bool muse_imu_tilt_deg(float *deg);

/* Bench only (">imu.tilt=<deg>", ">imu.tilt=off"): feed the posture
 * latch a synthetic still sample at this tilt instead of the
 * sensor's, so the bench can sweep the entry cone hands-free (the
 * bench has no hands to stand the gadget at 26 degrees). The latch
 * and the decider still run for real on the synthetic sample;
 * muse_imu_accel reports it too, so ">imu" shows what the latch
 * sees. A negative value (or "off") hands the sensor back. */
void muse_imu_bench_tilt(float deg);
