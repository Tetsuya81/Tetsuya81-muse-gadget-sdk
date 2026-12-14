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

#include "muse_chat_session_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
static const char *TAG = "muse_chat_ext";
#else
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#endif

#include "esp_heap_caps.h"
#include "muse_chat_log.h"

static void strip_widget_markers(char *text)
{
    static const char marker[] = "[[hatch_widget:";
    char *start;
    while ((start = strstr(text, marker))) {
        char *end = strstr(start + sizeof(marker) - 1, "]]");
        if (end) {
            memmove(start, end + 2, strlen(end + 2) + 1);
        } else {
            *start = '\0';
        }
    }
    size_t n = strlen(text);
    while (n && (text[n - 1] == ' ' || text[n - 1] == '\t' || text[n - 1] == '\r' || text[n - 1] == '\n')) {
        text[--n] = '\0';
    }
}

static const char *extract_id(cJSON *payload, cJSON *event)
{
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(event, "message_id"));
    }
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
    }
    return (id && id[0]) ? id : NULL;
}

static const char *extract_parent(cJSON *payload)
{
    const char *p = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
    if (!p || !p[0]) {
        p = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));
    }
    return (p && p[0]) ? p : NULL;
}

static const char *extract_user_text(cJSON *obj)
{
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "display_text"));
    if (!text || !text[0]) text = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "transcript"));
    if (!text || !text[0]) text = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "content"));
    if (!text || !text[0]) text = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "text"));
    return (text && text[0]) ? text : NULL;
}

static void learn_main_session_from_obj(muse_chat_ext_state_t *st, const char *sub_session, cJSON *obj)
{
    if (!st || (sub_session && sub_session[0]) || !cJSON_IsObject(obj)) {
        return;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItem(obj, "is_thread"))) {
        return;
    }
    const char *sid = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "session_id"));
    if (!sid || !sid[0]) {
        cJSON *payload = cJSON_GetObjectItem(obj, "payload");
        if (cJSON_IsObject(payload) && !cJSON_IsTrue(cJSON_GetObjectItem(payload, "is_thread"))) {
            sid = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "session_id"));
        }
    }
    if (!sid || !sid[0]) {
        cJSON *result = cJSON_GetObjectItem(obj, "result");
        if (cJSON_IsObject(result) && !cJSON_IsTrue(cJSON_GetObjectItem(result, "is_thread"))) {
            sid = cJSON_GetStringValue(cJSON_GetObjectItem(result, "session_id"));
        }
    }
    if (sid && sid[0] && strlen(sid) < sizeof(st->main_session_id)) {
        strlcpy(st->main_session_id, sid, sizeof(st->main_session_id));
    }
}

size_t muse_chat_ext_note_head(char *out, size_t cap, const char *node, const char *session_id)
{
    if (!session_id || !session_id[0]) {
        return muse_note_head(out, cap, node);
    }
    if (!muse_chat_session_valid(session_id) || cap < MUSE_CHAT_EXT_NOTE_HEAD_MAX) {
        return 0;
    }
    out[0] = '{';
    size_t n = muse_chat_node_field(out + 1, cap - 1, node);
    if (!n) {
        return 0;
    }
    n += 1;
    int sn = snprintf(out + n, cap - n, "\"session_id\":\"%s\",", session_id);
    if (sn <= 0 || (size_t)sn >= cap - n) {
        return 0;
    }
    n += (size_t)sn;
    if (cap - n < sizeof(MUSE_NOTE_FIELDS)) {
        return 0;
    }
    memcpy(out + n, MUSE_NOTE_FIELDS, sizeof(MUSE_NOTE_FIELDS));
    return n + sizeof(MUSE_NOTE_FIELDS) - 1;
}

void muse_chat_ext_subscribe_body(char *out, size_t cap, const char *session_id)
{
    if (session_id && session_id[0] && muse_chat_session_valid(session_id)) {
        snprintf(out, cap, "{\"session_id\":\"%s\"}", session_id);
    } else {
        strlcpy(out, "{}", cap);
    }
}

void muse_chat_ext_history_path(char *out, size_t cap, const char *session_id)
{
    bool has_sid = session_id && session_id[0] && muse_chat_session_valid(session_id);
    if (has_sid) {
        snprintf(out, cap, "/chat/history?session_id=%s&limit=1", session_id);
    } else {
        strlcpy(out, "/chat/history?limit=1", cap);
    }
}

char *muse_chat_ext_copy_prompt(const char *text, bool *truncated_out)
{
    if (truncated_out) {
        *truncated_out = false;
    }
    if (!text || !text[0]) {
        return NULL;
    }
    size_t max_bytes = MUSE_CHAT_LOG_MSG_MAX - 1;
    size_t raw = strlen(text);
    size_t take = raw;
    if (take > max_bytes) {
        size_t at = max_bytes;
        while (at > 0 && ((unsigned char)text[at] & 0xC0) == 0x80) {
            at--;
        }
        take = at;
        if (truncated_out) {
            *truncated_out = true;
        }
    }
    if (take == 0) {
        return NULL;
    }
    char *copy = heap_caps_malloc(take + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, text, take);
    copy[take] = '\0';
    return copy;
}

