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

#include "muse_input.h"

#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#include "esp_sleep.h"
#endif

#include "muse_audio.h"
#include "muse_battery.h"
#include "muse_ble.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_console.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_menu.h"
#include "muse_settings.h"
#if !CONFIG_MUSE_UI_FREEINK
#include "muse_settings_ui.h"   /* LVGL only; e-paper builds use FreeInk */
#endif
#include "muse_imu.h"
#include "muse_standby_core.h"
#include "muse_state.h"
#include "muse_stt.h"
#include "muse_tts.h"
#include "muse_ui.h"
#include "muse_voice.h"
#ifdef CONFIG_MUSE_WAKE
#include "muse_wake.h"
#endif
#ifdef CONFIG_MUSE_WAKE_SPIKE
#include "muse_wakespike.h"
#endif
#ifdef CONFIG_MUSE_WAKE_SPIKE2
#include "muse_wakespike2.h"
#endif
#include "muse_wifi.h"
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#include "muse_wheel.h"
#endif
#if CONFIG_MUSE_WATCHER_CAMERA
#include "boards/watcher_camera.h"
#endif

static bool s_serial_confirm_swallow;
static atomic_uint s_touch_talk_events;

void muse_input_touch_talk(bool pressed)
{
    atomic_fetch_or(&s_touch_talk_events, pressed ? MUSE_BTN_TALK_PRESS : MUSE_BTN_TALK_RELEASE);
}

static const char *TAG = "muse_input";

#define POLL_MS 10
#define REST_POLL_MS 50        /* screen off and paused: still quick to wake */
#define REST_WAIT_MS 1000      /* paused, buttons that interrupt: the rest waits this long */
#define NAP_WAIT_MS 10000      /* ... and Wi-Fi napping */
#define POWER_MS 2000          /* refresh battery */
#define REST_POWER_MS 10000    /* ... while paused */
#define WIFI_NAP_MS (2 * 60 * 1000)   /* low power this long: Wi-Fi off until it ends */
#define DOUBLE_TICKS 35        /* 350 ms: a second aux press within this toggles phone setup */

#define GOODBYE_MS 1500        /* let the goodbye animation play */
#define HINT_TICKS 60          /* 0.6 s: warn that holding powers off */
#define LONG_TICKS 150         /* 1.5 s: power off */
#define SLEEP_CHECK_MS 100

#define SERIAL_RX 1024         /* the driver drops what doesn't fit, so a console line must */
#define SERIAL_LINE 1024
#define CHAT_MAX (192 * 1024)  /* a typed message, assembled from "chat+=" lines */

static QueueHandle_t s_queue;
static bool (*s_console_hook)(const char *line);
static TaskHandle_t s_input;
static bool s_talk_down;
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
static atomic_bool s_note_toggled;   /* a toggled voice note is recording, talk released */

void muse_input_note_toggled(bool on)
{
    atomic_store(&s_note_toggled, on);
}
#define NOTE_TOGGLED() atomic_load(&s_note_toggled)
#else
#define NOTE_TOGGLED() false
#endif
/* A push-to-talk press the voice task hasn't taken up yet: the speaker
 * button already ends the call it will start. Each such DOWN sets a mark of
 * its own and carries it; the voice task clears a mark only by that id, so
 * a press posted while it clears an older one keeps its mark. 0: none. */
static atomic_uint s_call_pending;
static atomic_uint s_mark_seq;
static atomic_uint s_call_epoch;
uint32_t muse_input_call_epoch(void) { return atomic_load(&s_call_epoch); }
void muse_input_clear_call_pending(uint32_t mark)
{
    if (mark) {
        atomic_compare_exchange_strong(&s_call_pending, &mark, 0);
    }
}
static bool s_cpu_low;      /* display stopped and the CPU allowed to sleep */
static volatile bool s_power_off_requested;
static bool s_cpu_pd;       /* muse_input_power_init() holds the CPU's retention memory */
#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_awake;   /* with s_cpu_pd: held whenever !s_cpu_low */
static bool s_awake_held;
#endif
static volatile bool s_nap_now;   /* ">nap": asleep, as if on battery, nap without waiting WIFI_NAP_MS */
static muse_standby_t s_standby;   /* the charging-upright standby decider (check_sleep) */
static volatile int s_standby_force;   /* ">standby=on/off": bench override, 0 = auto */
static bool s_standby_preview;   /* a forced standby ("Standby now") is holding */
static uint32_t s_preview_pokes; /* the poke count when it engaged: a move is the exit */
static bool s_slept_auto;   /* the current sleep is an auto-sleep: only those may wake into standby */

static void post(muse_ptt_t type, bool wake)
{
    muse_input_event_t ev = { .type = type, .wake = wake, .epoch = muse_input_call_epoch(),
                             .at_us = esp_timer_get_time() };
    bool pending = type == MUSE_PTT_DOWN && muse_voice_ptt_enabled() && !muse_voice_in_call();
    if (pending) {
        uint32_t mark;
        do {
            mark = atomic_fetch_add(&s_mark_seq, 1) + 1;
        } while (!mark);
        ev.mark = mark;
        atomic_store(&s_call_pending, mark);   /* before the send, so the speaker button sees it */
    }
    ESP_LOGI(TAG, "PTT %s%s", type == MUSE_PTT_DOWN ? "down" : type == MUSE_PTT_UP ? "up" : "end call",
             wake ? " (waking)" : "");
    if (xQueueSend(s_queue, &ev, pdMS_TO_TICKS(20)) != pdTRUE) {
        /* A lost edge cannot leave a live microphone open. Invalidate the
         * entire gesture, including queued older DOWNs, without another send. */
        atomic_fetch_add(&s_call_epoch, 1);
        atomic_store(&s_call_pending, 0);
        ESP_LOGW(TAG, "input queue full: call gesture invalidated");
    }
}

static bool update_power(void);

static void power_off(void)
{
    if (!muse_board->power_off) {
        return;   /* a physical switch powers it off */
    }
    ESP_LOGI(TAG, "shutting down");
    muse_voice_shutdown(3000);   /* bounded best effort; never drop power before requesting end-call */
    muse_state_set_asleep(false);
    update_power();
    muse_state_set_progress(0);
    muse_state_set_level(0);
    muse_state_set_mode(MUSE_MODE_OFF);
    muse_state_set_caption("GOODBYE!");
    vTaskDelay(pdMS_TO_TICKS(GOODBYE_MS));
#if CONFIG_PM_ENABLE
    /* Automatic light sleep leaves the timer armed, and a deep sleep would
     * wake on it at once (with s_cpu_pd light sleep stays configured). */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
#endif
    esp_err_t err = muse_board->power_off();
    /* Only reached if the board couldn't power off. */
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGE(TAG, "power-off failed (%s)", esp_err_to_name(err));
    muse_voice_cancel_shutdown();
    muse_state_set_mode(MUSE_MODE_IDLE);
    muse_state_set_caption("COULDN'T POWER OFF");
}

static void set_asleep(bool asleep, const char *why)
{
    if (asleep && NOTE_TOGGLED()) {
        return;   /* never hide a recording note */
    }
    if (asleep != muse_state_asleep()) {
        ESP_LOGI(TAG, "%s (%s)", asleep ? "sleeping" : "waking", why);
        muse_state_set_asleep(asleep);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        if (asleep) {
            muse_review_close();   /* auto-sleep too: waking shows the live caption */
        }
#endif
        if (s_input) {
            xTaskNotifyGive(s_input);   /* out of wait_buttons() */
        }
        if (!asleep && !muse_wifi_connected()) {
            muse_wifi_apply();   /* the screen says reconnecting: don't sit out the backoff */
        }
    }
}

