/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Wake-word spike 2 (bench only, CONFIG_MUSE_WAKE_SPIKE2; never in a
 * release build): can the self-trained microWakeWord "hey muse"
 * model (r2a, 62,304 B streaming TFLite) run inside this firmware's
 * memory budget next to the frame library, and does the on-device
 * pipeline (vendored TFLM microfrontend + TFLite Micro) reproduce
 * the offline eval_c verdicts? The detector runs only while the
 * gate Hugh specified is open — USB power present, and the gadget
 * either in the charging standby or awake and idle (never while
 * asleep: a dark screen stays deaf). Audio reaches the detector
 * only as PCM the bench streams in over the console
 * (">wake2.begin=<bytes>" then raw bytes): no microphone tap, no
 * cloud, no wake settings linkage. Handles the "wake2.*" console
 * lines (the part after "wake2."); true when consumed.
 */
bool muse_wakespike2_command(const char *line);

/*
 * Bench autostart: called once from muse_input_start (spike 2
 * builds only). Creates the detector task, which initialises the
 * frontend and interpreter before its first gate poll.
 */
void muse_wakespike2_autostart(void);

#ifdef __cplusplus
}
#endif
