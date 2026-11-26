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
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Seamless wake (Hugh, 2026-11-25; CONFIG_MUSE_WAKE, this board's
 * release profiles): the self-trained microWakeWord "嗨 Muse"
 * (hey muse) model, r2a, listens on the real microphone while the
 * gate in muse_wake_core.h is open — wake switch on, external
 * power, and the gadget in the charging standby or awake and idle.
 * The detector never touches the microphone itself: the voice task
 * is the mic's only reader and offers each idle chunk here; a
 * detection only raises a flag, which the voice task consumes to
 * run the wake turn (direct, or judged first — the Settings wake
 * mode). Nothing in here starts a turn, plays a sound or changes
 * the screen.
 */

/* Builds the pipeline in the boot window when the owner's
 * switch is already on (called once from muse_app_run, after the
 * settings load and before the UI — and with it the frame
 * library — starts: PSRAM is still whole there). The steady
 * state cannot promise the arena one contiguous block (1123o
 * rounds one and two), so a gadget that boots with the switch
 * on holds the pipeline from birth; one that boots with it off
 * holds nothing, and a switch flipped on mid-run is built lazily
 * by the task — or honestly reported as needing a restart when
 * the memory is not there (muse_wake_reserve_state). */
void muse_wake_boot_reserve(void);

/* Where the pipeline's memory came from, for the Settings page
 * and the bench: 0 = the switch is off (nothing held), 1 = held
 * from the boot window, 2 = built at runtime (or building),
 * 3 = wanted but the runtime build failed — a restart applies
 * the switch. State 3 is the honest face of a mid-run enable
 * the fragmented steady state could not fit: the detector is
 * NOT listening then, and the gate stays shut. */
int muse_wake_reserve_state(void);

/* Creates the detector task (called once from muse_input_start).
 * The pipeline itself is built by muse_wake_boot_reserve when
 * the switch was on at boot, or lazily by the task when the
 * switch comes on later; a failed build is retried by the task
 * on a backoff. */
void muse_wake_autostart(void);

/* Voice task, per idle-captured chunk: hands the samples to the
 * detector. A single volatile read when the gate is shut, so the
 * idle loop pays nothing for a feature that is off. */
void muse_wake_offer(const int16_t *pcm, size_t frames);

/* Voice task: true exactly once per detection (a real one, or the
 * bench's ">wake.simulate", which raises the same flag). */
bool muse_wake_take_trigger(void);

/* Handles the "wake.*" console lines (the part after "wake.");
 * true when consumed. */
bool muse_wake_command(const char *line);

#ifdef __cplusplus
}
#endif
