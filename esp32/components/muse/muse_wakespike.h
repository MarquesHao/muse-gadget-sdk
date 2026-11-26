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

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Wake-word spike (bench only, CONFIG_MUSE_WAKE_SPIKE; never in a
 * release build): can ESP-SR MultiNet English recognise "muse" /
 * "hey muse" inside this firmware's memory budget, and how well?
 * The detector runs only while the gate Hugh specified is open —
 * USB power present, and the gadget either in the charging standby
 * or awake and idle (never while asleep: a dark screen stays deaf).
 * Audio reaches the detector only as PCM the bench streams in over
 * the console (">wake.begin=<bytes>" then raw bytes): no microphone
 * tap, no cloud, no wake settings linkage. Handles the "wake.*"
 * console lines (the part after "wake."); true when consumed.
 */
bool muse_wakespike_command(const char *line);

/*
 * Bench autostart: called once from muse_input_start (spike builds
 * only). Creates the detector in the spike task at input start —
 * the only deterministic memory window (see muse_wakespike.c).
 */
void muse_wakespike_autostart(void);

#ifdef __cplusplus
}
#endif
