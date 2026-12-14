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

#include "cJSON.h"
#include "muse_chat_priv.h"
#include "muse_chat_sessions.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Sub-session framing, event filtering, session-switch orchestration, and
 * history reconciliation, factored out of muse_chat_session.cpp to keep
 * upstream diffs minimal.
 */

#define MUSE_CHAT_EXT_SESSION_FIELD_MAX 80
#define MUSE_CHAT_EXT_NOTE_HEAD_MAX (MUSE_NOTE_HEAD_MAX + MUSE_CHAT_EXT_SESSION_FIELD_MAX)
#define MUSE_CHAT_EXT_SUB_BODY_MAX (MUSE_CHAT_SESSION_MAX + 24)
#define MUSE_CHAT_EXT_HIST_PATH_MAX (MUSE_CHAT_SESSION_MAX + 140)
#define MUSE_CHAT_EXT_MAIN_SID_MAX 80
#define MUSE_CHAT_EXT_PENDING_USERS 4

/* Session-task entry points implemented in muse_chat_session.cpp. */
void muse_chat_session_changed(void);
void muse_chat_turn_begin_session(const char *session_id);

typedef const char *(*muse_chat_ext_reply_text_fn)(cJSON *payload, const char *id, char **owned);
typedef void (*muse_chat_ext_recover_fn)(cJSON *row, cJSON *item);

typedef struct {
    void (*clear_ui)(void *ctx);
    void (*clear_pending)(void *ctx);
    void (*fail_turn)(void *ctx, const char *why);
    void (*emit_sent)(void *ctx);
    void (*close_streams)(void *ctx);
    bool (*open_sub)(void *ctx, const char *body);
    int64_t (*open_history)(void *ctx, const char *path);
    void (*on_sub_failed)(void *ctx);
    void (*schedule_reconnect)(void *ctx);
} muse_chat_ext_ops_t;

typedef struct {
    char id[80];
    char before_id[80];
} muse_chat_pending_user_t;

typedef struct {
    int64_t stream_id;
    uint32_t turn_seq;
    uint32_t log_epoch;
    char anchor_id[80];
    int64_t anchor_seq;
    char anchor_created_at[40];
    char user_ids[2][80];
    bool backfill;
} muse_chat_hist_t;

typedef struct {
    char active_session[MUSE_CHAT_SESSION_MAX + 1];
    char sub_session[MUSE_CHAT_SESSION_MAX + 1];
    char main_session_id[MUSE_CHAT_EXT_MAIN_SID_MAX];
    bool dirty;
    bool sub_pending_create;
    bool backfill_deferred;
    /* Backfill for this session dropped the link (e.g. an oversized row); skip it until a new message lands. */
    bool backfill_skip;
    char backfill_skip_session[MUSE_CHAT_SESSION_MAX + 1];
    uint32_t log_epoch;
    uint32_t next_turn_seq;
    int64_t last_anon_user_seq;
    muse_chat_pending_user_t pending_users[MUSE_CHAT_EXT_PENDING_USERS];
    muse_chat_hist_t hist;
    /* Reconcile requested by a 404 retry; fetched once the resubscription is accepted. */
    bool reconcile_wait;
    muse_chat_hist_t reconcile;
} muse_chat_ext_state_t;

/* Voice-note JSON head with optional "session_id":"<id>", field. */
size_t muse_chat_ext_note_head(char *out, size_t cap, const char *node, const char *session_id);

/* Builds "{}" or "{\"session_id\":\"<id>\"}" for POST /chat/subscribe. */
void muse_chat_ext_subscribe_body(char *out, size_t cap, const char *session_id);

/* Builds GET /chat/history?...&limit=1 path (stays within the 64 KiB frame bound). */
void muse_chat_ext_history_path(char *out, size_t cap, const char *session_id);

/* Allocates a PSRAM UTF-8-safe copy of a prompt up to MUSE_CHAT_LOG_MSG_MAX. */
char *muse_chat_ext_copy_prompt(const char *text, bool *truncated_out);

/* Marks the selected session dirty from any task; consumed on the session task. */
void muse_chat_ext_mark_dirty(muse_chat_ext_state_t *st);
bool muse_chat_ext_is_dirty(const muse_chat_ext_state_t *st);

/* Lifecycle hooks called by muse_chat_session.cpp. */
void muse_chat_ext_state_reset(muse_chat_ext_state_t *st);
void muse_chat_ext_on_connect(muse_chat_ext_state_t *st, bool has_pending);
void muse_chat_ext_on_disconnect(muse_chat_ext_state_t *st);
void muse_chat_ext_on_forget(muse_chat_ext_state_t *st);

