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
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Meeting mode storage (project V1.1, P2): recordings live as WAV files
 * (IMA-ADPCM, 16 kHz mono) on a FAT partition labelled "storage" — the
 * project partition table (partitions_muse_gadget.csv) gives it the flash
 * past the OTA slots. Files never leave the device on their own; the
 * serial console's meet.list / meet.dump=N commands are the way out.
 *
 * The voice task owns capture and must never write flash (its stack is in
 * PSRAM), so all file work runs on a writer task with an internal stack:
 * the caller fills fixed-size blocks and queues them.
 */

/* One WAV block: 4-byte IMA preamble + 508 bytes of nibbles. */
#define MUSE_MEETING_BLOCK_BYTES 512
#define MUSE_MEETING_BLOCK_SAMPLES 1017   /* the preamble sample + 1016 coded ones */
#define MUSE_MEETING_RATE 16000

/* Boot-time mount: call once from a task with an internal-RAM stack
 * (muse_app_run does). Formats the partition on first use in the
 * device's life (an NVS flag remembers; later corruption is reported,
 * never silently reformatted). Also salvages recordings a power cut
 * left with an unpatched placeholder header (whole blocks on disk get
 * their header sizes back; a file with no whole block is removed) —
 * this is the only mount point early and internal-stack enough for
 * that. Boards whose partition table has no "storage" partition get
 * ESP_ERR_NOT_FOUND. muse_meeting_begin() never formats — it runs on
 * the voice task, whose PSRAM stack cannot survive flash writes. */
esp_err_t muse_meeting_mount(void);
bool muse_meeting_mounted(void);

/* Mount for read-only browsing (the frame player, muse_frames.c): the
 * mount lock and mount(false) only — no writer setup, and never a
 * format (the boot-time muse_meeting_mount() owns the one-time format;
 * if it has not run or the store is corrupt this simply fails). The
 * partition then stays mounted, exactly as after a begin/list/dump.
 * ESP_ERR_NOT_FOUND on boards without a storage partition. */
esp_err_t muse_meeting_storage_mount(void);

/* muse_meeting_begin() result when the store has too little room for
 * another recording (under the ~1 minute minimum above the reserve):
 * the disk is full, not broken. Kept distinct from ESP_ERR_NO_MEM (a
 * memory failure) and from real storage errors so the voice layer can
 * report "storage full" instead of "storage unavailable" — the two
 * used to share one message, and a full disk read as a dead store.
 * ESP_ERR_INVALID_SIZE is the base code: the recording does not fit.
 * The alias is fenced off from real storage errors in begin(): the
 * free-space source is verified clean (esp_vfs_fat_info() in
 * ESP-IDF v6.0.3 returns only ESP_OK / ESP_FAIL /
 * ESP_ERR_INVALID_STATE), but the mount error chain reaches into
 * wear levelling, whose block-device layer does return
 * ESP_ERR_INVALID_SIZE for out-of-bounds access — so begin() maps
 * that code to ESP_FAIL at both FAT-stack seams (mount result,
 * space-query result), and only the space gate itself can produce
 * the full report. */
#define MUSE_MEETING_ERR_FULL ESP_ERR_INVALID_SIZE

/* Starts a recording: picks the next MEETnnnn.WAV name (into name_out) and
 * reports how many blocks fit in the free space (max_blocks). The file is
 * open on the writer task once this returns ESP_OK. */
esp_err_t muse_meeting_begin(char *name_out, size_t name_cap, uint32_t *max_blocks);

/* Queues one full block for writing. False when the writer has fallen
 * behind (pool exhausted): the caller should end the recording. */
bool muse_meeting_write(const uint8_t block[MUSE_MEETING_BLOCK_BYTES]);

/* Finalizes the current file (patches the WAV header with total_samples,
 * closes it) and waits until that is done. */
esp_err_t muse_meeting_end(uint32_t total_samples);

/* Deletes recording `index` — the same 1-based index the console list
 * and dump use, so one number names one recording everywhere. The path
 * is built inside the module from the index alone, never taken from
 * the caller, so only MEETnnnn.WAV files can ever be named here: the
 * frame library and anything else on the partition are unreachable
 * through this API. The unlink itself runs on the writer task (it
 * changes the FAT — a flash write — and flash writes belong on that
 * internal stack), through the same handshake as the free-space
 * query. ESP_ERR_NOT_FOUND when there is no such recording,
 * ESP_ERR_INVALID_STATE while a recording is in progress. */
esp_err_t muse_meeting_delete(int index);

/* Deletes every recording, reporting how many went away through
 * deleted_out (when non-NULL). Same writer-task discipline, same
 * recording refusal and same sequence scan as the console list. */
esp_err_t muse_meeting_clear(int *deleted_out);

/* Serial console helpers (muse_input.c): list the recordings, and dump
 * one of them (1-based index over the MEETnnnn sequence) as base64 lines
 * on stdout. Dump returns false when there is no such file, when the
 * index is outside 1..9999, when the file is the one being recorded, or
 * when the storage partition is not available. */
void muse_meeting_console_list(void);
bool muse_meeting_console_dump(int index);

/* Console counterparts of the two deletes (meet.del=N / meet.clear):
 * they print the @meet.* result lines themselves, like the list does. */
void muse_meeting_console_delete(int index);
void muse_meeting_console_clear(void);

#ifdef __cplusplus
}
#endif
