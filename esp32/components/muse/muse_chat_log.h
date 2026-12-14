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
 * Multi-session conversation history kept strictly in PSRAM (never written to
 * flash). Holds up to MUSE_CHAT_LOG_SLOTS recently used sessions so switching
 * back and forth preserves recent turns until reboot or account change.
 */

#define MUSE_CHAT_LOG_SLOTS 4
#define MUSE_CHAT_LOG_MAX_MSGS 24
#define MUSE_CHAT_LOG_POOL_CAP (64 * 1024)
#define MUSE_CHAT_LOG_MSG_MAX (16 * 1024)
#define MUSE_CHAT_LOG_SESSION_MAX 64
#define MUSE_CHAT_LOG_ID_MAX 80

typedef enum {
    MUSE_CHAT_ROLE_USER = 0,
    MUSE_CHAT_ROLE_ASSISTANT = 1,
} muse_chat_role_t;

typedef struct {
    muse_chat_role_t role;
    const char *text;   /* points into caller-provided text_buf */
    bool truncated;
} muse_chat_msg_view_t;

typedef struct {
    uint32_t revision;  /* increments on any message change in this session */
    uint32_t epoch;     /* increments on forget (account change) */
    size_t count;       /* number of stored messages for this session */
    bool failed;        /* PSRAM allocation failed */
} muse_chat_log_meta_t;

esp_err_t muse_chat_log_init(void);

/* Current account epoch (>= 1 after init; increments on muse_chat_log_forget()). */
uint32_t muse_chat_log_epoch(void);

/* Inserts or updates a message (matched by non-empty message_id) in session_id
 * (NULL or "" = Main). Drops writes whose epoch does not match the current epoch. */
void muse_chat_log_upsert(uint32_t epoch, const char *session_id, muse_chat_role_t role, const char *message_id,
                          const char *text, bool truncated);

/* Same as muse_chat_log_upsert_before(), but leaves an existing message with the same
 * non-empty message_id and role untouched (used for ACK fallback prompts). */
void muse_chat_log_insert_if_absent(uint32_t epoch, const char *session_id, muse_chat_role_t role,
                                    const char *message_id, const char *text, bool truncated, const char *before_id);

/* Upserts a message; when inserting a new entry and before_id matches an
 * existing message in the same session, places the new entry immediately before
 * it to preserve chronological order during history reconciliation. */
void muse_chat_log_upsert_before(uint32_t epoch, const char *session_id, muse_chat_role_t role, const char *message_id,
                                 const char *text, bool truncated, const char *before_id);

/* True when a message with the given non-empty message_id and role is already logged. */
bool muse_chat_log_has(const char *session_id, muse_chat_role_t role, const char *message_id);

/* Copies metadata and, when msgs != NULL and text_buf != NULL, a snapshot of
 * all messages for session_id in chronological order. Returns the number of
 * messages copied into msgs. */
size_t muse_chat_log_read(const char *session_id, muse_chat_log_meta_t *meta, muse_chat_msg_view_t *msgs,
                          size_t max_msgs, char *text_buf, size_t text_cap);

/* Clears every session's history from RAM (account/owner change). */
void muse_chat_log_forget(void);

#ifdef __cplusplus
}
#endif
