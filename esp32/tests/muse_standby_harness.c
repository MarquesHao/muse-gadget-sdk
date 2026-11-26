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

#include "muse_standby_core.h"

/*
 * Scenario driver for the charging-upright standby decider. The
 * expectations are the contract in muse_standby_core.h, worked by
 * hand: the candidate (plugged, upright, due, nothing active, not
 * asleep) arms for 3 s (HOLD) before standby engages (ON); leaving
 * is immediate for unplug, interaction (due drops), an active state
 * or a manual sleep, and takes 1.5 s of lost upright — a wobble must
 * not flicker the screen. A forced standby (the "Standby now"
 * preview) engages at once with every gate false and ends only on
 * interaction, an active state or a sleep.
 */

static int s_failures;

static muse_standby_state_t tick(muse_standby_t *s, bool plugged, bool upright, bool due,
                                 bool active, bool asleep, uint32_t now_ms)
{
    muse_standby_in_t in = {
        .plugged = plugged, .upright = upright, .due = due, .active = active, .asleep = asleep,
    };
    return muse_standby_tick(s, &in, now_ms);
}

/* The plain candidate: plugged in, upright, at the sleep moment. */
static muse_standby_state_t cand(muse_standby_t *s, uint32_t now_ms)
{
    return tick(s, true, true, true, false, false, now_ms);
}

static void expect(const char *case_name, muse_standby_state_t got, muse_standby_state_t want, uint32_t at)
{
    if (got != want) {
        fprintf(stderr, "FAIL %s at %u ms: state %d, want %d\n", case_name, (unsigned)at, (int)got, (int)want);
        s_failures++;
    }
}

/* Drive the candidate from t=0 until standby engages; returns the
 * state at the engaging tick. */
static muse_standby_t engaged(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    cand(&s, 0);
    cand(&s, 3000);
    return s;
}

static void test_enters_after_the_hold(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    expect("enter", cand(&s, 0), MUSE_STANDBY_HOLD, 0);
    expect("enter", cand(&s, 2999), MUSE_STANDBY_HOLD, 2999);
    expect("enter", cand(&s, 3000), MUSE_STANDBY_ON, 3000);
    expect("enter", cand(&s, 60000), MUSE_STANDBY_ON, 60000);
}

static void test_a_broken_candidate_restarts_the_hold(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    expect("restart", cand(&s, 0), MUSE_STANDBY_HOLD, 0);
    expect("restart", cand(&s, 2000), MUSE_STANDBY_HOLD, 2000);
    /* Unplugged for one tick at 2.5 s: the hold starts over. */
    expect("restart", tick(&s, false, true, true, false, false, 2500), MUSE_STANDBY_OFF, 2500);
    expect("restart", cand(&s, 2600), MUSE_STANDBY_HOLD, 2600);
    expect("restart", cand(&s, 5599), MUSE_STANDBY_HOLD, 5599);
    expect("restart", cand(&s, 5600), MUSE_STANDBY_ON, 5600);
}

static void test_no_entry_without_every_condition(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    /* Each missing condition on its own: never even HOLD. (The one
     * exception — plugged and due but not yet upright — is the
     * settle grace, covered by its own tests below.) */
    expect("gates", tick(&s, false, true, true, false, false, 0), MUSE_STANDBY_OFF, 0);
    expect("gates", tick(&s, true, true, false, false, false, 2000), MUSE_STANDBY_OFF, 2000);
    expect("gates", tick(&s, true, true, true, true, false, 3000), MUSE_STANDBY_OFF, 3000);
    expect("gates", tick(&s, true, true, true, false, true, 4000), MUSE_STANDBY_OFF, 4000);
    /* And a long wait changes nothing. */
    expect("gates", tick(&s, true, true, true, true, false, 60000), MUSE_STANDBY_OFF, 60000);
}

