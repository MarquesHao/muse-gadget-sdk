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

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Storage partition mount (extracted from the old muse_meeting.c in
 * 1123p, when meeting mode was removed): the FAT partition labelled
 * "storage" — the project partition table (partitions_muse_gadget.csv)
 * gives it the flash past the OTA slots — carries the frame player's
 * action library (frames/<state>/, poses/<state>.jpg), mounted at
 * /meet. The mount point and the partition keep their names: the
 * library's paths are baked into muse_frames.c and the assets already
 * on devices.
 *
 * The NVS namespace below is likewise unchanged ("muse_meet", key
 * "fmt"): it records that the one-time format happened, and renaming
 * it would make a formatted device whose mount later fails look
 * unformatted — and the fallback for unformatted is a reformat.
 */

/* Boot-time prewarm: call once from a task with an internal-RAM stack
 * (muse_app_run does). Formats the partition on first use in the
 * device's life (the NVS flag remembers; later corruption is
 * reported, never silently reformatted), then unmounts again — a
 * mounted wear-levelling layer holds several KB of internal RAM for
 * the device's whole life, and every real use mounts on demand.
 * Boards whose partition table has no "storage" partition get
 * ESP_ERR_NOT_FOUND. */
esp_err_t muse_storage_mount(void);

/* Mount for reading (the frame player, muse_frames.c): the mount
 * lock and mount(false) only — never a format (the boot-time
 * muse_storage_mount() owns the one-time format; if it has not run
 * or the store is corrupt this simply fails). The partition then
 * stays mounted. ESP_ERR_NOT_FOUND on boards without a storage
 * partition. */
esp_err_t muse_storage_read_mount(void);

#ifdef __cplusplus
}
#endif
