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
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Charging-and-upright standby (Hugh, 2026-11-22): when the idle
 * timeout arrives but the gadget is plugged in and standing upright,
 * the screen stays on — the sleeping face at the standby brightness — instead
 * of going dark. This core decides; the input task feeds it and the
 * UI reads the published state (muse_state_standby). No IDF in here:
 * the host harness drives it with scripted ticks.
 *
 * The candidate (all of plugged, upright, due, and none of active,
 * asleep) must hold for ENTER_MS before standby engages, so a gadget
 * that only briefly lines up still sleeps on time. While the
 * candidate holds but has not engaged, the state is HOLD: the caller
 * defers the normal auto-sleep, because sleeping first would make the
 * wait pointless. The moment the candidate breaks, the state falls
 * back to OFF and the caller sleeps as usual.
 *
 * One break is forgiven, briefly: if everything but upright lines up
 * at the sleep moment — the gadget is plugged in and due, but the
 * posture latch has not settled yet, because it was only just set
 * down — the state is HOLD for DUE_GRACE_MS while the latch settles.
 * Without it, the sleep fires on the first due tick and the gadget
 * that was stood up a second too late is dark for good (it cannot
 * wake itself once asleep unless the caller feeds a wake candidate;
 * check_sleep does that only for a gadget that auto-slept). If
 * upright never latches inside the grace, OFF and the sleep proceeds,
 * a few seconds late at most.
 *
 * Leaving is quicker than entering, and mostly immediate: unplugged,
 * an interaction (the poke behind `due` going false), an active state
 * (a call, a recording, a turn) or a manual sleep all end standby on
 * the same tick. Losing upright gets EXIT_TILT_MS of grace first —
 * a desk wobble or a nudge must not flicker the screen — on top of
 * the posture latch's own angle hysteresis in muse_imu.
 *
 * A forced standby is the odd one out: the Sleep page's "Standby
 * now" button (Hugh, 2026-11-23) engages it at once through
 * muse_standby_force(), with the plug and posture gates ignored —
 * it is a preview, for a gadget whose desk tilt keeps the natural
 * candidate from ever lining up. While forced, unplugging and
 * losing upright do NOT end it (the gadget may be lying flat on a
 * desk, unplugged, on purpose); only an interaction, an active
 * state or a sleep does. The caller feeds `due` as "no interaction
 * yet" for a forced standby: it records the poke count at entry
 * and holds due true until the count moves.
 */

#define MUSE_STANDBY_ENTER_MS 3000
#define MUSE_STANDBY_EXIT_TILT_MS 1500
#define MUSE_STANDBY_DUE_GRACE_MS 6000

typedef struct {
    bool plugged;   /* USB power present (a full battery stops
                     * "charging" but is still plugged in: that counts) */
    bool upright;   /* the posture latch (muse_imu_upright) */
    bool due;       /* the auto-sleep moment: awake, IDLE, idle past
                     * the sleep timeout */
    bool active;    /* a call, a meeting recording or its end-confirm:
                     * never standby, never held for it */
    bool asleep;    /* screen sleep won anyway (a manual sleep) */
} muse_standby_in_t;

typedef enum {
    MUSE_STANDBY_OFF = 0,   /* normal rules: auto-sleep may fire */
    MUSE_STANDBY_HOLD,      /* candidate arming: defer auto-sleep */
    MUSE_STANDBY_ON,        /* standby: screen stays on, sleeping face */
} muse_standby_state_t;

typedef struct {
    bool on;
    bool forced;           /* engaged by muse_standby_force: the plug
                            * and posture gates do not end it */
    uint32_t arm_since;    /* when the candidate started holding */
    bool arm_valid;
    uint32_t tilt_since;   /* when upright was lost while on */
    bool tilt_valid;
    uint32_t grace_since;  /* when due arrived with upright unsettled */
    bool grace_valid;
} muse_standby_t;

void muse_standby_reset(muse_standby_t *s);

/* Engage standby at once, forced (the "Standby now" preview): the
 * next tick reports ON whatever the plug and posture inputs say,
 * and only an interaction (`due` dropping), an active state or a
 * sleep ends it. The settings gate is the caller's business: this
 * core engages whoever asks. */
void muse_standby_force(muse_standby_t *s);

/* One decision per call; now_ms is a monotonic millisecond clock
 * (wraps are fine: all spans are unsigned differences). */
muse_standby_state_t muse_standby_tick(muse_standby_t *s, const muse_standby_in_t *in, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
