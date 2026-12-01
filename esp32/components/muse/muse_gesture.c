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

#include "muse_gesture.h"

static int gesture_abs(int v)
{
    return v < 0 ? -v : v;
}

void muse_gesture_reset(muse_gesture_t *g)
{
    g->x0 = 0;
    g->y0 = 0;
    g->axis = MUSE_AXIS_NONE;
    g->down = false;
}

void muse_gesture_press(muse_gesture_t *g, int x, int y)
{
    g->x0 = x;
    g->y0 = y;
    g->axis = MUSE_AXIS_NONE;
    g->down = true;
}

muse_axis_t muse_gesture_move(muse_gesture_t *g, int x, int y)
{
    if (!g->down || g->axis != MUSE_AXIS_NONE) {
        return g->axis;   /* not tracking, or locked: the lock is final */
    }
    int adx = gesture_abs(x - g->x0);
    int ady = gesture_abs(y - g->y0);
    int lead = adx > ady ? adx : ady;
    if (lead < MUSE_GESTURE_LOCK_PX) {
        return MUSE_AXIS_NONE;
    }
    if (adx * 2 >= ady * 3) {
        g->axis = MUSE_AXIS_HOR;
    } else if (ady * 2 >= adx * 3) {
        g->axis = MUSE_AXIS_VER;
    } else if (lead >= MUSE_GESTURE_FORCE_PX) {
        /* A stubborn diagonal: the larger axis wins, a tie goes
         * vertical (see the header for why). */
        g->axis = adx > ady ? MUSE_AXIS_HOR : MUSE_AXIS_VER;
    }
    return g->axis;
}

void muse_gesture_release(muse_gesture_t *g)
{
    g->axis = MUSE_AXIS_NONE;
    g->down = false;
}
