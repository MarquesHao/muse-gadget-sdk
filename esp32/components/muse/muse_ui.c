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

#include "muse_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "mbedtls/base64.h"
#include "src/draw/lv_image_decoder_private.h"   /* custom decoder */
#include "src/misc/lv_area_private.h"            /* lv_area_intersect, for the ring */

#include "muse_audio.h"
#include "muse_ble.h"
#include "muse_board.h"
#include "muse_input.h"
#include "muse_chat.h"
#include "muse_console.h"
#include "muse_frames.h"
#include "muse_gesture.h"
#include "muse_lang.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_menu.h"
#include "muse_settings.h"
#include "muse_settings_ui.h"
#include "muse_state.h"
#include "muse_text.h"
#include "muse_wifi.h"
#include "muse_voice.h"
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#endif
#if CONFIG_MUSE_WATCHER_CAMERA
#include "boards/watcher_camera.h"
#endif

static const char *TAG = "muse_ui";

#define METER_SEGS 14
#define METER_SEG_PX 9
#define METER_GAP_PX 4
#define RING_RANGE 1000
#define CAPTION_W 256           /* 16 columns of unscii_16, the width reply captions wrap to */
#define CAPTION_LINE_SPACE 2
#define LATIN_BAND_MARGIN 26    /* a small screen's accented captions clear its button icons */
#define LONG_MUSE_TOP 44        /* long layout: Muse's top, under the state and name rows, while a reply shows */
#define LONG_HINTS_H 135        /* long layout: the bottom strip, for the key hints, speaker and page dots */
#define LONG_LINE_SPACE 4
#define ART_BLANK_ROWS 3        /* Muse's art never reaches the grid's bottom rows */
#define MINI_CELL_PX 2          /* Muse's grid cells over a reply that's read */
#define ANSWER_MS 300           /* Muse making room for a reply, and back */
#define SPEAKER_PX 64
#define SPEAKER_GROW_PX 8       /* how much the speaker button swells while held */
#define SPEAKER_HOLD_MS 400     /* LVGL's long press */

#define COLOR_DIM 0x8b84a8
#define COLOR_CAPTION 0xd8d2ff
#define COLOR_RING_BG 0x140f22
#define COLOR_METER_OFF 0x1d1733
#define COLOR_ACCENT 0xa77dff
#define COLOR_DOT_OFF 0x3a3358
#define COLOR_LIT 0xf2efff
#define SETTINGS_TICK_S 0.25f

/* Text on 128 px screens, as in the button menu (muse_menu.c). */
#if LV_FONT_MONTSERRAT_12
#define FONT_COMPACT (&lv_font_montserrat_12)
#else
#define FONT_COMPACT (&lv_font_montserrat_14)
#endif

/*
 * Two layouts: the full one (round 466 px or similar) with a progress ring,
 * level meter and settings tile, and a compact one for tiny screens (128 px)
 * where Muse fills the screen and text overlays it.
 */
static int s_w, s_h;
static bool s_small;
static bool s_tall;         /* compact, with room above and below Muse (StickS3) */
static bool s_long;         /* tall enough for a page of the reply under Muse */
static int s_canvas_px;     /* Muse's size on screen */
#define MUSE_FACE_GRID 64   /* Muse's size is a whole number of these layout cells */
static int s_dy;            /* full layout: offset from a 466 px tall screen */
static lv_indev_t *s_indev;
static lv_obj_t *s_tv;
static bool s_swipe_enabled = true;
static bool s_touch_talk_down;
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
static bool s_note_listening;   /* a toggled note is recording: keep its face up */
#endif
/* True while the face tile is the visible tile. Updated in the LVGL task;
 * read from any task (single word, benign if briefly stale). */
static volatile bool s_face_active = true;
static lv_obj_t *s_face;

/* Quick settings tile (project tweak, 2026-11-16): swiping right from
 * the face lands on a small page with the three-mode switch and the
 * volume slider — the same controls as the Sound settings page. It used
 * to be a card that popped up when the face was tapped (V1.1 P1); Hugh
 * found the popup in the way, so the tap now only makes Muse happy and
 * the controls live on their own tile, left of the face. */
static lv_obj_t *s_quick_tile;
static lv_obj_t *s_qset_checks[MUSE_GADGET_MODE_COUNT], *s_qset_vol_val, *s_qset_vol_sl;
static lv_obj_t *s_qset_segments[MUSE_GADGET_MODE_COUNT], *s_qset_segment_labels[MUSE_GADGET_MODE_COUNT];
/* Minimal-face quick tile (2026-11-18 restyle): mode rows instead of
 * the segmented control, plus a brightness slider next to the volume. */
static lv_obj_t *s_qset_mode_rows[MUSE_GADGET_MODE_COUNT], *s_qset_mode_checks[MUSE_GADGET_MODE_COUNT];
static lv_obj_t *s_qset_bri_sl;
static lv_obj_t *s_qset_spk_btn, *s_qset_spk_icon, *s_qset_spk_txt;
static int s_qset_shown_spk = -1;   /* speaker state the quick tile's toggle last painted */
#if LV_USE_SNAPSHOT
static volatile bool s_bench_band;   /* >ui.band probe request, serviced in update_status */
static volatile bool s_bench_page_probe;   /* >ui.page probe request, serviced in update_status */
#endif
static bool s_qset_syncing;   /* quickset_refresh is setting the slider itself */
static int s_qset_shown_mode = -1, s_qset_shown_vol = -1, s_qset_shown_bri = -1;   /* what the tile last painted */
/* Keep these names in sync with GADGET_MODE_NAMES in muse_settings_ui.c:
 * the quick settings tile and the Sound page each carry a copy, in enum order. */
/* The screen's language at run time (project V1.1 fix2): Chinese only
 * where a font can draw it, which in this file means a CJK build. */
static bool ui_lang_zh(void)
{
#if CONFIG_MUSE_CJK_FONT
    return muse_settings_lang() == MUSE_LANG_ZH;
#else
    return false;
#endif
}

static const char *const QUICK_MODE_NAMES_EN[MUSE_GADGET_MODE_COUNT] = {
    "Voice talk", "Text replies", "Meeting",
};
#if CONFIG_MUSE_CJK_FONT
static const char *const QUICK_MODE_NAMES_ZH[MUSE_GADGET_MODE_COUNT] = {
    "语音对讲", "文字回复", "会议录音",
};
#endif
static const char *quick_mode_name(int i)
{
#if CONFIG_MUSE_CJK_FONT
    if (ui_lang_zh()) {
        return QUICK_MODE_NAMES_ZH[i];
    }
#endif
    return QUICK_MODE_NAMES_EN[i];
}
_Static_assert(MUSE_GADGET_MODE_COUNT == 3, "QUICK_MODE_NAMES names every gadget mode");

/* Modes offered on the quick tile: all three, same list as the
 * settings page's (muse_settings_ui.c). Only the tap-to-call
 * gesture inside voice mode is sealed off (muse_voice.c), not
 * the mode itself. */
static const int SELECTABLE_MODES[] = { MUSE_GADGET_MODE_CALL, MUSE_GADGET_MODE_TEXT, MUSE_GADGET_MODE_MEETING };
#define SELECTABLE_MODE_COUNT (int)(sizeof(SELECTABLE_MODES) / sizeof(SELECTABLE_MODES[0]))

/* The tileview scroll offset with the face tile settled on screen. The
 * face is the middle tile (quick settings to its left, settings to its
 * right), so a settled face reads one tile width, not zero; the checks
 * that used to compare against 0 go through here. The tile's own x is
 * read rather than assuming a width, so it stays right on any screen. */
static int face_scroll_x(void)
{
    return s_face ? lv_obj_get_x(s_face) : 0;
}

/* The swipe guesser's verdict on the press in flight (Hugh,
 * 2026-11-22: page flips fired on drags that were meant for a
 * slider or a vertical scroll, because LVGL commits its scroll
 * routing at 10 px of bare majority). While a press is undecided
 * or has locked vertical, the tileview is not scrollable at all,
 * so no page flip can start; a horizontal lock opens it, and
 * LVGL's per-event scroll deltas mean opening it mid-gesture does
 * not jump. Fed by the indev callbacks below (PRESSED/RELEASED
 * reach indev callbacks before the objects'; PRESSING never does)
 * and by a per-frame poll in frame_tick. */
static muse_gesture_t s_swipe_guess;

static void update_tileview_swipe(void)
{
    if (!s_tv) return;
    bool enabled = s_swipe_enabled && !s_touch_talk_down;
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
    enabled = enabled && !s_note_listening;
#endif
    enabled = enabled && (!s_swipe_guess.down || s_swipe_guess.axis == MUSE_AXIS_HOR);
    if (enabled != lv_obj_has_flag(s_tv, LV_OBJ_FLAG_SCROLLABLE)) {
        lv_obj_set_flag(s_tv, LV_OBJ_FLAG_SCROLLABLE, enabled);
    }
}

static void on_swipe_guess_press(lv_event_t *e)
{
    (void)e;
    if (!s_indev) return;
    lv_point_t p;
    lv_indev_get_point(s_indev, &p);
    muse_gesture_press(&s_swipe_guess, p.x, p.y);
    update_tileview_swipe();
}

static void on_swipe_guess_release(lv_event_t *e)
{
    (void)e;
    muse_gesture_release(&s_swipe_guess);
    update_tileview_swipe();
}

static void tile_changed_cb(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    s_face_active = (lv_tileview_get_tile_active(tv) == s_face);
}

/* One-shot boot geometry check for the face tile. The tile is a plain
 * object under the tileview and is scrollable by default, so any child
 * drawn past its bottom edge hands it real vertical scroll range —
 * while the tileview above it, the object meant to take swipes, only
 * accepts horizontal ones on this tile. Log the range and every child
 * that overflows the tile, once, after the first layout has settled:
 * a regression then shows in the boot log, not only under a finger. */
static void log_face_scroll_once(void)
{
    static bool s_logged;
    if (s_logged || !s_face) return;
    s_logged = true;
    lv_obj_update_layout(s_face);
    int32_t worst = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_face); i++) {
        lv_obj_t *ch = lv_obj_get_child(s_face, i);
        if (lv_obj_get_y2(ch) > worst) worst = lv_obj_get_y2(ch);
        if (lv_obj_get_y2(ch) > s_h) {
            ESP_LOGI(TAG, "face tile child %u overflows: y %ld..%ld of %ld",
                     (unsigned)i, (long)lv_obj_get_y(ch), (long)lv_obj_get_y2(ch), (long)s_h);
        }
    }
    ESP_LOGI(TAG, "face tile: scrollable %d, scroll bottom %ld, worst child y2 %ld of %ld",
             lv_obj_has_flag(s_face, LV_OBJ_FLAG_SCROLLABLE),
             (long)lv_obj_get_scroll_bottom(s_face), (long)worst, (long)s_h);
}

/* From any task: the face tile is the currently visible tile. */
bool muse_ui_face_active(void)
{
    return s_face_active;
}
static lv_obj_t *s_settings;
static lv_obj_t *s_dots[3];
static lv_obj_t *s_wifi_icon;
static lv_obj_t *s_ble_icon;
static lv_obj_t *s_cover;
static lv_obj_t *s_pair;
static lv_obj_t *s_pair_code;
static lv_obj_t *s_pair_title;
static lv_obj_t *s_pair_hint;
static lv_obj_t *s_canvas;
static lv_obj_t *s_mic_icon;
static lv_obj_t *s_ptt_hint, *s_spk_hint, *s_pwr_hint;
#if LV_USE_SNAPSHOT
static volatile bool s_bench_demo;
void muse_ui_bench_demo(bool enabled)
{
    s_bench_demo = enabled;   /* display-only: never changes BLE identity/setup */
}
#endif
static lv_obj_t *s_ring;
static lv_obj_t *s_bar;     /* compact layout's stand-in for the ring */
#if CONFIG_MUSE_SMALL_FULL_REPLY
#define FULL_REPLY_TOP 18   /* under the compact status line */
static const lv_font_t *s_full_font;   /* the reply's font, from the Text size setting */
static int s_full_size = -1;           /* the setting s_full_font was picked for */
static int s_full_reply_h;  /* the caption's height while it fills the screen */
static bool s_full_reply;
static bool s_caption_shown;
#endif
static lv_obj_t *s_state_lbl;
static lv_obj_t *s_name_lbl;    /* this gadget's own name, to tell it from the next one */
static lv_obj_t *s_power_lbl;
/* Minimal-face chrome (board minimal_face): the battery arc along the top
 * edge and the status dot that replaces the state text. */
static lv_obj_t *s_batt_arc;
static lv_obj_t *s_state_dot;
static int s_shown_batt = -2;          /* -2: nothing painted yet */
static uint32_t s_shown_dot = 0x000000;
static bool s_dot_shown = true;
/* Off the face tile (quick settings, settings), part of the
 * minimal-face chrome vacates the screen: the battery arc, the state
 * dot and the Wi-Fi glyph used to slice through the other tiles'
 * page headers. The face tile keeps all of it, exactly as it was.
 * The status ring is NOT part of this set: it is the screen's frame,
 * not header chrome, and stays up on every tile (Hugh, 2026-11-18 —
 * the style round hid it with the rest, one item too many).
 * chrome_off_face_apply() (called from update_chrome on tile changes)
 * is the single writer of the three HIDDEN flags: the arc's and the
 * dot's own updaters also consult s_chrome_off_face, but they only
 * run on the face — the frame tick holds still off it — so they can
 * never apply an off-face change by themselves (the menufix round's
 * bug: the flag flipped, nothing applied it). */
static bool s_chrome_off_face;
static bool s_dot_applied = true;   /* the dot's visibility as last applied */
/* Minimal-face layout tuning (Hugh's hands-on feedback, 2026-11-16).
 * STATUS_ROW_Y_MINIMAL: the battery arc (424 px across, centred) has
 * its stroke bottoming out at y~27 over the status row's span, and the
 * row used to start at y=20 — the arc crossed the Wi-Fi glyph and the
 * state dot. The row now starts below the arc; the arc does not move.
 * FACE_DY: the character rested hard against the top edge; it now sits
 * this much lower. The frame player shifts by the same amount
 * (FR_FACE_DY in muse_frames.c), so the backing canvas and the frame
 * library agree. */
#define STATUS_ROW_Y_MINIMAL 34
#define FACE_DY 20
/* One-shot boot hint (minimal face): with the corner icons gone, the
 * first idle after a boot names the top key at the bottom of the
 * screen for a few seconds, once per boot. boot_hint_tick() drives it:
 * stage 0 waits for the first idle, 1 is showing, 2 is done. */
static lv_obj_t *s_boot_hint;
static int s_boot_hint_stage;
static float s_boot_hint_until;
static lv_obj_t *s_caption_lbl;
static lv_obj_t *s_dialog;   /* minimal face only: the bottom band the caption rides in */
static lv_obj_t *s_dialog_text;   /* clips both labels to the band's text area */
static uint32_t s_dialog_since;  /* tick when the current text first appeared */

/* The band's geometry (466x466 round panel, centre 233, ring inner
 * edge 223, effective text radius 217 — see fits_across): 392 wide
 * with its top corners inside the glass, running off the bottom
 * edge so the panel's own edge crops it into an arc. Rows here are
 * panel rows: the frame image rides FR_FACE_DY (20) lower than its
 * source pixels, so the speaking mouths' lowest animated pixel —
 * source 302, measured by diffing the shipped talk frames against
 * each other — renders at 322. The band's top edge sits there, and
 * the text starts 10 px below it, at DIALOG_TOP + DIALOG_TEXT_DY =
 * 332: as high as it can go while 288 px of text — 18 columns —
 * still fits the ring at the second line's bottom row (395). */
#define DIALOG_W 392
#define DIALOG_TOP 322
#define DIALOG_INSET 52          /* text width = DIALOG_W - 2 * DIALOG_INSET = 288 */
#define DIALOG_TEXT_DY 10        /* the text viewport's drop below the band's top */
#define DIALOG_HOLD_MS 2000
#define DIALOG_STEP_MS 100       /* one pixel per step, ten pixels per second */

bool muse_ui_dialog_up(void)
{
    return s_dialog && !lv_obj_has_flag(s_dialog, LV_OBJ_FLAG_HIDDEN);
}
static lv_obj_t *s_reply_lbl;   /* full layout: the reply's page while answering */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
static lv_obj_t *s_review_position;
#endif
static lv_obj_t *s_meter[METER_SEGS];
static lv_obj_t *s_speaker;
static lv_obj_t *s_speaker_icon;
static lv_obj_t *s_aux_icon;
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
static lv_obj_t *s_talk_hint_lbl, *s_end_hint_lbl;
#define CALL_HINT_OUT 26   /* px outwards from the rim icon's x: the 320 px avatar's sparkles reach ~125 */
#endif
static lv_obj_t *s_image;   /* display.draw_url, over the face */
#if CONFIG_MUSE_WATCHER_CAMERA
static lv_obj_t *s_camera_hint;
#endif
static lv_image_dsc_t s_image_dsc;  /* its data is set once the image is shown */
/* The download writes the pixels without the display lock, so a big JPEG isn't
 * held up by each frame; this guards the buffer and what changed in it. */
static SemaphoreHandle_t s_image_mutex;
static uint16_t *s_image_buf;
static lv_area_t s_image_area;
static bool s_image_dirty;
static bool s_ready;

static float s_level;
static int s_shown_state = -1;
static const char *s_shown_name;
static const char *s_idle_name = "READY";   /* idle's label: set by the Wi-Fi state */
static int s_shown_lit = -1;
static uint32_t s_shown_accent;
static uint32_t s_shown_status_accent;   /* the label and ring: WORKING recolours within THINKING */
static bool s_meter_visible = true;
static int s_ring_value = -1;
static uint32_t s_caption_version;
static float s_next_power_update;
static float s_next_settings_tick;
static bool s_dark;
static int s_brightness = -1;       /* last applied */
static int s_preview_brightness = -1;
static int s_shown_page = -1;
static int s_shown_speaker = -1;
static muse_mode_t s_last_mode = MUSE_MODE_COUNT;

/*
 * While Muse is thinking or speaking it shrinks to make room for the reply:
 * a little when the reply is heard, over a few lines to follow along, and
 * to the top when it's only read, over a page.
 */
typedef struct {
    const lv_font_t *font;
    int scale;               /* integer magnification keeps the caption typeface */
    int px, y;                /* Muse's size and centre */
    int cols, lines;          /* the reply's page */
    int w, h, top;            /* and where it goes */
    lv_text_align_t align;
    lv_obj_t *hides[4];       /* what it covers */
} answer_layout_t;

enum { ANSWER_HEARD, ANSWER_READ };
static answer_layout_t s_answers[2];
static int s_answer = -1;       /* the layout showing, or -1 */
static int s_page_for = -1;     /* the layout the reply's page is sized for */

/* Manual paging of the dialog text (Hugh, 2026-11-22). The first
 * attempt dragged the label by pixels and never engaged on the real
 * device: the voice task pre-pages every reply into pages of exactly
 * the band's two lines, so the label's overflow was always <= 0 and
 * the handler bailed on every drag. What Hugh felt as "flipping too
 * fast" was the speaker advancing those pages, not any scrolling.
 *
 * So the drag now works at the level the text is actually paged at.
 * The tick remembers every distinct page the band shows (in PSRAM);
 * a vertical drag takes over and flips through that history a page
 * at a time, and while it holds, newly spoken pages only append —
 * the screen stays on the page being read. A page indicator (2/5)
 * appears the moment the drag takes over, so the takeover is
 * visible. The hold ends when the band goes away.
 *
 * A caption that arrives unpaged and taller than the viewport (a
 * long status line) keeps the older pixel drag: s_dialog_manual
 * holds its offset and the tick honours it instead of the timed
 * auto-scroll. The two modes are chosen per drag, by whether the
 * showing label overflows its viewport. */
static int s_dialog_manual = -1;   /* px offset the user's drag holds; -1: auto-scroll */
static bool s_dialog_dragging;
static bool s_dialog_drag_took;    /* the press moved far enough to take over */
static bool s_dialog_drag_yielded; /* the guesser gave this drag to the page swipe */
static muse_gesture_t s_dialog_guess;   /* this band's own intent guesser */
static int s_dialog_drag_mode;     /* 1: pixel drag, 2: page flips */
static lv_coord_t s_dialog_drag_y; /* pointer's y at the press (the pixel drag's base) */
static lv_coord_t s_dialog_last_y; /* pointer at the previous event (page flips) */
static int s_dialog_drag_base;     /* the offset showing when the drag took over */
static int s_dialog_page_acc;      /* px travelled since the last page flip */

#define DIALOG_PAGES 16            /* pages of history kept per showing */
#define DIALOG_PAGE_STEP 36        /* px of drag per page flip */
static char (*s_page_hist)[MUSE_CAPTION_MAX];   /* PSRAM, allocated on first use */
static int s_page_count;
static int s_page_view = -1;       /* page being read; -1: following the live text */
static lv_obj_t *s_dialog_page_lbl;

