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

#include "muse_settings_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_ESP_HOSTED_ENABLED
#include "esp_wifi.h"
#endif

#include "muse_audio.h"
#include "muse_battery.h"
#include "muse_ble.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_gesture.h"
#include "muse_input.h"
#include "muse_keypad.h"
#include "muse_link.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_text.h"
#include "muse_ui.h"
#include "muse_voice.h"
#if CONFIG_MUSE_WAKE
#include "muse_wake.h"
#endif
#include "muse_wifi.h"
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif

/* Keep content in a column that stays inside a round panel (and fits a 368 px one). */
#define LIST_W 330
#define LIST_TOP 84
#define ROW_H 58
/* Minimal-face boards (only the 1.75C sets the flag) carry fixed chrome
 * at the top of the screen itself — in muse_ui.c the ring, the battery
 * arc and the status row are parented to the screen, above the
 * tileview, and reach down to about y=50 over both tiles. Pages start
 * lower there so their titles, back arrows and lists clear it; the
 * text-entry page starts higher up the screen, so it moves further. */
#define MINIMAL_CHROME_TOP 22
#define MINIMAL_TEXT_TOP 38
/* A round screen under 300 px (1.28", 240 px) gets a narrower column of
 * shorter rows in smaller type, kept inside the circle. */
#define TINY_LIST_W 180
#define TINY_LIST_TOP 46
#define TINY_ROW_H 40
/* The back arrow's button, from the top centre: low and in enough that the
 * whole glyph stays inside a 240 px circle, left of the title. */
#define TINY_BACK_W 40
#define TINY_BACK_H 36
#define TINY_BACK_X (-62)
#define TINY_BACK_Y 16
#define MAX_APS 12

#define COLOR_TEXT 0xf2efff
#define COLOR_DIM 0x8e8e93          /* iOS secondary-label grey (was a purple-grey) */
#define COLOR_CARD 0x1c1c1e         /* iOS grouped-list surface (was dark purple) */
#define COLOR_CARD_PRESSED 0x2c2c2e
#define COLOR_ACCENT 0xa77dff
#define COLOR_OK 0x6ff0bf
#define COLOR_WARN 0xffb45c
#define COLOR_DANGER 0xff5c5c
#define COLOR_SEP 0x38383a          /* hairline between grouped rows */
#define COLOR_IOS_BLUE 0x0a84ff     /* switches on, checkmarks: iOS control blue */
#define COLOR_CHEVRON 0x48484a      /* the nav chevron's quiet grey */
#define COLOR_SWITCH_OFF 0x39393d   /* iOS switch track, off */
#define COLOR_SLIDER_TRACK 0x3a3a3c /* iOS slider track on dark */

typedef void (*text_done_cb_t)(const char *text);

/* The screen size the text page is scaled to (see text_px). */
static int s_text_scale = 466;
static bool s_tiny;   /* round and under 300 px: see TINY_LIST_W */
static lv_obj_t *s_tile;
static lv_obj_t *s_current;
static lv_obj_t *s_home, *s_wifi, *s_hatch, *s_ble, *s_sound, *s_wake, *s_sleep, *s_battery, *s_power, *s_text;
#if CONFIG_MUSE_CJK_FONT
static lv_obj_t *s_lang;   /* the language page (a build without the CJK font has nothing to switch) */
#endif

/*
 * Only home is kept. A sub-page is built when it opens and deleted on the way
 * back, so only the one on screen holds RAM: all of them at once cost ~50 KB,
 * which a board without PSRAM needs for Link's session.
 */
typedef struct {
    lv_obj_t **obj;
    void (*build)(lv_obj_t *tile);
} page_t;

/* Home values. */
static lv_obj_t *s_home_wifi, *s_home_hatch, *s_home_ble, *s_home_sound, *s_home_wake, *s_home_sleep, *s_home_battery, *s_about;
#if CONFIG_MUSE_CJK_FONT
static lv_obj_t *s_home_lang;
#endif
#if CONFIG_MUSE_VIDEO
static lv_obj_t *s_home_camera;
#endif

/* Wi-Fi page. */
static lv_obj_t *s_wifi_sw, *s_wifi_status, *s_wifi_saved, *s_wifi_saved_hdr, *s_wifi_scan_btn, *s_wifi_scan_lbl, *s_wifi_list;
static uint32_t s_shown_scan_gen = UINT32_MAX;
static muse_wifi_ap_t s_aps[MAX_APS];
static muse_wifi_saved_t s_saved[MUSE_WIFI_SAVED_MAX];
static lv_obj_t *s_saved_vals[MUSE_WIFI_SAVED_MAX];
static int s_saved_n = -1;   /* as listed; -1 before the first fill */
static int s_forget_armed = -1;
static int64_t s_forget_armed_us;
static char s_join_ssid[MUSE_SSID_MAX + 1];

/* Hatch page. */
static lv_obj_t *s_hatch_status, *s_hatch_host, *s_hatch_vm, *s_hatch_token, *s_hatch_sdk_token;
static lv_obj_t *s_link_status, *s_link_reset_lbl;
static int64_t s_link_reset_armed_us;
static int64_t s_sdk_token_bad_us;   /* when an invalid SDK token was entered */

/* Bluetooth page. */
static lv_obj_t *s_ble_sw, *s_ble_status;

/* Sound page. */
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
static lv_obj_t *s_notes_sw;
#endif
static lv_obj_t *s_spk_sw, *s_vol_val, *s_vol_sl, *s_gain_val, *s_gain_sl, *s_bright_val, *s_bright_sl, *s_mic_bar, *s_mic_val;
/* Keep this selection in sync with CJK_FONT in muse_ui.c:
 * the two files each pick the CJK font this way. Noto Sans SC is the
 * only bundled CJK font (the Unifont bitmap font was removed with
 * the other unused upstream assets). */
#if CONFIG_MUSE_CJK_FONT
LV_FONT_DECLARE(muse_font_cjk_noto_16)
#define SETTINGS_CJK_FONT muse_font_cjk_noto_16
#endif
/* The screen's language (project V1.1 fix2): these pages are written in
 * English and translated where they are built — a page is built when
 * first opened, in the then-current language, and changing the language
 * restarts the device so every page rebuilds. TR() picks the text; a
 * build without a CJK font has nothing to draw Chinese with, so it
 * always picks English. The P4 pilot's compile-time Chinese became this
 * run-time choice. */
#if CONFIG_MUSE_CJK_FONT
#define TR(en, zh) (muse_settings_lang() == MUSE_LANG_ZH ? (zh) : (en))
#else
#define TR(en, zh) (en)
#endif
/* The mode names below are the Sound page's copy of the quick settings
 * tile's QUICK_MODE_NAMES in muse_ui.c: keep the two lists in sync, in
 * enum order, in both languages. */
static const char *const GADGET_MODE_NAMES_EN[] = { "Voice talk", "Text replies", "Meeting" };
#if CONFIG_MUSE_CJK_FONT
static const char *const GADGET_MODE_NAMES_ZH[] = { "语音对讲", "文字回复", "会议录音" };
#endif
static const char *gadget_mode_name(int i)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_settings_lang() == MUSE_LANG_ZH) {
        return GADGET_MODE_NAMES_ZH[i];
    }
#endif
    return GADGET_MODE_NAMES_EN[i];
}
/* The Muse page's Link and Hatch state names, in this page's language.
 * muse_link_state_name() / muse_hatch_state_name() themselves stay
 * English: the button menu translates them through its own table and
 * the BLE status JSON reports them verbatim. These pages draw with the
 * CJK fallback, so their ticks map the names here instead — the same
 * per-file dispatch as gadget_mode_name() above. A state with no case
 * below falls back to the English name. */
static const char *link_state_display_name(muse_link_state_t state)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_settings_lang() == MUSE_LANG_ZH) {
        switch (state) {
        case MUSE_LINK_BOOT: return "启动中";
        case MUSE_LINK_UNPAIRED: return "等待配对";
        case MUSE_LINK_PAIRING: return "应用已连接";
        case MUSE_LINK_CONFIRM: return "确认配对";
        case MUSE_LINK_CONNECTING: return "连接中";
        case MUSE_LINK_ONLINE: return "在线";
        case MUSE_LINK_OFFLINE: return "离线";
        case MUSE_LINK_ERROR: return "出错";
        }
    }
#endif
    return muse_link_state_name(state);
}
static const char *hatch_state_display_name(muse_hatch_state_t state)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_settings_lang() == MUSE_LANG_ZH) {
        switch (state) {
        case MUSE_HATCH_NOT_SET: return "未设置";
        case MUSE_HATCH_OFFLINE: return "离线";
        case MUSE_HATCH_UNTESTED: return "已保存";
        case MUSE_HATCH_TESTING: return "连接中";
        case MUSE_HATCH_REACHABLE: return "已连接";
        case MUSE_HATCH_UNREACHABLE: return "连不上";
        }
    }
#endif
    return muse_hatch_state_name(state);
}
#define SOUND_TITLE TR("SOUND", "声音")
#define SOUND_NAV TR("Sound", "声音")
#define SOUND_MODE_HINT TR("Mode:", "模式：")
/* Short enough to read whole above the fold on the round screen: the
 * old copy ran to four CJK lines and the last one fell off the circle's
 * bottom chord at rest (Hugh's photo, 2026-11-18). The page still
 * scrolls for the controls below; the paragraph itself now fits. */
#define SOUND_MODE_DESC                                                                                                \
    TR("Voice talk: hold the top key to talk; replies are spoken aloud. A tap no longer dials "                       \
       "(tap-to-call is parked). Text replies: hold to talk; replies show as text only. Meeting: "                    \
       "the face asks first; tap Start (or the top key) to record, tap End meeting, then the top key to finish.",    \
       "语音对讲：按住顶部键说话，回复出声；轻点不再拨号（通话已搁置）。文字回复：按住说话，只回文字。"              \
       "会议录音：进会议模式先问你，点开始（或按顶部键）才录；结束先点结束会议、再按顶部键确认。")
#define SOUND_SPEAKER TR("Speaker", "扬声器")
#define SOUND_VOLUME TR("Volume", "音量")
#define SOUND_GAIN TR("Mic gain", "麦克风增益")
#define GADGET_MODE_COUNT (int)(sizeof(GADGET_MODE_NAMES_EN) / sizeof(GADGET_MODE_NAMES_EN[0]))
/* Direct guard, not just muse_ui.c's transitive one: if the name list
 * and the settings enum drift apart, this file must fail to build too —
 * its rows are indexed by mode and cast straight to muse_gadget_mode_t. */
_Static_assert(GADGET_MODE_COUNT == MUSE_GADGET_MODE_COUNT,
               "GADGET_MODE_NAMES names every gadget mode");
static lv_obj_t *s_mode_checks[GADGET_MODE_COUNT];
static lv_obj_t *s_lang_checks[MUSE_LANG_COUNT];

/* Modes the user can pick on this page: all three. Only the
 * tap-to-call gesture inside voice mode is sealed off (Hugh,
 * 2026-11-22, corrected the same day: the voice mode itself —
 * hold to talk, spoken replies — stays; just the realtime dial
 * goes). The seal lives in muse_voice.c's tap branch, not here. */
static const int kSelectableModes[] = { MUSE_GADGET_MODE_CALL, MUSE_GADGET_MODE_TEXT, MUSE_GADGET_MODE_MEETING };
#define SELECTABLE_MODE_COUNT (int)(sizeof(kSelectableModes) / sizeof(kSelectableModes[0]))

/* Sleep page. */
static const int SLEEP_CHOICES[] = { 0, 30, 60, 120, 300, 600 };
static const char *const SLEEP_NAMES_EN[] = { "Never", "30 seconds", "1 minute", "2 minutes", "5 minutes", "10 minutes" };
#if CONFIG_MUSE_CJK_FONT
static const char *const SLEEP_NAMES_ZH[] = { "从不", "30 秒", "1 分钟", "2 分钟", "5 分钟", "10 分钟" };
#endif
static const char *sleep_display_name(int i)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_settings_lang() == MUSE_LANG_ZH) {
        return SLEEP_NAMES_ZH[i];
    }
#endif
    return SLEEP_NAMES_EN[i];
}
#define SLEEP_COUNT (int)(sizeof(SLEEP_CHOICES) / sizeof(SLEEP_CHOICES[0]))
static lv_obj_t *s_sleep_checks[SLEEP_COUNT], *s_sleep_rows[SLEEP_COUNT];
static int s_sleep_shown = -1;
/* Standby controls on the same page (Hugh, 2026-11-23): the feature's
 * switch and the brightness it dims to, both plain settings. The
 * "Standby now" button beside them is not a setting: it asks the
 * input task for a forced standby preview, and sits greyed while
 * the switch is off. */
static lv_obj_t *s_standby_sw, *s_standby_br_sl, *s_standby_br_val, *s_standby_now_btn;
/* The screen's own brightness slider, restored to this page
 * (Hugh, 2026-11-23): the page is called Screen, so the brightness
 * it names lives here too — the same single setting the quick
 * tile's slider drives. (The Sound page's copy was removed
 * 2026-11-24, Hugh: brightness is not a sound setting.) */
static lv_obj_t *s_scr_br_sl, *s_scr_br_val;

/* Battery page. */
static lv_obj_t *s_batt_status, *s_batt_level, *s_batt_drain, *s_batt_full, *s_batt_off, *s_batt_slept, *s_batt_wakes,
    *s_batt_busy, *s_batt_awake;
static int64_t s_batt_shown_us;

/* Text entry page. */
static lv_obj_t *s_text_title, *s_text_ta;
static lv_obj_t *s_text_kp;                 /* a screen under 2" */
static lv_obj_t *s_text_kb, *s_text_show;   /* a bigger one */
static text_done_cb_t s_text_done;
static lv_obj_t *s_text_back;

/* ---------- building blocks ---------- */

/* Network and phone names can have characters the fonts lack (muse_text.h). */
#define SHOWN_MAX 96

static bool wide_layout(void)
{
    return muse_board->width >= 640 && muse_board->height >= 400;
}