static void toggle_phone_setup(void)
{
    bool on = !muse_settings_ble_on();
    ESP_LOGI(TAG, "phone setup %s", on ? "on" : "off");
    muse_settings_set_ble_on(on);
    muse_ble_status_t b;
    muse_ble_status(&b);
    if (on && b.name[0]) {
        /* The setup name stays up: it is the instruction for pairing. */
        muse_state_set_caption("PHONE SETUP: %s", b.name);
    } else if (on) {
        muse_state_set_caption("PHONE SETUP ON");
    } else {
        /* OFF is a confirmation, not a state worth keeping on screen. */
        muse_state_set_hint("PHONE SETUP OFF");
    }
}

/*
 * Aux button: short press sleeps, a 1.5 s hold powers off, any press wakes.
 * Two quick presses toggle BLE phone setup, so the sleep waits a moment to
 * see whether a second press follows.
 */
static void aux_button(bool pressed, bool edge)
{
    static int held;
    static bool swallow;
    static bool hinted;
    static int sleep_in;    /* ticks until a pending single press sleeps */
    static char saved_caption[64];
    static bool saved_hint;

    if (sleep_in && --sleep_in == 0) {
        set_asleep(true, muse_board->aux_button);
    }
    if (edge && pressed) {
        held = 0;
        hinted = false;
        swallow = muse_state_asleep();
        if (swallow) {
            set_asleep(false, muse_board->aux_button);
        } else if (sleep_in) {
            sleep_in = 0;
            swallow = true;
            toggle_phone_setup();
        }
        return;
    }
    if (pressed && !swallow) {
        if (!muse_board->power_off) {
            return;   /* no hold to power off: a press only sleeps */
        }
        held++;
        if (held == HINT_TICKS) {
            uint32_t v = UINT32_MAX;
            muse_state_caption(saved_caption, sizeof(saved_caption), &v);
            saved_hint = muse_state_hint_pending();
            muse_state_set_caption("HOLD TO POWER OFF");
            hinted = true;
        } else if (held == LONG_TICKS) {
            swallow = true;
            power_off();
        }
        return;
    }
    if (edge && !pressed && !swallow) {
        if (hinted) {
            /* Let go early: cancel, and put back what was there, a hint as a hint. */
            if (saved_hint) {
                muse_state_set_hint(saved_caption);
            } else {
                muse_state_set_caption("%s", saved_caption);
            }
        } else {
            sleep_in = DOUBLE_TICKS;
        }
    }
}

/* No touch: the aux button opens the menu and steps down it; any press wakes. */
static void menu_button(bool pressed, bool edge)
{
    if (!edge || !pressed) {
        return;
    }
    if (muse_state_asleep()) {
        set_asleep(false, muse_board->aux_button);
    } else if (!s_talk_down && !NOTE_TOGGLED()) {
        muse_state_poke();
        muse_menu_key(MUSE_MENU_DOWN);
    }
}

static void aux_key(bool pressed, bool edge)
{
    if (muse_board->touch) {
        aux_button(pressed, edge);
    } else {
        menu_button(pressed, edge);
    }
}

/* Talk button: push-to-talk, or Select while the menu is open. Asleep, the
 * press wakes and is posted as a waking one: muse_voice records only if it's
 * still held once awake. A display-only board (no audio_init or mic_init)
 * runs no voice task to take presses off the queue, so there the press only
 * wakes, selects or confirms pairing. */
static void talk_button(unsigned ev)
{
    bool talk_down = s_talk_down;
    bool voice = muse_board->audio_init || muse_board->mic_init;
    static bool swallow;
    /* A quick tap can latch press and release in the same poll, and a release
     * can land just before the next press; keep them ordered. */
    bool released = ev & MUSE_BTN_TALK_RELEASE;
    if ((talk_down || swallow) && released) {
        if (talk_down) {
            post(MUSE_PTT_UP, false);
        }
        talk_down = swallow = false;
        released = false;
    }
    if (!talk_down && !swallow && (ev & MUSE_BTN_TALK_PRESS)) {
        if (muse_link_talk_press()) {
            /* Confirmed a Muse app pairing (Link's setup button). */
            muse_state_poke();
            swallow = true;
        } else if (muse_state_asleep()) {
            set_asleep(false, muse_board->talk_button);
            if (voice) {
                post(MUSE_PTT_DOWN, true);
                talk_down = true;
            } else {
                swallow = true;
            }
        } else if (muse_menu_is_open()) {
            muse_state_poke();
            if (!muse_board->keyboard) muse_menu_key(MUSE_MENU_SELECT);
            swallow = true;
        } else if (voice) {
            post(MUSE_PTT_DOWN, false);
            talk_down = true;
        } else {
            muse_state_poke();
            swallow = true;
        }
    }
    if ((talk_down || swallow) && released) {
        if (talk_down) {
            post(MUSE_PTT_UP, false);
        }
        talk_down = swallow = false;
    }
    s_talk_down = talk_down;
}

/* Keyboard menus don't repurpose Space/GO as Select. Navigation wakes the
 * screen without accidentally changing a setting; Enter can confirm pairing. */
static void keyboard_buttons(unsigned ev)
{
    const unsigned mask = MUSE_BTN_UP | MUSE_BTN_DOWN | MUSE_BTN_LEFT |
                          MUSE_BTN_RIGHT | MUSE_BTN_ENTER | MUSE_BTN_ESCAPE;
    if (!(ev & mask) || s_talk_down || NOTE_TOGGLED()) return;
    if ((ev & MUSE_BTN_ENTER) && muse_link_talk_press()) {
        muse_state_poke();
        return;
    }
    if (muse_state_asleep()) {
        set_asleep(false, "keyboard");
        return;
    }
    muse_state_poke();
    if (ev & MUSE_BTN_ESCAPE) muse_menu_key(MUSE_MENU_BACK);
    else if (ev & MUSE_BTN_UP) muse_menu_key(MUSE_MENU_UP);
    else if (ev & MUSE_BTN_DOWN) muse_menu_key(MUSE_MENU_DOWN);
    else if (ev & MUSE_BTN_LEFT) muse_menu_key(MUSE_MENU_LEFT);
    else if (ev & MUSE_BTN_RIGHT) muse_menu_key(MUSE_MENU_RIGHT);
    else if (ev & MUSE_BTN_ENTER) muse_menu_key(MUSE_MENU_SELECT);
}

