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

#include "muse_chat_sessions.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_random.h"
static const char *TAG = "muse_chat_sess";
#else
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "muse_owner_keys.h"

#define MUSE_SETTINGS_KEY_CHAT_SESSION "chat_sid"   /* active session, as older firmware saves it */
#define MUSE_SETTINGS_KEY_CHAT_SESSIONS "chat_sids"
#define ACTIVE_LINE "@ "   /* older firmware skips this line as not a UUID */
#define STATE_BUF_LEN (sizeof(ACTIVE_LINE) + MUSE_CHAT_SESSION_MAX + \
                       MUSE_CHAT_SESSIONS_MAX * (MUSE_CHAT_SESSION_MAX + MUSE_CHAT_LABEL_MAX + 2) + 1)

static SemaphoreHandle_t s_lock;
static nvs_handle_t s_nvs;
static bool s_nvs_open;
static bool s_erase_pending;
static bool s_loaded;   /* RAM holds what NVS has; changes are saved only then */
static muse_chat_session_cb_t s_listener;

static char s_active[MUSE_CHAT_SESSION_MAX + 1];
static muse_chat_session_info_t s_list[MUSE_CHAT_SESSIONS_MAX];
static size_t s_count;
static char s_buf[STATE_BUF_LEN];
static muse_chat_session_info_t s_snap[MUSE_CHAT_SESSIONS_MAX];
static size_t s_snap_count;

#define LOCKED(body) do { xSemaphoreTake(s_lock, portMAX_DELAY); body; xSemaphoreGive(s_lock); } while (0)

static bool is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool muse_chat_session_is_uuid(const char *id)
{
    if (!id) {
        return false;
    }
    for (size_t i = 0; i < MUSE_CHAT_UUID_LEN; i++) {
        char c = id[i];
        if (!c) {
            return false;
        }
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else if (!is_hex(c)) {
            return false;
        }
    }
    return id[MUSE_CHAT_UUID_LEN] == '\0';
}

bool muse_chat_session_valid(const char *id)
{
    if (!id || !id[0]) {
        return false;
    }
    if (strcasecmp(id, "main") == 0) {
        return false;
    }
    size_t len = 0;
    for (const char *p = id; *p; p++, len++) {
        if (len >= MUSE_CHAT_SESSION_MAX) {
            return false;
        }
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
            return false;
        }
    }
    return len > 0;
}

bool muse_chat_label_valid(const char *label)
{
    if (!label || !label[0] || strcasecmp(label, "main") == 0) {
        return false;
    }
    size_t len = 0;
    for (const char *p = label; *p; p++, len++) {
        if (len >= MUSE_CHAT_LABEL_MAX) {
            return false;
        }
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
            return false;
        }
    }
    return len > 0;
}

static void lower_uuid(const char *in, char out[MUSE_CHAT_SESSION_MAX + 1])
{
    for (size_t i = 0; i < MUSE_CHAT_UUID_LEN; i++) {
        out[i] = (char)tolower((unsigned char)in[i]);
    }
    out[MUSE_CHAT_UUID_LEN] = '\0';
}