static const lv_font_t *settings_font(const lv_font_t *font)
{
    if (!wide_layout()) {
        return font;
    }
    if (font == &lv_font_unscii_16 || font == &lv_font_montserrat_16) {
        return &lv_font_montserrat_20;
    }
    if (font == &lv_font_montserrat_20) {
        return &lv_font_montserrat_28;
    }
    return font;
}

/* settings_font() plus the CJK fallback (project V1.1, P4), so labels
 * whose text is Chinese in this build render their hanzi. The fallback
 * only ever supplies glyphs the base font lacks, so Latin text is
 * unchanged. Copies live in a small static table, like muse_ui.c's. */
static const lv_font_t *settings_font_cjk(const lv_font_t *font)
{
#if CONFIG_MUSE_CJK_FONT
    /* Distinct results of settings_font() across every settings page:
     * unscii_16 and montserrat 14/16/20/28, fewer on wide layouts where
     * the mapper merges sizes — five at most, so the eight slots cannot
     * fill and the "table full" return below is unreachable in practice;
     * only a ninth distinct font — the first to find all eight slots
     * taken — would keep no CJK fallback (Latin unaffected, hanzi would
     * box) until a slot is added. */
    static lv_font_t copies[8];
    static lv_font_t chains[8];
    static const lv_font_t *bases[8];
    static int used;
    for (int i = 0; i < used; i++) {
        if (bases[i] == font) {
            return &copies[i];
        }
    }
    if (used >= 8) {
        return font;
    }
    copies[used] = *font;
    /* Same clipping fix as muse_ui.c's ui_font_cjk: the CJK fallback's
     * glyphs are laid out on its own metrics (a 31 px line for the 16 px
     * face), so in a shorter base line box — an unscii title, a 16 px
     * note — hanzi lose their tops and bottoms. The chain takes the
     * taller metrics; labels size and wrap by them. */
    if (SETTINGS_CJK_FONT.line_height > copies[used].line_height) {
        copies[used].line_height = SETTINGS_CJK_FONT.line_height;
    }
    if (SETTINGS_CJK_FONT.base_line > copies[used].base_line) {
        copies[used].base_line = SETTINGS_CJK_FONT.base_line;
    }
    if (font->fallback) {
        /* Chain, never replace an existing fallback. */
        chains[used] = SETTINGS_CJK_FONT;
        chains[used].fallback = font->fallback;
        copies[used].fallback = &chains[used];
    } else {
        copies[used].fallback = &SETTINGS_CJK_FONT;
    }
    bases[used] = font;
    return &copies[used++];
#else
    return font;
#endif
}

/* A 172 px portrait panel cannot fit an icon, name and status side by side. */
static bool narrow_panel(void)
{
    return !muse_board->round && muse_board->width <= 200;
}

/* No speaker and no microphone (the LCD-1.28 and LCD-7): the Sound page
 * becomes a Screen page with just the brightness. */
static bool screen_only(void)
{
    return !muse_board->audio_init && !muse_board->mic_init && !muse_board->epaper;
}

static void single_line(lv_obj_t *l, int width)
{
    lv_obj_set_width(l, width);
    /* DOTS still wraps into an auto-height label unless both axes are bounded. */
    lv_obj_set_height(l, lv_font_get_line_height(lv_obj_get_style_text_font(l, 0)));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
}

/* Narrow flat panels and tiny round ones stack a row's name over its value. */
static bool stacked_rows(void)
{
    return narrow_panel() || s_tiny;
}

/* The width inside a card (its 10 px padding each side) on those panels. */
static int stacked_text_w(void)
{
    return (s_tiny ? TINY_LIST_W : muse_board->width - 16) - 20;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    char shown[SHOWN_MAX];
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, settings_font_cjk(settings_font(font)), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, muse_text_showable(text, shown, sizeof(shown)));
    return l;
}

static void set_text(lv_obj_t *l, const char *text)
{
    char shown[SHOWN_MAX];
    text = muse_text_showable(text, shown, sizeof(shown));
    if (strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);
    }
}

