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

#include "muse_settings.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "muse_link.h"

static const char *TAG = "muse_settings";

#define NS "muse"
#define DEFAULT_HOST "hatch.metaaivm.com"

static struct {
    uint8_t volume;
    bool speaker_on;
    uint8_t mic_gain;
    uint8_t brightness;
    uint16_t sleep_s;
    bool standby_on;
    uint8_t standby_bright;
    bool wake_on;
    uint8_t wake_mode;
    uint8_t wake_word;
    bool followup_on;
    uint8_t text_size;
    bool wifi_on;
    bool ble_on;
    uint8_t gadget_mode;
    uint8_t lang;
    char ssid[MUSE_SSID_MAX + 1];
    char pass[MUSE_PASS_MAX + 1];
    char host[MUSE_HOST_MAX + 1];
    char vm[MUSE_VM_MAX + 1];
    char token[MUSE_TOKEN_MAX + 1];
} s = {
    .volume = CONFIG_MUSE_DEFAULT_VOLUME,
    .speaker_on = true,
    .mic_gain = 30,
    .brightness = 100,
    .sleep_s = 120,
    .standby_on = true,
    .standby_bright = 20,   /* Hugh, 2026-11-24: 10% is too dark on this panel */
    .wake_on = false,   /* seamless wake starts off; its settings predate the feature */
#if CONFIG_MUSE_FOLLOWUP_WINDOW
    .followup_on = true,   /* factory seed only (1123y): a stored value, once
                            * saved, rules; the bench build seeds the window
                            * on, the formal build (symbol unset) off */
#endif
    .wake_mode = MUSE_WAKE_MODE_WORD,
    .wake_word = MUSE_WAKE_WORD_HELLO,
    .text_size = MUSE_TEXT_MEDIUM,
    .wifi_on = true,
#if CONFIG_MUSE_GADGET_ZH
    .lang = MUSE_LANG_ZH,   /* builds with the Chinese tables start in Chinese */
#endif
    .host = DEFAULT_HOST,
};

static SemaphoreHandle_t s_lock;
/* StopWatch samples this at the next press, never during an active call. */
static atomic_bool s_voice_notes;
static nvs_handle_t s_nvs;
static muse_setting_cb_t s_listener;

#define LOCKED(body) do { xSemaphoreTake(s_lock, portMAX_DELAY); body; xSemaphoreGive(s_lock); } while (0)

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Missing keys leave the default in place. */
static void load_str(const char *key, char *out, size_t len)
{
    size_t n = len;
    nvs_get_str(s_nvs, key, out, &n);
}

static void load_u8(const char *key, uint8_t *out)
{
    nvs_get_u8(s_nvs, key, out);
}

