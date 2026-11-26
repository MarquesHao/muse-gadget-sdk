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

#include <stdio.h>
#include <stdlib.h>

#include "muse_gesture.h"

/*
 * Scenario driver for the touch-intent guesser. Every case is a
 * press at an origin and a path of moves, with the axis the guesser
 * must report at each step. The expectations are the contract in
 * muse_gesture.h, worked by hand:
 *
 *   lock at 14 px, a 3:2 lead to win, a stubborn diagonal decided
 *   by the larger axis at 26 px (tie to vertical), and a lock that
 *   never re-opens until the release.
 */

static int s_failures;

static void expect(const char *case_name, muse_axis_t got, muse_axis_t want, int step)
{
    if (got != want) {
        fprintf(stderr, "FAIL %s step %d: axis %d, want %d\n",
                case_name, step, (int)got, (int)want);
        s_failures++;
    }
}

/* One press and a straight-line drag to (dx, dy), sampled every
 * ~4 px; returns the axis at the end of the drag. */
static muse_axis_t drag(int dx, int dy)
{
    muse_gesture_t g;
    muse_gesture_reset(&g);
    muse_gesture_press(&g, 200, 200);
    int steps = 24;
    muse_axis_t axis = MUSE_AXIS_NONE;
    for (int i = 1; i <= steps; i++) {
        axis = muse_gesture_move(&g, 200 + dx * i / steps, 200 + dy * i / steps);
    }
    muse_gesture_release(&g);
    return axis;
}

static void test_short_travel_has_no_opinion(void)
{
    muse_gesture_t g;
    muse_gesture_reset(&g);
    muse_gesture_press(&g, 100, 100);
    expect("short", muse_gesture_move(&g, 100, 100), MUSE_AXIS_NONE, 0);
    expect("short", muse_gesture_move(&g, 113, 100), MUSE_AXIS_NONE, 1);   /* 13 px */
    expect("short", muse_gesture_move(&g, 100, 113), MUSE_AXIS_NONE, 2);
    muse_gesture_release(&g);
    if (g.down || g.axis != MUSE_AXIS_NONE) {
        fprintf(stderr, "FAIL short: release leaves state behind\n");
        s_failures++;
    }
}

static void test_clear_axes_lock(void)
{
    expect("axes", drag(60, 0), MUSE_AXIS_HOR, 0);
    expect("axes", drag(-60, 0), MUSE_AXIS_HOR, 1);
    expect("axes", drag(0, 60), MUSE_AXIS_VER, 2);
    expect("axes", drag(0, -60), MUSE_AXIS_VER, 3);
    /* Within about 34 degrees of an axis: that axis. */
    expect("axes", drag(60, 30), MUSE_AXIS_HOR, 4);   /* 2:1 lead */
    expect("axes", drag(30, 60), MUSE_AXIS_VER, 5);
    expect("axes", drag(45, 30), MUSE_AXIS_HOR, 6);   /* exactly 3:2 */
    expect("axes", drag(30, 45), MUSE_AXIS_VER, 7);
}

static void test_diagonal_waits_for_force(void)
{
    muse_gesture_t g;
    muse_gesture_reset(&g);
    muse_gesture_press(&g, 0, 0);
    /* A 1:1 diagonal: no 3:2 lead at the lock distance, and the
     * larger axis only takes it at the force distance. */
    expect("diag", muse_gesture_move(&g, 14, 14), MUSE_AXIS_NONE, 0);
    expect("diag", muse_gesture_move(&g, 20, 20), MUSE_AXIS_NONE, 1);
    expect("diag", muse_gesture_move(&g, 25, 25), MUSE_AXIS_NONE, 2);
    expect("diag", muse_gesture_move(&g, 26, 26), MUSE_AXIS_VER, 3);   /* tie: vertical */
    muse_gesture_release(&g);

    muse_gesture_press(&g, 0, 0);
    expect("diag", muse_gesture_move(&g, 20, 16), MUSE_AXIS_NONE, 4);  /* 5:4, under force */
    expect("diag", muse_gesture_move(&g, 30, 24), MUSE_AXIS_HOR, 5);   /* larger axis at force */
    muse_gesture_release(&g);
}

static void test_lock_never_reopens(void)
{
    muse_gesture_t g;
    muse_gesture_reset(&g);
    muse_gesture_press(&g, 0, 0);
    expect("lock", muse_gesture_move(&g, 30, 0), MUSE_AXIS_HOR, 0);
    /* The finger then runs straight down: the verdict stands. */
    expect("lock", muse_gesture_move(&g, 30, 90), MUSE_AXIS_HOR, 1);
    expect("lock", muse_gesture_move(&g, -40, 90), MUSE_AXIS_HOR, 2);
    muse_gesture_release(&g);
    /* A fresh press starts undecided again. */
    muse_gesture_press(&g, 50, 50);
    expect("lock", muse_gesture_move(&g, 50, 90), MUSE_AXIS_VER, 3);
    muse_gesture_release(&g);
}

static void test_moves_without_a_press_are_ignored(void)
{
    muse_gesture_t g;
    muse_gesture_reset(&g);
    expect("idle", muse_gesture_move(&g, 500, 500), MUSE_AXIS_NONE, 0);
    muse_gesture_press(&g, 10, 10);
    muse_gesture_release(&g);
    expect("idle", muse_gesture_move(&g, 500, 10), MUSE_AXIS_NONE, 1);
}

static void test_the_volume_drag_from_hughs_report(void)
{
    /* Shrinking the volume on the quick tile: a leftward drag with
     * the slight downward drift of a real thumb. It must lock
     * horizontal (the slider's own axis) early and stay there — and
     * at the lock distance the drift must not read as vertical. */
    muse_gesture_t g;
    muse_gesture_reset(&g);
    muse_gesture_press(&g, 300, 280);
    expect("volume", muse_gesture_move(&g, 288, 283), MUSE_AXIS_NONE, 0);   /* 12 px: too soon */
    expect("volume", muse_gesture_move(&g, 282, 284), MUSE_AXIS_HOR, 1);    /* 18 x, 4 y */
    expect("volume", muse_gesture_move(&g, 200, 292), MUSE_AXIS_HOR, 2);
    muse_gesture_release(&g);
}

int main(void)
{
    test_short_travel_has_no_opinion();
    test_clear_axes_lock();
    test_diagonal_waits_for_force();
    test_lock_never_reopens();
    test_moves_without_a_press_are_ignored();
    test_the_volume_drag_from_hughs_report();
    if (s_failures) {
        fprintf(stderr, "FAIL muse_gesture: %d expectation(s)\n", s_failures);
        return EXIT_FAILURE;
    }
    puts("PASS muse_gesture");
    return EXIT_SUCCESS;
}
