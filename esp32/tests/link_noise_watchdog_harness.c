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

// The session application-stream watchdog (1123x): request streams and
// link.register get deadlines the transport keepalives never gave them, and
// a session whose streams die unanswered is rebuilt. These are the pure
// verdicts the session loop acts on.

#include <assert.h>
#include <stdint.h>

#include "noise_control.h"

static const uint64_t S = 1000000ULL;  // one second in us

int main(void) {
    const uint64_t up = 9000000000ULL;  // session start

    // The deadlines themselves: the request deadline must stay past the
    // voice layer's own 60 s reply timeout.
    assert(NOISE_CTRL_REQ_DEADLINE_US == 90 * S);
    assert(NOISE_CTRL_REQ_DEADLINE_US > 60 * S);
    assert(NOISE_CTRL_REGISTER_SEND_TIMEOUT_US == 30 * S);
    assert(NOISE_CTRL_REGISTER_ACK_TIMEOUT_US == 30 * S);
    assert(NOISE_CTRL_WATCHDOG_MIN_SESSION_AGE_US == 60 * S);
    assert(NOISE_CTRL_WATCHDOG_STRIKES == 2);

    // A request stream met with total silence dies at the deadline; one
    // second earlier it lives. Any reply frame at all disarms the deadline
    // for however long the stream then runs.
    assert(noise_ctrl_req_stream_verdict(false, up + 89 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);
    assert(noise_ctrl_req_stream_verdict(false, up + 90 * S, up) ==
           NOISE_CTRL_WATCHDOG_FAIL_STREAM);
    assert(noise_ctrl_req_stream_verdict(false, up + 1000 * S, up) ==
           NOISE_CTRL_WATCHDOG_FAIL_STREAM);
    assert(noise_ctrl_req_stream_verdict(true, up + 1000 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);
    // One microsecond before the deadline the stream still lives.
    assert(noise_ctrl_req_stream_verdict(false, up + 90 * S - 1, up) ==
           NOISE_CTRL_WATCHDOG_NONE);
    // The unsigned subtraction is wraparound-safe on the one monotonic
    // clock. A stream opened 45 s before the counter wraps
    // (opened_us = 2^64 - 45 s) is 89 s old 44 s after the wrap and
    // exactly 90 s old 45 s after it, when it dies; the elapsed values
    // themselves are asserted so the arithmetic is on the record.
    const uint64_t wrap_open = 0ULL - 45 * S;
    assert((uint64_t)(44 * S - wrap_open) == 89 * S);
    assert((uint64_t)(45 * S - wrap_open) == 90 * S);
    assert(noise_ctrl_req_stream_verdict(false, 44 * S, wrap_open) ==
           NOISE_CTRL_WATCHDOG_NONE);
    assert(noise_ctrl_req_stream_verdict(false, 45 * S, wrap_open) ==
           NOISE_CTRL_WATCHDOG_FAIL_STREAM);

    // Registration has two deadlines (stage 2.5): the frame must be sent
    // within 30 s of the session coming up, and once sent the ack gets
    // its own 30 s from the send. register_sent_us is 0 until the frame
    // has been handed to the transport.
    assert(!noise_ctrl_register_ack_timed_out(false, up + 30 * S - 1, up, 0));
    assert(!noise_ctrl_register_ack_timed_out(false, up + 29 * S, up, 0));
    assert(noise_ctrl_register_ack_timed_out(false, up + 30 * S, up, 0));
    assert(noise_ctrl_register_ack_timed_out(false, up + 1000 * S, up, 0));
    assert(!noise_ctrl_register_ack_timed_out(true, up + 1000 * S, up, 0));
    // Sent late but inside the send window (at 29 s): the ack clock runs
    // from the send, so the registration is still alive 29 s after the
    // send — long past the old session-age deadline — and dies at 30 s.
    const uint64_t sent_late = up + 29 * S;
    assert(!noise_ctrl_register_ack_timed_out(false, sent_late + 29 * S, up,
                                              sent_late));
    assert(!noise_ctrl_register_ack_timed_out(false, sent_late + 30 * S - 1,
                                              up, sent_late));
    assert(noise_ctrl_register_ack_timed_out(false, sent_late + 30 * S, up,
                                             sent_late));
    assert(!noise_ctrl_register_ack_timed_out(true, sent_late + 1000 * S, up,
                                              sent_late));
    // Sent promptly: the ack deadline is 30 s after the send, not after
    // the session came up.
    const uint64_t sent_early = up + 1 * S;
    assert(!noise_ctrl_register_ack_timed_out(false, sent_early + 29 * S, up,
                                              sent_early));
    assert(noise_ctrl_register_ack_timed_out(false, sent_early + 30 * S, up,
                                             sent_early));

    // One strike never tears the session down.
    noise_ctrl_req_watch_t watch = {0, 0};
    noise_ctrl_req_watch_stream_failed(&watch);
    assert(watch.strikes == 1 && watch.successes == 0);
    assert(noise_ctrl_session_watchdog_verdict(&watch, up + 3600 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);

    // A success after a strike clears the strike: the session is answering,
    // just slowly or unevenly.
    noise_ctrl_req_watch_stream_succeeded(&watch);
    assert(watch.strikes == 0 && watch.successes == 1);
    assert(noise_ctrl_session_watchdog_verdict(&watch, up + 3600 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);

    // Two dead streams with a success between them are not a run: the
    // tally counts consecutive unanswered deaths only (stage 2.5).
    noise_ctrl_req_watch_stream_failed(&watch);
    noise_ctrl_req_watch_stream_succeeded(&watch);
    noise_ctrl_req_watch_stream_failed(&watch);
    assert(watch.strikes == 1 && watch.successes == 2);
    assert(noise_ctrl_session_watchdog_verdict(&watch, up + 3600 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);

    // But an earlier success is not immunity: once a second consecutive
    // stream dies unanswered, the run is complete and the session is
    // rebuilt — the young-session gate still applies first.
    noise_ctrl_req_watch_stream_failed(&watch);
    assert(watch.strikes == 2 && watch.successes == 2);
    assert(noise_ctrl_session_watchdog_verdict(&watch, up + 59 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);
    assert(noise_ctrl_session_watchdog_verdict(&watch, up + 60 * S, up) ==
           NOISE_CTRL_WATCHDOG_RECONNECT);
    assert(noise_ctrl_session_watchdog_verdict(&watch, up + 3600 * S, up) ==
           NOISE_CTRL_WATCHDOG_RECONNECT);

    // Two strikes and not one success: the application stream is dead and
    // the session is rebuilt — but not while the session is still young,
    // so a half-dead server cannot cause reconnect flapping.
    noise_ctrl_req_watch_t dead = {0, 0};
    noise_ctrl_req_watch_stream_failed(&dead);
    noise_ctrl_req_watch_stream_failed(&dead);
    assert(dead.strikes == 2 && dead.successes == 0);
    assert(noise_ctrl_session_watchdog_verdict(&dead, up + 59 * S, up) ==
           NOISE_CTRL_WATCHDOG_NONE);
    assert(noise_ctrl_session_watchdog_verdict(&dead, up + 60 * S, up) ==
           NOISE_CTRL_WATCHDOG_RECONNECT);
    assert(noise_ctrl_session_watchdog_verdict(&dead, up + 3600 * S, up) ==
           NOISE_CTRL_WATCHDOG_RECONNECT);
    return 0;
}