void muse_chat_ext_mark_dirty(muse_chat_ext_state_t *st)
{
    if (st) {
        __atomic_store_n(&st->dirty, true, __ATOMIC_SEQ_CST);
    }
}

bool muse_chat_ext_is_dirty(const muse_chat_ext_state_t *st)
{
    return st && __atomic_load_n(&st->dirty, __ATOMIC_SEQ_CST);
}

static bool take_dirty(muse_chat_ext_state_t *st)
{
    return st && __atomic_exchange_n(&st->dirty, false, __ATOMIC_SEQ_CST);
}

void muse_chat_ext_state_reset(muse_chat_ext_state_t *st)
{
    if (st) {
        st->sub_pending_create = false;
        st->backfill_deferred = false;
        st->last_anon_user_seq = 0;
        memset(st->pending_users, 0, sizeof(st->pending_users));
        memset(&st->hist, 0, sizeof(st->hist));
        st->reconcile_wait = false;
    }
}

void muse_chat_ext_on_connect(muse_chat_ext_state_t *st, bool has_pending)
{
    if (!st) {
        return;
    }
    /* A queued switch stays for apply_session_change(), which also cancels a turn or late reply it strands. */
    if (!muse_chat_ext_is_dirty(st)) {
        muse_chat_session_get(st->active_session);
    }
    if (!has_pending) {
        strlcpy(st->sub_session, st->active_session, sizeof(st->sub_session));
    }
    st->main_session_id[0] = '\0';
    muse_chat_ext_state_reset(st);
}

void muse_chat_ext_on_disconnect(muse_chat_ext_state_t *st)
{
    if (!st) {
        return;
    }
    if (st->hist.stream_id != 0 && st->hist.backfill) {
        st->backfill_skip = true;
        strlcpy(st->backfill_skip_session, st->sub_session, sizeof(st->backfill_skip_session));
    }
    st->log_epoch = 0;
    st->main_session_id[0] = '\0';
    muse_chat_ext_state_reset(st);
}

void muse_chat_ext_on_forget(muse_chat_ext_state_t *st)
{
    muse_chat_log_forget();
    if (!st) {
        return;
    }
    __atomic_store_n(&st->dirty, false, __ATOMIC_SEQ_CST);
    muse_chat_session_get(st->active_session);
    strlcpy(st->sub_session, st->active_session, sizeof(st->sub_session));
    st->main_session_id[0] = '\0';
    st->log_epoch = 0;
    st->backfill_skip = false;
    muse_chat_ext_state_reset(st);
}

void muse_chat_ext_prepare_turn(muse_chat_ext_state_t *st, const char *session_override,
                                char out_session[MUSE_CHAT_SESSION_MAX + 1], uint32_t *out_turn_seq,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return;
    }
    if (take_dirty(st)) {
        char want[MUSE_CHAT_SESSION_MAX + 1];
        muse_chat_session_get(want);
        if (strcmp(want, st->active_session) != 0) {
            if (ops && ops->clear_pending) {
                ops->clear_pending(ops_ctx);
            }
            strlcpy(st->active_session, want, sizeof(st->active_session));
        }
    }
    if (out_session) {
        strlcpy(out_session, session_override ? session_override : st->active_session, MUSE_CHAT_SESSION_MAX + 1);
    }
    if (out_turn_seq) {
        uint32_t seq = ++st->next_turn_seq;
        if (!seq) {
            seq = ++st->next_turn_seq;
        }
        *out_turn_seq = seq;
    }
}

bool muse_chat_ext_open_sub(muse_chat_ext_state_t *st, const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st || !ops || !ops->open_sub) {
        return false;
    }
    st->sub_pending_create = false;
    st->last_anon_user_seq = 0;
    char body[MUSE_CHAT_EXT_SUB_BODY_MAX];
    muse_chat_ext_subscribe_body(body, sizeof(body), st->sub_session);
    return ops->open_sub(ops_ctx, body);
}

static bool switch_subscription(muse_chat_ext_state_t *st, const char *target, bool connected,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    const char *want = target ? target : "";
    bool changed = strcmp(st->sub_session, want) != 0;
    strlcpy(st->sub_session, want, sizeof(st->sub_session));
    if (changed && ops) {
        if (ops->clear_pending) {
            ops->clear_pending(ops_ctx);
        }
        if (ops->clear_ui) {
            ops->clear_ui(ops_ctx);
        }
    }
    if (!connected) {
        return true;
    }
    if (ops && ops->close_streams) {
        ops->close_streams(ops_ctx);
    }
    muse_chat_ext_state_reset(st);
    if (!muse_chat_ext_open_sub(st, ops, ops_ctx)) {
        if (ops && ops->on_sub_failed) {
            ops->on_sub_failed(ops_ctx);
        }
        return false;
    }
    return true;
}