#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
static void watcher_buttons(unsigned ev)
{
    static muse_wheel_t wheel;
    bool down = wheel.down;
    if (ev & MUSE_BTN_TALK_PRESS) down = true;
    else if (ev & MUSE_BTN_TALK_RELEASE) down = false;   /* let go before the hold timer runs */
    bool confirmed = down && !wheel.down && muse_link_talk_press();
    bool asleep = muse_state_asleep();
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
#if CONFIG_MUSE_WATCHER_CAMERA
    static bool sleep_pending;
    static uint32_t sleep_deadline;
    if (confirmed) sleep_pending = false;
    if (sleep_pending && (int32_t)(now - sleep_deadline) >= 0) {
        sleep_pending = false;
        set_asleep(true, "wheel click");
        asleep = true;
    }
    if (down && !wheel.down && sleep_pending) {
        sleep_pending = false;
        confirmed = true;   /* consume the second click without starting a note */
        muse_review_close();
        ESP_LOGI(TAG, "wheel double-click: camera preview/shutter");
        watcher_camera_preview_toggle();
    }
#endif
    muse_wheel_action_t action = muse_wheel_update(&wheel, down, now, asleep, confirmed);
    if (confirmed) muse_state_poke();
    if (action == MUSE_WHEEL_WAKE) {
        set_asleep(false, "wheel click");
    } else if (action == MUSE_WHEEL_TALK_DOWN) {
        muse_review_close();
        talk_button(MUSE_BTN_TALK_PRESS);
    }
    if ((ev & MUSE_BTN_TALK_RELEASE) && wheel.down) {   /* pressed and let go in one poll */
        action = muse_wheel_update(&wheel, false, now, muse_state_asleep(), false);
    }
    if (action == MUSE_WHEEL_TALK_UP) {
        talk_button(MUSE_BTN_TALK_RELEASE);
    } else if (action == MUSE_WHEEL_SLEEP) {
        muse_review_close();
#if CONFIG_MUSE_WATCHER_CAMERA
        sleep_pending = true;
        sleep_deadline = now + 350;
#else
        set_asleep(true, "wheel click");
#endif
    }
    if ((ev & (MUSE_BTN_REVIEW_PREV | MUSE_BTN_REVIEW_NEXT)) && !wheel.down) {
#if CONFIG_MUSE_WATCHER_CAMERA
        sleep_pending = false;
#endif
        set_asleep(false, "wheel review");
        muse_state_poke();
        if (muse_review_step(ev & MUSE_BTN_REVIEW_NEXT ? 1 : -1)) {
            ESP_LOGI(TAG, "wheel: reviewing reply");
        } else if (muse_state_mode(NULL) == MUSE_MODE_IDLE) {
            muse_state_set_caption("NO REPLY YET");   /* not over an error or a turn's caption */
        }
    }
}
#endif

/* Pairing keeps the screen on; otherwise idle sleeps. The pairing
 * states all count, not just the confirm prompt: an unpaired gadget
 * that idle-sleeps keeps advertising (the controller works through
 * light sleep) but its ATT server stops answering (the host does
 * not), so the phone finds the gadget and then cannot pair with it —
 * Hugh hit exactly that after the 2026-11-20 unpair, and the bench
 * reproduced it (MTU exchange dead while asleep, alive once poked).
 * An unpaired gadget's only job is to be pairable, which is also
 * what the boot log promises ("always on while unpaired"). */
/* Publish the standby state the decider reached. Leaving standby
 * counts as activity — the idle countdown restarts from full — except
 * when the exit is a manual sleep: that exit is the sleep itself. */
static void standby_publish(bool on, bool poke)
{
    if (on == muse_state_standby()) {
        return;
    }
    muse_state_set_standby(on);
    ESP_LOGI(TAG, "standby %s (plugged in, upright: the screen stays on)", on ? "on" : "off");
    if (!on && poke) {
        muse_state_poke();
    }
}

/* Standby decision observability (Hugh, 2026-11-24: "sometimes it
 * never engages" — the entry chain gets a paper trail instead of
 * guesses). sdiag logs the decider's input mask and state whenever
 * the mask or the state changes, a heartbeat while it is arming,
 * and a "miss" line when the plain auto-sleep fires with the switch
 * on — the veto bits and the live tilt at that moment. Quiet
 * otherwise: a quiet idle gadget logs nothing. */
static uint8_t s_sdiag_mask = 0xFF;
static muse_standby_state_t s_sdiag_state = MUSE_STANDBY_OFF;
static uint32_t s_sdiag_hb_ms;
static bool s_sdiag_prompt_logged;

static void sdiag(const muse_standby_in_t *in, muse_standby_state_t st, uint32_t now_ms, bool wake)
{
    uint8_t mask = (in->plugged ? 1 : 0) | (in->upright ? 2 : 0) | (in->due ? 4 : 0)
                 | (in->active ? 8 : 0) | (in->asleep ? 16 : 0) | (wake ? 32 : 0);
    bool changed = mask != s_sdiag_mask || st != s_sdiag_state;
    if (!changed) {
        if (st != MUSE_STANDBY_HOLD || now_ms - s_sdiag_hb_ms < 5000) {
            return;
        }
    }
    s_sdiag_mask = mask;
    s_sdiag_state = st;
    s_sdiag_hb_ms = now_ms;
    float tilt = -1.0f;
    (void)muse_imu_tilt_deg(&tilt);
    ESP_LOGI(TAG, "sdiag P%d U%d D%d A%d S%d W%d tilt %.1f -> %s arm %u grace %u",
             in->plugged ? 1 : 0, in->upright ? 1 : 0, in->due ? 1 : 0,
             in->active ? 1 : 0, in->asleep ? 1 : 0, wake ? 1 : 0,
             (double)tilt, st == MUSE_STANDBY_ON ? "ON" : st == MUSE_STANDBY_HOLD ? "HOLD" : "OFF",
             s_standby.arm_valid ? now_ms - s_standby.arm_since : 0,
             s_standby.grace_valid ? now_ms - s_standby.grace_since : 0);
}