/* Picks the turn's target session and allocates a monotonic turn_seq. */
void muse_chat_ext_prepare_turn(muse_chat_ext_state_t *st, const char *session_override,
                                char out_session[MUSE_CHAT_SESSION_MAX + 1], uint32_t *out_turn_seq,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Opens the subscription for st->sub_session, resetting per-subscription extension state. */
bool muse_chat_ext_open_sub(muse_chat_ext_state_t *st, const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Switches subscription to target if it differs from st->sub_session. */
bool muse_chat_ext_ensure_turn_sub(muse_chat_ext_state_t *st, const char *target, bool connected,
                                   const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Applies a user-requested session switch (cancels active turn, clears UI/pending, resubscribes). */
void muse_chat_ext_apply_session_change(muse_chat_ext_state_t *st, bool in_turn, bool connected,
                                        bool has_pending, const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Polls dirty session switches, restores active_session once an override turn and its pending
 * late reply finish, and runs deferred backfill once idle and subscribed. */
void muse_chat_ext_poll(muse_chat_ext_state_t *st, bool idle, bool connected, bool subscribed,
                        bool has_pending, const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Learns Main's session_id from a non-event subscription ack line. */
void muse_chat_ext_observe_sub_ack(muse_chat_ext_state_t *st, cJSON *line);

/* True if the /chat/stream ACK is compatible with turn_session (rejects explicit thread/ID mismatches). */
bool muse_chat_ext_ack_matches(const muse_chat_ext_state_t *st, const char *turn_session, cJSON *ack_obj);

/* Validates the /chat/stream ACK (emitting SENT + failing turn on mismatch), learns Main's
 * session_id, and captures optional prompt text from the ACK when sent_text is absent. */
bool muse_chat_ext_validate_ack(muse_chat_ext_state_t *st, const char *turn_session, cJSON *ack_obj,
                                char **sent_text, bool *sent_text_truncated,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Records ACK fallback prompt text and resubscribes/reconciles if the side session returned 404. */
void muse_chat_ext_after_chat_ack(muse_chat_ext_state_t *st, const char *turn_session, bool has_sub,
                                  bool *retried_404, uint32_t turn_seq, const char *user_id0,
                                  const char *user_id1, const char *sent_text, bool sent_text_truncated,
                                  const char *first_reply_id, bool connected,
                                  const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Handles HTTP 404 on /chat/subscribe; returns false only if immediate resubscribe fails. */
bool muse_chat_ext_handle_sub_404(muse_chat_ext_state_t *st, bool wait_reply, bool acked,
                                  bool *retried_404, const char *turn_session, uint32_t turn_seq,
                                  const char *user_id0, const char *user_id1, const char *first_reply_id,
                                  bool connected, const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* True if the event belongs to sub_session ("" = Main, filtered by main_session_id and is_thread). */
bool muse_chat_ext_event_matches(const muse_chat_ext_state_t *st, const char *sub_session,
                                 cJSON *payload, cJSON *line);

/* Records message.user / message.assistant rows into muse_chat_log and anchors in-flight backfill. */
void muse_chat_ext_log_event(muse_chat_ext_state_t *st, const char *event, cJSON *payload, cJSON *line,
                             muse_chat_ext_reply_text_fn reply_fn);

/* Strips [[hatch_widget:...]] and records a finished assistant turn message. */
void muse_chat_ext_log_assistant(muse_chat_ext_state_t *st, const char *session_id, const char *msg_id,
                                 const char *text, bool truncated);

/* Starts backfill when K_SUB opens while idle, or defers it until the next idle poll. */
void muse_chat_ext_on_sub_ready(muse_chat_ext_state_t *st, bool idle,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx);

/* Appends response bytes into a growable PSRAM history buffer capped at max_cap. */
void muse_chat_ext_hist_append(char **buf, size_t *cap, size_t *len, bool *overflow,
                               const uint8_t *data, size_t data_len, size_t max_cap);

/* Parses a GET /chat/history response, updates muse_chat_log in chronological order, and
 * recovers matching assistant replies. */
void muse_chat_ext_process_history(muse_chat_ext_state_t *st, uint32_t epoch, const char *json,
                                   const char *sub_session, bool wait_reply, const char *user_id0,
                                   const char *user_id1, const char *first_reply_id,
                                   muse_chat_ext_reply_text_fn reply_fn,
                                   muse_chat_ext_recover_fn recover_fn);

/* Reconciles a completed limit=1 history response. */
void muse_chat_ext_hist_response(muse_chat_ext_state_t *st, int64_t stream_id, bool ok, const char *json,
                                 bool wait_reply, uint32_t cur_turn_seq, const char *cur_first_reply_id,
                                 muse_chat_ext_reply_text_fn reply_fn, muse_chat_ext_recover_fn recover_fn);

#ifdef __cplusplus
}
#endif