bool muse_chat_ext_ensure_turn_sub(muse_chat_ext_state_t *st, const char *target, bool connected,
                                   const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return true;
    }
    const char *want = target ? target : "";
    if (strcmp(st->sub_session, want) == 0) {
        return true;
    }
    return switch_subscription(st, want, connected, ops, ops_ctx);
}

void muse_chat_ext_apply_session_change(muse_chat_ext_state_t *st, bool in_turn, bool connected,
                                        bool has_pending, const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return;
    }
    __atomic_store_n(&st->dirty, false, __ATOMIC_SEQ_CST);
    char want[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(want);
    bool active_changed = strcmp(want, st->active_session) != 0;
    if (!active_changed && (in_turn || has_pending || strcmp(want, st->sub_session) == 0)) {
        if (!connected && ops && ops->schedule_reconnect) {
            ops->schedule_reconnect(ops_ctx);
        }
        return;
    }
    ESP_LOGI(TAG, "switching chat session: '%s' -> '%s'",
             st->active_session[0] ? st->active_session : "(main)", want[0] ? want : "(main)");
    /* Clear deferred backfill before fail_turn() runs turn_finish() so the old session isn't fetched. */
    st->backfill_deferred = false;
    if (ops && ops->clear_ui) {
        ops->clear_ui(ops_ctx);
    }
    if (in_turn && ops && ops->fail_turn) {
        ops->fail_turn(ops_ctx, "SESSION CHANGED");
    }
    if (ops && ops->clear_pending) {
        ops->clear_pending(ops_ctx);
    }
    strlcpy(st->active_session, want, sizeof(st->active_session));
    (void)switch_subscription(st, st->active_session, connected, ops, ops_ctx);
    if (!connected && ops && ops->schedule_reconnect) {
        ops->schedule_reconnect(ops_ctx);
    }
}

static void hist_begin_backfill(muse_chat_ext_state_t *st, const muse_chat_ext_ops_t *ops, void *ops_ctx);

void muse_chat_ext_poll(muse_chat_ext_state_t *st, bool idle, bool connected, bool subscribed,
                        bool has_pending, const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return;
    }
    if (take_dirty(st)) {
        muse_chat_ext_apply_session_change(st, !idle, connected, has_pending, ops, ops_ctx);
        return;
    }
    if (idle && connected && !has_pending && strcmp(st->sub_session, st->active_session) != 0) {
        (void)switch_subscription(st, st->active_session, connected, ops, ops_ctx);
        return;
    }
    if (idle && connected && subscribed && st->backfill_deferred) {
        st->backfill_deferred = false;
        hist_begin_backfill(st, ops, ops_ctx);
    }
}

void muse_chat_ext_observe_sub_ack(muse_chat_ext_state_t *st, cJSON *line)
{
    if (st) {
        learn_main_session_from_obj(st, st->sub_session, line);
    }
}

bool muse_chat_ext_ack_matches(const muse_chat_ext_state_t *st, const char *turn_session, cJSON *ack_obj)
{
    if (!turn_session || !turn_session[0]) {
        if (!ack_obj) {
            return true;
        }
        if (cJSON_IsTrue(cJSON_GetObjectItem(ack_obj, "is_thread"))) {
            return false;
        }
        const char *ack_sid = cJSON_GetStringValue(cJSON_GetObjectItem(ack_obj, "session_id"));
        if (ack_sid && ack_sid[0] && st && st->main_session_id[0] && strcmp(ack_sid, st->main_session_id) != 0) {
            return false;
        }
        return true;
    }
    if (!ack_obj) {
        return false;
    }
    const char *ack_sid = cJSON_GetStringValue(cJSON_GetObjectItem(ack_obj, "session_id"));
    return ack_sid && strcmp(ack_sid, turn_session) == 0 && cJSON_IsTrue(cJSON_GetObjectItem(ack_obj, "is_thread"));
}

bool muse_chat_ext_validate_ack(muse_chat_ext_state_t *st, const char *turn_session, cJSON *ack_obj,
                                char **sent_text, bool *sent_text_truncated,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!muse_chat_ext_ack_matches(st, turn_session, ack_obj)) {
        ESP_LOGW(TAG, "chat/stream ack did not confirm side session '%s'", turn_session ? turn_session : "");
        /* The HTTP 200 already delivered the upload; mark sent so muse_voice does not resend it. */
        if (ops && ops->emit_sent) {
            ops->emit_sent(ops_ctx);
        }
        if (ops && ops->fail_turn) {
            ops->fail_turn(ops_ctx, "WRONG CHAT SESSION");
        }
        return false;
    }
    learn_main_session_from_obj(st, turn_session, ack_obj);
    if (sent_text && !*sent_text && ack_obj) {
        const char *ack_text = extract_user_text(ack_obj);
        if (ack_text) {
            *sent_text = muse_chat_ext_copy_prompt(ack_text, sent_text_truncated);
        }
    }
    return true;
}

