"""Behavioral tests for StopWatch UI safety overrides and custom overlay guard."""
import os
import pathlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

ESP32 = pathlib.Path(__file__).resolve().parents[1]
MUSE = ESP32 / "components" / "muse"
TESTS = ESP32 / "tests"
if str(TESTS) not in sys.path:
    sys.path.insert(0, str(TESTS))
from host_sanitizers import sanitizer_flags  # noqa: E402


def extract_function(source, name):
    m = re.search(rf"^[^\n]*\b{re.escape(name)}\([^;]*\)\n\{{", source, re.M)
    assert m, f"function {name} not found"
    i, depth = m.end() - 1, 0
    while i < len(source):
        depth += (source[i] == "{") - (source[i] == "}")
        i += 1
        if depth == 0:
            return source[m.start():i]
    raise AssertionError(f"unterminated function {name}")


class StopWatchUiSafetyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.input_src = (MUSE / "muse_input.c").read_text()
        cls.ui_src = (MUSE / "muse_ui.c").read_text()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def compile_and_run(self, name, code, extra_flags=(), extra_sources=(), extra_libs=()):
        c_path = os.path.join(self.tmp.name, f"{name}.c")
        bin_path = os.path.join(self.tmp.name, name)
        pathlib.Path(c_path).write_text(code)
        subprocess.run(
            [
                "cc",
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                *sanitizer_flags(),
                *extra_flags,
                c_path,
                *extra_sources,
                "-o",
                bin_path,
                *extra_libs,
            ],
            check=True,
        )
        subprocess.run([bin_path], check=True)

    def test_power_long_press_shutdown_disabled_keeps_short_press_sleep(self):
        code = (
            """
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define MUSE_BTN_POWER_PRESS   (1u << 10)
#define MUSE_BTN_POWER_RELEASE (1u << 11)
#define MUSE_BTN_POWER_LONG    (1u << 12)
#define MUSE_BTN_SPEAKER_PRESS (1u << 13)
#define MUSE_BTN_TALK_RELEASE  (1u << 1)
typedef enum { MUSE_MODE_BOOT, MUSE_MODE_IDLE, MUSE_MODE_LISTENING, MUSE_MODE_THINKING, MUSE_MODE_SPEAKING, MUSE_MODE_ERROR, MUSE_MODE_OFF } muse_mode_t;
static bool s_power_down, s_power_swallow, s_power_call, s_talk_down;
static bool asleep, speaker = true;
static int shutdowns, ptt_releases, toggles, pokes, hints;
static char last_hint[128];
static struct { const char *power_button, *speaker_button; } board = {"red", "yellow"}, *muse_board = &board;
bool muse_state_asleep(void) { return asleep; }
static void set_asleep(bool value, const char *why) { (void)why; asleep = value; }
void muse_state_poke(void) { ++pokes; }
muse_mode_t muse_state_mode(float *secs) { (void)secs; return MUSE_MODE_IDLE; }
static bool muse_settings_speaker_on(void) { return speaker; }
static void muse_settings_set_speaker_on(bool value) { speaker = value; ++toggles; }
void muse_state_set_hint(const char *caption) { ++hints; snprintf(last_hint, sizeof(last_hint), "%s", caption); }
__attribute__((unused)) static void talk_button(unsigned ev) { (void)ev; s_talk_down = false; ++ptt_releases; }
__attribute__((unused)) static void power_off(void) { ++shutdowns; }
"""
            + extract_function(self.input_src, "power_release")
            + "\n"
            + extract_function(self.input_src, "dedicated_buttons")
            + """
int main(void) {
    /* Short press sleeps, next press wakes. */
    dedicated_buttons(MUSE_BTN_POWER_PRESS);
    dedicated_buttons(MUSE_BTN_POWER_RELEASE);
    assert(asleep && shutdowns == 0);
    dedicated_buttons(MUSE_BTN_POWER_PRESS);
    dedicated_buttons(MUSE_BTN_POWER_RELEASE);
    assert(!asleep && shutdowns == 0);

    /* 1.5s long press warns before 4s hardware download mode, never powers off, and does not sleep on release. */
    dedicated_buttons(MUSE_BTN_POWER_PRESS);
    dedicated_buttons(MUSE_BTN_POWER_LONG);
    assert(shutdowns == 0 && hints == 1 && strstr(last_hint, "Release") != NULL);
    dedicated_buttons(MUSE_BTN_POWER_RELEASE);
    assert(!asleep && shutdowns == 0);
    return 0;
}
"""
        )
        self.compile_and_run("power_long_off", code, ("-DCONFIG_MUSE_DISABLE_POWER_LONG_OFF=1",))

    def test_aux_power_long_press_shutdown_disabled(self):
        code = (
            """
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define HINT_TICKS 5
#define LONG_TICKS 15
#define DOUBLE_TICKS 3
static bool asleep;
static int shutdowns, captions, phone_toggles;
static int fake_power_off_fn(void) { return 0; }
static struct { const char *aux_button; int (*power_off)(void); } board = {"PWR", fake_power_off_fn}, *muse_board = &board;
static bool muse_state_asleep(void) { return asleep; }
static void set_asleep(bool value, const char *why) { (void)why; asleep = value; }
static void toggle_phone_setup(void) { ++phone_toggles; }
__attribute__((unused)) static void muse_state_caption(char *out, size_t n, uint32_t *ver) { (void)ver; if (n) out[0] = '\\0'; }
__attribute__((unused)) static bool muse_state_hint_pending(void) { return false; }
static void muse_state_set_caption(const char *fmt, ...) { (void)fmt; ++captions; }
static void muse_state_set_hint(const char *caption) { (void)caption; ++captions; }
__attribute__((unused)) static void power_off(void) { ++shutdowns; }
"""
            + extract_function(self.input_src, "aux_button")
            + """
int main(void) {
    /* Holding aux past LONG_TICKS neither warns nor powers off. */
    aux_button(true, true);
    for (int i = 0; i < LONG_TICKS + 5; ++i) {
        aux_button(true, false);
    }
    assert(shutdowns == 0 && captions == 0);

    /* Release still schedules sleep after DOUBLE_TICKS. */
    aux_button(false, true);
    for (int i = 0; i < DOUBLE_TICKS; ++i) {
        aux_button(false, false);
    }
    assert(asleep && shutdowns == 0 && phone_toggles == 0);
    return 0;
}
"""
        )
        self.compile_and_run("aux_long_off", code, ("-DCONFIG_MUSE_DISABLE_POWER_LONG_OFF=1",))

    def test_build_overlays_rim_hints_visibility(self):
        template = (
            """
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define LV_OBJ_FLAG_HIDDEN 1
#define LV_OBJ_FLAG_CLICKABLE 2
#define LV_OBJ_FLAG_SCROLLABLE 4
#define LV_RADIUS_CIRCLE 0x7FFF
#define LV_SIZE_CONTENT 0x7FFE
#define LV_OPA_COVER 255
#define LV_FLEX_FLOW_COLUMN 1
#define LV_FLEX_ALIGN_CENTER 1
#define LV_LABEL_LONG_MODE_WRAP 1
#define LV_DEF_REFR_PERIOD 15
#define LV_EVENT_CLICKED 1
#define LV_EVENT_PRESSED 2
#define LV_EVENT_RELEASED 3
#define LV_EVENT_PRESS_LOST 4
#define LV_EVENT_SHORT_CLICKED 5
#define LV_EVENT_LONG_PRESSED 6
#define LV_EVENT_LONG_PRESSED_REPEAT 7
#define LV_EVENT_FLUSH_START 8
#define COLOR_DOT_OFF 0x333333
#define COLOR_ACCENT 0x7c5cff
#define COLOR_LIT 0xffffff
#define COLOR_DIM 0x888888
#define FONT_COMPACT (&lv_font_montserrat_14)
typedef int lv_event_code_t;
typedef struct { int unused; } lv_font_t;
typedef enum { MUSE_MODE_BOOT, MUSE_MODE_IDLE, MUSE_MODE_LISTENING } muse_mode_t;
typedef enum { MUSE_ICON_MIC, MUSE_ICON_VOLUME_UP, MUSE_ICON_VOLUME_OFF, MUSE_ICON_POWER } muse_icon_t;
typedef struct { int align, x, y; } muse_button_hint_t;
typedef struct { int dot_d, dot_pitch, dot_cy; } muse_home_geom_t;
typedef struct { int glyph; uint32_t color; bool hidden; } hint_t;
typedef void lv_obj_t;
static const lv_font_t lv_font_montserrat_14, lv_font_montserrat_20, lv_font_montserrat_28;
static hint_t created[4];
static int created_n;
static int s_w = 466, s_h = 466, s_ndots;
static bool s_home = false, s_small = false, s_mic_ring_ready = false;
static lv_obj_t *s_dots[4], *s_image, *s_pair, *s_pair_title, *s_pair_code, *s_pair_hint, *s_cover;
static lv_obj_t *s_ptt_hint, *s_spk_hint, *s_pwr_hint;
static lv_obj_t *s_tv = (void *)1, *s_settings = (void *)2, *s_face = NULL, *s_indev = NULL;
static bool settings;
static struct {
    bool round, rim_controls, rim_talk_blue;
    int corner_px;
    muse_button_hint_t talk_hint, speaker_hint, power_hint;
} board = { true, true, true, 0, {0, 144, -110}, {0, -144, -110}, {0, -134, 134} }, *muse_board = &board;
static lv_obj_t *lv_screen_active(void) { return (void *)10; }
static lv_obj_t *lv_layer_top(void) { return (void *)13; }
static void *lv_display_get_default(void) { return (void *)14; }
static void build_volume_hint(void) {}
static void muse_passcode_ui_build(void) {}
static void muse_home_geom(int w, int h, bool r, int c, muse_home_geom_t *g) { (void)w; (void)h; (void)r; (void)c; *g = (muse_home_geom_t){8, 20, 430}; }
static lv_obj_t *lv_obj_create(lv_obj_t *p) { (void)p; return (void *)11; }
static lv_obj_t *lv_image_create(lv_obj_t *p) { (void)p; return (void *)12; }
static lv_obj_t *make_label(lv_obj_t *p, const lv_font_t *f, uint32_t c) { (void)p; (void)f; (void)c; return (void *)15; }
static const lv_font_t *font_pick(const lv_font_t *a, const lv_font_t *b) { (void)b; return a; }
static const lv_font_t *muse_lang_montserrat(const lv_font_t *f) { return f; }
static const char *muse_lang_menu(const char *s) { return s; }
static const lv_font_t *lv_obj_get_style_text_font(lv_obj_t *o, int s) { (void)o; (void)s; return &lv_font_montserrat_14; }
static void lv_obj_set_style_text_font(lv_obj_t *o, const lv_font_t *f, int s) { (void)o; (void)f; (void)s; }
static void lv_label_set_text(lv_obj_t *o, const char *t) { (void)o; (void)t; }
static void lv_label_set_long_mode(lv_obj_t *o, int m) { (void)o; (void)m; }
static int lv_pct(int p) { return p; }
static void lv_obj_remove_style_all(lv_obj_t *o) { (void)o; }
static void lv_obj_set_size(lv_obj_t *o, int w, int h) { (void)o; (void)w; (void)h; }
static void lv_obj_set_width(lv_obj_t *o, int w) { (void)o; (void)w; }
static void lv_obj_set_pos(lv_obj_t *o, int x, int y) { (void)o; (void)x; (void)y; }
static void lv_obj_center(lv_obj_t *o) { (void)o; }
static void lv_obj_set_flex_flow(lv_obj_t *o, int f) { (void)o; (void)f; }
static void lv_obj_set_flex_align(lv_obj_t *o, int a, int b, int c) { (void)o; (void)a; (void)b; (void)c; }
static void lv_obj_set_style_pad_ver(lv_obj_t *o, int v, int s) { (void)o; (void)v; (void)s; }
static void lv_obj_set_style_pad_hor(lv_obj_t *o, int v, int s) { (void)o; (void)v; (void)s; }
static void lv_obj_set_style_pad_row(lv_obj_t *o, int v, int s) { (void)o; (void)v; (void)s; }
static void lv_obj_set_style_radius(lv_obj_t *o, int r, int s) { (void)o; (void)r; (void)s; }
static void lv_obj_set_style_bg_opa(lv_obj_t *o, int opa, int s) { (void)o; (void)opa; (void)s; }
static void lv_obj_set_style_bg_color(lv_obj_t *o, uint32_t c, int s) { (void)o; (void)c; (void)s; }
static void lv_obj_set_style_border_width(lv_obj_t *o, int w, int s) { (void)o; (void)w; (void)s; }
static void lv_obj_set_style_text_letter_space(lv_obj_t *o, int sp, int s) { (void)o; (void)sp; (void)s; }
static uint32_t lv_color_hex(uint32_t c) { return c; }
static uint32_t lv_color_black(void) { return 0; }
static void muse_theme_set_style_bg_color(lv_obj_t *o, uint32_t c, int s) { (void)o; (void)c; (void)s; }
static void muse_theme_set_style_border_color(lv_obj_t *o, uint32_t c, int s) { (void)o; (void)c; (void)s; }
static void lv_obj_remove_flag(lv_obj_t *o, int f) { (void)o; (void)f; }
static void lv_obj_add_flag(lv_obj_t *o, int f) { (void)o; (void)f; }
static void on_image_clicked(void *e) { (void)e; }
static void on_pair_ok(void *e) { (void)e; }
static void on_cover_event(void *e) { (void)e; }
static void on_any_press(void *e) { (void)e; }
static void on_any_release(void *e) { (void)e; }
static void on_swipe_click(void *e) { (void)e; }
static void swipe_tick(void *t) { (void)t; }
static void on_flush_start(void *e) { (void)e; }
static void lv_obj_add_event_cb(lv_obj_t *o, void (*cb)(void *), int ev, void *u) { (void)o; (void)cb; (void)ev; (void)u; }
static void lv_indev_add_event_cb(void *i, void (*cb)(void *), int ev, void *u) { (void)i; (void)cb; (void)ev; (void)u; }
static void lv_display_add_event_cb(void *d, void (*cb)(void *), int ev, void *u) { (void)d; (void)cb; (void)ev; (void)u; }
static void lv_timer_create(void (*cb)(void *), int ms, void *u) { (void)cb; (void)ms; (void)u; }
static lv_obj_t *make_control_icon(lv_obj_t *scr, const muse_button_hint_t *pos, muse_icon_t glyph, uint32_t color) {
    (void)scr; (void)pos;
    assert(created_n < 4);
    created[created_n] = (hint_t){ glyph, color, false };
    return &created[created_n++];
}
static void set_control_icon(lv_obj_t *box, muse_icon_t glyph, uint32_t color) {
    assert(box != NULL);
    ((hint_t *)box)->glyph = glyph;
    ((hint_t *)box)->color = color;
}
static void *lv_tileview_get_tile_active(void *tv) { (void)tv; return settings ? s_settings : NULL; }
static void lv_obj_set_flag(lv_obj_t *obj, int flag, bool value) {
    assert(obj != NULL);
    (void)flag;
    ((hint_t *)obj)->hidden = value;
}
static bool muse_settings_speaker_on(void) { return true; }
static bool muse_passcode_ui_locked_face(void) { return false; }
static bool muse_passcode_ui_covering(void) { return false; }
"""
            + extract_function(self.ui_src, "update_control_hints")
            + "\n"
            + extract_function(self.ui_src, "build_rim_hints")
            + "\n"
            + extract_function(self.ui_src, "build_overlays")
            + """
static bool glyph_visible(muse_icon_t glyph) {
    for (int i = 0; i < created_n; ++i) {
        if (created[i].glyph == (int)glyph && !created[i].hidden) {
            return true;
        }
    }
    return false;
}
int main(void) {
#if TEST_RIM_CONTROLS
    board.rim_controls = true;
    build_overlays();
    update_control_hints(MUSE_MODE_IDLE);
    assert(glyph_visible(MUSE_ICON_MIC));
    assert(glyph_visible(MUSE_ICON_VOLUME_UP));
#if CONFIG_MUSE_HIDE_POWER_HINT
    assert(!glyph_visible(MUSE_ICON_POWER));
#else
    assert(glyph_visible(MUSE_ICON_POWER));
#endif
    settings = true;
    update_control_hints(MUSE_MODE_IDLE);
    assert(!glyph_visible(MUSE_ICON_MIC));
    assert(!glyph_visible(MUSE_ICON_VOLUME_UP));
    assert(!glyph_visible(MUSE_ICON_POWER));
#else
    board.rim_controls = false;
    build_overlays();
    assert(!glyph_visible(MUSE_ICON_MIC));
    assert(!glyph_visible(MUSE_ICON_VOLUME_UP));
    assert(!glyph_visible(MUSE_ICON_POWER));
#endif
    return 0;
}
"""
        )
        self.compile_and_run("ui_hint_hidden", template, ("-DTEST_RIM_CONTROLS=1", "-DCONFIG_MUSE_HIDE_POWER_HINT=1"), extra_libs=("-lm",))
        self.compile_and_run("ui_hint_default", template, ("-DTEST_RIM_CONTROLS=1", "-DCONFIG_MUSE_HIDE_POWER_HINT=0"), extra_libs=("-lm",))
        self.compile_and_run("ui_hint_no_rim", template, ("-DTEST_RIM_CONTROLS=0", "-DCONFIG_MUSE_HIDE_POWER_HINT=0"), extra_libs=("-lm",))

    def test_main_screen_vertical_drag_does_not_change_volume_when_disabled(self):
        template = (
            """
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "muse_volume_swipe.h"
#define LV_OBJ_FLAG_HIDDEN 1
#define LV_OPA_COVER 255
#define LV_OPA_TRANSP 0
#define VOLUME_HINT_HOLD_MS 800
#define VOLUME_HINT_FADE_MS 200
typedef enum {
    LV_EVENT_PRESSED = 1,
    LV_EVENT_PRESSING,
    LV_EVENT_LONG_PRESSED,
    LV_EVENT_RELEASED,
    LV_EVENT_PRESS_LOST,
} lv_event_code_t;
typedef void lv_obj_t;
typedef struct { int32_t x, y; } lv_point_t;
typedef struct { lv_event_code_t code; lv_obj_t *target; } lv_event_t;
typedef struct { int unused; } lv_anim_t;
static lv_point_t g_point;
static int g_audio_vol = 50, g_saved_vol = 50, g_audio_calls, g_saved_calls, g_hint_calls;
static bool g_speaker_on = true;
static int s_h = 466;
static muse_volume_swipe_t s_volume_swipe;
static bool s_volume_swiping;
__attribute__((unused)) static bool s_face_active = true, s_swipe_enabled = true, s_touch_talk_down = false;
__attribute__((unused)) static struct { void *data; } s_image_dsc = { NULL };
static lv_obj_t *s_speaker = NULL, *s_volume_hint = (void *)1;
__attribute__((unused)) static lv_obj_t *s_pair = (void *)2, *s_cover = (void *)3, *s_tv = NULL, *s_face = (void *)4;
static int dummy_audio_init(void) { return 0; }
__attribute__((unused)) static struct { int (*audio_init)(void); } board = { dummy_audio_init }, *muse_board = &board;
static lv_obj_t *lv_event_get_target(lv_event_t *e) { return e->target; }
static lv_obj_t *lv_event_get_current_target(lv_event_t *e) { return e->target; }
static lv_event_code_t lv_event_get_code(lv_event_t *e) { return e->code; }
static void *lv_indev_active(void) { return (void *)1; }
static void lv_indev_get_point(void *indev, lv_point_t *pt) { (void)indev; *pt = g_point; }
__attribute__((unused)) static bool lv_obj_has_flag(lv_obj_t *obj, int flag) { (void)obj; (void)flag; return true; }
__attribute__((unused)) static int lv_obj_get_scroll_x(lv_obj_t *obj) { (void)obj; return 0; }
__attribute__((unused)) static int lv_obj_get_x(lv_obj_t *obj) { (void)obj; return 0; }
__attribute__((unused)) static bool muse_state_asleep(void) { return false; }
__attribute__((unused)) static bool muse_menu_is_open(void) { return false; }
static int muse_settings_volume(void) { return g_saved_vol; }
static void muse_settings_set_volume(int v) { g_saved_vol = v; ++g_saved_calls; }
static bool muse_settings_speaker_on(void) { return g_speaker_on; }
static void muse_settings_set_speaker_on(bool on) { g_speaker_on = on; }
static void muse_audio_set_volume(int v) { g_audio_vol = v; ++g_audio_calls; }
static void show_speaker(bool on) { (void)on; }
static void show_volume_hint(int v) { (void)v; ++g_hint_calls; }
static void update_tileview_swipe(void) {}
static void volume_hint_opacity(void *obj, int32_t opa) { (void)obj; (void)opa; }
static void volume_hint_faded(lv_anim_t *a) { (void)a; }
static void lv_anim_init(lv_anim_t *a) { a->unused = 0; }
static void lv_anim_set_var(lv_anim_t *a, void *v) { (void)a; (void)v; }
static void lv_anim_set_exec_cb(lv_anim_t *a, void (*cb)(void *, int32_t)) { (void)a; (void)cb; }
static void lv_anim_set_values(lv_anim_t *a, int32_t s, int32_t e) { (void)a; (void)s; (void)e; }
static void lv_anim_set_delay(lv_anim_t *a, uint32_t d) { (void)a; (void)d; }
static void lv_anim_set_duration(lv_anim_t *a, uint32_t d) { (void)a; (void)d; }
static void lv_anim_set_completed_cb(lv_anim_t *a, void (*cb)(lv_anim_t *)) { (void)a; (void)cb; }
static void lv_anim_start(lv_anim_t *a) { (void)a; }
"""
            + extract_function(self.ui_src, "volume_swipe_allowed")
            + "\n"
            + extract_function(self.ui_src, "finish_volume_swipe")
            + "\n"
            + extract_function(self.ui_src, "on_volume_swipe")
            + """
int main(void) {
    lv_obj_t *face = (void *)4;
    lv_event_t ev = { LV_EVENT_PRESSED, face };
    g_point = (lv_point_t){ 233, 300 };
    on_volume_swipe(&ev);
    ev.code = LV_EVENT_PRESSING;
    for (int y = 280; y >= 100; y -= 20) {
        g_point.y = y;
        on_volume_swipe(&ev);
    }
    ev.code = LV_EVENT_RELEASED;
    on_volume_swipe(&ev);
#if CONFIG_MUSE_DISABLE_MAIN_VOLUME_SWIPE
    assert(g_audio_vol == 50 && g_saved_vol == 50);
    assert(g_audio_calls == 0 && g_saved_calls == 0 && g_hint_calls == 0);
#else
    assert(g_audio_vol > 50 && g_saved_vol == g_audio_vol);
    assert(g_audio_calls > 0 && g_saved_calls == 1 && g_hint_calls > 0);
#endif
    return 0;
}
"""
        )
        self.compile_and_run(
            "volume_drag_disabled",
            template,
            (f"-I{MUSE}", "-DCONFIG_MUSE_DISABLE_MAIN_VOLUME_SWIPE=1"),
        )
        self.compile_and_run(
            "volume_drag_enabled",
            template,
            (f"-I{MUSE}", "-DCONFIG_MUSE_DISABLE_MAIN_VOLUME_SWIPE=0"),
        )

    def test_board_sh_isolates_custom_overlay_build_dir_and_preserves_token(self):
        fake_root = pathlib.Path(self.tmp.name) / "esp32_isolated"
        (fake_root / "tools" / "muse").mkdir(parents=True)
        (fake_root / "devices").mkdir(parents=True)
        fake_board_sh = fake_root / "tools" / "muse" / "board.sh"
        shutil.copy2(ESP32 / "tools" / "muse" / "board.sh", fake_board_sh)
        custom_overlay = fake_root / "devices" / "sdkconfig.custom-m5stack-stopwatch"
        custom_overlay.write_text(
            "CONFIG_MUSE_CJK_FONT=y\n"
            "CONFIG_MUSE_CJK_FONT_NOTO_JP=y\n"
        )

        fake_bin = fake_root / "bin"
        fake_bin.mkdir()
        fake_idf = fake_bin / "idf.py"
        # Model ESP-IDF: resolve -DSDKCONFIG_DEFAULTS into -DSDKCONFIG while retaining
        # any pre-seeded keys (such as CONFIG_GADGET_SDK_TOKEN) in the target sdkconfig.
        fake_idf.write_text(
            "#!/bin/sh\n"
            "defaults=''; cfg=''\n"
            "for arg in \"$@\"; do\n"
            "    case $arg in\n"
            "        -DSDKCONFIG_DEFAULTS=*) defaults=${arg#-DSDKCONFIG_DEFAULTS=} ;;\n"
            "        -DSDKCONFIG=*) cfg=${arg#-DSDKCONFIG=} ;;\n"
            "    esac\n"
            "done\n"
            "mkdir -p \"$(dirname \"$cfg\")\"\n"
            "existing=''; [ -f \"$cfg\" ] && existing=$(cat \"$cfg\")\n"
            "printf 'CONFIG_IDF_TARGET=\"esp32s3\"\\n' > \"$cfg\"\n"
            "OLD_IFS=$IFS; IFS=';'\n"
            "for f in $defaults; do\n"
            "    [ -f \"$f\" ] && cat \"$f\" >> \"$cfg\"\n"
            "done\n"
            "IFS=$OLD_IFS\n"
            "[ -n \"$existing\" ] && printf '%s\\n' \"$existing\" >> \"$cfg\"\n"
            "exit 0\n"
        )
        os.chmod(fake_idf, os.stat(fake_idf).st_mode | stat.S_IXUSR)

        env = {k: v for k, v in os.environ.items() if not k.startswith(("MUSE_", "IDF_"))}
        env["PATH"] = f"{fake_bin}:{env.get('PATH', '')}"

        # 0. Mistyped command is rejected before reaching flash path.
        proc = subprocess.run(
            [str(fake_board_sh), "falsh", "stopwatch"],
            cwd=str(fake_root),
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertIn("unknown command", proc.stderr)

        # 1. Custom overlay uses its own isolated build directory (-custom), leaving stock untouched.
        stock_dir = fake_root / "build-muse-m5stack-stopwatch"
        stock_dir.mkdir()
        (stock_dir / "sdkconfig").write_text("# CONFIG_MUSE_CJK_FONT is not set\n")

        proc = subprocess.run(
            [str(fake_board_sh), "dir", "stopwatch"],
            cwd=str(fake_root),
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        custom_dir = pathlib.Path(proc.stdout.strip())
        self.assertEqual(custom_dir.name, "build-muse-m5stack-stopwatch-custom")

        # 2. Seeded token survives first build in custom dir without leaking into output,
        # and custom overlay settings are applied via -DSDKCONFIG_DEFAULTS.
        secret_token = "mgst_FAKE_SECRET_TOKEN_SHOULD_NEVER_BE_LOGGED"
        custom_dir.mkdir()
        sdkconfig = custom_dir / "sdkconfig"
        sdkconfig.write_text(f'CONFIG_GADGET_SDK_TOKEN="{secret_token}"\n')
        os.chmod(custom_dir, 0o755)
        proc = subprocess.run(
            [str(fake_board_sh), "build", "stopwatch"],
            cwd=str(fake_root),
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        resolved = sdkconfig.read_text()
        self.assertIn("CONFIG_MUSE_CJK_FONT_NOTO_JP=y", resolved)
        self.assertIn(f'CONFIG_GADGET_SDK_TOKEN="{secret_token}"', resolved)
        self.assertNotIn(secret_token, proc.stdout + proc.stderr)
        self.assertEqual(os.stat(custom_dir).st_mode & 0o077, 0)
        self.assertEqual((stock_dir / "sdkconfig").read_text(), "# CONFIG_MUSE_CJK_FONT is not set\n")

    def test_non_bmp_joyo_kanji_detected_as_cjk(self):
        code = """
#include <assert.h>
#include "muse_text.h"
int main(void) {
    /* U+20B9F ("𠮟") alone and mixed only with ASCII must trigger CJK font selection. */
    assert(muse_text_cjk("\\xF0\\xA0\\xAE\\x9F") == MUSE_TEXT_CJK);
    assert(muse_text_has_cjk("\\xF0\\xA0\\xAE\\x9F"));
    assert(muse_text_has_cjk("ASCII \\xF0\\xA0\\xAE\\x9F test"));
    assert(!muse_text_has_cjk("ASCII only 123"));
    return 0;
}
"""
        self.compile_and_run(
            "test_cjk_extb",
            code,
            ("-include", str(TESTS / "host_compat.h"), f"-I{MUSE}"),
            (str(MUSE / "muse_text.c"),),
        )


if __name__ == "__main__":
    unittest.main()
