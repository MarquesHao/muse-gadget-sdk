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

/*
 * The storage partition's mount discipline, carried over unchanged
 * from muse_meeting.c when meeting mode was removed (1123p): the
 * recording engine that shared this module is gone, but the frame
 * library still lives on the same partition, so the mount lock, the
 * one-time format and its NVS flag stay exactly as they were.
 */

#include "muse_storage.h"

#include <stdatomic.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "wear_levelling.h"

static const char *TAG = "muse_storage";

#define STORE_BASE "/meet"
#define STORE_PART_LABEL "storage"
/* Deliberately the old meeting module's namespace: the flag records
 * a fact about the partition (it was formatted once), not about the
 * feature that used to own it. See muse_storage.h. */
#define STORE_NVS_NS "muse_meet"

static wl_handle_t s_wl = WL_INVALID_HANDLE;
static bool s_mounted;
static SemaphoreHandle_t s_lock;   /* serializes mount across caller tasks */
static atomic_int s_lock_state;    /* 0 new/retryable, 1 initializing, 2 done */

/* The mount lock on its own: the boot-time prewarm takes s_lock but
 * must not drag in anything heavier — a mounted store's buffers are
 * memory the audio pipeline needs first at boot (a starved I2S DMA
 * allocation crashed voice init on the 1.75C). */
static esp_err_t lock_init_once(void)
{
    for (;;) {
        int expected = 0;
        if (atomic_compare_exchange_strong(&s_lock_state, &expected, 1)) {
            if (!s_lock) {
                s_lock = xSemaphoreCreateMutex();
            }
            if (s_lock) {
                atomic_store(&s_lock_state, 2);
                return ESP_OK;
            }
            /* Creation failed (boot-time memory pressure): re-arm so the
             * next caller retries instead of caching the failure for the
             * whole boot. Each caller attempts creation at most once. */
            atomic_store(&s_lock_state, 0);
            return ESP_ERR_NO_MEM;
        }
        if (atomic_load(&s_lock_state) == 2) {
            return ESP_OK;   /* state 2 is only stored once s_lock exists */
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

/* Raw mount; the caller holds s_lock. format=true lets the VFS format a
 * partition that will not mount — the caller decides when that is OK. */
static esp_err_t mount(bool format)
{
    if (s_mounted) {
        return ESP_OK;
    }
    if (!esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, STORE_PART_LABEL)) {
        return ESP_ERR_NOT_FOUND;   /* this board's table has no storage partition */
    }
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = format,
        .max_files = 8,
        .allocation_unit_size = 4096,
    };
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(STORE_BASE, STORE_PART_LABEL, &cfg, &s_wl);
    if (err == ESP_OK) {
        s_mounted = true;
    }
    return err;
}

/* The partition is formatted at most once in the device's life: an NVS
 * flag remembers it happened. A later mount failure is corruption to
 * report, never a silent reformat that would wipe the frame library. */
static bool fmt_flag_done(void)
{
    nvs_handle_t h;
    if (nvs_open(STORE_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, "fmt", &v);
    nvs_close(h);
    return err == ESP_OK && v == 1;
}

static void fmt_flag_set(void)
{
    nvs_handle_t h;
    if (nvs_open(STORE_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u8(h, "fmt", 1) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

/* Mount, formatting only if that has never happened. Caller holds s_lock. */
static esp_err_t mount_or_format_once(void)
{
    esp_err_t err = mount(false);
    if (err == ESP_OK) {
        /* A partition that mounts is a formatted partition. If the flag
         * is missing anyway — power died between the one-time format and
         * its NVS commit — record the fact now: with the flag lost AND a
         * later corruption, the branch below would mistake this for a
         * fresh partition and reformat over the library. */
        if (!fmt_flag_done()) {
            fmt_flag_set();
        }
        return ESP_OK;
    }
    if (fmt_flag_done()) {
        return err;
    }
    err = mount(true);
    if (err == ESP_OK) {
        fmt_flag_set();
    }
    return err;
}

/*
 * Boot-time mount, called from muse_app_run (a normal internal-RAM stack).
 * This is the ONLY place a format may happen: a format writes flash, and
 * doing it from a PSRAM-stack task would crash it.
 */
esp_err_t muse_storage_mount(void)
{
    esp_err_t err = lock_init_once();
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    err = mount_or_format_once();
    if (err == ESP_OK) {
        /* The prewarm's jobs were the one-time format and proving the
         * store works; nothing needs it mounted afterwards, and every
         * real use mounts on demand. Unmount again right away: a mounted
         * wear-levelling layer holds several KB of internal RAM for the
         * device's whole life, and on the 1.75C that leaves the largest
         * free block too small for the chat session's VM-lookup task —
         * voice then fails with CAN'T REACH MUSE while Link is up
         * (measured on hardware, 2026-11-15). */
        esp_err_t uerr = esp_vfs_fat_spiflash_unmount_rw_wl(STORE_BASE, s_wl);
        if (uerr == ESP_OK) {
            s_wl = WL_INVALID_HANDLE;
            s_mounted = false;
        } else {
            ESP_LOGW(TAG, "prewarm unmount: %s", esp_err_to_name(uerr));
        }
    }
    xSemaphoreGive(s_lock);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "prewarm mount: %s", esp_err_to_name(err));
    }
    return err;
}

/* Read mount for the frame player: same lock + mount discipline,
 * never formats. */
esp_err_t muse_storage_read_mount(void)
{
    esp_err_t err = lock_init_once();
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    err = mount(false);
    xSemaphoreGive(s_lock);
    return err;
}