static void hist_begin_reconcile(muse_chat_ext_state_t *st, const char *session_id, uint32_t turn_seq,
                                 const char *user_id0, const char *user_id1, const char *first_reply_id,
                                 const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st || !ops || !ops->open_history) {
        return;
    }
    char path[MUSE_CHAT_EXT_HIST_PATH_MAX];
    muse_chat_ext_history_path(path, sizeof(path), session_id);
    int64_t id = ops->open_history(ops_ctx, path);
    if (!id) {
        return;
    }
    muse_chat_hist_t *h = &st->hist;
    memset(h, 0, sizeof(*h));
    h->stream_id = id;
    h->turn_seq = turn_seq;
    h->log_epoch = st->log_epoch;
    h->backfill = false;
    strlcpy(h->user_ids[0], user_id0 ? user_id0 : "", sizeof(h->user_ids[0]));
    strlcpy(h->user_ids[1], user_id1 ? user_id1 : "", sizeof(h->user_ids[1]));
    strlcpy(h->anchor_id, first_reply_id ? first_reply_id : "", sizeof(h->anchor_id));
}

static void hist_begin_backfill(muse_chat_ext_state_t *st, const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st || !ops || !ops->open_history || !st->log_epoch || st->hist.stream_id != 0) {
        return;
    }
    if (st->backfill_skip && strcmp(st->backfill_skip_session, st->sub_session) == 0) {
        return;
    }
    char path[MUSE_CHAT_EXT_HIST_PATH_MAX];
    muse_chat_ext_history_path(path, sizeof(path), st->sub_session);
    int64_t id = ops->open_history(ops_ctx, path);
    if (!id) {
        return;
    }
    muse_chat_hist_t *h = &st->hist;
    memset(h, 0, sizeof(*h));
    h->stream_id = id;
    h->log_epoch = st->log_epoch;
    h->backfill = true;
}

static bool resubscribe_and_reconcile(muse_chat_ext_state_t *st, uint32_t turn_seq,
                                      const char *user_id0, const char *user_id1, const char *first_reply_id,
                                      bool connected, const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!connected || !muse_chat_ext_open_sub(st, ops, ops_ctx)) {
        return false;
    }
    muse_chat_hist_t *r = &st->reconcile;
    memset(r, 0, sizeof(*r));
    r->turn_seq = turn_seq;
    strlcpy(r->user_ids[0], user_id0 ? user_id0 : "", sizeof(r->user_ids[0]));
    strlcpy(r->user_ids[1], user_id1 ? user_id1 : "", sizeof(r->user_ids[1]));
    strlcpy(r->anchor_id, first_reply_id ? first_reply_id : "", sizeof(r->anchor_id));
    st->reconcile_wait = true;
    return true;
}

void muse_chat_ext_after_chat_ack(muse_chat_ext_state_t *st, const char *turn_session, bool has_sub,
                                  bool *retried_404, uint32_t turn_seq, const char *user_id0,
                                  const char *user_id1, const char *sent_text, bool sent_text_truncated,
                                  const char *first_reply_id, bool connected,
                                  const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return;
    }
    const char *ack_id = (user_id0 && user_id0[0]) ? user_id0 : (user_id1 && user_id1[0] ? user_id1 : NULL);
    if (ack_id && sent_text && sent_text[0]) {
        muse_chat_log_insert_if_absent(st->log_epoch, turn_session, MUSE_CHAT_ROLE_USER, ack_id,
                                       sent_text, sent_text_truncated, first_reply_id);
    }
    if (!st->sub_pending_create || has_sub || !retried_404 || *retried_404 ||
        !turn_session || strcmp(turn_session, st->sub_session) != 0) {
        return;
    }
    *retried_404 = true;
    st->sub_pending_create = false;
    if (!resubscribe_and_reconcile(st, turn_seq, user_id0, user_id1, first_reply_id,
                                   connected, ops, ops_ctx)) {
        if (ops && ops->on_sub_failed) {
            ops->on_sub_failed(ops_ctx);
        }
    }
}

bool muse_chat_ext_handle_sub_404(muse_chat_ext_state_t *st, bool wait_reply, bool acked,
                                  bool *retried_404, const char *turn_session, uint32_t turn_seq,
                                  const char *user_id0, const char *user_id1, const char *first_reply_id,
                                  bool connected, const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return false;
    }
    if (wait_reply && acked && turn_session && strcmp(turn_session, st->sub_session) == 0) {
        if (retried_404 && !*retried_404) {
            *retried_404 = true;
            st->sub_pending_create = false;
            return resubscribe_and_reconcile(st, turn_seq, user_id0, user_id1, first_reply_id,
                                             connected, ops, ops_ctx);
        }
        /* Retry after ACK also returned 404: drop/reconnect rather than waiting without a subscription. */
        st->sub_pending_create = false;
        return false;
    }
    st->sub_pending_create = true;
    ESP_LOGI(TAG, "sub-session '%s' not created yet (HTTP 404); waiting for first send", st->sub_session);
    return true;
}