static void check_sleep(void)
{
    if (!muse_state_asleep()) {
        s_slept_auto = false;   /* any wake ends the auto-sleep's wake-into-standby offer */
    }
    /* "Standby now" (the Sleep page's preview button, or the bench's
     * ">standby=now"): consumed here, once. The branches below that
     * keep the screen for pairing or a call return before it is
     * acted on, so a request they drop is gone — it must not fire
     * later, stale — and the settings gate refuses it while the
     * feature is switched off. */
    bool standby_now = muse_state_take_standby_now();
    muse_ble_status_t ble;
    muse_ble_status(&ble);
    muse_link_state_t link = muse_link_state();
    bool prompt = ble.passkey || link == MUSE_LINK_CONFIRM
                  || link == MUSE_LINK_UNPAIRED || link == MUSE_LINK_PAIRING;
    if (prompt) {
        muse_standby_reset(&s_standby);
        s_standby_preview = false;
        standby_publish(false, false);
        if (!s_sdiag_prompt_logged) {
            s_sdiag_prompt_logged = true;
            ESP_LOGI(TAG, "sdiag veto=pairing-prompt (decider held reset while it lasts)");
        }
        set_asleep(false, "pairing");
        return;
    }
    s_sdiag_prompt_logged = false;
    if (muse_voice_in_call()) {
        muse_standby_reset(&s_standby);
        s_standby_preview = false;
        standby_publish(false, false);
        return;
    }
    if (!muse_settings_standby_on() && s_standby_force == 0) {
        /* Standby switched off on the Sleep settings page (Hugh,
         * 2026-11-23): the feature steps aside entirely — the sleep
         * below is a plain auto-sleep and no wake into standby is
         * offered on the other side of it. The bench force override
         * still outranks the setting: it exists to exercise the
         * decider itself, settings gate and all. */
        muse_standby_reset(&s_standby);
        s_standby_preview = false;
        standby_publish(false, false);
        int after_off = muse_settings_sleep_s();
        float mode_off;
        if (after_off && !muse_state_asleep() && muse_state_mode(&mode_off) == MUSE_MODE_IDLE
            && muse_state_idle_secs() > after_off) {
            set_asleep(true, "auto-sleep");
        }
        return;
    }
    int after = muse_settings_sleep_s();
    float mode_t;
    bool due = after && !muse_state_asleep() && muse_state_mode(&mode_t) == MUSE_MODE_IDLE
               && muse_state_idle_secs() > after;

    /* Charging-and-upright standby (Hugh, 2026-11-22): at the sleep
     * moment, a gadget that is plugged in and standing upright shows
     * the sleeping face at the standby brightness (a Sleep-page
     * percentage of the normal brightness, 50% by default) instead
     * of going dark.
     * The decider (muse_standby_core) wants the candidate held a few
     * seconds first; while it holds, this sleep waits — and if the
     * candidate breaks, the sleep below fires as it always did. A
     * recording in progress keeps the mode busy, so `due` never
     * arrives mid-recording. */
    bool was_on = muse_state_standby();
    bool asleep = muse_state_asleep();
    /* Wake-into-standby (2026-11-23 audit): a gadget that auto-slept
     * in the dark and is then plugged in and stood up has no other
     * way back — nothing wakes it for a charger — yet standby is
     * exactly where it belongs. So for an auto-sleep only, feed the
     * decider as if the sleep moment were still arriving; plugged +
     * upright held for the usual arming then engages it, and the
     * gadget is woken into it below. A manual sleep is fed as asleep:
     * Hugh put it to sleep on purpose, it stays dark. */
    bool wake_candidate = asleep && s_slept_auto;
    muse_standby_in_t in = {
        .plugged = muse_state_power().usb,
        .upright = muse_imu_upright(),
        .due = due || wake_candidate,
        .active = muse_state_recording(),
        .asleep = asleep && !wake_candidate,
    };
    if (s_standby_force > 0) {
        in.plugged = in.upright = in.due = true;   /* the bench has no hands to stand it up */
    } else if (s_standby_force < 0) {
        in.plugged = false;
    }
    /* The forced preview (Hugh, 2026-11-23): "Standby now", for a
     * gadget whose desk tilt never lines the natural candidate up.
     * Engaging ignores the plug and posture gates; while it holds,
     * those gates are fed as met, and `due` is fed as "no
     * interaction yet": the poke count recorded at entry is the
     * interaction test, so the tap that pressed the button (already
     * counted by then) does not end it, and the next tap or press
     * does. Leaving IDLE ends it too, as it does a natural standby.
     * Unplugging does not: looking at the effect is the point. An
     * active state or a sleep still ends it, through the decider. */
    if (standby_now && muse_settings_standby_on() && !in.active && !asleep) {
        muse_standby_force(&s_standby);
        s_standby_preview = true;
        s_preview_pokes = muse_state_poke_count();
        ESP_LOGI(TAG, "standby now: forced preview (plug and posture gates skipped)");
    }
    if (s_standby_preview) {
        in.plugged = true;
        in.upright = true;
        in.due = muse_state_poke_count() == s_preview_pokes
                 && muse_state_mode(NULL) == MUSE_MODE_IDLE;
    }
    muse_standby_state_t st = muse_standby_tick(&s_standby, &in, (uint32_t)(esp_timer_get_time() / 1000));
    sdiag(&in, st, (uint32_t)(esp_timer_get_time() / 1000), wake_candidate);
    if (s_standby_preview && st != MUSE_STANDBY_ON) {
        s_standby_preview = false;   /* the decider ended it: back to natural rules */
    }
    if (st == MUSE_STANDBY_ON && asleep) {
        set_asleep(false, "standby wake");   /* engaged in the dark: wake into it */
    }
    standby_publish(st == MUSE_STANDBY_ON, !in.asleep);
    if (st != MUSE_STANDBY_OFF) {
        return;   /* standby, or arming for it: not this sleep */
    }
    if (was_on) {
        /* Leaving standby poked the idle countdown (standby_publish),
         * but `due` was computed before the poke: sleeping on it here
         * would undo the restart the decider's contract promises.
         * The next ticks see the fresh countdown and sleep on time. */
        return;
    }
    if (due) {
        float tilt = -1.0f;
        (void)muse_imu_tilt_deg(&tilt);
        ESP_LOGI(TAG, "sdiag miss: plain auto-sleep with standby on (P%d U%d tilt %.1f)",
                 in.plugged ? 1 : 0, in.upright ? 1 : 0, (double)tilt);
        s_slept_auto = true;   /* only an auto-sleep may wake into standby */
        set_asleep(true, "auto-sleep");
    }
}

static void set_cpu_low(bool low)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = low ? CONFIG_XTAL_FREQ : CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .light_sleep_enable = low,
    };
    if (s_cpu_pd) {
        /* Light sleep stays configured: turning it off would free the
         * retention memory. The lock keeps the chip out of it instead, taken
         * before the full clock and let go only after the low one. */
        pm.light_sleep_enable = true;
        if (!low && !s_awake_held) {
            esp_pm_lock_acquire(s_awake);
            s_awake_held = true;
        }
    }
    esp_err_t err = esp_pm_configure(&pm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "power management: %s", esp_err_to_name(err));
    }
    if (s_cpu_pd && low && s_awake_held && err == ESP_OK) {
        esp_pm_lock_release(s_awake);
        s_awake_held = false;
    }
#else
    (void)low;
#endif
}

void muse_input_power_init(void)
{
#if CONFIG_PM_ENABLE && CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP
    esp_err_t err = esp_sleep_cpu_retention_init();
    if (err == ESP_OK) {
        err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "muse_awake", &s_awake);
    }
    if (err == ESP_OK) {
        esp_pm_lock_acquire(s_awake);
        s_awake_held = true;
        const esp_pm_config_t pm = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .light_sleep_enable = true,
        };
        err = esp_pm_configure(&pm);
    }
    s_cpu_pd = err == ESP_OK;
    if (!s_cpu_pd) {
        if (s_awake) {
            if (s_awake_held) {
                esp_pm_lock_release(s_awake);
                s_awake_held = false;
            }
            esp_pm_lock_delete(s_awake);
            s_awake = NULL;
        }
        esp_sleep_cpu_retention_deinit();
        ESP_LOGW(TAG, "CPU stays powered in light sleep: no retention memory (%s)", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "CPU powers down in light sleep: retention memory held");
    }
#endif
    muse_battery_note_cpu_pd(s_cpu_pd);
}

bool muse_input_cpu_pd(void)
{
    return s_cpu_pd;
}

/*
 * On battery with the screen dark and voice resting: stop the display and let
 * the CPU drop to the crystal clock and light-sleep between polls, or until a
 * button interrupts (wait_buttons). Returns true while the display is stopped.
 * With a USB host attached (">nap" on the bench) the CPU stays at full speed:
 * at the crystal clock a long line of serial output can stall the USB console
 * until the host reopens the port.
 */
static bool update_power(void)
{
    static bool paused;
    bool pause = muse_board->display_pause && muse_state_on_battery() && muse_state_asleep()
                 && muse_ui_dark() && muse_voice_resting();
    bool want_low = pause && !muse_console_host();
    if (pause == paused && want_low == s_cpu_low) {
        return paused;
    }
    if (pause && !paused) {
        muse_board->display_pause(true);
    }
    if (want_low != s_cpu_low) {
        set_cpu_low(want_low);
    }
    if (!pause && paused) {
        muse_board->display_pause(false);
    }
    paused = pause;
    s_cpu_low = want_low;
    ESP_LOGI(TAG, "%s", s_cpu_low ? "low power: display paused"
                        : paused  ? "display paused (USB host: CPU at full speed)"
                                  : "full power");
    return paused;
}

/*
 * Low power for WIFI_NAP_MS: Wi-Fi off, since keeping it associated costs
 * more than the rest of the chip. It rejoins when the screen wakes or USB
 * power arrives; meanwhile nothing reaches the device over the network.
 * Not while a voice note recorded offline waits to go (for a while). Returns
 * true while napping.
 */
static bool update_wifi_nap(TickType_t now, bool paused)
{
    static TickType_t low_since;
    static bool napping;
    if (!s_cpu_low) {
        low_since = now;
    }
    if (!muse_state_asleep() && s_nap_now) {
        s_nap_now = false;
        muse_state_set_as_if_battery(false);
    }
    bool nap = paused && !muse_voice_notes_waiting()
               && (s_nap_now || (s_cpu_low && now - low_since >= pdMS_TO_TICKS(WIFI_NAP_MS)));
    if (nap != napping) {
        napping = nap;
        ESP_LOGI(TAG, "Wi-Fi %s", nap ? "napping" : "waking");
        muse_wifi_nap(nap);
    }
    return napping;
}

