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

/*
 * User settings, persisted in NVS. Setters save immediately and then notify the
 * change listener (from the caller's task), which applies the setting to the
 * hardware. Brightness, auto-sleep and the speaker are polled where they're used,
 * as is the reply text size, which notifies nothing.
 */

#define MUSE_SSID_MAX 32
#define MUSE_PASS_MAX 64
#define MUSE_HOST_MAX 63
#define MUSE_VM_MAX 63
#define MUSE_TOKEN_MAX 1023

#define MUSE_MIC_GAIN_MAX 36      /* dB; ES7210 PGA, applied in 3 dB steps */

typedef enum {
    MUSE_SETTING_VOLUME,
    MUSE_SETTING_SPEAKER,
    MUSE_SETTING_MIC_GAIN,
    MUSE_SETTING_BRIGHTNESS,
    MUSE_SETTING_SLEEP,
    MUSE_SETTING_WIFI,          /* on/off or credentials */
    MUSE_SETTING_BLE,
    MUSE_SETTING_HATCH,
    MUSE_SETTING_VOICE_NOTES,
    MUSE_SETTING_GADGET_MODE,
    MUSE_SETTING_LANG,
    MUSE_SETTING_STANDBY,      /* on/off or brightness: polled where used */
    MUSE_SETTING_WAKE,         /* on/off, mode or word: stored, not yet read */
    MUSE_SETTING_FOLLOWUP,     /* continuous conversation on/off: polled where used */
} muse_setting_t;

typedef void (*muse_setting_cb_t)(muse_setting_t what);

esp_err_t muse_settings_init(void);
void muse_settings_set_listener(muse_setting_cb_t cb);

int muse_settings_volume(void);         /* 0..100 */
bool muse_settings_speaker_on(void);    /* off: replies are shown, not played */
int muse_settings_mic_gain(void);       /* dB, 0..MUSE_MIC_GAIN_MAX */
int muse_settings_brightness(void);     /* 10..100 */
int muse_settings_sleep_s(void);        /* 0 = never */
/* Charging-upright standby (Sleep page): off disables the feature
 * entirely; the brightness is the percentage of the normal brightness
 * the sleeping face runs at while standby holds the screen on. */
bool muse_settings_standby_on(void);
int muse_settings_standby_brightness(void);   /* 10..100 */
/* Seamless wake (Hugh, 2026-11-24 settings; feature in 1123o,
 * 2026-11-25). The mode says what a detection does: WORD (0) =
 * wake at once and take the next sentence as a turn; JUDGE (1) =
 * record the next sentence and let Muse judge whether it was
 * meant for the gadget before anything is said back. The wake
 * word is fixed — "Hi Muse", the one trained model — so the
 * stored wake_word value is legacy: kept in NVS so old saves load
 * unchanged, read by nothing. */
enum { MUSE_WAKE_MODE_WORD, MUSE_WAKE_MODE_JUDGE, MUSE_WAKE_MODE_COUNT };
enum { MUSE_WAKE_WORD_HELLO, MUSE_WAKE_WORD_MUSE_HELLO, MUSE_WAKE_WORD_HI, MUSE_WAKE_WORD_COUNT };
bool muse_settings_wake_on(void);   /* default off */
int muse_settings_wake_mode(void);
int muse_settings_wake_word(void);
/* Continuous conversation (1123y): after a spoken reply, keep
 * listening for the next sentence (the follow-up window) instead
 * of ending the turn. On is the conversation Hugh has; off is
 * one press, one sentence. The stored value rules at run time;
 * its factory default is seeded by CONFIG_MUSE_FOLLOWUP_WINDOW
 * (the formal build seeds off, the bench build on). */
bool muse_settings_followup_on(void);
void muse_settings_set_followup_on(bool on);
/* Reply text size on small screens with full-screen replies. */
enum { MUSE_TEXT_SMALL, MUSE_TEXT_MEDIUM, MUSE_TEXT_LARGE };
int muse_settings_text_size(void);
bool muse_settings_wifi_on(void);
bool muse_settings_ble_on(void);
/* StopWatch: false selects realtime PTT; true selects voice notes only. */
bool muse_settings_voice_notes(void);
void muse_settings_set_voice_notes(bool on);
/* The gadget's reply mode (project V1 mode switch), kept across
 * restarts: CALL = tap for a live voice call, hold for a voice note,
 * replies spoken; TEXT = voice notes only, replies shown and never
 * played. (Meeting mode was removed in 1123p; a stored MEETING value
 * clamps to TEXT on load, like any out-of-range value.) */
enum { MUSE_GADGET_MODE_CALL, MUSE_GADGET_MODE_TEXT, MUSE_GADGET_MODE_COUNT };
int muse_settings_gadget_mode(void);
void muse_settings_set_gadget_mode(int mode);

/* The screen's language (project V1.1 fix2): English or Chinese, switchable
 * at run time in Settings and kept across restarts. Chinese applies only
 * where a translation exists and a font can draw it (muse_lang_zh.c, the
 * touch settings pages); anything else stays English. The default is
 * Chinese when the build carries the Chinese tables
 * (CONFIG_MUSE_GADGET_ZH), English otherwise. */
enum { MUSE_LANG_EN, MUSE_LANG_ZH, MUSE_LANG_COUNT };
int muse_settings_lang(void);
void muse_settings_set_lang(int lang);

void muse_settings_wifi(char ssid[MUSE_SSID_MAX + 1], char pass[MUSE_PASS_MAX + 1]);
void muse_settings_hatch_host(char out[MUSE_HOST_MAX + 1]);
void muse_settings_hatch_vm(char out[MUSE_VM_MAX + 1]);
void muse_settings_hatch_token(char out[MUSE_TOKEN_MAX + 1]);
size_t muse_settings_hatch_token_len(void);

void muse_settings_set_volume(int pct);
void muse_settings_set_speaker_on(bool on);
void muse_settings_set_mic_gain(int db);
void muse_settings_set_brightness(int pct);
void muse_settings_set_sleep_s(int secs);
void muse_settings_set_standby_on(bool on);
void muse_settings_set_standby_brightness(int pct);
void muse_settings_set_wake_on(bool on);
void muse_settings_set_wake_mode(int mode);
void muse_settings_set_wake_word(int word);
void muse_settings_set_text_size(int size);
void muse_settings_set_wifi_on(bool on);
void muse_settings_set_ble_on(bool on);
/* A network name is remembered first among the saved ones and joined now;
 * an empty ssid forgets every saved network. */
void muse_settings_set_wifi(const char *ssid, const char *pass);
void muse_settings_set_hatch_host(const char *host);
void muse_settings_set_hatch_vm(const char *vm);
/* append=true adds to the stored token (for chunked BLE writes). */
esp_err_t muse_settings_set_hatch_token(const char *token, bool append);