bool muse_chat_ext_event_matches(const muse_chat_ext_state_t *st, const char *sub_session,
                                 cJSON *payload, cJSON *line)
{
    const char *ev_sid = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "session_id"));
    if (!ev_sid || !ev_sid[0]) {
        ev_sid = cJSON_GetStringValue(cJSON_GetObjectItem(line, "session_id"));
    }
    cJSON *is_thread = cJSON_GetObjectItem(payload, "is_thread");
    if (!is_thread) {
        is_thread = cJSON_GetObjectItem(line, "is_thread");
    }
    if (sub_session && sub_session[0]) {
        return ev_sid && strcmp(ev_sid, sub_session) == 0;
    }
    if (cJSON_IsTrue(is_thread)) {
        return false;
    }
    if (ev_sid && ev_sid[0] && st && st->main_session_id[0]) {
        return strcmp(ev_sid, st->main_session_id) == 0;
    }
    return true;
}

static void log_assistant_before(uint32_t epoch, const char *session_id, const char *msg_id, const char *text,
                                 bool truncated, const char *before_id)
{
    if (!text || !text[0]) {
        return;
    }
    char *visible = NULL;
    if (strstr(text, "[[hatch_widget:")) {
        size_t len = strlen(text) + 1;
        visible = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (visible) {
            memcpy(visible, text, len);
            strip_widget_markers(visible);
            text = visible;
        }
    }
    if (text[0]) {
        muse_chat_log_upsert_before(epoch, session_id, MUSE_CHAT_ROLE_ASSISTANT, msg_id, text, truncated, before_id);
    }
    free(visible);
}

static void pending_user_track(muse_chat_ext_state_t *st, const char *id)
{
    if (!st || !id || !id[0]) {
        return;
    }
    for (int i = 0; i < MUSE_CHAT_EXT_PENDING_USERS; i++) {
        if (strcmp(st->pending_users[i].id, id) == 0) {
            return;
        }
    }
    int slot = -1;
    for (int i = 0; i < MUSE_CHAT_EXT_PENDING_USERS; i++) {
        if (!st->pending_users[i].id[0]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        memmove(&st->pending_users[0], &st->pending_users[1],
                (MUSE_CHAT_EXT_PENDING_USERS - 1) * sizeof(st->pending_users[0]));
        slot = MUSE_CHAT_EXT_PENDING_USERS - 1;
    }
    strlcpy(st->pending_users[slot].id, id, sizeof(st->pending_users[slot].id));
    st->pending_users[slot].before_id[0] = '\0';
}

static void pending_user_anchor(muse_chat_ext_state_t *st, const char *logged_id)
{
    if (!st || !logged_id || !logged_id[0]) {
        return;
    }
    for (int i = 0; i < MUSE_CHAT_EXT_PENDING_USERS; i++) {
        if (st->pending_users[i].id[0] && !st->pending_users[i].before_id[0] &&
            strcmp(st->pending_users[i].id, logged_id) != 0) {
            strlcpy(st->pending_users[i].before_id, logged_id, sizeof(st->pending_users[i].before_id));
        }
    }
}

static bool pending_user_take(muse_chat_ext_state_t *st, const char *id, char *before_out, size_t cap)
{
    if (before_out && cap) {
        before_out[0] = '\0';
    }
    if (!st || !id || !id[0]) {
        return false;
    }
    for (int i = 0; i < MUSE_CHAT_EXT_PENDING_USERS; i++) {
        if (strcmp(st->pending_users[i].id, id) == 0) {
            char prev_anchor[80];
            strlcpy(prev_anchor, st->pending_users[i].before_id, sizeof(prev_anchor));
            if (before_out && cap) {
                strlcpy(before_out, prev_anchor, cap);
            }
            /* Earlier pending rows sharing this anchor now precede id once id is inserted. */
            for (int j = 0; j < i; j++) {
                if (st->pending_users[j].id[0] &&
                    (!st->pending_users[j].before_id[0] || strcmp(st->pending_users[j].before_id, prev_anchor) == 0)) {
                    strlcpy(st->pending_users[j].before_id, id, sizeof(st->pending_users[j].before_id));
                }
            }
            if (i < MUSE_CHAT_EXT_PENDING_USERS - 1) {
                memmove(&st->pending_users[i], &st->pending_users[i + 1],
                        (MUSE_CHAT_EXT_PENDING_USERS - 1 - i) * sizeof(st->pending_users[0]));
            }
            memset(&st->pending_users[MUSE_CHAT_EXT_PENDING_USERS - 1], 0, sizeof(st->pending_users[0]));
            return true;
        }
    }
    return false;
}

void muse_chat_ext_log_assistant(muse_chat_ext_state_t *st, const char *session_id, const char *msg_id,
                                 const char *text, bool truncated)
{
    uint32_t epoch = st ? st->log_epoch : 0;
    log_assistant_before(epoch, session_id, msg_id, text, truncated, NULL);
    if (st && msg_id && msg_id[0] && strcmp(session_id ? session_id : "", st->sub_session) == 0) {
        pending_user_anchor(st, msg_id);
    }
}

void muse_chat_ext_log_event(muse_chat_ext_state_t *st, const char *event, cJSON *payload, cJSON *line,
                             muse_chat_ext_reply_text_fn reply_fn)
{
    if (!st || !event || !payload) {
        return;
    }
    if (!strcmp(event, "message.user") || !strcmp(event, "message.assistant")) {
        st->backfill_skip = false;
    }
    const char *logged_id = NULL;
    if (strcmp(event, "message.user") == 0) {
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "role"));
        if (!role || !strcmp(role, "user")) {
            const char *id = extract_id(payload, line);
            if (cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready"))) {
                pending_user_track(st, id);
                return;
            }
            const char *text = extract_user_text(payload);
            if (text) {
                if (!id) {
                    cJSON *seq = cJSON_GetObjectItem(line, "seq");
                    if (cJSON_IsNumber(seq)) {
                        int64_t v = (int64_t)seq->valuedouble;
                        if (v > 0 && v <= st->last_anon_user_seq) {
                            return;
                        }
                        if (v > st->last_anon_user_seq) {
                            st->last_anon_user_seq = v;
                        }
                    }
                }
                char before[80];
                bool was_pending = pending_user_take(st, id, before, sizeof(before));
                muse_chat_log_upsert_before(st->log_epoch, st->sub_session, MUSE_CHAT_ROLE_USER, id, text, false,
                                            before[0] ? before : NULL);
                logged_id = id;
                if (!was_pending) {
                    pending_user_anchor(st, id);
                }
            }
        }
    } else if (strcmp(event, "message.assistant") == 0 &&
               !cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready")) && reply_fn) {
        const char *id = extract_id(payload, line);
        char *owned = NULL;
        const char *text = reply_fn(payload, id, &owned);
        if (text && text[0]) {
            muse_chat_ext_log_assistant(st, st->sub_session, id, text, false);
            logged_id = id;
        }
        free(owned);
    }
    if (logged_id && logged_id[0] && st->hist.stream_id != 0 && st->hist.backfill && !st->hist.anchor_id[0]) {
        strlcpy(st->hist.anchor_id, logged_id, sizeof(st->hist.anchor_id));
        cJSON *seq = cJSON_GetObjectItem(line, "seq");
        st->hist.anchor_seq = cJSON_IsNumber(seq) ? (int64_t)seq->valuedouble : 0;
        const char *ts = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "created_at"));
        if (!ts || !ts[0]) ts = cJSON_GetStringValue(cJSON_GetObjectItem(line, "created_at"));
        strlcpy(st->hist.anchor_created_at, ts ? ts : "", sizeof(st->hist.anchor_created_at));
    }
}