/* Independent POWER never goes through PTT, AUX's menu or its setup double
 * click. LONG is supplied by the board only after a validated hold. */
static bool s_power_down, s_power_swallow;

static void power_release(void)
{
    if (!s_power_down) return;
    s_power_down = false;
    if (!s_power_swallow) set_asleep(true, muse_board->power_button);
    s_power_swallow = false;
}

static void dedicated_buttons(unsigned ev)
{
    bool release = (ev & MUSE_BTN_POWER_RELEASE) != 0;
    /* Preserve release-before-new-press ordering for latched boards. */
    if (s_power_down && release) {
        power_release();
        release = false;
    }
    if (!s_power_down && (ev & MUSE_BTN_POWER_PRESS)) {
        s_power_down = true;
        s_power_swallow = muse_state_asleep();
        muse_state_poke();
        if (s_power_swallow) set_asleep(false, muse_board->power_button);
    }
    if (s_power_down && !s_power_swallow && (ev & MUSE_BTN_POWER_LONG)) {
        s_power_swallow = true;   /* no sleep on release after shutdown/failure */
        if (s_talk_down) talk_button(MUSE_BTN_TALK_RELEASE);
        power_off();
    }
    if (release) power_release();
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
    /* In a push-to-talk call, or with its press still on the way, the speaker
     * button (blue) hangs up, on the press, and wakes the screen. A quick
     * second press just after doesn't toggle the speaker. If the hang-up
     * can't be queued, post() moves the input epoch, which ends the call. */
    static int ignore_in;
    if (ignore_in) --ignore_in;
    if (ev & MUSE_BTN_SPEAKER_PRESS) {
        if (muse_voice_in_call() || atomic_load(&s_call_pending)) {
            muse_state_poke();
            set_asleep(false, muse_board->speaker_button);
            post(MUSE_PTT_END_CALL, false);
            ignore_in = DOUBLE_TICKS;
            return;
        }
        if (ignore_in) {
            return;
        }
    }
#endif
    if (ev & MUSE_BTN_SPEAKER_PRESS) {
        muse_state_poke();
        if (muse_state_asleep()) {
            set_asleep(false, muse_board->speaker_button);   /* wake-only press */
        } else if (muse_state_mode(NULL) != MUSE_MODE_OFF) {
            bool on = !muse_settings_speaker_on();
            muse_settings_set_speaker_on(on);
            if (muse_state_mode(NULL) == MUSE_MODE_IDLE) {
                muse_state_set_hint(on ? "SPEAKER ON" : "SPEAKER OFF");
            }
        }
    }
}

static void input_task(void *arg)
{
    (void)arg;
    bool aux_down = false;
    bool paused = false;
    TickType_t checked = xTaskGetTickCount() - pdMS_TO_TICKS(SLEEP_CHECK_MS);
    TickType_t powered = xTaskGetTickCount() - pdMS_TO_TICKS(POWER_MS);

    for (;;) {
        unsigned ev = muse_board->poll_buttons() | atomic_exchange(&s_touch_talk_events, 0);
#if CONFIG_MUSE_VIDEO
        /* Any press leaves the video view (its release then does nothing). */
        const unsigned presses = MUSE_BTN_TALK_PRESS | MUSE_BTN_AUX_PRESS | MUSE_BTN_POWER_PRESS |
                                 MUSE_BTN_SPEAKER_PRESS | MUSE_BTN_UP | MUSE_BTN_DOWN | MUSE_BTN_LEFT |
                                 MUSE_BTN_RIGHT | MUSE_BTN_ENTER | MUSE_BTN_ESCAPE;
        if ((ev & presses) && muse_video_is_open()) {
            muse_video_close();
            ev &= ~(presses | MUSE_BTN_POWER_LONG);
        }
#endif
        if (ev & (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE)) {
            ESP_LOGI(TAG, "talk key:%s%s", ev & MUSE_BTN_TALK_PRESS ? " press" : "",
                     ev & MUSE_BTN_TALK_RELEASE ? " release" : "");
#if !CONFIG_MUSE_BOARD_SENSECAP_WATCHER
            talk_button(ev);
#endif
        }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        watcher_buttons(ev);
#endif
        keyboard_buttons(ev);
        dedicated_buttons(ev);
        /* A latched key (the 1.75's PMU) can report press and release in the
         * same poll, and a release can land just before the next press; keep
         * them ordered, as talk_button does. */
        bool aux_press = ev & MUSE_BTN_AUX_PRESS;
        bool aux_release = ev & MUSE_BTN_AUX_RELEASE;
        bool aux_edge = false;
        if (aux_down && aux_release) {
            aux_down = false;
            aux_release = false;
            aux_edge = true;
            aux_key(false, true);
        }
        if (!aux_down && aux_press) {
            aux_down = aux_edge = true;
            aux_key(true, true);
            if (aux_release) {
                aux_down = false;
                aux_key(false, true);
            }
        }
        if (!aux_edge) {
            aux_key(aux_down, false);
        }

        if (s_power_off_requested) {
            s_power_off_requested = false;
            power_off();
        }

        TickType_t now = xTaskGetTickCount();
        if (now - checked >= pdMS_TO_TICKS(SLEEP_CHECK_MS)) {
            checked = now;
            check_sleep();
        }

        if (now - powered >= pdMS_TO_TICKS(paused ? REST_POWER_MS : POWER_MS)) {
            powered = now;
            muse_power_t p = { .battery_pct = -1 };
            if (muse_board->read_power && muse_board->read_power(&p) == ESP_OK) {
                muse_state_set_power(&p);
                muse_battery_note_power(&p, muse_state_on_battery());
            }
        }

        paused = update_power();
        bool napping = update_wifi_nap(now, paused);
        muse_battery_note_state(muse_state_asleep(), s_cpu_low);
        /* Paused, anything but a button (a pairing prompt, an image) is
         * noticed within REST_WAIT_MS. Napping, nothing comes over the
         * network; USB power arriving is noticed within NAP_WAIT_MS. */
        if (paused && muse_board->wait_buttons) {
            muse_board->wait_buttons(napping ? NAP_WAIT_MS : REST_WAIT_MS);
        } else {
            vTaskDelay(pdMS_TO_TICKS(paused ? REST_POLL_MS : POLL_MS));
        }
    }
}

/* Reads the rest of a line into buf; false if it was too long (the rest is dropped). */
static bool read_line(char *buf, size_t cap)
{
    size_t len = 0;
    bool whole = true;
    uint8_t c;
    while (muse_console_getc(&c) && c != '\n') {
        if (c == '\r') {
            continue;
        }
        if (len < cap - 1) {
            buf[len++] = (char)c;
        } else {
            whole = false;
        }
    }
    buf[len] = '\0';
    return whole;
}

#if CONFIG_MUSE_HATCH
#define CHAT_OVER_SERIAL "true"

/*
 * "chat+=TEXT" adds a piece of a message and "chat=TEXT" adds the last piece
 * and sends it (TEXT escaped: \n \r \t \\). Every line is acknowledged, and the
 * host waits for that before the next: the driver drops what it has no room for.
 */
static char *s_chat;        /* the message so far */
static size_t s_chat_len;

