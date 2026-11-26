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

#include "muse_standby_core.h"

void muse_standby_reset(muse_standby_t *s)
{
    s->on = false;
    s->forced = false;
    s->arm_valid = false;
    s->tilt_valid = false;
    s->grace_valid = false;
}

void muse_standby_force(muse_standby_t *s)
{
    muse_standby_reset(s);
    s->on = true;
    s->forced = true;
}

static bool candidate(const muse_standby_in_t *in)
{
    return in->plugged && in->upright && in->due && !in->active && !in->asleep;
}

muse_standby_state_t muse_standby_tick(muse_standby_t *s, const muse_standby_in_t *in, uint32_t now_ms)
{
    if (s->on) {
        /* Immediate exits: the gadget was unplugged, used, taken over
         * by an active state, or put to sleep by hand. `due` going
         * false is how an interaction shows up here: a poke restarts
         * the idle count, and leaving IDLE means a turn started. A
         * forced standby (the "Standby now" preview) skips the plug
         * and posture exits: it was entered on purpose, possibly
         * lying flat and unplugged, and ends only when it is used,
         * taken over, or put to sleep. */
        if (in->asleep || in->active || !in->due || (!s->forced && !in->plugged)) {
            muse_standby_reset(s);
            return MUSE_STANDBY_OFF;
        }
        if (!s->forced && !in->upright) {
            /* Picked up or knocked over — but give a wobble its grace
             * before the screen gives up and sleeps. */
            if (!s->tilt_valid) {
                s->tilt_valid = true;
                s->tilt_since = now_ms;
            }
            if (now_ms - s->tilt_since >= MUSE_STANDBY_EXIT_TILT_MS) {
                muse_standby_reset(s);
                return MUSE_STANDBY_OFF;
            }
        } else {
            s->tilt_valid = false;
        }
        return MUSE_STANDBY_ON;
    }

    if (!candidate(in)) {
        s->arm_valid = false;
        /* Due, plugged in, nothing active — only the posture latch
         * is missing: it may still be settling (the gadget was just
         * set down). Hold the sleep for the grace so the latch gets
         * its chance; after that, sleep as usual. */
        bool settle = in->plugged && !in->upright && in->due && !in->active && !in->asleep;
        if (settle) {
            if (!s->grace_valid) {
                s->grace_valid = true;
                s->grace_since = now_ms;
            }
            if (now_ms - s->grace_since < MUSE_STANDBY_DUE_GRACE_MS) {
                return MUSE_STANDBY_HOLD;
            }
        }
        s->grace_valid = false;
        return MUSE_STANDBY_OFF;
    }
    s->grace_valid = false;
    if (!s->arm_valid) {
        s->arm_valid = true;
        s->arm_since = now_ms;
    }
    if (now_ms - s->arm_since >= MUSE_STANDBY_ENTER_MS) {
        s->on = true;
        s->forced = false;   /* a natural entry is never forced */
        s->arm_valid = false;
        s->tilt_valid = false;
        return MUSE_STANDBY_ON;
    }
    return MUSE_STANDBY_HOLD;
}