void muse_chat_ext_on_sub_ready(muse_chat_ext_state_t *st, bool idle,
                                const muse_chat_ext_ops_t *ops, void *ops_ctx)
{
    if (!st) {
        return;
    }
    if (st->reconcile_wait) {
        st->reconcile_wait = false;
        muse_chat_hist_t *r = &st->reconcile;
        hist_begin_reconcile(st, st->sub_session, r->turn_seq, r->user_ids[0], r->user_ids[1], r->anchor_id,
                             ops, ops_ctx);
    }
    if (idle) {
        st->backfill_deferred = false;
        hist_begin_backfill(st, ops, ops_ctx);
    } else {
        st->backfill_deferred = true;
    }
}

static bool array_is_reverse_chronological(cJSON *arr)
{
    int n = cJSON_GetArraySize(arr);
    if (n < 2) {
        return false;
    }
    cJSON *first = cJSON_GetArrayItem(arr, 0);
    cJSON *last = cJSON_GetArrayItem(arr, n - 1);
    cJSON *s0 = cJSON_GetObjectItem(first, "seq");
    cJSON *s1 = cJSON_GetObjectItem(last, "seq");
    if (cJSON_IsNumber(s0) && cJSON_IsNumber(s1)) {
        return s0->valuedouble > s1->valuedouble;
    }
    const char *ts0 = cJSON_GetStringValue(cJSON_GetObjectItem(first, "created_at"));
    const char *ts1 = cJSON_GetStringValue(cJSON_GetObjectItem(last, "created_at"));
    if (ts0 && ts1 && strcmp(ts0, ts1) != 0) {
        return strcmp(ts0, ts1) > 0;
    }
    return false;
}

