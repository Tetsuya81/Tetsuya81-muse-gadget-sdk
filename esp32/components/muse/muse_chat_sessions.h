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
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Persisted Muse side-chat session selection and saved sub-session list.
 * Each side chat pairs a Muse VM UUID (wire session_id) with a short display
 * label (e.g. "stopwatch") so the watch UI stays readable while satisfying
 * the VM's UUID validation.
 */

#define MUSE_CHAT_SESSION_MAX 64
#define MUSE_CHAT_LABEL_MAX 24
#define MUSE_CHAT_UUID_LEN 36
#define MUSE_CHAT_SESSIONS_MAX 8
#define MUSE_CHAT_SESSION_DEFAULT "stopwatch"

typedef struct {
    char id[MUSE_CHAT_SESSION_MAX + 1];     /* lowercase UUID sent to Muse VM */
    char label[MUSE_CHAT_LABEL_MAX + 1];    /* human-readable name shown in UI */
} muse_chat_session_info_t;

typedef void (*muse_chat_session_cb_t)(void);

esp_err_t muse_chat_sessions_init(void);
void muse_chat_sessions_set_listener(muse_chat_session_cb_t cb);
void muse_chat_sessions_forget(void);

/* True for 1..64 ASCII letters, digits, or hyphens, excluding reserved "main". */
bool muse_chat_session_valid(const char *id);
/* True for canonical 36-char UUID (8-4-4-4-12 hex). */
bool muse_chat_session_is_uuid(const char *id);
/* True for 1..24 ASCII letters, digits, or hyphens, excluding reserved "main". */
bool muse_chat_label_valid(const char *label);

/* Active wire session UUID; empty string means Main. */
void muse_chat_session_get(char out[MUSE_CHAT_SESSION_MAX + 1]);
/* Active display label (e.g. "stopwatch"); empty string means Main. */
void muse_chat_session_label_get(char out[MUSE_CHAT_LABEL_MAX + 1]);
/* Resolves a wire session UUID to its display label ("" for Main). */
void muse_chat_session_label_for(const char *id, char out[MUSE_CHAT_LABEL_MAX + 1]);

/* Selects a session by UUID or label (NULL or "" = Main) and persists to NVS.
 * Unlisted valid labels auto-generate a new UUID; unlisted UUIDs use their
 * 8-char prefix as label. */
esp_err_t muse_chat_session_set(const char *id_or_label);
/* Copies saved sub-sessions (excluding Main) and returns the count. */
size_t muse_chat_sessions_list(muse_chat_session_info_t *out, size_t max);
/* Adds a new session by label (generates UUID) or by existing UUID. */
esp_err_t muse_chat_session_add(const char *id_or_label);
/* Adds an existing Muse side-chat UUID under a friendly label. */
esp_err_t muse_chat_session_add_labeled(const char *uuid, const char *label);
/* Adds or renames uuid under label (empty keeps the saved label or the 8-char id) and
 * selects it; on failure the saved list is left as it was. */
esp_err_t muse_chat_session_set_labeled(const char *uuid, const char *label);
/* Removes a saved session by UUID or label. */
esp_err_t muse_chat_session_remove(const char *id_or_label);

/* Handles ">session", ">session=<id|label>", ">session.add=<label|uuid|label:uuid>",
 * ">session.del=<id|label>". Returns true if recognized. */
bool muse_chat_sessions_console(const char *line);

#ifdef __cplusplus
}
#endif
