/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2026 Tetsuya81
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

#include "muse_chat_view.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "muse_board.h"
#include "muse_chat_log.h"
#include "muse_chat_session_ext.h"
#include "muse_chat_sessions.h"
#include "muse_text.h"
#include "muse_theme_lvgl.h"

static const char *TAG = "muse_chat_view";

#define COLOR_USER_BG      0x182538
#define COLOR_USER_ROLE    0x7cc4ff
#define COLOR_USER_TEXT    0xeaf4ff
#define COLOR_MUSE_BG      0x1e1836
#define COLOR_MUSE_ROLE    0xb89cff
#define COLOR_MUSE_TEXT    0xf0ecff
#define COLOR_HEADER_BG    0x1c1733
#define COLOR_HEADER_PRESS 0x2f2654
#define COLOR_ACCENT       0xa77dff
#define COLOR_DIM          0x8b84a8
#define COLOR_WARN         0xffb45c
#define COLOR_DANGER       0xff5c5c
#define COLOR_PICKER_BG    0x0d0a1a
#define COLOR_CARD         0x1a1530
#define COLOR_CARD_ACTIVE  0x2c2254

static lv_obj_t *s_tile, *s_header_btn, *s_header_lbl, *s_scroll, *s_new_btn;
static lv_obj_t *s_picker, *s_picker_list, *s_picker_note;
static lv_obj_t *s_add_view, *s_add_title, *s_add_ta, *s_add_kp;
/* UUID entered in step 1 of Add session, awaiting its name; empty in step 1. */
static char s_add_uuid[MUSE_CHAT_UUID_LEN + 1];
static lv_obj_t *s_rm_btn, *s_rm_lbl;
static char *s_snap_buf;
static char *s_fmt_buf;
static muse_chat_view_font_t s_font_for;

static bool s_visible;
static bool s_rendered;
static bool s_alloc_failed;
static bool s_picker_open;
static bool s_add_open;
static bool s_kp_digits;
static bool s_kp_upper;
static int s_kp_last_key = -1;
static int s_kp_last_step;
static int64_t s_kp_last_us;
static char s_shown_session[MUSE_CHAT_SESSION_MAX + 1];
static uint32_t s_shown_rev;
static uint32_t s_shown_epoch;
static int64_t s_rm_armed_us;
static char s_rm_armed_id[MUSE_CHAT_SESSION_MAX + 1];
static int64_t s_err_us;
static char s_err_msg[48];
static char s_picker_ids[MUSE_CHAT_SESSIONS_MAX + 1][MUSE_CHAT_SESSION_MAX + 1];

