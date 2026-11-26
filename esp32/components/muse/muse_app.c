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

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_battery.h"
#include "muse_board.h"
#include "muse_ble.h"
#include "muse_chat.h"
#include "muse_input.h"
#include "muse_link.h"
#include "muse_meeting.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_text.h"
#include "muse_ui.h"
#include "muse_voice.h"
#if CONFIG_MUSE_WAKE
#include "muse_wake.h"
#endif
#include "muse_wifi.h"
#if CONFIG_MUSE_VIDEO_WIFI
#include "muse_video_wifi.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#endif

static const char *TAG = "muse";

/* Applies saved settings to hardware; runs in whichever task changed them. */
static void on_setting(muse_setting_t what)
{
    switch (what) {
    case MUSE_SETTING_VOLUME:
        muse_audio_set_volume(muse_settings_volume());
        break;
    case MUSE_SETTING_MIC_GAIN:
        muse_audio_set_mic_gain(muse_settings_mic_gain());
        break;
    case MUSE_SETTING_WIFI:
        muse_wifi_apply();
        break;
    case MUSE_SETTING_BLE:
        muse_ble_apply();
        break;
    case MUSE_SETTING_HATCH:
        muse_hatch_config_changed();
        break;
    default:
        break;   /* brightness, sleep and the speaker are polled where they're used */
    }
}

const muse_board_t *muse_board;

/* Voice start has to wait out Link's boot connect. Audio init's I2S DMA
 * allocation is the one boot allocation that cannot fail soft — the BSP
 * and codec chain turn ESP_ERR_NO_MEM into an abort — and it lands a
 * few seconds in, right inside the connect transient (Wi-Fi join, the
 * VM session's TLS and WebSocket buffers), when internal RAM bottoms
 * out. Losing that race was an occasional reboot, and a boot loop
 * whenever anything else held internal RAM at the same moment. Link's
 * state leaves CONNECTING only once the session is up or the attempt
 * has failed and backed off, so wait for that; the cap keeps a gadget
 * on a dead network from sitting mute (local meeting recording still
 * needs its audio), and muse_audio_init retries a failed codec
 * bring-up as a second line of defence. */
static void wait_link_settled(void)
{
    const int64_t t0 = esp_timer_get_time();
    muse_link_state_t st = muse_link_state();
    while ((st == MUSE_LINK_BOOT || st == MUSE_LINK_CONNECTING)
           && esp_timer_get_time() - t0 < 15 * 1000 * 1000) {
        vTaskDelay(pdMS_TO_TICKS(50));
        st = muse_link_state();
    }
    ESP_LOGI(TAG, "audio init waited %lld ms for link (state %s, free internal %u)",
             (long long)((esp_timer_get_time() - t0) / 1000),
             muse_link_state_name(st),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

void muse_app_run(const muse_board_t *board)
{
    muse_board = board;
    ESP_LOGI(TAG, "board: %s", board->name);
    ESP_ERROR_CHECK(board->init());
    ESP_ERROR_CHECK(muse_settings_init());
    muse_settings_set_listener(on_setting);
    muse_state_init();
#if CONFIG_MUSE_WAKE
    /* Seamless wake's boot window: with the switch on, the
     * detector pipeline is built and held here — after the
     * settings load, before the UI starts (the frame library
     * rides the UI) and fragments PSRAM past what the arena
     * can claim whole at runtime. With the switch off this
     * holds nothing. See muse_wake_boot_reserve. */
    muse_wake_boot_reserve();
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    ESP_ERROR_CHECK(muse_review_init());
#endif
    muse_battery_init();
#if CONFIG_MUSE_LATIN_FONT
    muse_text_keep_latin();   /* before the first caption, so it keeps its accents */
#endif
    muse_state_set_caption("WAKING UP...");
    /* Before the UI: the touch boards' settings show Phone camera only when
     * a transport is there as they're built. Its server waits for Wi-Fi. */
#if CONFIG_MUSE_VIDEO_WIFI
    muse_video_wifi_start();
#endif
    ESP_ERROR_CHECK(muse_ui_start());
    ESP_LOGI(TAG, "UI built: free internal %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    QueueHandle_t q = xQueueCreate(16, sizeof(muse_input_event_t));
    ESP_ERROR_CHECK(muse_input_start(q));

    /* Let the boot animation (flame ignites, eyes open) play out. */
    vTaskDelay(pdMS_TO_TICKS(1400));
    if (!board->audio_init && !board->mic_init) {
        ESP_LOGI(TAG, "display-only board: no microphone or speaker");
        muse_state_set_mode(MUSE_MODE_IDLE);
        muse_state_set_caption("%s", "");
    } else {
        wait_link_settled();
        if (muse_voice_start(q) != ESP_OK) {
            ESP_LOGE(TAG, "voice pipeline unavailable");
        } else {
            muse_state_set_mode(MUSE_MODE_IDLE);
            muse_state_set_caption("%s", "");   /* the button icons say how to talk */
        }
    }

    /* Meeting storage prewarm, deliberately AFTER voice start: audio init
     * gets first claim on internal/DMA RAM (with the mount and its wear-
     * levelling buffers ahead of it, the I2S DMA allocation failed and
     * voice init crashed on the 1.75C). Still on this task's internal-RAM
     * stack, so the one-time first-boot format stays safe here. Failure
     * is fine — boards without a storage partition and a corrupt store
     * just make meeting mode report unavailable. */
    (void)muse_meeting_mount();

    muse_hatch_start();
    /* Home Link owns the radios; these just hand it the saved settings. */
    muse_wifi_apply();
    muse_ble_apply();
    ESP_LOGI(TAG, "ready: free heap %u internal, %u psram",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