void muse_chat_ext_process_history(muse_chat_ext_state_t *st, uint32_t epoch, const char *json,
                                   const char *sub_session, bool wait_reply, const char *user_id0,
                                   const char *user_id1, const char *first_reply_id,
                                   muse_chat_ext_reply_text_fn reply_fn,
                                   muse_chat_ext_recover_fn recover_fn)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        return;
    }
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *obj = cJSON_IsObject(result) ? result : root;
    const char *obj_sid = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "session_id"));
    cJSON *obj_thread = cJSON_GetObjectItem(obj, "is_thread");
    if (sub_session && sub_session[0]) {
        if ((obj_sid && obj_sid[0] && strcmp(obj_sid, sub_session) != 0) ||
            ((!obj_sid || !obj_sid[0]) && cJSON_IsFalse(obj_thread))) {
            cJSON_Delete(root);
            return;
        }
    } else {
        if (cJSON_IsTrue(obj_thread) ||
            (obj_sid && obj_sid[0] && st && st->main_session_id[0] && strcmp(obj_sid, st->main_session_id) != 0)) {
            cJSON_Delete(root);
            return;
        }
    }
    learn_main_session_from_obj(st, sub_session, obj);
    bool env_is_sub = sub_session && sub_session[0] && obj_sid && strcmp(obj_sid, sub_session) == 0;
    cJSON *arr = cJSON_GetObjectItem(obj, "chat_events");
    if (!cJSON_IsArray(arr)) {
        arr = cJSON_GetObjectItem(obj, "messages");
    }

    int count = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    bool rev = count >= 2 && array_is_reverse_chronological(arr);
    int logged = 0;
    bool passed_anchor = false;

    for (int k = 0; k < count; k++) {
        cJSON *item = cJSON_GetArrayItem(arr, rev ? (count - 1 - k) : k);
        if (!cJSON_IsObject(item)) {
            continue;
        }
        cJSON *payload = cJSON_GetObjectItem(item, "payload");
        cJSON *row = cJSON_IsObject(payload) ? payload : item;
        if (st && (!sub_session || !sub_session[0]) && !st->main_session_id[0]) {
            learn_main_session_from_obj(st, sub_session, row);
        }
        const char *row_sid = cJSON_GetStringValue(cJSON_GetObjectItem(row, "session_id"));
        if (!row_sid || !row_sid[0]) row_sid = cJSON_GetStringValue(cJSON_GetObjectItem(item, "session_id"));
        bool inherits_sub = env_is_sub && (!row_sid || !row_sid[0]);
        if (!inherits_sub && !muse_chat_ext_event_matches(st, sub_session, row, item)) {
            continue;
        }
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(row, "role"));
        const char *ev_name = cJSON_GetStringValue(cJSON_GetObjectItem(item, "event_name"));
        if (!ev_name) ev_name = cJSON_GetStringValue(cJSON_GetObjectItem(item, "event"));
        const char *id = extract_id(row, item);
        bool is_user = (role && !strcmp(role, "user")) || (ev_name && !strcmp(ev_name, "message.user"));
        bool is_asst = (role && !strcmp(role, "assistant")) || (ev_name && !strcmp(ev_name, "message.assistant"));
        if (!is_user && !is_asst) {
            continue;
        }
        if (cJSON_IsFalse(cJSON_GetObjectItem(row, "display_text_ready"))) {
            continue;
        }

        if (id && first_reply_id && first_reply_id[0] && strcmp(id, first_reply_id) == 0) {
            passed_anchor = true;
        }
        /* Backfill must not overwrite a row already logged live (potentially newer text). */
        if (st && st->hist.backfill && id && id[0] &&
            muse_chat_log_has(sub_session, is_user ? MUSE_CHAT_ROLE_USER : MUSE_CHAT_ROLE_ASSISTANT, id)) {
            continue;
        }
        /* For racing backfill items without the live anchor in the same page, only insert
         * before anchor_id when seq/created_at proves the history item predates it. */
        bool use_anchor = !passed_anchor && first_reply_id && first_reply_id[0];
        if (use_anchor && st && st->hist.backfill) {
            cJSON *rseq = cJSON_GetObjectItem(item, "seq");
            if (!cJSON_IsNumber(rseq)) rseq = cJSON_GetObjectItem(row, "seq");
            int64_t rv = cJSON_IsNumber(rseq) ? (int64_t)rseq->valuedouble : 0;
            const char *rts = cJSON_GetStringValue(cJSON_GetObjectItem(row, "created_at"));
            if (!rts || !rts[0]) rts = cJSON_GetStringValue(cJSON_GetObjectItem(item, "created_at"));
            if (rv > 0 && st->hist.anchor_seq > 0) {
                use_anchor = rv < st->hist.anchor_seq;
            } else if (rts && rts[0] && st->hist.anchor_created_at[0]) {
                use_anchor = strcmp(rts, st->hist.anchor_created_at) < 0;
            } else {
                use_anchor = false;
            }
        }
        /* Anchor before the next already-cached message in this page so older backfilled
         * entries precede newer cached entries; stop using first_reply_id once passed. */
        const char *before = use_anchor ? first_reply_id : NULL;
        for (int j = k + 1; j < count; j++) {
            cJSON *next_item = cJSON_GetArrayItem(arr, rev ? (count - 1 - j) : j);
            if (!cJSON_IsObject(next_item)) {
                continue;
            }
            cJSON *next_payload = cJSON_GetObjectItem(next_item, "payload");
            cJSON *next_row = cJSON_IsObject(next_payload) ? next_payload : next_item;
            const char *nid = extract_id(next_row, next_item);
            if (!nid || !nid[0]) {
                continue;
            }
            const char *nrole = cJSON_GetStringValue(cJSON_GetObjectItem(next_row, "role"));
            const char *nev = cJSON_GetStringValue(cJSON_GetObjectItem(next_item, "event_name"));
            if (!nev) nev = cJSON_GetStringValue(cJSON_GetObjectItem(next_item, "event"));
            bool nu = (nrole && !strcmp(nrole, "user")) || (nev && !strcmp(nev, "message.user"));
            bool na = (nrole && !strcmp(nrole, "assistant")) || (nev && !strcmp(nev, "message.assistant"));
            if ((nu && muse_chat_log_has(sub_session, MUSE_CHAT_ROLE_USER, nid)) ||
                (na && muse_chat_log_has(sub_session, MUSE_CHAT_ROLE_ASSISTANT, nid))) {
                before = nid;
                break;
            }
        }

        if (is_user) {
            const char *text = extract_user_text(row);
            if (text) {
                muse_chat_log_upsert_before(epoch, sub_session, MUSE_CHAT_ROLE_USER, id, text, false, before);
                logged++;
            }
        } else {
            bool has_reply_text = false;
            if (reply_fn) {
                char *owned = NULL;
                const char *text = reply_fn(row, id, &owned);
                if (text && text[0]) {
                    has_reply_text = true;
                    log_assistant_before(epoch, sub_session, id, text, false, before);
                    logged++;
                }
                free(owned);
            }
            if (id && has_reply_text && wait_reply && recover_fn) {
                const char *parent = extract_parent(row);
                bool matches = parent && parent[0] &&
                               ((user_id0 && user_id0[0] && !strcmp(parent, user_id0)) ||
                                (user_id1 && user_id1[0] && !strcmp(parent, user_id1)));
                if (matches) {
                    recover_fn(row, item);
                }
            }
        }
    }
    (void)logged;
    ESP_LOGI(TAG, "history loaded: items=%d logged=%d rev=%d", count, logged, (int)rev);
    cJSON_Delete(root);
}