static void generate_uuid_v4(char out[MUSE_CHAT_SESSION_MAX + 1])
{
    uint8_t b[16];
#ifdef ESP_PLATFORM
    esp_fill_random(b, sizeof(b));
#else
    static uint32_t s_seq = 1;
    uint32_t v = s_seq++;
    for (size_t i = 0; i < sizeof(b); i++) {
        v = v * 1664525u + 1013904223u;
        b[i] = (uint8_t)(v >> 24);
    }
#endif
    b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);
    snprintf(out, MUSE_CHAT_SESSION_MAX + 1,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void default_label_from_uuid(const char *uuid, char out[MUSE_CHAT_LABEL_MAX + 1])
{
    memcpy(out, uuid, 8);
    out[8] = '\0';
}

static int find_by_id_locked(const char *id)
{
    for (size_t i = 0; i < s_count; i++) {
        if (strcasecmp(s_list[i].id, id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int find_by_label_locked(const char *label)
{
    for (size_t i = 0; i < s_count; i++) {
        if (strcasecmp(s_list[i].label, label) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int find_any_locked(const char *id_or_label)
{
    int idx = find_by_id_locked(id_or_label);
    return idx >= 0 ? idx : find_by_label_locked(id_or_label);
}

static void unique_uuid_label_locked(const char *uuid, char out[MUSE_CHAT_LABEL_MAX + 1])
{
    default_label_from_uuid(uuid, out);
    if (find_by_label_locked(out) < 0) {
        return;
    }
    for (unsigned n = 2; n <= 99; n++) {
        snprintf(out, MUSE_CHAT_LABEL_MAX + 1, "%.8s-%u", uuid, n);
        if (find_by_label_locked(out) < 0) {
            return;
        }
    }
}

/* Saves the list with the active id as its first line, "@ <active id>" ("" = Main), then
 * one "<uuid> <label>" line each, in one write. */
static esp_err_t save_state_locked(const char *active)
{
    int n = snprintf(s_buf, sizeof(s_buf), ACTIVE_LINE "%s", active);
    if (n < 0 || (size_t)n >= sizeof(s_buf)) {
        return ESP_ERR_NO_MEM;
    }
    size_t pos = (size_t)n;
    for (size_t i = 0; i < s_count; i++) {
        n = snprintf(s_buf + pos, sizeof(s_buf) - pos, "\n%s %s", s_list[i].id, s_list[i].label);
        if (n < 0 || (size_t)n >= sizeof(s_buf) - pos) {
            return ESP_ERR_NO_MEM;
        }
        pos += (size_t)n;
    }
    esp_err_t err = nvs_set_str(s_nvs, MUSE_SETTINGS_KEY_CHAT_SESSIONS, s_buf);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    /* For older firmware after a downgrade; this firmware doesn't read chat_sid once the
     * list has its active line, so a failure here doesn't fail the save. */
    if (err == ESP_OK && nvs_set_str(s_nvs, MUSE_SETTINGS_KEY_CHAT_SESSION, active) == ESP_OK) {
        (void)nvs_commit(s_nvs);
    }
    return err;
}

static void snapshot_locked(void)
{
    memcpy(s_snap, s_list, sizeof(s_list));
    s_snap_count = s_count;
}

/* Saves the list as changed since snapshot_locked() with active selected, or, if err
 * or the save fails, puts the list back as it was. */
static esp_err_t apply_locked(esp_err_t err, const char *active)
{
    if (err == ESP_OK && !s_loaded) {
        err = ESP_ERR_INVALID_STATE;   /* a reload failed since the caller checked */
    }
    if (err == ESP_OK) {
        err = save_state_locked(active);
    }
    if (err == ESP_OK) {
        if (active != s_active) {
            strlcpy(s_active, active, sizeof(s_active));
        }
    } else {
        memcpy(s_list, s_snap, sizeof(s_list));
        s_count = s_snap_count;
    }
    return err;
}

static bool erase_nvs_keys(nvs_handle_t h)
{
    esp_err_t e1 = nvs_erase_key(h, MUSE_SETTINGS_KEY_CHAT_SESSION);
    esp_err_t e2 = nvs_erase_key(h, MUSE_SETTINGS_KEY_CHAT_SESSIONS);
    bool erased = (e1 == ESP_OK || e1 == ESP_ERR_NVS_NOT_FOUND) &&
                  (e2 == ESP_OK || e2 == ESP_ERR_NVS_NOT_FOUND);
    esp_err_t ec = erased ? nvs_commit(h) : ESP_FAIL;
    if (erased && ec == ESP_OK) {
        return true;
    }
    /* Fallback: overwrite with empty strings so old account UUIDs cannot reload on reboot. */
    esp_err_t w1 = nvs_set_str(h, MUSE_SETTINGS_KEY_CHAT_SESSION, "");
    esp_err_t w2 = nvs_set_str(h, MUSE_SETTINGS_KEY_CHAT_SESSIONS, "");
    esp_err_t wc = (w1 == ESP_OK && w2 == ESP_OK) ? nvs_commit(h) : ESP_FAIL;
    if (wc == ESP_OK) {
        return true;
    }
    ESP_LOGW(TAG, "failed to clear chat sessions in NVS (erase %d/%d/%d, overwrite %d/%d/%d)",
             (int)e1, (int)e2, (int)ec, (int)w1, (int)w2, (int)wc);
    return false;
}

static bool read_ok(esp_err_t err)
{
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

static esp_err_t load_locked(void)
{
    s_loaded = false;
    if (s_erase_pending && s_nvs_open) {
        if (erase_nvs_keys(s_nvs)) {
            s_erase_pending = false;
        } else {
            s_active[0] = '\0';
            s_count = 0;
            memset(s_list, 0, sizeof(s_list));
            return ESP_FAIL;
        }
    }
    s_active[0] = '\0';
    s_count = 0;
    memset(s_list, 0, sizeof(s_list));

    char active[MUSE_CHAT_SESSION_MAX + 1] = "";
    char *list_buf = s_buf;
    size_t n = sizeof(s_buf);
    esp_err_t list_err = nvs_get_str(s_nvs, MUSE_SETTINGS_KEY_CHAT_SESSIONS, s_buf, &n);
    esp_err_t act_err = ESP_OK;
    if (list_err == ESP_OK && strncmp(s_buf, ACTIVE_LINE, strlen(ACTIVE_LINE)) == 0) {
        char *nl = strchr(s_buf, '\n');
        if (nl) {
            *nl = '\0';
        }
        strlcpy(active, s_buf + strlen(ACTIVE_LINE), sizeof(active));
        list_buf = nl ? nl + 1 : s_buf + strlen(s_buf);
    } else if (read_ok(list_err)) {
        /* Saved by older firmware, which keeps the active session in its own key. */
        n = sizeof(active);
        act_err = nvs_get_str(s_nvs, MUSE_SETTINGS_KEY_CHAT_SESSION, active, &n);
    }
    if (!read_ok(list_err) || !read_ok(act_err)) {
        /* Loading part of it would let the next save drop the rest. */
        ESP_LOGW(TAG, "chat sessions unreadable (%d/%d)", (int)list_err, (int)act_err);
        return read_ok(list_err) ? act_err : list_err;
    }
    bool must_save = false;

    bool seed_default = (list_err == ESP_ERR_NVS_NOT_FOUND);
    if (list_err == ESP_OK) {
        bool had_text = list_buf[0] != '\0';
        char *p = list_buf;
        while (*p && s_count < MUSE_CHAT_SESSIONS_MAX) {
            char *nl = strchr(p, '\n');
            if (nl) {
                *nl = '\0';
            }
            char *sp = strchr(p, ' ');
            const char *lbl = NULL;
            if (sp) {
                *sp = '\0';
                lbl = sp + 1;
            }
            if (muse_chat_session_is_uuid(p) && find_by_id_locked(p) < 0) {
                lower_uuid(p, s_list[s_count].id);
                if (lbl && muse_chat_label_valid(lbl) && find_by_label_locked(lbl) < 0) {
                    strlcpy(s_list[s_count].label, lbl, sizeof(s_list[0].label));
                } else {
                    unique_uuid_label_locked(s_list[s_count].id, s_list[s_count].label);
                }
                s_count++;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        if (had_text && s_count == 0) {
            seed_default = true;
        }
    }
    if (seed_default) {
        generate_uuid_v4(s_list[0].id);
        strlcpy(s_list[0].label, MUSE_CHAT_SESSION_DEFAULT, sizeof(s_list[0].label));
        s_count = 1;
        must_save = true;
    }

    if (act_err == ESP_ERR_NVS_NOT_FOUND || (act_err == ESP_OK && active[0] && !muse_chat_session_is_uuid(active))) {
        if (s_count > 0) {
            strlcpy(s_active, s_list[0].id, sizeof(s_active));
            must_save = true;
        }
    } else if (act_err == ESP_OK && active[0]) {
        lower_uuid(active, s_active);
        if (find_by_id_locked(s_active) < 0 && s_count < MUSE_CHAT_SESSIONS_MAX) {
            strlcpy(s_list[s_count].id, s_active, sizeof(s_list[0].id));
            unique_uuid_label_locked(s_active, s_list[s_count].label);
            s_count++;
        }
    }

    if (must_save) {
        esp_err_t err = save_state_locked(s_active);
        if (err != ESP_OK) {
            /* Never leave an unsaved random UUID active. */
            s_active[0] = '\0';
            s_count = 0;
            memset(s_list, 0, sizeof(s_list));
            return err;
        }
    }
    s_loaded = true;
    return ESP_OK;
}

esp_err_t muse_chat_sessions_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    if (!s_nvs_open) {
        esp_err_t err = nvs_open(MUSE_SETTINGS_NS, NVS_READWRITE, &s_nvs);
        if (err != ESP_OK) {
            return err;
        }
        s_nvs_open = true;
    }
    esp_err_t err = ESP_OK;
    LOCKED({ err = load_locked(); });
    return err;
}

void muse_chat_sessions_set_listener(muse_chat_session_cb_t cb)
{
    s_listener = cb;
}

void muse_chat_sessions_forget(void)
{
    if (!s_lock) {
        nvs_handle_t h;
        if (nvs_open(MUSE_SETTINGS_NS, NVS_READWRITE, &h) == ESP_OK) {
            s_erase_pending = !erase_nvs_keys(h);
            nvs_close(h);
        } else {
            s_erase_pending = true;
        }
        return;
    }
    LOCKED({
        s_active[0] = '\0';
        s_count = 0;
        memset(s_list, 0, sizeof(s_list));
        if (s_nvs_open) {
            s_erase_pending = !erase_nvs_keys(s_nvs);
        } else {
            s_erase_pending = true;
        }
    });
    if (s_listener) {
        s_listener();
    }
}

void muse_chat_session_get(char out[MUSE_CHAT_SESSION_MAX + 1])
{
    if (!out) {
        return;
    }
    if (!s_lock) {
        out[0] = '\0';
        return;
    }
    LOCKED({ strlcpy(out, s_active, MUSE_CHAT_SESSION_MAX + 1); });
}

void muse_chat_session_label_for(const char *id, char out[MUSE_CHAT_LABEL_MAX + 1])
{
    if (!out) {
        return;
    }
    out[0] = '\0';
    if (!id || !id[0]) {
        return;
    }
    if (!s_lock) {
        strlcpy(out, id, MUSE_CHAT_LABEL_MAX + 1);
        return;
    }
    LOCKED({
        int idx = find_by_id_locked(id);
        if (idx >= 0) {
            strlcpy(out, s_list[idx].label, MUSE_CHAT_LABEL_MAX + 1);
        } else if (muse_chat_session_is_uuid(id)) {
            default_label_from_uuid(id, out);
        } else {
            strlcpy(out, id, MUSE_CHAT_LABEL_MAX + 1);
        }
    });
}

void muse_chat_session_label_get(char out[MUSE_CHAT_LABEL_MAX + 1])
{
    if (!out) {
        return;
    }
    char cur[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(cur);
    muse_chat_session_label_for(cur, out);
}

size_t muse_chat_sessions_list(muse_chat_session_info_t *out, size_t max)
{
    if (!s_lock) {
        return 0;
    }
    size_t count = 0;
    LOCKED({
        count = s_count;
        if (out && max) {
            size_t n = count < max ? count : max;
            memcpy(out, s_list, n * sizeof(*out));
        }
    });
    return count;
}

static esp_err_t append_entry_locked(const char *uuid_lower, const char *label)
{
    if (s_count >= MUSE_CHAT_SESSIONS_MAX) {
        return ESP_ERR_NO_MEM;
    }
    strlcpy(s_list[s_count].id, uuid_lower, sizeof(s_list[0].id));
    strlcpy(s_list[s_count].label, label, sizeof(s_list[0].label));
    s_count++;
    return ESP_OK;
}

/* Adds norm under lbl, or renames it if already saved; an empty lbl keeps the saved
 * label or uses the 8-char id. Fills lbl with the label used. Changes RAM only. */
static esp_err_t upsert_labeled_locked(const char *norm, char lbl[MUSE_CHAT_LABEL_MAX + 1])
{
    int by_id = find_by_id_locked(norm);
    if (!lbl[0]) {
        if (by_id >= 0) {
            strlcpy(lbl, s_list[by_id].label, MUSE_CHAT_LABEL_MAX + 1);
        } else {
            unique_uuid_label_locked(norm, lbl);
        }
    }
    int by_lbl = find_by_label_locked(lbl);
    if (by_id < 0) {
        return by_lbl >= 0 ? ESP_ERR_INVALID_ARG : append_entry_locked(norm, lbl);
    }
    if (by_lbl >= 0 && by_lbl != by_id) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(s_list[by_id].label, lbl, sizeof(s_list[0].label));
    return ESP_OK;
}

static esp_err_t prep_labeled(const char *uuid, const char *label, char norm[MUSE_CHAT_SESSION_MAX + 1],
                              char lbl[MUSE_CHAT_LABEL_MAX + 1])
{
    if (!muse_chat_session_is_uuid(uuid)) {
        return ESP_ERR_INVALID_ARG;
    }
    lower_uuid(uuid, norm);
    lbl[0] = '\0';
    if (label && label[0]) {
        if (!muse_chat_label_valid(label)) {
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(lbl, label, MUSE_CHAT_LABEL_MAX + 1);
    }
    return (s_lock && s_nvs_open && s_loaded) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t muse_chat_session_add_labeled(const char *uuid, const char *label)
{
    char norm[MUSE_CHAT_SESSION_MAX + 1];
    char lbl[MUSE_CHAT_LABEL_MAX + 1];
    esp_err_t err = prep_labeled(uuid, label, norm, lbl);
    if (err != ESP_OK) {
        return err;
    }
    LOCKED({
        snapshot_locked();
        err = apply_locked(upsert_labeled_locked(norm, lbl), s_active);
    });
    return err;
}

esp_err_t muse_chat_session_set_labeled(const char *uuid, const char *label)
{
    char norm[MUSE_CHAT_SESSION_MAX + 1];
    char lbl[MUSE_CHAT_LABEL_MAX + 1];
    esp_err_t err = prep_labeled(uuid, label, norm, lbl);
    if (err != ESP_OK) {
        return err;
    }
    bool changed = false;
    LOCKED({
        snapshot_locked();
        changed = strcmp(s_active, norm) != 0;
        err = apply_locked(upsert_labeled_locked(norm, lbl), norm);
    });
    if (err == ESP_OK && changed) {
        ESP_LOGI(TAG, "chat session: %s (%s)", lbl, norm);
        if (s_listener) {
            s_listener();
        }
    }
    return err;
}

esp_err_t muse_chat_session_add(const char *id_or_label)
{
    if (!id_or_label || !id_or_label[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (muse_chat_session_is_uuid(id_or_label)) {
        return muse_chat_session_add_labeled(id_or_label, NULL);
    }
    if (!muse_chat_label_valid(id_or_label)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock || !s_nvs_open || !s_loaded) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    LOCKED({
        if (find_by_label_locked(id_or_label) < 0) {
            char uuid[MUSE_CHAT_SESSION_MAX + 1];
            generate_uuid_v4(uuid);
            snapshot_locked();
            err = apply_locked(append_entry_locked(uuid, id_or_label), s_active);
        }
    });
    return err;
}

esp_err_t muse_chat_session_set(const char *id_or_label)
{
    const char *arg = (id_or_label && id_or_label[0]) ? id_or_label : "";
    bool is_uuid = arg[0] && muse_chat_session_is_uuid(arg);
    if (arg[0] && !is_uuid && !muse_chat_label_valid(arg)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock || !s_nvs_open || !s_loaded) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    bool changed = false;
    char target_id[MUSE_CHAT_SESSION_MAX + 1] = "";
    char target_lbl[MUSE_CHAT_LABEL_MAX + 1] = "";
    LOCKED({
        snapshot_locked();
        if (arg[0]) {
            int idx = find_any_locked(arg);
            if (idx >= 0) {
                strlcpy(target_id, s_list[idx].id, sizeof(target_id));
                strlcpy(target_lbl, s_list[idx].label, sizeof(target_lbl));
            } else {
                if (is_uuid) {
                    lower_uuid(arg, target_id);
                    unique_uuid_label_locked(target_id, target_lbl);
                } else {
                    generate_uuid_v4(target_id);
                    strlcpy(target_lbl, arg, sizeof(target_lbl));
                }
                err = append_entry_locked(target_id, target_lbl);
            }
        }
        changed = strcmp(s_active, target_id) != 0;
        err = apply_locked(err, target_id);
    });
    if (err == ESP_OK && changed) {
        ESP_LOGI(TAG, "chat session: %s (%s)", target_lbl[0] ? target_lbl : "main",
                 target_id[0] ? target_id : "(main)");
        if (s_listener) {
            s_listener();
        }
    }
    return err;
}

esp_err_t muse_chat_session_remove(const char *id_or_label)
{
    if (!id_or_label || !id_or_label[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock || !s_nvs_open || !s_loaded) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    bool active_changed = false;
    LOCKED({
        int idx = find_any_locked(id_or_label);
        if (idx < 0) {
            err = ESP_ERR_NOT_FOUND;
        } else {
            snapshot_locked();
            bool removing_active = strcmp(s_active, s_list[idx].id) == 0;
            for (size_t i = (size_t)idx; i + 1 < s_count; i++) {
                s_list[i] = s_list[i + 1];
            }
            s_count--;
            memset(&s_list[s_count], 0, sizeof(s_list[0]));
            err = apply_locked(ESP_OK, removing_active ? "" : s_active);
            active_changed = (err == ESP_OK) && removing_active;
        }
    });
    if (active_changed) {
        ESP_LOGI(TAG, "active chat session removed; switched to (main)");
        if (s_listener) {
            s_listener();
        }
    }
    return err;
}

bool muse_chat_sessions_console(const char *line)
{
    if (!line || (strcmp(line, "session") != 0 && strcmp(line, "session?") != 0 &&
                  strncmp(line, "session=", 8) != 0 && strncmp(line, "session.add=", 12) != 0 &&
                  strncmp(line, "session.del=", 12) != 0)) {
        return false;
    }
    esp_err_t err = ESP_OK;
    if (!strncmp(line, "session=", 8)) {
        const char *v = line + 8;
        err = muse_chat_session_set(!strcasecmp(v, "main") ? "" : v);
    } else if (!strncmp(line, "session.add=", 12)) {
        const char *v = line + 12;
        const char *colon = strchr(v, ':');
        if (colon) {
            char lbl[MUSE_CHAT_LABEL_MAX + 1];
            size_t n = (size_t)(colon - v);
            if (n == 0 || n >= sizeof(lbl)) {
                err = ESP_ERR_INVALID_ARG;
            } else {
                memcpy(lbl, v, n);
                lbl[n] = '\0';
                err = muse_chat_session_add_labeled(colon + 1, lbl);
            }
        } else {
            err = muse_chat_session_add(v);
        }
    } else if (!strncmp(line, "session.del=", 12)) {
        err = muse_chat_session_remove(line + 12);
    }
    char active[MUSE_CHAT_SESSION_MAX + 1];
    char active_lbl[MUSE_CHAT_LABEL_MAX + 1];
    muse_chat_session_get(active);
    muse_chat_session_label_for(active, active_lbl);
    muse_chat_session_info_t list[MUSE_CHAT_SESSIONS_MAX];
    size_t n = muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX);
    if (err != ESP_OK) {
        printf("@session.error %d\n", (int)err);
    } else {
        if (active[0]) {
            printf("@session active=%s(%s) list=", active_lbl[0] ? active_lbl : active, active);
        } else {
            printf("@session active=main list=");
        }
        for (size_t i = 0; i < n; i++) {
            printf("%s%s(%s)", i ? "," : "", list[i].label, list[i].id);
        }
        printf("\n");
    }
    fflush(stdout);
    return true;
}