static void test_due_grace_lets_the_posture_settle(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    /* Due and plugged in, but the gadget was only just set down and
     * the latch has not caught: HOLD while it settles... */
    expect("grace", tick(&s, true, false, true, false, false, 0), MUSE_STANDBY_HOLD, 0);
    expect("grace", tick(&s, true, false, true, false, false, 5999), MUSE_STANDBY_HOLD, 5999);
    /* ...and OFF once the grace runs out: the sleep proceeds. */
    expect("grace", tick(&s, true, false, true, false, false, 6000), MUSE_STANDBY_OFF, 6000);
}

static void test_upright_latching_inside_the_grace_arms_normally(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    expect("grace-arm", tick(&s, true, false, true, false, false, 0), MUSE_STANDBY_HOLD, 0);
    /* The latch catches at 2 s: the usual 3 s arming runs from there. */
    expect("grace-arm", cand(&s, 2000), MUSE_STANDBY_HOLD, 2000);
    expect("grace-arm", cand(&s, 4999), MUSE_STANDBY_HOLD, 4999);
    expect("grace-arm", cand(&s, 5000), MUSE_STANDBY_ON, 5000);
}

static void test_the_grace_is_not_a_hold_without_plug_or_due(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    expect("grace", tick(&s, true, false, true, false, false, 0), MUSE_STANDBY_HOLD, 0);
    /* Unplugging inside the grace cancels it on the spot... */
    expect("grace", tick(&s, false, false, true, false, false, 1000), MUSE_STANDBY_OFF, 1000);
    /* ...and a fresh plug starts a fresh grace, not the old one. */
    expect("grace", tick(&s, true, false, true, false, false, 2000), MUSE_STANDBY_HOLD, 2000);
    expect("grace", tick(&s, true, false, true, false, false, 7999), MUSE_STANDBY_HOLD, 7999);
    expect("grace", tick(&s, true, false, true, false, false, 8000), MUSE_STANDBY_OFF, 8000);
}

static void test_tilt_exit_has_grace(void)
{
    muse_standby_t s = engaged();
    expect("tilt", tick(&s, true, false, true, false, false, 10000), MUSE_STANDBY_ON, 10000);
    expect("tilt", tick(&s, true, false, true, false, false, 11499), MUSE_STANDBY_ON, 11499);
    expect("tilt", tick(&s, true, false, true, false, false, 11500), MUSE_STANDBY_OFF, 11500);
}

static void test_a_wobble_inside_the_grace_is_forgiven(void)
{
    muse_standby_t s = engaged();
    expect("wobble", tick(&s, true, false, true, false, false, 10000), MUSE_STANDBY_ON, 10000);
    expect("wobble", tick(&s, true, true, true, false, false, 11000), MUSE_STANDBY_ON, 11000);
    /* The grace restarts with the next loss. */
    expect("wobble", tick(&s, true, false, true, false, false, 20000), MUSE_STANDBY_ON, 20000);
    expect("wobble", tick(&s, true, false, true, false, false, 21499), MUSE_STANDBY_ON, 21499);
    expect("wobble", tick(&s, true, false, true, false, false, 21500), MUSE_STANDBY_OFF, 21500);
}

static void test_immediate_exits(void)
{
    muse_standby_t s = engaged();
    expect("exit-unplug", tick(&s, false, true, true, false, false, 5000), MUSE_STANDBY_OFF, 5000);

    s = engaged();
    /* An interaction restarts the idle count: due drops. */
    expect("exit-interact", tick(&s, true, true, false, false, false, 5000), MUSE_STANDBY_OFF, 5000);

    s = engaged();
    expect("exit-active", tick(&s, true, true, true, true, false, 5000), MUSE_STANDBY_OFF, 5000);

    s = engaged();
    expect("exit-asleep", tick(&s, true, true, true, false, true, 5000), MUSE_STANDBY_OFF, 5000);
}