static lv_obj_t *note(lv_obj_t *list, const char *text)
{
    lv_obj_t *l = label(list, s_tiny ? &lv_font_montserrat_14 : &lv_font_montserrat_16, COLOR_DIM, text);
    lv_obj_set_width(l, lv_pct(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

static void go_back(void);
static void on_nav(lv_event_t *e);

/* Drag-follow back swipe (Hugh, 2026-11-24): a rightward drag on a
 * sub-page carries the page with the finger — home waits underneath
 * — and the release settles it home or back where it was, instead
 * of the old gesture-only instant swap (no follow, no animation,
 * "not in hand"). The tracker is fed once a frame from muse_ui's
 * frame tick, beside the tileview's own swipe feed, and locks its
 * axis with the same guesser and the same numbers. State shared
 * with the gesture and back-button paths below: whichever owns the
 * release, the others stand aside. */
static void back_drag_set_x(void *var, int32_t v);
static struct {
    muse_gesture_t guess;
    lv_obj_t *page;      /* the sub-page a press is tracked on, NULL when idle */
    bool engaged;        /* the axis locked horizontal: the page is following */
    bool animating;      /* a settle animation owns the page's x */
    int dx;              /* the page's current follow offset */
} s_back_drag;
static bool s_settings_visible;   /* the last tick's word: the settings tile is on screen */

/* An iOS-style group header: small, grey, left-aligned, with air above
 * it. Explanatory paragraphs keep using note(). */
static lv_obj_t *section(lv_obj_t *list, const char *text)
{
    lv_obj_t *l = label(list, &lv_font_montserrat_14, COLOR_DIM, text);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_pad_top(l, 10, 0);
    lv_obj_set_style_pad_left(l, 16, 0);
    return l;
}

static void on_gesture(lv_event_t *e)
{
    (void)e;
    /* A drag the follow tracker has hold of settles through it: the
     * flick that ends such a drag must not also snap back at once. */
    if (s_back_drag.page && s_back_drag.engaged) {
        return;
    }
    /* Dragging a slider right isn't a "back" swipe. */
    lv_obj_t *pressed = lv_indev_get_active_obj();
    if (pressed && lv_obj_check_type(pressed, &lv_slider_class)) {
        return;
    }
    if (lv_indev_get_gesture_dir(lv_indev_active()) == LV_DIR_RIGHT) {
        lv_indev_wait_release(lv_indev_active());
        go_back();
    }
}

/* Swipe right on a page to go back. By default a swipe bubbles up past the
 * page to the screen, so the page has to stop it. */
static void catch_swipes(lv_obj_t *p)
{
    lv_obj_remove_flag(p, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(p, on_gesture, LV_EVENT_GESTURE, NULL);
}

static void on_back(lv_event_t *e)
{
    (void)e;
    /* A "click" that is really the end of a rightward drag — the
     * finger landed on the arrow and pulled the page along — is
     * the drag's business, not a tap. */
    if (s_back_drag.page && s_back_drag.dx > 8) {
        return;
    }
    go_back();
}

static lv_obj_t *back_button(lv_obj_t *p)
{
    lv_obj_t *b = lv_button_create(p);
    lv_obj_remove_style_all(b);
    if (wide_layout()) {
        lv_obj_set_size(b, 72, 64);
        lv_obj_align(b, LV_ALIGN_TOP_LEFT, 24, 12);
    } else {
        lv_obj_set_size(b, 56, 48);
        /* The fixed chrome's battery arc sweeps through where this
         * arrow sits on a minimal-face board; it moves down with the
         * page title (MINIMAL_CHROME_TOP) so the arc clears the glyph. */
        lv_obj_align(b, LV_ALIGN_TOP_MID, -112, 28 + (muse_board->minimal_face ? MINIMAL_CHROME_TOP : 0));
        /* A capsule behind the chevron, as Apple's back buttons sit
         * on a filled circle/pill on dark pages. */
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x2c2c2e), 0);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    }
    lv_obj_add_event_cb(b, on_back, LV_EVENT_CLICKED, NULL);
    lv_obj_t *arrow = label(b, wide_layout() ? &lv_font_montserrat_28 : &lv_font_montserrat_20,
                            wide_layout() ? COLOR_ACCENT : COLOR_TEXT, LV_SYMBOL_LEFT);
    lv_obj_center(arrow);
    return b;
}

/* A page: title, optional back arrow, and a vertically scrolling column. */
static lv_obj_t *page(lv_obj_t *tile, const char *title, bool back, lv_obj_t **list_out)
{
    /* Flat short panels, and ones too narrow for LIST_W, get tighter rows;
     * large panels get bigger ones. */
    const bool wide = wide_layout();
    const bool compact = !muse_board->round && (muse_board->height <= 240 || muse_board->width < LIST_W);
    const int list_top = (wide ? 96 : compact ? (back ? 48 : 36) : s_tiny ? TINY_LIST_TOP : LIST_TOP)
                         + (muse_board->minimal_face ? MINIMAL_CHROME_TOP : 0);
    lv_obj_t *p = lv_obj_create(tile);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN);
    catch_swipes(p);

    lv_obj_t *t = label(p, wide ? &lv_font_montserrat_28 :
                        compact || s_tiny ? &lv_font_montserrat_16 :
                        narrow_panel() ? &lv_font_unscii_16 : &lv_font_montserrat_20, COLOR_TEXT, title);
    lv_obj_set_style_text_letter_space(t, wide ? 1 : compact ? 0 : 1, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, (wide ? 24 : compact ? (back ? 12 : 8) : s_tiny ? 18 : 44)
                                             + (muse_board->minimal_face ? MINIMAL_CHROME_TOP : 0));
    if (narrow_panel() && back) {
        single_line(t, muse_board->width - 56);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(t, LV_ALIGN_TOP_RIGHT, -4, 12);
    }

    /* The minimal-face board has no back button at all (Hugh, 2026-11-18):
     * its top-left corner belongs to the face chrome's arc, and the
     * swipe-right gesture every page already catches (catch_swipes) is
     * the way back. Other boards keep the button. */
    if (back && !muse_board->minimal_face) {
        lv_obj_t *b = back_button(p);
        if (compact) {
            lv_obj_set_size(b, 44, 44);
            lv_obj_align(b, LV_ALIGN_TOP_LEFT, 4, 0);
        } else if (s_tiny) {
            /* Left of the title, where the circle is still wide enough. Taps
             * reach past the small arrow, since a finger covers most of it. */
            lv_obj_set_size(b, TINY_BACK_W, TINY_BACK_H);
            lv_obj_align(b, LV_ALIGN_TOP_MID, TINY_BACK_X, TINY_BACK_Y);
            lv_obj_set_ext_click_area(b, 12);
        }
    }

    lv_obj_t *list = lv_obj_create(p);
    lv_obj_remove_style_all(list);
    /* Keep the scrolling viewport above the tile's fixed page indicators. */
    lv_obj_set_size(list, wide ? muse_board->width - 96 : compact ? muse_board->width - 16 : s_tiny ? TINY_LIST_W : LIST_W,
                    muse_board->height - list_top - (narrow_panel() ? 24 : 0));
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, list_top);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    /* Groups carry their own surface; the list gap is the air between
     * a group header, its container and the next group, as on Apple's
     * settings pages. */
    lv_obj_set_style_pad_row(list, wide ? 16 : narrow_panel() || s_tiny ? 6 : 12, 0);
    /* Clear the page dots on flat panels, or the bottom curve on round ones. */
    lv_obj_set_style_pad_bottom(list, wide ? 16 : narrow_panel() ? 12 : (compact ? 32 : s_tiny ? 64 : 110), 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    *list_out = list;
    return p;
}

/* ---------- grouped containers (iOS settings style) ---------- */

/* A group is one rounded container holding its rows flat, with a
 * hairline between them — the surface Apple's settings lists are
 * built from. Its user_data counts the rows added so far, offset by
 * one so a group is told from a plain parent (user_data NULL). */
static bool is_group(lv_obj_t *p)
{
    return p && lv_obj_get_user_data(p) != NULL;
}

static int group_rows(lv_obj_t *g)
{
    return (int)(intptr_t)lv_obj_get_user_data(g) - 1;
}

static lv_obj_t *group(lv_obj_t *list)
{
    lv_obj_t *g = lv_obj_create(list);
    lv_obj_remove_style_all(g);
    lv_obj_set_size(g, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(g, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(g, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_radius(g, s_tiny ? 10 : 14, 0);
    /* Rows are flat inside; the container's corners clip their
     * pressed wash, so a group reads as one surface, not a stack. */
    lv_obj_set_style_clip_corner(g, true, 0);
    lv_obj_set_flex_flow(g, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(g, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_user_data(g, (void *)(intptr_t)1);
    return g;
}

/* A group's children are about to be cleaned and rebuilt (the Wi-Fi
 * lists): the divider count starts over. */
static void group_reset(lv_obj_t *g)
{
    lv_obj_set_user_data(g, (void *)(intptr_t)1);
}

/* The hairline over a grouped row, inset to where its label starts —
 * past the icon tile when the row has one — as iOS draws it. The
 * first row of a group gets none. Call before creating the row. */
static void group_sep(lv_obj_t *g, bool icon)
{
    if (group_rows(g) < 1) {
        return;
    }
    lv_obj_t *sep = lv_obj_create(g);
    lv_obj_remove_style_all(sep);
    lv_obj_set_size(sep, lv_pct(100), 1);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(sep, lv_color_hex(COLOR_SEP), 0);
    lv_obj_set_style_margin_left(sep, wide_layout() ? (icon ? 72 : 24) : icon ? 60 : 16, 0);
    lv_obj_remove_flag(sep, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

static void group_row_done(lv_obj_t *g)
{
    lv_obj_set_user_data(g, (void *)(intptr_t)(group_rows(g) + 2));
}

static lv_obj_t *card(lv_obj_t *list, bool clickable)
{
    lv_obj_t *c = clickable ? lv_button_create(list) : lv_obj_create(list);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, lv_pct(100), wide_layout() ? 84 : s_tiny ? TINY_ROW_H : ROW_H);
    if (is_group(list) && !muse_board->epaper) {
        /* Flat in its group: the container carries the surface and
         * the radius; only a press shows, washed over the row. The
         * e-paper UI keeps a filled row of its own — its sleep rows
         * are recoloured by pointer, which a transparent row loses. */
        lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, LV_STATE_PRESSED);
    } else {
        lv_obj_set_style_radius(c, 12, 0);   /* iOS grouped-list corner radius */
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD), 0);
        lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD_PRESSED), LV_STATE_PRESSED);
    }
    lv_obj_set_style_pad_hor(c, wide_layout() ? 24 : stacked_rows() ? 10 : 16, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(c, wide_layout() ? 16 : stacked_rows() ? 8 : 12, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

/* The iOS icon tile's colour, one per row kind, from Apple's
 * settings palette, keyed by the symbol the row already carries. */
static uint32_t icon_color(const char *symbol)
{
    if (strcmp(symbol, LV_SYMBOL_WIFI) == 0 || strcmp(symbol, LV_SYMBOL_BLUETOOTH) == 0
        || strcmp(symbol, LV_SYMBOL_IMAGE) == 0) {
        return 0x0a84ff;   /* blue */
    }
    if (strcmp(symbol, LV_SYMBOL_VOLUME_MAX) == 0) {
        return 0xff375f;   /* pink-red */
    }
    if (strcmp(symbol, LV_SYMBOL_BATTERY_FULL) == 0) {
        return 0x30d158;   /* green */
    }
    if (strcmp(symbol, LV_SYMBOL_POWER) == 0) {
        return 0xff453a;   /* red */
    }
    if (strcmp(symbol, LV_SYMBOL_HOME) == 0) {
        return 0xbf5af2;   /* purple */
    }
    if (strcmp(symbol, LV_SYMBOL_EYE_CLOSE) == 0) {
        return 0x5e5ce6;   /* indigo */
    }
    if (strcmp(symbol, LV_SYMBOL_VIDEO) == 0) {
        return 0x64d2ff;   /* light blue */
    }
    return 0x8e8e93;       /* grey: language, edit, the rest */
}

/* A small rounded square in the row's own colour, glyph in white. */
static void icon_tile(lv_obj_t *parent, const char *symbol)
{
    lv_obj_t *t = lv_obj_create(parent);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, 32, 32);
    lv_obj_set_style_radius(t, 7, 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(t, lv_color_hex(icon_color(symbol)), 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *g = label(t, &lv_font_montserrat_20, 0xffffff, symbol);
    lv_obj_center(g);
}

/* Tappable row: icon, text, right-aligned value. */
/* Without cb, the row only shows its value. */
static lv_obj_t *row(lv_obj_t *list, const char *icon, const char *text, lv_obj_t **value_out,
                     lv_event_cb_t cb, void *user)
{
    if (is_group(list)) {
        group_sep(list, icon != NULL && !stacked_rows());
    }
    lv_obj_t *c = card(list, cb != NULL);
    if (stacked_rows()) {
        /* Explicit bounded lines: a changing value must never squeeze the name. */
        lv_obj_set_layout(c, LV_LAYOUT_NONE);
        lv_obj_set_height(c, value_out ? 60 : 48);
        const int inset = icon ? 28 : 0;
        const int text_w = stacked_text_w() - inset;
        if (icon) {
            lv_obj_t *i = label(c, &lv_font_montserrat_20, COLOR_ACCENT, icon);
            lv_obj_align(i, LV_ALIGN_LEFT_MID, 0, 0);
        }
        lv_obj_t *t = label(c, &lv_font_montserrat_16, COLOR_TEXT, text);
        single_line(t, text_w);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, inset, value_out ? -11 : 0);
        if (value_out) {
            lv_obj_t *v = label(c, &lv_font_montserrat_16, COLOR_DIM, "");
            single_line(v, text_w);
            lv_obj_align(v, LV_ALIGN_LEFT_MID, inset, 11);
            *value_out = v;
        }
        if (cb) lv_obj_add_event_cb(c, cb, LV_EVENT_CLICKED, user);
        if (is_group(list)) {
            group_row_done(list);
        }
        return c;
    }
    if (icon) {
        icon_tile(c, icon);
    }
    lv_obj_t *t = label(c, &lv_font_montserrat_20, COLOR_TEXT, text);
    lv_obj_set_flex_grow(t, 1);
    /* The icon tile took width from the name; keep the name a floor
     * so a long value dots out before the name does. */
    lv_obj_set_style_min_width(t, 90, 0);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
    if (value_out) {
        lv_obj_t *v = label(c, &lv_font_montserrat_16, COLOR_DIM, "");
        lv_obj_set_style_max_width(v, 130, 0);
        lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
        *value_out = v;
    }
    if (cb == on_nav) {
        /* Navigation rows end in a chevron, iOS-style; choice rows keep
         * their checkmark as the value instead. */
        label(c, &lv_font_montserrat_16, COLOR_CHEVRON, LV_SYMBOL_RIGHT);
    }
    if (cb) {
        lv_obj_add_event_cb(c, cb, LV_EVENT_CLICKED, user);
    }
    if (is_group(list)) {
        group_row_done(list);
    }
    return c;
}

static lv_obj_t *switch_row(lv_obj_t *list, const char *text, bool on, lv_event_cb_t cb)
{
    if (is_group(list)) {
        group_sep(list, false);
    }
    lv_obj_t *c = card(list, false);
    lv_obj_t *t = label(c, stacked_rows() ? &lv_font_montserrat_16 : &lv_font_montserrat_20, COLOR_TEXT, text);
    lv_obj_set_flex_grow(t, 1);
    if (stacked_rows()) {
        lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_height(t, lv_font_get_line_height(&lv_font_montserrat_16));
    }
    lv_obj_t *sw = lv_switch_create(c);
    lv_obj_set_size(sw, wide_layout() ? 76 : stacked_rows() ? 44 : 60, wide_layout() ? 42 : s_tiny ? 24 : 32);
    /* The iOS pill: grey track off, blue on, a white knob with a soft
     * shadow riding it. */
    lv_obj_set_style_bg_color(sw, lv_color_hex(COLOR_SWITCH_OFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COLOR_IOS_BLUE), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sw, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sw, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(sw, LV_OPA_30, LV_PART_KNOB);
    lv_obj_set_style_shadow_ofs_y(sw, 1, LV_PART_KNOB);
    if (on) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
    if (is_group(list)) {
        group_row_done(list);
    }
    return sw;
}

static lv_obj_t *button(lv_obj_t *list, const char *text, uint32_t color, lv_event_cb_t cb, lv_obj_t **label_out)
{
    if (is_group(list)) {
        group_sep(list, false);
    }
    lv_obj_t *b = card(list, true);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *l = label(b, stacked_rows() ? &lv_font_montserrat_16 : &lv_font_montserrat_20, color, text);
    if (stacked_rows()) {
        single_line(l, stacked_text_w());
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    if (label_out) {
        *label_out = l;
    }
    if (is_group(list)) {
        group_row_done(list);
    }
    return b;
}

/* The Apple slider (restyled 2026-11-18 to match the quick tile and
 * Hugh's macOS reference): a thin track, the set part filled iOS blue,
 * tick dots under the track (added by slider()), and a white knob with
 * a soft shadow. The knob is mostly pad, so it rides proud of the thin
 * track the way Apple's does. */
static void style_slider_ios(lv_obj_t *s)
{
    lv_obj_set_style_bg_color(s, lv_color_hex(COLOR_SLIDER_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, lv_color_hex(COLOR_IOS_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 8, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s, 8, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(s, LV_OPA_30, LV_PART_KNOB);
    lv_obj_set_style_shadow_ofs_y(s, 1, LV_PART_KNOB);
}

/* Label + value on one line, slider below. */
static lv_obj_t *slider(lv_obj_t *list, const char *text, int lo, int hi, int value, lv_obj_t **value_out,
                        lv_event_cb_t cb)
{
    const bool grouped = is_group(list);
    if (grouped) {
        group_sep(list, false);
    }
    lv_obj_t *c = lv_obj_create(list);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, lv_pct(100), LV_SIZE_CONTENT);
    if (!grouped) {
        /* On its own it carries a group surface of its own, so a lone
         * slider reads as a one-row section. */
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD), 0);
        lv_obj_set_style_radius(c, 14, 0);
        lv_obj_set_style_clip_corner(c, true, 0);
    }
    lv_obj_set_style_pad_hor(c, grouped ? 16 : 8, 0);
    lv_obj_set_style_pad_ver(c, 6, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    /* A slider row is a control zone, like the quick tile's slider
     * cards: a horizontal drag starting on the row (off the slider's
     * own hit area) must not chain past it into the tileview and
     * flip the page (Hugh, 2026-11-22). Vertical chaining stays —
     * the page list's own scroll is a vertical drag's business. */
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    if (grouped) {
        group_row_done(list);
    }

    const lv_font_t *font = stacked_rows() ? &lv_font_montserrat_16 : &lv_font_montserrat_20;
    label(c, font, COLOR_TEXT, text);
    lv_obj_t *v = label(c, font, COLOR_DIM, "");
    lv_obj_align(v, LV_ALIGN_TOP_RIGHT, 0, 0);
    *value_out = v;

    lv_obj_t *s = lv_slider_create(c);
    lv_obj_set_width(s, lv_pct(94));
    lv_obj_set_height(s, s_tiny ? 6 : 8);
    lv_obj_align(s, LV_ALIGN_TOP_MID, 0, wide_layout() ? 50 : s_tiny ? 30 : 40);
    lv_slider_set_range(s, lo, hi);
    lv_slider_set_value(s, value, LV_ANIM_OFF);
    style_slider_ios(s);
    /* Tick dots under the track, as on Apple's sliders: seven of them
     * spanning the slider's width, hung off the slider itself so every
     * layout variant lands them in the same place. */
    lv_obj_t *ticks = lv_obj_create(c);
    lv_obj_remove_style_all(ticks);
    lv_obj_set_size(ticks, lv_pct(94), 3);
    lv_obj_align_to(ticks, s, LV_ALIGN_OUT_BOTTOM_MID, 0, 5);
    lv_obj_set_flex_flow(ticks, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ticks, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(ticks, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < 7; i++) {
        lv_obj_t *dot = lv_obj_create(ticks);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 3, 3);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0x636366), 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    /* The track is thinner than the old bar; widen the forgiving
     * area so the touch target spans the row from the label to the
     * tick dots — a wide fingertip's reported point lands where it
     * lands (Hugh, 2026-11-22). */
    lv_obj_set_ext_click_area(s, 26);
    lv_obj_add_event_cb(s, cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s, cb, LV_EVENT_RELEASED, NULL);

    lv_obj_t *spacer = lv_obj_create(c);   /* room below the slider */
    lv_obj_remove_style_all(spacer);
    lv_obj_set_size(spacer, 1, 1);
    lv_obj_align(spacer, LV_ALIGN_TOP_LEFT, 0, wide_layout() ? 76 : s_tiny ? 48 : 64);
    return s;
}

/* Label and value, not tappable. */
static lv_obj_t *info_row(lv_obj_t *list, const char *text)
{
    if (is_group(list)) {
        group_sep(list, false);
    }
    lv_obj_t *c = card(list, false);
    if (stacked_rows()) {
        /* A MAC address or battery value beside its name overflows these. */
        lv_obj_set_layout(c, LV_LAYOUT_NONE);
        lv_obj_set_height(c, 60);
        const int text_w = stacked_text_w();
        lv_obj_t *t = label(c, &lv_font_montserrat_16, COLOR_DIM, text);
        single_line(t, text_w);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, -11);
        lv_obj_t *v = label(c, &lv_font_montserrat_16, COLOR_TEXT, "");
        single_line(v, text_w);
        lv_obj_align(v, LV_ALIGN_LEFT_MID, 0, 11);
        if (is_group(list)) {
            group_row_done(list);
        }
        return v;
    }
    lv_obj_set_height(c, wide_layout() ? 60 : 44);
    lv_obj_t *t = label(c, &lv_font_montserrat_16, COLOR_TEXT, text);
    lv_obj_set_flex_grow(t, 1);
    lv_obj_t *v = label(c, &lv_font_montserrat_16, COLOR_DIM, "");
    if (is_group(list)) {
        group_row_done(list);
    }
    return v;
}

/* ---------- navigation ---------- */

static void drop(lv_obj_t *p)
{
    lv_obj_t **const pages[] = { &s_wifi, &s_hatch, &s_ble, &s_sound, &s_wake, &s_sleep, &s_battery, &s_power, &s_text };
    for (size_t i = 0; i < sizeof(pages) / sizeof(pages[0]); i++) {
        if (*pages[i] == p) {
            *pages[i] = NULL;
        }
    }
    lv_anim_delete(p, back_drag_set_x);   /* a settle animation must not outlive its page */
    lv_obj_delete_async(p);   /* we may be in one of its own events */
}

static void show(lv_obj_t *p)
{
    lv_obj_t *prev = s_current;
    if (prev == p) {
        return;
    }
    /* A page change ends any back-drag on the old page, and the old
     * page goes back to x = 0: a drag offset must never survive into
     * its next showing. */
    s_back_drag.page = NULL;
    s_back_drag.engaged = false;
    s_back_drag.animating = false;
    s_back_drag.dx = 0;
    if (prev) {
        lv_anim_delete(prev, back_drag_set_x);
        lv_obj_set_x(prev, 0);
        lv_obj_add_flag(prev, LV_OBJ_FLAG_HIDDEN);
    }
    if (prev == s_sound) {
        muse_voice_set_monitor(false);
    }
    lv_obj_remove_flag(p, LV_OBJ_FLAG_HIDDEN);
    s_current = p;
    if (p == s_sound && !muse_board->epaper && !screen_only()) {   /* as in the tick: no meter */
        muse_voice_set_monitor(true);
    }
    muse_ui_set_swipe_enabled(p == s_home);
    /* Home keeps nothing open; the text page returns to the page that opened it. */
    if (prev && prev != s_home && (p == s_home || prev == s_text)) {
        drop(prev);
    }
}

static void close_text(void);

static void go_back(void)
{
    if (s_current == s_text) {
        close_text();
    } else if (s_current != s_home) {
        show(s_home);
    }
}

/* ---------- drag-follow back swipe ---------- */

/* The settle, in the tileview's own spirit: its drags follow the
 * finger and land with LVGL's standard animation, so this one is a
 * single 180 ms ease-out; a release past a third of the width
 * completes the trip home, short of that the page springs back. */
#define BACK_DRAG_SETTLE_MS 180
#define BACK_DRAG_EXIT_FRAC 3   /* release past width/3 goes back */

static void back_drag_set_x(void *var, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)var, (lv_coord_t)v);
    s_back_drag.dx = (int)v;
}

static void back_drag_finish(bool exit, lv_obj_t *page)
{
    s_back_drag.animating = false;
    if (exit) {
        go_back();   /* show() resets the drag state */
        return;
    }
    s_back_drag.page = NULL;
    s_back_drag.engaged = false;
    s_back_drag.dx = 0;
    if (s_current == page && s_home) {
        lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);   /* home goes back under cover */
    }
}

static void back_drag_exit_done(lv_anim_t *a)
{
    back_drag_finish(true, (lv_obj_t *)a->var);
}

static void back_drag_cancel_done(lv_anim_t *a)
{
    back_drag_finish(false, (lv_obj_t *)a->var);
}

static void back_drag_settle(bool exit)
{
    lv_obj_t *page = s_back_drag.page;
    if (!page) {
        return;
    }
    int target = exit ? muse_board->width : 0;
    if (s_back_drag.dx == target) {
        back_drag_finish(exit, page);
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, page);
    lv_anim_set_exec_cb(&a, back_drag_set_x);
    lv_anim_set_values(&a, s_back_drag.dx, target);
    lv_anim_set_duration(&a, BACK_DRAG_SETTLE_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_completed_cb(&a, exit ? back_drag_exit_done : back_drag_cancel_done);
    s_back_drag.animating = true;
    lv_anim_start(&a);
}

void muse_settings_ui_back_drag_tick(void)
{
    if (s_back_drag.animating) {
        return;   /* the settle animation owns the page */
    }
    lv_obj_t *page = s_current;
    /* Sub-pages only: home's swipes belong to the tileview, the
     * text page's back is close_text's, and an e-paper panel keeps
     * the gesture-only path (a follow drag would smear). */
    bool eligible = s_tile && page && page != s_home && page != s_text
                    && s_settings_visible && !muse_board->epaper;
    lv_indev_t *indev = lv_indev_active();
    if (!eligible || !indev) {
        s_back_drag.page = NULL;
        s_back_drag.engaged = false;
        return;
    }
    if (lv_indev_get_state(indev) != LV_INDEV_STATE_PRESSED) {
        if (s_back_drag.page == page && s_back_drag.engaged) {
            back_drag_settle(s_back_drag.dx > muse_board->width / BACK_DRAG_EXIT_FRAC);
        } else if (s_back_drag.page == page) {
            s_back_drag.page = NULL;   /* a press that never locked horizontal */
        }
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (s_back_drag.page != page) {
        /* A new press on this page. A slider drag is never a back
         * swipe (the gesture path's rule, kept). */
        lv_obj_t *pressed = lv_indev_get_active_obj();
        if (pressed && lv_obj_check_type(pressed, &lv_slider_class)) {
            return;
        }
        muse_gesture_press(&s_back_drag.guess, p.x, p.y);
        s_back_drag.page = page;
        s_back_drag.engaged = false;
        s_back_drag.dx = lv_obj_get_x(page);
        return;
    }
    muse_axis_t axis = muse_gesture_move(&s_back_drag.guess, p.x, p.y);
    if (axis == MUSE_AXIS_VER) {
        s_back_drag.page = NULL;   /* the page list's own scroll owns this press */
        return;
    }
    if (axis == MUSE_AXIS_HOR) {
        if (!s_back_drag.engaged) {
            s_back_drag.engaged = true;
            /* Home waits underneath: uncover it, so the drag reveals it. */
            lv_obj_remove_flag(s_home, LV_OBJ_FLAG_HIDDEN);
        }
        int dx = p.x - s_back_drag.guess.x0;
        if (dx < 0) {
            dx = 0;
        }
        if (dx > muse_board->width) {
            dx = muse_board->width;
        }
        lv_obj_set_x(page, dx);
        s_back_drag.dx = dx;
    }
}

static void on_nav(lv_event_t *e)
{
    const page_t *page = lv_event_get_user_data(e);
    if (!*page->obj) {
        page->build(s_tile);
    }
    show(*page->obj);
    muse_settings_ui_tick(true);   /* fill it in now, not at the next tick */
}

/* ---------- text entry ---------- */

/* Laid out for a 466 px screen; a smaller round one scales it about its centre. */
static int text_px(int v)
{
    return v * s_text_scale / 466;
}

static int text_y(int y)
{
    return muse_board->height / 2 + text_px(y - 233);
}

/* Flat screens the scaled layout doesn't fit (320x240, 240x320): the back
 * arrow and title in one row, the field below, the keyboard under it. */
#define TEXT_COMPACT_FIELD_Y 44
#define TEXT_COMPACT_FIELD_H 40

static bool text_compact(void)
{
    /* Otherwise the full keyboard's field would run under the back arrow (it
     * ends at y 76) or past the screen's sides. Keypad screens (under 2")
     * place their own field. */
    return !muse_board->round && muse_board->diagonal_in >= 2.0f &&
           (text_y(76) < 80 || text_px(300) > muse_board->width - 16);
}

static int text_field_h(void)
{
    return text_compact() ? TEXT_COMPACT_FIELD_H : text_px(48);
}

static int text_field_y(void)
{
    return text_compact() ? TEXT_COMPACT_FIELD_Y : text_y(76);
}

static int text_field_w(void)
{
    return text_compact() ? muse_board->width - 16 : text_px(300);
}

static void close_text(void)
{
    lv_textarea_set_text(s_text_ta, "");   /* don't leave secrets in the widget */
    show(s_text_back);
}

static void on_text_ready(lv_event_t *e)
{
    (void)e;
    text_done_cb_t done = s_text_done;
    char *text = strdup(lv_textarea_get_text(s_text_ta));
    close_text();
    if (done && text) {
        done(text);
    }
    if (text) {
        memset(text, 0, strlen(text));
        free(text);
    }
}

static void on_text_cancel(lv_event_t *e)
{
    (void)e;
    close_text();
}

static void on_text_show(lv_event_t *e)
{
    (void)e;
    bool pw = !lv_textarea_get_password_mode(s_text_ta);
    lv_textarea_set_password_mode(s_text_ta, pw);
    lv_label_set_text(lv_obj_get_child(s_text_show, 0), pw ? "Show" : "Hide");
}

/* Beside the keyboard's field, a button to show a password. */
static void fit_show_button(bool password)
{
    int w = text_field_w(), y = text_field_y(), show_w = 70, gap = 8;
    lv_obj_set_width(s_text_ta, password ? w - show_w - gap : w);
    lv_obj_align(s_text_ta, LV_ALIGN_TOP_MID, password ? -(show_w + gap) / 2 : 0, y);
    lv_obj_align(s_text_show, LV_ALIGN_TOP_MID, (w - show_w) / 2, y);
    lv_label_set_text(lv_obj_get_child(s_text_show, 0), "Show");
    if (password) {
        lv_obj_remove_flag(s_text_show, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_text_show, LV_OBJ_FLAG_HIDDEN);
    }
}

static void build_keyboard(void)
{
    s_text_show = lv_button_create(s_text);
    lv_obj_remove_style_all(s_text_show);
    lv_obj_set_size(s_text_show, 70, text_field_h());
    lv_obj_set_style_radius(s_text_show, 14, 0);
    lv_obj_set_style_bg_opa(s_text_show, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_text_show, lv_color_hex(COLOR_CARD), 0);
    lv_obj_add_event_cb(s_text_show, on_text_show, LV_EVENT_CLICKED, NULL);
    lv_obj_center(label(s_text_show, &lv_font_montserrat_16, COLOR_TEXT, "Show"));

    /* Inside the circle, or across the rest of the screen. */
    s_text_kb = lv_keyboard_create(s_text);
    int y = text_compact() ? TEXT_COMPACT_FIELD_Y + TEXT_COMPACT_FIELD_H + 6 : text_y(136);
    if (muse_board->round) {
        lv_obj_set_size(s_text_kb, text_px(384), text_px(206));
    } else {
        int w = muse_board->width - 16;
        int h = muse_board->height - y - 8;
        lv_obj_set_size(s_text_kb, w, LV_MIN(h, w * 206 / 384));
    }
    lv_obj_align(s_text_kb, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_bg_opa(s_text_kb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_text_kb, 2, 0);
    lv_obj_set_style_pad_gap(s_text_kb, 4, 0);
    lv_obj_set_style_text_font(s_text_kb, settings_font(&lv_font_montserrat_20), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_text_kb, lv_color_hex(COLOR_CARD), LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_text_kb, lv_color_hex(COLOR_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_radius(s_text_kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_text_kb, 0, LV_PART_ITEMS);
    lv_obj_remove_flag(s_text_kb, LV_OBJ_FLAG_GESTURE_BUBBLE);   /* a sloppy swipe mustn't lose the text */
    lv_keyboard_set_textarea(s_text_kb, s_text_ta);
    lv_obj_add_event_cb(s_text_kb, on_text_ready, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_text_kb, on_text_cancel, LV_EVENT_CANCEL, NULL);
}

static void build_text_page(lv_obj_t *tile)
{
    s_text = lv_obj_create(tile);
    lv_obj_remove_style_all(s_text);
    lv_obj_set_size(s_text, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_text, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_text, LV_OBJ_FLAG_HIDDEN);
    catch_swipes(s_text);
    /* No back button on the minimal-face board (see page()): the
     * swipe-right gesture caught above is the way out there too. */
    lv_obj_t *back = muse_board->minimal_face ? NULL : back_button(s_text);

    /* Between the back arrow and its mirror image. */
    s_text_title = label(s_text, &lv_font_montserrat_20, COLOR_ACCENT, "");
    lv_obj_set_width(s_text_title, 150);
    lv_obj_set_style_text_align(s_text_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_text_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(s_text_title, LV_ALIGN_TOP_MID, 0, 40);

    const lv_font_t *font = &lv_font_montserrat_20;
    const lv_font_t *display_font = settings_font(font);
    int h = text_field_h(), border = 2;
    int pad = (h - 2 * border - lv_font_get_line_height(display_font)) / 2;
    s_text_ta = lv_textarea_create(s_text);
    lv_textarea_set_one_line(s_text_ta, true);
    lv_obj_set_size(s_text_ta, text_field_w(), h);
    lv_obj_set_style_text_font(s_text_ta, display_font, 0);
    lv_obj_set_style_pad_ver(s_text_ta, pad > 0 ? pad : 0, 0);
    lv_obj_set_style_pad_hor(s_text_ta, 14, 0);
    lv_obj_set_style_bg_color(s_text_ta, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_text_color(s_text_ta, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_border_color(s_text_ta, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_text_ta, border, 0);
    lv_obj_set_style_radius(s_text_ta, 14, 0);
    if (wide_layout()) {
        /* Large panels keep a steady cursor. */
        lv_obj_set_style_anim_duration(s_text_ta, 0, LV_PART_CURSOR | LV_STATE_FOCUSED);
    }
    lv_obj_set_style_text_font(s_text_ta, settings_font(&lv_font_montserrat_16), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_text_color(s_text_ta, lv_color_hex(COLOR_DIM), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_add_state(s_text_ta, LV_STATE_FOCUSED);
    if (muse_board->epaper) {
        /* The theme blinks the cursor every 400 ms, and an e-paper panel
         * refreshes only once the screen has stopped changing. */
        lv_obj_set_style_anim_duration(s_text_ta, 0, LV_PART_CURSOR);
    }
    lv_obj_align(s_text_ta, LV_ALIGN_TOP_MID, 0, text_field_y());
    if (text_compact()) {
        if (back) {
            lv_obj_set_size(back, 48, TEXT_COMPACT_FIELD_H);
            lv_obj_align(back, LV_ALIGN_TOP_LEFT, 4, 0);
        }
        single_line(s_text_title, muse_board->width - 120);   /* a long SSID mustn't wrap onto the field */
        lv_obj_align(s_text_title, LV_ALIGN_TOP_MID, 0, 10);
    }

    /* A full keyboard's keys are too small to hit on a screen under 2", or a narrow one. */
    if (muse_board->diagonal_in >= 2.0f && !narrow_panel()) {
        build_keyboard();
        return;
    }

    /* The keys out to the screen's edges, and the rest squeezed in above them:
     * the back arrow beside the field, the title over both. On a
     * minimal-face board the fixed chrome owns the top of the screen
     * (MINIMAL_TEXT_TOP): title, field, arrow and keypad all move down
     * by the same amount, keeping their spacing. */
    const int text_top_extra = muse_board->minimal_face ? MINIMAL_TEXT_TOP : 0;
    int top = text_y(98) + text_top_extra;
    if (narrow_panel()) {
        /* Portrait panels need a header inside the screen, not the round layout. */
        lv_obj_set_style_text_font(s_text_title, &lv_font_montserrat_16, 0);
        single_line(s_text_title, muse_board->width - 16);
        lv_obj_align(s_text_title, LV_ALIGN_TOP_MID, 0, 8);
        lv_obj_set_width(s_text_ta, muse_board->width - 60);
        lv_obj_align(s_text_ta, LV_ALIGN_TOP_RIGHT, -4, 36);
        if (back) {
            lv_obj_set_size(back, 48, h);
            lv_obj_align(back, LV_ALIGN_TOP_LEFT, 4, 36);
        }
        top = 92;
    } else {
        lv_obj_align(s_text_title, LV_ALIGN_TOP_MID, 0, text_y(16) + text_top_extra);
        lv_obj_set_width(s_text_title, text_px(180));
        lv_obj_set_width(s_text_ta, text_px(224));
        lv_obj_align(s_text_ta, LV_ALIGN_TOP_MID, 0, text_y(44) + text_top_extra);
        if (back) {
            lv_obj_set_size(back, text_px(48), h);
            lv_obj_align(back, LV_ALIGN_TOP_MID, -text_px(140), text_y(44) + text_top_extra);
        }
    }
    s_text_kp = muse_keypad_create(s_text, s_text_ta, muse_board->round);
    /* The keypad stops gestures bubbling to the page, so on the board
     * without a back button a right swipe starting on the keys would
     * go nowhere: catch it on the keypad itself too. */
    catch_swipes(s_text_kp);
    lv_obj_set_size(s_text_kp, muse_board->width, muse_board->height - top);
    lv_obj_align(s_text_kp, LV_ALIGN_TOP_MID, 0, top);
    if (muse_board->round) {
        /* Lifts the bottom row's labels inside the circle. The button matrix
         * stretches edge keys' taps over padding up to LV_DPI_DEF / 10, and not
         * at all over more, so this much keeps them reaching the edge. */
        lv_obj_set_style_pad_bottom(s_text_kp, LV_DPI_DEF / 10, 0);
    }
    lv_obj_add_event_cb(s_text_kp, on_text_ready, LV_EVENT_READY, NULL);
}

/* The hint shows in the empty field, so keep it short. */
static void open_text(const char *title, const char *initial, bool password, int max_len, const char *hint,
                      text_done_cb_t done, lv_obj_t *back)
{
    if (!s_text) {
        build_text_page(s_tile);
    }
    set_text(s_text_title, title);
    lv_textarea_set_max_length(s_text_ta, max_len);
    lv_textarea_set_password_mode(s_text_ta, password);
    lv_textarea_set_text(s_text_ta, initial ? initial : "");
    lv_textarea_set_placeholder_text(s_text_ta, hint ? hint : "");
    if (s_text_kp) {
        muse_keypad_reset(s_text_kp, password);
    } else {
        lv_keyboard_set_mode(s_text_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
        fit_show_button(password);
    }
    s_text_done = done;
    s_text_back = back;
    show(s_text);
}

/* ---------- Wi-Fi ---------- */

static void on_wifi_sw(lv_event_t *e)
{
    muse_settings_set_wifi_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void on_wifi_scan(lv_event_t *e)
{
    (void)e;
    muse_wifi_scan();
}

static void on_wifi_pass(const char *pass)
{
    muse_settings_set_wifi(s_join_ssid, pass);
}

static bool is_saved(const char *ssid)
{
    for (int i = 0; i < s_saved_n; i++) {
        if (!strcmp(s_saved[i].ssid, ssid)) {
            return true;
        }
    }
    return false;
}

/* A saved network asks again too, in case its password changed. */
static void on_wifi_ap(lv_event_t *e)
{
    const muse_wifi_ap_t *ap = &s_aps[(int)(intptr_t)lv_event_get_user_data(e)];
    strlcpy(s_join_ssid, ap->ssid, sizeof(s_join_ssid));
    if (ap->secure) {
        open_text(ap->ssid, "", true, MUSE_PASS_MAX, "Password", on_wifi_pass, s_wifi);
    } else {
        muse_settings_set_wifi(s_join_ssid, "");
    }
}

static void on_other_ssid(const char *ssid)
{
    if (!ssid[0]) {
        return;
    }
    strlcpy(s_join_ssid, ssid, sizeof(s_join_ssid));
    open_text(ssid, "", true, MUSE_PASS_MAX, "Empty if it's open", on_wifi_pass, s_wifi);
}

static void on_wifi_other(lv_event_t *e)
{
    (void)e;
    open_text("Other network", "", false, MUSE_SSID_MAX, "Network name", on_other_ssid, s_wifi);
}

/* Two taps within a few seconds forget a saved network. */
static void on_wifi_saved(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    int64_t now = esp_timer_get_time();
    if (s_forget_armed == i && now - s_forget_armed_us < 4000000) {
        muse_wifi_forget(s_saved[i].ssid);
        s_forget_armed = -1;
        return;
    }
    s_forget_armed = i;
    s_forget_armed_us = now;
}

static bool same_saved(const muse_wifi_saved_t *a, int n)
{
    if (n != s_saved_n) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (strcmp(a[i].ssid, s_saved[i].ssid) || a[i].hidden != s_saved[i].hidden) {
            return false;
        }
    }
    return true;
}

static void rebuild_saved_list(void)
{
    muse_wifi_saved_t saved[MUSE_WIFI_SAVED_MAX];
    int n = muse_wifi_saved(saved, MUSE_WIFI_SAVED_MAX);
    if (same_saved(saved, n)) {
        return;
    }
    memcpy(s_saved, saved, n * sizeof(saved[0]));
    s_saved_n = n;
    s_forget_armed = -1;
    s_shown_scan_gen = UINT32_MAX;   /* re-mark the saved ones in the scan list */
    lv_obj_clean(s_wifi_saved);
    group_reset(s_wifi_saved);
    lv_obj_set_flag(s_wifi_saved_hdr, LV_OBJ_FLAG_HIDDEN, n == 0);
    lv_obj_set_flag(s_wifi_saved, LV_OBJ_FLAG_HIDDEN, n == 0);
    for (int i = 0; i < n; i++) {
        row(s_wifi_saved, LV_SYMBOL_WIFI, saved[i].ssid, &s_saved_vals[i], on_wifi_saved, (void *)(intptr_t)i);
    }
}

static void tick_saved_list(const muse_wifi_status_t *w)
{
    if (s_forget_armed >= 0 && esp_timer_get_time() - s_forget_armed_us >= 4000000) {
        s_forget_armed = -1;
    }
    for (int i = 0; i < s_saved_n; i++) {
        const char *text = "";
        uint32_t color = COLOR_DIM;
        if (i == s_forget_armed) {
            text = "Tap to forget";
            color = COLOR_DANGER;
        } else if (w->state == MUSE_WIFI_CONNECTED && !strcmp(w->ssid, s_saved[i].ssid)) {
            text = TR("Connected", "已连接");
            color = COLOR_OK;
        } else if (s_saved[i].hidden) {
            text = "Hidden";
        }
        set_text(s_saved_vals[i], text);
        lv_obj_set_style_text_color(s_saved_vals[i], lv_color_hex(color), 0);
    }
}

/* Returns true when fresh results include a saved network. */
static bool rebuild_scan_list(void)
{
    uint32_t gen;
    int n = muse_wifi_scan_results(s_aps, MAX_APS, &gen);
    if (gen == s_shown_scan_gen) {
        return false;
    }
    bool fresh = s_shown_scan_gen != UINT32_MAX, saved_seen = false;
    s_shown_scan_gen = gen;
    lv_obj_clean(s_wifi_list);
    group_reset(s_wifi_list);
    for (int i = 0; i < n; i++) {
        lv_obj_t *v;
        row(s_wifi_list, NULL, s_aps[i].ssid, &v, on_wifi_ap, (void *)(intptr_t)i);
        bool saved = is_saved(s_aps[i].ssid);
        saved_seen |= saved;
        char buf[24];
        if (muse_board->epaper) {
            snprintf(buf, sizeof(buf), "%s", saved ? "saved" : s_aps[i].secure ? "secured" : "open");
        } else {
            snprintf(buf, sizeof(buf), "%s%d dBm", saved ? "saved  " : (s_aps[i].secure ? "" : "open  "), s_aps[i].rssi);
        }
        lv_label_set_text(v, buf);
    }
    if (gen && !n) {
        lv_obj_t *l = note(s_wifi_list, "No networks found");
        lv_obj_set_style_pad_ver(l, 12, 0);
    }
    return fresh && saved_seen;
}

static bool sta_mac(uint8_t m[6])
{
#if CONFIG_ESP_HOSTED_ENABLED
    /* The Wi-Fi coprocessor's, asked once: the call queues behind its other RPCs. */
    static uint8_t s_mac[6];
    static bool s_have;
    if (!s_have) {
        s_have = esp_wifi_get_mac(WIFI_IF_STA, s_mac) == ESP_OK;
    }
    memcpy(m, s_mac, sizeof(s_mac));
    return s_have;
#else
    return esp_read_mac(m, ESP_MAC_WIFI_STA) == ESP_OK;
#endif
}

static void build_wifi_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_wifi = page(tile, "WI-FI", true, &list);
    s_shown_scan_gen = UINT32_MAX;   /* the lists start empty */
    s_saved_n = -1;
    s_forget_armed = -1;
    lv_obj_t *sw_group = group(list);
    s_wifi_sw = switch_row(sw_group, "Wi-Fi", muse_settings_wifi_on(), on_wifi_sw);
    s_wifi_status = note(list, "");

    s_wifi_saved_hdr = section(list, TR("Saved networks", "已保存的网络"));
    lv_obj_add_flag(s_wifi_saved_hdr, LV_OBJ_FLAG_HIDDEN);
    s_wifi_saved = group(list);
    lv_obj_add_flag(s_wifi_saved, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *scan_group = group(list);
    s_wifi_scan_btn = button(scan_group, TR(LV_SYMBOL_REFRESH "  Scan for networks", LV_SYMBOL_REFRESH "  扫描网络"),
                             COLOR_ACCENT, on_wifi_scan, &s_wifi_scan_lbl);
    s_wifi_list = group(list);

    lv_obj_t *other_group = group(list);
    row(other_group, LV_SYMBOL_EDIT, TR("Other network...", "其他网络..."), NULL, on_wifi_other, NULL);
    lv_obj_t *mac = info_row(other_group, TR("MAC address", "MAC 地址"));
    uint8_t m[6];
    if (sta_mac(m)) {
        char buf[18];
        snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        lv_label_set_text(mac, buf);
    }
    note(list, TR("Muse remembers up to 8 networks and joins the strongest one in range. Tap a saved one twice to "
                  "forget it.",
                  "Muse 最多记住 8 个网络，自动连范围内信号最强的。连点两下已存的网络可以忘记它。"));
}

static void tick_wifi(void)
{
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    char buf[128];
    switch (w.state) {
    case MUSE_WIFI_OFF:
        strlcpy(buf, TR("Wi-Fi is off", "无线网已关闭"), sizeof(buf));
        break;
    case MUSE_WIFI_NO_NETWORK:
        strlcpy(buf, TR("No saved networks. Scan and pick one.", "没有已存网络，扫描选一个。"), sizeof(buf));
        break;
    case MUSE_WIFI_CONNECTING:
        snprintf(buf, sizeof(buf), TR("Joining %s\n%s", "正在加入 %s\n%s"), w.ssid, w.detail);
        break;
    case MUSE_WIFI_CONNECTED:
        if (muse_board->epaper) {
            snprintf(buf, sizeof(buf), TR("Connected to %s\n%s", "已连接到 %s\n%s"), w.ssid, w.ip);
        } else {
            snprintf(buf, sizeof(buf), TR("Connected to %s\n%s  -  %d dBm", "已连接到 %s\n%s  -  %d dBm"), w.ssid, w.ip, w.rssi);
        }
        break;
    case MUSE_WIFI_NOT_NEARBY:
        strlcpy(buf, TR("No saved network nearby\nLooking again within a minute", "附近没有已存网络\n一分钟内再找"), sizeof(buf));
        break;
    case MUSE_WIFI_FAILED:
    default:
        snprintf(buf, sizeof(buf), TR("Couldn't join %s\n%s", "加入不了 %s\n%s"), w.ssid, w.detail);
        break;
    }
    set_text(s_wifi_status, buf);
    lv_obj_set_style_text_color(s_wifi_status, lv_color_hex(w.state == MUSE_WIFI_CONNECTED ? COLOR_OK :
                                                            w.state == MUSE_WIFI_FAILED ? COLOR_WARN : COLOR_DIM), 0);

    bool on = w.state != MUSE_WIFI_OFF;
    if (on != lv_obj_has_state(s_wifi_sw, LV_STATE_CHECKED)) {
        lv_obj_set_state(s_wifi_sw, LV_STATE_CHECKED, on);
    }
    lv_obj_set_flag(s_wifi_scan_btn, LV_OBJ_FLAG_HIDDEN, !on);
    lv_obj_set_flag(s_wifi_list, LV_OBJ_FLAG_HIDDEN, !on);
    set_text(s_wifi_scan_lbl, muse_wifi_scanning() ? TR("Scanning...", "扫描中...")
                                                   : TR(LV_SYMBOL_REFRESH "  Scan for networks", LV_SYMBOL_REFRESH "  扫描网络"));
    rebuild_saved_list();
    tick_saved_list(&w);
    /* The scan found one: join it now rather than at the next look. */
    if (rebuild_scan_list() && w.state == MUSE_WIFI_NOT_NEARBY) {
        muse_wifi_apply();
    }
}

/* ---------- Hatch ---------- */

static void on_hatch_host_done(const char *text) { muse_settings_set_hatch_host(text); }
static void on_hatch_vm_done(const char *text) { muse_settings_set_hatch_vm(text); }

static void on_hatch_token_done(const char *text)
{
    if (text[0]) {
        muse_settings_set_hatch_token(text, false);
    }
}

/* A valid token is stored and the device restarts to use it. */
static void on_hatch_sdk_token_done(const char *text)
{
    if (text[0] && !muse_link_sdk_token_set(text)) {
        s_sdk_token_bad_us = esp_timer_get_time();
    }
}

static void on_hatch_sdk_token(lv_event_t *e)
{
    (void)e;
    open_text("SDK token", "", true, 48 /* mgst_ and 43 more */, TR("Empty keeps the current one; a new one restarts", "留空保持现在的；填新的会重启"),
              on_hatch_sdk_token_done, s_hatch);
}

static void on_hatch_host(lv_event_t *e)
{
    (void)e;
    char host[MUSE_HOST_MAX + 1];
    muse_settings_hatch_host(host);
    open_text(TR("Muse server", "Muse 服务器"), host, false, MUSE_HOST_MAX, TR("Empty for the default", "留空用默认"), on_hatch_host_done, s_hatch);
}

static void on_hatch_vm(lv_event_t *e)
{
    (void)e;
    char vm[MUSE_VM_MAX + 1];
    muse_settings_hatch_vm(vm);
    open_text("VM ID", vm, false, MUSE_VM_MAX, TR("Optional", "可选"), on_hatch_vm_done, s_hatch);
}

static void on_hatch_token(lv_event_t *e)
{
    (void)e;
    open_text(TR("Device token", "设备令牌"), "", true, MUSE_TOKEN_MAX, TR("Empty keeps the current one", "留空保持现在的"), on_hatch_token_done, s_hatch);
}

static void on_hatch_test(lv_event_t *e)
{
    (void)e;
    muse_hatch_test();
}

/* Two taps within a few seconds: this wipes Wi-Fi and the Muse app pairing. */
static void on_link_reset(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    if (s_link_reset_armed_us && now - s_link_reset_armed_us < 5000000) {
        set_text(s_link_reset_lbl, TR("Resetting...", "重置中..."));
        muse_link_reset_setup();
        return;
    }
    s_link_reset_armed_us = now;
    set_text(s_link_reset_lbl, TR("Tap again to reset", "再点一次重置"));
}

static void build_hatch_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_hatch = page(tile, "MUSE", true, &list);
    s_link_reset_armed_us = 0;
    s_link_status = note(list, "");
    lv_obj_t *reset_group = group(list);
    button(reset_group, TR("Reset pairing", "重置配对"), COLOR_DANGER, on_link_reset, &s_link_reset_lbl);
    s_hatch_status = note(list, "");
    lv_obj_t *fields = group(list);
    row(fields, NULL, TR("Server", "服务器"), &s_hatch_host, on_hatch_host, NULL);
    row(fields, NULL, "VM ID", &s_hatch_vm, on_hatch_vm, NULL);
    row(fields, NULL, TR("Device token", "设备令牌"), &s_hatch_token, on_hatch_token, NULL);
    row(fields, NULL, "SDK token", &s_hatch_sdk_token, on_hatch_sdk_token, NULL);
    lv_obj_t *test_group = group(list);
    button(test_group, TR("Test connection", "测试连接"), COLOR_ACCENT, on_hatch_test, NULL);
    note(list, TR("Pair with the Muse app to use your account; a device token here overrides it, and a long one is "
                  "easier to send over Bluetooth. The VM ID picks one of your VMs. The SDK token is from "
                  "gadgets.muse.ai; one set here replaces the firmware's. "
                  "Reset pairing forgets Wi-Fi and the app pairing, then restarts.",
                  "用 Muse 应用配对后就能用你的账号；在这里填的设备令牌会覆盖配对的，长令牌用蓝牙发更容易。"
                  "VM ID 用来指定一台虚拟机。SDK 令牌来自 gadgets.muse.ai，在这里填的会替换固件自带的。"
                  "重置配对会忘记无线网和应用配对，然后重启。"));
}

static void tick_hatch(void)
{
    char link[96];
    const char *paired = !muse_link_hatch_linked()    ? TR("not paired", "未配对")
                         : muse_link_sdk_token_changed() ? TR("paired with another SDK token, pair again to use this one",
                                                              "用了另一个 SDK 令牌配对，要用这个请重新配对")
                                                         : TR("paired", "已配对");
    snprintf(link, sizeof(link), TR("Muse app: %s\n%s", "Muse 应用：%s\n%s"), paired, link_state_display_name(muse_link_state()));
    set_text(s_link_status, link);
    if (s_link_reset_armed_us && esp_timer_get_time() - s_link_reset_armed_us >= 5000000) {
        s_link_reset_armed_us = 0;
        set_text(s_link_reset_lbl, TR("Reset pairing", "重置配对"));
    }

    muse_hatch_status_t h;
    muse_hatch_status(&h);
    char buf[96];
    if (h.detail[0]) {
        snprintf(buf, sizeof(buf), "%s\n%s", hatch_state_display_name(h.state), h.detail);
    } else {
        strlcpy(buf, hatch_state_display_name(h.state), sizeof(buf));
    }
    set_text(s_hatch_status, buf);
    lv_obj_set_style_text_color(s_hatch_status, lv_color_hex(h.state == MUSE_HATCH_REACHABLE ? COLOR_OK :
                                                             h.state == MUSE_HATCH_UNREACHABLE ? COLOR_WARN : COLOR_DIM), 0);

    char host[MUSE_HOST_MAX + 1], vm[MUSE_VM_MAX + 1];
    muse_settings_hatch_host(host);
    muse_settings_hatch_vm(vm);
    set_text(s_hatch_host, host);
    /* One set here, else the one it connected to. */
    set_text(s_hatch_vm, vm[0] ? vm : h.vm_id[0] ? h.vm_id : TR("Not set", "未设置"));
    /* The device token is a credential, so none of it shows. Pairing stores one
     * (muse_link_hatch_linked); one typed in here overrides it. */
    set_text(s_hatch_token, muse_settings_hatch_token_len() ? TR("Set here", "在这里设置的") :
                            muse_link_hatch_linked() ? TR("Set", "已设置") : TR("Not set", "未设置"));
    /* The hint gadgets.muse.ai shows. */
    const char *sdk = muse_link_sdk_token();
    if (sdk) {
        snprintf(buf, sizeof(buf), "%.12s...", sdk);
    }
    if (s_sdk_token_bad_us && esp_timer_get_time() - s_sdk_token_bad_us < 5000000) {
        set_text(s_hatch_sdk_token, TR("Not a token", "不是令牌"));
    } else {
        s_sdk_token_bad_us = 0;
        set_text(s_hatch_sdk_token, sdk ? buf : TR("Not set", "未设置"));
    }
}

/* ---------- Bluetooth ---------- */

static void on_ble_sw(lv_event_t *e)
{
    muse_settings_set_ble_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void on_ble_forget(lv_event_t *e)
{
    (void)e;
    muse_ble_forget_all();
}

static void build_ble_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_ble = page(tile, TR("BLUETOOTH", "蓝牙"), true, &list);
    lv_obj_t *sw_group = group(list);
    s_ble_sw = switch_row(sw_group, TR("Phone setup", "手机设置"), muse_settings_ble_on(), on_ble_sw);
    s_ble_status = note(list, "");
    lv_obj_t *forget_group = group(list);
    button(forget_group, TR("Forget paired phones", "忘记配对的手机"), COLOR_DANGER, on_ble_forget, NULL);
    note(list, TR("When on, Muse is visible to phones nearby. Open tools/ble_setup.html in Chrome, "
                  "connect, and enter the code Muse shows to pair.",
                  "打开后，附近的手机能看到 Muse。在 Chrome 里打开 tools/ble_setup.html，连接后输入 Muse 显示的代码配对。"));
}

static void tick_ble(void)
{
    muse_ble_status_t b;
    muse_ble_status(&b);
    char buf[96];
    switch (b.state) {
    case MUSE_BLE_OFF:
        strlcpy(buf, TR("Off", "关"), sizeof(buf));
        break;
    case MUSE_BLE_ADVERTISING:
        snprintf(buf, sizeof(buf), TR("Visible as %s", "可见为 %s"), b.name);
        break;
    case MUSE_BLE_CONNECTED:
    default:
        snprintf(buf, sizeof(buf), TR("Phone connected\n%s", "手机已连接\n%s"), b.secure ? TR("Paired", "已配对") : TR("Waiting for pairing", "等待配对"));
        break;
    }
    set_text(s_ble_status, buf);
    lv_obj_set_style_text_color(s_ble_status, lv_color_hex(b.state == MUSE_BLE_CONNECTED && b.secure ? COLOR_OK : COLOR_DIM), 0);
    bool on = muse_settings_ble_on();
    if (on != lv_obj_has_state(s_ble_sw, LV_STATE_CHECKED)) {
        lv_obj_set_state(s_ble_sw, LV_STATE_CHECKED, on);
    }
}

/* ---------- Sound ---------- */

static void set_val(lv_obj_t *l, const char *fmt, int v)
{
    char buf[16];
    snprintf(buf, sizeof(buf), fmt, v);
    set_text(l, buf);
}

static void on_speaker_sw(lv_event_t *e)
{
    muse_settings_set_speaker_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void on_mode_choice(lv_event_t *e)
{
    muse_settings_set_gadget_mode((int)(intptr_t)lv_event_get_user_data(e));
}

static esp_timer_handle_t s_lang_restart_timer;

static void lang_restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void on_lang_choice(lv_event_t *e)
{
    int lang = (int)(intptr_t)lv_event_get_user_data(e);
    if (lang == muse_settings_lang()) {
        return;
    }
    muse_settings_set_lang(lang);
    /* Pages are built once, in the language of their build, while the
     * face and the captions read the setting as they draw: restart so
     * everything comes up in the new language. Pairing, Wi-Fi, the mode
     * and the language itself are in NVS and survive. */
    if (!s_lang_restart_timer) {
        const esp_timer_create_args_t args = { .callback = lang_restart_cb, .name = "lang_restart" };
        if (esp_timer_create(&args, &s_lang_restart_timer) != ESP_OK) {
            esp_restart();
            return;
        }
    }
    esp_timer_start_once(s_lang_restart_timer, 600000);
}

#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
static void on_notes_sw(lv_event_t *e)
{
    muse_settings_set_voice_notes(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}
#endif

static void on_volume(lv_event_t *e)
{
    int v = lv_slider_get_value(s_vol_sl);
    set_val(s_vol_val, "%d%%", v);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        muse_settings_set_volume(v);
        muse_voice_request_chirp();
    } else {
        muse_audio_set_volume(v);
    }
}

static void on_gain(lv_event_t *e)
{
    int db = lv_slider_get_value(s_gain_sl) * 3;
    set_val(s_gain_val, "%d dB", db);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        muse_settings_set_mic_gain(db);
    } else {
        muse_audio_set_mic_gain(db);
    }
}

static void on_bright(lv_event_t *e)
{
    int v = lv_slider_get_value(s_bright_sl);
    set_val(s_bright_val, "%d%%", v);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        muse_settings_set_brightness(v);
    } else {
        muse_ui_preview_brightness(v);
    }
}

static void build_sound_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    if (screen_only()) {
        /* No speaker or mic: the page is just the screen's brightness. */
        s_sound = page(tile, TR("SCREEN", "屏幕"), true, &list);
        s_bright_sl = slider(list, TR("Brightness", "亮度"), 10, 100, muse_settings_brightness(), &s_bright_val, on_bright);
        set_val(s_bright_val, "%d%%", muse_settings_brightness());
        return;
    }
    s_sound = page(tile, SOUND_TITLE, true, &list);
    section(list, SOUND_MODE_HINT);
    lv_obj_t *mode_group = group(list);
    for (int k = 0; k < SELECTABLE_MODE_COUNT; k++) {
        int i = kSelectableModes[k];
        row(mode_group, NULL, gadget_mode_name(i), &s_mode_checks[i], on_mode_choice,
            (void *)(intptr_t)i);
        lv_obj_set_style_text_color(s_mode_checks[i], lv_color_hex(COLOR_IOS_BLUE), 0);
    }
    note(list, SOUND_MODE_DESC);
    /* The language rows moved to their own page off the home list
     * (build_language_page); the Sound page keeps sound only. */
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
    lv_obj_t *notes_group = group(list);
    s_notes_sw = switch_row(notes_group, "Voice notes", muse_settings_voice_notes(), on_notes_sw);
    note(list, "Off: hold yellow to talk live, release to listen; blue ends the call. "
               "On: hold yellow to send a voice note. Applies to the next call.");
#endif
    if (muse_board->audio_init) {
        lv_obj_t *spk_group = group(list);
        s_spk_sw = switch_row(spk_group, SOUND_SPEAKER, muse_settings_speaker_on(), on_speaker_sw);
        s_vol_sl = slider(spk_group, SOUND_VOLUME, 0, 100, muse_settings_volume(), &s_vol_val, on_volume);
    }
    s_gain_sl = slider(list, SOUND_GAIN, 0, MUSE_MIC_GAIN_MAX / 3, muse_settings_mic_gain() / 3, &s_gain_val, on_gain);

    lv_obj_t *meter_group = group(list);
    lv_obj_t *meter = lv_obj_create(meter_group);
    lv_obj_remove_style_all(meter);
    lv_obj_set_size(meter, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(meter, 8, 0);
    lv_obj_remove_flag(meter, LV_OBJ_FLAG_SCROLLABLE);
    label(meter, &lv_font_montserrat_16, COLOR_DIM, TR("Mic level", "麦克风电平"));
    s_mic_val = label(meter, &lv_font_montserrat_16, COLOR_DIM, "");
    lv_obj_align(s_mic_val, narrow_panel() ? LV_ALIGN_TOP_LEFT : LV_ALIGN_TOP_RIGHT,
                 0, narrow_panel() ? 22 : 0);
    s_mic_bar = lv_bar_create(meter);
    lv_obj_set_size(s_mic_bar, lv_pct(94), 10);
    lv_obj_align(s_mic_bar, LV_ALIGN_TOP_MID, 0, narrow_panel() ? 48 : 26);
    lv_bar_set_range(s_mic_bar, 0, 60);   /* -70..-10 dBFS */
    lv_obj_set_style_bg_color(s_mic_bar, lv_color_hex(0x2a2345), LV_PART_MAIN);
    lv_obj_set_style_anim_duration(s_mic_bar, 80, 0);
    if (muse_board->epaper) {
        lv_obj_add_flag(meter, LV_OBJ_FLAG_HIDDEN);
    } else {
        note(list, TR("Talk at arm's length: the bar should reach green (-30 to -15 dBFS) without going orange.",
                      "隔一臂远说话：电平条到绿色（-30 到 -15 dBFS）、别冲到橙色最好。"));
    }

    /* No brightness slider here (Hugh, 2026-11-24): brightness
     * belongs to the Screen page (and the quick tile) — the copy
     * this page carried since the upstream import is gone. The
     * screen_only() fallback above keeps its slider: on a board
     * with neither speaker nor mic this page IS the screen page. */
    if (s_vol_val) set_val(s_vol_val, "%d%%", muse_settings_volume());
    set_val(s_gain_val, "%d dB", muse_settings_mic_gain() / 3 * 3);
}

static void tick_sound(void)
{
    if (screen_only()) {
        return;
    }
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
    lv_obj_set_state(s_notes_sw, LV_STATE_CHECKED, muse_settings_voice_notes());
#endif
    bool on = muse_settings_speaker_on();   /* also toggled from the face */
    if (s_spk_sw && on != lv_obj_has_state(s_spk_sw, LV_STATE_CHECKED)) {
        lv_obj_set_state(s_spk_sw, LV_STATE_CHECKED, on);
    }
    int gm = muse_settings_gadget_mode();
    for (int i = 0; i < GADGET_MODE_COUNT; i++) {
        if (s_mode_checks[i]) set_text(s_mode_checks[i], i == gm ? LV_SYMBOL_OK : "");
    }
    if (muse_board->epaper) return;
    float db = muse_voice_monitor_db();
    int v = (int)(db + 70.0f);
    v = v < 0 ? 0 : (v > 60 ? 60 : v);
    lv_bar_set_value(s_mic_bar, v, LV_ANIM_ON);
    uint32_t color = db > -12.0f ? COLOR_WARN : (db > -30.0f ? COLOR_OK : COLOR_ACCENT);
    lv_obj_set_style_bg_color(s_mic_bar, lv_color_hex(color), LV_PART_INDICATOR);
    set_val(s_mic_val, "%d dBFS", (int)db);
}

/* ---------- Wake ---------- */

/* Seamless wake (Hugh, 2026-11-24 settings; the feature itself
 * landed in 1123o, 2026-11-25): the switch and what a detection
 * does — wake at once, or judge first. The wake word is fixed
 * ("Hi Muse", the one trained model), so there is no word choice
 * any more; the stored wake_word setting stays in NVS, unused.
 * Built from the same blocks as every other page: a switch row
 * and a checkmark choice group. */
static lv_obj_t *s_wake_sw;
static lv_obj_t *s_wake_hint;
static const char *const WAKE_MODE_NAMES_EN[] = { "Wake at once", "Judge first" };
#if CONFIG_MUSE_CJK_FONT
static const char *const WAKE_MODE_NAMES_ZH[] = { "直接唤醒", "先判断" };
#endif
static const char *wake_mode_display_name(int i)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_settings_lang() == MUSE_LANG_ZH) {
        return WAKE_MODE_NAMES_ZH[i];
    }
#endif
    return WAKE_MODE_NAMES_EN[i];
}
#define WAKE_MODE_COUNT (int)(sizeof(WAKE_MODE_NAMES_EN) / sizeof(WAKE_MODE_NAMES_EN[0]))
/* Same guard as the gadget modes: the rows are indexed by the
 * settings enum and cast straight to it. */
_Static_assert(WAKE_MODE_COUNT == MUSE_WAKE_MODE_COUNT,
               "WAKE_MODE_NAMES names every wake mode");
static lv_obj_t *s_wake_mode_checks[WAKE_MODE_COUNT];

static void tick_wake(void);

static void on_wake_sw(lv_event_t *e)
{
    muse_settings_set_wake_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
    tick_wake();
}

static void on_wake_mode_choice(lv_event_t *e)
{
    muse_settings_set_wake_mode((int)(intptr_t)lv_event_get_user_data(e));
    tick_wake();
}

static void build_wake_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_wake = page(tile, TR("WAKE-UP", "无感唤醒"), true, &list);
    lv_obj_t *sw_group = group(list);
    s_wake_sw = switch_row(sw_group, TR("Seamless wake", "无感唤醒"), muse_settings_wake_on(), on_wake_sw);
    lv_obj_t *mode_hdr = section(list, TR("Wake when:", "唤醒方式："));
    lv_label_set_long_mode(mode_hdr, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_t *mode_group = group(list);
    for (int i = 0; i < WAKE_MODE_COUNT; i++) {
        row(mode_group, NULL, wake_mode_display_name(i), &s_wake_mode_checks[i], on_wake_mode_choice,
            (void *)(intptr_t)i);
        lv_obj_set_style_text_color(s_wake_mode_checks[i], lv_color_hex(COLOR_IOS_BLUE), 0);
    }
    note(list, TR("In Talk mode, say \"Hi Muse\" to wake it. It only listens while plugged in: on the screen saver or awake and idle. A dark screen never wakes. Switching it on starts listening at once when there is memory to spare, or after a restart.",
                  "语音对讲模式下，喊「嗨 Muse」即可唤醒。仅在插着电源时监听：屏保中或亮屏空闲时有效，熄屏不唤醒。开启时内存够就立即开始监听，不够时重启后开始监听。"));
    s_wake_hint = note(list, "");
}

static void tick_wake(void)
{
    if (s_wake_sw) {   /* the switch can also move from the serial bench */
        bool on = muse_settings_wake_on();
        if (on != lv_obj_has_state(s_wake_sw, LV_STATE_CHECKED)) {
            lv_obj_set_state(s_wake_sw, LV_STATE_CHECKED, on);
        }
    }
    int mode = muse_settings_wake_mode();
    for (int i = 0; i < WAKE_MODE_COUNT; i++) {
        if (s_wake_mode_checks[i]) set_text(s_wake_mode_checks[i], i == mode ? LV_SYMBOL_OK : "");
    }
    if (s_wake_hint) {
        /* The honest state of a mid-run enable (1123o boot
         * reserve): the switch is on but the detector could not
         * be built in the fragmented steady state, so it is not
         * listening — say so, and say what applies it. The boot
         * window builds it next restart. */
        const char *hint = "";
#if CONFIG_MUSE_WAKE
        if (muse_wake_reserve_state() == 3) {
            hint = TR("Not listening yet: not enough free memory. Restart the gadget to start listening.",
                      "还没开始监听：可用内存不足。重启设备后开始监听。");
        }
#endif
        set_text(s_wake_hint, hint);
    }
}

/* ---------- Language ---------- */

#if CONFIG_MUSE_CJK_FONT
/* Its own page off the home list (it lived on the Sound page until the
 * P8 UI pass). The behaviour is unchanged: on_lang_choice stores the
 * pick and restarts into it. */
static void build_language_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_lang = page(tile, TR("LANGUAGE", "语言"), true, &list);
    lv_obj_t *g = group(list);
    for (int i = 0; i < MUSE_LANG_COUNT; i++) {
        row(g, NULL, i == MUSE_LANG_ZH ? "中文" : "English", &s_lang_checks[i], on_lang_choice,
            (void *)(intptr_t)i);
        lv_obj_set_style_text_color(s_lang_checks[i], lv_color_hex(COLOR_IOS_BLUE), 0);
    }
    note(list, TR("Takes effect after a restart, which happens on its own.",
                  "点选后设备会自动重启并生效。"));
}

static void tick_language(void)
{
    int lg = muse_settings_lang();
    for (int i = 0; i < MUSE_LANG_COUNT; i++) {
        if (s_lang_checks[i]) set_text(s_lang_checks[i], i == lg ? LV_SYMBOL_OK : "");
    }
}
#endif

/* ---------- Sleep ---------- */

static void tick_sleep(void);

static void on_sleep_choice(lv_event_t *e)
{
    int secs = SLEEP_CHOICES[(int)(intptr_t)lv_event_get_user_data(e)];
    muse_settings_set_sleep_s(secs);
    tick_sleep();
}

static void on_sleep_now(lv_event_t *e)
{
    (void)e;
    muse_state_set_asleep(true);
}

static void on_standby_sw(lv_event_t *e)
{
    muse_settings_set_standby_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
    tick_sleep();   /* the "Standby now" button greys and ungrey with the switch */
}

static void on_standby_now(lv_event_t *e)
{
    (void)e;
    if (!muse_settings_standby_on()) {
        return;   /* greyed as well: off means off, no quiet forcing */
    }
    /* A preview, not a setting: the input task forces the standby
     * decider on at once, skipping the plug and posture gates, and
     * holds it until the next tap or press. */
    muse_state_request_standby_now();
}

static void on_standby_br(lv_event_t *e)
{
    int v = lv_slider_get_value(s_standby_br_sl);
    set_val(s_standby_br_val, "%d%%", v);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        muse_settings_set_standby_brightness(v);   /* saved at once; the next standby entry reads it */
    }
}

static void on_screen_bright(lv_event_t *e)
{
    int v = lv_slider_get_value(s_scr_br_sl);
    set_val(s_scr_br_val, "%d%%", v);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        muse_settings_set_brightness(v);   /* the one brightness setting: the quick tile shares it */
    } else {
        muse_ui_preview_brightness(v);
    }
}

static void build_sleep_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_sleep = page(tile, TR("SCREEN", "屏幕"), true, &list);
    s_sleep_shown = -1;
    lv_obj_t *sleep_hdr = section(list, TR("After this long with no activity:", "无操作多久后："));
    lv_label_set_long_mode(sleep_hdr, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_t *g = group(list);
    for (int i = 0; i < SLEEP_COUNT; i++) {
        s_sleep_rows[i] = row(g, NULL, sleep_display_name(i), &s_sleep_checks[i], on_sleep_choice,
                              (void *)(intptr_t)i);
        lv_obj_set_style_text_color(s_sleep_checks[i], lv_color_hex(COLOR_IOS_BLUE), 0);
    }
    if (!muse_board->epaper) {
        /* The screen's own brightness, in its own group above the
         * screensaver's: this one is for normal use, the slider
         * below only while the screensaver shows. */
        lv_obj_t *disp_group = group(list);
        s_scr_br_sl = slider(disp_group, TR("Screen brightness", "屏幕亮度"), 10, 100,
                             muse_settings_brightness(), &s_scr_br_val, on_screen_bright);
        set_val(s_scr_br_val, "%d%%", muse_settings_brightness());
    }
    lv_obj_t *stby_group = group(list);
    s_standby_sw = switch_row(stby_group, TR("Screensaver", "待机屏保"), muse_settings_standby_on(), on_standby_sw);
    s_standby_br_sl = slider(stby_group, TR("Screensaver brightness", "屏保亮度"), 10, 100,
                             muse_settings_standby_brightness(), &s_standby_br_val, on_standby_br);
    set_val(s_standby_br_val, "%d%%", muse_settings_standby_brightness());
    s_standby_now_btn = button(stby_group, TR(LV_SYMBOL_EYE_CLOSE "  Screensaver Now", LV_SYMBOL_EYE_CLOSE "  立即屏保"),
                                COLOR_ACCENT, on_standby_now, NULL);
    lv_obj_set_state(s_standby_now_btn, LV_STATE_DISABLED, !muse_settings_standby_on());
    note(list, TR("Screensaver on: when the time is up, a charging gadget standing upright keeps the sleeping face on at the screensaver brightness instead of turning the screen off; otherwise the screen turns off.",
                  "待机屏保开：到时间时，充电中且立着就不熄屏，显示睡觉脸并降到屏保亮度；否则熄屏。"));
    lv_obj_t *now_group = group(list);
    button(now_group, TR(LV_SYMBOL_EYE_CLOSE "  Screen off now", LV_SYMBOL_EYE_CLOSE "  立即熄屏"), COLOR_ACCENT, on_sleep_now, NULL);
    note(list, TR("Tap the screen or press either button to wake.", "点屏幕或按任意一个键唤醒。"));
}

static const char *sleep_name(int secs)
{
    for (int i = 0; i < SLEEP_COUNT; i++) {
        if (SLEEP_CHOICES[i] == secs) {
            return sleep_display_name(i);
        }
    }
    return TR("Custom", "自定义");
}

static void tick_sleep(void)
{
    if (s_standby_sw) {   /* the switch can also move from the serial bench */
        bool on = muse_settings_standby_on();
        if (on != lv_obj_has_state(s_standby_sw, LV_STATE_CHECKED)) {
            lv_obj_set_state(s_standby_sw, LV_STATE_CHECKED, on);
        }
        if (s_standby_now_btn) {   /* greyed while the feature is off */
            lv_obj_set_state(s_standby_now_btn, LV_STATE_DISABLED, !on);
        }
    }
    int cur = muse_settings_sleep_s();
    for (int i = 0; i < SLEEP_COUNT; i++) {
        set_text(s_sleep_checks[i], SLEEP_CHOICES[i] == cur ? LV_SYMBOL_OK : "");
        if (muse_board->epaper && cur != s_sleep_shown) {
            lv_obj_set_style_bg_color(s_sleep_rows[i],
                                      lv_color_hex(SLEEP_CHOICES[i] == cur ? COLOR_CARD_PRESSED : COLOR_CARD), 0);
        }
    }
    s_sleep_shown = cur;
    if (s_scr_br_sl && !lv_obj_has_state(s_scr_br_sl, LV_STATE_PRESSED)) {
        /* Follow the setting: it can change on the quick tile
         * while this page sits built. */
        int b = muse_settings_brightness();
        if (lv_slider_get_value(s_scr_br_sl) != b) {
            lv_slider_set_value(s_scr_br_sl, b, LV_ANIM_OFF);
            set_val(s_scr_br_val, "%d%%", b);
        }
    }
}

/* ---------- Battery ---------- */

static void on_battery_reset(lv_event_t *e)
{
    (void)e;
    muse_battery_reset();
    s_batt_shown_us = 0;   /* show it now */
}

static void build_battery_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_battery = page(tile, TR("BATTERY", "电池"), true, &list);
    s_batt_shown_us = 0;
    s_batt_status = note(list, "");
    lv_obj_t *g = group(list);
    s_batt_level = info_row(g, TR("Battery", "电池"));
    s_batt_drain = info_row(g, TR("Used", "已用"));
    s_batt_full = info_row(g, TR("A full charge", "满电续航"));
    s_batt_off = info_row(g, TR("Screen off", "关屏时间"));
    s_batt_slept = info_row(g, TR("Chip light sleep", "芯片浅睡"));
    s_batt_wakes = info_row(g, TR("Wakes", "唤醒次数"));
    s_batt_busy = info_row(g, TR("CPU busy", "CPU 忙碌"));
    s_batt_awake = note(list, "");
    lv_obj_t *reset_group = group(list);
    button(reset_group, TR(LV_SYMBOL_REFRESH "  Start over", LV_SYMBOL_REFRESH "  重新开始"), COLOR_ACCENT, on_battery_reset, NULL);
    note(list, TR("Measures from unplugging USB until it's plugged back in. The gauge moves in 1% steps, so give it a "
                  "few hours. Chip light sleep counts time in light sleep; CPU busy is time a core was running a task.",
                  "从拔掉 USB 开始测，到再插上为止。电量按 1% 一格走，给它几个小时。芯片浅睡是浅睡眠的时间；"
                  "CPU 忙碌是有核在跑任务的时间。"));
}

/* A per-mille figure as a percentage. */
static void set_pm(lv_obj_t *l, int pm)
{
    char buf[16] = "-";
    if (pm >= 0) {
        snprintf(buf, sizeof(buf), "%d.%d%%", pm / 10, pm % 10);
    }
    set_text(l, buf);
}

static void tick_battery(void)
{
    int64_t now = esp_timer_get_time();
    if (s_batt_shown_us && now - s_batt_shown_us < (muse_board->epaper ? 30000000 : 1000000)) {
        return;
    }
    s_batt_shown_us = now;
    muse_battery_t b;
    muse_battery_read(&b);
    muse_power_t p = muse_state_power();
    char buf[96], t[24];

    int h = (int)(b.secs / 3600), m = (int)(b.secs / 60 % 60);
    if (h) {
        snprintf(t, sizeof(t), TR("%d h %d min", "%d 小时 %d 分"), h, m);
    } else {
        snprintf(t, sizeof(t), TR("%d min", "%d 分"), m);
    }
    if (!b.started) {
        strlcpy(buf, p.battery_pct < 0 ? TR("No battery", "没有电池") : TR("Unplug USB to start measuring.", "拔掉 USB 开始测量。"), sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), b.running ? TR("On battery for %s", "已用电池 %s") : TR("Last run: %s on battery", "上次用电池：%s"), t);
    }
    set_text(s_batt_status, buf);

    if (p.battery_pct < 0) {
        strlcpy(buf, TR("None", "无"), sizeof(buf));
    } else if (p.battery_mv) {
        snprintf(buf, sizeof(buf), "%s%d%%  %d.%02d V", p.charging ? LV_SYMBOL_CHARGE " " : "", p.battery_pct,
                 p.battery_mv / 1000, p.battery_mv % 1000 / 10);
    } else {
        snprintf(buf, sizeof(buf), "%s%d%%", p.charging ? LV_SYMBOL_CHARGE " " : "", p.battery_pct);
    }
    set_text(s_batt_level, buf);

    int used = b.pct_start - b.pct_now, rate10, full_h;
    if (!b.started) {
        set_text(s_batt_drain, "-");
        set_text(s_batt_full, "-");
    } else if (muse_battery_drain(&b, &rate10, &full_h)) {
        snprintf(buf, sizeof(buf), "%d%%, %d.%d%%/h", used, rate10 / 10, rate10 % 10);
        set_text(s_batt_drain, buf);
        snprintf(buf, sizeof(buf), TR("lasts ~%d h", "约能用 %d 小时"), full_h);
        set_text(s_batt_full, buf);
    } else {
        snprintf(buf, sizeof(buf), TR("%d%% so far", "已用 %d%%"), used > 0 ? used : 0);
        set_text(s_batt_drain, buf);
        set_text(s_batt_full, TR("measuring", "测量中"));
    }

    set_pm(s_batt_off, b.started ? b.screen_off_pm : -1);
    set_pm(s_batt_slept, b.started ? b.slept_pm : -1);
    set_pm(s_batt_busy, b.started ? b.busy_pm : -1);
    if (b.started && b.secs && b.slept_pm >= 0) {
        int per10 = (int)(b.sleeps * 10LL / b.secs);
        snprintf(buf, sizeof(buf), "%d.%d/s", per10 / 10, per10 % 10);
        set_text(s_batt_wakes, buf);
    } else {
        set_text(s_batt_wakes, "-");
    }
    buf[0] = '\0';
    if (b.started && b.awake[0]) {
        snprintf(buf, sizeof(buf), TR("Also kept awake by: %s", "被这些保持唤醒：%s"), b.awake);
    }
    set_text(s_batt_awake, buf);
}

/* ---------- Power ---------- */

static void on_power_off(lv_event_t *e)
{
    (void)e;
    show(s_home);
    muse_ui_show_face();
    muse_input_request_power_off();
}

static void build_power_page(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_power = page(tile, TR("POWER", "电源"), true, &list);
    note(list, TR("Power Muse off completely?", "要完全关机吗？"));
    lv_obj_t *g = group(list);
    button(g, TR(LV_SYMBOL_POWER "  Power off", LV_SYMBOL_POWER "  关机"), COLOR_DANGER, on_power_off, NULL);
    button(g, TR("Cancel", "取消"), COLOR_TEXT, on_back, NULL);
    char text[128];
    const char *power = muse_board->power_button ? muse_board->power_button : muse_board->talk_button;
    const char *sleep = muse_board->power_button ? muse_board->power_button : muse_board->aux_button;
    if (power && !strcmp(power, "screen")) {
        /* Touch-only boards (the LCD-7 and LCD-1.28) wake on a tap. */
        snprintf(text, sizeof(text), "%s", TR("Tap the screen to turn it back on.", "点屏幕重新开机。"));
    } else if (sleep) {
        snprintf(text, sizeof(text), TR("Press the %s button to turn it back on. To just turn the screen off, press the %s button.",
                                        "按 %s 键重新开机。只关屏按 %s 键。"),
                 power, sleep);
    } else {
        /* No button turns the screen off (the 1.85C's BOOT talks). */
        snprintf(text, sizeof(text), TR("Press the %s button to turn it back on.", "按 %s 键重新开机。"), power);
    }
    note(list, text);
}

/* ---------- Home ---------- */

static const page_t WIFI = { &s_wifi, build_wifi_page };
static const page_t HATCH = { &s_hatch, build_hatch_page };
static const page_t BLE = { &s_ble, build_ble_page };
static const page_t SOUND = { &s_sound, build_sound_page };
static const page_t WAKE = { &s_wake, build_wake_page };
#if CONFIG_MUSE_CJK_FONT
static const page_t LANGUAGE = { &s_lang, build_language_page };
#endif
static const page_t SLEEP = { &s_sleep, build_sleep_page };
static const page_t BATTERY = { &s_battery, build_battery_page };
static const page_t POWER = { &s_power, build_power_page };

#if CONFIG_MUSE_VIDEO
/* Phone camera: the video view, which asks the phone for a stream. */
static void on_camera(lv_event_t *e)
{
    (void)e;
    muse_video_open();
}
#endif

static void build_home(lv_obj_t *tile)
{
    lv_obj_t *list;
    s_home = page(tile, TR("SETTINGS", "设置"), false, &list);
    lv_obj_t *g = group(list);
    row(g, LV_SYMBOL_WIFI, "Wi-Fi", &s_home_wifi, on_nav, (void *)&WIFI);
    row(g, LV_SYMBOL_HOME, "Muse", &s_home_hatch, on_nav, (void *)&HATCH);
    row(g, LV_SYMBOL_BLUETOOTH, TR("Bluetooth", "蓝牙"), &s_home_ble, on_nav, (void *)&BLE);
    if (screen_only()) {
        row(g, LV_SYMBOL_IMAGE, TR("Screen", "屏幕"), &s_home_sound, on_nav, (void *)&SOUND);
    } else {
        row(g, LV_SYMBOL_VOLUME_MAX, SOUND_NAV, &s_home_sound, on_nav, (void *)&SOUND);
    }
    row(g, LV_SYMBOL_BELL, TR("Wake-up", "无感唤醒"), &s_home_wake, on_nav, (void *)&WAKE);
#if CONFIG_MUSE_CJK_FONT
    row(g, LV_SYMBOL_KEYBOARD, TR("Language", "语言"), &s_home_lang, on_nav, (void *)&LANGUAGE);
#endif
    row(g, LV_SYMBOL_EYE_CLOSE, TR("Screen", "屏幕"), &s_home_sleep, on_nav, (void *)&SLEEP);
    row(g, LV_SYMBOL_BATTERY_FULL, TR("Battery", "电池"), &s_home_battery, on_nav, (void *)&BATTERY);
#if CONFIG_MUSE_VIDEO
    if (muse_video_supported()) {
        row(g, LV_SYMBOL_VIDEO, TR("Phone camera", "手机相机"), &s_home_camera, on_camera, NULL);
    }
#endif
    if (muse_board->power_off) {
        row(g, LV_SYMBOL_POWER, TR("Power off", "关机"), NULL, on_nav, (void *)&POWER);
    }
    s_about = note(list, "");
}

static void tick_home(void)
{
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    const char *wifi_values[] = { TR("Off", "关"), TR("Not set", "未设置"), TR("Joining", "连接中"),
                                  "", TR("Failed", "失败"), TR("Not nearby", "不在附近") };
    set_text(s_home_wifi, w.state == MUSE_WIFI_CONNECTED ? w.ssid : wifi_values[w.state]);

    muse_hatch_status_t h;
    muse_hatch_status(&h);
    set_text(s_home_hatch, hatch_state_display_name(h.state));

    muse_ble_status_t b;
    muse_ble_status(&b);
    set_text(s_home_ble, b.state == MUSE_BLE_OFF ? TR("Off", "关")
                         : (b.state == MUSE_BLE_CONNECTED ? TR("Connected", "已连接") : TR("On", "开")));

    if (screen_only()) {
        set_val(s_home_sound, "%d%%", muse_settings_brightness());
    } else if (!muse_board->audio_init) {
        set_text(s_home_sound, muse_board->mic_init ? TR("Mic only", "仅麦克风") : TR("No audio", "无音频"));
    } else if (muse_settings_speaker_on()) {
        set_val(s_home_sound, "Vol %d%%", muse_settings_volume());
    } else {
        set_text(s_home_sound, TR("Muted", "已静音"));
    }
    set_text(s_home_wake, muse_settings_wake_on() ? TR("On", "开") : TR("Off", "关"));
    set_text(s_home_sleep, sleep_name(muse_settings_sleep_s()));
#if CONFIG_MUSE_CJK_FONT
    set_text(s_home_lang, muse_settings_lang() == MUSE_LANG_ZH ? "中文" : "English");
#endif

    muse_power_t p = muse_state_power();
    char buf[96];
    if (p.battery_pct < 0) {
        strlcpy(buf, "USB", sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%s%d%%", p.charging ? LV_SYMBOL_CHARGE " " : "", p.battery_pct);
    }
    set_text(s_home_battery, buf);
#if CONFIG_MUSE_VIDEO
    if (s_home_camera) {
        set_text(s_home_camera, muse_video_has_client() ? TR("Ready", "就绪") : TR("No phone", "无手机"));
    }
#endif

    snprintf(buf, sizeof(buf), narrow_panel() ? "Muse %s\n%s" : "Muse %s  -  %s", esp_app_get_description()->version,
             w.state == MUSE_WIFI_CONNECTED ? w.ip : TR("offline", "离线"));
    set_text(s_about, buf);
}

/* ---------- public ---------- */

void muse_settings_ui_build(lv_obj_t *tile)
{
    if (muse_board->round && muse_board->height < 466) {
        s_text_scale = muse_board->height;
    }
    s_tiny = muse_board->round && muse_board->width < 300;
    s_tile = tile;
    build_home(tile);
    show(s_home);
}

#if LV_USE_SNAPSHOT
static volatile int s_bench_open = -1;   /* applied in the LVGL task, by the next tick */

bool muse_settings_ui_bench_open(const char *name)
{
    static const char *const NAMES[] = { "home", "wifi", "muse", "ble", "sound", "sleep", "battery", "power"
#if CONFIG_MUSE_CJK_FONT
        , "language"
#endif
        , "wake"
    };
    for (int i = 0; i < (int)(sizeof(NAMES) / sizeof(NAMES[0])); i++) {
        if (!strcmp(name, NAMES[i])) {
            s_bench_open = i;
            return true;
        }
    }
    return false;
}

static void bench_open_pending(void)
{
    static const page_t *const PAGES[] = { NULL, &WIFI, &HATCH, &BLE, &SOUND, &SLEEP, &BATTERY, &POWER
#if CONFIG_MUSE_CJK_FONT
        , &LANGUAGE
#endif
        , &WAKE
    };
    int i = s_bench_open;
    if (i < 0) {
        return;
    }
    s_bench_open = -1;
    if (s_current == s_text) {
        close_text();   /* clears the field and returns to the page under it */
    }
    show(s_home);   /* drops the open sub-page, so the one asked for is built fresh */
    if (PAGES[i]) {
        if (!*PAGES[i]->obj) {
            PAGES[i]->build(s_tile);
        }
        show(*PAGES[i]->obj);
    }
}
#endif

void muse_settings_ui_tick(bool visible)
{
    static bool was_visible;
    s_settings_visible = visible;   /* the back-drag tracker's gate */
#if LV_USE_SNAPSHOT
    if (visible) {
        bench_open_pending();
    }
#endif
    if (visible != was_visible) {
        was_visible = visible;
        /* Only listen to the mic while the Sound page is actually on screen. */
        muse_voice_set_monitor(visible && s_current == s_sound && !muse_board->epaper && !screen_only());
    }
    if (!visible) {
        return;
    }
    if (s_current == s_home) {
        tick_home();
    } else if (s_current == s_wifi) {
        tick_wifi();
    } else if (s_current == s_hatch) {
        tick_hatch();
    } else if (s_current == s_ble) {
        tick_ble();
    } else if (s_current == s_sound) {
        tick_sound();
    } else if (s_current == s_wake) {
        tick_wake();
#if CONFIG_MUSE_CJK_FONT
    } else if (s_current == s_lang) {
        tick_language();
#endif
    } else if (s_current == s_sleep) {
        tick_sleep();
    } else if (s_current == s_battery) {
        tick_battery();
    }
}

bool muse_settings_ui_in_subpage(void)
{
    return s_current != s_home;
}