static void chat_line(char *piece, bool last, bool whole)
{
    size_t n = muse_hatch_unescape(piece);
    if (!s_chat) {
        s_chat = heap_caps_malloc(CHAT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_chat_len = 0;
    }
    const char *err = !whole ? "LINE TOO LONG" : !s_chat ? "OUT OF MEMORY" : s_chat_len + n >= CHAT_MAX ? "TOO LONG" : NULL;
    if (err) {
        free(s_chat);
        s_chat = NULL;
        muse_hatch_console("error", err, NULL);
        return;
    }
    memcpy(s_chat + s_chat_len, piece, n);
    s_chat_len += n;
    s_chat[s_chat_len] = '\0';
    muse_hatch_console("ack", NULL, "\"bytes\":%u", (unsigned)s_chat_len);
    if (last) {
        muse_hatch_text_turn(s_chat);   /* frees it */
        s_chat = NULL;
    }
}

/* Drops a half-sent message and ends a typed turn. */
static void chat_cancel(void)
{
    free(s_chat);
    s_chat = NULL;
    muse_hatch_text_cancel();
}
#else
#define CHAT_OVER_SERIAL "false"   /* no PSRAM: replies come over Link, and only short ones */
#endif

/*
 * Bench: puts the face in a mode ("face=thinking") until the voice path or
 * another "face=" moves it on. "face=happy" goes back to idle with the happy
 * hop, as a finished turn does.
 */
static void set_face(const char *name)
{
    static const char *const modes[MUSE_MODE_COUNT] = {
        [MUSE_MODE_BOOT] = "boot",
        [MUSE_MODE_IDLE] = "idle",
        [MUSE_MODE_LISTENING] = "listening",
        [MUSE_MODE_THINKING] = "thinking",
        [MUSE_MODE_SPEAKING] = "speaking",
        [MUSE_MODE_ERROR] = "error",
        [MUSE_MODE_OFF] = "off",
    };
    muse_state_poke();
    bool happy = !strcmp(name, "happy");
    if (happy) {
        name = "idle";   /* where a finished turn hops to */
    }
    for (int m = 0; m < MUSE_MODE_COUNT; m++) {
        if (!strcmp(name, modes[m])) {
            muse_state_set_mode(MUSE_MODE_IDLE);   /* only idle leaves "off" */
            muse_state_set_mode((muse_mode_t)m);
            if (happy) {
                muse_state_make_happy();
            }
            return;
        }
    }
    printf("@face.error unknown face \"%s\": boot idle listening thinking speaking error off happy\n", name);
    fflush(stdout);
}

/*
 * Bench: switches the gadget mode ("mode=text") exactly as the quick
 * settings mode rows do — the same persisted setter, so the voice loop
 * picks the change up on its next pass. This is a test channel for
 * driving the mode switch without fingers; it adds no behaviour of
 * its own. Meeting mode was removed in 1123p: "meeting" is not a
 * name here, so mode=meeting falls into the unknown-mode error below
 * and the mode does not change.
 *
 * The voice mode's token is "talk": "call" is refused with a note,
 * because the realtime dial is sealed off (Hugh, 2026-11-22) while
 * the mode itself — hold to talk, spoken replies — stays offered.
 */
static void set_gadget_mode(const char *name)
{
    static const char *const names[MUSE_GADGET_MODE_COUNT] = {
        [MUSE_GADGET_MODE_CALL] = "talk",
        [MUSE_GADGET_MODE_TEXT] = "text",
    };
    muse_state_poke();
    if (!strcmp(name, "call")) {
        printf("@mode.error \"call\" (tap-to-call) is sealed (parked 2026-11-22); the voice mode is \"talk\": talk text\n");
        fflush(stdout);
        return;
    }
    for (int m = 0; m < MUSE_GADGET_MODE_COUNT; m++) {
        if (!strcmp(name, names[m])) {
            muse_settings_set_gadget_mode(m);
            printf("@mode %s\n", names[muse_settings_gadget_mode()]);
            fflush(stdout);
            return;
        }
    }
    printf("@mode.error unknown mode \"%s\": talk text\n", name);
    fflush(stdout);
}

/*
 * Console-only commands; false for setup commands. Their buffers are taken
 * per command: without PSRAM, static ones would hold internal RAM for good.
 */
static bool console_command(char *line, bool whole)
{
    if (whole && s_console_hook && s_console_hook(line)) {
        return true;
    }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    if (!strcmp(line, "review.next") || !strcmp(line, "review.prev")) {
        set_asleep(false, "reply review");
        muse_state_poke();
        muse_review_step(!strcmp(line, "review.next") ? 1 : -1);
        char page[MUSE_CAPTION_MAX];
        int at = 0, pages = 0;
        muse_review_page(page, sizeof(page), &at, &pages);
        printf("@review {\"page\":%d,\"pages\":%d}\n", at, pages);
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "review.close")) {
        muse_review_close();
        return true;
    }
#endif
#if CONFIG_MUSE_VIDEO
    /* The Phone camera item, for a bench without fingers: "video" opens the
     * view (asking the phone for a stream), "video=0" closes it. */
    if (!strcmp(line, "video") || !strcmp(line, "video=0")) {
        muse_state_poke();
        if (line[5]) {
            muse_video_close();
        } else {
            muse_video_open();
        }
        printf("@video %s\n", muse_video_is_open() ? "open" : "closed");
        fflush(stdout);
        return true;
    }
#endif
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    /* Mic bench: the raw dual-channel capture (a read-only diagnostic
     * that bypasses the read path). The NS / expander toggles that
     * used to sit here went away in 1123s with the processing itself. */
    if (!strncmp(line, "mic.raw=", 8)) {
        /* Serviced by the voice task when idle (it owns the mic),
         * like test.loopback — never read from this task. */
        muse_voice_request_raw_capture(atoi(line + 8));
        printf("@mic.raw queued\n");
        fflush(stdout);
        return true;
    }
    /* Send-path DSP bench (1123r): the A/B switch for the extra
     * noise-suppression stage on what notes and wake turns send.
     * Only flips a flag in muse_voice; take() applies it. */
    if (!strncmp(line, "send.dsp=", 9)) {
        muse_voice_send_dsp_set(line[9] == '1');
        printf("@send.dsp %s\n", line[9] == '1' ? "on" : "off");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "send.dsp")) {
        muse_voice_send_dsp_print_status();
        return true;
    }
#endif
#if CONFIG_MUSE_HATCH
    /* External transcription (1123t): the runtime override for the
     * MUSE_STT_API build config. RAM only; a reboot returns to the
     * configured selection. In a build without the feature the API
     * can never engage, and stt.show says so. */
    if (!strcmp(line, "stt=api")) {
        muse_stt_set_runtime(MUSE_STT_RUNTIME_API);
        muse_stt_print_status();
        return true;
    }
    if (!strcmp(line, "stt=platform")) {
        muse_stt_set_runtime(MUSE_STT_RUNTIME_PLATFORM);
        muse_stt_print_status();
        return true;
    }
    if (!strcmp(line, "stt=auto")) {
        muse_stt_set_runtime(MUSE_STT_RUNTIME_AUTO);
        muse_stt_print_status();
        return true;
    }
    if (!strcmp(line, "stt.show") || !strcmp(line, "stt")) {
        muse_stt_print_status();
        return true;
    }
    /* External speech (1123u): the runtime override for the
     * MUSE_TTS_API build config. RAM only; a reboot returns to the
     * configured selection. In a build without the feature the API
     * can never engage, and tts.show says so. */
    if (!strcmp(line, "tts=api")) {
        muse_tts_set_runtime(MUSE_TTS_RUNTIME_API);
        muse_tts_print_status();
        return true;
    }
    if (!strcmp(line, "tts=platform")) {
        muse_tts_set_runtime(MUSE_TTS_RUNTIME_PLATFORM);
        muse_tts_print_status();
        return true;
    }
    if (!strcmp(line, "tts=auto")) {
        muse_tts_set_runtime(MUSE_TTS_RUNTIME_AUTO);
        muse_tts_print_status();
        return true;
    }
    if (!strcmp(line, "tts.show") || !strcmp(line, "tts")) {
        muse_tts_print_status();
        return true;
    }
