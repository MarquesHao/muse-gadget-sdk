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
#include <assert.h>
#include <math.h>
#include "muse_voice.h"
#include "muse_state.h"   /* muse_mode_t used to arrive via muse_pixel.h */

typedef void lv_timer_t;
static bool s_snapshot;
static float s_level;
static muse_mode_t s_last_mode=MUSE_MODE_COUNT, mode;
static const struct { bool epaper; } board = { false }, *muse_board = &board;
static muse_voice_view_t view;
static float source_level;
static struct { void *data; } s_image_dsc;
static void *s_tv;
static void send_snapshot(void) {}
static void image_sync(void) {}
static void image_hide_locked(void) {}
static void muse_ui_show_face(void) {}
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
static bool s_note_listening;
#endif
static void update_tileview_swipe(void) {}
static bool update_sleep(void) { return false; }
/* The standby face never owns a frame on this bench (no plugged-in,
 * upright gadget here); the real one is muse_ui.c's own. */
static bool standby_face_tick(muse_mode_t m, float mt, float now) { (void)m; (void)mt; (void)now; return false; }
static void update_chrome(float now) { (void)now; }
static void quick_tick(void) {}
static void quick_hide(void) {}
/* The settings back swipe's drag-follow (1123m) polls touch on the
 * real frame tick; no touch indev exists on this bench. */
static void muse_settings_ui_back_drag_tick(void) {}
static void boot_hint_tick(muse_mode_t m, float now) { (void)m; (void)now; }
static bool muse_menu_tick(float now) { (void)now; return false; }
static int lv_obj_get_scroll_x(void *obj) { (void)obj; return 0; }
/* The harness's screen sits settled on the face tile, whose scroll
 * offset here is 0 -- the same 0 lv_obj_get_scroll_x reports. */
static int face_scroll_x(void) { return 0; }
static void update_status(muse_mode_t m,float now) { (void)now; assert(m==mode); }
static void update_control_hints(muse_mode_t m) { assert(m==mode); }   /* StopWatch rim icons */
int64_t esp_timer_get_time(void) { return 1000000; }
muse_mode_t muse_state_mode(float *t) { if (t) *t=0; return mode; }
float muse_state_level(void) { return source_level; }
float muse_state_happiness(void) { return 0; }
bool muse_state_recording(void) { return false; }
float muse_state_idle_secs(void) { return 0; }
bool muse_voice_in_call(void) { return true; }
muse_voice_view_t muse_voice_call_view(void) { return view; }
void muse_frames_squash(void) {}   /* feel round: press feedback is a no-op on the host */

/* Swipe intent gate (1122i): frame_tick polls the shared guesser. The
 * host has no touch indev, so the poll stays inert here (s_indev NULL);
 * the classifier itself runs for real in tests/test_muse_gesture.py. */
#include "muse_gesture.h"
typedef struct { int x, y; } lv_point_t;
typedef struct { lv_point_t point; int state; } lv_indev_data_t;
#define LV_INDEV_STATE_RELEASED 0
#define LV_INDEV_STATE_PRESSED 1
static lv_indev_t *s_indev;
static muse_gesture_t s_swipe_guess;
static int lv_indev_get_state(lv_indev_t *indev) { (void)indev; return LV_INDEV_STATE_RELEASED; }
static void lv_indev_get_point(lv_indev_t *indev, lv_point_t *point) { (void)indev; point->x = 0; point->y = 0; }
muse_axis_t muse_gesture_move(muse_gesture_t *g, int x, int y) { (void)g; (void)x; (void)y; return MUSE_AXIS_NONE; }
void muse_gesture_release(muse_gesture_t *g) { (void)g; }
static void swipe_indev_cb(lv_indev_t *indev, lv_indev_data_t *data) { (void)indev; (void)data; }

/* The test runner copies the complete production frame_tick function here. */
#include "muse_ptt_frame.inc"

int main(int argc,char **argv)
{
    (void)argv;
    assert(argc==2);
    /* The smoothed level (s_level) is what the meter shows; with the
     * pixel renderer gone it is also the harness's observable. */
    mode=MUSE_MODE_SPEAKING; view=MUSE_VOICE_VIEW_SPEAKING; source_level=0.9f;
    frame_tick(NULL);
    assert(fabsf(s_level-0.54f)<0.0001f);
    mode=MUSE_MODE_LISTENING; view=MUSE_VOICE_VIEW_LISTENING; source_level=0.1f;
    frame_tick(NULL);
    assert(fabsf(s_level-0.06f)<0.0001f);
    /* Mode was read just before the voice task switched to speaker output. */
    view=MUSE_VOICE_VIEW_SPEAKING; source_level=0.9f;
    frame_tick(NULL);
    assert(fabsf(s_level-0.048f)<0.0001f); /* only the previous mic level decays */
    return 0;
}
