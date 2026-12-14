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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef const lv_font_t *(*muse_chat_view_font_t)(const char *text);

void muse_chat_view_build(lv_obj_t *tileview, muse_chat_view_font_t font_for);
lv_obj_t *muse_chat_view_tile(void);
void muse_chat_view_set_visible(bool visible);
void muse_chat_view_open_picker(void);
void muse_chat_view_tick(void);
/* Formats the active sub-session badge (e.g. "#stopwatch"); returns false for Main. */
bool muse_chat_view_badge(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