static void dialog_page_indicator(void)
{
    if (!s_dialog_page_lbl) {
        return;
    }
    if (s_page_view < 0 || s_page_count < 2) {
        lv_obj_add_flag(s_dialog_page_lbl, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char buf[24];
    snprintf(buf, sizeof(buf), "%d/%d", s_page_view + 1, s_page_count);
    lv_label_set_text(s_dialog_page_lbl, buf);
    lv_obj_remove_flag(s_dialog_page_lbl, LV_OBJ_FLAG_HIDDEN);
}

/* Remember a page the band is showing. Called by the tick with each
 * fresh caption; consecutive duplicates (the same page re-rendered)
 * are not history. */
static void dialog_pages_note(const char *text)
{
    if (!text || !text[0]) {
        return;
    }
    if (!s_page_hist) {
        s_page_hist = heap_caps_malloc(DIALOG_PAGES * sizeof(*s_page_hist), MUSE_BIG_CAPS);
        if (!s_page_hist) {
            return;   /* no PSRAM: paging by hand just stays unavailable */
        }
    }
    if (s_page_count && !strcmp(s_page_hist[s_page_count - 1], text)) {
        return;
    }
    if (s_page_count >= DIALOG_PAGES) {
        return;   /* a very long reply: the first pages stay reachable */
    }
    strlcpy(s_page_hist[s_page_count++], text, MUSE_CAPTION_MAX);
    if (s_page_view >= 0) {
        dialog_page_indicator();   /* the total grew under the reader */
    }
}

static void dialog_page_render(void)
{
    lv_obj_t *lbl = s_answer >= 0 ? s_reply_lbl : s_caption_lbl;
    if (lbl && s_page_view >= 0 && s_page_view < s_page_count) {
        lv_label_set_text(lbl, s_page_hist[s_page_view]);
    }
    dialog_page_indicator();
}

/* The meeting flow's button (Hugh's flow, 2026-11-22): one button in
 * the dialog band, three labels by state — start in ASK, end in
 * RECORDING, cancel in CONFIRM. It only posts a request; the voice
 * task owns the flow (muse_state_meeting_*). */
static lv_obj_t *s_meet_btn, *s_meet_btn_lbl;
static int s_meet_shown = -1;   /* the flow state the button last painted */
static bool s_meet_prompt;      /* the ASK prompt is ours on the caption label */

static void on_meet_btn(lv_event_t *e)
{
    (void)e;
    muse_state_poke();
    switch (muse_state_meeting_ui()) {
        case MUSE_MEET_UI_ASK:
            muse_state_meeting_request(MUSE_MEET_REQ_START);
            break;
        case MUSE_MEET_UI_RECORDING:
            muse_state_meeting_request(MUSE_MEET_REQ_END_ASK);
            break;
        case MUSE_MEET_UI_CONFIRM:
            muse_state_meeting_request(MUSE_MEET_REQ_END_CANCEL);
            break;
        default:
            break;
    }
}

/* Per-frame meeting band upkeep, called from the dialog tick with the
 * current caption text. The button follows the published flow state;
 * in ASK with nothing else to say, the band itself asks the question
 * (a real caption — the SAVED hint after a session — outranks the
 * prompt while it is up). */
static void meeting_band_update(const char *caption_text)
{
    if (!s_dialog || !s_meet_btn) {
        return;
    }
    int ms = muse_state_meeting_ui();
    bool text_up = caption_text && caption_text[0];
    if (text_up) {
        s_meet_prompt = false;   /* the label carries a real caption now */
    }
    if (ms != s_meet_shown) {
        s_meet_shown = ms;
        lv_obj_set_flag(s_meet_btn, LV_OBJ_FLAG_HIDDEN, ms == MUSE_MEET_UI_NONE);
        /* The page dots stay up: the button moved clear of them
         * (see its build), so there is nothing left to hide. */
        if (ms == MUSE_MEET_UI_ASK) {
            lv_label_set_text(s_meet_btn_lbl, ui_lang_zh() ? "开始会议记录" : "Start recording");
        } else if (ms == MUSE_MEET_UI_RECORDING) {
            lv_label_set_text(s_meet_btn_lbl, ui_lang_zh() ? "结束会议" : "End meeting");
        } else if (ms == MUSE_MEET_UI_CONFIRM) {
            lv_label_set_text(s_meet_btn_lbl, ui_lang_zh() ? "取消" : "Cancel");
        }
        if (ms != MUSE_MEET_UI_ASK) {
            /* Leaving ASK with our prompt still on the band and no
             * real caption over it: the prompt is ours, so it comes
             * down with the flow state. This has to run before the
             * flag is cleared — the cleanup used to sit in a tail
             * branch that read the flag after this block had already
             * cleared it, so it never fired, and switching from
             * Meeting back to Voice talk left "Start meeting
             * recording?" sitting on the face until some unrelated
             * caption happened by (Hugh, 2026-11-24). */
            if (ms == MUSE_MEET_UI_NONE && s_meet_prompt && !text_up) {
                lv_label_set_text(s_caption_lbl, "");
                lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_HIDDEN);
            }
            s_meet_prompt = false;
        }
    }
    if (ms == MUSE_MEET_UI_ASK && !text_up) {
        if (!s_meet_prompt) {
            lv_label_set_text(s_caption_lbl,
                              ui_lang_zh() ? "要开始会议记录吗？" : "Start meeting recording?");
            s_meet_prompt = true;
        }
        lv_obj_remove_flag(s_dialog, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_dialog_press(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dialog_dragging = false;
        muse_gesture_release(&s_dialog_guess);
        return;
    }
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (code == LV_EVENT_PRESSED) {
        s_dialog_dragging = true;
        s_dialog_drag_took = false;
        s_dialog_drag_yielded = false;
        s_dialog_drag_mode = 0;
        s_dialog_drag_y = p.y;
        s_dialog_last_y = p.y;
        s_dialog_page_acc = 0;
        muse_gesture_press(&s_dialog_guess, p.x, p.y);
        return;
    }
    if (!s_dialog_dragging || s_dialog_drag_yielded) {
        return;
    }
    lv_obj_t *lbl = s_answer >= 0 ? s_reply_lbl : s_caption_lbl;
    if (!lbl || !s_dialog_text) {
        return;
    }
    if (!s_dialog_drag_took) {
        /* Take over only on a locked vertical from the intent
         * guesser (14 px of travel, a 3:2 lead — the old rule took
         * over at 8 px and a bare 1:1 angle, and fired on drags that
         * were really page swipes starting on the band). A locked
         * horizontal yields the drag for good: it is the tileview's
         * page swipe, and the swipe gate has opened for it. */
        muse_axis_t axis = muse_gesture_move(&s_dialog_guess, p.x, p.y);
        if (axis == MUSE_AXIS_HOR) {
            s_dialog_drag_yielded = true;
            return;
        }
        if (axis != MUSE_AXIS_VER) {
            return;
        }
        int overflow = lv_obj_get_height(lbl) - lv_obj_get_height(s_dialog_text);
        if (overflow > 0) {
            s_dialog_drag_mode = 1;
            s_dialog_drag_base = -lv_obj_get_y(lbl);
            s_dialog_manual = s_dialog_drag_base;
            s_page_view = -1;   /* the pixel drag supersedes page hold */
            dialog_page_indicator();
        } else if (s_page_count >= 2) {
            s_dialog_drag_mode = 2;
            if (s_page_view < 0) {
                s_page_view = s_page_count - 1;   /* start from the live page */
            }
            dialog_page_indicator();   /* the visible "it took over" */
        } else {
            return;   /* one short page: nothing to move */
        }
        s_dialog_drag_took = true;
        s_dialog_last_y = p.y;
        return;
    }
    if (s_dialog_drag_mode == 1) {
        int overflow = lv_obj_get_height(lbl) - lv_obj_get_height(s_dialog_text);
        if (overflow < 0) {
            overflow = 0;
        }
        int off = s_dialog_drag_base + (int)(s_dialog_drag_y - p.y);
        s_dialog_manual = off < 0 ? 0 : (off > overflow ? overflow : off);
    } else if (s_dialog_drag_mode == 2) {
        /* Finger up (p.y shrinking) advances a page, finger down goes
         * back; every DIALOG_PAGE_STEP px of travel flips once. */
        s_dialog_page_acc += (int)(s_dialog_last_y - p.y);
        s_dialog_last_y = p.y;
        bool flipped = false;
        while (s_dialog_page_acc >= DIALOG_PAGE_STEP) {
            if (s_page_view < s_page_count - 1) {
                s_page_view++;
                flipped = true;
            }
            s_dialog_page_acc -= DIALOG_PAGE_STEP;
        }
        while (s_dialog_page_acc <= -DIALOG_PAGE_STEP) {
            if (s_page_view > 0) {
                s_page_view--;
                flipped = true;
            }
            s_dialog_page_acc += DIALOG_PAGE_STEP;
        }
        if (flipped) {
            dialog_page_render();
        }
    }
}
static int s_big_y;             /* Muse's centre at full size */
static int s_muse_y;            /* and now */
static bool s_muse_up;          /* long layout: up out of the reply's way */
static int s_from_px, s_from_y, s_to_px, s_to_y;

static const char *const MODE_NAMES[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT] = "WAKING UP",
    [MUSE_MODE_IDLE] = "READY",
    [MUSE_MODE_LISTENING] = "LISTENING",
    [MUSE_MODE_THINKING] = "THINKING",
    [MUSE_MODE_SPEAKING] = "SPEAKING",
    [MUSE_MODE_ERROR] = "ERROR",
    [MUSE_MODE_OFF] = "GOODBYE",
};

/*
 * The character itself is the frame library's image (muse_frames.c);
 * under it sits this canvas: a plain black backing the size of the
 * character, which carries the layout (Muse's size and place), the
 * face tap target, and the levelup fade's landing. It is fed by a
 * decoder that hands LVGL black strips on demand, so no full-size
 * backing frame ever sits in RAM.
 *
 * LVGL splits each refresh into a tile per draw unit and draws them
 * at once, each with its own open decoder, so each one takes its own
 * strip: with one shared strip, a tile blended rows the other had
 * just written into it.
 */
#define STRIP_ROWS 16
#define STRIPS LV_DRAW_SW_DRAW_UNIT_CNT

static lv_image_dsc_t s_muse_src;
static lv_draw_buf_t *s_strips[STRIPS];
static bool s_strip_busy[STRIPS];

static lv_result_t muse_dec_info(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc, lv_image_header_t *header)
{
    (void)dec;
    if (dsc->src != &s_muse_src) {
        return LV_RESULT_INVALID;
    }
    *header = s_muse_src.header;
    return LV_RESULT_OK;
}

/* LVGL holds its decoder lock around open and close. */
static lv_result_t muse_dec_open(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc)
{
    (void)dec;
    for (int i = 0; i < STRIPS; i++) {
        if (!s_strip_busy[i]) {
            s_strip_busy[i] = true;
            dsc->user_data = s_strips[i];
            return LV_RESULT_OK;   /* the rest of the work is in get_area */
        }
    }
    return LV_RESULT_INVALID;
}

static lv_result_t muse_dec_get_area(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc,
                                     const lv_area_t *full, lv_area_t *area)
{
    (void)dec;
    int32_t y1 = area->y1 == LV_COORD_MIN ? full->y1 : area->y2 + 1;
    if (y1 > full->y2) {
        return LV_RESULT_INVALID;
    }
    int32_t y2 = LV_MIN(y1 + STRIP_ROWS - 1, full->y2);
    int32_t w = lv_area_get_width(full);
    lv_draw_buf_t *buf = lv_draw_buf_reshape(dsc->user_data, LV_COLOR_FORMAT_RGB565, w, y2 - y1 + 1, LV_STRIDE_AUTO);
    if (!buf) {
        return LV_RESULT_INVALID;
    }
    memset(buf->data, 0, (size_t)buf->header.stride * (size_t)(y2 - y1 + 1));   /* plain black backing */
    area->x1 = full->x1;
    area->x2 = full->x2;
    area->y1 = y1;
    area->y2 = y2;
    dsc->decoded = buf;
    return LV_RESULT_OK;
}

static void muse_dec_close(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc)
{
    (void)dec;
    for (int i = 0; i < STRIPS; i++) {
        if (s_strips[i] == dsc->user_data) {
            s_strip_busy[i] = false;   /* kept for the next open */
        }
    }
}

static void muse_image_init(void)
{
    s_muse_src.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_muse_src.header.cf = LV_COLOR_FORMAT_RGB565;
    s_muse_src.header.w = s_canvas_px;
    s_muse_src.header.h = s_canvas_px;
    s_muse_src.header.stride = s_canvas_px * sizeof(uint16_t);
    s_muse_src.data = (const uint8_t *)&s_muse_src;   /* LVGL skips sources without data */

    for (int i = 0; i < STRIPS; i++) {
        s_strips[i] = lv_draw_buf_create(s_canvas_px, STRIP_ROWS, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
        assert(s_strips[i]);
    }
    lv_image_decoder_t *dec = lv_image_decoder_create();
    assert(dec);
    lv_image_decoder_set_info_cb(dec, muse_dec_info);
    lv_image_decoder_set_open_cb(dec, muse_dec_open);
    lv_image_decoder_set_get_area_cb(dec, muse_dec_get_area);
    lv_image_decoder_set_close_cb(dec, muse_dec_close);
    dec->name = "muse";
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color);

/* A microphone from primitives: LVGL's symbol font has none. */
static lv_obj_t *make_mic(lv_obj_t *parent, int size)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, size, size);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    int stroke = size / 10 > 1 ? size / 10 : 1;

    lv_obj_t *head = lv_obj_create(box);
    lv_obj_remove_style_all(head);
    lv_obj_set_size(head, size * 3 / 8, size * 9 / 16);
    lv_obj_set_style_radius(head, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_align(head, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *cradle = lv_arc_create(box);
    lv_obj_set_size(cradle, size * 5 / 8 + stroke, size * 5 / 8 + stroke);
    lv_arc_set_bg_angles(cradle, 0, 180);
    lv_obj_remove_style(cradle, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(cradle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(cradle, 0, 0);
    lv_obj_set_style_arc_opa(cradle, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(cradle, stroke, LV_PART_MAIN);
    lv_obj_align(cradle, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *stem = lv_obj_create(box);
    lv_obj_remove_style_all(stem);
    lv_obj_set_size(stem, stroke, size * 7 / 8 - size * 5 / 8);
    lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
    lv_obj_align(stem, LV_ALIGN_TOP_MID, 0, size * 5 / 8);

    lv_obj_t *base = lv_obj_create(box);
    lv_obj_remove_style_all(base);
    lv_obj_set_size(base, size * 3 / 8, stroke);
    lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
    lv_obj_align(base, LV_ALIGN_TOP_MID, 0, size * 7 / 8);
    return box;
}

static void color_mic(lv_obj_t *icon, uint32_t color)
{
    if (!icon) return;
    for (uint32_t i = 0; i < lv_obj_get_child_count(icon); i++) {
        lv_obj_t *part = lv_obj_get_child(icon, i);
        lv_obj_set_style_bg_color(part, lv_color_hex(color), 0);
        lv_obj_set_style_arc_color(part, lv_color_hex(color), LV_PART_MAIN);
    }
}

static void set_mic_color(uint32_t color)
{
    color_mic(s_mic_icon, color);   /* legacy face icon only */
}

static void on_touch_mic(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        s_touch_talk_down = true;
        update_tileview_swipe();
        muse_input_touch_talk(true);
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        muse_input_touch_talk(false);
        s_touch_talk_down = false;
        update_tileview_swipe();
        break;
    default:
        break;
    }
}

/* Icons beside the physical buttons, in place of an instruction caption. */
static void build_button_icons(lv_obj_t *face)
{
    if (muse_board->minimal_face) return;   /* no corner icons: the quick settings tile is the way in */
    if (muse_board->rim_controls) return;   /* dedicated rim hints below */
    const muse_button_hint_t *t = &muse_board->talk_hint, *a = &muse_board->aux_hint;
    s_mic_icon = make_mic(face, s_tall ? 24 : s_small ? 12 : 26);
    lv_obj_align(s_mic_icon, t->align, t->x, t->y);
    set_mic_color(COLOR_DIM);
    if (muse_board->touch_talk) {
        lv_obj_add_flag(s_mic_icon, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(s_mic_icon, 12);
        for (uint32_t i = 0; i < lv_obj_get_child_count(s_mic_icon); i++) {
            lv_obj_remove_flag(lv_obj_get_child(s_mic_icon, i), LV_OBJ_FLAG_CLICKABLE);
        }
        lv_obj_add_event_cb(s_mic_icon, on_touch_mic, LV_EVENT_ALL, NULL);
    }

    /* Without touch the aux button opens the menu rather than sleeping. A board
     * that leaves aux_hint out has no button to put an icon beside. */
    if (a->align == LV_ALIGN_DEFAULT) {
        return;
    }
    s_aux_icon = make_label(face, s_small ? &lv_font_montserrat_14 : &lv_font_montserrat_28, COLOR_DIM);
    lv_label_set_text(s_aux_icon, muse_board->touch ? LV_SYMBOL_POWER : LV_SYMBOL_LIST);
    lv_obj_align(s_aux_icon, a->align, a->x, a->y);
}

/* The quick tile's speaker toggle (Hugh, 2026-11-24): a pill on the
 * volume card's header, one tap to mute or unmute. It drives the one
 * persisted speaker setting the Sound page's switch and the face's
 * hold-to-mute also drive — muting never touches the saved volume,
 * so unmuting restores the level exactly. The pill paints the state
 * it is in: blue with a speaker glyph while sound is on, dark with
 * the mute glyph while off. */
static void quick_spk_paint(void)
{
    if (!s_qset_spk_btn) return;
    bool on = muse_settings_speaker_on();
    s_qset_shown_spk = on ? 1 : 0;
    lv_obj_set_style_bg_color(s_qset_spk_btn, lv_color_hex(on ? 0x0a84ff : 0x2c2c2e), 0);
    lv_label_set_text(s_qset_spk_icon, on ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE);
    lv_obj_set_style_text_color(s_qset_spk_icon, lv_color_hex(on ? 0xffffff : 0xaeaeb2), 0);
    lv_label_set_text(s_qset_spk_txt, on ? (ui_lang_zh() ? "声音开" : "Sound on")
                                         : (ui_lang_zh() ? "静音" : "Muted"));
    lv_obj_set_style_text_color(s_qset_spk_txt, lv_color_hex(on ? 0xffffff : 0xaeaeb2), 0);
}

static void on_quickset_speaker(lv_event_t *e)
{
    (void)e;
    muse_settings_set_speaker_on(!muse_settings_speaker_on());
    quick_spk_paint();
}

/* Keep the quick settings tile in sync while it sits next to the face: the mode
 * can also change on the Sound page, and the volume with it. Driven from
 * the same 250 ms chrome tick that refreshes the settings pages; the
 * shown-value cache keeps it a no-op when nothing moved. */
static void quickset_refresh(void)
{
    if (!s_qset_vol_sl) return;
    int gm = muse_settings_gadget_mode();
    if (gm != s_qset_shown_mode) {
        s_qset_shown_mode = gm;
        for (int i = 0; i < MUSE_GADGET_MODE_COUNT; i++) {
            if (s_qset_mode_rows[i]) {
                /* Minimal-face rows: the selected row lifts a shade and
                 * grows the iOS-blue check; the rest stay card-dark. */
                bool selected = i == gm;
                lv_obj_set_style_bg_color(s_qset_mode_rows[i],
                                          lv_color_hex(selected ? 0x242426 : 0x1c1c1e), 0);
                lv_label_set_text(s_qset_mode_checks[i], selected ? LV_SYMBOL_OK : "");
                continue;
            }
            lv_obj_t *seg = s_qset_segments[i];
            if (seg) {
                bool selected = i == gm;
                lv_obj_set_style_bg_opa(seg, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
                lv_obj_set_style_shadow_width(seg, selected ? 8 : 0, 0);
                /* Neutral greys, not the face palette's violet-tinted
                 * whites: on this page they read as a lavender wash. */
                lv_obj_set_style_text_color(s_qset_segment_labels[i],
                                            lv_color_hex(selected ? 0xffffff : 0xaeaeb2), 0);
            } else if (s_qset_checks[i]) {
                lv_label_set_text(s_qset_checks[i], i == gm ? LV_SYMBOL_OK : "");
            }
        }
    }
    /* The slider follows the setting (it can change on the Sound page too),
     * except while it is being dragged. */
    if (!lv_obj_has_state(s_qset_vol_sl, LV_STATE_PRESSED)) {
        int v = muse_settings_volume();
        if (v != s_qset_shown_vol) {
            s_qset_shown_vol = v;
            s_qset_syncing = true;   /* a programmatic set must not re-enter on_quickset_volume */
            lv_slider_set_value(s_qset_vol_sl, v, LV_ANIM_OFF);
            s_qset_syncing = false;
            if (s_qset_vol_val) {
                char buf[8];
                snprintf(buf, sizeof(buf), "%d", v);
                lv_label_set_text(s_qset_vol_val, buf);
            }
        }
    }
    /* The brightness slider follows its setting the same way (it can
     * change on the Screen page). */
    if (s_qset_bri_sl && !lv_obj_has_state(s_qset_bri_sl, LV_STATE_PRESSED)) {
        int b = muse_settings_brightness();
        if (b != s_qset_shown_bri) {
            s_qset_shown_bri = b;
            s_qset_syncing = true;
            lv_slider_set_value(s_qset_bri_sl, b, LV_ANIM_OFF);
            s_qset_syncing = false;
        }
    }
    /* The speaker toggle follows its setting the same way (the Sound
     * page's switch and the face's hold-to-mute also drive it). */
    if (s_qset_spk_btn) {
        int on = muse_settings_speaker_on() ? 1 : 0;
        if (on != s_qset_shown_spk) {
            quick_spk_paint();
        }
    }
}

static void on_quickset_mode(lv_event_t *e)
{
    int mode = (int)(intptr_t)lv_event_get_user_data(e);
    muse_settings_set_gadget_mode(mode);
    quickset_refresh();
    if (mode == MUSE_GADGET_MODE_MEETING && s_tv) {
        /* Back to the face at once: the meeting flow's ASK prompt
         * lives on its dialog band (the dialog tick's mode watcher
         * does the same for the other paths into meeting mode). */
        lv_tileview_set_tile(s_tv, s_face, LV_ANIM_ON);
    }
}

static void on_quickset_volume(lv_event_t *e)
{
    if (s_qset_syncing) return;
    /* Dragging fires this per pixel: apply the level now, but persist it
     * once, on release (on_quickset_volume_done) — muse_settings_set_volume
     * writes NVS on every call. */
    int v = lv_slider_get_value(lv_event_get_target(e));
    muse_audio_set_volume(v);
    if (s_qset_vol_val) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", v);
        lv_label_set_text(s_qset_vol_val, buf);
    }
}

static void on_quickset_volume_done(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    muse_settings_set_volume(v);
    s_qset_shown_vol = v;
    /* The Sound page's slider chirps on release so the new level is
     * heard at once; the quick tile's never did (Hugh, 2026-11-24).
     * Same call, gated the same way he asked: while the speaker is
     * off the release stays silent — the level is still saved, and
     * unmuting restores it, volume and mute being separate settings. */
    if (muse_settings_speaker_on()) {
        muse_voice_request_chirp();
    }
}

static void on_quickset_bright(lv_event_t *e)
{
    if (s_qset_syncing) return;
    /* Preview while dragging, like the Screen page: the panel follows
     * the finger without an NVS write per step. */
    muse_ui_preview_brightness(lv_slider_get_value(lv_event_get_target(e)));
}

static void on_quickset_bright_done(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    /* A vertical scroll that started on the slider also ends in a
     * release; don't walk the save path when nothing changed. */
    if (v != muse_settings_brightness()) {
        muse_settings_set_brightness(v);
    }
    s_qset_shown_bri = v;
}

static void on_canvas_clicked(lv_event_t *e)
{
    (void)e;
    /* A tap on Muse is a pat, not a menu (the card that used to pop
     * up here moved to the quick settings tile — Hugh found the popup
     * in the way). In IDLE the pat asks the frame player for a
     * one-shot reaction — the celebration sequence and the happy
     * still in turn. Taps in any other state are ignored, so a pat
     * never interrupts a turn, a call or a recording. */
    if (muse_state_mode(NULL) == MUSE_MODE_IDLE && !muse_state_recording()) {
        /* The squash answers the finger on the next refresh; the
         * reaction itself still arrives through the player. */
        muse_frames_squash();
        muse_frames_pet_tap();
    }
}

static const lv_font_t *font_pick(const lv_font_t *full, const lv_font_t *compact)
{
    return s_small ? compact : full;
}

/* Keep this selection in sync with SETTINGS_CJK_FONT in
 * muse_settings_ui.c: the two files each pick the CJK font this way.
 * Noto Sans SC is the only bundled CJK font (the Unifont bitmap font
 * was removed with the other unused upstream assets). */
#if CONFIG_MUSE_CJK_FONT
LV_FONT_DECLARE(muse_font_cjk_noto_16)
#define CJK_FONT muse_font_cjk_noto_16
#endif
#if CONFIG_MUSE_LATIN_FONT
LV_FONT_DECLARE(muse_font_latin_16)
#endif

/* unscii-16 for captions and replies; with CONFIG_MUSE_CJK_FONT, a copy that
 * falls back to Unifont's 16x16 CJK, the same cell, for what unscii lacks. */
static const lv_font_t *caption_font(void)
{
#if CONFIG_MUSE_CJK_FONT
    static lv_font_t font;
    if (!font.get_glyph_dsc) {
        font = lv_font_unscii_16;
        font.fallback = &CJK_FONT;
        /* The copy needs the fallback's line metrics, not unscii's:
         * hanzi are laid out on the CJK face's 31 px line, and in a
         * 16 px line box they clip — captions size, wrap and page by
         * this font, so this is the caption half of the clipping fix
         * (the ui_font_cjk chains cover the labels). */
        if (CJK_FONT.line_height > font.line_height) {
            font.line_height = CJK_FONT.line_height;
        }
        if (CJK_FONT.base_line > font.base_line) {
            font.base_line = CJK_FONT.base_line;
        }
#if CONFIG_MUSE_LATIN_FONT
        static lv_font_t cjk;   /* and a copy of that for accented letters among CJK */
        cjk = CJK_FONT;
        cjk.fallback = &muse_font_latin_16;
        font.fallback = &cjk;
#endif
    }
    return &font;
#else
    return &lv_font_unscii_16;
#endif
}

/* A copy of a UI font whose fallback is the CJK font, so the labels this
 * project shows in Chinese (gadget-mode names, the quick settings tile) render
 * their hanzi instead of boxes. Same trick as caption_font(): LVGL's
 * fonts are shared const objects, so the copies live in a small static
 * table keyed by the base font. Without CONFIG_MUSE_CJK_FONT this is
 * the base font itself. */
static const lv_font_t *ui_font_cjk(const lv_font_t *base)
{
#if CONFIG_MUSE_CJK_FONT
    /* Distinct bases in use: exactly two call patterns — the quick
     * settings tile's title/name font and its 14 px labels, each passed
     * through muse_lang_montserrat() — so at most two entries on any one board
     * (font_pick's compact alternative is fixed per board). Six slots
     * leave a wide margin, and a full table only loses the CJK fallback
     * for that label, with the log below saying so. */
    static lv_font_t copies[6];
    static lv_font_t chains[6];
    static const lv_font_t *bases[6];
    static int used;
    for (int i = 0; i < used; i++) {
        if (bases[i] == base) {
            return &copies[i];
        }
    }
    if (used >= 6) {
        /* Once only: label paths reach here per label once the table
         * is full, and a warning per call would flood the log for a
         * state that cannot change at runtime. Same once-only rule as
         * the settings side's drafted log (round-2 draft B1). */
        static bool warned;
        if (!warned) {
            warned = true;
            ESP_LOGW(TAG, "ui_font_cjk: table full, %p keeps no CJK fallback", (const void *)base);
        }
        return base;
    }
    copies[used] = *base;
    /* The fallback's glyphs are laid out on the fallback's own metrics —
     * the 16 px CJK face wants a 31 px line — so in the base font's
     * shorter line box their tops and bottoms clip (the "Chinese text
     * looks cut off" bug). Give the chain the taller metrics: labels
     * size, wrap and baseline by them, and hanzi stop losing strokes. */
    if (CJK_FONT.line_height > copies[used].line_height) {
        copies[used].line_height = CJK_FONT.line_height;
    }
    if (CJK_FONT.base_line > copies[used].base_line) {
        copies[used].base_line = CJK_FONT.base_line;
    }
    if (base->fallback) {
        /* Chain, never replace: the base may already fall back somewhere
         * (muse_lang_montserrat's accented-letters font, say). */
        chains[used] = CJK_FONT;
        chains[used].fallback = base->fallback;
        copies[used].fallback = &chains[used];
    } else {
        copies[used].fallback = &CJK_FONT;
    }
    bases[used] = base;
    return &copies[used++];
#else
    return base;
#endif
}

/* The small screen's caption band: two lines of unscii-8, as replies are paged
 * there, 2 px apart with 2 px above and below. */
static int caption_band_h(void)
{
    return 2 * lv_font_get_line_height(&lv_font_unscii_8) + 2 + 2 * 2;
}

/* Where the small screen's band sits: full width along the bottom, above the
 * navigation dots on touch screens. The SpotPear's band sits higher, under
 * its avatar, and narrower, so every corner stays inside its 240 px circle. */
#if CONFIG_MUSE_BOARD_SPOTPEAR_ESP32_AI_128
#define SMALL_BAND_W 160
#define SMALL_BAND_Y (-34)
#else
#define SMALL_BAND_W s_w
#define SMALL_BAND_Y ((s_tall || s_tv) ? -30 : -3)
#endif

#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
/* A caption's font off a small screen's band: caption_font(), or with
 * CONFIG_MUSE_LATIN_FONT, Unifont's 8x16 for the whole of a caption with
 * accented letters and no CJK. */
static const lv_font_t *caption_font_for(const char *text)
{
#if CONFIG_MUSE_LATIN_FONT
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        return caption_font();   /* its CJK falls back to the accented letters */
    }
#endif
    if (muse_text_has_latin(text)) {
        return &muse_font_latin_16;
    }
#endif
    (void)text;
    return caption_font();
}

#if CONFIG_MUSE_CJK_FONT
#define CJK_BAND_PAD 6          /* px each side of a CJK caption on a small screen */
#define CJK_LINE_SPACE 4
static int s_cjk_lines;         /* lines of CJK the small screen's caption band holds */
#endif

/* The small screen's band: two lines of unscii-8, or s_cjk_lines of the 16 px
 * caption font with room between them for CJK, or for accented letters one
 * line of Unifont's 8x16 in the same band as unscii-8's two. */
static void set_caption_font(const char *caption)
{
#if CONFIG_MUSE_SMALL_FULL_REPLY
    if (s_full_reply) {
        return;   /* the reply keeps the screen: set_full_font() once its text is in */
    }
#endif
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(caption)) {
        int lines = s_cjk_lines;
        int line_h = lv_font_get_line_height(caption_font());
        int space = lines > 1 ? CJK_LINE_SPACE : 2;
        lv_obj_set_style_text_font(s_caption_lbl, caption_font(), 0);
        lv_obj_set_style_text_line_space(s_caption_lbl, space, 0);
        lv_obj_set_style_pad_hor(s_caption_lbl, CJK_BAND_PAD, 0);
        lv_obj_set_height(s_caption_lbl, lines * line_h + (lines - 1) * space + 6);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
        return;
    }
#endif
    const lv_font_t *font = &lv_font_unscii_8;
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(caption)) {
        font = &muse_font_latin_16;
    }
#endif
    lv_obj_set_style_text_font(s_caption_lbl, font, 0);
    lv_obj_set_style_text_line_space(s_caption_lbl, 2, 0);
    lv_obj_set_style_pad_hor(s_caption_lbl, 0, 0);
    lv_obj_set_height(s_caption_lbl, caption_band_h());
    /* Replies are paged to fit; the firmware's own captions are whole, so an
     * accented one longer than the line rolls by rather than ending in dots. */
    lv_label_set_long_mode(s_caption_lbl, font == &lv_font_unscii_8 ? LV_LABEL_LONG_MODE_DOTS
                                                                    : LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
}
#endif

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    return l;
}

static void show_speaker(bool on)
{
    /* Off is the one that stands out, like a lit flashlight button. */
    lv_obj_set_style_bg_color(s_speaker, lv_color_hex(on ? COLOR_METER_OFF : COLOR_LIT), 0);
    lv_obj_set_style_text_color(s_speaker_icon, lv_color_hex(on ? COLOR_DIM : 0x000000), 0);
    lv_label_set_text(s_speaker_icon, on ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE);
    s_shown_speaker = on;
}

static void set_speaker_size(void *obj, int32_t px)
{
    lv_obj_set_size(obj, px, px);
}

/* Swells over the long press, so the toggle lands as it reaches full size. */
static void speaker_grow(bool grow)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_speaker);
    lv_anim_set_exec_cb(&a, set_speaker_size);
    lv_anim_set_values(&a, lv_obj_get_width(s_speaker), SPEAKER_PX + (grow ? SPEAKER_GROW_PX : 0));
    lv_anim_set_duration(&a, grow ? SPEAKER_HOLD_MS : 150);
    lv_anim_start(&a);
}

/* Touch and hold to toggle, like the lock screen's flashlight; a tap only says so. */
static void on_speaker_event(lv_event_t *e)
{
    bool on = muse_settings_speaker_on();
    bool idle = muse_state_mode(NULL) == MUSE_MODE_IDLE;   /* don't cover a reply's captions */
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        speaker_grow(true);
        break;
    case LV_EVENT_LONG_PRESSED:
        muse_settings_set_speaker_on(!on);
        show_speaker(!on);
        if (idle) {
            muse_state_set_hint(on ? "SPEAKER OFF" : "SPEAKER ON");
        }
        break;
    case LV_EVENT_SHORT_CLICKED:
        if (idle) {
            muse_state_set_hint(on ? "HOLD TO MUTE" : "HOLD TO UNMUTE");
        }
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        speaker_grow(false);
        break;
    default:
        break;
    }
}

/* Upper left by the status icons, where a thumb finds it without covering the reply. */
static void build_speaker(lv_obj_t *face, int x, int y)
{
    s_speaker = lv_obj_create(face);
    lv_obj_remove_style_all(s_speaker);
    lv_obj_set_size(s_speaker, SPEAKER_PX, SPEAKER_PX);
    lv_obj_set_style_radius(s_speaker, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_speaker, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_speaker, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(s_speaker, 12);   /* a fingertip is bigger than the circle */
    static const lv_event_code_t EVENTS[] = { LV_EVENT_PRESSED, LV_EVENT_LONG_PRESSED, LV_EVENT_SHORT_CLICKED,
                                              LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST };
    for (size_t i = 0; i < sizeof(EVENTS) / sizeof(EVENTS[0]); i++) {
        lv_obj_add_event_cb(s_speaker, on_speaker_event, EVENTS[i], NULL);
    }
    s_speaker_icon = make_label(s_speaker, &lv_font_montserrat_28, COLOR_DIM);
    lv_obj_center(s_speaker_icon);
    lv_obj_align(s_speaker, LV_ALIGN_CENTER, x, y);
    show_speaker(muse_settings_speaker_on());
}

static void set_canvas_px(int px)
{
    if ((int)s_muse_src.header.w == px) {
        return;
    }
    s_muse_src.header.w = px;
    s_muse_src.header.h = px;
    s_muse_src.header.stride = px * sizeof(uint16_t);
    lv_image_set_src(s_canvas, &s_muse_src);   /* picks up the new size */
}

static void move_muse_t(void *obj, int32_t t)
{
    (void)obj;
    set_canvas_px(s_from_px + (s_to_px - s_from_px) * t / 256);
    s_muse_y = s_from_y + (s_to_y - s_from_y) * t / 256;
    lv_obj_align(s_canvas, LV_ALIGN_CENTER, 0, s_muse_y);
}

/* Eases Muse to `px` centred at `y`, from wherever it is now. */
static void move_muse(int px, int y)
{
    s_from_px = s_muse_src.header.w;
    s_from_y = s_muse_y;
    s_to_px = px;
    s_to_y = y;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_canvas);
    lv_anim_set_exec_cb(&a, move_muse_t);
    lv_anim_set_values(&a, 0, 256);
    lv_anim_set_duration(&a, ANSWER_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static int reply_glyph_px(uint32_t letter, uint32_t next)
{
    int layout = s_page_for >= 0 ? s_page_for : ANSWER_HEARD;
    return lv_font_get_glyph_width(s_answers[layout].font, letter, next) * s_answers[layout].scale;
}

/* Live captions are a rolling tail, not paged voice-note replies. Keep the
 * latest whole words visible when the larger reading font fills its box. */
static const char *live_caption_tail(const char *text, const answer_layout_t *layout)
{
    lv_point_t size;
    for (;;) {
        lv_text_get_size(&size, text, layout->font, 0, CAPTION_LINE_SPACE,
                         layout->w / layout->scale, LV_TEXT_FLAG_NONE);
        if (size.y * layout->scale <= layout->h || !*text) return text;
        const char *next = text;
        while (*next && *next != ' ' && *next != '\n') next++;
        if (!*next) {   /* a long word: discard one complete UTF-8 character */
            next = text + 1;
            while ((*next & 0xc0) == 0x80) next++;
        }
        while (*next == ' ' || *next == '\n') next++;
        text = next;
    }
}

/* Switches to answer layout `which`, or back to the usual one for -1. */
static void set_answer(int which)
{
    const answer_layout_t *was = s_answer >= 0 ? &s_answers[s_answer] : NULL;
    const answer_layout_t *l = which >= 0 ? &s_answers[which] : NULL;
    s_answer = which;
    const size_t n = sizeof(s_answers[0].hides) / sizeof(s_answers[0].hides[0]);
    for (size_t i = 0; was && i < n; i++) {
        if (was->hides[i]) {
            lv_obj_remove_flag(was->hides[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    for (size_t i = 0; l && i < n; i++) {
        if (l->hides[i]) {
            lv_obj_add_flag(l->hides[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (!muse_board->round && s_ring) {
        lv_obj_set_flag(s_ring, LV_OBJ_FLAG_HIDDEN, l != NULL);   /* the reply runs past a rectangle's ring */
    }
    if (l) {
        lv_obj_set_style_transform_scale_x(s_reply_lbl, l->scale * 256, 0);
        lv_obj_set_style_transform_scale_y(s_reply_lbl, l->scale * 256, 0);
        lv_obj_set_size(s_reply_lbl, l->w / l->scale, l->h / l->scale);
        lv_obj_set_style_transform_pivot_x(s_reply_lbl, l->w / l->scale / 2, 0);
        lv_obj_set_style_transform_pivot_y(s_reply_lbl, l->h / l->scale / 2, 0);
        lv_obj_align(s_reply_lbl, LV_ALIGN_CENTER, 0, l->top + l->h / 2);
        lv_obj_set_style_text_align(s_reply_lbl, l->align, 0);
    }
    move_muse(l ? l->px : s_canvas_px, l ? l->y : s_big_y);
}

/* Whether a reply `w` px wide fits across the screen `y` px from the centre. */
static bool fits_across(int w, int y, int ring_in)
{
    if (!muse_board->round) {
        return w <= s_w - 16;
    }
    int r = ring_in - 6;
    return w * w / 4 + y * y <= r * r;
}

/* How far down a reply `w` px wide can reach: inside the ring, above the page dots. */
static int reply_bottom(int w, int ring_in)
{
    int bottom = s_h / 2 - 28;
    if (muse_board->round) {
        int r = ring_in - 6;
        int chord = w / 2 < r ? (int)sqrtf((float)(r * r - w * w / 4)) : 0;
        bottom = chord < bottom ? chord : bottom;
    }
    return bottom;
}

static void set_reply_box(answer_layout_t *l, int cols, int lines, int top, int cw, int pitch)
{
    l->cols = cols;
    l->lines = lines;
    l->w = cols * cw;
    l->h = lines * pitch - CAPTION_LINE_SPACE * l->scale;
    l->top = top;
}

/* The hint icons a layout's reply would cover go while it's up. */
static void add_hides(answer_layout_t *l, int n)
{
    lv_area_t box = {
        .x1 = s_w / 2 - l->w / 2, .y1 = s_h / 2 + l->top,
        .x2 = s_w / 2 + l->w / 2 - 1, .y2 = s_h / 2 + l->top + l->h - 1,
    };
    lv_obj_t *const hints[] = { s_mic_icon, s_aux_icon };
    for (size_t i = 0; i < 2; i++) {
        if (!hints[i]) {
            continue;   /* no aux icon on this board */
        }
        lv_area_t a;
        lv_obj_get_coords(hints[i], &a);
        if (a.x1 <= box.x2 && a.x2 >= box.x1 && a.y1 <= box.y2 && a.y2 >= box.y1) {
            l->hides[n++] = hints[i];
        }
    }
}

/*
 * The answer layouts, both with Muse centred. Heard: Muse a size smaller,
 * where it was if there's room, over three lines at the bottom. Read: Muse
 * small under the status line, and under it and the speaker button the
 * biggest page of reply text that fits inside the ring.
 */
static void build_answer(lv_obj_t *face, int ring_in)
{
    int spk_r = (SPEAKER_PX + SPEAKER_GROW_PX) / 2;
    int spk_x = -s_w / 2 + 8 + spk_r, spk_y = -s_h / 2 + 8 + spk_r;
    if (muse_board->round) {
        spk_y = -ring_in * 5 / 8;
        int d = ring_in - spk_r - 4;   /* just inside the ring, even when swollen */
        spk_x = -(int)sqrtf((float)(d * d - spk_y * spk_y));
    }
    const lv_font_t *font = caption_font();
    int cw = lv_font_get_glyph_width(font, 'M', ' ');
    int pitch = lv_font_get_line_height(font) + CAPTION_LINE_SPACE;

    answer_layout_t *l = &s_answers[ANSWER_HEARD];
    int cell = s_canvas_px / MUSE_FACE_GRID - 1;
    cell = cell > MINI_CELL_PX ? cell : MINI_CELL_PX;
    l->font = font;
    l->scale = 1;
    l->px = MUSE_FACE_GRID * cell;
    l->y = s_big_y;
    l->align = LV_TEXT_ALIGN_CENTER;
    int h = 3 * pitch - CAPTION_LINE_SPACE;
    int art_bottom = l->y + l->px / 2 - ART_BLANK_ROWS * cell;
    set_reply_box(l, CAPTION_W / cw, 3, reply_bottom(CAPTION_W, ring_in) - h, cw, pitch);
    for (int c = 24; c > l->cols; c--) {   /* wider if it still clears Muse */
        int top = reply_bottom(c * cw, ring_in) - h;
        if (top >= art_bottom + 6 && fits_across(c * cw, top, ring_in)) {
            set_reply_box(l, c, 3, top, cw, pitch);
            break;
        }
    }
    if (l->top < art_bottom + 6) {
        l->y -= art_bottom + 6 - l->top;   /* no room under Muse: it moves up */
    }

    l = &s_answers[ANSWER_READ];
    l->font = caption_font();
    /* Rim hints fix a narrow reading column; doubled letters wouldn't fit it. */
    l->scale = s_w >= 400 && !muse_board->rim_controls ? 2 : 1;
    cw = lv_font_get_glyph_width(l->font, 'M', ' ') * l->scale;
    pitch = (lv_font_get_line_height(l->font) + CAPTION_LINE_SPACE) * l->scale;
    int status_bottom = (muse_board->rim_controls ? 40 : muse_board->minimal_face ? STATUS_ROW_Y_MINIMAL : 20 + s_dy) + 16 - s_h / 2;
    l->px = MUSE_FACE_GRID * MINI_CELL_PX;
    l->y = status_bottom + 2 + l->px / 2;   /* its sparkles clear of the status line */
    l->align = LV_TEXT_ALIGN_CENTER;
    art_bottom = l->y + l->px / 2 - ART_BLANK_ROWS * MINI_CELL_PX;
    int top = (art_bottom > spk_y + spk_r ? art_bottom : spk_y + spk_r) + 8;
    set_reply_box(l, 4, 1, top, cw, pitch);
    /* The widest page isn't the biggest: a round screen narrows towards the bottom. */
    /* Keep read replies in a central column clear of dedicated rim hints. */
    int max_cols = muse_board->rim_controls ? 13 : 24;
    for (int c = 4; c <= max_cols && fits_across(c * cw, top, ring_in); c++) {
        int n = (reply_bottom(c * cw, ring_in) - top + CAPTION_LINE_SPACE) / pitch;
        /* A third of the caption spare for characters wider than a byte. */
        while ((c + 1) * n > MUSE_CAPTION_MAX * 2 / 3) {
            n--;
        }
        if (c * n > l->cols * l->lines) {
            set_reply_box(l, c, n, top, cw, pitch);
        }
    }
    /* Centre the reading area between the avatar and the round bezel. */
    int available = reply_bottom(l->w, ring_in) - top;
    l->top = top + (available - l->h) / 2;
    if (muse_board->minimal_face) {
        /* Hugh's follow-up (2026-11-16): the reply body joins the
         * caption in the game dialog box — read-aloud replies were
         * still on the layouts above, floating over the face where he
         * couldn't read them. Both layouts become the box's page: two
         * lines at the caption font, as wide as the box leaves room
         * for, riding where the caption rides in it. Only the geometry
         * changes: the voice task still pages the reply by the byte
         * being spoken (muse_hatch_caption_at) into pages of this
         * size, pages still overlap by a line so nothing is skipped,
         * and Muse's own moves and the layouts' hides keep the values
         * computed above — only the text moves. */
        int box_pitch = lv_font_get_line_height(caption_font()) + CAPTION_LINE_SPACE;
        int box_cw = lv_font_get_glyph_width(caption_font(), 'M', ' ');
        for (int i = 0; i < 2; i++) {
            answer_layout_t *a = &s_answers[i];
            a->scale = 1;
            a->w = DIALOG_W - 2 * DIALOG_INSET;
            a->cols = a->w / box_cw;
            a->lines = 2;
            a->h = 2 * box_pitch - CAPTION_LINE_SPACE;
            a->top = DIALOG_TOP + DIALOG_TEXT_DY - s_h / 2;
        }
    }
    ESP_LOGI(TAG, "reply pages: %d x %d heard, %d x %d read", s_answers[ANSWER_HEARD].cols,
             s_answers[ANSWER_HEARD].lines, l->cols, l->lines);

    s_reply_lbl = make_label(face, font, COLOR_CAPTION);
    lv_obj_set_style_text_line_space(s_reply_lbl, CAPTION_LINE_SPACE, 0);
    /* Pages come wrapped to fit; the transcript while thinking doesn't. */
    lv_label_set_long_mode(s_reply_lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_remove_flag(s_reply_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_reply_lbl, LV_OBJ_FLAG_HIDDEN);
    if (s_dialog_text) lv_obj_set_parent(s_reply_lbl, s_dialog_text);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    s_review_position = make_label(face, &lv_font_unscii_8, COLOR_DIM);
    lv_obj_align(s_review_position, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_add_flag(s_review_position, LV_OBJ_FLAG_HIDDEN);
#endif

    if (muse_board->touch && !muse_board->rim_controls && !muse_board->minimal_face) {
        build_speaker(face, spk_x, spk_y);
    }

    /* Out of the way while a page is up: the mode name, where Muse was. */
    lv_obj_update_layout(face);
    /* Minimal-face boards keep the state label hidden for good (the status
     * dot replaces it), so it stays out of the hides: leaving this layout
     * unhides everything listed here. */
    s_answers[ANSWER_READ].hides[0] = muse_board->minimal_face ? NULL : s_state_lbl;
    s_answers[ANSWER_READ].hides[1] = s_name_lbl;   /* the reply takes the top too */
    add_hides(&s_answers[ANSWER_READ], 2);
    add_hides(&s_answers[ANSWER_HEARD], 0);
}

/*
 * A full circle's arc masks every pixel of every row it's asked to draw, hole
 * and corners included, which costs a full-screen redraw (a swipe) several ms.
 * So the ring is drawn a slab of rows at a time, each only as wide as the ring
 * is there: where a slab crosses the hole, a left piece and a right one.
 */
#define RING_SLAB_ROWS 52

static void on_ring_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    const lv_area_t clip = layer->_clip_area;
    lv_area_t c;
    lv_obj_get_coords(s_ring, &c);
    int32_t cx = (c.x1 + c.x2) / 2;
    int32_t cy = (c.y1 + c.y2) / 2;
    int32_t out = lv_area_get_width(&c) / 2 + 1;                                     /* with antialiasing */
    int32_t hole = out - 1 - lv_obj_get_style_arc_width(s_ring, LV_PART_MAIN) - 2;   /* without */
    lv_event_stop_processing(e);
    for (int32_t y = LV_MAX(clip.y1, cy - out); y <= LV_MIN(clip.y2, cy + out); y += RING_SLAB_ROWS) {
        int32_t y2 = LV_MIN(y + RING_SLAB_ROWS - 1, clip.y2);
        int32_t near = y <= cy && cy <= y2 ? 0 : LV_MIN(LV_ABS(y - cy), LV_ABS(y2 - cy));
        int32_t far = LV_MAX(LV_ABS(y - cy), LV_ABS(y2 - cy));
        int32_t ow = near < out ? (int32_t)ceilf(sqrtf((float)(out * out - near * near))) : 0;
        int32_t iw = far < hole ? (int32_t)sqrtf((float)(hole * hole - far * far)) : 0;
        lv_area_t pieces[2] = {
            { cx - ow, y, iw ? cx - iw : cx + ow, y2 },
            { cx + iw, y, cx + ow, y2 },
        };
        for (int i = 0; i < (iw ? 2 : 1); i++) {
            if (lv_area_intersect(&layer->_clip_area, &clip, &pieces[i])) {
                lv_obj_event_base(NULL, e);   /* the arc's own drawing */
            }
        }
    }
    layer->_clip_area = clip;
}

/* While the tiles slide, the screen-level ring dims a step so the eye
 * reads one moving surface under a frame, not two circles disagreeing
 * (Hugh, 2026-11-20). One persistent timer does the restore: it is
 * created once (paused) when the ring is built, armed by the
 * tileview's SCROLL_BEGIN, and polls lv_obj_is_scrolling() until the
 * slide — snap animation included — truly stops, then restores full
 * opacity and pauses itself. Arming at BEGIN rather than restoring
 * after END is what keeps a lost END (input reset mid-scroll, Codex
 * review 2026-11-20) from stranding the ring dim: the poll is already
 * running and observes the idle state on its own. Only the tileview's
 * own scroll counts: a child's own scrolling (the quick tile's
 * column, a settings list) bubbles its events up through the
 * tileview, so the target has to be the tileview itself. */
#define RING_DIM_OPA LV_OPA_70
static lv_timer_t *s_ring_dim_timer;

static void ring_set_opa(uint8_t opa)
{
    if (!s_ring) {
        return;
    }
    lv_obj_set_style_arc_opa(s_ring, opa, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_ring, opa, LV_PART_INDICATOR);
}

static void ring_dim_cb(lv_timer_t *t)
{
    if (s_tv && lv_obj_is_scrolling(s_tv)) {
        return;
    }
    ring_set_opa(LV_OPA_COVER);
    lv_timer_pause(t);
}

static void on_tv_scroll_ring(lv_event_t *e)
{
    if (lv_event_get_target(e) != s_tv) {
        return;
    }
    if (!s_ring_dim_timer) {
        return;   /* no timer, no restore guarantee: never dim */
    }
    ring_set_opa(RING_DIM_OPA);
    lv_timer_resume(s_ring_dim_timer);
}

/* The long layout's caption font, for the pager (muse_chat_set_caption_px):
 * LVGL measures a label's lines the same way, and its built-in fonts are
 * read-only, so this is safe off the LVGL task. */
static int long_glyph_px(uint32_t letter, uint32_t next)
{
    return lv_font_get_glyph_width(&lv_font_montserrat_16, letter, next);
}

#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
/* The long layout's font for a caption: Montserrat, or as caption_font_for()
 * picks for one with CJK or accented letters, which are paged by characters. */
static const lv_font_t *long_caption_font(const char *text)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        return caption_font();
    }
#endif
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(text)) {
        return &muse_font_latin_16;
    }
#endif
    return &lv_font_montserrat_16;
}
#endif

#if CONFIG_MUSE_SMALL_FULL_REPLY
/* The full-screen reply's font for the page the caption has now: the Text size
 * setting's, or as on the band, the caption font for a page with CJK and
 * Unifont's 8x16 for one with accented letters, the fonts that draw them. */
static void set_full_font(void)
{
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
    const char *text = lv_label_get_text(s_caption_lbl);
#endif
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        lv_obj_set_style_text_font(s_caption_lbl, caption_font(), 0);
        lv_obj_set_style_text_line_space(s_caption_lbl, CJK_LINE_SPACE, 0);
        return;
    }
#endif
    const lv_font_t *font = s_full_font;
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(text)) {
        font = &muse_font_latin_16;
    }
#endif
    lv_obj_set_style_text_font(s_caption_lbl, font, 0);
    lv_obj_set_style_text_line_space(s_caption_lbl, CAPTION_LINE_SPACE, 0);
}

/* The full-screen reply's font, for the pager (muse_chat_set_caption_px), as
 * long_glyph_px() is for the long layout. */
static int full_glyph_px(uint32_t letter, uint32_t next)
{
    return lv_font_get_glyph_width(s_full_font, letter, next);
}

/* Lines of `font` with `space` between them in the full-screen caption. */
static int full_rows(const lv_font_t *font, int space)
{
    return (s_full_reply_h - 4 + space) / (lv_font_get_line_height(font) + space);
}

/* Picks the reply font for the Text size setting and pages replies to fit it:
 * unscii-8's fixed cell (the band's font), or Montserrat 14 or 20. The pager
 * wraps each line to the label's width in pixels as the label measures it
 * (set up in build_screen): a line never wraps again on screen, and every page
 * fits at any size, capitals included. */
static void apply_text_size(void)
{
    static const lv_font_t *const SIZES[] = {
        [MUSE_TEXT_SMALL] = &lv_font_unscii_8,
        [MUSE_TEXT_MEDIUM] = &lv_font_montserrat_14,
        [MUSE_TEXT_LARGE] = &lv_font_montserrat_20,
    };
    int size = muse_settings_text_size();
    if (size == s_full_size) {
        return;
    }
    s_full_size = size;
    s_full_font = SIZES[size];
    int lines = full_rows(s_full_font, CAPTION_LINE_SPACE);
    if (lines < 1) {
        lines = 1;   /* the columns below divide by it */
    }
    int cols;
    if (s_full_font == &lv_font_unscii_8) {
        cols = (s_w - 6) / 8;
        /* A third of the caption spare for characters wider than a byte. */
        while (lines > 1 && (cols + 1) * lines > MUSE_CAPTION_MAX * 2 / 3) {
            lines--;
        }
    } else {
        /* The same spare: this caps a line of narrow letters. */
        cols = MUSE_CAPTION_MAX * 2 / 3 / lines - 1;
    }
    muse_state_set_page(cols, lines);
    /* A reply with CJK or accented letters takes their font's columns, three
     * bytes of the caption a character at most, but its pages without any
     * show in the Text size font, so no more of its rows than that has. */
#if CONFIG_MUSE_CJK_FONT
    int cjk_cols = (s_w - 6) / lv_font_get_glyph_width(caption_font(), 'M', ' ');
    int cjk_lines = full_rows(caption_font(), CJK_LINE_SPACE);
    cjk_lines = cjk_lines < lines ? cjk_lines : lines;
    while (cjk_lines > 1 && (3 * cjk_cols + 1) * cjk_lines > MUSE_CAPTION_MAX - 1) {
        cjk_lines--;
    }
    muse_state_set_cjk_page(cjk_cols, cjk_lines);
#endif
#if CONFIG_MUSE_LATIN_FONT
    int latin_cols = (s_w - 6) / lv_font_get_glyph_width(&muse_font_latin_16, 'M', ' ');
    int latin_lines = full_rows(&muse_font_latin_16, CAPTION_LINE_SPACE);
    latin_lines = latin_lines < lines ? latin_lines : lines;
    while (latin_lines > 1 && (3 * latin_cols + 1) * latin_lines > MUSE_CAPTION_MAX - 1) {
        latin_lines--;
    }
    muse_state_set_latin_page(latin_cols, latin_lines);
#endif
    if (s_full_reply) {
        set_full_font();
    }
    ESP_LOGI(TAG, "full-screen reply pages: %d x %d", cols, lines);
}
#endif

/* Start below the fixed chrome on the minimal-face board. */
/* --- Minimal-face quick tile pieces (Hugh's approved mock-quick-v6,
 * 2026-11-18): saturated icon tiles with white pictograms, Apple-shaped
 * sliders with tick dots. The symbol font has a handset (LV_SYMBOL_CALL)
 * but no chat bubble, no microphone and no sun, so those three are
 * drawn from plain objects — filled shapes, not line art, to keep the
 * "white pictogram on colour" read. */

/* The Apple-shaped slider the quick cards share: dark track, iOS-blue
 * fill, white knob with a soft shadow, a forgiving touch area.
 * WARNING: this clears the object's styles first, and in LVGL the
 * position and size live in that same local style — so
 * remove_style_all also resets x/y/w/h. Callers must set the slider's
 * size and position AFTER this returns, never before (the 2026-11-18
 * style round set them before and the sliders rendered at the card's
 * top-left corner, half under the card above). */
static void style_quick_slider(lv_obj_t *s)
{
    lv_obj_remove_style_all(s);
    lv_obj_set_style_bg_color(s, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, lv_color_hex(0x0a84ff), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(s, LV_OPA_30, LV_PART_KNOB);
    lv_obj_set_style_shadow_ofs_y(s, 1, LV_PART_KNOB);
    /* Keep the hit area taller than the thin track — most of the
     * card's height, so a fingertip landing anywhere in the
     * slider's band starts the drag on the slider itself (Hugh,
     * 2026-11-22: the reported point of a wide finger on the small
     * round screen lands where it lands). */
    lv_obj_set_ext_click_area(s, 30);
}

/* Seven tick dots under a slider track, as on Apple's sliders. */
static void quick_slider_ticks(lv_obj_t *card, int x, int y, int w)
{
    for (int i = 0; i < 7; i++) {
        lv_obj_t *dot = lv_obj_create(card);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 3, 3);
        lv_obj_set_pos(dot, x + i * (w - 3) / 6, y);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0x636366), 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
}

static lv_obj_t *quick_icon_tile(lv_obj_t *parent, uint32_t color)
{
    lv_obj_t *t = lv_obj_create(parent);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, 36, 36);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(t, lv_color_hex(color), 0);
    lv_obj_set_style_radius(t, 9, 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return t;
}

/* A speech bubble: a filled rounded rect with a small diamond tail. */
static void glyph_bubble(lv_obj_t *tile)
{
    lv_obj_t *tail = lv_obj_create(tile);
    lv_obj_remove_style_all(tail);
    lv_obj_set_size(tail, 8, 8);
    lv_obj_set_style_bg_opa(tail, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(tail, lv_color_white(), 0);
    lv_obj_set_style_transform_rotation(tail, 450, 0);   /* 45.0 degrees */
    lv_obj_align(tail, LV_ALIGN_CENTER, -7, 9);
    lv_obj_remove_flag(tail, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *b = lv_obj_create(tile);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 26, 18);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_white(), 0);
    lv_obj_set_style_radius(b, 5, 0);
    lv_obj_align(b, LV_ALIGN_CENTER, 0, -2);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

/* A microphone: a filled capsule in a U cradle on a short stem. */
static void glyph_mic(lv_obj_t *tile)
{
    lv_obj_t *u = lv_arc_create(tile);
    lv_obj_remove_style_all(u);
    lv_obj_set_size(u, 22, 22);
    lv_arc_set_bg_angles(u, 0, 180);   /* the bottom half */
    lv_arc_set_range(u, 0, 100);
    lv_arc_set_value(u, 100);
    lv_obj_remove_style(u, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(u, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_width(u, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(u, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_arc_color(u, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_align(u, LV_ALIGN_CENTER, 0, -3);
    lv_obj_remove_flag(u, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *cap = lv_obj_create(tile);
    lv_obj_remove_style_all(cap);
    lv_obj_set_size(cap, 10, 17);
    lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(cap, lv_color_white(), 0);
    lv_obj_set_style_radius(cap, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(cap, LV_ALIGN_CENTER, 0, -5);
    lv_obj_remove_flag(cap, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *neck = lv_obj_create(tile);
    lv_obj_remove_style_all(neck);
    lv_obj_set_size(neck, 2, 6);
    lv_obj_set_style_bg_opa(neck, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(neck, lv_color_white(), 0);
    lv_obj_align(neck, LV_ALIGN_CENTER, 0, 9);
    lv_obj_remove_flag(neck, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *stem = lv_obj_create(tile);
    lv_obj_remove_style_all(stem);
    lv_obj_set_size(stem, 10, 2);
    lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(stem, lv_color_white(), 0);
    lv_obj_align(stem, LV_ALIGN_CENTER, 0, 13);
    lv_obj_remove_flag(stem, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

/* A sun, drawn as a ring with a filled core — the symbol font has no
 * sun; the two sizes tell the slider's ends apart, and the card's
 * label ("Brightness") anchors the meaning. */
static void glyph_sun(lv_obj_t *parent, int cx, int cy, int r)
{
    lv_obj_t *ring = lv_obj_create(parent);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, 2 * r, 2 * r);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, 2, 0);
    lv_obj_set_style_border_color(ring, lv_color_hex(0xaeaeb2), 0);
    lv_obj_set_pos(ring, cx - r, cy - r);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *core = lv_obj_create(parent);
    lv_obj_remove_style_all(core);
    int d = r / 2 < 3 ? 3 : r / 2;
    lv_obj_set_size(core, d, d);
    lv_obj_set_style_radius(core, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(core, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(core, lv_color_hex(0xaeaeb2), 0);
    lv_obj_set_pos(core, cx - d / 2, cy - d / 2);
    lv_obj_remove_flag(core, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

/* One labelled slider card for the minimal-face quick tile: a small
 * grey label at the top left, the slider under it flanked by a small
 * and a large glyph, tick dots under the track, and no numeric
 * readout (Apple's sliders carry none). Returns the slider. */
static lv_obj_t *quick_slider_card(lv_obj_t *col, const char *label, bool brightness)
{
    lv_obj_t *card = lv_obj_create(col);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, lv_pct(100), 84);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1c1c1e), 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    /* The card is a control zone: a horizontal drag that starts on
     * it (the label strip, the tick row — anywhere the slider's own
     * hit area doesn't reach) must not chain past it into the
     * tileview and flip the page (Hugh, 2026-11-22: shrinking the
     * volume kept landing him back on the face). The slider itself
     * already drops the horizontal chain; this extends the same
     * ownership to the whole card. Vertical chaining stays: the
     * tile's own column scroll is a vertical drag's business. */
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);

    lv_obj_t *lab = make_label(card, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_14)), 0xaeaeb2);
    lv_label_set_text(lab, label);
    lv_obj_set_pos(lab, 18, 10);

    if (brightness) {
        glyph_sun(card, 30, 56, 6);
        glyph_sun(card, 370, 56, 9);
    } else {
        lv_obj_t *lo = make_label(card, &lv_font_montserrat_16, 0xaeaeb2);
        lv_label_set_text(lo, LV_SYMBOL_VOLUME_MID);
        lv_obj_align(lo, LV_ALIGN_TOP_LEFT, 18, 46);
        lv_obj_t *hi = make_label(card, &lv_font_montserrat_20, 0xaeaeb2);
        lv_label_set_text(hi, LV_SYMBOL_VOLUME_MAX);
        lv_obj_align(hi, LV_ALIGN_TOP_RIGHT, -16, 43);
    }

    lv_obj_t *s = lv_slider_create(card);
    style_quick_slider(s);   /* first: it clears styles, geometry included */
    lv_obj_set_size(s, 288, 8);
    lv_obj_set_pos(s, 56, 50);   /* track centre 54, level with the end glyphs */
    quick_slider_ticks(card, 56, 66, 288);
    return s;
}

static void build_quick_tile(lv_obj_t *tile)
{
    if (muse_board->minimal_face) {
        /* Hugh's approved layout (mock-quick-v6, 2026-11-18): the mode
         * switch as three big tappable rows with coloured icon tiles,
         * then labelled Apple-style slider cards for volume and
         * brightness. The column is taller than the circle, so the
         * tile itself scrolls (build_screen keeps its scroll flag and
         * pins it to vertical); the key hint rides at the column's
         * foot, past the brightness card. */
        lv_obj_t *col = lv_obj_create(tile);
        lv_obj_remove_style_all(col);
        lv_obj_set_size(col, 400, LV_SIZE_CONTENT);
        lv_obj_align(col, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(col, 10, 0);
        lv_obj_set_style_pad_top(col, 44, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = make_label(col, ui_font_cjk(muse_lang_montserrat(font_pick(&lv_font_montserrat_20, FONT_COMPACT))), 0xffffff);
        lv_label_set_text(title, ui_lang_zh() ? "快速设置" : "Quick settings");

        static const uint32_t mode_tile_colors[MUSE_GADGET_MODE_COUNT] = { 0x30d158, 0x0a84ff, 0xff375f };
        for (int k = 0; k < SELECTABLE_MODE_COUNT; k++) {
            int i = SELECTABLE_MODES[k];
            lv_obj_t *row = lv_obj_create(col);
            lv_obj_remove_style_all(row);
            lv_obj_set_size(row, lv_pct(100), 64);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x1c1c1e), 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x2c2c2e), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
            lv_obj_set_style_radius(row, 16, 0);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_hor(row, 16, 0);
            lv_obj_set_style_pad_column(row, 12, 0);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, on_quickset_mode, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            lv_obj_t *tile_g = quick_icon_tile(row, mode_tile_colors[i]);
            if (i == 0) {
                lv_obj_t *g = make_label(tile_g, &lv_font_montserrat_20, 0xffffff);
                lv_label_set_text(g, LV_SYMBOL_CALL);
                lv_obj_center(g);
            } else if (i == 1) {
                glyph_bubble(tile_g);
            } else {
                glyph_mic(tile_g);
            }
            lv_obj_t *name = make_label(row, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_16)), 0xffffff);
            lv_label_set_text(name, quick_mode_name(i));
            lv_obj_t *fill = lv_obj_create(row);
            lv_obj_remove_style_all(fill);
            lv_obj_set_flex_grow(fill, 1);
            lv_obj_set_height(fill, 1);
            lv_obj_remove_flag(fill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_t *check = make_label(row, &lv_font_montserrat_20, 0x0a84ff);
            lv_label_set_text(check, "");
            s_qset_mode_rows[i] = row;
            s_qset_mode_checks[i] = check;
        }

        s_qset_vol_sl = quick_slider_card(col, ui_lang_zh() ? "音量" : "Volume", false);
        lv_slider_set_range(s_qset_vol_sl, 0, 100);
        lv_slider_set_value(s_qset_vol_sl, muse_settings_volume(), LV_ANIM_OFF);
        lv_obj_add_event_cb(s_qset_vol_sl, on_quickset_volume, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(s_qset_vol_sl, on_quickset_volume_done, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(s_qset_vol_sl, on_quickset_volume_done, LV_EVENT_PRESS_LOST, NULL);

        /* The speaker toggle pill rides the volume card's header,
         * clear of the slider row below it (Hugh, 2026-11-24). */
        lv_obj_t *vol_card = lv_obj_get_parent(s_qset_vol_sl);
        s_qset_spk_btn = lv_obj_create(vol_card);
        lv_obj_remove_style_all(s_qset_spk_btn);
        lv_obj_set_size(s_qset_spk_btn, 96, 30);
        lv_obj_align(s_qset_spk_btn, LV_ALIGN_TOP_RIGHT, -14, 8);
        lv_obj_set_style_bg_opa(s_qset_spk_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_qset_spk_btn, 15, 0);
        lv_obj_set_flex_flow(s_qset_spk_btn, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(s_qset_spk_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(s_qset_spk_btn, 5, 0);
        lv_obj_remove_flag(s_qset_spk_btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_qset_spk_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_qset_spk_btn, on_quickset_speaker, LV_EVENT_CLICKED, NULL);
        s_qset_spk_icon = make_label(s_qset_spk_btn, &lv_font_montserrat_16, 0xffffff);
        s_qset_spk_txt = make_label(s_qset_spk_btn, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_14)), 0xffffff);
        s_qset_shown_spk = -1;
        quick_spk_paint();

        s_qset_bri_sl = quick_slider_card(col, ui_lang_zh() ? "亮度" : "Brightness", true);
        lv_slider_set_range(s_qset_bri_sl, 10, 100);
        lv_slider_set_value(s_qset_bri_sl, muse_settings_brightness(), LV_ANIM_OFF);
        lv_obj_add_event_cb(s_qset_bri_sl, on_quickset_bright, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(s_qset_bri_sl, on_quickset_bright_done, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(s_qset_bri_sl, on_quickset_bright_done, LV_EVENT_PRESS_LOST, NULL);

        lv_obj_t *keys = make_label(col, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_14)), 0xaeaeb2);
        lv_label_set_text(keys, ui_lang_zh() ? "顶键：按住说话"
                                            : "Top key: hold to talk");
        lv_obj_t *spacer = lv_obj_create(col);
        lv_obj_remove_style_all(spacer);
        lv_obj_set_size(spacer, 1, 64);
        lv_obj_remove_flag(spacer, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        s_qset_shown_mode = s_qset_shown_vol = s_qset_shown_bri = -1;   /* first refresh paints the current settings */
        quickset_refresh();
        return;
    }

    lv_obj_t *col = lv_obj_create(tile);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, s_small ? s_w - 16 : 400, LV_SIZE_CONTENT);
    if (muse_board->minimal_face) {
        /* Centred on the round screen: the column used to hug the top
         * and leave the circle's lower half empty. */
        lv_obj_align(col, LV_ALIGN_CENTER, 0, -10);
    } else {
        lv_obj_align(col, LV_ALIGN_TOP_MID, 0, 48);
    }
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 14, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = make_label(col, ui_font_cjk(muse_lang_montserrat(font_pick(&lv_font_montserrat_20, FONT_COMPACT))), 0xffffff);
    lv_label_set_text(title, ui_lang_zh() ? "快速设置" : "Quick settings");

    if (!s_small) {
        lv_obj_t *track = lv_obj_create(col);
        lv_obj_remove_style_all(track);
        lv_obj_set_size(track, lv_pct(100), LV_SIZE_CONTENT);
        /* The page containers' own dark grey: the selected segment's
         * mid grey has to stand off this, not blend into it. */
        lv_obj_set_style_bg_color(track, lv_color_hex(0x1c1c1e), 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(track, 10, 0);
        lv_obj_set_style_pad_all(track, 2, 0);
        lv_obj_set_flex_flow(track, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(track, 2, 0);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);

        for (int k = 0; k < SELECTABLE_MODE_COUNT; k++) {
            int i = SELECTABLE_MODES[k];
            lv_obj_t *seg = lv_button_create(track);
            lv_obj_remove_style_all(seg);
            lv_obj_set_flex_grow(seg, 1);
            lv_obj_set_height(seg, 40);
            lv_obj_set_ext_click_area(seg, 3);
            lv_obj_set_style_radius(seg, 8, 0);
            lv_obj_set_style_bg_color(seg, lv_color_hex(0x68686b), 0);
            /* A press washes lighter at once, before the selection
             * repaint lands: a segment tap is one-shot (Meeting
             * leaves the tile), so it must feel answered. */
            lv_obj_set_style_bg_color(seg, lv_color_hex(0x7a7a7e), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, LV_STATE_PRESSED);
            lv_obj_set_style_shadow_opa(seg, LV_OPA_30, 0);
            lv_obj_set_style_shadow_ofs_y(seg, 1, 0);
            lv_obj_add_event_cb(seg, on_quickset_mode, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            lv_obj_t *name = make_label(seg, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_16)), 0xaeaeb2);
            lv_label_set_text(name, quick_mode_name(i));
            lv_obj_center(name);
            s_qset_segments[i] = seg;
            s_qset_segment_labels[i] = name;
        }
    } else {
        for (int k = 0; k < SELECTABLE_MODE_COUNT; k++) {
            int i = SELECTABLE_MODES[k];
            lv_obj_t *row = lv_obj_create(col);
            lv_obj_remove_style_all(row);
            lv_obj_set_size(row, lv_pct(100), 48);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x1c1c1e), 0);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(row, 12, 0);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_hor(row, 14, 0);
            lv_obj_set_style_pad_column(row, 10, 0);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, on_quickset_mode, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            s_qset_checks[i] = make_label(row, &lv_font_montserrat_20, COLOR_ACCENT);
            lv_obj_set_width(s_qset_checks[i], 26);
            lv_obj_t *name = make_label(row, ui_font_cjk(muse_lang_montserrat(font_pick(&lv_font_montserrat_20, FONT_COMPACT))), COLOR_LIT);
            lv_label_set_text(name, quick_mode_name(i));
        }
    }

    lv_obj_t *vol_row = lv_obj_create(col);
    lv_obj_remove_style_all(vol_row);
    lv_obj_set_size(vol_row, lv_pct(100), 48);
    lv_obj_set_style_bg_color(vol_row, lv_color_hex(0x1c1c1e), 0);
    lv_obj_set_style_bg_opa(vol_row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(vol_row, 12, 0);
    /* Same ownership as the minimal face's slider cards: a volume
     * drag starting on the row must not chain into a page flip. */
    lv_obj_remove_flag(vol_row, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_set_flex_flow(vol_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vol_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(vol_row, 14, 0);
    lv_obj_set_style_pad_column(vol_row, 10, 0);
    lv_obj_t *vol_mid = make_label(vol_row, &lv_font_montserrat_16, 0xaeaeb2);
    lv_label_set_text(vol_mid, LV_SYMBOL_VOLUME_MID);
    s_qset_vol_sl = lv_slider_create(vol_row);
    lv_obj_remove_style_all(s_qset_vol_sl);
    lv_obj_set_height(s_qset_vol_sl, 6);
    lv_obj_set_style_bg_color(s_qset_vol_sl, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_qset_vol_sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_qset_vol_sl, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_qset_vol_sl, lv_color_hex(0xffffff), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_qset_vol_sl, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_qset_vol_sl, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_qset_vol_sl, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_qset_vol_sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s_qset_vol_sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_qset_vol_sl, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s_qset_vol_sl, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(s_qset_vol_sl, LV_OPA_30, LV_PART_KNOB);
    lv_obj_set_style_shadow_ofs_y(s_qset_vol_sl, 1, LV_PART_KNOB);
    lv_slider_set_range(s_qset_vol_sl, 0, 100);
    lv_slider_set_value(s_qset_vol_sl, muse_settings_volume(), LV_ANIM_OFF);
    /* Keep the hit area wider than the thin track: the target keeps
     * the old bar's height. */
    lv_obj_set_ext_click_area(s_qset_vol_sl, 19);
    lv_obj_set_flex_grow(s_qset_vol_sl, 1);
    lv_obj_add_event_cb(s_qset_vol_sl, on_quickset_volume, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_qset_vol_sl, on_quickset_volume_done, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_qset_vol_sl, on_quickset_volume_done, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_t *vol_max = make_label(vol_row, &lv_font_montserrat_20, 0xaeaeb2);
    lv_label_set_text(vol_max, LV_SYMBOL_VOLUME_MAX);

    if (muse_board->minimal_face) {
        /* Neutral grey here too (COLOR_DIM is violet-tinted), and a
         * comma for the separator: the middle dot is in neither the
         * Latin face nor the CJK subset, so it drew as a tofu box. */
        lv_obj_t *keys = make_label(col, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_14)), 0xaeaeb2);
        lv_label_set_text(keys, ui_lang_zh() ? "顶键：按住说话"
                                            : "Top key: hold to talk");
    }

    s_qset_shown_mode = s_qset_shown_vol = -1;   /* first refresh paints the current settings */
    quickset_refresh();
}

static void build_screen(void)
{
#if CONFIG_MUSE_LATIN_FONT
    muse_text_keep_latin();   /* as muse_app_run() has: the fonts picked below depend on it */
#endif
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *face = scr;
    if (muse_board->touch) {
        /* Swipe right from Muse for quick settings, left for settings:
         * the face is the middle tile and the screen starts on it. */
        s_tv = lv_tileview_create(scr);
        lv_obj_set_style_bg_color(s_tv, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_tv, LV_OPA_COVER, 0);
        lv_obj_set_scrollbar_mode(s_tv, LV_SCROLLBAR_MODE_OFF);
        s_quick_tile = lv_tileview_add_tile(s_tv, 0, 0, LV_DIR_RIGHT);
        lv_obj_set_scrollbar_mode(s_quick_tile, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_bg_color(s_quick_tile, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_quick_tile, LV_OPA_COVER, 0);
        if (!s_small && !muse_board->minimal_face) {
            /* The tile's content always fits a full-size screen, so like
             * the minimal face tile below it must not hand a vertical
             * drag a scroll range to settle displaced in; small screens
             * keep the scroll for their taller stack. */
            lv_obj_remove_flag(s_quick_tile, LV_OBJ_FLAG_SCROLLABLE);
        }
        if (muse_board->minimal_face) {
            /* The restyled quick tile is taller than the circle: it
             * scrolls, but only vertically, so a sideways drag still
             * belongs to the tileview. */
            lv_obj_set_scroll_dir(s_quick_tile, LV_DIR_VER);
        }
        s_face = lv_tileview_add_tile(s_tv, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
        /* It never scrolls, but LVGL would size its scrollbars from all its
         * children every time it draws any part of it. */
        lv_obj_set_scrollbar_mode(s_face, LV_SCROLLBAR_MODE_OFF);
        if (muse_board->minimal_face) {
            /* "Never scrolls" has to be made true, not just unseen: the
             * tile is a plain object and LVGL leaves it scrollable, and
             * the frame image rests FR_FACE_DY below centre, drawn past
             * the tile's bottom edge — measured on the 1.75C as 35 px of
             * real vertical range (see log_face_scroll_once). A vertical
             * drag is therefore taken by the tile and settles displaced,
             * while the tileview above it only accepts horizontal swipes
             * here. Drop the flag on this board: vertical drags find no
             * scroller at all, horizontal ones still reach the tileview,
             * and taps on the canvas are unaffected. */
            lv_obj_remove_flag(s_face, LV_OBJ_FLAG_SCROLLABLE);
        }
        /* Match the avatar's black canvas; the tile's theme background otherwise
         * shows as a different-coloured square around the character. */
        lv_obj_set_style_bg_color(s_face, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_face, LV_OPA_COVER, 0);
        s_settings = lv_tileview_add_tile(s_tv, 2, 0, LV_DIR_LEFT);
        lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);   /* the face is home */
        lv_obj_add_event_cb(s_tv, tile_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
        if (muse_board->minimal_face) {
            lv_obj_add_event_cb(s_tv, on_tv_scroll_ring, LV_EVENT_SCROLL_BEGIN, NULL);
        }
        face = s_face;
        build_quick_tile(s_quick_tile);
    }

    if (!s_small && muse_board->no_ring) {
        /* A square panel: progress along the bottom edge, as the compact
         * layout has it, rather than a circle around Muse. */
        s_bar = lv_obj_create(face);
        lv_obj_remove_style_all(s_bar);
        lv_obj_set_size(s_bar, 0, 6);
        lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
        lv_obj_align(s_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    } else if (!s_small) {
        /* Progress ring around the bezel. On the minimal-face board the
         * ring is fixed chrome: parented to the screen itself, above the
         * tileview, so it stays put over both tiles while they slide
         * under it — the settings page gets the same ring the face has,
         * unmoving. The battery arc and the status row below join it
         * there. The pairing card lives on the top layer, above the
         * screen, so it still covers the chrome. */
        /* On the minimal-face board the ring is the screen's frame, so
         * it hugs the panel's physical edge. lv_draw_arc puts the
         * stroke's outer edge at radius size/2 about the object's
         * centre, and the 466 px panel's circle has radius 233: the
         * old size (466-8) centred the ring at (233,233) with its
         * outer edge at radius 229 — a 3-4 px dark seam inside the
         * bezel that a page sliding beneath the fixed ring made
         * obvious (Hugh, 2026-11-20). Size panel-2 puts the outer
         * edge at 232, at most a pixel inside the edge, so the ring
         * reads as the bezel itself. Other boards keep the inset
         * ring they have always had. */
        int d = (s_w < s_h ? s_w : s_h) - (muse_board->minimal_face ? 2 : 8);
        s_ring = lv_arc_create(muse_board->minimal_face && s_tv ? scr : face);
        lv_obj_set_size(s_ring, d, d);
        lv_obj_center(s_ring);
        lv_arc_set_bg_angles(s_ring, 0, 360);
        lv_arc_set_rotation(s_ring, 270);
        lv_arc_set_range(s_ring, 0, RING_RANGE);
        lv_arc_set_value(s_ring, 0);
        lv_obj_remove_style(s_ring, NULL, LV_PART_KNOB);
        lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(s_ring, 6, LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_ring, lv_color_hex(COLOR_RING_BG), LV_PART_MAIN);
        lv_obj_set_style_arc_width(s_ring, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_ring, false, LV_PART_INDICATOR);
        lv_obj_add_event_cb(s_ring, on_ring_draw, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);
        if (muse_board->minimal_face && s_tv) {
            /* The dim-while-sliding restore poll (on_tv_scroll_ring);
             * created once, starts paused. If this fails the dim
             * simply never engages. */
            s_ring_dim_timer = lv_timer_create(ring_dim_cb, 60, NULL);
            if (s_ring_dim_timer) {
                lv_timer_pause(s_ring_dim_timer);
            }
        }
    }

    /*
     * Full layout, from the bottom up (offsets from the centre): two caption
     * lines as low as the ring leaves them room, the level meter, then Muse,
     * whose blank bottom rows can tuck in behind the meter.
     */
    int ring_in = (s_w < s_h ? s_w : s_h) / 2 - 10;   /* the ring's inner edge */
    int cap_line = lv_font_get_line_height(&lv_font_unscii_16);
#if CONFIG_MUSE_CJK_FONT
    /* A Chinese caption draws in the CJK face, whose line is far taller
     * than unscii's; the band must fit two of those lines or the caption
     * clips to one. */
    if (lv_font_get_line_height(caption_font()) > cap_line) {
        cap_line = lv_font_get_line_height(caption_font());
    }
#endif
    int cap_h = 2 * cap_line + CAPTION_LINE_SPACE;
    int cap_bottom = 179;                              /* a 466 px circle's; fine for rectangles */
    if (muse_board->round) {
        cap_bottom = (int)sqrtf((float)(ring_in * ring_in - CAPTION_W * CAPTION_W / 4)) - 3;
    }
    int cap_top = cap_bottom - cap_h;
    int meter_y = cap_top - 6 - METER_SEG_PX / 2;
    int art_bottom = meter_y - METER_SEG_PX / 2 - 4;
    s_big_y = s_small ? 0 : art_bottom - (s_canvas_px / 2 - ART_BLANK_ROWS * (s_canvas_px / MUSE_FACE_GRID));
#if CONFIG_MUSE_BOARD_SPOTPEAR_ESP32_AI_128
    /* The 128 px avatar ends at y=159; Japanese captions start at y=164. */
    s_big_y = -25;
#endif
    if (muse_board->minimal_face) {
        s_big_y += FACE_DY;   /* rests lower; see the note at FACE_DY */
    }

    /* The character. */
    muse_image_init();
    s_canvas = lv_image_create(face);
    lv_image_set_src(s_canvas, &s_muse_src);
    lv_obj_align(s_canvas, LV_ALIGN_CENTER, 0, s_big_y);
    s_muse_y = s_big_y;
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, on_canvas_clicked, LV_EVENT_CLICKED, NULL);
    /* The frame-library face (P8) layers over the canvas; the ring,
     * icons and labels are created after this, so they stay on top.
     * With an embedded boot still decoded, the still is up from the
     * first refresh and is the fallback everywhere the library is
     * unavailable; without one, the widget stays hidden over the
     * black backing until its player has frames. */
    muse_frames_attach(face);
    if (s_ring) {
        /* The canvas's black corners reach the bezel; keep the ring on top. */
        lv_obj_move_foreground(s_ring);
    }
    build_button_icons(face);

    /* Status line: connectivity icons + power. Fixed chrome on the
     * minimal-face board (see the ring above): the screen is its
     * parent there, not the face tile, so the row stays over both
     * tiles. Its geometry is unchanged — the tile and the screen are
     * both full-size, so the row lands in the same place. */
    lv_obj_t *status = lv_obj_create(muse_board->minimal_face && s_tv ? scr : face);
    lv_obj_remove_style_all(status);
    lv_obj_remove_flag(status, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(status, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(status, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(status, s_small ? 4 : 8, 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, muse_board->rim_controls ? 40 : s_small ? 1 : muse_board->minimal_face ? STATUS_ROW_Y_MINIMAL : 20 + s_dy);
    s_wifi_icon = make_label(status, &lv_font_montserrat_14, COLOR_DIM);
    s_ble_icon = make_label(status, &lv_font_montserrat_14, COLOR_DIM);
    s_power_lbl = make_label(status, &lv_font_unscii_8, COLOR_DIM);
    if (muse_board->minimal_face) {
        /* Minimal chrome: the BLE glyph and the battery percentage text go
         * away (their update paths keep writing to the hidden labels,
         * harmlessly). The battery becomes an arc along the top edge —
         * inside the mode ring's band — and a dot beside the Wi-Fi icon
         * carries the state, coloured by update_status(). The whole
         * cluster sits on the screen, above the tiles (see the ring):
         * none of it may take touches meant for the face or the settings
         * page under it, so the clickable flag comes off every piece
         * (the arc already drops its own, below). */
        lv_obj_remove_flag(status, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_ble_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_power_lbl, LV_OBJ_FLAG_HIDDEN);
        s_state_dot = lv_obj_create(status);
        lv_obj_remove_style_all(s_state_dot);
        lv_obj_set_size(s_state_dot, 10, 10);
        lv_obj_set_style_radius(s_state_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_state_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s_state_dot, lv_color_hex(0x30d158), 0);
        lv_obj_remove_flag(s_state_dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(s_state_dot, LV_OBJ_FLAG_CLICKABLE);

        s_batt_arc = lv_arc_create(scr);
        lv_obj_set_size(s_batt_arc, 424, 424);
        lv_obj_center(s_batt_arc);
        lv_arc_set_bg_angles(s_batt_arc, 225, 315);   /* the span over the top */
        lv_arc_set_range(s_batt_arc, 0, 100);
        lv_obj_remove_style(s_batt_arc, NULL, LV_PART_KNOB);
        lv_obj_remove_flag(s_batt_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(s_batt_arc, 5, LV_PART_MAIN);
        lv_obj_set_style_arc_width(s_batt_arc, 5, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(s_batt_arc, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_batt_arc, lv_color_hex(0xf2f2f7), LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_batt_arc, true, LV_PART_INDICATOR);
    }

    /* The compact layout leaves the state to the avatar and the caption,
     * unless the screen is tall enough to fit it in small type above Muse. */
    s_state_lbl = make_label(face, s_small ? &lv_font_unscii_8 : &lv_font_unscii_16, 0xffffff);
    lv_obj_set_style_text_letter_space(s_state_lbl, s_small ? 1 : 2, 0);
    lv_obj_align(s_state_lbl, LV_ALIGN_TOP_MID, 0, muse_board->rim_controls ? 64 : s_small ? 22 : 40 + s_dy);
    lv_obj_set_flag(s_state_lbl, LV_OBJ_FLAG_HIDDEN, s_small && !s_tall && s_h < 200);
    if (muse_board->minimal_face) {
        /* The status dot speaks for the state text. Kept out of the read
         * layout's hides (build_answer), whose restore would unhide it. */
        lv_obj_add_flag(s_state_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    /* This gadget's own name, dim under the state while it's unpaired: with
     * more than one on the bench, the screen says which one to pick in the
     * Muse app. update_chrome() fills it in, shortens it to the hex tail on a
     * screen too narrow for the whole thing, and empties it once paired. */
    s_name_lbl = make_label(face, s_small ? &lv_font_unscii_8 : &lv_font_unscii_16, COLOR_DIM);
    /* Under the state, which a small screen draws in unscii-8 or, with accented
     * letters, the caption font's 16 px (update_status). */
    int state_h = lv_font_get_line_height(muse_lang_label_font(muse_lang_status("READY"), &lv_font_unscii_8));
    lv_obj_align(s_name_lbl, LV_ALIGN_TOP_MID, 0, muse_board->rim_controls ? 88 : s_small ? 24 + state_h : 60 + s_dy);
    if (muse_board->rim_controls) {
        /* Safe chord below the round panel's top, not the full 466 px width. */
        lv_obj_set_size(s_state_lbl, 280, lv_font_get_line_height(&lv_font_unscii_16));
        lv_obj_set_size(s_name_lbl, 280, lv_font_get_line_height(&lv_font_unscii_16));
        lv_label_set_long_mode(s_state_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_label_set_long_mode(s_name_lbl, LV_LABEL_LONG_MODE_DOTS);
    }
    /* Same rule as the state label: a square 128 px screen centres Muse over
     * these rows, so there's nowhere to put this without covering the face. */
    lv_obj_set_flag(s_name_lbl, LV_OBJ_FLAG_HIDDEN, s_small && !s_tall && s_h < 200);

    s_caption_lbl = make_label(face, font_pick(caption_font(), &lv_font_unscii_8), COLOR_CAPTION);
    if (s_small) {
        /* Two lines over the bottom of the face, on a dark band so they stay
         * legible. A tall screen has room to keep them above the mic icon. */
        lv_obj_set_size(s_caption_lbl, SMALL_BAND_W, caption_band_h());
        lv_obj_set_style_pad_ver(s_caption_lbl, 2, 0);
        lv_obj_set_style_text_line_space(s_caption_lbl, 2, 0);
        lv_obj_set_style_bg_color(s_caption_lbl, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_70, 0);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
        /* Touch screens need the caption above the navigation dots too. */
        lv_obj_align(s_caption_lbl, LV_ALIGN_BOTTOM_MID, 0, SMALL_BAND_Y);
#if CONFIG_MUSE_CJK_FONT
        /* CJK doesn't fit unscii-8's cell, so a reply with CJK in it fills the
         * band in the 16 px caption font instead: one line at a time, or two
         * on a landscape screen with the height for them, such as the
         * BOX-3's 320x240 (set_caption_font). */
        s_cjk_lines = !s_tall && s_h >= 200 ? 2 : 1;
        muse_state_set_cjk_page((SMALL_BAND_W - 2 * CJK_BAND_PAD) / lv_font_get_glyph_width(caption_font(), 'M', ' '),
                                s_cjk_lines);
#endif
#if CONFIG_MUSE_LATIN_FONT
        /* Accented letters take one line of Unifont's 8x16, clear of the
         * button icons in the band's corners (8 px in, up to 14 px wide) and
         * of a case's bezel. Bigger screens page them as their other replies,
         * Unifont being the narrower. So those pages fill half their width; a
         * page of their own there needs MUSE_CAPTION_MAX to allow for 3-byte
         * letters. */
        muse_state_set_latin_page((SMALL_BAND_W - 2 * LATIN_BAND_MARGIN) / lv_font_get_glyph_width(&muse_font_latin_16, 'M', ' '), 1);
#endif
#if CONFIG_MUSE_SMALL_FULL_REPLY
        if (!s_long) {   /* the long layout has its own page of the reply */
            s_full_reply_h = s_h - FULL_REPLY_TOP - 6;
            muse_chat_set_caption_px(s_w - 6, full_glyph_px);
            apply_text_size();
        }
#endif
        if (s_long) {
            /* Not a band over Muse but a page of the reply under it. Montserrat's
             * letters differ in width, so the pager wraps each line to the
             * label's width in pixels as the label measures it: a line never
             * wraps again on screen, and every page fits. */
            const lv_font_t *font = &lv_font_montserrat_16;
            int top = LONG_MUSE_TOP + s_canvas_px - ART_BLANK_ROWS * (s_canvas_px / MUSE_FACE_GRID) + 14;
            int pitch = lv_font_get_line_height(font) + LONG_LINE_SPACE;
            int lines = (s_h - LONG_HINTS_H - top + LONG_LINE_SPACE) / pitch;
            if (lines < 1) {
                lines = 1;   /* the columns below divide by it */
            }
            int w = s_w - 24;
            /* A third of the caption spare for characters wider than a byte:
             * this caps a line of narrow letters. */
            int cols = MUSE_CAPTION_MAX * 2 / 3 / lines - 1;
            muse_chat_set_caption_px(w, long_glyph_px);
            lv_obj_set_style_text_font(s_caption_lbl, font, 0);
            lv_obj_set_style_text_line_space(s_caption_lbl, LONG_LINE_SPACE, 0);
            lv_obj_set_style_pad_all(s_caption_lbl, 0, 0);
            lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_align(s_caption_lbl, LV_TEXT_ALIGN_LEFT, 0);
            lv_obj_set_size(s_caption_lbl, w, lines * pitch - LONG_LINE_SPACE);
            lv_obj_align(s_caption_lbl, LV_ALIGN_TOP_MID, 0, top);
            muse_state_set_page(cols, lines);
            /* A reply with CJK or accented letters takes their font's columns,
             * but its pages without any show in Montserrat, so every page keeps
             * Montserrat's rows, and the pager its pixel widths too. */
#if CONFIG_MUSE_CJK_FONT
            muse_state_set_cjk_page(w / lv_font_get_glyph_width(caption_font(), 'M', ' '), lines);
#endif
#if CONFIG_MUSE_LATIN_FONT
            muse_state_set_latin_page(w / lv_font_get_glyph_width(&muse_font_latin_16, 'M', ' '), lines);
#endif
            if (muse_board->touch) {
                build_speaker(face, s_w / 2 - 96, s_h / 2 - 75);   /* in the bottom strip, left of the key hints */
            }
        }

        s_bar = lv_obj_create(face);
        lv_obj_remove_style_all(s_bar);
        lv_obj_set_size(s_bar, 0, 3);
        lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
        lv_obj_align(s_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        return;
    }
    if (muse_board->minimal_face) {
        /* The bottom band (Hugh, 2026-11-17: the framed in-circle box
         * looked like a plaque stuck on the figure): no border, no
         * outline, just the translucent fill, wide across the bottom
         * and running off the screen's bottom edge, where the round
         * panel crops it into an arc. The text viewport inside it is
         * exactly one two-line page tall, so a normal page never
         * scrolls. */
        s_dialog = lv_obj_create(face);
        lv_obj_remove_style_all(s_dialog);
        lv_obj_set_size(s_dialog, DIALOG_W, s_h - DIALOG_TOP);
        lv_obj_align(s_dialog, LV_ALIGN_TOP_MID, 0, DIALOG_TOP);
        lv_obj_set_style_bg_color(s_dialog, lv_color_hex(0x0d0d17), 0);
        lv_obj_set_style_bg_opa(s_dialog, LV_OPA_80, 0);
        lv_obj_set_style_radius(s_dialog, 12, 0);
        lv_obj_remove_flag(s_dialog, LV_OBJ_FLAG_SCROLLABLE);
        /* Clickable after all (Hugh, 2026-11-22, reversing the
         * hands-off rule above): a vertical drag on the band pages
         * its text by hand — see on_dialog_press. Sideways drags
         * still reach the tileview: the band is not scrollable, so
         * the drag chains past it. */
        lv_obj_add_event_cb(s_dialog, on_dialog_press, LV_EVENT_ALL, NULL);
        lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_HIDDEN);
        s_dialog_text = lv_obj_create(s_dialog);
        lv_obj_remove_style_all(s_dialog_text);
        lv_obj_set_size(s_dialog_text, DIALOG_W - 2 * DIALOG_INSET,
                        2 * (lv_font_get_line_height(caption_font()) + CAPTION_LINE_SPACE)
                            - CAPTION_LINE_SPACE);
        lv_obj_align(s_dialog_text, LV_ALIGN_TOP_MID, 0, DIALOG_TEXT_DY);
        lv_obj_remove_flag(s_dialog_text, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(s_dialog_text, LV_OBJ_FLAG_CLICKABLE);
        /* Page indicator for manual paging (on_dialog_press): the
         * visible proof a drag took the text over. */
        s_dialog_page_lbl = lv_label_create(s_dialog);
        lv_obj_set_style_text_font(s_dialog_page_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_dialog_page_lbl, lv_color_hex(COLOR_DIM), 0);
        lv_obj_align(s_dialog_page_lbl, LV_ALIGN_TOP_RIGHT, -12, 6);
        lv_obj_remove_flag(s_dialog_page_lbl, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_dialog_page_lbl, LV_OBJ_FLAG_HIDDEN);
        /* The meeting flow's button: a standalone pill below the
         * text viewport, clear of the page dots at the screen's
         * bottom edge (Hugh, 2026-11-22: hugging the band's bottom
         * edge put it under the dots and the panel's arc cropped
         * it). At band-relative 76 it spans rows 398..438 of the
         * panel: the text viewport ends at 396, the dots start at
         * 444, and the circle's chord at 438 is still ~221 px wide
         * — the whole 204 px button sits inside the glass, ring
         * included. Hidden unless the meeting flow is up —
         * meeting_band_update drives it. */
        s_meet_btn = lv_button_create(s_dialog);
        lv_obj_remove_style_all(s_meet_btn);
        lv_obj_set_size(s_meet_btn, 204, 40);
        lv_obj_align(s_meet_btn, LV_ALIGN_TOP_MID, 0, 76);
        lv_obj_set_style_radius(s_meet_btn, 20, 0);
        lv_obj_set_style_bg_color(s_meet_btn, lv_color_hex(0x0a84ff), 0);
        lv_obj_set_style_bg_opa(s_meet_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s_meet_btn, lv_color_hex(0x409cff), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(s_meet_btn, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_remove_flag(s_meet_btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(s_meet_btn, on_meet_btn, LV_EVENT_CLICKED, NULL);
        lv_obj_add_flag(s_meet_btn, LV_OBJ_FLAG_HIDDEN);
        s_meet_btn_lbl = lv_label_create(s_meet_btn);
        lv_obj_set_style_text_font(s_meet_btn_lbl,
                                   ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_16)), 0);
        lv_obj_set_style_text_color(s_meet_btn_lbl, lv_color_hex(0xffffff), 0);
        lv_obj_center(s_meet_btn_lbl);
    }
    /* Fixed height: a longer caption ends in dots rather than growing into the ring. */
    lv_obj_set_size(s_caption_lbl, CAPTION_W, cap_h);
    lv_obj_set_style_text_line_space(s_caption_lbl, CAPTION_LINE_SPACE, 0);
    lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(s_caption_lbl, LV_ALIGN_CENTER, 0, cap_top + cap_h / 2);
    if (s_dialog) {
        /* Both labels use the same clipped reading area. */
        lv_obj_set_parent(s_caption_lbl, s_dialog_text);
        lv_obj_align(s_caption_lbl, LV_ALIGN_TOP_MID, 0, 0);
    }

    /* Chunky level meter. On the minimal face the caption rides in the
     * dialog band, whose text viewport starts higher than the full
     * layout's caption band: a meter placed from cap_top lands on the
     * caption's first line (Hugh's photo, 2026-11-22). There it sits
     * inside the band instead, below the text viewport — clear of the
     * caption above and of the page dots at the screen's bottom edge. */
    int span = METER_SEGS * (METER_SEG_PX + METER_GAP_PX) - METER_GAP_PX;
    int dialog_meter_top = -1;
    if (s_dialog) {
        dialog_meter_top = DIALOG_TOP + DIALOG_TEXT_DY
            + 2 * (lv_font_get_line_height(caption_font()) + CAPTION_LINE_SPACE)
            - CAPTION_LINE_SPACE + 8;
    }
    for (int i = 0; i < METER_SEGS; i++) {
        lv_obj_t *seg = lv_obj_create(face);
        lv_obj_remove_style_all(seg);
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
        /* Decorative: a press starting on a segment must reach the
         * dialog band under it (its paging drag), not die here. */
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(seg, METER_SEG_PX, METER_SEG_PX);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(seg, lv_color_hex(COLOR_METER_OFF), 0);
        int x = -span / 2 + i * (METER_SEG_PX + METER_GAP_PX) + METER_SEG_PX / 2;
        if (dialog_meter_top >= 0) {
            lv_obj_align(seg, LV_ALIGN_TOP_MID, x, dialog_meter_top);
        } else {
            lv_obj_align(seg, LV_ALIGN_CENTER, x, meter_y);
        }
        s_meter[i] = seg;
    }

    build_answer(face, ring_in);
}


static void on_cover_event(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        /* Wake on touch; keep the (now clear) cover until release so the tap
         * doesn't land on whatever is underneath. */
        muse_state_set_asleep(false);
        lv_obj_set_style_bg_opa(s_cover, LV_OPA_TRANSP, 0);
    } else if (!muse_state_asleep()) {
        lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
    }
}

/* With the display lock held. */
static void image_hide_locked(void)
{
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_image_buf) {
        lv_obj_add_flag(s_image, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(s_image, NULL);
        heap_caps_free(s_image_buf);
        s_image_buf = NULL;
        s_image_dsc.data = NULL;
        s_image_dirty = false;
    }
    xSemaphoreGive(s_image_mutex);
}

/* Each frame: shows a new image and redraws what the download changed. */
static void image_sync(void)
{
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_image_buf && !s_image_dsc.data) {
        s_image_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_image_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_image_dsc.header.w = s_w;
        s_image_dsc.header.h = s_h;
        s_image_dsc.header.stride = s_w * sizeof(uint16_t);
        s_image_dsc.data_size = (size_t)s_w * s_h * sizeof(uint16_t);
        s_image_dsc.data = (const uint8_t *)s_image_buf;
        muse_menu_close();
        lv_image_set_src(s_image, &s_image_dsc);
        lv_obj_remove_flag(s_image, LV_OBJ_FLAG_HIDDEN);
        muse_state_set_asleep(false);
    }
    if (s_image_dirty) {
        lv_obj_invalidate_area(s_image, &s_image_area);
        s_image_dirty = false;
    }
    xSemaphoreGive(s_image_mutex);
}

static void on_image_clicked(lv_event_t *e)
{
    (void)e;
#if CONFIG_MUSE_WATCHER_CAMERA
    if (watcher_camera_preview_active()) {
        watcher_camera_preview_toggle();
        return;
    }
#endif
    image_hide_locked();
}

#if CONFIG_MUSE_WATCHER_CAMERA
static void on_camera_hint_clicked(lv_event_t *e)
{
    (void)e;
    if (watcher_camera_preview_active()) watcher_camera_preview_toggle();
}
#endif

static void on_any_press(lv_event_t *e)
{
    (void)e;
    if (muse_board->touch_talk && muse_link_state() == MUSE_LINK_CONFIRM) {
        muse_input_touch_talk(true);
        muse_input_touch_talk(false);
    }
    muse_state_poke();
}

static lv_obj_t *make_control_icon(lv_obj_t *scr, const muse_button_hint_t *pos,
                                   const char *symbol, uint32_t color)
{
    lv_obj_t *icon = make_label(scr, &lv_font_montserrat_28, color);
    lv_obj_set_size(icon, 36, 36);
    lv_obj_set_style_bg_color(icon, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(icon, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(icon, 6, 0);
    lv_label_set_long_mode(icon, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(icon, symbol);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(icon, pos->align, pos->x, pos->y);
    return icon;
}

/* Icons only beside the physical controls, including before pairing. */
static void update_control_hints(muse_mode_t mode)
{
    if (!s_ptt_hint) return;
    /* Don't obscure settings rows/keyboards with floating physical icons. */
    bool settings = s_tv && lv_tileview_get_tile_active(s_tv) == s_settings;
    lv_obj_set_flag(s_ptt_hint, LV_OBJ_FLAG_HIDDEN, settings);
    lv_obj_set_flag(s_spk_hint, LV_OBJ_FLAG_HIDDEN, settings);
    lv_obj_set_flag(s_pwr_hint, LV_OBJ_FLAG_HIDDEN, settings);
    static int last_mode = -1;
    if ((int)mode != last_mode) {
        color_mic(s_ptt_hint, mode == MUSE_MODE_LISTENING ? 0x64d4ff : 0x80bfff);
        last_mode = (int)mode;
    }
    bool speaker_on = muse_settings_speaker_on();
    const char *speaker = speaker_on ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_MUTE;
    if (strcmp(speaker, lv_label_get_text(s_spk_hint))) {
        lv_label_set_text(s_spk_hint, speaker);
        lv_obj_set_style_text_color(s_spk_hint, lv_color_hex(speaker_on ? 0xffd060 : 0x8b7845), 0);
    }
}

static void build_overlays(void)
{
    lv_obj_t *scr = lv_screen_active();

    /* Page dots: quick settings, face, settings. */
    for (int i = 0; i < 3 && s_tv; i++) {
        lv_obj_t *d = lv_obj_create(scr);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, 8, 8);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(d, lv_color_hex(COLOR_DOT_OFF), 0);
        lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(d, LV_ALIGN_BOTTOM_MID, (i - 1) * 16, -14);
        s_dots[i] = d;
    }

    if (muse_board->minimal_face) {
        /* The one-shot boot hint (see s_boot_hint): its own label at the
         * bottom of the screen, above the page dots — not the caption,
         * whose text comes and goes with replies and must not fight it.
         * boot_hint_tick() shows it once and retires it. */
        s_boot_hint = make_label(scr, ui_font_cjk(muse_lang_montserrat(&lv_font_montserrat_14)), COLOR_DIM);
        lv_label_set_text(s_boot_hint, ui_lang_zh() ? "顶键：按住说话" : "Top key: hold to talk");
        lv_obj_align(s_boot_hint, LV_ALIGN_BOTTOM_MID, 0, -34);
        lv_obj_add_flag(s_boot_hint, LV_OBJ_FLAG_HIDDEN);
    }

    /* A downloaded image: over everything on the screen (and in snapshots),
     * under the pairing code and sleep cover on the top layer. */
    s_image = lv_image_create(scr);
    lv_obj_set_pos(s_image, 0, 0);
    lv_obj_add_flag(s_image, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_image, on_image_clicked, LV_EVENT_CLICKED, NULL);
#if CONFIG_MUSE_WATCHER_CAMERA
    s_camera_hint = lv_btn_create(scr);
    lv_obj_set_size(s_camera_hint, 244, 46);
    lv_obj_align(s_camera_hint, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(s_camera_hint, lv_color_hex(0x201a35), 0);
    lv_obj_set_style_bg_opa(s_camera_hint, LV_OPA_90, 0);
    lv_obj_set_style_border_color(s_camera_hint, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_camera_hint, 2, 0);
    lv_obj_set_style_radius(s_camera_hint, 18, 0);
    lv_obj_add_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *hint_text = lv_label_create(s_camera_hint);
    lv_label_set_text(hint_text, "TAP TO TAKE PHOTO");
    lv_obj_center(hint_text);
    lv_obj_add_event_cb(s_camera_hint, on_camera_hint_clicked, LV_EVENT_CLICKED, NULL);
#endif

    if (muse_board->rim_controls) {
        /* Dedicated ownership: legacy chrome/reply hides must never claim it. */
        s_ptt_hint = make_mic(scr, 26);
        lv_obj_align(s_ptt_hint, muse_board->talk_hint.align, muse_board->talk_hint.x, muse_board->talk_hint.y);
        s_spk_hint = make_control_icon(scr, &muse_board->speaker_hint, LV_SYMBOL_VOLUME_MID, 0xffd060);
        s_pwr_hint = make_control_icon(scr, &muse_board->power_hint, LV_SYMBOL_POWER, 0xff8080);
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
        /* During a push-to-talk call: what yellow does now, and that blue
         * hangs up. Under each rim icon, pushed out towards the rim, clear of
         * the avatar and its sparkles (CALL_HINT_OUT). */
        const muse_button_hint_t *t = &muse_board->talk_hint, *k = &muse_board->speaker_hint;
        s_talk_hint_lbl = make_label(scr, &lv_font_montserrat_14, 0xffdc55);
        s_end_hint_lbl = make_label(scr, &lv_font_montserrat_14, 0x70baff);
        lv_obj_set_style_text_align(s_talk_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_align(s_end_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(s_talk_hint_lbl, t->align, t->x + (t->x < 0 ? -CALL_HINT_OUT : CALL_HINT_OUT), t->y + 36);
        lv_obj_align(s_end_hint_lbl, k->align, k->x + (k->x < 0 ? -CALL_HINT_OUT : CALL_HINT_OUT), k->y + 36);
        lv_label_set_text(s_end_hint_lbl, "END CALL");
        lv_obj_add_flag(s_talk_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_end_hint_lbl, LV_OBJ_FLAG_HIDDEN);
#endif
        update_control_hints(MUSE_MODE_BOOT);
    }

    /* BLE pairing code, or the Muse app's ask for the talk button: a centred
     * column in one typeface, the code large. The small card grows with the hint. */
    s_pair = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_pair);
    lv_obj_set_size(s_pair, s_small ? s_w - 8 : 300, s_small ? LV_SIZE_CONTENT : 150);
    lv_obj_center(s_pair);
    lv_obj_set_flex_flow(s_pair, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_pair, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(s_pair, s_small ? 10 : 18, 0);
    lv_obj_set_style_pad_hor(s_pair, s_small ? 6 : 16, 0);
    lv_obj_set_style_pad_row(s_pair, s_small ? 4 : 10, 0);
    lv_obj_set_style_radius(s_pair, s_small ? 10 : 24, 0);
    lv_obj_set_style_bg_opa(s_pair, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_pair, lv_color_hex(0x1a1530), 0);
    lv_obj_set_style_border_color(s_pair, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_pair, 2, 0);
    lv_obj_remove_flag(s_pair, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pair, LV_OBJ_FLAG_HIDDEN);
    s_pair_title = make_label(s_pair, muse_lang_montserrat(font_pick(&lv_font_montserrat_20, FONT_COMPACT)), COLOR_LIT);
    lv_label_set_text(s_pair_title, muse_lang_menu("Pairing code"));
    s_pair_code = make_label(s_pair, muse_lang_montserrat(font_pick(&lv_font_montserrat_28, &lv_font_montserrat_20)),
                             COLOR_ACCENT);
    lv_obj_set_style_text_letter_space(s_pair_code, s_small ? 2 : 6, 0);
    s_pair_hint = make_label(s_pair, muse_lang_montserrat(font_pick(&lv_font_montserrat_14, FONT_COMPACT)), COLOR_DIM);
    lv_label_set_text(s_pair_hint, muse_lang_menu(s_small ? "Enter on phone" : "Enter it on your phone"));
    /* Wraps: "bottom right button" is wider than the AIPI's card. */
    lv_obj_set_width(s_pair_hint, lv_pct(100));
    lv_label_set_long_mode(s_pair_hint, LV_LABEL_LONG_MODE_WRAP);

    /* Sleep cover: swallows the waking touch. */
    s_cover = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_cover);
    lv_obj_set_size(s_cover, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_cover, lv_color_black(), 0);
    lv_obj_add_flag(s_cover, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_cover, on_cover_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_cover, on_cover_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_cover, on_cover_event, LV_EVENT_PRESS_LOST, NULL);

    if (s_indev) {
        lv_indev_add_event_cb(s_indev, on_any_press, LV_EVENT_PRESSED, NULL);
        lv_indev_add_event_cb(s_indev, on_swipe_guess_press, LV_EVENT_PRESSED, NULL);
        lv_indev_add_event_cb(s_indev, on_swipe_guess_release, LV_EVENT_RELEASED, NULL);
    }
}

static void apply_brightness(int pct)
{
    if (pct != s_brightness) {
        muse_board->set_brightness(pct);
        s_brightness = pct;
        ESP_LOGI(TAG, "brightness %d%%", pct);   /* the panel's only writer, so the log is the whole story */
    }
}

bool muse_ui_dark(void)
{
    return s_dark;
}

/* Returns true while asleep (skip rendering). */
static bool update_sleep(void)
{
    bool asleep = muse_state_asleep();
    if (asleep && !s_dark) {
        muse_menu_close();
        apply_brightness(0);
        if (muse_board->panel_sleep) {
            muse_board->panel_sleep(true);
        }
        lv_obj_set_style_bg_opa(s_cover, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
        s_dark = true;
    } else if (!asleep && s_dark) {
        s_dark = false;
        if (muse_board->panel_sleep) {
            muse_board->panel_sleep(false);
        }
        /* Woken by a button: drop the cover now. Woken by touch: on release. */
        if (lv_obj_get_style_bg_opa(s_cover, 0) == LV_OPA_COVER) {
            lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (!s_dark) {
        int target = muse_settings_brightness();
        if (s_preview_brightness >= 0) {
            if (s_preview_brightness == target) {
                s_preview_brightness = -1;
            } else {
                target = s_preview_brightness;
            }
        }
        if (muse_state_standby()) {
            /* Standby runs at the Sleep page's standby brightness —
             * a percentage of the normal (the user's) brightness,
             * 50% by default. Hugh settled the default on the real
             * gadget (2026-11-23): at 50% standby read normal and
             * legible, while 20% read as all black — nothing to see
             * at all. The setting is read live here, so a slider move
             * applies at the next standby entry with no restart.
             * apply_brightness only writes on a change and logs every
             * write, so the bench log shows the panel value step
             * down and stay there. */
            target = target * muse_settings_standby_brightness() / 100;
            if (target < 1) {
                target = 1;   /* a slice of the dimmest setting still shows the face */
            }
        }
        apply_brightness(target);
    }
    return s_dark;
}

/* Idle's label: whether a press reaches Hatch now or waits for Wi-Fi. */
static const char *idle_name(muse_wifi_state_t wifi)
{
    static bool joined;   /* since boot: from then on, a drop is reconnecting */
    switch (wifi) {
    case MUSE_WIFI_CONNECTED:
        joined = true;
        return MODE_NAMES[MUSE_MODE_IDLE];
    case MUSE_WIFI_OFF:
        return "WI-FI OFF";
    case MUSE_WIFI_NO_NETWORK:
        return "SET UP WI-FI";
    case MUSE_WIFI_NOT_NEARBY:
        return "NO WI-FI";   /* none of the saved networks is in range */
    default:
        return joined ? "RECONNECTING" : "CONNECTING";
    }
}

/* Apply s_chrome_off_face to the screen-level chrome (see the flag's
 * comment). The Wi-Fi glyph has no other writer, so its flag follows
 * `off` directly. The arc and the dot do have owners (update_power /
 * update_status) that repaint them on the face; off the face those
 * owners never run, so the flags are set here and their "what is
 * painted" caches are reset, which makes the owners repaint — and so
 * unhide — on the first face tick back. The status ring is not
 * touched here: it stays visible on every tile. */
static void chrome_off_face_apply(bool off)
{
    if (s_wifi_icon) {
        lv_obj_set_flag(s_wifi_icon, LV_OBJ_FLAG_HIDDEN, off);
    }
    if (off) {
        if (s_batt_arc) {
            lv_obj_add_flag(s_batt_arc, LV_OBJ_FLAG_HIDDEN);
            s_shown_batt = -1;   /* update_power: -1 means "arc hidden" */
        }
        if (s_state_dot) {
            lv_obj_add_flag(s_state_dot, LV_OBJ_FLAG_HIDDEN);
            s_dot_applied = false;
        }
    }
}

static void update_chrome(float now)
{
    if (now < s_next_settings_tick) {
        return;
    }
    s_next_settings_tick = now + SETTINGS_TICK_S;

    log_face_scroll_once();
    if (s_tv) {
        /* Three tiles now: quick settings (0), face (1), settings (2). */
        lv_obj_t *active = lv_tileview_get_tile_active(s_tv);
        int page = active == s_settings ? 2 : active == s_face ? 1 : 0;
        /* Off the face, the screen belongs to the page: the chrome
         * vacates (see s_chrome_off_face / chrome_off_face_apply). */
        bool off_face = muse_board->minimal_face && page != 1;
        if (off_face != s_chrome_off_face) {
            s_chrome_off_face = off_face;
            chrome_off_face_apply(off_face);
            ESP_LOGI(TAG, "chrome: %s (tile %d)", off_face ? "hidden off-face" : "shown on face", page);
        }
        bool subpage = page == 2 && muse_settings_ui_in_subpage();
        s_swipe_enabled = page != 2 || !subpage;
        update_tileview_swipe();
        int shown = page * 2 + (subpage ? 1 : 0);
        if (shown != s_shown_page) {
            for (int i = 0; i < 3; i++) {
                if (!s_dots[i]) continue;
                lv_obj_set_style_bg_color(s_dots[i], lv_color_hex(i == page ? COLOR_ACCENT : COLOR_DOT_OFF), 0);
                lv_obj_set_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN, page == 2 && subpage);
            }
            s_shown_page = shown;
        }
        quickset_refresh();
        /* The settings pages count as on screen once the tileview has
         * scrolled past the face tile's own offset. */
        muse_settings_ui_tick(lv_obj_get_scroll_x(s_tv) > face_scroll_x());
    }

    /* Joining, the icon blinks: the compact layout has no state label. */
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    bool joining = w.state == MUSE_WIFI_CONNECTING || w.state == MUSE_WIFI_FAILED;
    const char *wifi = w.state == MUSE_WIFI_CONNECTED ||
                       (joining && (muse_board->epaper || (int)(now * 2) % 2 == 0)) ? LV_SYMBOL_WIFI : "";
    if (strcmp(wifi, lv_label_get_text(s_wifi_icon)) != 0) {
        lv_label_set_text(s_wifi_icon, wifi);
    }
    s_idle_name = idle_name(w.state);
    muse_ble_status_t b;
    muse_ble_status(&b);
    const char *ble = b.state != MUSE_BLE_OFF ? LV_SYMBOL_BLUETOOTH : "";
    if (strcmp(ble, lv_label_get_text(s_ble_icon)) != 0) {
        lv_label_set_text(s_ble_icon, ble);
        lv_obj_set_style_text_color(s_ble_icon, lv_color_hex(b.state == MUSE_BLE_CONNECTED ? COLOR_ACCENT : COLOR_DIM), 0);
    }

    /* Paired, the name has done its job (picking this one out in the Muse
     * app) and the speaker button has replies to mute. */
    muse_hatch_status_t h;
    muse_hatch_status(&h);
    bool paired = h.state != MUSE_HATCH_NOT_SET;

    /* The gadget's name, until it's paired. Emptied rather than hidden: the
     * read layout unhides it on the way out. A narrow screen gets the hex tail
     * on its own, which is the part that differs between two of them, rather
     * than a head that ends in dots before it gets there. */
    const lv_font_t *name_font = s_small ? &lv_font_unscii_8 : &lv_font_unscii_16;
    int name_cw = lv_font_get_glyph_width(name_font, 'M', ' ');
    const char *shown = paired ? "" : b.name;
#if LV_USE_SNAPSHOT
    if (!paired && s_bench_demo) shown = "MuseGadget-DEMO";
#endif
    if (name_cw > 0 && (int)strlen(shown) * name_cw > (muse_board->rim_controls ? 280 : s_w)) {
        const char *tail = strrchr(shown, '-');
        if (tail && tail[1]) {
            shown = tail + 1;
        }
    }
    if (strcmp(shown, lv_label_get_text(s_name_lbl)) != 0) {
        lv_label_set_text(s_name_lbl, shown);
    }

    /* The same card asks for the talk button when the Muse app pairs. */
    bool confirm = !b.passkey && muse_link_state() == MUSE_LINK_CONFIRM;
    if (b.passkey || confirm) {
        char code[24], hint[40];
        if (confirm) {
            if (muse_board->touch_talk || !muse_board->audio_init) {
                strlcpy(code, "Tap screen", sizeof(code));
                strlcpy(hint, "Tap to confirm pairing", sizeof(hint));
            } else {
                strlcpy(code, s_small ? "Press" : "Press button", sizeof(code));
                snprintf(hint, sizeof(hint), muse_lang_menu(s_small ? "%s button" : "Press the %s button"),
                         muse_board->talk_button);
            }
        } else {
            snprintf(code, sizeof(code), "%06lu", (unsigned long)b.passkey);
            strlcpy(hint, s_small ? "Enter on phone" : "Enter it on your phone", sizeof(hint));
        }
        const char *title = confirm ? (s_small ? "Muse app" : "Pair with Muse app") : "Pairing code";
        const char *shown = muse_lang_menu(code);
        if (strcmp(shown, lv_label_get_text(s_pair_code)) != 0) {
            lv_label_set_text(s_pair_code, shown);
            lv_label_set_text(s_pair_title, muse_lang_menu(title));
            lv_label_set_text(s_pair_hint, muse_lang_menu(hint));
        }
    }
    lv_obj_set_flag(s_pair, LV_OBJ_FLAG_HIDDEN, !b.passkey && !confirm);

    bool speaker = muse_settings_speaker_on();   /* also set from settings, the phone and serial */
    if (s_speaker && (int)speaker != s_shown_speaker) {
        show_speaker(speaker);
    }
    if (s_speaker && (paired && muse_board->audio_init) == lv_obj_has_flag(s_speaker, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_flag(s_speaker, LV_OBJ_FLAG_HIDDEN, !paired || !muse_board->audio_init);
    }
    /* Unpaired, a press only says "SET UP MUSE FIRST", so the mic goes too.
     * While a reply's layout is up it decides; that's only ever paired. A
     * microphone without a speaker (mic_init) still talks. */
    bool mic = paired && (muse_board->audio_init || muse_board->mic_init);
    if (s_mic_icon && !muse_board->rim_controls && s_answer < 0 && mic == lv_obj_has_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN, !mic);
    }
}

/* One area for the whole meter before its segments change: LVGL won't join
 * squares with gaps between them, and each area it keeps costs a walk of the
 * widget tree. The segments' own areas then fall inside this one. */
static void invalidate_meter(void)
{
    lv_area_t a, last;
    lv_obj_get_coords(s_meter[0], &a);
    lv_obj_get_coords(s_meter[METER_SEGS - 1], &last);
    a.x2 = last.x2;
    lv_obj_invalidate_area(lv_obj_get_parent(s_meter[0]), &a);
}

static void set_meter_visible(bool visible)
{
    if (s_small || visible == s_meter_visible) {
        return;
    }
    invalidate_meter();
    for (int i = 0; i < METER_SEGS; i++) {
        if (visible) {
            lv_obj_remove_flag(s_meter[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_meter[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_meter_visible = visible;
    s_shown_lit = -1;
}

static void update_power(float now)
{
    if (now < s_next_power_update) {
        return;
    }
    s_next_power_update = now + 1.0f;

    muse_power_t p = muse_state_power();
    char buf[32];
    if (p.battery_pct < 0) {
        strlcpy(buf, p.usb ? (s_small ? "USB" : muse_lang_status("USB POWER")) : "", sizeof(buf));
    } else if (s_small) {
        snprintf(buf, sizeof(buf), "%s%d%%", p.charging ? "+" : "", p.battery_pct);
    } else if (p.charging) {
        snprintf(buf, sizeof(buf), muse_lang_status("CHARGING %d%%"), p.battery_pct);
    } else {
        snprintf(buf, sizeof(buf), muse_lang_status("BATTERY %d%%"), p.battery_pct);
    }
    if (strcmp(buf, lv_label_get_text(s_power_lbl)) != 0) {
        lv_obj_set_style_text_font(s_power_lbl, ui_font_cjk(muse_lang_label_font(buf, &lv_font_unscii_8)), 0);
        lv_label_set_text(s_power_lbl, buf);
    }

    if (s_batt_arc) {
        /* The arc is the battery readout: length follows the level, green
         * while charging, red when low, near-white otherwise. On USB power
         * (no battery reading) it hides rather than inventing a level; off
         * the face tile it hides too — there it only crosses the settings
         * pages' headers (s_chrome_off_face). */
        if (p.battery_pct < 0 || s_chrome_off_face) {
            if (s_shown_batt != -1) {
                s_shown_batt = -1;
                lv_obj_add_flag(s_batt_arc, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            lv_obj_remove_flag(s_batt_arc, LV_OBJ_FLAG_HIDDEN);
            int key = p.battery_pct * 2 + (p.charging ? 1 : 0);
            if (key != s_shown_batt) {
                s_shown_batt = key;
                lv_arc_set_value(s_batt_arc, p.battery_pct);
                uint32_t color = p.charging ? 0x30d158 : (p.battery_pct <= 20 ? 0xff453a : 0xf2f2f7);
                lv_obj_set_style_arc_color(s_batt_arc, lv_color_hex(color), LV_PART_INDICATOR);
            }
        }
    }
}

#if CONFIG_MUSE_SMALL_FULL_REPLY
/* While Muse thinks or answers, the caption takes the screen and Muse steps
 * aside; otherwise it's the usual two-line band over the bottom of the face. */
static void set_full_reply(bool on)
{
    if (on == s_full_reply) {
        return;
    }
    s_full_reply = on;
    lv_obj_set_flag(s_canvas, LV_OBJ_FLAG_HIDDEN, on);
    if (on) {
        lv_obj_set_size(s_caption_lbl, s_w, s_full_reply_h);
        lv_obj_set_style_pad_hor(s_caption_lbl, 3, 0);
        lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_COVER, 0);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_align(s_caption_lbl, LV_ALIGN_TOP_MID, 0, FULL_REPLY_TOP);
        set_full_font();
    } else {
        lv_obj_set_size(s_caption_lbl, SMALL_BAND_W, caption_band_h());
        lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_70, 0);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(s_caption_lbl, LV_ALIGN_BOTTOM_MID, 0, SMALL_BAND_Y);
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
        set_caption_font(lv_label_get_text(s_caption_lbl));   /* the band's font, padding, height and long mode */
#else
        lv_obj_set_style_text_font(s_caption_lbl, &lv_font_unscii_8, 0);
        lv_obj_set_style_pad_hor(s_caption_lbl, 0, 0);
#endif
    }
}
#endif

/* The mode accents the ring and the label wear. They were the
 * pixel renderer's scheme colours; the colours stay, the renderer
 * is gone (frame library only, Hugh 2026-11-23). */
static uint32_t mode_accent(muse_mode_t mode)
{
    static const uint32_t ACCENTS[MUSE_MODE_COUNT] = {
        [MUSE_MODE_BOOT] = 0xa9c0ff,      [MUSE_MODE_IDLE] = 0xa77dff,
        [MUSE_MODE_LISTENING] = 0x5cb8ff, [MUSE_MODE_THINKING] = 0xe07bff,
        [MUSE_MODE_SPEAKING] = 0x6ff0bf,  [MUSE_MODE_ERROR] = 0xff5c5c,
        [MUSE_MODE_OFF] = 0x7c72d0,
    };
    return ACCENTS[mode < MUSE_MODE_COUNT ? mode : MUSE_MODE_IDLE];
}

#define WORKING_ACCENT 0xffb54d   /* the working pose's warm scheme */

static void update_status(muse_mode_t mode, float now)
{
    uint32_t accent = mode_accent(mode);
    const char *name = mode == MUSE_MODE_IDLE ? s_idle_name
                       : MODE_NAMES[mode < MUSE_MODE_COUNT ? mode : MUSE_MODE_IDLE];
    if (mode == MUSE_MODE_THINKING && muse_voice_call_view() == MUSE_VOICE_VIEW_WORKING) {
        name = "WORKING";
        accent = WORKING_ACCENT;   /* the ring and label match the working face */
    }
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE
    const char *call_name = muse_voice_call_label();
    const char *hint = muse_voice_call_hint();
    if (call_name) name = call_name;
    if (s_talk_hint_lbl) {
        /* Hidden over the settings rows, as the rim icons are, and once the
         * call is ending (an empty hint). */
        bool show = hint && hint[0] && !(s_tv && lv_tileview_get_tile_active(s_tv) == s_settings);
        lv_obj_set_flag(s_talk_hint_lbl, LV_OBJ_FLAG_HIDDEN, !show);
        lv_obj_set_flag(s_end_hint_lbl, LV_OBJ_FLAG_HIDDEN, !show);
        if (show && strcmp(lv_label_get_text(s_talk_hint_lbl), hint)) {
            lv_label_set_text(s_talk_hint_lbl, hint);
        }
    }
#endif

    if (name != s_shown_name) {
        const char *shown = muse_lang_status(name);
        lv_obj_set_style_text_font(s_state_lbl,
                                   ui_font_cjk(muse_lang_label_font(shown, s_small ? &lv_font_unscii_8 : &lv_font_unscii_16)), 0);
        lv_label_set_text(s_state_lbl, shown);
        s_shown_name = name;
    }
    if ((int)mode != s_shown_state || accent != s_shown_status_accent) {
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(accent), 0);
        if (s_ring) {
            lv_obj_set_style_arc_color(s_ring, lv_color_hex(accent), LV_PART_INDICATOR);
        } else {
            lv_obj_set_style_bg_color(s_bar, lv_color_hex(accent), 0);
        }
        set_mic_color(mode == MUSE_MODE_LISTENING ? accent : COLOR_DIM);   /* legacy face icon */
        s_shown_state = (int)mode;
        s_shown_status_accent = accent;
        s_shown_lit = -1;
    }

    if (s_state_dot) {
        /* The dot replaces the state text on minimal-face boards: green
         * when idle on a joined network (s_idle_name is READY only then),
         * the mode's own accent colour otherwise; hidden while off. */
        uint32_t dot = (mode == MUSE_MODE_IDLE && strcmp(s_idle_name, "READY") == 0) ? 0x30d158 : accent;
        bool show = mode != MUSE_MODE_OFF;
        if (dot != s_shown_dot) {
            s_shown_dot = dot;
            lv_obj_set_style_bg_color(s_state_dot, lv_color_hex(dot), 0);
        }
        if (show != s_dot_shown) {
            s_dot_shown = show;
        }
        bool applied = s_dot_shown && !s_chrome_off_face;
        if (applied != s_dot_applied) {
            s_dot_applied = applied;
            lv_obj_set_flag(s_state_dot, LV_OBJ_FLAG_HIDDEN, !applied);
        }
    }

    /* Ring: phase progress while listening/speaking, a spinner while thinking. */
    int ring = 0;
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        ring = (int)(muse_state_progress() * RING_RANGE);
    } else if (mode == MUSE_MODE_THINKING) {
        ring = RING_RANGE / 6;
    }
    if (s_ring && mode == MUSE_MODE_THINKING) {
        /* Move the indicator rather than rotate the arc: a rotation redraws
         * the whole ring, and with it the whole screen. */
        int start = (int)(now * 300.0f) % 360;
        lv_arc_set_angles(s_ring, start, start + ring * 360 / RING_RANGE);
        s_ring_value = -1;
    } else if (s_ring) {
        if (s_ring_value < 0) {
            lv_arc_set_bg_start_angle(s_ring, 0);   /* unchanged, but puts the value's angles back */
        }
        if (ring != s_ring_value) {
            lv_arc_set_value(s_ring, ring);
            s_ring_value = ring;
        }
    } else {
        /* Bar along the bottom edge; a sliding segment while thinking. */
        int x = mode == MUSE_MODE_THINKING ? (int)(now * s_w) % s_w : 0;
        int w = ring * s_w / RING_RANGE;
        if (ring != s_ring_value || x) {
            lv_obj_set_width(s_bar, w);
            lv_obj_align(s_bar, LV_ALIGN_BOTTOM_LEFT, x, 0);
            s_ring_value = ring;
        }
    }

    /* The mic's meter; a reply's page has the room while answering. */
    bool meter = mode == MUSE_MODE_LISTENING;
    set_meter_visible(meter);
    if (meter && !s_small) {
        int lit = (int)lroundf(s_level * METER_SEGS);
        if (lit != s_shown_lit || accent != s_shown_accent) {
            invalidate_meter();
            for (int i = 0; i < METER_SEGS; i++) {
                /* Outer segments light last, like a centred VU. */
                int rank = abs(2 * i - (METER_SEGS - 1)) / 2;
                bool on = rank < (lit + 1) / 2;
                lv_obj_set_style_bg_color(s_meter[i], lv_color_hex(on ? accent : COLOR_METER_OFF), 0);
            }
            s_shown_lit = lit;
            s_shown_accent = accent;
        }
    }

    static char caption[MUSE_CAPTION_MAX];
    bool fresh = muse_state_caption(caption, sizeof(caption), &s_caption_version);
    const char *shown = caption;
    int answer = -1;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    /* The review page has its own buffer, so the live caption is still there to
     * go back to when review ends, including any that arrived meanwhile. */
    static char review[MUSE_CAPTION_MAX];
    static muse_review_view_t view;
    bool reviewing = muse_review_active();
#endif
    if (s_reply_lbl) {
        /* The speaker picks the layout, even mid-reply: the voice task pages to fit. */
        int layout = muse_board->audio_init && muse_settings_speaker_on() ? ANSWER_HEARD : ANSWER_READ;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        if (reviewing) layout = ANSWER_READ;
#endif
        if (layout != s_page_for) {
            s_page_for = layout;
            muse_chat_set_caption_px(s_answers[layout].w, reply_glyph_px);
            muse_state_set_page(MUSE_CAPTION_MAX * 2 / 3 / s_answers[layout].lines - 1,
                                s_answers[layout].lines);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
            view.stale = true;   /* a page wrapped for the old layout is wrapped again */
#endif
        }
        if (mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING) {
            answer = layout;
        }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        bool review_changed;
        reviewing = muse_review_frame(&view, review, sizeof(review), &review_changed);
        if (reviewing) {
            answer = ANSWER_READ;
            shown = review;
        }
        if (review_changed) {
            fresh = true;
            if (reviewing) {
                char position[24];
                snprintf(position, sizeof(position), "%d / %d", view.page, view.pages);
                lv_label_set_text(s_review_position, position);
            }
            lv_obj_set_flag(s_review_position, LV_OBJ_FLAG_HIDDEN, !reviewing);
        }
#endif
    }
    if (answer != s_answer) {
        set_answer(answer);
        fresh = true;   /* the caption moves between labels */
    }
    if (fresh && s_dialog) {
        /* Feed the manual-paging history; while a drag holds a page,
         * the held page is what renders — the new page only appends
         * (see on_dialog_press). */
        dialog_pages_note(caption);
        if (s_page_view >= 0 && s_page_view < s_page_count) {
            shown = s_page_hist[s_page_view];
        }
    }
    if (fresh) {
        lv_obj_t *lbl = answer >= 0 ? s_reply_lbl : s_caption_lbl;
        if (answer >= 0) lv_obj_set_style_text_font(lbl, s_answers[answer].font, 0);
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
        if (s_long) {
            lv_obj_set_style_text_font(s_caption_lbl, long_caption_font(shown), 0);
        } else if (s_small) {
            set_caption_font(shown);
        }
        if (!s_small || lbl != s_caption_lbl) {
            lv_obj_set_style_text_font(lbl, caption_font_for(shown), 0);
        }
#endif
        if (!s_dialog && answer == ANSWER_READ && muse_voice_in_call()) {
            shown = live_caption_tail(shown, &s_answers[answer]);
        }
        lv_label_set_text(lbl, shown);
        if (!s_dialog && answer == ANSWER_READ) {
            const answer_layout_t *l = &s_answers[answer];
            lv_point_t size;
            const lv_font_t *font = lv_obj_get_style_text_font(lbl, 0);
            lv_text_get_size(&size, shown, font, 0, CAPTION_LINE_SPACE,
                             l->w / l->scale, LV_TEXT_FLAG_NONE);
            int height = size.y < l->h / l->scale ? size.y : l->h / l->scale;
            if (height < 1) height = 1;
            lv_obj_set_height(lbl, height);
            lv_obj_set_style_transform_pivot_y(lbl, height / 2, 0);
            lv_obj_align(lbl, LV_ALIGN_CENTER, 0, l->top + l->h / 2);
        }
#if CONFIG_MUSE_SMALL_FULL_REPLY
        if (s_full_reply) {
            set_full_font();
        }
#endif
        if (s_long && s_muse_up != (shown[0] != '\0')) {
            s_muse_up = shown[0] != '\0';
            move_muse(s_canvas_px, s_muse_up ? LONG_MUSE_TOP + s_canvas_px / 2 - s_h / 2 : s_big_y);
        }
        lv_obj_set_flag(lbl, LV_OBJ_FLAG_HIDDEN, !shown[0]);
        if (s_reply_lbl) {
            lv_obj_add_flag(answer >= 0 ? s_caption_lbl : s_reply_lbl, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_dialog) {
            /* The dialog band lives and dies with the text it
             * carries: the caption while listening, the reply body
             * while an answer layout is up (on this board the layouts
             * are the box's own page — see build_answer). Visible
             * while the showing label has text, gone with it. */
            lv_obj_set_flag(s_dialog, LV_OBJ_FLAG_HIDDEN, !shown[0]);
            /* A page change belongs to the speaker. Restart here rather than
             * advancing pages ourselves; live caption edits restart too. */
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_width(lbl, DIALOG_W - 2 * DIALOG_INSET);
            lv_point_t size;
            lv_text_get_size(&size, shown, lv_obj_get_style_text_font(lbl, 0),
                             0, CAPTION_LINE_SPACE, DIALOG_W - 2 * DIALOG_INSET,
                             LV_TEXT_FLAG_NONE);
            lv_obj_set_height(lbl, size.y > 0 ? size.y : 1);
            lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 0);
            s_dialog_since = lv_tick_get();
        }
#if CONFIG_MUSE_SMALL_FULL_REPLY
        s_caption_shown = shown[0] != '\0';
#endif
    }
#if CONFIG_MUSE_SMALL_FULL_REPLY
    if (s_small && !s_long) {
        apply_text_size();
        set_full_reply(s_caption_shown && (mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING));
    }
#endif
    if (s_dialog && !lv_obj_has_flag(s_dialog, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_t *lbl = answer >= 0 ? s_reply_lbl : s_caption_lbl;
        uint32_t elapsed = lv_tick_get() - s_dialog_since;
        int overflow = lv_obj_get_height(lbl) - lv_obj_get_height(s_dialog_text);
        uint32_t offset = elapsed > DIALOG_HOLD_MS
                        ? (elapsed - DIALOG_HOLD_MS) / DIALOG_STEP_MS : 0;
        if (overflow < 0) overflow = 0;
        if (offset > (uint32_t)overflow) offset = overflow;
        if (s_dialog_manual >= 0) {
            /* The user's drag holds the text (on_dialog_press):
             * keep their place instead of the timed scroll. */
            offset = s_dialog_manual < overflow
                   ? (uint32_t)s_dialog_manual : (uint32_t)overflow;
        }
        if (s_page_view >= 0) {
            offset = 0;   /* a held page is exactly one page: no scroll */
        }
        lv_obj_set_y(lbl, -(int)offset);   /* stop at the last view until text changes */
    } else if (s_dialog) {
        s_dialog_manual = -1;   /* band gone: the next text auto-scrolls again */
        s_page_view = -1;       /* and the page hold ends with the showing */
        s_page_count = 0;
        dialog_page_indicator();
    }
    /* Entering meeting mode lands back on the face (Hugh's flow,
     * 2026-11-22): whichever path set the mode — quick tile, the
     * settings page, the console — the ASK prompt lives on the
     * face's dialog band. */
    static int s_gmode_seen = -1;
    int gmode_now = muse_settings_gadget_mode();
    if (gmode_now != s_gmode_seen) {
        if (gmode_now == MUSE_GADGET_MODE_MEETING && s_tv && s_face) {
            lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);
        }
        s_gmode_seen = gmode_now;
    }
    meeting_band_update(caption);
    update_power(now);
}

static volatile bool s_snapshot;
#if LV_USE_SNAPSHOT
static volatile int s_bench_page = -1;
void muse_ui_bench_page(bool settings)
{
    s_bench_page = settings ? 1 : 0;   /* applied in the LVGL task */
}
void muse_ui_bench_band(void)
{
    s_bench_band = true;   /* serviced in the LVGL task */
}
void muse_ui_bench_page_probe(void)
{
    s_bench_page_probe = true;   /* serviced in the LVGL task */
}
#endif

/* Streams the screen over the USB cable as base64 RGB565 (bench testing; needs
 * LV_USE_SNAPSHOT, which devices/sdkconfig.muse-bench turns on). */
static void send_snapshot(void)
{
#if LV_USE_SNAPSHOT
    lv_draw_buf_t *buf = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    if (!buf) {
        return;
    }
    enum { RAW = 144 };   /* lines must fit the driver's 256-byte TX ring */
    char hdr[48];
    int n = snprintf(hdr, sizeof(hdr), "\nSNAP BEGIN %d %d %d\n", (int)buf->header.w, (int)buf->header.h, RAW);
    if (!muse_console_write(hdr, n)) {
        goto done;
    }
    static unsigned char b64[4 * RAW / 3 + 4];
    for (uint32_t y = 0; y < buf->header.h; y++) {
        const unsigned char *p = buf->data + y * buf->header.stride;
        size_t left = buf->header.w * 2;
        while (left) {
            size_t chunk = left > RAW ? RAW : left, olen;
            mbedtls_base64_encode(b64, sizeof(b64), &olen, p, chunk);
            b64[olen++] = '\n';
            if (!muse_console_write(b64, olen)) {
                goto done;
            }
            p += chunk;
            left -= chunk;
        }
    }
    muse_console_write("SNAP END\n", 9);
done:
    lv_draw_buf_destroy(buf);
#else
    muse_console_write("\nSNAP OFF\n", 10);   /* so snap.py can say why */
#endif
}

void muse_ui_request_snapshot(void)
{
    s_snapshot = true;
}

/* The one-shot boot hint (minimal face): show it the first time the
 * face reaches idle after a boot, and take it away after a few seconds
 * or as soon as anything else wants the screen — a state change, a
 * swipe to settings. Once retired it never comes back this boot. */
static void boot_hint_tick(muse_mode_t mode, float now)
{
    if (!s_boot_hint || s_boot_hint_stage == 2) return;
    bool face_up = !s_tv || lv_obj_get_scroll_x(s_tv) == face_scroll_x();
    /* Pairing comes first: while the pairing card is up the hint would
     * share the screen with it, and on an unpaired gadget the top key
     * only answers "set up Muse first" — the hint waits, still armed,
     * until the gadget is paired and the card is gone. update_chrome()
     * ran earlier this frame, so both reads are fresh. */
    muse_hatch_status_t h;
    muse_hatch_status(&h);
    bool pairing_up = s_pair && !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN);
    bool ready = h.state != MUSE_HATCH_NOT_SET && !pairing_up;
    if (s_boot_hint_stage == 0) {
        if (mode == MUSE_MODE_IDLE && face_up && ready) {
            lv_obj_remove_flag(s_boot_hint, LV_OBJ_FLAG_HIDDEN);
            s_boot_hint_until = now + 3.0f;
            s_boot_hint_stage = 1;
        }
        return;
    }
    if (mode != MUSE_MODE_IDLE || !face_up || !ready || now >= s_boot_hint_until) {
        lv_obj_add_flag(s_boot_hint, LV_OBJ_FLAG_HIDDEN);
        s_boot_hint_stage = 2;
    }
}

/* Charging-and-upright standby (Hugh, 2026-11-22): the input task
 * publishes muse_state_standby() when the idle timeout arrives on a
 * plugged-in, upright gadget. The frame player then plays the
 * Zzz sequence (the resolver's V_STANDBY: frames/standby — the
 * lying-down sleeping picture Hugh picked, only the Z's moving)
 * and update_sleep holds
 * the brightness at the standby percentage of normal. Entry hides the band and
 * the chrome — through chrome_off_face_apply, whose cache resets
 * make the arc and the dot repaint themselves on exit — and snaps
 * the tileview to the face if a settings tile was up; exit returns
 * to the tile entry took over from (Hugh, 2026-11-24). The status
 * ring stays: it is the screen's frame, on standby just as on every
 * tile. Returns true while standby owns the tick. */
static bool s_standby_shown;
/* The tile that was up when standby engaged (Hugh, 2026-11-24):
 * entry snaps to the face, but leaving standby returns to the page
 * the user was on — settings, quick tile — instead of stranding
 * them on the face. Remembered here, at the snap, for every entry
 * path (natural, forced preview, wake-into-standby: all of them
 * publish through muse_state_standby). */
static lv_obj_t *s_standby_prev_tile;

static bool standby_face_tick(muse_mode_t mode, float mode_t, float now)
{
    (void)mode;
    (void)mode_t;
    (void)now;
    bool on = muse_state_standby();
    if (on && !s_standby_shown) {
        s_standby_shown = true;
        s_standby_prev_tile = s_tv ? lv_tileview_get_tile_active(s_tv) : NULL;
        if (s_tv && lv_obj_get_scroll_x(s_tv) != face_scroll_x()) {
            muse_ui_show_face();
        }
        chrome_off_face_apply(true);
        if (s_dialog) {
            lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_HIDDEN);
        }
        ESP_LOGI(TAG, "standby face: Zzz sequence, standby brightness %d%%",
                 muse_settings_standby_brightness());
    }
    if (!s_standby_shown) {
        return false;
    }
    if (!on) {
        s_standby_shown = false;
        if (s_tv && s_standby_prev_tile && s_standby_prev_tile != s_face
            && lv_tileview_get_tile_active(s_tv) == s_face) {
            /* Back to the page standby took over from. Only when the
             * face is still up: if something else moved the tileview
             * meanwhile (a flow that names its own tile), its choice
             * stands. */
            lv_tileview_set_tile(s_tv, s_standby_prev_tile, LV_ANIM_OFF);
            ESP_LOGI(TAG, "standby exit: back to the page it took over from");
        }
        s_standby_prev_tile = NULL;
        if (s_wifi_icon) {
            lv_obj_remove_flag(s_wifi_icon, LV_OBJ_FLAG_HIDDEN);
        }
        /* The arc and the dot repaint themselves (their caches were
         * reset on entry); the band belongs to the dialog tick. */
        return false;
    }
    return true;
}

static void frame_tick(lv_timer_t *timer)
{
#if LV_USE_SNAPSHOT
    if (s_bench_page >= 0) {
        bool settings = s_bench_page != 0;
        s_bench_page = -1;
        if (s_tv) lv_tileview_set_tile(s_tv, settings ? s_settings : s_face, LV_ANIM_OFF);
    }
#endif
    update_control_hints(muse_state_mode(NULL));
    if (s_snapshot) {
        s_snapshot = false;
        send_snapshot();
    }
    (void)timer;
    image_sync();
    /* The swipe guesser's move feed: indev callbacks never see
     * PRESSING, so the axis lock is observed here, once a frame,
     * while the finger is down. A release the callback missed (an
     * indev reset mid-press) must not strand the gate shut. */
    if (s_swipe_guess.down && s_indev) {
        if (lv_indev_get_state(s_indev) == LV_INDEV_STATE_PRESSED) {
            lv_point_t p;
            lv_indev_get_point(s_indev, &p);
            if (muse_gesture_move(&s_swipe_guess, p.x, p.y) == MUSE_AXIS_HOR) {
                update_tileview_swipe();
            }
        } else {
            muse_gesture_release(&s_swipe_guess);
            update_tileview_swipe();
        }
    }
    /* The settings sub-pages' drag-follow back swipe rides the
     * same per-frame indev feed. */
    muse_settings_ui_back_drag_tick();
#if LV_USE_SNAPSHOT
    /* Bench probes, serviced here at the top of the frame: the
     * menu and the standby face both end frame_tick before
     * update_status runs, and a probe that only answers on the
     * bare face starves exactly when a bench run pokes the gadget
     * (a poke opens the menu) or asks mid-standby (1123m diag:
     * every >ui.page read timed out behind the menu). */
    if (s_bench_band) {
        /* Bench probe (1123i): the band's real state, printed from
         * the LVGL task that owns the objects. */
        s_bench_band = false;
        printf("@band meet %d, dialog %s, caption \"%s\"\n",
               muse_state_meeting_ui(),
               (s_dialog && lv_obj_has_flag(s_dialog, LV_OBJ_FLAG_HIDDEN)) ? "hidden" : "shown",
               s_caption_lbl ? lv_label_get_text(s_caption_lbl) : "");
        fflush(stdout);
    }
    if (s_bench_page_probe) {
        /* Bench probe (1123m): which tile is up, printed from the
         * LVGL task that owns the objects. */
        s_bench_page_probe = false;
        lv_obj_t *active = s_tv ? lv_tileview_get_tile_active(s_tv) : NULL;
        printf("@page tile %s, sub %d\n",
               active == s_settings ? "settings" : active == s_face ? "face"
               : active == s_quick_tile ? "quick" : "none",
               muse_settings_ui_in_subpage() ? 1 : 0);
        fflush(stdout);
    }
#endif
    float mode_t;
    muse_mode_t mode = muse_state_mode(&mode_t);
    float now = (float)esp_timer_get_time() / 1e6f;

    if (mode != s_last_mode) {
        if (muse_voice_in_call()) s_level = 0;   /* do not smooth speaker energy into the mic meter */
        if (mode == MUSE_MODE_LISTENING) {
            image_hide_locked();
            muse_ui_show_face();
            if (s_last_mode == MUSE_MODE_IDLE) {
                /* The talk key was just pressed from standby: give
                 * the same instant squash a face tap gets, so the
                 * press is answered within a frame tick instead of
                 * when the listening face has loaded. */
                muse_frames_squash();
            }
        }
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
        s_note_listening = mode == MUSE_MODE_LISTENING;
        update_tileview_swipe();
#endif
        s_last_mode = mode;
    }
    if (update_sleep()) {
        return;
    }
    if (standby_face_tick(mode, mode_t, now)) {
        return;   /* the standby face covers everything */
    }
#if CONFIG_MUSE_VIDEO
    if (muse_video_tick()) {
        muse_menu_close();
        return;   /* video covers everything */
    }
#endif
    update_chrome(now);
    boot_hint_tick(mode, now);
    if (muse_menu_tick(now)) {
        image_hide_locked();
        return;   /* the menu covers the face */
    }
    if (s_image_dsc.data) {
        return;   /* the image covers the face */
    }
    if (s_tv && lv_obj_get_scroll_x(s_tv) != face_scroll_x()) {
        /* Off screen, or sliding between tiles: hold still so the
         * slide gets the whole frame time. */
        return;
    }

    /* Fast attack, slow release keeps the meter lively but readable. */
    float level = muse_state_level();
    /* The voice task can switch sources after this frame read its mode. */
    if (muse_voice_in_call() &&
        ((mode == MUSE_MODE_LISTENING) != (muse_voice_call_view() == MUSE_VOICE_VIEW_LISTENING))) level = 0;
    s_level += (level - s_level) * (level > s_level ? 0.6f : 0.2f);

    update_status(mode, now);
}

esp_err_t muse_ui_start(void)
{
    s_w = muse_board->width;
    s_h = muse_board->height;
    /* The full layout assumes room for the 466 px board's header and bottom
     * captions. Short landscape panels (BOX-3, and 480x320, where the full
     * layout's status line would sit above the screen) need the compact
     * layout too, as does anything narrower than its fixed 256 px captions. */
    bool short_landscape = s_w > s_h && s_h <= 320;
    s_small = s_h < 200 || s_w < 200 || short_landscape || s_w < 300;
    s_tall = s_small && s_h >= s_w + 64;
    s_long = s_tall && s_h >= 3 * s_w;
    /* Small screens keep room for the status line and button icons. A narrow
     * one is as wide as Muse gets, in whole pixels. */
    s_canvas_px = s_small ? s_h * 3 / 4 : MUSE_FACE_GRID * 5;
    if (short_landscape) {
        /* Leave the header's first 40 rows and bottom captions clear. */
        s_canvas_px = s_h * 2 / 3;
    }
    if (muse_board->avatar_px > 0) {
        s_canvas_px = muse_board->avatar_px;
    }
    if (s_canvas_px > s_w) {
        s_canvas_px = s_w / MUSE_FACE_GRID * MUSE_FACE_GRID;
    }
    s_dy = (s_h - 466) / 2;
    if (!s_small && muse_board->round && s_dy < 0) {
        /* A shorter screen moves the labels out towards its edges, but a
         * smaller circle's edges curve away from them. Keep them where they
         * are and shrink Muse to whole pixels that fit between them. */
        s_canvas_px = (MUSE_FACE_GRID * 5 + 2 * s_dy) / MUSE_FACE_GRID * MUSE_FACE_GRID;
        s_dy = 0;
    }

    lv_display_t *disp = muse_board->display_start(&s_indev);
    if (!disp) {
        ESP_LOGE(TAG, "display init failed");
        return ESP_FAIL;
    }

    s_image_mutex = xSemaphoreCreateMutex();
    muse_board->display_lock(-1);
    build_screen();
    if (s_settings) {
        muse_settings_ui_build(s_settings);
    } else {
        muse_menu_build(lv_screen_active(), s_w, s_h);
    }
    build_overlays();
    lv_timer_create(frame_tick, muse_board->frame_ms, NULL);
    s_ready = true;
    muse_board->display_unlock();

    ESP_LOGI(TAG, "UI up: %dx%d, %d px Muse, %d ms frames", s_w, s_h, s_canvas_px, muse_board->frame_ms);
    return ESP_OK;
}

void muse_ui_show_face(void)
{
    if (!s_tv) {
        return;
    }
    s_swipe_enabled = true;
    update_tileview_swipe();   /* still locked while the screen mic is held */
    lv_tileview_set_tile(s_tv, s_face, muse_board->epaper ? LV_ANIM_OFF : LV_ANIM_ON);
}

void muse_ui_set_swipe_enabled(bool enabled)
{
    if (!s_tv) {
        return;
    }
    s_swipe_enabled = enabled;
    update_tileview_swipe();
    s_shown_page = -1;
    s_next_settings_tick = 0;
}

void muse_ui_preview_brightness(int pct)
{
    s_preview_brightness = pct;
    apply_brightness(pct);
}

bool muse_ui_image_size(int *w, int *h)
{
    if (!s_ready || !heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) {
        return false;
    }
    *w = s_w;
    *h = s_h;
    return true;
}

int muse_ui_image_bits(void)
{
    return muse_board->epaper ? 2 : 16;
}

/* Floyd-Steinberg to four grays, in place: each pixel becomes black, 85, 170
 * or white, so a panel that rounds every pixel to its nearest gray (the
 * Sticky's) shows shading instead of bands. err holds 2 * (w + 2) values. */
static void dither_gray4_565(uint16_t *px, int w, int h, int16_t *err)
{
    static const uint16_t grays[4] = { 0x0000, 0x52AA, 0xAD55, 0xFFFF };
    int16_t *cur = err, *next = err + w + 2;
    memset(err, 0, 2 * (size_t)(w + 2) * sizeof(*err));
    for (int y = 0; y < h; y++) {
        memset(next, 0, (size_t)(w + 2) * sizeof(*next));
        for (int x = 0; x < w; x++) {
            uint16_t p = px[(size_t)y * w + x];
            int r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
            int v = ((77 * (r * 255 / 31) + 150 * (g * 255 / 63) + 29 * (b * 255 / 31)) >> 8) + cur[x + 1];
            int level = (v * 3 + 127) / 255;
            level = level < 0 ? 0 : level > 3 ? 3 : level;
            int e = v - level * 85;
            cur[x + 2] += (int16_t)(e * 7 / 16);
            next[x] += (int16_t)(e * 3 / 16);
            next[x + 1] += (int16_t)(e * 5 / 16);
            next[x + 2] += (int16_t)(e / 16);
            px[(size_t)y * w + x] = grays[level];
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
}

void muse_ui_image_done(void)
{
    if (!s_ready || muse_ui_image_bits() != 2) {
        return;   /* a colour panel shows each rectangle as it comes */
    }
    int16_t *err = malloc(2 * (size_t)(s_w + 2) * sizeof(int16_t));
    if (!err) {
        return;   /* shown undithered: banded, but whole */
    }
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_image_buf) {
        dither_gray4_565(s_image_buf, s_w, s_h, err);
        s_image_area = (lv_area_t){ 0, 0, s_w - 1, s_h - 1 };
        s_image_dirty = true;
    }
    xSemaphoreGive(s_image_mutex);
    free(err);
}

bool muse_ui_image_draw(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (!s_ready || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > s_w || y + h > s_h) {
        return false;
    }
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (!s_image_buf) {
        /* The first rectangle of an image: a black screen to draw onto. */
        s_image_buf = heap_caps_calloc((size_t)s_w * s_h, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (!s_image_buf) {
            xSemaphoreGive(s_image_mutex);
            return false;
        }
        /* Now, not when it's shown: asleep, the display may be paused (muse_input.c). */
        muse_state_set_asleep(false);
    }
    const uint8_t *src = (const uint8_t *)pixels;
    for (int row = 0; row < h; row++) {
        uint16_t *dst = s_image_buf + (size_t)(y + row) * s_w + x;
        for (int i = 0; i < w; i++, src += 2) {
            dst[i] = (uint16_t)(src[0] << 8 | src[1]);
        }
    }
    lv_area_t *a = &s_image_area;
    if (!s_image_dirty) {
        *a = (lv_area_t){ x, y, x + w - 1, y + h - 1 };
        s_image_dirty = true;
    } else {
        a->x1 = LV_MIN(a->x1, x);
        a->y1 = LV_MIN(a->y1, y);
        a->x2 = LV_MAX(a->x2, x + w - 1);
        a->y2 = LV_MAX(a->y2, y + h - 1);
    }
    xSemaphoreGive(s_image_mutex);
    return true;
}

void muse_ui_image_hide(void)
{
    if (!s_ready) {
        return;
    }
    muse_board->display_lock(-1);
    image_hide_locked();
#if CONFIG_MUSE_WATCHER_CAMERA
    if (s_camera_hint) lv_obj_add_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
#endif
    muse_board->display_unlock();
}

#if CONFIG_MUSE_WATCHER_CAMERA
void muse_ui_camera_hint(bool visible)
{
    if (!s_ready || !s_camera_hint) return;
    muse_board->display_lock(-1);
    if (visible) lv_obj_remove_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
    muse_board->display_unlock();
}
#endif