static bool ensure_buffers(void)
{
    if (!s_snap_buf) {
        s_snap_buf = heap_caps_malloc(MUSE_CHAT_LOG_POOL_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_fmt_buf) {
        s_fmt_buf = heap_caps_malloc(MUSE_CHAT_LOG_MSG_MAX + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return s_snap_buf && s_fmt_buf;
}

static void update_header_text(const char *sid)
{
    char lbl[MUSE_CHAT_LABEL_MAX + 1];
    muse_chat_session_label_for(sid, lbl);
    char label[MUSE_CHAT_LABEL_MAX + 16];
    snprintf(label, sizeof(label), "%s  " LV_SYMBOL_DOWN, lbl[0] ? lbl : "Main");
    lv_label_set_text(s_header_lbl, label);
}

static void format_msg_text(const char *src, bool truncated, char *dst, size_t cap)
{
    strlcpy(dst, src ? src : "", cap);
    muse_text_strip_markdown(dst, 0);
    muse_text_to_caption(dst, cap);
    if (truncated && cap >= 4) {
        size_t end = strlen(dst);
        if (end > cap - 4) {
            end = cap - 4;
            while (end && ((unsigned char)dst[end] & 0xC0) == 0x80) {
                end--;
            }
        }
        memcpy(dst + end, "...", 4);
    }
}

static const lv_font_t *chat_body_font(const char *text)
{
    const lv_font_t *cap = s_font_for ? s_font_for(text) : NULL;
    if (!cap) {
        return &lv_font_montserrat_16;
    }
    if (cap->dsc == lv_font_unscii_16.dsc) {
        static lv_font_t s_chat_font;
        if (!s_chat_font.get_glyph_dsc) {
            s_chat_font = lv_font_montserrat_16;
        }
        s_chat_font.fallback = cap->fallback;
        return &s_chat_font;
    }
    return cap;
}

static void render_messages(const char *sid, bool scroll_bottom)
{
    strlcpy(s_shown_session, sid ? sid : "", sizeof(s_shown_session));
    update_header_text(s_shown_session);

    lv_obj_clean(s_scroll);
    lv_obj_add_flag(s_new_btn, LV_OBJ_FLAG_HIDDEN);

    if (!ensure_buffers()) {
        muse_chat_log_meta_t meta;
        muse_chat_log_read(s_shown_session, &meta, NULL, 0, NULL, 0);
        s_shown_rev = meta.revision;
        s_shown_epoch = meta.epoch;
        s_rendered = true;
        s_alloc_failed = true;
        ESP_LOGW(TAG, "PSRAM buffer unavailable");
        lv_obj_t *err = lv_label_create(s_scroll);
        lv_obj_set_width(err, 304);
        lv_label_set_long_mode(err, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(err, &lv_font_montserrat_16, 0);
        muse_theme_set_style_text_color(err, lv_color_hex(COLOR_DIM), 0);
        lv_obj_set_style_text_align(err, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(err, "Chat view unavailable");
        return;
    }
    s_alloc_failed = false;

    muse_chat_log_meta_t meta;
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    size_t n = muse_chat_log_read(s_shown_session, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS,
                                  s_snap_buf, MUSE_CHAT_LOG_POOL_CAP);
    s_shown_rev = meta.revision;
    s_shown_epoch = meta.epoch;
    s_rendered = true;

    if (n == 0) {
        lv_obj_t *empty = lv_label_create(s_scroll);
        lv_obj_set_width(empty, 304);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_16, 0);
        muse_theme_set_style_text_color(empty, lv_color_hex(COLOR_DIM), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(empty, 80, 0);
        char lbl[MUSE_CHAT_LABEL_MAX + 1];
        muse_chat_session_label_for(s_shown_session, lbl);
        char hint[160];
        snprintf(hint, sizeof(hint), "No messages in %s yet.\n\nHold talk button to chat.\nTap top bar to switch session.",
                 lbl[0] ? lbl : "Main");
        lv_label_set_text(empty, hint);
        lv_obj_update_layout(s_scroll);
        lv_obj_scroll_to_y(s_scroll, 0, LV_ANIM_OFF);
        return;
    }

    for (size_t i = 0; i < n; i++) {
        bool is_user = msgs[i].role == MUSE_CHAT_ROLE_USER;
        format_msg_text(msgs[i].text, msgs[i].truncated, s_fmt_buf, MUSE_CHAT_LOG_MSG_MAX + 8);
        if (!s_fmt_buf[0]) {
            continue;
        }

        lv_obj_t *card = lv_obj_create(s_scroll);
        lv_obj_remove_style_all(card);
        lv_obj_set_width(card, 308);
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 4, 0);
        lv_obj_set_style_pad_hor(card, 12, 0);
        lv_obj_set_style_pad_ver(card, 10, 0);
        lv_obj_set_style_radius(card, 14, 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        muse_theme_set_style_bg_color(card, lv_color_hex(is_user ? COLOR_USER_BG : COLOR_MUSE_BG), 0);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *role_lbl = lv_label_create(card);
        lv_obj_set_style_text_font(role_lbl, &lv_font_montserrat_14, 0);
        muse_theme_set_style_text_color(role_lbl, lv_color_hex(is_user ? COLOR_USER_ROLE : COLOR_MUSE_ROLE), 0);
        lv_label_set_text(role_lbl, is_user ? "You" : "Muse");

        lv_obj_t *body = lv_label_create(card);
        lv_obj_set_width(body, 284);
        lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
        const lv_font_t *font = chat_body_font(s_fmt_buf);
        lv_obj_set_style_text_font(body, font, 0);
        muse_theme_set_style_text_color(body, lv_color_hex(is_user ? COLOR_USER_TEXT : COLOR_MUSE_TEXT), 0);
        lv_obj_set_style_text_line_space(body, 5, 0);
        lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_LEFT, 0);
        lv_label_set_text(body, s_fmt_buf);
    }

    lv_obj_update_layout(s_scroll);
    if (scroll_bottom) {
        lv_obj_scroll_to_y(s_scroll, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

static void open_picker(void);

static void close_add_view(void)
{
    s_add_open = false;
    s_add_uuid[0] = '\0';
    if (s_add_view) {
        lv_obj_delete_async(s_add_view);
        s_add_view = NULL;
        s_add_title = NULL;
        s_add_ta = NULL;
        s_add_kp = NULL;
    }
}

static void close_picker(void)
{
    close_add_view();
    s_picker_open = false;
    s_rm_armed_us = 0;
    if (s_picker) {
        lv_obj_add_flag(s_picker, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_pick_session(lv_event_t *e)
{
    const char *sid = lv_event_get_user_data(e);
    if (sid) {
        esp_err_t err = muse_chat_session_set(sid);
        if (err != ESP_OK) {
            strlcpy(s_err_msg, "Could not save session", sizeof(s_err_msg));
            s_err_us = esp_timer_get_time();
            open_picker();
            return;
        }
    }
    s_err_us = 0;
    close_picker();
    char cur[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(cur);
    render_messages(cur, true);
}

static void on_picker_close(lv_event_t *e)
{
    (void)e;
    close_picker();
}

static void on_add_cancel(lv_event_t *e)
{
    (void)e;
    close_add_view();
    open_picker();
}

static void submit_add_session(void)
{
    char text[MUSE_CHAT_SESSION_MAX + 1] = "";
    if (s_add_ta) {
        strlcpy(text, lv_textarea_get_text(s_add_ta), sizeof(text));
    }
    if (s_add_ta && !s_add_uuid[0] && muse_chat_session_is_uuid(text)) {
        strlcpy(s_add_uuid, text, sizeof(s_add_uuid));
        lv_label_set_text(s_add_title, "Name session");
        lv_textarea_set_text(s_add_ta, "");
        lv_textarea_set_max_length(s_add_ta, MUSE_CHAT_LABEL_MAX);
        lv_textarea_set_placeholder_text(s_add_ta, "name (empty: 8-char id)");
        lv_obj_set_style_text_font(s_add_ta, &lv_font_montserrat_16, 0);
        s_kp_last_key = -1;
        return;
    }
    if (s_add_uuid[0]) {
        esp_err_t err = muse_chat_session_set_labeled(s_add_uuid, text);
        if (err == ESP_ERR_INVALID_ARG) {
            lv_textarea_set_text(s_add_ta, "");
            lv_textarea_set_placeholder_text(s_add_ta, "a-z 0-9 -, unused, not main");
            s_kp_last_key = -1;
            return;
        }
        close_add_view();
        if (err == ESP_ERR_NO_MEM) {
            strlcpy(s_err_msg, "Max 8 sub-sessions saved", sizeof(s_err_msg));
            s_err_us = esp_timer_get_time();
        } else if (err != ESP_OK) {
            strlcpy(s_err_msg, "Could not save session", sizeof(s_err_msg));
            s_err_us = esp_timer_get_time();
        } else {
            s_err_us = 0;
            close_picker();
            muse_chat_session_get(text);
            render_messages(text, true);
            return;
        }
        open_picker();
        return;
    }
    close_add_view();
    if (text[0]) {
        esp_err_t err = muse_chat_session_set(text);
        if (err == ESP_ERR_INVALID_ARG) {
            strlcpy(s_err_msg, "a-z 0-9 - (<=24, not main) or UUID", sizeof(s_err_msg));
            s_err_us = esp_timer_get_time();
        } else if (err == ESP_ERR_NO_MEM) {
            strlcpy(s_err_msg, "Max 8 sub-sessions saved", sizeof(s_err_msg));
            s_err_us = esp_timer_get_time();
        } else if (err != ESP_OK) {
            strlcpy(s_err_msg, "Could not save session", sizeof(s_err_msg));
            s_err_us = esp_timer_get_time();
        } else {
            s_err_us = 0;
            close_picker();
            char cur[MUSE_CHAT_SESSION_MAX + 1];
            muse_chat_session_get(cur);
            render_messages(cur, true);
            return;
        }
    }
    open_picker();
}

static const char *const KP_MAP_LOWER[] = {
    "-", "abc", "def", "\n",
    "ghi", "jkl", "mno", "\n",
    "pqrs", "tuv", "wxyz", "\n",
    "ABC", "123", LV_SYMBOL_BACKSPACE, "\n",
    " ", LV_SYMBOL_OK, " ", "",
};
static const char *const KP_MAP_UPPER[] = {
    "-", "ABC", "DEF", "\n",
    "GHI", "JKL", "MNO", "\n",
    "PQRS", "TUV", "WXYZ", "\n",
    "abc", "123", LV_SYMBOL_BACKSPACE, "\n",
    " ", LV_SYMBOL_OK, " ", "",
};
static const char *const KP_MAP_DIGITS[] = {
    "1", "2", "3", "\n",
    "4", "5", "6", "\n",
    "7", "8", "9", "\n",
    "-", "0", LV_SYMBOL_BACKSPACE, "\n",
    " ", "abc", LV_SYMBOL_OK, " ", "",
};
static const char *const KP_LETTERS_LOWER[9] = {
    "-", "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz",
};
static const char *const KP_LETTERS_UPPER[9] = {
    "-", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ",
};
static const char *const KP_DIGITS_CHARS[11] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "-", "0",
};

static void update_add_keypad(void)
{
    if (!s_add_kp) {
        return;
    }
    const char *const *map = s_kp_digits ? KP_MAP_DIGITS : (s_kp_upper ? KP_MAP_UPPER : KP_MAP_LOWER);
    lv_buttonmatrix_set_map(s_add_kp, (const char **)map);
    if (s_kp_digits) {
        lv_buttonmatrix_set_button_ctrl(s_add_kp, 12, LV_BUTTONMATRIX_CTRL_HIDDEN);
        lv_buttonmatrix_set_button_ctrl(s_add_kp, 15, LV_BUTTONMATRIX_CTRL_HIDDEN);
        lv_buttonmatrix_set_button_ctrl(s_add_kp, 14, LV_BUTTONMATRIX_CTRL_CHECKED | LV_BUTTONMATRIX_CTRL_NO_REPEAT);
        lv_buttonmatrix_set_button_width(s_add_kp, 12, 1);
        lv_buttonmatrix_set_button_width(s_add_kp, 13, 2);
        lv_buttonmatrix_set_button_width(s_add_kp, 14, 2);
        lv_buttonmatrix_set_button_width(s_add_kp, 15, 1);
    } else {
        lv_buttonmatrix_set_button_ctrl(s_add_kp, 12, LV_BUTTONMATRIX_CTRL_HIDDEN);
        lv_buttonmatrix_set_button_ctrl(s_add_kp, 14, LV_BUTTONMATRIX_CTRL_HIDDEN);
        lv_buttonmatrix_set_button_ctrl(s_add_kp, 13, LV_BUTTONMATRIX_CTRL_CHECKED | LV_BUTTONMATRIX_CTRL_NO_REPEAT);
        lv_buttonmatrix_set_button_width(s_add_kp, 12, 1);
        lv_buttonmatrix_set_button_width(s_add_kp, 13, 3);
        lv_buttonmatrix_set_button_width(s_add_kp, 14, 1);
    }
}

static void on_add_key(lv_event_t *e)
{
    if (!s_add_kp || !s_add_ta) {
        return;
    }
    uint32_t btn = lv_buttonmatrix_get_selected_button(s_add_kp);
    if (btn == LV_BUTTONMATRIX_BUTTON_NONE) {
        return;
    }
    (void)e;
    if (s_kp_digits) {
        if (btn == 11) {
            lv_textarea_delete_char(s_add_ta);
            s_kp_last_key = -1;
            return;
        }
        if (btn == 13) {
            s_kp_digits = false;
            s_kp_last_key = -1;
            update_add_keypad();
            return;
        }
        if (btn == 14) {
            submit_add_session();
            return;
        }
        if (btn < 11) {
            lv_textarea_add_text(s_add_ta, KP_DIGITS_CHARS[btn]);
            s_kp_last_key = -1;
        }
        return;
    }
    if (btn == 9) {
        s_kp_upper = !s_kp_upper;
        s_kp_last_key = -1;
        update_add_keypad();
        return;
    }
    if (btn == 10) {
        s_kp_digits = true;
        s_kp_last_key = -1;
        update_add_keypad();
        return;
    }
    if (btn == 11) {
        lv_textarea_delete_char(s_add_ta);
        s_kp_last_key = -1;
        return;
    }
    if (btn == 13) {
        submit_add_session();
        return;
    }
    if (btn < 9) {
        const char *chars = (s_kp_upper ? KP_LETTERS_UPPER : KP_LETTERS_LOWER)[btn];
        size_t n = strlen(chars);
        int64_t now = esp_timer_get_time();
        if (n > 1 && s_kp_last_key == (int)btn && now - s_kp_last_us < 900000) {
            s_kp_last_step = (s_kp_last_step + 1) % (int)n;
            lv_textarea_delete_char(s_add_ta);
        } else {
            s_kp_last_key = (int)btn;
            s_kp_last_step = 0;
        }
        s_kp_last_us = now;
        char c[2] = { chars[s_kp_last_step], '\0' };
        lv_textarea_add_text(s_add_ta, c);
    }
}

static void on_add_clicked(lv_event_t *e)
{
    (void)e;
    s_rm_armed_us = 0;
    close_add_view();

    s_add_view = lv_obj_create(s_tile);
    lv_obj_remove_style_all(s_add_view);
    lv_obj_set_size(s_add_view, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_add_view, LV_OPA_COVER, 0);
    muse_theme_set_style_bg_color(s_add_view, lv_color_hex(COLOR_PICKER_BG), 0);

    lv_obj_t *back = lv_button_create(s_add_view);
    lv_obj_set_size(back, 44, 40);
    lv_obj_align(back, LV_ALIGN_TOP_MID, -110, 38);
    lv_obj_set_style_radius(back, 20, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    muse_theme_set_style_bg_color(back, lv_color_hex(COLOR_CARD), 0);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(bl, lv_color_hex(COLOR_MUSE_TEXT), 0);
    lv_obj_center(bl);
    lv_obj_add_event_cb(back, on_add_cancel, LV_EVENT_CLICKED, NULL);

    s_add_title = lv_label_create(s_add_view);
    lv_label_set_text(s_add_title, "New session");
    lv_obj_set_style_text_font(s_add_title, &lv_font_montserrat_20, 0);
    muse_theme_set_style_text_color(s_add_title, lv_color_hex(COLOR_MUSE_TEXT), 0);
    lv_obj_align(s_add_title, LV_ALIGN_TOP_MID, 16, 46);

    s_add_ta = lv_textarea_create(s_add_view);
    lv_obj_set_size(s_add_ta, 330, 44);
    lv_obj_align(s_add_ta, LV_ALIGN_TOP_MID, 0, 86);
    lv_textarea_set_one_line(s_add_ta, true);
    lv_textarea_set_max_length(s_add_ta, MUSE_CHAT_UUID_LEN);
    lv_textarea_set_placeholder_text(s_add_ta, "name or session UUID");
    lv_obj_set_style_text_font(s_add_ta, &lv_font_montserrat_14, 0);
    muse_theme_set_style_bg_color(s_add_ta, lv_color_hex(COLOR_CARD), 0);
    muse_theme_set_style_text_color(s_add_ta, lv_color_hex(COLOR_MUSE_TEXT), 0);

    s_kp_digits = false;
    s_kp_upper = false;
    s_kp_last_key = -1;
    s_add_kp = lv_buttonmatrix_create(s_add_view);
    lv_obj_remove_style_all(s_add_kp);
    lv_obj_set_size(s_add_kp, 330, 260);
    lv_obj_align(s_add_kp, LV_ALIGN_TOP_MID, 0, 140);
    lv_obj_set_style_pad_gap(s_add_kp, 6, 0);
    lv_obj_set_style_text_font(s_add_kp, &lv_font_montserrat_20, LV_PART_ITEMS);
    muse_theme_set_style_text_color(s_add_kp, lv_color_hex(COLOR_MUSE_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(s_add_kp, LV_OPA_COVER, LV_PART_ITEMS);
    muse_theme_set_style_bg_color(s_add_kp, lv_color_hex(COLOR_CARD), LV_PART_ITEMS);
    muse_theme_set_style_bg_color(s_add_kp, lv_color_hex(COLOR_HEADER_PRESS), LV_PART_ITEMS | LV_STATE_PRESSED);
    muse_theme_set_style_bg_color(s_add_kp, lv_color_hex(COLOR_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_radius(s_add_kp, 12, LV_PART_ITEMS);
    lv_obj_remove_flag(s_add_kp, LV_OBJ_FLAG_GESTURE_BUBBLE);
    update_add_keypad();
    lv_obj_add_event_cb(s_add_kp, on_add_key, LV_EVENT_VALUE_CHANGED, NULL);

    lv_textarea_set_text(s_add_ta, "");
    lv_obj_move_foreground(s_add_view);
    s_add_open = true;
}

static void on_remove_clicked(lv_event_t *e)
{
    (void)e;
    char cur[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(cur);
    if (!cur[0]) {
        s_rm_armed_us = 0;
        s_rm_armed_id[0] = '\0';
        open_picker();
        return;
    }
    int64_t now = esp_timer_get_time();
    if (s_rm_armed_us && now - s_rm_armed_us < 3000000 && strcmp(cur, s_rm_armed_id) == 0) {
        s_rm_armed_us = 0;
        s_rm_armed_id[0] = '\0';
        esp_err_t err = muse_chat_session_remove(cur);
        if (err != ESP_OK) {
            strlcpy(s_err_msg, "Could not remove session", sizeof(s_err_msg));
            s_err_us = now;
        } else {
            s_err_us = 0;
            render_messages("", true);
        }
        open_picker();
        return;
    }
    if (s_rm_armed_us && strcmp(cur, s_rm_armed_id) != 0) {
        s_rm_armed_us = 0;
        s_rm_armed_id[0] = '\0';
        open_picker();
        return;
    }
    s_rm_armed_us = now;
    strlcpy(s_rm_armed_id, cur, sizeof(s_rm_armed_id));
    if (s_rm_lbl) {
        lv_label_set_text(s_rm_lbl, "Tap again to remove");
    }
}

static void add_picker_row(const char *id, const char *display, bool active)
{
    lv_obj_t *btn = lv_button_create(s_picker_list);
    lv_obj_set_size(btn, 290, 46);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_hor(btn, 14, 0);
    muse_theme_set_style_bg_color(btn, lv_color_hex(active ? COLOR_CARD_ACTIVE : COLOR_CARD), 0);
    muse_theme_set_style_bg_color(btn, lv_color_hex(COLOR_HEADER_PRESS), LV_STATE_PRESSED);
    if (active) {
        muse_theme_set_style_border_color(btn, lv_color_hex(COLOR_ACCENT), 0);
        lv_obj_set_style_border_width(btn, 2, 0);
    } else {
        lv_obj_set_style_border_width(btn, 0, 0);
    }

    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_set_width(lbl, 224);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(lbl, lv_color_hex(COLOR_MUSE_TEXT), 0);
    lv_label_set_text(lbl, display);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    if (active) {
        lv_obj_t *ok = lv_label_create(btn);
        lv_obj_set_style_text_font(ok, &lv_font_montserrat_16, 0);
        muse_theme_set_style_text_color(ok, lv_color_hex(COLOR_ACCENT), 0);
        lv_label_set_text(ok, LV_SYMBOL_OK);
        lv_obj_align(ok, LV_ALIGN_RIGHT_MID, 0, 0);
    }

    lv_obj_add_event_cb(btn, on_pick_session, LV_EVENT_CLICKED, (void *)id);
}

static void open_picker(void)
{
    lv_obj_clean(s_picker_list);
    s_rm_btn = NULL;
    s_rm_lbl = NULL;
    s_rm_armed_us = 0;
    s_rm_armed_id[0] = '\0';

    char active[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(active);

    muse_chat_session_info_t list[MUSE_CHAT_SESSIONS_MAX];
    size_t count = muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX);

    if (s_err_us && esp_timer_get_time() - s_err_us < 5000000) {
        lv_label_set_text(s_picker_note, s_err_msg);
        lv_obj_remove_flag(s_picker_note, LV_OBJ_FLAG_HIDDEN);
    } else {
        s_err_us = 0;
        lv_obj_add_flag(s_picker_note, LV_OBJ_FLAG_HIDDEN);
    }

    s_picker_ids[0][0] = '\0';
    add_picker_row(s_picker_ids[0], "Main", active[0] == '\0');

    for (size_t i = 0; i < count; i++) {
        strlcpy(s_picker_ids[i + 1], list[i].id, sizeof(s_picker_ids[0]));
        add_picker_row(s_picker_ids[i + 1], list[i].label, strcmp(active, list[i].id) == 0);
    }

    lv_obj_t *add_btn = lv_button_create(s_picker_list);
    lv_obj_set_size(add_btn, 290, 44);
    lv_obj_set_style_radius(add_btn, 14, 0);
    lv_obj_set_style_shadow_width(add_btn, 0, 0);
    muse_theme_set_style_bg_color(add_btn, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_t *add_lbl = lv_label_create(add_btn);
    lv_label_set_text(add_lbl, LV_SYMBOL_PLUS "  Add session");
    lv_obj_set_style_text_font(add_lbl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(add_lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(add_lbl);
    lv_obj_add_event_cb(add_btn, on_add_clicked, LV_EVENT_CLICKED, NULL);

    if (active[0]) {
        s_rm_btn = lv_button_create(s_picker_list);
        lv_obj_set_size(s_rm_btn, 290, 44);
        lv_obj_set_style_radius(s_rm_btn, 14, 0);
        lv_obj_set_style_shadow_width(s_rm_btn, 0, 0);
        muse_theme_set_style_bg_color(s_rm_btn, lv_color_hex(COLOR_DANGER), 0);
        s_rm_lbl = lv_label_create(s_rm_btn);
        lv_label_set_text(s_rm_lbl, "Remove current");
        lv_obj_set_style_text_font(s_rm_lbl, &lv_font_montserrat_16, 0);
        muse_theme_set_style_text_color(s_rm_lbl, lv_color_hex(0xffffff), 0);
        lv_obj_center(s_rm_lbl);
        lv_obj_add_event_cb(s_rm_btn, on_remove_clicked, LV_EVENT_CLICKED, NULL);
    }

    lv_obj_scroll_to_y(s_picker_list, 0, LV_ANIM_OFF);
    lv_obj_remove_flag(s_picker, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_picker);
    s_picker_open = true;
}

static void on_header_clicked(lv_event_t *e)
{
    (void)e;
    if (s_picker_open) {
        close_picker();
    } else {
        open_picker();
    }
}

static void on_new_clicked(lv_event_t *e)
{
    (void)e;
    char cur[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(cur);
    render_messages(cur, true);
}

void muse_chat_view_build(lv_obj_t *tileview, muse_chat_view_font_t font_for)
{
    s_font_for = font_for;
    s_tile = lv_tileview_add_tile(tileview, 0, 0, LV_DIR_RIGHT);
    muse_theme_set_style_bg_color(s_tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(s_tile, LV_SCROLLBAR_MODE_OFF);

    /* Session selector pill at top of round safe area. */
    s_header_btn = lv_button_create(s_tile);
    lv_obj_set_size(s_header_btn, 230, 40);
    lv_obj_align(s_header_btn, LV_ALIGN_TOP_MID, 0, 38);
    lv_obj_set_style_radius(s_header_btn, 20, 0);
    lv_obj_set_style_shadow_width(s_header_btn, 0, 0);
    lv_obj_set_style_pad_hor(s_header_btn, 14, 0);
    muse_theme_set_style_bg_color(s_header_btn, lv_color_hex(COLOR_HEADER_BG), 0);
    muse_theme_set_style_bg_color(s_header_btn, lv_color_hex(COLOR_HEADER_PRESS), LV_STATE_PRESSED);
    muse_theme_set_style_border_color(s_header_btn, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_header_btn, 1, 0);
    lv_obj_add_event_cb(s_header_btn, on_header_clicked, LV_EVENT_CLICKED, NULL);

    s_header_lbl = lv_label_create(s_header_btn);
    lv_obj_set_width(s_header_lbl, 198);
    lv_label_set_long_mode(s_header_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_header_lbl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(s_header_lbl, lv_color_hex(COLOR_MUSE_TEXT), 0);
    lv_obj_set_style_text_align(s_header_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_header_lbl);

    /* Scrollable message list in the round display's safe central chord. */
    s_scroll = lv_obj_create(s_tile);
    lv_obj_remove_style_all(s_scroll);
    lv_obj_set_size(s_scroll, 320, 304);
    lv_obj_align(s_scroll, LV_ALIGN_TOP_MID, 0, 88);
    lv_obj_set_flex_flow(s_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_scroll, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_scroll, 10, 0);
    lv_obj_set_style_pad_all(s_scroll, 4, 0);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_remove_flag(s_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);
    muse_theme_set_style_bg_color(s_scroll, lv_color_hex(COLOR_DIM), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_scroll, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(s_scroll, 2, LV_PART_SCROLLBAR);

    /* Floating "New message" button when scrolled up during live updates. */
    s_new_btn = lv_button_create(s_tile);
    lv_obj_set_size(s_new_btn, 196, 40);
    lv_obj_align(s_new_btn, LV_ALIGN_TOP_MID, 0, 366);
    muse_theme_set_style_bg_color(s_new_btn, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_radius(s_new_btn, 20, 0);
    lv_obj_set_style_shadow_width(s_new_btn, 0, 0);
    lv_obj_t *new_lbl = lv_label_create(s_new_btn);
    lv_label_set_text(new_lbl, "New message  " LV_SYMBOL_DOWN);
    lv_obj_set_style_text_font(new_lbl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(new_lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(new_lbl);
    lv_obj_add_event_cb(s_new_btn, on_new_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_new_btn, LV_OBJ_FLAG_HIDDEN);

    /* Session picker overlay (hidden until top pill is tapped). */
    s_picker = lv_obj_create(s_tile);
    lv_obj_remove_style_all(s_picker);
    lv_obj_set_size(s_picker, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_picker, LV_OPA_COVER, 0);
    muse_theme_set_style_bg_color(s_picker, lv_color_hex(COLOR_PICKER_BG), 0);
    lv_obj_add_flag(s_picker, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(s_picker);
    lv_label_set_text(title, "SESSION");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    muse_theme_set_style_text_color(title, lv_color_hex(COLOR_MUSE_TEXT), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 36);

    s_picker_note = lv_label_create(s_picker);
    lv_obj_set_width(s_picker_note, 290);
    lv_label_set_long_mode(s_picker_note, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_picker_note, &lv_font_montserrat_14, 0);
    muse_theme_set_style_text_color(s_picker_note, lv_color_hex(COLOR_WARN), 0);
    lv_obj_set_style_text_align(s_picker_note, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_picker_note, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_add_flag(s_picker_note, LV_OBJ_FLAG_HIDDEN);

    s_picker_list = lv_obj_create(s_picker);
    lv_obj_remove_style_all(s_picker_list);
    lv_obj_set_size(s_picker_list, 310, 296);
    lv_obj_align(s_picker_list, LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_set_flex_flow(s_picker_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_picker_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_picker_list, 8, 0);
    lv_obj_set_scroll_dir(s_picker_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_picker_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_remove_flag(s_picker_list, LV_OBJ_FLAG_SCROLL_ELASTIC);

    lv_obj_t *close_btn = lv_button_create(s_picker);
    lv_obj_set_size(close_btn, 140, 40);
    lv_obj_align(close_btn, LV_ALIGN_BOTTOM_MID, 0, -38);
    lv_obj_set_style_radius(close_btn, 20, 0);
    lv_obj_set_style_shadow_width(close_btn, 0, 0);
    muse_theme_set_style_bg_color(close_btn, lv_color_hex(COLOR_CARD), 0);
    lv_obj_t *close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, "Close");
    lv_obj_set_style_text_font(close_lbl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(close_lbl, lv_color_hex(COLOR_MUSE_TEXT), 0);
    lv_obj_center(close_lbl);
    lv_obj_add_event_cb(close_btn, on_picker_close, LV_EVENT_CLICKED, NULL);

    char cur[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(cur);
    update_header_text(cur);
}

lv_obj_t *muse_chat_view_tile(void)
{
    return s_tile;
}

bool muse_chat_view_badge(char *out, size_t cap)
{
    if (!out || cap < 2) {
        return false;
    }
    char lbl[MUSE_CHAT_LABEL_MAX + 1];
    muse_chat_session_label_get(lbl);
    if (!lbl[0]) {
        out[0] = '\0';
        return false;
    }
    snprintf(out, cap, "#%s", lbl);
    return true;
}

void muse_chat_view_open_picker(void)
{
    if (!s_tile) {
        return;
    }
    lv_tileview_set_tile(lv_obj_get_parent(s_tile), s_tile, LV_ANIM_OFF);
    muse_chat_view_set_visible(true);
    open_picker();
}

void muse_chat_view_set_visible(bool visible)
{
    if (!visible) {
        close_picker();
    }
    if (visible && !s_visible) {
        muse_chat_session_changed();
        char cur[MUSE_CHAT_SESSION_MAX + 1];
        muse_chat_session_get(cur);
        muse_chat_log_meta_t meta;
        muse_chat_log_read(cur, &meta, NULL, 0, NULL, 0);
        bool session_changed = strcmp(cur, s_shown_session) != 0;
        if (!s_rendered || s_alloc_failed || session_changed || meta.epoch != s_shown_epoch) {
            render_messages(cur, true);
        } else if (meta.revision != s_shown_rev) {
            if (lv_obj_get_scroll_bottom(s_scroll) <= 40) {
                render_messages(cur, true);
            } else {
                lv_obj_remove_flag(s_new_btn, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
    s_visible = visible;
}

void muse_chat_view_tick(void)
{
    char cur[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(cur);
    muse_chat_log_meta_t meta;
    muse_chat_log_read(cur, &meta, NULL, 0, NULL, 0);

    /* Account change (epoch advance): wipe rendered labels and scratch buffers
     * immediately, even while hidden or with overlays open. */
    if (s_rendered && meta.epoch != s_shown_epoch) {
        close_picker();
        if (s_snap_buf) {
            memset(s_snap_buf, 0, MUSE_CHAT_LOG_POOL_CAP);
        }
        if (s_fmt_buf) {
            memset(s_fmt_buf, 0, MUSE_CHAT_LOG_MSG_MAX + 8);
        }
        render_messages(cur, true);
        return;
    }

    if (s_rm_armed_us && esp_timer_get_time() - s_rm_armed_us >= 3000000) {
        s_rm_armed_us = 0;
        s_rm_armed_id[0] = '\0';
        if (s_rm_lbl) {
            lv_label_set_text(s_rm_lbl, "Remove current");
        }
    }

    if (!s_visible || s_picker_open || s_add_open) {
        return;
    }

    if (strcmp(cur, s_shown_session) != 0 || meta.epoch != s_shown_epoch) {
        render_messages(cur, true);
        return;
    }
    if (meta.revision != s_shown_rev) {
        if (lv_obj_get_scroll_bottom(s_scroll) <= 40) {
            render_messages(cur, true);
        } else {
            lv_obj_remove_flag(s_new_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }
}
