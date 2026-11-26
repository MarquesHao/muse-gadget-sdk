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

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Frame-library face (project P8): plays the action library stored on
 * the meeting "storage" partition (JPEG frame sequences, sprite kits
 * and stills, all 466x466) instead of the procedural pixel face.
 *
 * muse_ui.c calls this once from build_screen(), right after the pixel
 * canvas is created, so the frame image sits above the canvas and below
 * the ring, icons and labels. A player task (started here) mounts the
 * storage partition read-only through muse_meeting, decodes frames into
 * PSRAM double buffers and swaps them in under the display lock.
 *
 * When the build links an embedded boot still (muse_boot_still.h),
 * attach decodes and shows it before returning, and it stays the
 * fallback for anything unavailable — no storage partition, a mount
 * the firmware refuses, a missing or undecodable asset. A build with
 * no still simply leaves the image widget hidden over the UI's black
 * backing canvas in those cases. Runs in the LVGL task
 * (build_screen), like every other widget creation.
 */
void muse_frames_attach(lv_obj_t *face);

/*
 * Whether the embedded boot still decoded and is up (see
 * muse_boot_still.h): the signal the player falls back on — the
 * decode outcome, not merely the still being linked.
 */
bool muse_frames_boot_still_up(void);

/*
 * Ask the player to go quiet for a few seconds: finish the frame it
 * is on, close the JPEG decoder (its scratch lives in internal RAM)
 * and decode nothing until released with muse_frames_hold(false).
 * The chat session holds the player this way while it resolves the
 * VM — that lookup spawns a task with an 8 KB internal-RAM stack and
 * runs HTTPS, and the awake heap's largest free block is usually
 * smaller than the stack. Returns true once the player has
 * acknowledged (or is not running at all); false if it did not
 * acknowledge within 2 s, in which case the caller proceeds anyway.
 * The frame on screen simply stays up while held.
 *
 * muse_chat_session.cpp declares this function again as a weak
 * symbol (it cannot include this header without pulling in LVGL);
 * if the signature ever changes, change both declarations.
 */
bool muse_frames_hold(bool on);

/*
 * A pat on the face. The pat asks the player for a one-shot reaction
 * the next time it is sitting in IDLE: reactions alternate between
 * the level-up celebration sequence and the happy still, both assets
 * the library already carries, through a flag the player's own
 * resolver consumes. A tap can never interrupt a turn, a call or a
 * recording; the UI only raises it from IDLE taps in the first
 * place.
 */
void muse_frames_pet_tap(void);

/*
 * Instant touch feedback: squash the face image to ~96% and let it
 * spring back (~250 ms), so a tap or a talk-key press is answered on
 * the next refresh instead of when the next animation has loaded.
 * The squash rides the image widget's own scale, which the player
 * never touches (it drives the image's own scale and opa), so it
 * composes with frame swaps, dips and fades instead of fighting
 * them. LVGL context only — call it from event handlers and timers,
 * like every other widget call; a no-op when no face widget is up.
 */
void muse_frames_squash(void);

#if defined(CONFIG_MUSE_WAKE_SPIKE) || defined(CONFIG_MUSE_WAKE_SPIKE2)
/* Wake-spike instrumentation: cumulative standby (V_STANDBY) buffer
 * swaps and grid-skip events, so the bench can prove the standby
 * animation kept its cadence while the wake detector was resident.
 * Bench builds only. */
void muse_frames_spike_standby_stats(uint32_t *swaps, uint32_t *skipped);
#endif

#ifdef __cplusplus
}
#endif
