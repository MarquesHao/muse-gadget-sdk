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

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Meeting upload (1123p): sealed meeting segments are archived to the
 * owner's Muse VM over Link's own daemon requests (POST /fs/write,
 * data_base64 + append, one request per chunk) and deleted locally
 * only after the VM copy is confirmed. See muse_meetup.c.
 *
 * Serial console (muse_input.c): >meetup.probe runs the channel
 * probe (small write/read-back, then one full-size segment's worth
 * of chunked appends with per-chunk timing); >meetup.stats reports
 * the uploader's state.
 */
bool muse_meetup_command(const char *line);

#ifdef __cplusplus
}
#endif
