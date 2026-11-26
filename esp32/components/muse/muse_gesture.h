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

/*
 * A touch-intent guesser (Hugh, 2026-11-22): on a 466 px round screen
 * a fingertip is wide and its reported point wanders, so the first
 * pixels of a drag say little about what the user meant. LVGL's own
 * scroll routing commits at a 10 px accumulated majority — no angle
 * margin, no lock window — and a volume drag that started a few
 * pixels off the slider flipped the page to the face instead.
 *
 * This is the guess LVGL doesn't make. Feed it the press point and
 * then the pointer's travel; it stays undecided until the travel is
 * long enough to mean something, then locks an axis:
 *
 *   - under MUSE_GESTURE_LOCK_PX of travel: no opinion;
 *   - past it, an axis wins when it leads the other by 3:2 (a drag
 *     within about 34 degrees of that axis);
 *   - a near-diagonal drag stays undecided until
 *     MUSE_GESTURE_FORCE_PX, where the larger axis wins outright
 *     (a tie goes vertical: a page flip is the accident that strands
 *     the user, a vertical scroll is recoverable);
 *   - once locked, the axis never changes until the release —
 *     the hysteresis is the lock itself.
 *
 * Pure state, no LVGL and no IDF, so the host tests drive it
 * directly. One instance per gesture consumer; instances fed the
 * same press agree, because the rule only looks at the travel from
 * the press point.
 */

typedef enum {
    MUSE_AXIS_NONE = 0,   /* no gesture, or not decided yet */
    MUSE_AXIS_HOR,
    MUSE_AXIS_VER,
} muse_axis_t;

#define MUSE_GESTURE_LOCK_PX 14    /* travel before an axis may win */
#define MUSE_GESTURE_FORCE_PX 26   /* travel where the larger axis wins outright */

typedef struct {
    int x0, y0;            /* where the press landed */
    muse_axis_t axis;      /* the locked axis; NONE while undecided */
    bool down;             /* a press is being tracked */
} muse_gesture_t;

void muse_gesture_reset(muse_gesture_t *g);
void muse_gesture_press(muse_gesture_t *g, int x, int y);
/* Feed a move (any later point of the same press). Returns the
 * locked axis, MUSE_AXIS_NONE while the guess is still open. */
muse_axis_t muse_gesture_move(muse_gesture_t *g, int x, int y);
void muse_gesture_release(muse_gesture_t *g);