#endif
    if (!strncmp(line, "mode=", 5)) {
        set_gadget_mode(line + 5);
        return true;
    }
    if (!strcmp(line, "status")) {
        size_t cap = 1024;   /* long SSID, host and VM names escaped: past 512 */
        char *json = heap_caps_malloc(cap, MUSE_BIG_CAPS);
        if (json) {
            muse_ble_status_json(json, cap);
            printf("@status {\"board\":\"%s\",\"chat\":%s,\"device\":%s}\n", muse_board->name,
                   CHAT_OVER_SERIAL, json);
            fflush(stdout);
            free(json);
        }
        return true;
    }
    bool reset = !strcmp(line, "power.reset");
    if (reset || !strcmp(line, "power")) {
        if (reset) {
            muse_battery_reset();
        }
        const char *saved = muse_battery_saved_json();
        if (saved) {
            printf("@power.saved %s\n", saved);
        }
        size_t cap = 2048;   /* two dozen power locks */
        char *json = heap_caps_malloc(cap, MUSE_BIG_CAPS);
        if (json) {
            muse_battery_json(json, cap);
            printf("@power %s\n", json);
            free(json);
        }
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "nap")) {
        muse_state_set_as_if_battery(true);
        set_asleep(true, "serial");
        s_nap_now = true;
        return true;
    }
    if (!strcmp(line, "imu")) {
        /* The posture bench: raw acceleration in g (x toward the
         * face's bottom, y toward its right, z into the face) and the
         * latched verdict the standby decider sees. */
        float x, y, z;
        if (muse_imu_accel(&x, &y, &z)) {
            printf("@imu {\"x\":%.3f,\"y\":%.3f,\"z\":%.3f,\"upright\":%s}\n",
                   (double)x, (double)y, (double)z, muse_imu_upright() ? "true" : "false");
        } else {
            printf("@imu.error no IMU on this board\n");
        }
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "imu.tilt=", 9)) {
        /* The bench's posture synthesizer: feed the latch a still
         * sample at this tilt (degrees from upright) so the standby
         * entry cone can be swept hands-free; "off" (or any text)
         * hands the real sensor back. The latch and the decider
         * still run for real — only the sample is synthetic. */
        const char *v = line + 9;
        char *end = NULL;
        float deg = strtof(v, &end);
        if (end != v) {
            muse_imu_bench_tilt(deg);
            printf("@imu.tilt %.1f\n", (double)deg);
        } else {
            muse_imu_bench_tilt(-1.0f);
            printf("@imu.tilt off\n");
        }
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "standby=", 8)) {
        /* Bench override for the charging-upright standby: "on"
         * feeds the decider a plugged-in, upright, due candidate
         * (the bench has no hands); the active and asleep vetoes
         * still apply. "off" vetoes it, "auto" hands it back. */
        const char *v = line + 8;
        if (!strcmp(v, "on")) {
            s_standby_force = 1;
        } else if (!strcmp(v, "off")) {
            s_standby_force = -1;
        } else if (!strcmp(v, "auto")) {
            s_standby_force = 0;
        } else if (!strcmp(v, "now")) {
            /* The Sleep page's "Standby now" button, verbatim: the
             * same one-shot request, the same settings gate — the
             * bench proves the forced preview hands-free. */
            muse_state_request_standby_now();
        } else {
            printf("@standby.error on off auto now\n");
            fflush(stdout);
            return true;
        }
        printf("@standby.force %s\n", v);
        fflush(stdout);
        return true;
    }
#ifdef CONFIG_MUSE_WAKE
    if (!strncmp(line, "wake.", 5)) {
        /* Seamless wake (the shipped feature): stats/memprobe/
         * simulate/cutoff for the bench. See muse_wake.cpp. */
        return muse_wake_command(line + 5);
    }
#endif
#ifdef CONFIG_MUSE_WAKE_SPIKE
    if (!strncmp(line, "wake.", 5)) {
        /* Wake-word spike (bench overlay only): MultiNet English
         * feasibility — init/stats/memprobe/clean and the raw PCM
         * intake behind begin=. See muse_wakespike.c. */
        return muse_wakespike_command(line + 5);
    }
#endif
#ifdef CONFIG_MUSE_WAKE_SPIKE2
    if (!strncmp(line, "wake2.", 6)) {
        /* Wake-word spike 2 (bench overlay only): microWakeWord
         * tiny-model feasibility — init/stats/memprobe and the raw
         * PCM intake behind begin=. See muse_wakespike2.cpp. */
        return muse_wakespike2_command(line + 6);
    }
#endif
    if (!strncmp(line, "set.standby=", 12)) {
        /* The bench's handle on the real Sleep-page settings — the
         * same NVS-backed setters a finger drives — so the off gate
         * can be proven end to end without hands. */
        const char *v = line + 12;
        if (!strcmp(v, "on")) {
            muse_settings_set_standby_on(true);
        } else if (!strcmp(v, "off")) {
            muse_settings_set_standby_on(false);
        } else {
            printf("@set.standby.error on off\n");
            fflush(stdout);
            return true;
        }
        printf("@set.standby %s\n", v);
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.standbybr=", 14)) {
        muse_settings_set_standby_brightness(atoi(line + 14));
        printf("@set.standbybr %d\n", muse_settings_standby_brightness());
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.sleep=", 10)) {
        /* Same bench handle for the idle timer: the real NVS-backed
         * setter the Screen page's rows drive, so a changed timer
         * and its persistence are provable hands-free. */
        muse_settings_set_sleep_s(atoi(line + 10));
        printf("@set.sleep %d\n", muse_settings_sleep_s());
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.bright=", 11)) {
        /* Same bench handle for the screen brightness: the real
         * NVS-backed setter both settings sliders and the quick
         * tile drive, so a change, the panel following it and its
         * persistence are provable hands-free. */
        muse_settings_set_brightness(atoi(line + 11));
        printf("@set.bright %d\n", muse_settings_brightness());
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.speaker=", 12)) {
        /* Same bench handle for the speaker switch: the real
         * NVS-backed setter the Sound page's switch, the face's
         * hold-to-mute and the quick tile's toggle all drive, so
         * muting (and the volume surviving it) is provable
         * hands-free. */
        const char *v = line + 12;
        if (!strcmp(v, "on")) {
            muse_settings_set_speaker_on(true);
        } else if (!strcmp(v, "off")) {
            muse_settings_set_speaker_on(false);
        } else {
            printf("@set.speaker.error on off\n");
            fflush(stdout);
            return true;
        }
        printf("@set.speaker %s\n", v);
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.vol=", 8)) {
        /* Same bench handle for the volume: the real NVS-backed
         * setter both volume sliders drive. */
        muse_settings_set_volume(atoi(line + 8));
        printf("@set.vol %d\n", muse_settings_volume());
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.wake=", 9)) {
        /* Same bench handle for the seamless-wake switch: the real
         * NVS-backed setter the Wake page's switch drives. The
         * feature itself is not built yet — this proves the setting
         * and its persistence hands-free, nothing more. */
        const char *v = line + 9;
        if (!strcmp(v, "on")) {
            muse_settings_set_wake_on(true);
        } else if (!strcmp(v, "off")) {
            muse_settings_set_wake_on(false);
        } else {
            printf("@set.wake.error on off\n");
            fflush(stdout);
            return true;
        }
        printf("@set.wake %s\n", v);
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.follow=", 11)) {
        /* Same bench handle for the continuous-conversation
         * switch (1123y): the real NVS-backed setter the quick
         * tile's follow-up row drives. On: a reply opens the
         * follow-up window; off: one press, one sentence. */
        const char *v = line + 11;
        if (!strcmp(v, "on")) {
            muse_settings_set_followup_on(true);
        } else if (!strcmp(v, "off")) {
            muse_settings_set_followup_on(false);
        } else {
            printf("@set.follow.error on off\n");
            fflush(stdout);
            return true;
        }
        printf("@set.follow %s\n", v);
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.wakemode=", 13)) {
        /* Same bench handle for the wake mode (0 = fixed wake word,
         * 1 = hear Muse, then judge): the real NVS-backed setter
         * the Wake page's mode rows drive. */
        muse_settings_set_wake_mode(atoi(line + 13));
        printf("@set.wakemode %d\n", muse_settings_wake_mode());
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "set.wakeword=", 13)) {
        /* Same bench handle for the wake word (0 = Hello Muse,
         * 1 = Muse, hello, 2 = Hi Muse): the real NVS-backed
         * setter the Wake page's word rows drive. */
        muse_settings_set_wake_word(atoi(line + 13));
        printf("@set.wakeword %d\n", muse_settings_wake_word());
        fflush(stdout);
        return true;
    }