static void save_u8(const char *key, uint8_t v)
{
    nvs_set_u8(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void save_str(const char *key, const char *v)
{
    nvs_set_str(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void notify(muse_setting_t what)
{
    if (s_listener) {
        s_listener(what);
    }
}

esp_err_t muse_settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS layout changed, erasing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    s_lock = xSemaphoreCreateMutex();
    err = nvs_open(NS, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t b;
    load_u8("volume", &s.volume);
    if (nvs_get_u8(s_nvs, "speaker", &b) == ESP_OK) {
        s.speaker_on = b;
    }
    load_u8("mic_gain", &s.mic_gain);
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
    if (nvs_get_u8(s_nvs, "voice_notes", &b) == ESP_OK) {
        atomic_store(&s_voice_notes, b != 0);
    }
#endif
    load_u8("bright", &s.brightness);
    nvs_get_u16(s_nvs, "sleep_s", &s.sleep_s);
    if (nvs_get_u8(s_nvs, "stby_on", &b) == ESP_OK) {
        s.standby_on = b;
    }
    load_u8("stby_br", &s.standby_bright);
    if (nvs_get_u8(s_nvs, "wake_on", &b) == ESP_OK) {
        s.wake_on = b;
    }
    load_u8("wake_mode", &s.wake_mode);
    load_u8("wake_word", &s.wake_word);
    if (nvs_get_u8(s_nvs, "follow_on", &b) == ESP_OK) {
        s.followup_on = b;
    }
    load_u8("text_size", &s.text_size);
    if (nvs_get_u8(s_nvs, "wifi_on", &b) == ESP_OK) {
        s.wifi_on = b;
    }
    if (nvs_get_u8(s_nvs, "ble_on", &b) == ESP_OK) {
        s.ble_on = b;
    }
    load_u8("gmode", &s.gadget_mode);
    load_u8("lang", &s.lang);
    load_str("ssid", s.ssid, sizeof(s.ssid));
    load_str("pass", s.pass, sizeof(s.pass));
    load_str("host", s.host, sizeof(s.host));
    load_str("vm", s.vm, sizeof(s.vm));
    load_str("token", s.token, sizeof(s.token));

    s.volume = clampi(s.volume, 0, 100);
    s.gadget_mode = clampi(s.gadget_mode, 0, MUSE_GADGET_MODE_COUNT - 1);
    s.lang = clampi(s.lang, 0, MUSE_LANG_COUNT - 1);
    s.mic_gain = clampi(s.mic_gain, 0, MUSE_MIC_GAIN_MAX);
    s.brightness = clampi(s.brightness, 10, 100);
    s.standby_bright = clampi(s.standby_bright, 10, 100);
    s.wake_mode = clampi(s.wake_mode, 0, MUSE_WAKE_MODE_COUNT - 1);
    s.wake_word = clampi(s.wake_word, 0, MUSE_WAKE_WORD_COUNT - 1);
    s.text_size = clampi(s.text_size, MUSE_TEXT_SMALL, MUSE_TEXT_LARGE);

    /* One-time migration (2026-11-16): a stored mic gain above the 30 dB
     * factory default — one device sat at the 36 dB ceiling — leaves the
     * noise floor high and the clipping headroom thin, which reads as
     * muddy recordings. Pull any stored value above 30 back to 30, once:
     * the marker key makes it strictly one-shot, so whatever the user
     * picks on the slider afterwards is respected. */
    uint8_t mig;
    if (nvs_get_u8(s_nvs, "micgain_mig", &mig) != ESP_OK) {
        if (s.mic_gain > 30) {
            ESP_LOGW(TAG, "mic gain migration: stored %d dB pulled back to 30 dB (one-time)", s.mic_gain);
            s.mic_gain = 30;
            save_u8("mic_gain", s.mic_gain);
        }
        save_u8("micgain_mig", 1);
    }
    ESP_LOGI(TAG, "vol %d%s, mic %d dB, bright %d, sleep %ds, wifi %s (%s), ble %s, muse %s, wake %s mode %d word %d, follow %s",
             s.volume, s.speaker_on ? "" : " (speaker off)", s.mic_gain, s.brightness, s.sleep_s, s.wifi_on ? "on" : "off",
             "network saved by Link", s.ble_on ? "on" : "off", s.token[0] ? "token set" : "no token",
             s.wake_on ? "on" : "off", s.wake_mode, s.wake_word, s.followup_on ? "on" : "off");
    return ESP_OK;
}

void muse_settings_set_listener(muse_setting_cb_t cb)
{
    s_listener = cb;
}

int muse_settings_volume(void) { return s.volume; }
bool muse_settings_speaker_on(void) { return s.speaker_on; }
int muse_settings_mic_gain(void) { return s.mic_gain; }
int muse_settings_brightness(void) { return s.brightness; }
int muse_settings_sleep_s(void) { return s.sleep_s; }
bool muse_settings_standby_on(void) { return s.standby_on; }
int muse_settings_standby_brightness(void) { return s.standby_bright; }
bool muse_settings_wake_on(void) { return s.wake_on; }
int muse_settings_wake_mode(void) { return s.wake_mode; }
int muse_settings_wake_word(void) { return s.wake_word; }
int muse_settings_text_size(void) { return s.text_size; }
bool muse_settings_wifi_on(void) { return s.wifi_on; }
bool muse_settings_ble_on(void) { return s.ble_on; }
bool muse_settings_voice_notes(void) { return atomic_load(&s_voice_notes); }
int muse_settings_gadget_mode(void) { return s.gadget_mode; }

void muse_settings_set_gadget_mode(int mode)
{
    s.gadget_mode = clampi(mode, 0, MUSE_GADGET_MODE_COUNT - 1);
    save_u8("gmode", s.gadget_mode);
    notify(MUSE_SETTING_GADGET_MODE);
}

int muse_settings_lang(void) { return s.lang; }

void muse_settings_set_lang(int lang)
{
    s.lang = clampi(lang, 0, MUSE_LANG_COUNT - 1);
    save_u8("lang", s.lang);
    notify(MUSE_SETTING_LANG);
}

void muse_settings_set_voice_notes(bool on)
{
    atomic_store(&s_voice_notes, on);
    save_u8("voice_notes", on);
    notify(MUSE_SETTING_VOICE_NOTES);
}

/* Home Link owns the saved networks (this is the first); the local copy is only a fallback. */
void muse_settings_wifi(char ssid[MUSE_SSID_MAX + 1], char pass[MUSE_PASS_MAX + 1])
{
    if (muse_link_wifi_get(ssid, pass)) {
        return;
    }
    LOCKED({
        strlcpy(ssid, s.ssid, MUSE_SSID_MAX + 1);
        if (pass) {
            strlcpy(pass, s.pass, MUSE_PASS_MAX + 1);
        }
    });
}

void muse_settings_hatch_host(char out[MUSE_HOST_MAX + 1])
{
    LOCKED(strlcpy(out, s.host, MUSE_HOST_MAX + 1));
}

void muse_settings_hatch_vm(char out[MUSE_VM_MAX + 1])
{
    LOCKED(strlcpy(out, s.vm, MUSE_VM_MAX + 1));
}

void muse_settings_hatch_token(char out[MUSE_TOKEN_MAX + 1])
{
    LOCKED(strlcpy(out, s.token, MUSE_TOKEN_MAX + 1));
}

size_t muse_settings_hatch_token_len(void)
{
    size_t n;
    LOCKED(n = strlen(s.token));
    return n;
}

void muse_settings_set_volume(int pct)
{
    s.volume = clampi(pct, 0, 100);
    save_u8("volume", s.volume);
    notify(MUSE_SETTING_VOLUME);
}

void muse_settings_set_speaker_on(bool on)
{
    s.speaker_on = on;
    save_u8("speaker", on);
    notify(MUSE_SETTING_SPEAKER);
}

void muse_settings_set_mic_gain(int db)
{
    s.mic_gain = clampi(db, 0, MUSE_MIC_GAIN_MAX);
    save_u8("mic_gain", s.mic_gain);
    notify(MUSE_SETTING_MIC_GAIN);
}

void muse_settings_set_brightness(int pct)
{
    s.brightness = clampi(pct, 10, 100);
    save_u8("bright", s.brightness);
    notify(MUSE_SETTING_BRIGHTNESS);
}

void muse_settings_set_sleep_s(int secs)
{
    s.sleep_s = clampi(secs, 0, 3600);
    nvs_set_u16(s_nvs, "sleep_s", s.sleep_s);
    nvs_commit(s_nvs);
    notify(MUSE_SETTING_SLEEP);
}

void muse_settings_set_standby_on(bool on)
{
    s.standby_on = on;
    save_u8("stby_on", on);
    notify(MUSE_SETTING_STANDBY);
}

void muse_settings_set_standby_brightness(int pct)
{
    s.standby_bright = clampi(pct, 10, 100);
    save_u8("stby_br", s.standby_bright);
    notify(MUSE_SETTING_STANDBY);
}

/* Stored only, for now: no listener acts on MUSE_SETTING_WAKE and
 * nothing polls these yet — the wake round reads them when it lands. */
void muse_settings_set_wake_on(bool on)
{
    s.wake_on = on;
    save_u8("wake_on", on);
    notify(MUSE_SETTING_WAKE);
}

void muse_settings_set_wake_mode(int mode)
{
    s.wake_mode = clampi(mode, 0, MUSE_WAKE_MODE_COUNT - 1);
    save_u8("wake_mode", s.wake_mode);
    notify(MUSE_SETTING_WAKE);
}

void muse_settings_set_wake_word(int word)
{
    s.wake_word = clampi(word, 0, MUSE_WAKE_WORD_COUNT - 1);
    save_u8("wake_word", s.wake_word);
    notify(MUSE_SETTING_WAKE);
}

bool muse_settings_followup_on(void) { return s.followup_on; }

void muse_settings_set_followup_on(bool on)
{
    s.followup_on = on;
    save_u8("follow_on", on);
    notify(MUSE_SETTING_FOLLOWUP);
}

void muse_settings_set_text_size(int size)
{
    s.text_size = clampi(size, MUSE_TEXT_SMALL, MUSE_TEXT_LARGE);
    save_u8("text_size", s.text_size);   /* the UI polls it */
}

void muse_settings_set_wifi_on(bool on)
{
    s.wifi_on = on;
    save_u8("wifi_on", on);
    notify(MUSE_SETTING_WIFI);
}

void muse_settings_set_ble_on(bool on)
{
    s.ble_on = on;
    save_u8("ble_on", on);
    notify(MUSE_SETTING_BLE);
}

void muse_settings_set_wifi(const char *ssid, const char *pass)
{
    if (muse_link_wifi_set(ssid ? ssid : "", ssid && ssid[0] && pass ? pass : "")) {
        ESP_LOGI(TAG, "wifi network: %s", ssid && ssid[0] ? ssid : "(all forgotten)");
        notify(MUSE_SETTING_WIFI);
        return;
    }
    LOCKED({
        strlcpy(s.ssid, ssid ? ssid : "", sizeof(s.ssid));
        strlcpy(s.pass, s.ssid[0] && pass ? pass : "", sizeof(s.pass));
        save_str("ssid", s.ssid);
        save_str("pass", s.pass);
    });
    ESP_LOGI(TAG, "wifi network: %s", s.ssid[0] ? s.ssid : "(forgotten)");
    notify(MUSE_SETTING_WIFI);
}

void muse_settings_set_hatch_host(const char *host)
{
    LOCKED({
        strlcpy(s.host, host && host[0] ? host : DEFAULT_HOST, sizeof(s.host));
        save_str("host", s.host);
    });
    notify(MUSE_SETTING_HATCH);
}

void muse_settings_set_hatch_vm(const char *vm)
{
    LOCKED({
        strlcpy(s.vm, vm ? vm : "", sizeof(s.vm));
        save_str("vm", s.vm);
    });
    notify(MUSE_SETTING_HATCH);
}

esp_err_t muse_settings_set_hatch_token(const char *token, bool append)
{
    esp_err_t err = ESP_OK;
    LOCKED({
        size_t have = append ? strlen(s.token) : 0;
        size_t add = strlen(token ? token : "");
        if (have + add > MUSE_TOKEN_MAX) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            memcpy(s.token + have, token, add);
            s.token[have + add] = '\0';
            save_str("token", s.token);
        }
    });
    if (err == ESP_OK) {
        notify(MUSE_SETTING_HATCH);
    }
    return err;
}
