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
#include <stddef.h>
#include <stdint.h>

/*
 * Shared state between the voice pipeline (writer) and the UI (reader).
 * Scalars are plain word-sized stores; the caption is guarded by a spinlock.
 */

typedef enum {
    MUSE_MODE_BOOT = 0,
    MUSE_MODE_IDLE,
    MUSE_MODE_LISTENING,
    MUSE_MODE_THINKING,
    MUSE_MODE_SPEAKING,
    MUSE_MODE_ERROR,
    MUSE_MODE_OFF,       /* powering down */
    MUSE_MODE_COUNT,
} muse_mode_t;

typedef struct {
    int battery_pct;   /* -1 when no battery is connected */
    int battery_mv;    /* 0 when the board can't measure it */
    bool charging;
    bool usb;
} muse_power_t;

void muse_state_init(void);

void muse_state_set_mode(muse_mode_t mode);
muse_mode_t muse_state_mode(float *secs_in_mode);

/* Live audio level (mic while listening, playback while speaking), 0..1. */
void muse_state_set_level(float level);
float muse_state_level(void);

/* Progress of the current phase (recording length or playback), 0..1. */
void muse_state_set_progress(float progress);
float muse_state_progress(void);

/* Room for a page of reply text; longer captions are cut short. */
#define MUSE_CAPTION_MAX 400

void muse_state_set_caption(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Copies the caption if it changed since *version; returns true on change. */
bool muse_state_caption(char *out, size_t out_len, uint32_t *version);

/* A transient hint caption: cleared once MUSE_HINT_MS passes. Plain
 * captions (replies, status) never expire; a hint set replaces any
 * caption, and any later plain caption cancels the pending expiry. */
#define MUSE_HINT_MS 5000
void muse_state_set_hint(const char *text);
/* Whether the caption is a hint that hasn't expired yet. */
bool muse_state_hint_pending(void);
/* Dismiss a pending hint now instead of at its expiry — the context it
 * belonged to is gone (a gadget-mode switch above all). Plain captions
 * are not hints and are left exactly as they are. */
void muse_state_expire_hint(void);

/* How much reply text the screen shows at once, set by the UI: lines of up to
 * `cols` characters. The replies are wrapped and paged to fit. A screen that
 * draws CJK larger than its other caption text sets a page for replies with CJK
 * in them too, and one with its accented letters' font (muse_text_has_latin)
 * for replies with those; without one they get the usual page. */
void muse_state_set_page(int cols, int lines);
void muse_state_set_cjk_page(int cols, int lines);
void muse_state_set_latin_page(int cols, int lines);
/* The page for `text`. */
void muse_state_page(const char *text, int *cols, int *lines);

void muse_state_set_power(const muse_power_t *power);
muse_power_t muse_state_power(void);
/* A battery and no USB power (charger or computer). Power saving asleep (the
 * voice task resting, the display paused, the Wi-Fi nap) is only for then;
 * a change nudges (muse_state_wait_awake). */
bool muse_state_on_battery(void);
/* Bench tests over USB (">nap"): count as on battery until turned off. */
void muse_state_set_as_if_battery(bool on);

/* Any user interaction: keeps Muse awake. */
void muse_state_poke(void);
float muse_state_idle_secs(void);
/* How many pokes so far: a cheap interaction epoch. A watcher that
 * records the count and later sees it move knows the gadget was
 * touched (the forced standby's exit test). */
uint32_t muse_state_poke_count(void);

/* Screen sleep (display dark, rendering paused). Waking also pokes. */
void muse_state_set_asleep(bool asleep);
bool muse_state_asleep(void);
/* For a task with nothing to do asleep: returns once awake, nudged
 * (muse_state_nudge, which doesn't wake the screen) or timeout_ms passes. */
void muse_state_wait_awake(uint32_t timeout_ms);
void muse_state_nudge(void);

/* Touch/pet reaction. */
void muse_state_make_happy(void);
float muse_state_happiness(void);

/* Meeting mode is recording to local storage (project V1.1): the UI shows
 * the resting pose with a recording marker while this is set. Written by
 * the voice task, read by the UI. */
void muse_state_set_recording(bool on);
bool muse_state_recording(void);

/* Charging-and-upright standby (Hugh, 2026-11-22): at the idle timeout
 * the screen stays on with the sleeping face at the standby brightness
 * instead of going dark, because the gadget is plugged in and standing
 * upright. Decided by the input task (muse_standby_core), read by the
 * UI. Never true together with asleep: the two are opposite answers
 * to the same timeout. */
void muse_state_set_standby(bool on);
bool muse_state_standby(void);
/* The Sleep page's "Standby now" button: ask the input task to
 * force standby on at once (a preview that skips the plug and
 * posture gates). One-shot: take returns it once and clears it.
 * The input task still refuses while the standby setting is off. */
void muse_state_request_standby_now(void);
bool muse_state_take_standby_now(void);

/* Meeting-mode entry flow (Hugh's flow, 2026-11-22): entering meeting
 * mode no longer starts recording on its own. The voice task publishes
 * which prompt the dialog band should show; the UI (the band's button)
 * and the bench console post requests back. Starting also accepts the
 * top key, handled inside the voice task itself.
 *   NONE      not in meeting mode (or the flow is not up yet)
 *   ASK       band asks whether to start, button reads "start"
 *   RECORDING session running, button reads "end meeting"
 *   CONFIRM   end asked from the screen; only the top key confirms,
 *             the button now reads "cancel" and a timeout falls back
 *             to RECORDING */
enum {
    MUSE_MEET_UI_NONE = 0,
    MUSE_MEET_UI_ASK,
    MUSE_MEET_UI_RECORDING,
    MUSE_MEET_UI_CONFIRM,
};
void muse_state_meeting_set_ui(int state);
int muse_state_meeting_ui(void);

enum {
    MUSE_MEET_REQ_NONE = 0,
    MUSE_MEET_REQ_START,
    MUSE_MEET_REQ_END_ASK,
    MUSE_MEET_REQ_END_CANCEL,
};
void muse_state_meeting_request(int req);
/* Takes (and clears) the pending request; MUSE_MEET_REQ_NONE if none. */
int muse_state_meeting_take_request(void);