void muse_chat_ext_hist_append(char **buf, size_t *cap, size_t *len, bool *overflow,
                               const uint8_t *data, size_t data_len, size_t max_cap)
{
    if (!buf || !cap || !len || !overflow || !data || !data_len || !*buf || !*cap) {
        return;
    }
    if (*len + data_len >= *cap && !*overflow && *cap < max_cap) {
        size_t want = *cap;
        while (want <= *len + data_len && want < max_cap) {
            want *= 2;
        }
        if (want > max_cap) {
            want = max_cap;
        }
        char *grown = heap_caps_realloc(*buf, want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (grown) {
            *buf = grown;
            *cap = want;
        }
    }
    size_t room = *cap > *len + 1 ? *cap - 1 - *len : 0;
    size_t take = data_len < room ? data_len : room;
    if (take < data_len) {
        *overflow = true;
    }
    if (take) {
        memcpy(*buf + *len, data, take);
        *len += take;
    }
}

void muse_chat_ext_hist_response(muse_chat_ext_state_t *st, int64_t stream_id, bool ok, const char *json,
                                 bool wait_reply, uint32_t cur_turn_seq, const char *cur_first_reply_id,
                                 muse_chat_ext_reply_text_fn reply_fn, muse_chat_ext_recover_fn recover_fn)
{
    if (!st || !stream_id || stream_id != st->hist.stream_id) {
        return;
    }
    muse_chat_hist_t *h = &st->hist;
    h->stream_id = 0;
    if (!ok) {
        return;
    }
    if (h->backfill) {
        const char *anchor = h->anchor_id[0] ? h->anchor_id : NULL;
        muse_chat_ext_process_history(st, h->log_epoch, json, st->sub_session, false, NULL, NULL, anchor,
                                      reply_fn, NULL);
        return;
    }
    bool same_turn_id = cur_turn_seq != 0 && (cur_turn_seq == h->turn_seq);
    bool same_turn_active = wait_reply && same_turn_id;
    const char *anchor = h->anchor_id[0] ? h->anchor_id
                       : (same_turn_id && cur_first_reply_id && cur_first_reply_id[0] ? cur_first_reply_id : NULL);
    muse_chat_ext_process_history(st, h->log_epoch, json, st->sub_session, same_turn_active,
                                  h->user_ids[0], h->user_ids[1], anchor, reply_fn, recover_fn);
}