#if LV_USE_SNAPSHOT
    if (!strcmp(line, "ui.band")) {
        /* The LVGL task prints the dialog band's state (see
         * muse_ui_bench_band): conversation-band visibility and
         * caption diagnostics. */
        muse_ui_bench_band();
        return true;
    }
    if (!strcmp(line, "ui.page")) {
        /* The LVGL task prints the active tile (see
         * muse_ui_bench_page_probe): the standby page-restore check. */
        muse_ui_bench_page_probe();
        return true;
    }
    if (!strcmp(line, "ui.demo=1") || !strcmp(line, "ui.demo=0")) {
        muse_ui_bench_demo(!strcmp(line, "ui.demo=1"));
        return true;
    }
    if (!strcmp(line, "ui=settings") || !strcmp(line, "ui=face")) {
        muse_ui_bench_page(!strcmp(line, "ui=settings"));
        return true;
    }
    if (!strcmp(line, "ui=quick")) {
        muse_ui_bench_quick();
        return true;
    }
#if CONFIG_MUSE_HATCH
    if (!strncmp(line, "bench.reply=", 12)) {
        /* Bench only (1123y fixup 3): arms a synthetic reply
         * text the next spoken reply is judged by (see
         * muse_hatch_bench_reply), so the bench can prove the
         * closing sentence ends the chain without a live reply
         * saying it. One-shot; the judged text is never the
         * device's own words, and formal builds compile this
         * command away with the arm it drives. */
        printf(muse_hatch_bench_reply(line + 12) ? "@bench.reply armed\n"
                                                : "@bench.reply refused\n");
        fflush(stdout);
        return true;
    }
#endif
    if (!strncmp(line, "ui.settings=", 12)) {
        if (muse_settings_ui_bench_open(line + 12)) {
            muse_ui_bench_page(true);
        } else {
            printf("@ui.error unknown settings page \"%s\": home wifi muse ble sound sleep battery power wake\n", line + 12);
            fflush(stdout);
        }
        return true;
    }
#endif
    if (!strncmp(line, "face=", 5)) {
        set_face(line + 5);
        return true;
    }
    if (strncmp(line, "chat", 4) != 0) {
        return false;
    }
#if CONFIG_MUSE_HATCH
    if (!strcmp(line, "chat.cancel")) {
        chat_cancel();
        return true;
    }
    bool last = !strncmp(line, "chat=", 5);
    if (last || !strncmp(line, "chat+=", 6)) {
        chat_line(line + (last ? 5 : 6), last, whole);
        return true;
    }
    return false;
#else
    (void)whole;
    muse_hatch_console("error", "THIS BOARD CAN'T CHAT OVER SERIAL", NULL);
    return true;
#endif
}

/*
 * Bench testing over the USB cable: 'd' / 'u' act as the talk button going
 * down / up, so the voice path can be driven without a finger on the button;
 * like the real button, a 'd' press first confirms a pending pairing if one
 * is waiting (and then isn't a voice press at all);
 * 'm' plays a built-in MP3 through the reply decoder; 'a' / 's' press the
 * menu's Down / Select; 'p' sends a screenshot; 'z' / 'w' sleep and wake.
 * A line starting with '>' is a setup command, the same "key=value" text as
 * the BLE CMD characteristic, or one of the console's own: "status" prints
 * the device's state, "power" the battery meter (muse_battery.h) and
 * "power.reset" starts it over, "nap" sleeps and leaves Wi-Fi at once (as
 * two minutes asleep on battery would; 'w' rejoins), "face=" shows a face
 * (see set_face), "mode=" switches the gadget mode (see set_gadget_mode),
 * and "chat=" sends a typed message to Hatch (see chat_line
 * and tools/muse/chat.py).
 */
static void serial_task(void *arg)
{
    if (muse_console_install(SERIAL_RX) != ESP_OK) {
        vTaskDelete(NULL);
    }
    for (;;) {
        uint8_t c;
        if (!muse_console_getc(&c)) {
            continue;
        }
        if (c == 'm') {
            muse_voice_request_mp3test();
        } else if (c == 'a' || c == 's') {
            muse_state_poke();
            muse_menu_key(c == 'a' ? MUSE_MENU_DOWN : MUSE_MENU_SELECT);
        } else if (c == 'p') {
            muse_ui_request_snapshot();
        } else if (c == 'z' || c == 'w') {
            set_asleep(c == 'z', "serial");
        } else if (c == '>') {
            char *line = heap_caps_malloc(SERIAL_LINE, MUSE_BIG_CAPS);
            char none[1];   /* no room: the line is read and dropped */
            bool whole = read_line(line ? line : none, line ? SERIAL_LINE : sizeof(none));
            if (line && !console_command(line, whole)) {
                muse_ble_command(line);
            }
            free(line);
        } else if (c == 'd' || c == 'u') {
            muse_state_poke();
            if (c == 'd') {
                /* Mirror talk_button: a press first gets the chance to
                 * confirm a pending pairing; only if it doesn't is it a
                 * voice press. The matching 'u' of a consumed press is
                 * swallowed too. A fresh press supersedes a swallow whose
                 * release never arrived, so the flag can't go stale. */
                s_serial_confirm_swallow = false;
                if (muse_link_talk_press()) {
                    s_serial_confirm_swallow = true;
                } else {
                    post(MUSE_PTT_DOWN, false);
                }
            } else if (s_serial_confirm_swallow) {
                s_serial_confirm_swallow = false;
            } else {
                post(MUSE_PTT_UP, false);
            }
        }
    }
}

void muse_input_set_console_hook(bool (*hook)(const char *line))
{
    s_console_hook = hook;
}

esp_err_t muse_input_start(QueueHandle_t queue)
{
    s_queue = queue;
    if (xTaskCreate(input_task, "muse_input", 4096, NULL, 6, &s_input) != pdPASS) {
        return ESP_FAIL;
    }
    /* Bench-test and setup console; the input still works if it can't start. */
    xTaskCreate(serial_task, "muse_serial", 3584, NULL, 5, NULL);
#ifdef CONFIG_MUSE_WAKE
    muse_wake_autostart();
#endif
#ifdef CONFIG_MUSE_WAKE_SPIKE
    muse_wakespike_autostart();
#endif
#ifdef CONFIG_MUSE_WAKE_SPIKE2
    muse_wakespike2_autostart();
#endif
    return ESP_OK;
}

void muse_input_request_power_off(void)
{
    s_power_off_requested = true;
}