/* The forced preview (the Sleep page's "Standby now"): engaged by
 * hand with every gate false — unplugged, lying flat, and `due`
 * fed as "no interaction yet" — it holds. The plug and posture
 * gates never end it, however long they stay false. */
static void test_forced_holds_with_every_gate_false(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    muse_standby_force(&s);
    expect("forced", tick(&s, false, false, true, false, false, 0), MUSE_STANDBY_ON, 0);
    expect("forced", tick(&s, false, false, true, false, false, 60000), MUSE_STANDBY_ON, 60000);
    /* Unplugged the whole time, flat the whole time: still on. */
    expect("forced", tick(&s, false, false, true, false, false, 3600000), MUSE_STANDBY_ON, 3600000);
}

/* A forced standby ends only when it is used, taken over or put
 * to sleep: an interaction (`due` drops), an active state, or a
 * sleep — each on the same tick. */
static void test_forced_exits_are_interaction_active_sleep(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    muse_standby_force(&s);
    expect("forced-exit-interact", tick(&s, false, false, false, false, false, 5000),
           MUSE_STANDBY_OFF, 5000);

    muse_standby_reset(&s);
    muse_standby_force(&s);
    expect("forced-exit-active", tick(&s, false, false, true, true, false, 5000),
           MUSE_STANDBY_OFF, 5000);

    muse_standby_reset(&s);
    muse_standby_force(&s);
    expect("forced-exit-asleep", tick(&s, false, false, true, false, true, 5000),
           MUSE_STANDBY_OFF, 5000);
}

/* A forced session leaves no residue: once it ends, the natural
 * rules are the only rules — the same gates that were ignored a
 * tick ago veto and arm exactly as they always did. */
static void test_natural_rules_resume_after_a_forced_exit(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    muse_standby_force(&s);
    expect("forced-resume", tick(&s, false, false, true, false, false, 0), MUSE_STANDBY_ON, 0);
    expect("forced-resume", tick(&s, false, false, false, false, false, 1000), MUSE_STANDBY_OFF, 1000);
    /* Unplugged: no arming, no grace — plain OFF, as before. */
    expect("forced-resume", tick(&s, false, true, true, false, false, 2000), MUSE_STANDBY_OFF, 2000);
    /* And the natural candidate still arms and engages on time. */
    expect("forced-resume", cand(&s, 3000), MUSE_STANDBY_HOLD, 3000);
    expect("forced-resume", cand(&s, 6000), MUSE_STANDBY_ON, 6000);
    /* That natural entry is not forced: unplugging ends it at once. */
    expect("forced-resume", tick(&s, false, true, true, false, false, 7000), MUSE_STANDBY_OFF, 7000);
}

static void test_clock_wraparound(void)
{
    muse_standby_t s;
    muse_standby_reset(&s);
    uint32_t base = 0xFFFFFF00u;   /* 256 ms before the wrap */
    expect("wrap", cand(&s, base), MUSE_STANDBY_HOLD, base);
    expect("wrap", cand(&s, base + 2999), MUSE_STANDBY_HOLD, base + 2999);
    expect("wrap", cand(&s, base + 3000), MUSE_STANDBY_ON, base + 3000);
}

int main(void)
{
    test_enters_after_the_hold();
    test_a_broken_candidate_restarts_the_hold();
    test_no_entry_without_every_condition();
    test_due_grace_lets_the_posture_settle();
    test_upright_latching_inside_the_grace_arms_normally();
    test_the_grace_is_not_a_hold_without_plug_or_due();
    test_tilt_exit_has_grace();
    test_a_wobble_inside_the_grace_is_forgiven();
    test_immediate_exits();
    test_forced_holds_with_every_gate_false();
    test_forced_exits_are_interaction_active_sleep();
    test_natural_rules_resume_after_a_forced_exit();
    test_clock_wraparound();
    if (s_failures) {
        fprintf(stderr, "%d standby expectations failed\n", s_failures);
        return 1;
    }
    printf("PASS muse_standby\n");
    return 0;
}
